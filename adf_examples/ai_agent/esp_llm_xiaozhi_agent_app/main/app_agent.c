/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "adf_event_hub.h"
#include "esp_log.h"
#include "esp_gmf_oal_thread.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_property.h"
#include "esp_mcp_tool.h"
#include "esp_player_service_playback.h"

#include "esp_llm_xiaozhi.h"
#include "esp_xiaozhi_camera.h"
#include "esp_xiaozhi_chat.h"

#include "app_agent.h"
#include "app_media.h"
#include "app_prompt.h"
#include "xiaozhi_app_display.h"
#include "app_xiaozhi_flow.h"
#include "app_xiaozhi_strings.h"
#if CONFIG_XIAOZHI_ENABLE_CAMERA
#include "app_camera.h"
#endif  /* CONFIG_XIAOZHI_ENABLE_CAMERA */

static const char *TAG = "APP_AGENT";

#define APP_AGENT_CTRL_TASK_STACK  (4 * 1024)
#define APP_AGENT_CTRL_TASK_PRIO   5
#define APP_AGENT_CTRL_DONE        BIT0

typedef enum {
    APP_AGENT_CTRL_OPEN,
    APP_AGENT_CTRL_RESTART,
    APP_AGENT_CTRL_QUIT,
} app_agent_ctrl_cmd_t;

struct app_agent {
    app_media_t           media;
    esp_llm_service_t    *llm;
    esp_mcp_t            *mcp;
    QueueHandle_t         ctrl_queue;
    EventGroupHandle_t    ctrl_done;
    esp_gmf_oal_thread_t  ctrl_thread;
    atomic_bool           play_popup_on_listening;
    atomic_bool           voice_session_active;
    atomic_bool           connected;
    atomic_bool           wake_pending;
    atomic_bool           stopping;
};

static app_agent_t *s_mcp_agent;

static esp_mcp_value_t mcp_set_volume_cb(const esp_mcp_property_list_t *properties)
{
    if (s_mcp_agent == NULL || s_mcp_agent->media.player == NULL) {
        return esp_mcp_value_create_bool(false);
    }
    int volume = esp_mcp_property_list_get_property_int(properties, "volume");
    if (volume < 0 || volume > 100) {
        return esp_mcp_value_create_bool(false);
    }
    esp_err_t ret = esp_player_service_set_output_volume(s_mcp_agent->media.player, (uint8_t)volume);
    return esp_mcp_value_create_bool(ret == ESP_OK);
}

