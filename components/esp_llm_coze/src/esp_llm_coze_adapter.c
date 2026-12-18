/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_log.h"
#include "mbedtls/platform_util.h"

#include "esp_coze_chat.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_coze.h"

static const char *TAG = "ESP_LLM_COZE";

static const char *COZE_DEFAULT_WS_URL = "wss://ws.coze.cn/v1/chat";
static const char *COZE_DEFAULT_CONVERSATION_URL = "https://api.coze.cn/v1/conversation/create";
static const char *COZE_DEFAULT_VOICE_ID = "7426720361733144585";

static const char *COZE_EVENT_CHAT_CREATED = "conversation.chat.created";
static const char *COZE_EVENT_CHAT_CANCELED = "conversation.chat.canceled";
static const char *s_coze_extra_events[] = {
    "conversation.chat.created",
    "conversation.chat.canceled",
    NULL,
};

typedef struct {
    esp_llm_event_dispatch_cb_t  event_cb;
    void                        *event_ctx;
    esp_llm_downlink_frame_cb_t  downlink_frame;
    void                        *downlink_frame_ctx;
    esp_llm_coze_cfg_t           cfg;
    char                        *ws_base_url;
    char                        *conv_create_base_url;
    char                        *bot_id;
    char                        *access_token;
    char                        *user_id;
    char                        *voice_id;
    esp_coze_chat_handle_t       chat;
    SemaphoreHandle_t            chat_mux;              /*!< Guards chat, chat_users, and initial MEDIA_READY ordering */
    uint32_t                     chat_users;            /*!< In-flight calls using chat */
    bool                         initial_connected;
    bool                         media_ready_pending;
    bool                         media_ready_emitted;
    TaskHandle_t volatile        ws_task;
    volatile bool                stopping;
    bool                         connected;
    uint32_t                     text_sequence;
    SemaphoreHandle_t            dl_mux;
    bool                         tts_stream_start;
    bool                         tts_active;
    bool                         reply_in_flight;
    bool                         tts_discard;
    bool                         downlink_enabled;
    bool                         downlink_opus;
    uint32_t                     downlink_frame_ms;
    uint32_t                     downlink_rate;
    uint8_t                      downlink_channel;
    uint8_t                      downlink_bits;
    uint64_t                     pcm_bytes;
    uint64_t                     opus_pts_us;
} esp_llm_coze_ctx_t;

static const char *coze_optional_str(const char *value, const char *fallback)
{
    return (value != NULL && value[0] != '\0') ? value : fallback;
}

static void coze_free_config(esp_llm_coze_ctx_t *ctx)
{
    free(ctx->ws_base_url);
    free(ctx->conv_create_base_url);
    free(ctx->bot_id);
    if (ctx->access_token != NULL) {
        mbedtls_platform_zeroize(ctx->access_token, strlen(ctx->access_token));
        free(ctx->access_token);
    }
    free(ctx->user_id);
    free(ctx->voice_id);
    ctx->ws_base_url = NULL;
    ctx->conv_create_base_url = NULL;
    ctx->bot_id = NULL;
    ctx->access_token = NULL;
    ctx->user_id = NULL;
    ctx->voice_id = NULL;
}

static esp_coze_chat_handle_t coze_chat_acquire(esp_llm_coze_ctx_t *ctx)
{
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    esp_coze_chat_handle_t chat = ctx->chat;
    if (chat != NULL) {
        ctx->chat_users++;
    }
    xSemaphoreGive(ctx->chat_mux);
    return chat;
}

static void coze_chat_release(esp_llm_coze_ctx_t *ctx)
{
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    if (ctx->chat_users > 0) {
        ctx->chat_users--;
    }
    xSemaphoreGive(ctx->chat_mux);
}

static void coze_chat_wait_idle(esp_llm_coze_ctx_t *ctx)
{
    while (true) {
        xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
        uint32_t users = ctx->chat_users;
        xSemaphoreGive(ctx->chat_mux);
        if (users == 0) {
            break;
        }
        vTaskDelay(1);
    }
}

static void coze_dl_lock(esp_llm_coze_ctx_t *ctx)
{
    (void)xSemaphoreTakeRecursive(ctx->dl_mux, portMAX_DELAY);
}

