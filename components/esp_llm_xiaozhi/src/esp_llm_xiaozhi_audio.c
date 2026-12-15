/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "esp_log.h"
#include "esp_timer.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_xiaozhi_priv.h"

static const char *TAG = "ESP_LLM_XIAOZHI";

#define XZ_DOWNLINK_EOS_ATTEMPTS  (5)

static void clear_stream_locked(esp_llm_xiaozhi_ctx_t *ctx)
{
    ctx->tts_stream_start = true;
    ctx->downlink_stream_active = false;
    ctx->downlink_start_time_us = 0;
    ctx->downlink_last_pts = -1;
    atomic_store(&ctx->downlink_eos_pending, false);
}

static int64_t next_pts_locked(const esp_llm_xiaozhi_ctx_t *ctx)
{
    int64_t now_us = esp_timer_get_time();
    int64_t pts = (now_us - ctx->downlink_start_time_us) / 1000;
    if (ctx->downlink_last_pts >= 0 && pts <= ctx->downlink_last_pts) {
        pts = ctx->downlink_last_pts + 1;
    }
    return pts;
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
    int64_t pts = next_pts_locked(ctx);
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 0,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
        .dts = ESP_LLM_PTS_ABSENT,
        .pts = pts,
    };
    /* A pending EOS was already delivered to downlink_cb on the initial attempt;
       only retry the linked player track so downlink_cb is never notified twice. */
    esp_err_t ret = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < attempts; attempt++) {
        ret = esp_llm_media_write_track(ctx->downlink_frame_ctx, &frame);
        if (ret != ESP_ERR_TIMEOUT || atomic_load(&ctx->stopping)) {
            break;
        }
    }
    if (ret == ESP_OK || ret != ESP_ERR_TIMEOUT) {
        clear_stream_locked(ctx);
    }
    return ret;
}

esp_err_t xz_adapter_audio_init(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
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
    if (atomic_load(&ctx->downlink_eos_pending)) {
        (void)flush_pending_eos_locked(ctx, 1);
    }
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
        if (atomic_load(&ctx->downlink_eos_pending)) {
            esp_err_t ret = flush_pending_eos_locked(ctx, XZ_DOWNLINK_EOS_ATTEMPTS);
            xSemaphoreGive(ctx->downlink_mutex);
            return ret;
        }
        int64_t pts = next_pts_locked(ctx);
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = NULL,
            .size = 0,
            .flags = ESP_MEDIA_FRAME_FLAG_EOS,
            .dts = ESP_LLM_PTS_ABSENT,
            .pts = pts,
        };
        esp_err_t ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
        bool track_pending = false;
        if (ret == ESP_ERR_TIMEOUT) {
            track_pending = true;
            for (int attempt = 1;
                 ret == ESP_ERR_TIMEOUT && !atomic_load(&ctx->stopping) && attempt < XZ_DOWNLINK_EOS_ATTEMPTS;
                 attempt++) {
                /* downlink_cb already saw EOS on attempt 0; retry the player track only. */
                esp_err_t trk_ret = esp_llm_media_write_track(ctx->downlink_frame_ctx, &frame);
                if (trk_ret == ESP_ERR_NOT_FOUND) {
                    /* No player track exported; timeout came from downlink_cb itself. */
                    track_pending = false;
                    break;
                }
                ret = trk_ret;
            }
        }
        if (ret != ESP_OK) {
            bool expected = false;
            if (atomic_compare_exchange_strong(&ctx->downlink_error_logged, &expected, true)) {
                ESP_LOGW(TAG, "Write downlink frame failed: %s", esp_err_to_name(ret));
            }
        }
        if (ret == ESP_ERR_TIMEOUT && track_pending) {
            atomic_store(&ctx->downlink_eos_pending, true);
        } else {
            clear_stream_locked(ctx);
        }
        xSemaphoreGive(ctx->downlink_mutex);
        return ret;
    }

    if (atomic_load(&ctx->stopping)) {
        xSemaphoreGive(ctx->downlink_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_load(&ctx->downlink_eos_pending)) {
        esp_err_t eos_ret = flush_pending_eos_locked(ctx, 1);
        if (eos_ret == ESP_ERR_TIMEOUT) {
            xSemaphoreGive(ctx->downlink_mutex);
            return ESP_ERR_TIMEOUT;
        }
    }

    int64_t now_us = esp_timer_get_time();
    if (!ctx->downlink_stream_active) {
        ctx->downlink_start_time_us = now_us;
        ctx->downlink_last_pts = -1;
    }
    int64_t pts = next_pts_locked(ctx);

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
        bool expected = false;
        if (atomic_compare_exchange_strong(&ctx->downlink_error_logged, &expected, true)) {
            ESP_LOGW(TAG, "Write downlink frame failed: %s", esp_err_to_name(ret));
        }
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
