/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_rtmp_service_priv.h"

static const char *TAG = "rtmp_src";

#define RTMP_DEFAULT_ALIGNMENT  (64)
#include "rtmp_src_frames.h"

esp_err_t rtmp_src_ensure_mngr(esp_rtmp_service_t *service)
{
    if (service->src.mngr != NULL) {
        return ESP_OK;
    }
    esp_media_track_mngr_cfg_t cfg = {
        .max_track_num = RTMP_MAX_TRACKS,
        .use_global_cache = service->src.need_global_cache,
        .global_cache = {
            .cache_size = service->src.cache_size,
        },
    };
    esp_err_t ret = esp_media_track_mngr_create(&cfg, &service->src.mngr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create track manager failed: %s", esp_err_to_name(ret));
        service->src.mngr = NULL;
        return ret;
    }
    ret = esp_media_track_mngr_get_provider(service->src.mngr, &service->src.provider);
    if (ret != ESP_OK) {
        /* Do not keep a manager without provider, the next call would return OK on it */
        ESP_LOGE(TAG, "Get track provider failed: %s", esp_err_to_name(ret));
        esp_media_track_mngr_destroy(service->src.mngr);
        service->src.mngr = NULL;
        memset(&service->src.provider, 0, sizeof(service->src.provider));
    }
    return ret;
}

static int src_stream_cb(rtmp_src_stream_info_t *stream_info, void *ctx)
{
    esp_rtmp_service_t *service = (esp_rtmp_service_t *)ctx;
    if (service == NULL || service->src.mngr == NULL || stream_info == NULL) {
        return -1;
    }
    if (atomic_load(&service->src.stopping)) {
        return 0;
    }
    esp_media_track_info_t info = {0};
    if (stream_info->stream_type == RTMP_STREAM_TYPE_AUDIO) {
        info.id = RTMP_TRACK_AUDIO_ID;
        info.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
        info.info.audio.codec = rtmp_from_audio_codec(stream_info->audio_info.codec);
        info.info.audio.sample_rate = stream_info->audio_info.sample_rate;
        info.info.audio.bits_per_sample = stream_info->audio_info.bits_per_sample;
        info.info.audio.channel = stream_info->audio_info.channel;
    } else if (stream_info->stream_type == RTMP_STREAM_TYPE_VIDEO) {
        info.id = RTMP_TRACK_VIDEO_ID;
        info.type = ESP_MEDIA_TRACK_TYPE_VIDEO;
        info.info.video.codec = rtmp_from_video_codec(stream_info->video_info.codec);
        info.info.video.width = stream_info->video_info.width;
        info.info.video.height = stream_info->video_info.height;
        info.info.video.fps = stream_info->video_info.fps;
        service->src.video_codec = info.info.video.codec;
    } else {
        return -1;
    }

    uint16_t track_num = 0;
    esp_media_provider_get_track_num(&service->src.provider, &track_num);
    for (uint16_t i = 0; i < track_num; i++) {
        esp_media_track_info_t old = {0};
        if (esp_media_provider_get_track_info(&service->src.provider, i, &old) == ESP_OK && old.id == info.id) {
            /* update_track waits for a control node. src stop aborts the manager,
             * and that abort wakes this wait. */
            return esp_media_track_mngr_update_track(service->src.mngr, i, &info) == ESP_OK ? 0 : -1;
        }
    }

    size_t cache_size = (info.type == ESP_MEDIA_TRACK_TYPE_AUDIO) ?
                        service->src.audio_cache_size : service->src.video_cache_size;
    esp_media_track_mngr_track_cfg_t track_cfg = {
        .info = info,
        .cache_cfg = {
            .cache_type = ESP_MEDIA_TRACK_CACHE_INTERNAL,
            .track_cache = {
                .cache_size = cache_size,
                .addr_align = RTMP_DEFAULT_ALIGNMENT,
            },
        },
    };
    esp_err_t ret = esp_media_track_mngr_add_track(service->src.mngr, &track_cfg);
    return ret == ESP_OK ? 0 : -1;
}

esp_err_t rtmp_src_on_start(esp_rtmp_service_t *service)
{
    if (service->url == NULL || service->src.handle != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = rtmp_src_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    // A new source can have fewer tracks. Keep the linked provider and
    // cache mode but discard metadata from the stopped session.
    ret = esp_media_track_mngr_reset(service->src.mngr);
    if (ret != ESP_OK) {
        return ret;
    }
    atomic_store(&service->src.stopping, false);
    service->src.video_wait_key = false;
    service->src.drop_count = 0;
    media_lib_thread_cfg_t thread_cfg = {0};
    rtmp_get_media_thread_cfg(service, ESP_RTMP_SERVICE_SRC_TASK_NAME, &thread_cfg);
    media_lib_tls_cfg_t *ssl_cfg = NULL;
    if (rtmp_url_is_secure(service->url)) {
        rtmp_client_tls_prepare(&service->ssl_cfg.client);
        ssl_cfg = &service->ssl_cfg.client;
    }
    rtmp_src_cfg_t src_cfg = {
        .url = service->url,
        .chunk_size = service->chunk_size == 0 ? RTMP_DEFAULT_CHUNK_SIZE : service->chunk_size,
        .thread_cfg = thread_cfg,
        .ssl_cfg = ssl_cfg,
        .stream_cb = src_stream_cb,
        .data_cb = src_data_cb,
        .event_cb = rtmp_service_protocol_event,
        .ctx = service,
    };
    service->src.handle = esp_rtmp_src_open(&src_cfg);
    if (service->src.handle == NULL) {
        return ESP_FAIL;
    }
    ret = rtmp_media_err_to_esp(esp_rtmp_src_connect(service->src.handle));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "RTMP src start failed: %s", esp_err_to_name(ret));
        (void)rtmp_src_on_stop(service);
    }
    return ret;
}

esp_err_t rtmp_src_on_stop(esp_rtmp_service_t *service)
{
    /* A metadata callback can be waiting for a free control node. Abort
       before joining the receiver, after closing admission to callbacks. */
    atomic_store(&service->src.stopping, true);
    esp_err_t abort_ret = service->src.mngr ? esp_media_track_write_abort(service->src.mngr) : ESP_OK;
    if (service->src.handle != NULL) {
        esp_err_t ret = rtmp_media_err_to_esp(esp_rtmp_src_close(service->src.handle));
        if (ret != ESP_OK) {
            return ret;
        }
        service->src.handle = NULL;
    }
    clear_video_config(&service->src);
    return abort_ret;
}

esp_err_t rtmp_src_get_provider(esp_rtmp_service_t *service, esp_media_stream_id_t stream,
                                esp_media_provider_t *out_provider)
{
    if (service == NULL || out_provider == NULL || stream != ESP_MEDIA_DEFAULT_STREAM) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = rtmp_src_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    *out_provider = service->src.provider;
    return ESP_OK;
}

esp_err_t rtmp_src_set_request(esp_rtmp_service_t *service, esp_media_stream_id_t stream,
                               const esp_media_service_request_t *request)
{
    if (service == NULL || request == NULL || stream != ESP_MEDIA_DEFAULT_STREAM) {
        return ESP_ERR_INVALID_ARG;
    }
    service->src.need_global_cache = request->need_global_cache;
    esp_err_t ret = rtmp_src_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_media_track_mngr_set_global_cache(service->src.mngr, request->need_global_cache,
                                                service->src.cache_size);
    if (ret != ESP_OK) {
        return ret;
    }
    return esp_media_track_mngr_get_provider(service->src.mngr, &service->src.provider);
}
