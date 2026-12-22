/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_xiaozhi_priv.h"

static const char *TAG = "ESP_LLM_XIAOZHI";

#define XZ_DOWNLINK_EOS_ATTEMPTS  (5)
#define XZ_DOWNLINK_EOS_RETRY_MS  (10)

static void clear_stream_locked(esp_llm_xiaozhi_ctx_t *ctx)
{
    ctx->tts_stream_start = true;
    ctx->downlink_stream_active = false;
    ctx->downlink_start_time_us = 0;
    ctx->downlink_last_pts = -1;
    atomic_store(&ctx->downlink_eos_pending, false);
}

static void log_downlink_err_once(esp_llm_xiaozhi_ctx_t *ctx, esp_err_t ret)
{
    if (!atomic_exchange(&ctx->downlink_error_logged, true)) {
        ESP_LOGW(TAG, "Write downlink frame failed: %s", esp_err_to_name(ret));
    }
}

static int64_t next_pts_locked(const esp_llm_xiaozhi_ctx_t *ctx, int64_t now_us)
{
    int64_t pts = (now_us - ctx->downlink_start_time_us) / 1000;
    if (ctx->downlink_last_pts >= 0 && pts <= ctx->downlink_last_pts) {
        pts = ctx->downlink_last_pts + 1;
    }
    return pts;
}

static esp_err_t write_eos_track_locked(esp_llm_xiaozhi_ctx_t *ctx, int attempts)
{
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
        .dts = ESP_LLM_PTS_ABSENT,
    };
    esp_err_t ret = ESP_ERR_TIMEOUT;
    for (int i = 0; i < attempts; i++) {
        if (i > 0) {
            if (atomic_load(&ctx->stopping)) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(XZ_DOWNLINK_EOS_RETRY_MS));
            if (atomic_load(&ctx->stopping)) {
                break;
            }
        }
        frame.pts = next_pts_locked(ctx, esp_timer_get_time());
        ret = esp_llm_media_write_track(ctx->downlink_frame_ctx, &frame);
        if (ret != ESP_ERR_TIMEOUT) {
            break;
        }
    }
    return ret;
}

static esp_err_t flush_pending_eos_locked(esp_llm_xiaozhi_ctx_t *ctx, int attempts)
{
    if (!atomic_load(&ctx->downlink_eos_pending)) {
        return ESP_OK;
    }
    if (!ctx->downlink_stream_active) {
        atomic_store(&ctx->downlink_eos_pending, false);
        return ESP_OK;
    }
    esp_err_t ret = write_eos_track_locked(ctx, attempts);
    if (ret != ESP_ERR_TIMEOUT) {
        clear_stream_locked(ctx);
    }
    return ret;
}

esp_err_t xz_adapter_audio_init(esp_llm_xiaozhi_ctx_t *ctx)
{
    ctx->downlink_mutex = xSemaphoreCreateMutex();
    if (ctx->downlink_mutex == NULL) {
        ESP_LOGE(TAG, "Audio init failed: no memory for downlink mutex");
        return ESP_ERR_NO_MEM;
    }
    ctx->tts_stream_start = true;
    return ESP_OK;
}

void xz_adapter_audio_deinit(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx != NULL && ctx->downlink_mutex != NULL) {
        vSemaphoreDelete(ctx->downlink_mutex);
        ctx->downlink_mutex = NULL;
    }
}

void xz_adapter_audio_reset(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx == NULL || ctx->downlink_mutex == NULL) {
        return;
    }
    xSemaphoreTake(ctx->downlink_mutex, portMAX_DELAY);
    (void)flush_pending_eos_locked(ctx, 1);
    ctx->tts_stream_start = true;
    if (!atomic_load(&ctx->downlink_eos_pending)) {
        ctx->downlink_start_time_us = esp_timer_get_time();
        ctx->downlink_last_pts = -1;
        atomic_store(&ctx->downlink_error_logged, false);
    }
    xSemaphoreGive(ctx->downlink_mutex);
}

void xz_adapter_audio_clear(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx == NULL || ctx->downlink_mutex == NULL) {
        return;
    }
    xSemaphoreTake(ctx->downlink_mutex, portMAX_DELAY);
    clear_stream_locked(ctx);
    atomic_store(&ctx->downlink_error_logged, false);
    xSemaphoreGive(ctx->downlink_mutex);
}