static void coze_dl_unlock(esp_llm_coze_ctx_t *ctx)
{
    (void)xSemaphoreGiveRecursive(ctx->dl_mux);
}

static esp_err_t coze_emit_event(esp_llm_coze_ctx_t *ctx,
                                 esp_llm_event_common_id_t common_id,
                                 const char *backend_event_name,
                                 esp_llm_event_payload_type_t payload_type,
                                 esp_llm_role_t role,
                                 bool final,
                                 const void *payload,
                                 size_t payload_len)
{
    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = common_id == ESP_LLM_EVENT_NONE ? backend_event_name : NULL,
        .payload_type = payload_type,
        .role = role,
        .last_payload = final,
        .payload = payload_len > 0 ? payload : NULL,
        .payload_len = payload_len,
    };
    esp_err_t ret = ctx->event_cb(ctx->event_ctx, &event);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Emit event '%s' failed: callback returned %s",
                 backend_event_name != NULL ? backend_event_name : "unknown",
                 esp_err_to_name(ret));
    }
    return ret;
}

static esp_coze_chat_audio_type_t coze_codec_to_native(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_FOURCC_OPUS:
            return ESP_COZE_CHAT_AUDIO_TYPE_OPUS;
        case ESP_FOURCC_ALAW:
            return ESP_COZE_CHAT_AUDIO_TYPE_G711A;
        case ESP_FOURCC_ULAW:
            return ESP_COZE_CHAT_AUDIO_TYPE_G711U;
        case ESP_FOURCC_PCM:
        default:
            return ESP_COZE_CHAT_AUDIO_TYPE_PCM;
    }
}

static esp_err_t coze_validate_audio(const esp_media_audio_info_t *audio)
{
    bool is_g711 = (audio->codec == ESP_FOURCC_ALAW || audio->codec == ESP_FOURCC_ULAW);
    bool codec_ok = is_g711 || audio->codec == ESP_FOURCC_OPUS || audio->codec == ESP_FOURCC_PCM;
    uint32_t expected_rate = is_g711 ? 8000U : 16000U;
    if (!codec_ok || audio->channel != 1U || audio->sample_rate != expected_rate) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (audio->codec == ESP_FOURCC_PCM && audio->bits_per_sample != 16) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t coze_validate_streams(const esp_llm_coze_cfg_t *cfg)
{
    if (esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL ||
        esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) != NULL) {
        ESP_LOGE(TAG, "Coze does not support video streams");
        return ESP_ERR_NOT_SUPPORTED;
    }
    static const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP, ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < 2; i++) {
        const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, audio_streams[i]);
        if (info != NULL && coze_validate_audio(&info->info.audio) != ESP_OK) {
            ESP_LOGE(TAG, "%s format is not supported", i == 0 ? "AUDIO_UP" : "AUDIO_DN");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    return ESP_OK;
}

static esp_media_codec_fourcc_t coze_stream_codec(const esp_llm_coze_cfg_t *cfg,
                                                  esp_llm_media_stream_t stream)
{
    const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, stream);
    return info != NULL ? info->info.audio.codec : ESP_LLM_COZE_DEFAULT_AUDIO_CODEC;
}

static void coze_apply_downlink_profile(esp_llm_coze_ctx_t *ctx)
{
    const esp_media_track_info_t *dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    ctx->downlink_enabled = (dn != NULL);
    ctx->downlink_frame_ms = ctx->cfg.downlink_frame_size_ms > 0 ?
                             (uint32_t)ctx->cfg.downlink_frame_size_ms :
                             (uint32_t)ESP_LLM_COZE_DEFAULT_DOWNLINK_FRAME_SIZE_MS;
    if (dn != NULL) {
        const esp_media_audio_info_t *audio = &dn->info.audio;
        ctx->downlink_opus = (audio->codec == ESP_FOURCC_OPUS);
        ctx->downlink_rate = audio->sample_rate;
        ctx->downlink_channel = audio->channel;
        ctx->downlink_bits = (audio->codec == ESP_FOURCC_ALAW || audio->codec == ESP_FOURCC_ULAW) ? 8U : 16U;
    } else {
        ctx->downlink_opus = false;
        ctx->downlink_rate = 16000U;
        ctx->downlink_channel = 1U;
        ctx->downlink_bits = 16U;
    }
}