#if CONFIG_XIAOZHI_ENABLE_CAMERA
static esp_err_t explain_photo(const char *question, char *out, size_t out_size)
{
    char *url = NULL;
    char *token = NULL;
    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0;
    esp_xiaozhi_camera_handle_t *camera = NULL;
    esp_xiaozhi_chat_handle_t chat = 0;
    esp_err_t ret = ESP_OK;

    if (s_mcp_agent == NULL) {
        ESP_LOGE(TAG, "Explain photo failed: agent is NULL");
        return ESP_ERR_INVALID_STATE;
    }
    url = calloc(1, 512);
    token = calloc(1, 512);
    if (url == NULL || token == NULL) {
        ESP_LOGE(TAG, "Explain photo failed: no memory");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ret = esp_llm_xiaozhi_get_chat(s_mcp_agent->llm, &chat);
    if (ret != ESP_OK) {
        /* Get chat already logged */
        goto fail;
    }
    ret = esp_xiaozhi_chat_get_vision_explain(chat, url, 512, token, 512);
    if (ret != ESP_OK) {
        /* Get vision explain already logged */
        goto fail;
    }

    ret = app_camera_capture_jpeg(&jpeg, &jpeg_len);
    if (ret != ESP_OK) {
        /* Capture already logged */
        goto fail;
    }

    esp_xiaozhi_camera_config_t cfg = {
        .explain_url = url,
        .explain_token = token[0] != '\0' ? token : NULL,
    };
    ret = esp_xiaozhi_camera_create(&cfg, &camera);
    if (ret != ESP_OK) {
        /* Camera create already logged */
        goto fail;
    }

    esp_xiaozhi_camera_frame_t frame = {
        .data = jpeg,
        .len = jpeg_len,
    };
    size_t out_len = 0;
    ret = esp_xiaozhi_camera_explain(camera, &frame, question != NULL ? question : "",
                                     out, out_size, &out_len);
    if (ret == ESP_OK) {
        ESP_LOGD(TAG, "Explain image: size=%u question=%s", (unsigned)jpeg_len,
                 question != NULL ? question : "");
    }

fail:
    if (camera != NULL) {
        esp_xiaozhi_camera_destroy(camera);
    }
    free(jpeg);
    free(url);
    free(token);
    return ret;
}

static esp_mcp_value_t mcp_take_photo_cb(const esp_mcp_property_list_t *properties)
{
    if (s_mcp_agent == NULL) {
        return esp_mcp_value_create_string("Failed to capture photo");
    }
    const char *question = esp_mcp_property_list_get_property_string(properties, "question");
    char *result = calloc(1, 4096);
    if (result == NULL) {
        return esp_mcp_value_create_string("Failed to capture photo");
    }

    esp_err_t ret = explain_photo(question, result, 4096);
    esp_mcp_value_t value = esp_mcp_value_create_string(
        (ret == ESP_OK && result[0] != '\0') ? result : "Failed to capture photo");
    free(result);
    return value;
}
#endif  /* CONFIG_XIAOZHI_ENABLE_CAMERA */

static esp_err_t register_mcp_tool(esp_mcp_t *mcp, esp_mcp_tool_t *tool, esp_mcp_property_t *property)
{
    if (tool == NULL || property == NULL) {
        if (property != NULL) {
            esp_mcp_property_destroy(property);
        }
        if (tool != NULL) {
            esp_mcp_tool_destroy(tool);
        }
        ESP_LOGE(TAG, "Register MCP tool failed: tool or property is NULL");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = esp_mcp_tool_add_property(tool, property);
    if (ret != ESP_OK) {
        esp_mcp_property_destroy(property);
        esp_mcp_tool_destroy(tool);
        ESP_LOGE(TAG, "Register MCP tool failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_mcp_add_tool(mcp, tool);
    if (ret != ESP_OK) {
        esp_mcp_tool_destroy(tool);
        ESP_LOGE(TAG, "Register MCP tool failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t create_mcp_engine(esp_mcp_t **out_mcp)
{
    esp_mcp_t *mcp = NULL;
    esp_err_t ret = esp_mcp_create(&mcp);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create MCP engine failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = register_mcp_tool(mcp,
                            esp_mcp_tool_create("self.audio_speaker.set_volume",
                                                "Set speaker volume (0-100)", mcp_set_volume_cb),
                            esp_mcp_property_create_with_range("volume", 0, 100));
    if (ret != ESP_OK) {
        goto fail;
    }

#if CONFIG_XIAOZHI_ENABLE_CAMERA
    /* Same tool the xiaozhi firmware advertises when the board has a camera. */
    esp_mcp_tool_t *photo = esp_mcp_tool_create(
        "self.camera.take_photo",
        "Always remember you have a camera. If the user asks you to see something, "
        "use this tool to take a photo and then explain it.\n"
        "Args:\n"
        "  `question`: The question that you want to ask about the photo.\n"
        "Return:\n"
        "  A JSON object that provides the photo information.",
        mcp_take_photo_cb);
    esp_mcp_property_t *question = esp_mcp_property_create_with_string("question", "");
    ret = register_mcp_tool(mcp, photo, question);
    if (ret != ESP_OK) {
        goto fail;
    }
#endif  /* CONFIG_XIAOZHI_ENABLE_CAMERA */

    *out_mcp = mcp;
    return ESP_OK;

fail:
    esp_mcp_destroy(mcp);
    return ret;
}

static void record_first_error(esp_err_t *result, esp_err_t error)
{
    if (*result == ESP_OK && error != ESP_OK) {
        *result = error;
    }
}

static uint32_t build_audio_feature_mask(void)
{
    /* NS stays off unless an NSNet model is packed. Xiaozhi only enables it then;
       the WebRTC NS path warns and does not appear in the AFE pipeline. */
    uint32_t mask = ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_AEC;
#if CONFIG_XIAOZHI_AUDIO_VAD
    mask |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD;
#endif  /* CONFIG_XIAOZHI_AUDIO_VAD */
#if CONFIG_XIAOZHI_AUDIO_WN
    mask |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN;
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
    return mask;
}

static void fill_xiaozhi_config(esp_llm_xiaozhi_cfg_t *cfg, esp_mcp_t *mcp)
{
    *cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg->mcp_engine = mcp;
    cfg->service.name = "xiaozhi_agent";
    cfg->service.audio_ai_cfg.feature_mask = build_audio_feature_mask();
    /* AEC is on, so xiaozhi uses kListeningModeRealtime. */
    cfg->listening_mode = ESP_XIAOZHI_CHAT_LISTENING_MODE_REALTIME;
}

#if CONFIG_XIAOZHI_AUDIO_WN
static void handle_wakeup_start(app_agent_t *agent);
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */

static void control_task(void *arg)
{
    app_agent_t *agent = (app_agent_t *)arg;
    app_agent_ctrl_cmd_t cmd;
    while (xQueueReceive(agent->ctrl_queue, &cmd, portMAX_DELAY) == pdTRUE) {
        if (cmd == APP_AGENT_CTRL_QUIT) {
            break;
        }
        esp_err_t ret = ESP_OK;
        if (cmd == APP_AGENT_CTRL_RESTART) {
            ret = esp_llm_service_cancel_response(agent->llm);
            if (ret == ESP_OK) {
                ret = esp_llm_xiaozhi_start_listening(agent->llm);
            }
        } else {
            ret = esp_llm_xiaozhi_begin_voice_session(agent->llm, CONFIG_XIAOZHI_WAKE_WORD);
        }
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Wake follow-up: %s", esp_err_to_name(ret));
            atomic_store(&agent->play_popup_on_listening, false);
            if (!atomic_load(&agent->voice_session_active) && atomic_load(&agent->connected)) {
                app_xiaozhi_show_session(APP_XIAOZHI_SESSION_STANDBY);
            }
#if CONFIG_XIAOZHI_AUDIO_WN
        } else if (cmd == APP_AGENT_CTRL_RESTART &&
                   atomic_exchange(&agent->play_popup_on_listening, false)) {
            (void)app_prompt_play(agent->media.player, XZ_SOUND_POPUP, false);
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
        }
        atomic_store(&agent->wake_pending, false);
    }
    xEventGroupSetBits(agent->ctrl_done, APP_AGENT_CTRL_DONE);
    esp_gmf_oal_thread_delete(NULL);
}

static void schedule_voice(app_agent_t *agent, app_agent_ctrl_cmd_t cmd)
{
    if (agent == NULL || atomic_load(&agent->stopping) ||
        atomic_exchange(&agent->wake_pending, true)) {
        return;
    }
    if (xQueueSend(agent->ctrl_queue, &cmd, 0) != pdTRUE) {
        atomic_store(&agent->wake_pending, false);
        ESP_LOGW(TAG, "Defer voice session: control queue is full");
    }
}

#if CONFIG_XIAOZHI_AUDIO_WN
static void handle_wakeup_start(app_agent_t *agent)
{
    if (agent == NULL || agent->llm == NULL || atomic_load(&agent->wake_pending)) {
        return;
    }
    if (!atomic_load(&agent->voice_session_active)) {
        /* Idle, same as xiaozhi kDeviceStateIdle: show connecting, open the
         * channel, report the wake word, then start listening. */
        atomic_store(&agent->play_popup_on_listening, true);
        app_xiaozhi_show_session(APP_XIAOZHI_SESSION_CONNECTING);
        schedule_voice(agent, APP_AGENT_CTRL_OPEN);
        return;
    }

    /* Speaking or listening: abort, then listen again. Do not open another
     * channel and do not send the wake phrase a second time. */
    atomic_store(&agent->play_popup_on_listening, true);
    app_xiaozhi_show_session(APP_XIAOZHI_SESSION_LISTENING);
    schedule_voice(agent, APP_AGENT_CTRL_RESTART);
}
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */

static void copy_utf8_text(char *dst, size_t dst_size, const void *src, size_t src_len)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    if (src == NULL || src_len == 0) {
        dst[0] = '\0';
        return;
    }
    size_t n = src_len < dst_size - 1 ? src_len : dst_size - 1;
    if (n < src_len) {
        const uint8_t *bytes = (const uint8_t *)src;
        while (n > 0 && (bytes[n] & 0xC0U) == 0x80U) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void on_voice_session_end(app_agent_t *agent)
{
    if (agent == NULL) {
        return;
    }
    atomic_store(&agent->voice_session_active, false);
    atomic_store(&agent->wake_pending, false);
#if CONFIG_XIAOZHI_AUDIO_WN
    if (agent->llm != NULL) {
        (void)esp_llm_service_enable_uplink_track(agent->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false);
    }
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
    if (atomic_load(&agent->connected)) {
        app_xiaozhi_show_session(APP_XIAOZHI_SESSION_STANDBY);
    }
}

static void llm_event_handler(const adf_event_t *hub_event, void *user_ctx)
{
    app_agent_t *agent = (app_agent_t *)user_ctx;
    if (hub_event == NULL || hub_event->payload == NULL ||
        hub_event->payload_len != sizeof(esp_llm_event_t)) {
        return;
    }

    const esp_llm_event_t *event = (const esp_llm_event_t *)hub_event->payload;
    switch (event->common_id) {
        case ESP_LLM_EVENT_CONNECTED:
            if (agent != NULL) {
                atomic_store(&agent->connected, true);
            }
            app_xiaozhi_show_session(APP_XIAOZHI_SESSION_STANDBY);
#if !CONFIG_XIAOZHI_AUDIO_WN
            if (agent != NULL && agent->llm != NULL) {
                schedule_voice(agent, APP_AGENT_CTRL_OPEN);
            }
#endif  /* !CONFIG_XIAOZHI_AUDIO_WN */
            break;
        case ESP_LLM_EVENT_DISCONNECTED:
            if (agent != NULL) {
                atomic_store(&agent->connected, false);
                atomic_store(&agent->voice_session_active, false);
                atomic_store(&agent->wake_pending, false);
#if CONFIG_XIAOZHI_AUDIO_WN
                (void)esp_llm_service_enable_uplink_track(agent->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false);
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
            }
            app_xiaozhi_show_session(APP_XIAOZHI_SESSION_OFFLINE);
            break;
        case ESP_LLM_EVENT_MEDIA_READY:
            if (agent != NULL && !atomic_load(&agent->connected)) {
                break;
            }
            if (agent != NULL) {
                atomic_store(&agent->voice_session_active, true);
            }
            app_xiaozhi_show_session(APP_XIAOZHI_SESSION_LISTENING);
#if CONFIG_XIAOZHI_AUDIO_WN
            if (agent != NULL && agent->llm != NULL) {
                esp_err_t uplink_ret =
                    esp_llm_service_enable_uplink_track(agent->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, true);
                if (uplink_ret != ESP_OK) {
                    ESP_LOGW(TAG, "Enable uplink: %s", esp_err_to_name(uplink_ret));
                }
                if (atomic_exchange(&agent->play_popup_on_listening, false)) {
                    (void)app_prompt_play(agent->media.player, XZ_SOUND_POPUP, false);
                }
            }
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
            break;
        case ESP_LLM_EVENT_TEXT:
            if (event->payload != NULL && event->payload_len > 0 &&
                event->role == ESP_LLM_ROLE_ASSISTANT && !event->last_payload) {
                char line[128];
                copy_utf8_text(line, sizeof(line), event->payload, event->payload_len);
                xiaozhi_app_display_set_message(line);
            }
            break;
        case ESP_LLM_EVENT_ERROR:
            if (agent != NULL) {
                char line[96] = {0};
                if (event->payload != NULL && event->payload_len > 0) {
                    copy_utf8_text(line, sizeof(line), event->payload, event->payload_len);
                }
                app_xiaozhi_alert(agent->media.player, XZ_STR_ERROR, line, "sad", XZ_SOUND_EXCLAMATION, false);
            }
            break;
        case ESP_LLM_EVENT_WAKEUP: {
            int state = 1;
            if (event->payload != NULL && event->payload_len >= sizeof(esp_llm_wakeup_info_t)) {
                esp_llm_wakeup_info_t info = {0};
                memcpy(&info, event->payload, sizeof(info));
                state = info.state;
            }
#if CONFIG_XIAOZHI_AUDIO_WN
            if (state != 0) {
                handle_wakeup_start(agent);
            }
            /* WAKEUP_END is the local AFE silence timer (2s after speech, or
             * 10s with no speech). Xiaozhi does not leave the chat on that
             * timer; the session ends when the server closes the channel. */
#else
            if (state != 0 && agent != NULL && agent->llm != NULL) {
                schedule_voice(agent, APP_AGENT_CTRL_OPEN);
            }
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */
            break;
        }
        default:
            if (event->backend_event_name == NULL) {
                break;
            }
            if (strcmp(event->backend_event_name, "EMOJI") == 0 &&
                event->payload != NULL && event->payload_len > 0) {
                char emotion[32];
                copy_utf8_text(emotion, sizeof(emotion), event->payload, event->payload_len);
                xiaozhi_app_display_set_emotion(emotion);
            } else if (strcmp(event->backend_event_name, "TTS_START") == 0 && agent != NULL) {
                app_xiaozhi_show_session(APP_XIAOZHI_SESSION_SPEAKING);
            } else if (strcmp(event->backend_event_name, "TTS_STOP") == 0 && agent != NULL) {
                if (atomic_load(&agent->voice_session_active)) {
                    app_xiaozhi_show_session(APP_XIAOZHI_SESSION_LISTENING);
                } else {
                    app_xiaozhi_show_session(APP_XIAOZHI_SESSION_STANDBY);
                }
            } else if (strcmp(event->backend_event_name, "AUDIO_CHANNEL_CLOSED") == 0) {
                on_voice_session_end(agent);
            }
            break;
    }
}

esp_err_t app_agent_create(app_agent_t **out_agent)
{
    if (out_agent == NULL || *out_agent != NULL) {
        ESP_LOGE(TAG, "Create failed: output is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_mcp_agent != NULL) {
        ESP_LOGE(TAG, "Create failed: an agent already exists");
        return ESP_ERR_INVALID_STATE;
    }

    app_agent_t *agent = calloc(1, sizeof(*agent));
    if (agent == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    *out_agent = agent;
    s_mcp_agent = agent;

    esp_err_t ret = create_mcp_engine(&agent->mcp);
    if (ret != ESP_OK) {
        goto fail;
    }

    esp_llm_xiaozhi_cfg_t xz_cfg;
    fill_xiaozhi_config(&xz_cfg, agent->mcp);

    ret = app_media_open(&agent->media, &xz_cfg, CONFIG_XIAOZHI_OUTPUT_VOLUME);
    if (ret != ESP_OK) {
        goto fail;
    }
    xz_cfg.service.audio_ai_cfg.capture = agent->media.capture;
    ret = esp_llm_xiaozhi_create(&xz_cfg, &agent->llm);
    if (ret != ESP_OK) {
        goto fail;
    }

#if CONFIG_XIAOZHI_AUDIO_WN
    /* Do not use the generic wake-up cancel. It aborts before the channel
     * exists; xiaozhi only aborts from an active speaking/listening session. */
    ret = esp_llm_service_enable_uplink_track(agent->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false);
    if (ret != ESP_OK) {
        goto fail;
    }
#endif  /* CONFIG_XIAOZHI_AUDIO_WN */

    agent->ctrl_queue = xQueueCreate(4, sizeof(app_agent_ctrl_cmd_t));
    agent->ctrl_done = xEventGroupCreate();
    if (agent->ctrl_queue == NULL || agent->ctrl_done == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    if (esp_gmf_oal_thread_create(&agent->ctrl_thread, "xz_ctrl", control_task, agent,
                                  APP_AGENT_CTRL_TASK_STACK, APP_AGENT_CTRL_TASK_PRIO,
                                  false, 0) != ESP_GMF_ERR_OK) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

    adf_event_subscribe_info_t subscription = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    subscription.handler = llm_event_handler;
    subscription.handler_ctx = agent;
    ret = esp_service_event_subscribe(ESP_SERVICE_BASE(agent->llm), &subscription);
    if (ret != ESP_OK) {
        goto fail;
    }

    ESP_LOGI(TAG, "Create 'xiaozhi_agent': ready");
    return ESP_OK;

fail: {
    esp_err_t cleanup_ret = app_agent_destroy(out_agent);
    if (cleanup_ret != ESP_OK) {
        ESP_LOGW(TAG, "Create cleanup: %s", esp_err_to_name(cleanup_ret));
    }
    return ret;
}
}

esp_player_service_t *app_agent_get_player(app_agent_t *agent)
{
    return agent != NULL ? agent->media.player : NULL;
}

esp_err_t app_agent_start(app_agent_t *agent)
{
    if (agent == NULL) {
        ESP_LOGE(TAG, "Start failed: agent is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    app_xiaozhi_show_session(APP_XIAOZHI_SESSION_CONNECTING);
    esp_err_t ret = app_media_start(&agent->media, agent->llm);
    if (ret == ESP_OK) {
        app_xiaozhi_show_session(APP_XIAOZHI_SESSION_STANDBY);
    }
    return ret;
}

esp_err_t app_agent_stop(app_agent_t *agent)
{
    if (agent == NULL) {
        return ESP_OK;
    }
    return app_media_stop(&agent->media);
}

esp_err_t app_agent_destroy(app_agent_t **agent)
{
    if (agent == NULL || *agent == NULL) {
        ESP_LOGE(TAG, "Destroy failed: agent is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    app_agent_t *ctx = *agent;
    atomic_store(&ctx->stopping, true);
    if (ctx->llm != NULL) {
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(ctx->llm), NULL, ADF_EVENT_ANY_ID);
    }
    if (ctx->ctrl_thread != NULL) {
        app_agent_ctrl_cmd_t quit = APP_AGENT_CTRL_QUIT;
        (void)xQueueSendToFront(ctx->ctrl_queue, &quit, portMAX_DELAY);
        (void)xEventGroupWaitBits(ctx->ctrl_done, APP_AGENT_CTRL_DONE,
                                  pdFALSE, pdTRUE, portMAX_DELAY);
        ctx->ctrl_thread = NULL;
    }
    if (ctx->ctrl_queue != NULL) {
        vQueueDelete(ctx->ctrl_queue);
        ctx->ctrl_queue = NULL;
    }
    if (ctx->ctrl_done != NULL) {
        vEventGroupDelete(ctx->ctrl_done);
        ctx->ctrl_done = NULL;
    }
    esp_err_t result = app_agent_stop(ctx);
    if (ctx->llm != NULL) {
        record_first_error(&result, esp_llm_service_destroy(&ctx->llm));
    }
    if (ctx->llm == NULL) {
        if (ctx->media.player != NULL) {
            (void)esp_player_service_set_event_cb(ctx->media.player, NULL, NULL);
        }
        record_first_error(&result, app_media_close(&ctx->media));
        if (ctx->mcp != NULL) {
            esp_mcp_destroy(ctx->mcp);
            ctx->mcp = NULL;
        }
    }
    if (ctx->llm != NULL || ctx->media.player != NULL || ctx->media.capture != NULL || ctx->mcp != NULL) {
        ESP_LOGE(TAG, "Destroy agent incomplete: retaining context for retry (%s)", esp_err_to_name(result));
        return result != ESP_OK ? result : ESP_FAIL;
    }
    if (s_mcp_agent == ctx) {
        s_mcp_agent = NULL;
    }
    free(ctx);
    *agent = NULL;
    return result;
}
