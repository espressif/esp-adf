/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_media_track.h"
#include "esp_sip_service_priv.h"

static const char *TAG = "SIP_DOWN";

static uint32_t next_pts(esp_sip_service_t *service, uint32_t *track_pts, uint32_t frame_duration_ms)
{
    if (frame_duration_ms > 0) {
        uint32_t pts = *track_pts;
        *track_pts += frame_duration_ms;
        return pts;
    }
    int64_t elapsed_us = esp_timer_get_time() - service->downlink.start_time_us;
    if (elapsed_us < 0) {
        elapsed_us = 0;
    }
    return (uint32_t)(elapsed_us / 1000);
}

static bool is_early_media(esp_sip_service_t *service)
{
    /* call_state is written by the event thread under the service lock. */
    if (sip_service_lock(service) != ESP_OK) {
        return false;
    }
    bool early = service->call_state == SIP_CALL_OUTGOING;
    sip_service_unlock(service);
    return early;
}

static esp_err_t downlink_lock(esp_sip_service_t *service)
{
    if (service->downlink.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return media_lib_mutex_lock(service->downlink.lock, MEDIA_LIB_MAX_LOCK_TIME) == 0 ? ESP_OK : ESP_FAIL;
}

static void downlink_unlock(esp_sip_service_t *service)
{
    media_lib_mutex_unlock(service->downlink.lock);
}

static esp_err_t add_track(esp_sip_service_t *service, const esp_media_track_info_t *info)
{
    size_t cache_size = (info->type == ESP_MEDIA_TRACK_TYPE_AUDIO) ? service->downlink.audio_cache_size
                                                                   : service->downlink.video_cache_size;
    esp_media_track_mngr_track_cfg_t track_cfg = {
        .info = *info,
        .cache_cfg = {
            .cache_type = ESP_MEDIA_TRACK_CACHE_INTERNAL,
            .track_cache = {
                .cache_size = cache_size,
                .addr_align = SIP_DEFAULT_ALIGNMENT,
            },
        },
    };
    return esp_media_track_mngr_add_track(service->downlink.mngr, &track_cfg);
}

/**
 * @brief  Create the downlink track once the peer media session starts
 *
 *         The SIP stack negotiates codecs in its SDP before any media flows and
 *         offers no per-stream codec callback, so the track is built from the
 *         codec resolved at start. SIP is symmetric, so it matches the uplink.
 *
 *         Call sip_downlink_prepare_call() once per call before adding tracks.
 *         FreeSWITCH and similar proxies send 183 Session Progress with SDP
 *         (early media) before 200 OK. RTP starts on SESSION_BEGIN, not on
 *         CALL_ANSWERED.
 *
 *         Early media carries the ringback tone, so its audio is played, but
 *         its video is left out: RFC 3960 asks for no video there and peers
 *         tend to send a frame size that differs from the one the call itself
 *         uses, which would cost a decoder and renderer rebuild on 200 OK.
 *
 *         Called with downlink.lock held.
 */
static esp_err_t session_begin_locked(esp_sip_service_t *service, esp_media_track_type_t type)
{
    if (service->downlink.mngr == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        if (service->downlink.audio_track_added || service->acodec == RTC_ACODEC_NULL) {
            return ESP_OK;
        }
        esp_media_track_info_t info = {
            .id = SIP_TRACK_AUDIO_ID,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .info.audio = {
                .codec = sip_acodec_to_fourcc(service->acodec),
                .sample_rate = sip_acodec_sample_rate(service->acodec),
                .channel = 1,
                .bits_per_sample = 16,
            },
        };
        esp_err_t ret = add_track(service, &info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Add audio track failed: %s", esp_err_to_name(ret));
            return ret;
        }
        service->downlink.audio_frame_duration_ms = SIP_AUDIO_FRAME_DURATION_MS;
        service->downlink.audio_track_added = true;
        return ESP_OK;
    }

    if (type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        if (service->downlink.video_track_added || service->vcodec == RTC_VCODEC_NULL) {
            return ESP_OK;
        }
        if (is_early_media(service)) {
            ESP_LOGI(TAG, "Early media: downlink video starts on 200 OK");
            return ESP_OK;
        }
        /* SDP does not carry peer width, height or fps. `vcodec_info` is the
           local capture and must not be copied here. 0 means unknown. */
        esp_media_track_info_t info = {
            .id = SIP_TRACK_VIDEO_ID,
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
            .info.video = {
                .codec = sip_vcodec_to_fourcc(service->vcodec),
                .width = 0,
                .height = 0,
                .fps = 0,
            },
        };
        esp_err_t ret = add_track(service, &info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Add video track failed: %s", esp_err_to_name(ret));
            return ret;
        }
        /* 0 makes next_pts() timestamp from the arrival clock. A fixed step
           would drift against the audio as soon as the peer's rate differs. */
        service->downlink.video_frame_duration_ms = 0;
        service->downlink.video_track_added = true;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

static void reset_locked(esp_sip_service_t *service)
{
    if (service->downlink.mngr == NULL) {
        return;
    }
    /* Tracks are re-added per call, so drop the previous ones entirely. */
    (void)esp_media_track_mngr_reset(service->downlink.mngr);
    service->downlink.audio_track_added = false;
    service->downlink.video_track_added = false;
    service->downlink.audio_pts = 0;
    service->downlink.video_pts = 0;
    service->downlink.audio_frame_duration_ms = 0;
    service->downlink.video_frame_duration_ms = 0;
    service->downlink.need_reset = false;
    service->downlink.prepared = false;
    service->downlink.start_time_us = esp_timer_get_time();
}

static void prepare_call_locked(esp_sip_service_t *service)
{
    if (service->downlink.mngr == NULL || service->downlink.prepared) {
        return;
    }
    /* Once per call. Audio then video must not zero the other track's PTS. */
    if (service->downlink.need_reset) {
        reset_locked(service);
    } else {
        /* Drain leftover frames and clear abort so 183 early media / this call
         * can write; within one call the tracks are kept. */
        (void)esp_media_track_clear_abort(service->downlink.mngr);
        service->downlink.audio_pts = 0;
        service->downlink.video_pts = 0;
        service->downlink.start_time_us = esp_timer_get_time();
    }
    service->downlink.prepared = true;
}

static int receive_audio_locked(esp_sip_service_t *service, unsigned char *data, int len)
{
    if (service->downlink.mngr == NULL) {
        return -1;
    }
    if (!service->downlink.audio_track_added) {
        prepare_call_locked(service);
        if (session_begin_locked(service, ESP_MEDIA_TRACK_TYPE_AUDIO) != ESP_OK) {
            return -1;
        }
    }
    uint32_t pts = next_pts(service, &service->downlink.audio_pts, service->downlink.audio_frame_duration_ms);
    esp_media_frame_t frame = {
        .track_id = SIP_TRACK_AUDIO_ID,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = data,
        .size = (size_t)len,
        .pts = pts,
        .dts = pts,
    };
    return esp_media_track_write_frame(service->downlink.mngr, &frame, 0) == ESP_OK ? 0 : -1;
}

static int receive_video_locked(esp_sip_service_t *service, unsigned char *data, int len)
{
    if (service->downlink.mngr == NULL) {
        return -1;
    }
    if (!service->downlink.video_track_added) {
        if (is_early_media(service)) {
            /* Dropped on purpose, so report it as consumed. */
            return 0;
        }
        prepare_call_locked(service);
        if (session_begin_locked(service, ESP_MEDIA_TRACK_TYPE_VIDEO) != ESP_OK) {
            return -1;
        }
    }
    uint32_t pts = next_pts(service, &service->downlink.video_pts, service->downlink.video_frame_duration_ms);
    esp_media_frame_t frame = {
        .track_id = SIP_TRACK_VIDEO_ID,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = data,
        .size = (size_t)len,
        .pts = pts,
        .dts = pts,
    };
    /* Never block the protocol thread: a sink that cannot keep up applies back
       pressure here, and deciding which frames to sacrifice belongs to the sink,
       which is the only side that knows the codec. */
    return esp_media_track_write_frame(service->downlink.mngr, &frame, 0) == ESP_OK ? 0 : -1;
}

esp_err_t sip_downlink_ensure_mngr(esp_sip_service_t *service)
{
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (service->downlink.lock == NULL &&
        (media_lib_mutex_create(&service->downlink.lock) != 0 || service->downlink.lock == NULL)) {
        service->downlink.lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (service->downlink.mngr != NULL) {
        return ESP_OK;
    }
    esp_media_track_mngr_cfg_t cfg = {
        .max_track_num = SIP_MAX_TRACKS,
        .use_global_cache = service->downlink.need_global_cache,
        .global_cache = {
            .cache_size = service->downlink.audio_cache_size + service->downlink.video_cache_size,
        },
    };
    esp_err_t ret = esp_media_track_mngr_create(&cfg, &service->downlink.mngr);
    if (ret != ESP_OK) {
        return ret;
    }
    return esp_media_track_mngr_get_provider(service->downlink.mngr, &service->downlink.provider);
}

esp_err_t sip_downlink_get_provider(esp_sip_service_t *service, esp_media_stream_id_t stream,
                                    esp_media_provider_t *out_provider)
{
    if (service == NULL || out_provider == NULL || stream != ESP_SIP_SERVICE_STREAM_DOWNLINK) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = sip_downlink_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = downlink_lock(service);
    if (ret != ESP_OK) {
        return ret;
    }
    *out_provider = service->downlink.provider;
    downlink_unlock(service);
    return ESP_OK;
}

esp_err_t sip_downlink_set_request(esp_sip_service_t *service, esp_media_stream_id_t stream,
                                   const esp_media_service_request_t *request)
{
    if (service == NULL || request == NULL || stream != ESP_SIP_SERVICE_STREAM_DOWNLINK) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = sip_downlink_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = downlink_lock(service);
    if (ret != ESP_OK) {
        return ret;
    }
    service->downlink.need_global_cache = request->need_global_cache;
    size_t cache_size = service->downlink.audio_cache_size + service->downlink.video_cache_size;
    ret = esp_media_track_mngr_set_global_cache(service->downlink.mngr, request->need_global_cache, cache_size);
    if (ret == ESP_OK) {
        ret = esp_media_track_mngr_get_provider(service->downlink.mngr, &service->downlink.provider);
    }
    downlink_unlock(service);
    return ret;
}

esp_err_t sip_downlink_session_begin(esp_sip_service_t *service, esp_media_track_type_t type)
{
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = downlink_lock(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = session_begin_locked(service, type);
    downlink_unlock(service);
    return ret;
}

esp_err_t sip_downlink_start(esp_sip_service_t *service)
{
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = sip_downlink_ensure_mngr(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = downlink_lock(service);
    if (ret != ESP_OK) {
        return ret;
    }
    /* The manager is created before any link and set_request may have run
     * before set_cache_size, so apply the current global cache mode and size
     * on every start (including stop -> start without re-linking). */
    size_t cache_size = service->downlink.audio_cache_size + service->downlink.video_cache_size;
    ret = esp_media_track_mngr_set_global_cache(service->downlink.mngr, service->downlink.need_global_cache,
                                                cache_size);
    if (ret == ESP_OK) {
        reset_locked(service);
    }
    downlink_unlock(service);
    return ret;
}

void sip_downlink_end_call(esp_sip_service_t *service)
{
    if (service == NULL || downlink_lock(service) != ESP_OK) {
        return;
    }
    /* Resetting here would pull the tracks out from under a player that is
     * still draining, so only mark it and let the next call do the work.
     * The track flags stay set, so a late RTP frame of the finished call is
     * written to the aborted tracks and rejected there, and it can no longer
     * interleave with the reset done by the next call. */
    service->downlink.need_reset = true;
    service->downlink.prepared = false;
    downlink_unlock(service);
}

void sip_downlink_prepare_call(esp_sip_service_t *service)
{
    if (service == NULL || downlink_lock(service) != ESP_OK) {
        return;
    }
    prepare_call_locked(service);
    downlink_unlock(service);
}

void sip_downlink_abort(esp_sip_service_t *service)
{
    if (service == NULL || downlink_lock(service) != ESP_OK) {
        return;
    }
    if (service->downlink.mngr != NULL) {
        (void)esp_media_track_write_abort(service->downlink.mngr);
    }
    downlink_unlock(service);
}

void sip_downlink_destroy(esp_sip_service_t *service)
{
    if (service == NULL) {
        return;
    }
    if (service->downlink.mngr != NULL) {
        esp_media_track_mngr_destroy(service->downlink.mngr);
        service->downlink.mngr = NULL;
        memset(&service->downlink.provider, 0, sizeof(service->downlink.provider));
    }
    if (service->downlink.lock != NULL) {
        media_lib_mutex_destroy(service->downlink.lock);
        service->downlink.lock = NULL;
    }
}

/* The lock is held across the lazy track creation and the write, so neither
 * can interleave with the event thread building or resetting the tracks. The
 * write never blocks, so the hold time stays short. */
int sip_downlink_receive_audio(unsigned char *data, int len, void *ctx)
{
    esp_sip_service_t *service = (esp_sip_service_t *)ctx;
    if (service == NULL || data == NULL || len <= 0 || downlink_lock(service) != ESP_OK) {
        return -1;
    }
    int ret = receive_audio_locked(service, data, len);
    downlink_unlock(service);
    return ret;
}

int sip_downlink_receive_video(unsigned char *data, int len, void *ctx)
{
    esp_sip_service_t *service = (esp_sip_service_t *)ctx;
    if (service == NULL || data == NULL || len <= 0 || downlink_lock(service) != ESP_OK) {
        return -1;
    }
    int ret = receive_video_locked(service, data, len);
    downlink_unlock(service);
    return ret;
}

/**
 * @brief  Report a received out-of-band DTMF digit
 *
 *         The stack delivers DTMF through the audio channel as a "DTMF-<id>"
 *         string, so it is published as an event instead of being written into
 *         the audio track.
 */
int sip_downlink_receive_dtmf(unsigned char *data, int len, void *ctx)
{
    esp_sip_service_t *service = (esp_sip_service_t *)ctx;
    if (service == NULL || data == NULL || len <= 0) {
        return -1;
    }
    /* Only a stack-local copy is built here, so no lock is needed. */
    esp_sip_service_dtmf_payload_t payload = {0};
    size_t copy_len = (size_t)len;
    if (copy_len >= sizeof(payload.dtmf)) {
        copy_len = sizeof(payload.dtmf) - 1;
    }
    memcpy(payload.dtmf, data, copy_len);
    payload.dtmf[copy_len] = '\0';

    esp_err_t ret = sip_service_publish_event(service, ESP_SIP_SERVICE_EVENT_DTMF_RECEIVED, &payload,
                                              sizeof(payload));
    return ret == ESP_OK ? 0 : -1;
}