/* Caller holds dl_mux. */
static esp_err_t coze_feed_tts(esp_llm_coze_ctx_t *ctx, const void *data, size_t len, bool eos)
{
    if (ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = eos ? NULL : (void *)data,
        .size = eos ? 0 : len,
        .flags = eos ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        .dts = ESP_LLM_PTS_ABSENT,
    };
    if (ctx->tts_stream_start) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_KEY;
        ctx->tts_stream_start = false;
        ctx->pcm_bytes = 0;
        ctx->opus_pts_us = 0;
    }
    if (ctx->downlink_opus) {
        frame.pts = (int64_t)(ctx->opus_pts_us / 1000U);
        if (frame.size > 0) {
            uint32_t dur_us = esp_llm_opus_packet_duration_us((const uint8_t *)data, len);
            ctx->opus_pts_us += (dur_us > 0U) ? dur_us : ((uint64_t)ctx->downlink_frame_ms * 1000U);
        }
    } else {
        frame.pts = esp_llm_pts_from_pcm(ctx->downlink_rate, ctx->downlink_channel,
                                         ctx->downlink_bits, &ctx->pcm_bytes, frame.size);
    }
    ctx->tts_active = !eos;
    return ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

static void coze_tts_close(esp_llm_coze_ctx_t *ctx, bool discard)
{
    coze_dl_lock(ctx);
    bool was_in_flight = ctx->reply_in_flight || ctx->tts_active;
    if (ctx->tts_active) {
        (void)coze_feed_tts(ctx, NULL, 0, true);
    }
    ctx->tts_active = false;
    ctx->tts_stream_start = true;
    ctx->pcm_bytes = 0;
    ctx->opus_pts_us = 0;
    if (discard) {
        if (was_in_flight) {
            ctx->tts_discard = true;
        }
    } else {
        ctx->reply_in_flight = false;
        ctx->tts_discard = false;
    }
    coze_dl_unlock(ctx);
}

static void coze_tts_set_turn(esp_llm_coze_ctx_t *ctx, bool allow_audio)
{
    coze_dl_lock(ctx);
    ctx->reply_in_flight = true;
    if (allow_audio) {
        ctx->tts_discard = false;
    }
    coze_dl_unlock(ctx);
}

static void coze_on_audio(const uint8_t *data, int len, void *user_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)user_ctx;
    if (ctx == NULL || data == NULL || len <= 0) {
        ESP_LOGW(TAG, "Audio callback: empty payload ignored");
        return;
    }
    if (!ctx->downlink_enabled || ctx->downlink_frame == NULL) {
        return;
    }

    coze_dl_lock(ctx);
    ctx->reply_in_flight = true;
    esp_err_t ret = ctx->tts_discard ? ESP_OK : coze_feed_tts(ctx, data, (size_t)len, false);
    coze_dl_unlock(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Write audio failed: %s", esp_err_to_name(ret));
    }
}

static bool coze_is_raw_event(const char *raw, const char *event_name)
{
    if (raw == NULL || strstr(raw, event_name) == NULL) {
        return false;
    }
    cJSON *root = cJSON_Parse(raw);
    if (root == NULL) {
        return false;
    }
    cJSON *type = cJSON_GetObjectItem(root, "event_type");
    bool matched = cJSON_IsString(type) && type->valuestring != NULL && strcmp(type->valuestring, event_name) == 0;
    cJSON_Delete(root);
    return matched;
}

static void coze_try_emit_media_ready(esp_llm_coze_ctx_t *ctx, bool from_connected)
{
    bool should_emit = false;
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    if (from_connected) {
        ctx->initial_connected = true;
    } else {
        ctx->media_ready_pending = true;
    }
    if (ctx->initial_connected && ctx->media_ready_pending &&
        !ctx->media_ready_emitted && !ctx->stopping) {
        ctx->media_ready_emitted = true;
        should_emit = true;
    }
    xSemaphoreGive(ctx->chat_mux);

    if (should_emit) {
        (void)coze_emit_event(ctx, ESP_LLM_EVENT_MEDIA_READY, "MEDIA_READY",
                              ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                              true, NULL, 0);
    }
}

