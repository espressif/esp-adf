/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "dev_audio_codec.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_codec_dev.h"
#include "esp_llm_common.h"
#include "esp_mcp_property.h"
#include "esp_mcp_tool.h"

#include "app_priv.h"

#define APP_AUDIO_QUEUE_BYTES  (2048U)
#define APP_DECODE_BYTES       (4096U)
#define APP_CODEC_STACK_BYTES  (28672U)
#define APP_IO_STACK_BYTES     (4096U)
#define APP_DOWNLINK_BYTES     (4096U)
#define APP_OPUS_BITRATE       (24000U)
#define APP_RECORD_FRAME_MS    (60U)
#define APP_UI_TEXT_BYTES      (512U)

#define APP_US_PER_SECOND     (1000000LL)
#define APP_UTF8_CONT_MASK    (0xC0U)
#define APP_UTF8_CONT_PREFIX  (0x80U)

static const char *const TAG = "XZ_AGENT";
static app_t *s_mcp_app = NULL;

static esp_mcp_value_t mcp_get_device_status_cb(const esp_mcp_property_list_t *properties)
{
    (void)properties;
    int volume = s_mcp_app != NULL ? atomic_load(&s_mcp_app->volume) : CONFIG_XIAOZHI_LITE_VOLUME;
    char json[96];
    snprintf(json, sizeof(json), "{\"audio\":{\"volume\":%d},\"free_heap\":%u}",
             volume, (unsigned)esp_get_free_heap_size());
    return esp_mcp_value_create_string(json);
}

static esp_mcp_value_t mcp_set_volume_cb(const esp_mcp_property_list_t *properties)
{
    if (s_mcp_app == NULL || s_mcp_app->audio == NULL) {
        return esp_mcp_value_create_bool(false);
    }
    int volume = esp_mcp_property_list_get_property_int(properties, "volume");
    if (volume < 0 || volume > 100) {
        return esp_mcp_value_create_bool(false);
    }
    esp_err_t ret = esp_lite_audio_service_set_volume(s_mcp_app->audio, (uint8_t)volume);
    if (ret == ESP_OK) {
        atomic_store(&s_mcp_app->volume, volume);
        ESP_LOGD(TAG, "Set 'volume': %d", volume);
    }
    return esp_mcp_value_create_bool(ret == ESP_OK);
}

#ifdef CONFIG_XIAOZHI_LITE_OTA
static esp_mcp_value_t mcp_upgrade_firmware_cb(const esp_mcp_property_list_t *properties)
{
    const char *url = esp_mcp_property_list_get_property_string(properties, "url");
    if (s_mcp_app == NULL || url == NULL || strncmp(url, "https://", 8) != 0) {
        return esp_mcp_value_create_bool(false);
    }
    char *copy = strdup(url);
    if (copy == NULL) {
        return esp_mcp_value_create_bool(false);
    }
    app_event_t event = {.id = APP_EVENT_UPGRADE, .text = copy};
    if (xQueueSend(s_mcp_app->commands, &event, 0) != pdTRUE) {
        free(copy);
        return esp_mcp_value_create_bool(false);
    }
    ESP_LOGD(TAG, "Update 'firmware': requested %s", url);
    return esp_mcp_value_create_bool(true);
}
#endif  /* CONFIG_XIAOZHI_LITE_OTA */