esp_err_t xz_adapter_feed_downlink(esp_llm_xiaozhi_ctx_t *ctx, const void *data, size_t len, bool eos)
{
    if (ctx == NULL || ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!eos && (data == NULL || len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(ctx->downlink_mutex, portMAX_DELAY);
    if (eos) {
        if (!ctx->downlink_stream_active) {
            atomic_store(&ctx->downlink_eos_pending, false);
            xSemaphoreGive(ctx->downlink_mutex);
            return ESP_OK;
        }
        esp_err_t ret;
        if (atomic_load(&ctx->downlink_eos_pending)) {
            int attempts = atomic_load(&ctx->stopping) ? 1 : XZ_DOWNLINK_EOS_ATTEMPTS;
            ret = flush_pending_eos_locked(ctx, attempts);
        } else {
            esp_media_frame_t frame = {
                .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
                .flags = ESP_MEDIA_FRAME_FLAG_EOS,
                .dts = ESP_LLM_PTS_ABSENT,
                .pts = next_pts_locked(ctx, esp_timer_get_time()),
            };
            ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
            if (ret == ESP_ERR_TIMEOUT) {
                if (atomic_load(&ctx->stopping)) {
                    atomic_store(&ctx->downlink_eos_pending, true);
                } else {
                    /* Retry only the player track (callback was already notified). */
                    esp_err_t track_ret = write_eos_track_locked(ctx, XZ_DOWNLINK_EOS_ATTEMPTS);
                    if (track_ret == ESP_OK) {
                        ret = ESP_OK;
                        clear_stream_locked(ctx);
                    } else if (track_ret == ESP_ERR_NOT_FOUND) {
                        /* Callback-only mode with no exported player track; keep original timeout. */
                        clear_stream_locked(ctx);
                    } else if (track_ret == ESP_ERR_TIMEOUT) {
                        atomic_store(&ctx->downlink_eos_pending, true);
                    } else {
                        ret = track_ret;
                        clear_stream_locked(ctx);
                    }
                }
            } else {
                clear_stream_locked(ctx);
            }
        }
        if (ret != ESP_OK) {
            log_downlink_err_once(ctx, ret);
        }
        xSemaphoreGive(ctx->downlink_mutex);
        return ret;
    }

    if (atomic_load(&ctx->stopping)) {
        xSemaphoreGive(ctx->downlink_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_load(&ctx->downlink_eos_pending) &&
        flush_pending_eos_locked(ctx, 1) == ESP_ERR_TIMEOUT) {
        xSemaphoreGive(ctx->downlink_mutex);
        return ESP_ERR_TIMEOUT;
    }

    int64_t now_us = esp_timer_get_time();
    if (!ctx->downlink_stream_active) {
        ctx->downlink_start_time_us = now_us;
        ctx->downlink_last_pts = -1;
    }
    int64_t pts = next_pts_locked(ctx, now_us);

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = (void *)data,
        .size = len,
        .flags = ctx->tts_stream_start ? ESP_MEDIA_FRAME_FLAG_KEY : 0,
        .dts = ESP_LLM_PTS_ABSENT,
        .pts = pts,
    };

    esp_err_t ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
    if (ret != ESP_OK) {
        log_downlink_err_once(ctx, ret);
    } else {
        ctx->downlink_stream_active = true;
        ctx->downlink_last_pts = pts;
        ctx->tts_stream_start = false;
    }
    xSemaphoreGive(ctx->downlink_mutex);
    return ret;
}

esp_err_t xz_adapter_flush_downlink_eos(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx == NULL || ctx->downlink_mutex == NULL || ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!atomic_load(&ctx->downlink_eos_pending)) {
        return ESP_OK;
    }
    xSemaphoreTake(ctx->downlink_mutex, portMAX_DELAY);
    esp_err_t ret = flush_pending_eos_locked(ctx, 1);
    xSemaphoreGive(ctx->downlink_mutex);
    return ret;
}

void xz_adapter_on_packet(const esp_xiaozhi_chat_audio_t *packet, void *user_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = user_ctx;
    if (ctx == NULL || packet == NULL || packet->payload == NULL ||
        packet->payload_size == 0 || ctx->downlink_frame == NULL || atomic_load(&ctx->stopping)) {
        return;
    }
    (void)xz_adapter_feed_downlink(ctx, packet->payload, packet->payload_size, false);
}