static void coze_on_ws_event(esp_llm_coze_ctx_t *ctx, const esp_coze_ws_event_t *ws_event)
{
    ctx->ws_task = xTaskGetCurrentTaskHandle();

    switch (ws_event->event_id) {
        case WEBSOCKET_EVENT_BEGIN:
            break;
        case WEBSOCKET_EVENT_CONNECTED:
            ctx->connected = true;
            coze_tts_close(ctx, false);
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_CONNECTED, "CONNECTED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                  true, NULL, 0);
            coze_try_emit_media_ready(ctx, true);
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
        case WEBSOCKET_EVENT_FINISH:
            if (ctx->connected &&
                (ws_event->event_id == WEBSOCKET_EVENT_DISCONNECTED || !ctx->stopping)) {
                ctx->connected = false;
                coze_tts_close(ctx, false);
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_DISCONNECTED, "DISCONNECTED",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                      true, NULL, 0);
            }
            if (ws_event->event_id == WEBSOCKET_EVENT_FINISH) {
                ctx->ws_task = NULL;
            }
            break;
        case WEBSOCKET_EVENT_ERROR: {
            const int event_id = (int)ws_event->event_id;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "WS_EVENT",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_SYSTEM,
                                  true, &event_id, sizeof(event_id));
            break;
        }
        default:
            break;
    }
}

static void coze_on_event(esp_coze_chat_event_t event, void *event_data, void *user_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)user_ctx;
    if (ctx == NULL) {
        return;
    }

    switch (event) {
        case ESP_COZE_CHAT_EVENT_WS_EVENT:
            if (event_data != NULL) {
                coze_on_ws_event(ctx, (const esp_coze_ws_event_t *)event_data);
            }
            break;
        case ESP_COZE_CHAT_EVENT_CHAT_SPEECH_STARTED: {
            if (ctx->cfg.mode == ESP_LLM_COZE_MODE_SPEECH_INTERRUPT) {
                coze_tts_close(ctx, true);
            }
            const int speech_state = 1;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "SPEECH_STARTED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_USER,
                                  true, &speech_state, sizeof(speech_state));
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_SPEECH_STOPED: {
            coze_tts_set_turn(ctx, true);
            const int speech_state = 0;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "SPEECH_STOPPED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_USER,
                                  true, &speech_state, sizeof(speech_state));
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_SUBTITLE_EVENT: {
            coze_tts_set_turn(ctx, false);
            const char *text = (const char *)event_data;
            if (text != NULL && text[0] != '\0') {
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_TEXT, "SUBTITLE", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                                      ESP_LLM_ROLE_ASSISTANT, false, text, strlen(text));
            }
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_ERROR: {
            const char *error_json = (const char *)event_data;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_ERROR, "ERROR", ESP_LLM_EVENT_PAYLOAD_TYPE_JSON,
                                  ESP_LLM_ROLE_SYSTEM, true, error_json,
                                  error_json != NULL ? strlen(error_json) : 0);
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_COMPLETED:
            coze_tts_close(ctx, false);
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_FINISHED, "CHAT_COMPLETED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT, true, NULL, 0);
            break;
        case ESP_COZE_CHAT_EVENT_CHAT_CREATE:
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "CHAT_CREATE",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                  true, NULL, 0);
            break;
        case ESP_COZE_CHAT_EVENT_CHAT_CUSTOMER_DATA: {
            const char *raw = (const char *)event_data;
            if (coze_is_raw_event(raw, COZE_EVENT_CHAT_CREATED)) {
                coze_tts_set_turn(ctx, false);
            } else if (coze_is_raw_event(raw, COZE_EVENT_CHAT_CANCELED)) {
                static const char canceled_reason[] = "CHAT_CANCELED";
                coze_tts_close(ctx, false);
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_FINISHED, "CHAT_CANCELED",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT,
                                      true, canceled_reason, sizeof(canceled_reason) - 1);
            } else if (raw != NULL && raw[0] != '\0') {
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "CUSTOMER_DATA",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_JSON, ESP_LLM_ROLE_SYSTEM,
                                      true, raw, strlen(raw));
            }
            break;
        }
        default:
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "COZE_EVENT",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                  true, NULL, 0);
            break;
    }
}