static esp_err_t add_mcp_tool(esp_mcp_t *mcp, const char *name, const char *desc,
                              esp_mcp_tool_callback_t cb, esp_mcp_property_t *prop, bool user_only)
{
    esp_mcp_tool_t *tool = esp_mcp_tool_create(name, desc, cb);
    if (tool == NULL) {
        if (prop != NULL) {
            esp_mcp_property_destroy(prop);
        }
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = ESP_OK;
    if (user_only) {
        ret = esp_mcp_tool_set_user_only(tool, true);
    }
    if (prop != NULL) {
        if (ret == ESP_OK) {
            ret = esp_mcp_tool_add_property(tool, prop);
            if (ret != ESP_OK) {
                esp_mcp_property_destroy(prop);
            }
        } else {
            esp_mcp_property_destroy(prop);
        }
    }
    if (ret == ESP_OK) {
        ret = esp_mcp_add_tool(mcp, tool);
    }
    if (ret != ESP_OK) {
        esp_mcp_tool_destroy(tool);
    }
    return ret;
}

static esp_err_t create_mcp_tools(app_t *app)
{
    esp_err_t ret = esp_mcp_create(&app->mcp);
    if (ret != ESP_OK) {
        return ret;
    }
    s_mcp_app = app;

    ret = add_mcp_tool(app->mcp, "self.get_device_status",
                       "Provides the real-time status of the device audio speaker volume and free heap.",
                       mcp_get_device_status_cb, NULL, false);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_mcp_property_t *vol_prop = esp_mcp_property_create_with_range("volume", 0, 100);
    if (vol_prop == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ret = add_mcp_tool(app->mcp, "self.audio_speaker.set_volume",
                       "Set the volume of the audio speaker (0-100).",
                       mcp_set_volume_cb, vol_prop, false);
    if (ret != ESP_OK) {
        return ret;
    }

#ifdef CONFIG_XIAOZHI_LITE_OTA
    esp_mcp_property_t *url_prop = esp_mcp_property_create("url", ESP_MCP_PROPERTY_TYPE_STRING);
    if (url_prop == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ret = add_mcp_tool(app->mcp, "self.upgrade_firmware",
                       "Upgrade firmware from a specific URL, install it, and reboot the device.",
                       mcp_upgrade_firmware_cb, url_prop, true);
#endif  /* CONFIG_XIAOZHI_LITE_OTA */
    return ret;
}

static bool post_text(app_t *app, app_event_id_t id, const void *data, size_t size)
{
    if (data == NULL || size == 0) {
        return false;
    }
    size_t count = size < APP_UI_TEXT_BYTES ? size : APP_UI_TEXT_BYTES;
    if (count < size) {
        while (count != 0 && (((const uint8_t *)data)[count] & APP_UTF8_CONT_MASK) == APP_UTF8_CONT_PREFIX) {
            count--;
        }
    }
    char *copy = malloc(count + 1);
    if (copy == NULL) {
        ESP_LOGW(TAG, "Update UI: no memory for text");
        return false;
    }
    memcpy(copy, data, count);
    copy[count] = '\0';
    app_event_t event = {
        .id = id,
        .epoch = atomic_load(&app->session_epoch),
        .text = copy,
    };
    if (xQueueSend(app->commands, &event, 0) != pdTRUE) {
        free(copy);
        ESP_LOGW(TAG, "Update UI: queue full, text dropped");
        return false;
    }
    return true;
}

static void audio_event(const adf_event_t *event, void *ctx)
{
    app_t *app = ctx;
    switch (event->event_id) {
        case ESP_LITE_AUDIO_EVENT_WAKEUP:
            app_notify(app, APP_EVENT_WAKE, ESP_OK);
            break;
        case ESP_LITE_AUDIO_EVENT_STREAM_FINISHED:
            app_notify(app, APP_EVENT_PLAYED, ESP_OK);
            break;
        case ESP_LITE_AUDIO_EVENT_ERROR: {
            esp_err_t error = ESP_FAIL;
            if (event->payload != NULL && event->payload_len == sizeof(esp_err_t)) {
                error = *(const esp_err_t *)event->payload;
            }
            ESP_LOGE(TAG, "Audio event failed: %s", esp_err_to_name(error));
            app_notify(app, APP_EVENT_ERROR, error);
            break;
        }
        default:
            break;
    }
}

static void llm_event(const adf_event_t *hub_event, void *ctx)
{
    app_t *app = ctx;
    if (hub_event == NULL || hub_event->event_id == ESP_SERVICE_EVENT_STATE_CHANGED ||
        hub_event->payload == NULL || hub_event->payload_len != sizeof(esp_llm_event_t)) {
        return;
    }
    const esp_llm_event_t *event = hub_event->payload;
    switch (event->common_id) {
        case ESP_LLM_EVENT_CONNECTED:
            app_notify(app, APP_EVENT_CONNECTED, ESP_OK);
            break;
        case ESP_LLM_EVENT_DISCONNECTED:
            app_notify(app, APP_EVENT_DISCONNECTED, ESP_OK);
            break;
        case ESP_LLM_EVENT_MEDIA_READY:
            app_notify(app, APP_EVENT_MEDIA_READY, ESP_OK);
            break;
        case ESP_LLM_EVENT_TEXT:
            if (event->payload != NULL && event->payload_len != 0) {
                post_text(app, APP_EVENT_TEXT, event->payload, event->payload_len);
            }
            break;
        case ESP_LLM_EVENT_ERROR:
            ESP_LOGW(TAG, "Session: %.*s", (int)event->payload_len,
                     event->payload != NULL ? (const char *)event->payload : "");
            if (!post_text(app, APP_EVENT_SESSION_ERROR, event->payload, event->payload_len)) {
                app_notify(app, APP_EVENT_SESSION_ERROR, ESP_FAIL);
            }
            break;
        default:
            if (event->backend_event_name == NULL) {
                break;
            }
            if (strcmp(event->backend_event_name, "TTS_START") == 0) {
                app_notify(app, APP_EVENT_SPEAKING, ESP_OK);
            } else if (strcmp(event->backend_event_name, "EMOJI") == 0) {
                post_text(app, APP_EVENT_EMOTION, event->payload, event->payload_len);
            } else if (strcmp(event->backend_event_name, "AUDIO_CHANNEL_CLOSED") == 0) {
                app_notify(app, APP_EVENT_CHANNEL_CLOSED, ESP_OK);
            } else if (strcmp(event->backend_event_name, "SYSTEM_CMD") == 0 &&
                       event->payload != NULL && event->payload_len == strlen("reboot") &&
                       memcmp(event->payload, "reboot", strlen("reboot")) == 0) {
                app_notify(app, APP_EVENT_REBOOT, ESP_OK);
            }
            break;
    }
}

static esp_err_t gate_record(app_t *app, bool enabled)
{
    esp_err_t ret = esp_lite_audio_service_enable_record(app->audio, enabled);
    if (ret == ESP_OK) {
        ret = esp_llm_service_enable_uplink_track(app->llm, ESP_MEDIA_TRACK_TYPE_AUDIO, enabled);
    }
    return ret;
}

static esp_err_t stop_session(app_t *app, bool close_channel)
{
    atomic_fetch_add(&app->session_epoch, 1);
    app->channel = false;
    app->speaking = false;
    esp_err_t ret = gate_record(app, false);
    esp_err_t pb_ret = esp_lite_audio_service_enable_playback(app->audio, false);
    if (ret == ESP_OK) {
        ret = pb_ret;
    }
    if (close_channel && app->connected) {
        esp_err_t ch_ret = esp_llm_xiaozhi_close_audio_channel(app->llm);
        if (ret == ESP_OK) {
            ret = ch_ret;
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stop session: %s", esp_err_to_name(ret));
    }
    return ret;
}

static void session_error(app_t *app, const char *message, const char *emotion)
{
    (void)stop_session(app, !app->error_shown);
    app_ui_set(app, "错误", emotion, message != NULL ? message : "语音服务暂不可用");
    if (!app->error_shown) {
        app->error_shown = true;
        (void)app_prompt(app, "exclamation.ogg");
    }
}

static esp_err_t wake_session(app_t *app)
{
    if (!app->connected) {
        app_ui_set(app, "连接中…", "cloud_off", "等待连接小智服务");
        return ESP_OK;
    }
    atomic_fetch_add(&app->session_epoch, 1);
    app->error_shown = false;
    app->speaking = false;
    (void)esp_lite_audio_service_enable_playback(app->audio, false);
    app_ui_set(app, "连接中…", "neutral", "");
    esp_err_t ret = gate_record(app, false);
    if (ret == ESP_OK && app->channel) {
        ret = esp_llm_service_cancel_response(app->llm);
        atomic_fetch_add(&app->session_epoch, 1);
    }
    if (ret == ESP_OK) {
        ret = app->channel ? esp_llm_xiaozhi_start_listening(app->llm)
                           : esp_llm_xiaozhi_begin_voice_session(app->llm, CONFIG_XIAOZHI_LITE_WAKE_PHRASE);
    }
    if (ret == ESP_OK) {
        app->channel = true;
        app_ui_set(app, "聆听中…", "neutral", "");
        ret = app_prompt(app, "popup.ogg");
    }
    if (ret == ESP_OK) {
        ret = gate_record(app, true);
    }
    return ret;
}

void app_notify(app_t *app, app_event_id_t id, esp_err_t error)
{
    if (app == NULL) {
        return;
    }
    app_event_t message = {
        .id = id,
        .error = error,
        .epoch = atomic_load(&app->session_epoch),
    };
    if (xQueueSend(app->commands, &message, 0) != pdTRUE) {
        atomic_store(&app->queue_failed, true);
        ESP_LOGE(TAG, "Post control failed: queue full, event=%d", id);
    }
}

esp_err_t app_audio_create(app_t *app, bool record)
{
    if (app == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_lite_audio_service_cfg_t cfg = ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
    cfg.name = "xiaozhi_lite_audio";
    cfg.queue_bytes = APP_AUDIO_QUEUE_BYTES;
    cfg.max_frame_bytes = APP_DECODE_BYTES;
    cfg.codec_task.stack_size = record ? APP_CODEC_STACK_BYTES : 0;
    cfg.record_task.stack_size = APP_IO_STACK_BYTES;
    cfg.playback.volume = (uint8_t)atomic_load(&app->volume);
    cfg.record.enable = record;
    if (record) {
        cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
        cfg.record.audio_info.bitrate = APP_OPUS_BITRATE;
        cfg.record.frame_ms = APP_RECORD_FRAME_MS;
#ifdef CONFIG_XIAOZHI_LITE_WAKEWORD
        cfg.record.afe.mask = ESP_LITE_AUDIO_AFE_WAKEWORD;
#endif  /* CONFIG_XIAOZHI_LITE_WAKEWORD */
    }

    esp_err_t ret = esp_lite_audio_service_create(&cfg, &app->audio);
    if (ret == ESP_OK) {
        adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
        sub.handler = audio_event;
        sub.handler_ctx = app;
        ret = esp_service_event_subscribe(ESP_SERVICE_BASE(app->audio), &sub);
    }
    if (ret == ESP_OK && !record) {
        ret = esp_service_start(ESP_SERVICE_BASE(app->audio));
    }
    return ret;
}

esp_err_t app_audio_destroy(app_t *app)
{
    if (app == NULL || app->audio == NULL) {
        return ESP_OK;
    }
    (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(app->audio), NULL, ADF_EVENT_ANY_ID);
    (void)esp_service_stop(ESP_SERVICE_BASE(app->audio));
    return esp_lite_audio_service_destroy(&app->audio);
}

esp_err_t app_prompt(app_t *app, const char *name)
{
    if (app == NULL || app->audio == NULL || name == NULL || name[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    char path[64];
    int len = snprintf(path, sizeof(path), "/prompts/%s", name);
    if (len < 0 || (size_t)len >= sizeof(path)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_lite_audio_service_play_tone(app->audio, path);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Play prompt '%s' failed: %s", name, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t app_agent_start(app_t *app)
{
    if (app == NULL || app->audio == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = app_audio_destroy(app);
    if (ret == ESP_OK) {
        ret = app_audio_create(app, true);
    }
    if (ret == ESP_OK) {
        ret = create_mcp_tools(app);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create agent failed: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_llm_xiaozhi_cfg_t cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.name = "xiaozhi_lite";
    cfg.service.audio_downlink_cache_size = APP_DOWNLINK_BYTES;
    cfg.mcp_engine = app->mcp;
    cfg.transport = app->transport;
    /* No AEC: keep AUTO_STOP and gate recording while assistant audio plays. */
    ret = esp_llm_xiaozhi_create(&cfg, &app->llm);
    if (ret == ESP_OK) {
        ret = esp_media_service_link(ESP_SERVICE_BASE(app->audio), ESP_LITE_AUDIO_STREAM_RECORD,
                                     ESP_SERVICE_BASE(app->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
        app->linked_up = ret == ESP_OK;
    }
    if (ret == ESP_OK) {
        ret = esp_media_service_link(ESP_SERVICE_BASE(app->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                     ESP_SERVICE_BASE(app->audio), ESP_LITE_AUDIO_STREAM_PLAYBACK);
        app->linked_down = ret == ESP_OK;
    }
    if (ret == ESP_OK) {
        adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
        sub.handler = llm_event;
        sub.handler_ctx = app;
        ret = esp_service_event_subscribe(ESP_SERVICE_BASE(app->llm), &sub);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(app->audio));
    }
    if (ret == ESP_OK) {
        dev_audio_codec_handles_t *adc = NULL;
        ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&adc);
        if (ret == ESP_OK && (adc == NULL || adc->codec_dev == NULL)) {
            ESP_LOGE(TAG, "Set microphone gain failed: ADC device handle is unavailable");
            ret = ESP_FAIL;
        } else if (ret == ESP_OK) {
            int gain_ret = esp_codec_dev_set_in_gain(adc->codec_dev, CONFIG_XIAOZHI_LITE_INPUT_GAIN);
            if (gain_ret == ESP_CODEC_DEV_NOT_SUPPORT) {
                ESP_LOGW(TAG, "Set microphone gain skipped: ADC does not support input gain");
            } else if (gain_ret != ESP_CODEC_DEV_OK) {
                ESP_LOGE(TAG, "Set microphone gain failed: codec returned %d", gain_ret);
                ret = ESP_FAIL;
            }
        }
    }
    if (ret == ESP_OK) {
        ret = esp_lite_audio_service_enable_playback(app->audio, false);
    }
    if (ret == ESP_OK) {
        ret = gate_record(app, false);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(app->llm));
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start agent failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t app_agent_run(app_t *app)
{
    if (app == NULL || app->llm == NULL || app->audio == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&app->agent_running, true);
    app_ui_set(app, "连接中…", "neutral", "");
    int64_t started = esp_timer_get_time();
    ESP_LOGI(TAG, "Start 'xiaozhi_lite': ready, heap=%u", (unsigned)esp_get_free_heap_size());
    while (CONFIG_XIAOZHI_LITE_RUN_SECONDS == 0 ||
           esp_timer_get_time() - started < (int64_t)CONFIG_XIAOZHI_LITE_RUN_SECONDS * APP_US_PER_SECOND) {
        if (atomic_load(&app->queue_failed)) {
            ESP_LOGE(TAG, "Run agent failed: control message lost");
            return ESP_FAIL;
        }
        if (app->speaking && app->llm != NULL) {
            esp_err_t eos_ret = esp_llm_xiaozhi_flush_downlink_eos(app->llm);
            if (eos_ret != ESP_OK) {
                ESP_LOGW(TAG, "Recover downlink EOS: %s", esp_err_to_name(eos_ret));
                session_error(app, "语音输出超时", "cancel");
            }
        }
        app_event_t event;
        if (xQueueReceive(app->commands, &event, pdMS_TO_TICKS(APP_POLL_MS)) != pdTRUE) {
            continue;
        }
        esp_err_t ret = ESP_OK;
        switch (event.id) {
            case APP_EVENT_CONNECTED:
                app->connected = true;
                app->error_shown = false;
                ESP_LOGD(TAG, "Connect 'xiaozhi': ready, heap %u", (unsigned)esp_get_free_heap_size());
                app_ui_set(app, "待命", "neutral", "");
                if (!app->ready_announced) {
                    ret = app_prompt(app, "success.ogg");
                    app->ready_announced = ret == ESP_OK;
                }
#ifndef CONFIG_XIAOZHI_LITE_WAKEWORD
                if (ret == ESP_OK && !app->channel) {
                    ret = wake_session(app);
                }
#endif  /* CONFIG_XIAOZHI_LITE_WAKEWORD */
                break;
            case APP_EVENT_EMOTION:
                if (!app->error_shown) {
                    app_ui_set(app, NULL, event.text, NULL);
                }
                break;
            case APP_EVENT_TEXT:
                if (!app->error_shown) {
                    app_ui_set(app, NULL, NULL, event.text);
                }
                break;
            case APP_EVENT_TOGGLE:
                if (app->channel && !app->speaking) {
                    ret = stop_session(app, true);
                    if (ret == ESP_OK) {
                        app_ui_set(app, "待命", "neutral", "");
                    }
                    break;
                }
                __attribute__((fallthrough));
            case APP_EVENT_WAKE:
                ESP_LOGI(TAG, "Wake 'xiaozhi': requested");
                ret = wake_session(app);
                break;
            case APP_EVENT_MEDIA_READY:
                if (app->connected && app->channel && !app->error_shown &&
                    event.epoch == atomic_load(&app->session_epoch)) {
                    app_ui_set(app, "聆听中…", "neutral", NULL);
                    ret = gate_record(app, true);
                }
                break;
            case APP_EVENT_SPEAKING:
                if (app->connected && app->channel && !app->error_shown &&
                    event.epoch == atomic_load(&app->session_epoch)) {
                    app_ui_set(app, "说话中…", NULL, NULL);
                    ret = esp_lite_audio_service_enable_playback(app->audio, true);
                    app->speaking = true;
                    if (ret == ESP_OK) {
                        ret = gate_record(app, false);
                    }
                }
                break;
            case APP_EVENT_PLAYED:
                if (app->speaking && app->connected && app->channel && !app->error_shown) {
                    app->speaking = false;
                    ret = esp_lite_audio_service_enable_playback(app->audio, false);
                    if (ret == ESP_OK) {
                        ret = esp_llm_xiaozhi_start_listening(app->llm);
                    }
                    if (ret == ESP_OK) {
                        ret = gate_record(app, true);
                    }
                    if (ret == ESP_OK) {
                        app_ui_set(app, "聆听中…", "neutral", NULL);
                    }
                }
                break;
            case APP_EVENT_DISCONNECTED:
                app->connected = false;
                session_error(app, "连接中断，等待重新连接", "cloud_off");
                break;
            case APP_EVENT_CHANNEL_CLOSED:
                ret = stop_session(app, false);
                if (!app->error_shown) {
                    app_ui_set(app, app->connected ? "待命" : "连接中…", "neutral", "");
                }
                break;
            case APP_EVENT_SESSION_ERROR:
                session_error(app, event.text, "cancel");
                break;
            case APP_EVENT_ERROR:
                ESP_LOGE(TAG, "Run agent failed: audio error %s", esp_err_to_name(event.error));
                app_ui_set(app, "错误", "warning", NULL);
                free(event.text);
                return event.error == ESP_OK ? ESP_FAIL : event.error;
            case APP_EVENT_REBOOT:
                ESP_LOGW(TAG, "Server reboot: restarting");
                free(event.text);
                esp_restart();
                return ESP_OK;
            case APP_EVENT_UPGRADE:
                if (app->channel) {
                    (void)stop_session(app, true);
                }
                app_ui_set(app, "升级中…", "download", "");
                (void)app_prompt(app, "upgrade.ogg");
                ret = app_agent_stop(app);
                app->connected = false;
                app->channel = false;
                app->speaking = false;
                app->error_shown = false;
                if (ret == ESP_OK) {
                    ret = app_ota_install_and_recover(app, event.text);
                    if (ret == ESP_OK) {
                        ret = app_agent_start(app);
                    }
                    if (ret == ESP_OK) {
                        atomic_store(&app->agent_running, true);
                        app_ui_set(app, "连接中…", "neutral", "");
                    }
                }
                free(event.text);
                if (ret != ESP_OK) {
                    return ret;
                }
                event.text = NULL;
                break;
        }
        free(event.text);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Handle event %d: %s", event.id, esp_err_to_name(ret));
            session_error(app, esp_err_to_name(ret), "cancel");
        }
    }
    return ESP_OK;
}

esp_err_t app_agent_stop(app_t *app)
{
    if (app == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&app->agent_running, false);

    esp_err_t first_err = ESP_OK;
    if (app->llm != NULL) {
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(app->llm), NULL, ADF_EVENT_ANY_ID);
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(app->llm));
        if (ret != ESP_OK && first_err == ESP_OK) {
            first_err = ret;
        }
    }
    if (app->audio != NULL) {
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(app->audio), NULL, ADF_EVENT_ANY_ID);
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(app->audio));
        if (ret != ESP_OK && first_err == ESP_OK) {
            first_err = ret;
        }
    }
    if (app->linked_up && app->audio != NULL && app->llm != NULL) {
        esp_err_t ret = esp_media_service_unlink(ESP_SERVICE_BASE(app->audio), ESP_LITE_AUDIO_STREAM_RECORD,
                                                 ESP_SERVICE_BASE(app->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
        if (ret == ESP_OK) {
            app->linked_up = false;
        } else if (first_err == ESP_OK) {
            first_err = ret;
        }
    }
    if (app->linked_down && app->audio != NULL && app->llm != NULL) {
        esp_err_t ret = esp_media_service_unlink(ESP_SERVICE_BASE(app->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                                 ESP_SERVICE_BASE(app->audio), ESP_LITE_AUDIO_STREAM_PLAYBACK);
        if (ret == ESP_OK) {
            app->linked_down = false;
        } else if (first_err == ESP_OK) {
            first_err = ret;
        }
    }
    if (!app->linked_up && !app->linked_down) {
        if (app->llm != NULL) {
            esp_err_t ret = esp_llm_service_destroy(&app->llm);
            if (app->llm != NULL) {
                return first_err != ESP_OK ? first_err : (ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE);
            }
            if (first_err == ESP_OK) {
                first_err = ret;
            }
        }
        if (app->audio != NULL) {
            esp_err_t ret = esp_lite_audio_service_destroy(&app->audio);
            if (app->audio != NULL) {
                return first_err != ESP_OK ? first_err : (ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE);
            }
            if (first_err == ESP_OK) {
                first_err = ret;
            }
        }
    }
    if (app->llm == NULL && app->mcp != NULL) {
        (void)esp_mcp_destroy(app->mcp);
        app->mcp = NULL;
        if (s_mcp_app == app) {
            s_mcp_app = NULL;
        }
    }
    return first_err;
}
