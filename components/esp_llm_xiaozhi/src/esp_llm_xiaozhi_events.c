/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <string.h>

#include "esp_log.h"

#include "esp_llm_xiaozhi_priv.h"

static const char *TAG = "ESP_LLM_XIAOZHI";

esp_err_t xz_adapter_emit_event(esp_llm_xiaozhi_ctx_t *ctx, esp_llm_event_common_id_t common_id,
                                const char *backend_event_name, esp_llm_event_payload_type_t payload_type,
                                esp_llm_role_t role, bool final, const void *payload, size_t payload_len)
{
    if (ctx == NULL || ctx->event_cb == NULL) {
        ESP_LOGE(TAG, "Event dispatch failed: context or callback is NULL");
        return ESP_ERR_INVALID_STATE;
    }
    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = backend_event_name,
        .payload_type = payload_type,
        .role = role,
        .last_payload = final,
        .payload = payload,
        .payload_len = payload_len,
    };
    esp_err_t ret = ctx->event_cb(ctx->event_ctx, &event);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Dispatch event '%s': callback returned %s",
                 backend_event_name != NULL ? backend_event_name : "unknown", esp_err_to_name(ret));
    }
    return ret;
}

void xz_adapter_on_chat_event(esp_xiaozhi_chat_event_t event, void *event_data, void *user_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = user_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Chat event failed: adapter context is NULL");
        return;
    }
    if (atomic_load(&ctx->stopping)) {
        return;
    }
    switch (event) {
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_TTS_STATE: {
            const esp_xiaozhi_chat_tts_state_t *tts = event_data;
            if (tts == NULL) {
                break;
            }
            if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_START) {
                xz_adapter_audio_reset(ctx);
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "TTS_START",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                            true, NULL, 0);
            } else if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_STOP) {
                esp_err_t eos_ret = xz_adapter_feed_downlink(ctx, NULL, 0, true);
                if (eos_ret != ESP_OK && !atomic_load(&ctx->stopping)) {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "downlink_eos:%s", esp_err_to_name(eos_ret));
                    (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_ERROR, "ERROR",
                                                ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                                true, buf, strlen(buf));
                }
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "TTS_STOP",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                            true, NULL, 0);
            } else if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_SENTENCE_START && tts->text != NULL) {
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_TEXT, "TTS_SENTENCE",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT,
                                            false, tts->text, strlen(tts->text));
            }
            break;
        }
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_TEXT: {
            const esp_xiaozhi_chat_text_data_t *text = event_data;
            if (text != NULL && text->text != NULL) {
                esp_llm_role_t role = (text->role == ESP_XIAOZHI_CHAT_TEXT_ROLE_USER)
                                          ? ESP_LLM_ROLE_USER
                                          : ESP_LLM_ROLE_ASSISTANT;
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_TEXT, "CHAT_TEXT",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, role,
                                            true, text->text, strlen(text->text));
            }
            break;
        }
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_EMOJI:
            if (event_data != NULL) {
                const char *emoji = event_data;
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "EMOJI",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT,
                                            true, emoji, strlen(emoji));
            }
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_SYSTEM_CMD:
            if (event_data != NULL) {
                const char *cmd = event_data;
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "SYSTEM_CMD",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                            true, cmd, strlen(cmd));
            }
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_ERROR: {
            const esp_xiaozhi_chat_error_info_t *info = event_data;
            char buf[96];
            if (info != NULL) {
                snprintf(buf, sizeof(buf), "%s:%s", esp_err_to_name(info->code),
                         info->source != NULL ? info->source : "unknown");
            } else {
                snprintf(buf, sizeof(buf), "unknown");
            }
            (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_ERROR, "ERROR",
                                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                        true, buf, strlen(buf));
            break;
        }
        default:
            break;
    }
}

void xz_adapter_on_transport_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_llm_xiaozhi_ctx_t *ctx = arg;
    (void)base;
    (void)data;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Transport event failed: adapter context is NULL");
        return;
    }
    if (atomic_load(&ctx->stopping)) {
        return;
    }
    switch (id) {
        case ESP_XIAOZHI_CHAT_EVENT_CONNECTED:
            xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
            atomic_store(&ctx->closing_channel, false);
            (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_CONNECTED, "CONNECTED",
                                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                        true, NULL, 0);
            xSemaphoreGiveRecursive(ctx->event_mutex);
            break;
        case ESP_XIAOZHI_CHAT_EVENT_DISCONNECTED:
            xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
            atomic_store(&ctx->audio_channel_open, false);
            atomic_fetch_add(&ctx->channel_gen, 1);
            atomic_store(&ctx->media_ready, false);
            if (!atomic_exchange(&ctx->closing_channel, false)) {
                (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_DISCONNECTED, "DISCONNECTED",
                                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                            true, NULL, 0);
            }
            xSemaphoreGiveRecursive(ctx->event_mutex);
            (void)xz_adapter_feed_downlink(ctx, NULL, 0, true);
            break;
        case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_OPENED:
            xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
            atomic_store(&ctx->closing_channel, false);
            xSemaphoreGiveRecursive(ctx->event_mutex);
            break;
        case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_CLOSED:
            xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
            atomic_store(&ctx->audio_channel_open, false);
            atomic_fetch_add(&ctx->channel_gen, 1);
            atomic_store(&ctx->media_ready, false);
            (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "AUDIO_CHANNEL_CLOSED",
                                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                        true, NULL, 0);
            xSemaphoreGiveRecursive(ctx->event_mutex);
            (void)xz_adapter_feed_downlink(ctx, NULL, 0, true);
            break;
        case ESP_XIAOZHI_CHAT_EVENT_SERVER_GOODBYE:
            /* esp_xiaozhi 0.2.0 already closes the audio channel and posts AUDIO_CHANNEL_CLOSED. */
            (void)xz_adapter_emit_event(ctx, ESP_LLM_EVENT_NONE, "SERVER_GOODBYE",
                                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                        true, NULL, 0);
            break;
        default:
            break;
    }
}