static esp_err_t coze_copy_config(esp_llm_coze_ctx_t *ctx, const esp_llm_coze_cfg_t *cfg)
{
    ctx->cfg = *cfg;
    ctx->cfg.ws_base_url = NULL;
    ctx->cfg.conv_create_base_url = NULL;
    ctx->cfg.bot_id = NULL;
    ctx->cfg.access_token = NULL;
    ctx->cfg.user_id = NULL;
    ctx->cfg.voice_id = NULL;

    const char *user_id = coze_optional_str(cfg->user_id, NULL);
    ctx->ws_base_url = strdup(coze_optional_str(cfg->ws_base_url, COZE_DEFAULT_WS_URL));
    ctx->conv_create_base_url = strdup(coze_optional_str(cfg->conv_create_base_url, COZE_DEFAULT_CONVERSATION_URL));
    ctx->bot_id = strdup(cfg->bot_id);
    ctx->access_token = strdup(cfg->access_token);
    ctx->user_id = user_id != NULL ? strdup(user_id) : NULL;
    ctx->voice_id = strdup(coze_optional_str(cfg->voice_id, COZE_DEFAULT_VOICE_ID));
    if (ctx->ws_base_url == NULL || ctx->conv_create_base_url == NULL ||
        ctx->bot_id == NULL || ctx->access_token == NULL ||
        (user_id != NULL && ctx->user_id == NULL) || ctx->voice_id == NULL) {
        ESP_LOGE(TAG, "Create failed: Coze configuration string allocation failed");
        coze_free_config(ctx);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t coze_teardown_chat(esp_llm_coze_ctx_t *ctx)
{
    /* esp_websocket_client cannot stop or destroy itself from its own task. */
    if (ctx->ws_task != NULL && ctx->ws_task == xTaskGetCurrentTaskHandle()) {
        ESP_LOGE(TAG, "Stop/destroy failed: called from the Coze WebSocket task");
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    esp_coze_chat_handle_t chat = ctx->chat;
    ctx->chat = NULL;
    ctx->media_ready_pending = false;
    xSemaphoreGive(ctx->chat_mux);
    if (chat == NULL) {
        coze_chat_wait_idle(ctx);
        return ESP_OK;
    }

    ctx->stopping = true;
    esp_err_t ret = esp_coze_chat_stop(chat);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Coze chat stop returned %s", esp_err_to_name(ret));
    }
    coze_chat_wait_idle(ctx);
    coze_tts_close(ctx, false);
    esp_err_t deinit_ret = esp_coze_chat_deinit(chat);
    if (deinit_ret != ESP_OK) {
        ESP_LOGW(TAG, "Coze chat deinit returned %s", esp_err_to_name(deinit_ret));
        xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
        ctx->chat = chat;
        xSemaphoreGive(ctx->chat_mux);
        if (ret == ESP_OK) {
            ret = deinit_ret;
        }
        ctx->stopping = false;
        return ret;
    }
    ctx->stopping = false;
    ctx->connected = false;
    ctx->ws_task = NULL;
    return ret;
}

static esp_err_t coze_create(const void *adapter_cfg, size_t adapter_cfg_size,
                             const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_coze_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_coze_cfg_t cfg;
    memcpy(&cfg, adapter_cfg, sizeof(cfg));
    cfg.service.name = NULL;
    cfg.service.audio_ai_cfg = (esp_llm_audio_ai_cfg_t) {0};
    cfg.service.downlink_cb = NULL;
    cfg.service.downlink_cb_ctx = NULL;
    if (cfg.bot_id == NULL || cfg.bot_id[0] == '\0' ||
        cfg.access_token == NULL || cfg.access_token[0] == '\0') {
        ESP_LOGE(TAG, "Create failed: Coze bot_id or access_token is empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg.downlink_frame_size_ms < 0 || cfg.downlink_limit_period < 0 ||
        cfg.downlink_max_frame_num < 0 || cfg.websocket_connect_timeout < 0 ||
        cfg.downlink_speech_rate < ESP_LLM_COZE_SPEECH_RATE_MIN ||
        cfg.downlink_speech_rate > ESP_LLM_COZE_SPEECH_RATE_MAX) {
        ESP_LOGE(TAG, "Create failed: Coze downlink or timeout setting is out of range");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = coze_validate_streams(&cfg);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_llm_coze_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ctx->dl_mux = xSemaphoreCreateRecursiveMutex();
    ctx->chat_mux = xSemaphoreCreateMutex();
    if (ctx->dl_mux == NULL || ctx->chat_mux == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    ctx->text_sequence = 1;
    ctx->tts_stream_start = true;

    ret = coze_copy_config(ctx, &cfg);
    if (ret != ESP_OK) {
        goto fail;
    }
    coze_apply_downlink_profile(ctx);
    *out_ctx = ctx;
    return ESP_OK;

fail:
    if (ctx->dl_mux != NULL) {
        vSemaphoreDelete(ctx->dl_mux);
    }
    if (ctx->chat_mux != NULL) {
        vSemaphoreDelete(ctx->chat_mux);
    }
    free(ctx);
    return ret;
}

static esp_err_t coze_destroy(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = coze_teardown_chat(ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    coze_free_config(ctx);
    vSemaphoreDelete(ctx->chat_mux);
    vSemaphoreDelete(ctx->dl_mux);
    free(ctx);
    return ESP_OK;
}

static esp_err_t coze_start(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx->chat != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_media_track_info_t *dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    esp_coze_chat_config_t cfg = ESP_COZE_CHAT_DEFAULT_CONFIG();
    cfg.ws_base_url = ctx->ws_base_url;
    cfg.conv_create_base_url = ctx->conv_create_base_url;
    cfg.bot_id = ctx->bot_id;
    cfg.access_token = ctx->access_token;
    cfg.user_id = ctx->user_id;
    cfg.voice_id = ctx->voice_id;
    cfg.mode = ctx->cfg.mode == ESP_LLM_COZE_MODE_NORMAL ?
               ESP_COZE_CHAT_NORMAL_MODE : ESP_COZE_CHAT_SPEECH_INTERRUPT_MODE;
    cfg.vad_silence_mode = ctx->cfg.vad_mode == ESP_LLM_COZE_VAD_SILENCE_NORMAL ?
                           ESP_COZE_CHAT_VAD_SILENCE_NORMAL_MODE : ESP_COZE_CHAT_VAD_SILENCE_FAST_MODE;
    cfg.uplink_audio_type = coze_codec_to_native(coze_stream_codec(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    cfg.downlink_audio_type = coze_codec_to_native(coze_stream_codec(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN));
    cfg.downlink_bitrate = (dn != NULL && dn->info.audio.bitrate > 0) ?
                           (int)dn->info.audio.bitrate : ESP_LLM_COZE_DEFAULT_DOWNLINK_BITRATE;
    cfg.downlink_frame_size_ms = (int)ctx->downlink_frame_ms;
    if (ctx->cfg.downlink_limit_period > 0) {
        cfg.downlink_limit_period = ctx->cfg.downlink_limit_period;
    }
    cfg.downlink_max_frame_num = ctx->cfg.downlink_max_frame_num;
    cfg.downlink_speech_rate = ctx->cfg.downlink_speech_rate;
    cfg.websocket_connect_timeout = ctx->cfg.websocket_connect_timeout;
    cfg.enable_subtitle = ctx->cfg.enable_subtitle;
    cfg.subscribe_event = s_coze_extra_events;
    cfg.audio_callback = coze_on_audio;
    cfg.audio_callback_ctx = ctx;
    cfg.event_callback = coze_on_event;
    cfg.event_callback_ctx = ctx;

    coze_dl_lock(ctx);
    ctx->tts_active = false;
    ctx->tts_stream_start = true;
    ctx->reply_in_flight = false;
    ctx->tts_discard = false;
    ctx->pcm_bytes = 0;
    ctx->opus_pts_us = 0;
    coze_dl_unlock(ctx);
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    ctx->initial_connected = false;
    ctx->media_ready_pending = false;
    ctx->media_ready_emitted = false;
    xSemaphoreGive(ctx->chat_mux);
    ctx->stopping = false;
    ctx->connected = false;
    ctx->ws_task = NULL;

    esp_coze_chat_handle_t chat = NULL;
    esp_err_t ret = esp_coze_chat_init(&cfg, &chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: Coze chat init returned %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_coze_chat_start(chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: Coze chat start returned %s", esp_err_to_name(ret));
        ctx->stopping = true;
        (void)esp_coze_chat_stop(chat);
        coze_tts_close(ctx, false);
        (void)esp_coze_chat_deinit(chat);
        ctx->stopping = false;
        ctx->connected = false;
        ctx->ws_task = NULL;
        return ret;
    }
    xSemaphoreTake(ctx->chat_mux, portMAX_DELAY);
    ctx->chat = chat;
    xSemaphoreGive(ctx->chat_mux);
    coze_try_emit_media_ready(ctx, false);
    return ESP_OK;
}

static esp_err_t coze_stop(void *adapter_ctx)
{
    return coze_teardown_chat((esp_llm_coze_ctx_t *)adapter_ctx);
}

static esp_err_t coze_send_text(void *adapter_ctx, const char *text)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *data = root != NULL ? cJSON_AddObjectToObject(root, "data") : NULL;
    char event_id[32];
    snprintf(event_id, sizeof(event_id), "llm-text-%lu", (unsigned long)ctx->text_sequence);
    if (data == NULL ||
        !cJSON_AddStringToObject(root, "id", event_id) ||
        !cJSON_AddStringToObject(root, "event_type", "conversation.message.create") ||
        !cJSON_AddStringToObject(data, "role", "user") ||
        !cJSON_AddStringToObject(data, "type", "question") ||
        !cJSON_AddStringToObject(data, "content_type", "text") ||
        !cJSON_AddStringToObject(data, "content", text)) {
        cJSON_Delete(root);
        coze_chat_release(ctx);
        return ESP_ERR_NO_MEM;
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        coze_chat_release(ctx);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = esp_coze_chat_send_customer_data(chat, json);
    cJSON_free(json);
    if (ret == ESP_OK) {
        ctx->text_sequence++;
        coze_tts_set_turn(ctx, true);
    } else {
        ESP_LOGE(TAG, "Send text failed: Coze returned %s", esp_err_to_name(ret));
    }
    coze_chat_release(ctx);
    return ret;
}

static esp_err_t coze_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (frame->size > (size_t)INT_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_audio_data(chat, (char *)frame->data, (int)frame->size);
    coze_chat_release(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send frame failed: Coze returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t coze_send_custom_data(void *adapter_ctx, const char *data)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_customer_data(chat, data);
    coze_chat_release(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send custom data failed: Coze returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t coze_cancel_response(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_audio_cancel(chat);
    if (ret != ESP_OK) {
        coze_chat_release(ctx);
        ESP_LOGE(TAG, "Cancel response failed: Coze returned %s", esp_err_to_name(ret));
        return ret;
    }
    coze_tts_close(ctx, true);
    coze_chat_release(ctx);
    return ESP_OK;
}

#define ESP_LLM_COZE_CAPABILITIES  ((esp_llm_capability_t)(                                                    \
                                    ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_TEXT_OUTPUT \
                                    | ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_CANCEL_RESPONSE                   \
                                    | ESP_LLM_CAP_CUSTOM_DATA))

static const esp_llm_adapter_ops_t s_coze_ops = {
    .create           = coze_create,
    .destroy          = coze_destroy,
    .start            = coze_start,
    .stop             = coze_stop,
    .send_text        = coze_send_text,
    .send_frame       = coze_send_frame,
    .send_custom_data = coze_send_custom_data,
    .cancel_response  = coze_cancel_response,
};

static const esp_llm_adapter_desc_t s_coze_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_COZE,
    .capabilities = ESP_LLM_COZE_CAPABILITIES,
    .ops          = &s_coze_ops,
};

esp_err_t esp_llm_coze_create(const esp_llm_coze_cfg_t *cfg,
                              esp_llm_service_t **out_service)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    return esp_llm_service_create(&s_coze_desc, cfg, sizeof(*cfg), &cfg->service, out_service);
}
