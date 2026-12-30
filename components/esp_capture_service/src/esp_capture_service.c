/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_capture.h"
#include "esp_log.h"
#include "esp_muxer_default.h"
#include "esp_service_scheduler.h"
#include "esp_capture_service_priv.h"
#include "esp_capture_service_path.h"
#include "esp_capture_service_setup.h"
#include "capture_service_err.h"

#define ESP_CAPTURE_SERVICE_STORAGE_SLICE_MS  600000
#define ESP_CAPTURE_SERVICE_POLL_STEP_MS      10
#define ESP_CAPTURE_SERVICE_WAIT_FOREVER      UINT32_MAX
#define SW_ENCODER_STACK_SIZE                 (40 * 1024)

static const char *TAG = "CAPTURE_SERVICE";

static esp_err_t capture_service_restore_aborted_streams(esp_capture_service_t *service);
static esp_err_t capture_service_start_writers(esp_capture_service_t *service);
static esp_err_t capture_service_setup_pending_storage(esp_capture_service_t *service);
static void destroy_capture(esp_capture_service_t *service);
static void release_service_resources(esp_capture_service_t *service);
static esp_err_t copy_last_storage_url(capture_stream_t *stream, char *buf, size_t buf_size, char **out_dup);
static int find_track_index_by_stream(const capture_stream_t *stream, esp_capture_stream_type_t stream_type);

static const char *scheduler_names = NULL;
static _Thread_local const esp_capture_service_t *starting_service;

static uint32_t get_default_stack_by_codec(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_CAPTURE_FMT_ID_OPUS:
        case ESP_MUXER_ADEC_ADPCM:
            return SW_ENCODER_STACK_SIZE;
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S31
        case ESP_CAPTURE_FMT_ID_H264:
            /* Software H.264 needs the encoder stack budget used by the video capture example. */
            return SW_ENCODER_STACK_SIZE;
#endif  /* CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S31 */
        default:
            return 0;
    }
}

static uint32_t get_encoder_default_stack(const char *name)
{
    if (starting_service == NULL || name == NULL) {
        return 0;
    }
    bool is_audio = strcmp(name, "aenc_0") == 0 || strcmp(name, "aenc_1") == 0;
    bool is_video = strcmp(name, "venc_0") == 0 || strcmp(name, "venc_1") == 0;
    if (!is_audio && !is_video) {
        return 0;
    }
    /* esp_capture uses *_0 for the first sink and *_1 for all other sinks. */
    esp_capture_stream_type_t stream_type = is_audio ? ESP_CAPTURE_STREAM_TYPE_AUDIO : ESP_CAPTURE_STREAM_TYPE_VIDEO;
    const char *first_name = is_audio ? "aenc_0" : "venc_0";
    const char *other_name = is_audio ? "aenc_1" : "venc_1";
    uint32_t max_stack = 0;
    for (uint16_t i = 0; i < starting_service->stream_num; i++) {
        const capture_stream_t *stream = &starting_service->streams[i];
        if (!stream->configured || strcmp(name, i == 0 ? first_name : other_name) != 0) {
            continue;
        }
        int idx = find_track_index_by_stream(stream, stream_type);
        if (idx < 0) {
            continue;
        }
        esp_media_codec_fourcc_t codec = is_audio ? stream->tracks[idx].info.audio.codec
                                                  : stream->tracks[idx].info.video.codec;
        uint32_t stack = get_default_stack_by_codec(codec);
        if (stack > max_stack) {
            max_stack = stack;
        }
    }
    return max_stack;
}

static void capture_service_scheduler(const char *thread_name,
                                      esp_capture_thread_schedule_cfg_t *schedule_cfg)
{
    if (schedule_cfg == NULL) {
        return;
    }
    esp_service_thread_cfg_t default_cfg = {
        .stack_size = schedule_cfg->stack_size,
        .priority = schedule_cfg->priority,
        .core_id = schedule_cfg->core_id,
        .is_ext = schedule_cfg->stack_in_ext,
    };
#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_FREERTOS_UNICORE
    /* CSI and DSI share the DW-GDMA interrupt group. Register the camera
       interrupt on the core starting the display + capture pair. The app
       scheduler can still override this default. */
    if (thread_name && (strcmp(thread_name, "venc_0") == 0 || strcmp(thread_name, "vid_src") == 0)) {
        default_cfg.core_id = xPortGetCoreID();
    }
#endif  /* CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_FREERTOS_UNICORE */
#if CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_FREERTOS_UNICORE
    /* Keep software encoding off the core that must drain the microphone and DVP queues. */
    if (thread_name && (strcmp(thread_name, "venc_0") == 0 || strcmp(thread_name, "venc_1") == 0)) {
        default_cfg.core_id = 1;
    }
#endif  /* CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_FREERTOS_UNICORE */
    /* Some software codecs need more stack than the capture core default. Applications can still override this. */
    uint32_t codec_stack = get_encoder_default_stack(thread_name);
    if (default_cfg.stack_size < codec_stack) {
        default_cfg.stack_size = codec_stack;
    }
    esp_service_thread_cfg_t out_cfg = default_cfg;
    esp_service_thread_request_t request = {
        .service_name = scheduler_names ? scheduler_names : ESP_CAPTURE_SERVICE_SCHEDULER_NAME,
        .thread_name = thread_name,
    };
    esp_err_t ret = esp_service_scheduler_get_thread_cfg(&request, &default_cfg, &out_cfg);
    if (ret != ESP_OK) {
        return;
    }
    schedule_cfg->stack_size = out_cfg.stack_size;
    schedule_cfg->priority = out_cfg.priority;
    schedule_cfg->core_id = (out_cfg.core_id < 0) ? 0 : (uint8_t)out_cfg.core_id;
    schedule_cfg->stack_in_ext = out_cfg.is_ext;
}

static esp_err_t media_get_provider(esp_service_t *media, esp_media_stream_id_t stream,
                                    esp_media_provider_t *out_provider)
{
    return esp_capture_service_get_provider((esp_capture_service_t *)media, stream, out_provider);
}

/* Runs from on_start. On failure esp_service enters ERROR. Stop returns it to
   INITIALIZED so start can be retried. Re-applying setup also works from ERROR
   and resets the streams, but start still needs that stop first. */
static esp_err_t capture_service_start_writers(esp_capture_service_t *service)
{
    esp_err_t ret = capture_service_restore_aborted_streams(service);
    if (ret != ESP_OK) {
        return ret;
    }
    /* Sink muxers are added lazily right before the capture starts. This lets the
       application change muxer type / storage URL any number of times while the
       service is stopped, because `esp_capture_sink_add_muxer()` can only run
       before `esp_capture_start()`. */
    ret = capture_service_setup_pending_storage(service);
    if (ret != ESP_OK) {
        return ret;
    }
    /* esp_capture creates its worker threads during start; bind the shared
       scheduler hook to this instance so they get this instance's thread policy. */
    scheduler_names = service->media.base.name;
    /* The path manager queries the scheduler synchronously on the starting task. */
    const esp_capture_service_t *previous = starting_service;
    starting_service = service;
    esp_capture_err_t start_ret = esp_capture_start(service->capture);
    starting_service = previous;
    return capture_err_to_esp(start_ret);
}

static esp_err_t media_set_request(esp_service_t *base, esp_media_stream_id_t stream,
                                   const esp_media_service_request_t *request)
{
    esp_capture_service_t *service = (esp_capture_service_t *)base;
    if (service == NULL || request == NULL || stream >= service->max_stream_num) {
        return ESP_ERR_INVALID_ARG;
    }
    if (base->state == ESP_SERVICE_STATE_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }
    if (service->streams == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    service->streams[stream].use_global_cache = request->need_global_cache;
    return ESP_OK;
}

static esp_err_t media_get_role(esp_service_t *base, esp_media_role_t *out_role)
{
    esp_capture_service_t *service = (esp_capture_service_t *)base;
    if (out_role == NULL || service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!service->configured) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_role = ESP_MEDIA_ROLE_SRC;
    return ESP_OK;
}

static const char *muxer_extension(esp_muxer_type_t muxer_type)
{
    switch (muxer_type) {
        default:
        case ESP_MUXER_TYPE_MP4:
            return "mp4";
        case ESP_MUXER_TYPE_TS:
            return "ts";
        case ESP_MUXER_TYPE_FLV:
            return "flv";
        case ESP_MUXER_TYPE_WAV:
            return "wav";
        case ESP_MUXER_TYPE_CAF:
            return "caf";
        case ESP_MUXER_TYPE_OGG:
            return "ogg";
    }
}

/* Runs on the muxer thread when a recording (or a new slice) opens.
   storage_dir is fixed at setup. storage_url may be replaced at the same time,
   so it is copied under url_lock. That lock also publishes last_storage_url. */
static int storage_url_pattern(esp_muxer_slice_info_t *info, void *ctx)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (info == NULL || info->file_path == NULL || info->len <= 0 || stream == NULL || stream->service == NULL) {
        return -1;
    }
    size_t path_size = (size_t)info->len;
    bool manual = false;
    bool truncated = false;
    portMUX_TYPE *lock = &stream->service->url_lock;
    int slice_index = 0;
    taskENTER_CRITICAL(lock);
    slice_index = stream->next_slice_index;
    if (stream->storage_url != NULL) {
        if (esp_capture_service_make_slice_url(stream->storage_url,
                                               muxer_extension(stream->muxer.muxer_type),
                                               slice_index,
                                               info->file_path,
                                               info->len) != 0) {
            truncated = true;
        } else {
            manual = true;
            stream->next_slice_index = slice_index + 1;
        }
    }
    taskEXIT_CRITICAL(lock);
    if (truncated) {
        ESP_LOGE(TAG, "Storage path does not fit the muxer path buffer (%d bytes)", info->len);
        info->file_path[0] = '\0';
        return -1;
    }
    if (!manual && stream->storage_dir == NULL) {
        return -1;
    }
    if (!manual) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct tm timeinfo = {0};
        localtime_r(&tv.tv_sec, &timeinfo);
        char time_str[32];
        strftime(time_str, sizeof(time_str), "%Y%m%d%H%M%S", &timeinfo);
        int n = snprintf(info->file_path, path_size, "%s/%s.%s", stream->storage_dir, time_str,
                         muxer_extension(stream->muxer.muxer_type));
        if (n < 0 || (size_t)n >= path_size) {
            ESP_LOGE(TAG, "Storage path does not fit the muxer path buffer (%d bytes)", info->len);
            info->file_path[0] = '\0';
            return -1;
        }
    }
    char *url = strdup(info->file_path);
    if (url != NULL) {
        taskENTER_CRITICAL(lock);
        char *old = stream->last_storage_url;
        stream->last_storage_url = url;
        taskEXIT_CRITICAL(lock);
        free(old);
    }
    return 0;
}

static esp_err_t guess_muxer_type(const char *url, esp_muxer_type_t *out_type)
{
    if (out_type == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *ext = url ? strrchr(url, '.') : ".mp4";
    if (!ext) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (strcasecmp(ext, ".mp4") == 0) {
        *out_type = ESP_MUXER_TYPE_MP4;
    } else if (strcasecmp(ext, ".ts") == 0) {
        *out_type = ESP_MUXER_TYPE_TS;
    } else if (strcasecmp(ext, ".flv") == 0) {
        *out_type = ESP_MUXER_TYPE_FLV;
    } else if (strcasecmp(ext, ".wav") == 0) {
        *out_type = ESP_MUXER_TYPE_WAV;
    } else if (strcasecmp(ext, ".caf") == 0) {
        *out_type = ESP_MUXER_TYPE_CAF;
    } else if (strcasecmp(ext, ".ogg") == 0) {
        *out_type = ESP_MUXER_TYPE_OGG;
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static bool support_streaming(esp_muxer_type_t muxer_type)
{
    switch (muxer_type) {
        case ESP_MUXER_TYPE_TS:
        case ESP_MUXER_TYPE_FLV:
            return true;
        default:
            return false;
    }
}

/* Resolve the container a pending stream will be bound to, without side effects.
   Run for every pending stream before any muxer is added, so a stream with an
   unusable container type fails start before other streams get bound. */
static esp_err_t resolve_storage_muxer_type(const capture_stream_t *stream, esp_muxer_type_t *out_type)
{
    esp_muxer_type_t muxer_type = stream->muxer.muxer_type;
    if (muxer_type == ESP_CAPTURE_SERVICE_MUXER_NONE) {
        esp_err_t ret = guess_muxer_type(stream->storage_url, &muxer_type);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Cannot infer muxer type from storage URL");
            return ret;
        }
    }
    switch (muxer_type) {
        case ESP_MUXER_TYPE_MP4:
        case ESP_MUXER_TYPE_TS:
        case ESP_MUXER_TYPE_FLV:
        case ESP_MUXER_TYPE_WAV:
        case ESP_MUXER_TYPE_CAF:
        case ESP_MUXER_TYPE_OGG:
            *out_type = muxer_type;
            return ESP_OK;
        default:
            ESP_LOGE(TAG, "Unsupported muxer type: %x", (int)muxer_type);
            return ESP_ERR_NOT_SUPPORTED;
    }
}

/**
 * @brief  Add and bind the sink muxer for a stream using the current muxer config.
 *
 *         Resolution order for the container type:
 *         1. Use `stream->muxer.muxer_type` when it is already a valid type.
 *         2. Otherwise guess it from `stream->storage_url` extension.
 *         3. Otherwise fall back to the default storage URL extension (mp4).
 *
 *         After the muxer is added:
 *           - `auto_record` enables the muxer immediately (start recording).
 *           - `streaming == false` (or a non-streaming container) disables the
 *             muxer stream output so muxed frames are not exposed to providers.
 *         `storage_pending` stays set until these post-bind settings succeed, so
 *         a retried start re-applies them instead of silently skipping them.
 *
 *         This must run before `esp_capture_start()`, so it is invoked lazily
 *         from `capture_service_start_writers()` for streams marked
 *         `storage_pending`.
 */
static esp_err_t capture_service_setup_storage(capture_stream_t *stream)
{
    if (!stream->storage_configured) {
        esp_muxer_type_t muxer_type = ESP_CAPTURE_SERVICE_MUXER_NONE;
        esp_err_t ret = resolve_storage_muxer_type(stream, &muxer_type);
        if (ret != ESP_OK) {
            return ret;
        }
        union {
            mp4_muxer_config_t  mp4;
            ts_muxer_config_t  ts;
            flv_muxer_config_t  flv;
            wav_muxer_config_t  wav;
            caf_muxer_config_t  caf;
            ogg_muxer_config_t  ogg;
        } muxer_cfg_data = {0};

        esp_capture_muxer_cfg_t muxer_cfg = {
            .base_config = NULL,
            .cfg_size = 0,
        };
        switch (muxer_type) {
            case ESP_MUXER_TYPE_MP4:
                muxer_cfg.base_config = &muxer_cfg_data.mp4.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.mp4);
                break;
            case ESP_MUXER_TYPE_TS:
                muxer_cfg.base_config = &muxer_cfg_data.ts.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.ts);
                break;
            case ESP_MUXER_TYPE_FLV:
                muxer_cfg.base_config = &muxer_cfg_data.flv.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.flv);
                break;
            case ESP_MUXER_TYPE_WAV:
                muxer_cfg.base_config = &muxer_cfg_data.wav.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.wav);
                break;
            case ESP_MUXER_TYPE_CAF:
                muxer_cfg.base_config = &muxer_cfg_data.caf.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.caf);
                break;
            case ESP_MUXER_TYPE_OGG:
                muxer_cfg.base_config = &muxer_cfg_data.ogg.base_config;
                muxer_cfg.cfg_size = sizeof(muxer_cfg_data.ogg);
                break;
            default:
                ESP_LOGE(TAG, "Unsupported muxer type: %x", (int)muxer_type);
                return ESP_ERR_NOT_SUPPORTED;
        }
        muxer_cfg.base_config->muxer_type = muxer_type;
        if (stream->storage_dir != NULL || stream->storage_url != NULL) {
            muxer_cfg.base_config->url_pattern_ex = storage_url_pattern;
        }
        muxer_cfg.base_config->ctx = stream;
        muxer_cfg.base_config->slice_duration = stream->muxer.slice_duration ?
                                                stream->muxer.slice_duration :
                                                ESP_CAPTURE_SERVICE_STORAGE_SLICE_MS;
        muxer_cfg.base_config->ram_cache_size = stream->muxer.ram_cache_size;

        ret = capture_err_to_esp(esp_capture_sink_add_muxer(stream->sink, &muxer_cfg));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Add sink muxer failed: %s", esp_err_to_name(ret));
            return ret;
        }
        stream->storage_configured = true;
        stream->muxer.muxer_type = muxer_type;
    }
    if (stream->muxer.auto_record) {
        esp_err_t ret = capture_err_to_esp(esp_capture_sink_enable_muxer(stream->sink, true));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Enable auto record failed: %s", esp_err_to_name(ret));
            return ret;
        }
    }
    if (stream->muxer.streaming == false || support_streaming(stream->muxer.muxer_type) == false) {
        esp_err_t ret = capture_err_to_esp(esp_capture_sink_disable_stream(stream->sink, ESP_CAPTURE_STREAM_TYPE_MUXER));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Disable muxer streaming failed: %s", esp_err_to_name(ret));
            return ret;
        }
    }
    stream->storage_pending = false;
    return ESP_OK;
}

static esp_err_t capture_service_setup_pending_storage(esp_capture_service_t *service)
{
    if (service == NULL || service->streams == NULL) {
        return ESP_OK;
    }
    /* Pass 1: validate every stream that still needs a muxer, before binding any.
       esp_capture has no API to remove a sink muxer, so a stream bound in pass 2
       stays bound if a later stream fails; such streams are skipped (only their
       post-bind settings are re-applied) when start is retried after stop. */
    for (uint16_t i = 0; i < service->stream_num; i++) {
        capture_stream_t *stream = &service->streams[i];
        if (!stream->storage_pending || stream->storage_configured || stream->sink == NULL) {
            continue;
        }
        esp_muxer_type_t muxer_type = ESP_CAPTURE_SERVICE_MUXER_NONE;
        esp_err_t ret = resolve_storage_muxer_type(stream, &muxer_type);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stream %u storage is not usable", (unsigned)i);
            return ret;
        }
    }
    /* Pass 2: bind muxers and apply post-bind settings */
    for (uint16_t i = 0; i < service->stream_num; i++) {
        capture_stream_t *stream = &service->streams[i];
        if (!stream->storage_pending || stream->sink == NULL) {
            continue;
        }
        esp_err_t ret = capture_service_setup_storage(stream);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stream %u storage setup failed", (unsigned)i);
            return ret;
        }
    }
    return ESP_OK;
}

static esp_capture_stream_type_t track_type_to_stream_type(esp_media_track_type_t type)
{
    if (type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_CAPTURE_STREAM_TYPE_AUDIO;
    }
    if (type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        return ESP_CAPTURE_STREAM_TYPE_VIDEO;
    }
    if (type == ESP_MEDIA_TRACK_TYPE_MUXER) {
        return ESP_CAPTURE_STREAM_TYPE_MUXER;
    }
    return ESP_CAPTURE_STREAM_TYPE_NONE;
}

static int find_track_index_by_stream(const capture_stream_t *stream, esp_capture_stream_type_t stream_type)
{
    for (uint8_t i = 0; i < stream->track_num; i++) {
        if (track_type_to_stream_type(stream->tracks[i].type) == stream_type) {
            return i;
        }
    }
    return -1;
}

static esp_err_t capture_frame_to_media_frame(const capture_stream_t *stream,
                                              const esp_capture_stream_frame_t *capture_frame,
                                              esp_media_frame_t *media_frame)
{
    int track_idx = find_track_index_by_stream(stream, capture_frame->stream_type);
    if (track_idx < 0) {
        return ESP_ERR_NOT_FOUND;
    }
    memset(media_frame, 0, sizeof(*media_frame));
    media_frame->track_id = stream->tracks[track_idx].id;
    media_frame->type = stream->tracks[track_idx].type;
    media_frame->data = capture_frame->data;
    media_frame->size = capture_frame->size;
    media_frame->pts = (int64_t)capture_frame->pts;
    media_frame->dts = media_frame->pts;
    return ESP_OK;
}

static esp_capture_stream_type_t first_stream_type(const capture_stream_t *stream)
{
    if (stream->track_num == 0) {
        return ESP_CAPTURE_STREAM_TYPE_NONE;
    }
    return track_type_to_stream_type(stream->tracks[0].type);
}

static esp_err_t provider_get_track_num(void *ctx, uint16_t *out_num)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (stream == NULL || out_num == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!stream->configured) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_num = stream->track_num;
    return ESP_OK;
}

static esp_err_t provider_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (stream == NULL || out_info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!stream->configured) {
        return ESP_ERR_INVALID_STATE;
    }
    if (index >= stream->track_num) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_info = stream->tracks[index];
    return ESP_OK;
}

static esp_err_t provider_set_event_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (stream == NULL || stream->service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Publish cb and ctx as one pair: abort notification can run concurrently
       from the stop/abort task (see capture_stream_notify_tracks_abort()). */
    taskENTER_CRITICAL(&stream->service->provider_lock);
    stream->event_cb = cb;
    stream->event_ctx = event_ctx;
    taskEXIT_CRITICAL(&stream->service->provider_lock);
    return ESP_OK;
}

static void capture_stream_notify_tracks_abort(capture_stream_t *stream)
{
    /* Test-and-set so concurrent stop/abort paths notify exactly once */
    if (stream == NULL || stream->service == NULL || atomic_exchange(&stream->provider_aborted, true)) {
        return;
    }
    taskENTER_CRITICAL(&stream->service->provider_lock);
    esp_media_provider_event_cb_t event_cb = stream->event_cb;
    void *event_ctx = stream->event_ctx;
    taskEXIT_CRITICAL(&stream->service->provider_lock);
    if (event_cb != NULL) {
        event_cb(ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT, NULL, event_ctx);
    }
}

static esp_err_t capture_stream_abort_provider(capture_stream_t *stream, bool disable_sink)
{
    if (stream == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stream->provider_aborted) {
        return ESP_OK;
    }
    esp_err_t ret = ESP_OK;
    if (disable_sink) {
        if (stream->sink == NULL) {
            return ESP_ERR_INVALID_STATE;
        }
        ret = capture_err_to_esp(esp_capture_sink_enable(stream->sink, ESP_CAPTURE_RUN_MODE_DISABLE));
    }
    capture_stream_notify_tracks_abort(stream);
    return ret;
}

/* Best-effort global cache: try each track in track order and return the first
   frame found. The sink has no peek, so frames of different tracks that are
   ready at the same time are returned in track order, not merged by pts.
   A terminal sink error is returned only when every track rejected the read.
   One empty track (NOT_FOUND) keeps the wait alive for the tracks that are
   still producing. */
static esp_capture_err_t global_cache_try_acquire(capture_stream_t *stream, esp_capture_stream_frame_t *capture_frame)
{
    bool saw_track = false;
    bool saw_not_found = false;
    esp_capture_err_t terminal = ESP_CAPTURE_ERR_OK;
    for (uint8_t i = 0; i < stream->track_num; i++) {
        esp_capture_stream_type_t stream_type = track_type_to_stream_type(stream->tracks[i].type);
        if (stream_type == ESP_CAPTURE_STREAM_TYPE_NONE) {
            continue;
        }
        saw_track = true;
        capture_frame->stream_type = stream_type;
        esp_capture_err_t ret = esp_capture_sink_acquire_frame(stream->sink, capture_frame, true);
        if (ret == ESP_CAPTURE_ERR_OK) {
            return ESP_CAPTURE_ERR_OK;
        }
        if (ret == ESP_CAPTURE_ERR_NOT_FOUND) {
            saw_not_found = true;
        } else if (terminal == ESP_CAPTURE_ERR_OK) {
            terminal = ret;
        }
    }
    if (!saw_track) {
        return ESP_CAPTURE_ERR_INVALID_ARG;
    }
    if (saw_not_found || terminal == ESP_CAPTURE_ERR_OK) {
        return ESP_CAPTURE_ERR_NOT_FOUND;
    }
    return terminal;
}

static inline bool capture_acquire_timed_out(TickType_t start_tick, TickType_t timeout_ticks,
                                             TickType_t *delay)
{
    TickType_t elapsed = xTaskGetTickCount() - start_tick;
    if (elapsed >= timeout_ticks) {
        return true;
    }
    if (timeout_ticks - elapsed < *delay) {
        *delay = timeout_ticks - elapsed;
    }
    return false;
}

/**
 * @brief  Acquire one frame, honoring `timeout_ms` semantics.
 *
 *         The underlying sink API only supports blocking / non-blocking, so a
 *         finite timeout is emulated with a poll loop:
 *           - `timeout_ms == 0`: single non-blocking attempt.
 *           - `timeout_ms == ESP_CAPTURE_SERVICE_WAIT_FOREVER`: block until a
 *             frame is available or the provider is aborted. If the sink rejects
 *             the read outright (stream disabled, capture not started) the error
 *             is returned instead of retrying.
 *           - otherwise: poll every ESP_CAPTURE_SERVICE_POLL_STEP_MS until a
 *             frame arrives, the timeout elapses, or the provider is aborted.
 *
 *         When the linked sink requested a global cache (`need_global_cache`)
 *         and the caller does not pin a track type, all tracks are polled in
 *         track order (frames ready on several tracks at once are not reordered
 *         by pts). The loop always bails out once `provider_aborted` is set
 *         and sleeps between attempts, so it never busy-spins.
 */
static esp_err_t provider_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (stream == NULL || out_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!stream->configured || stream->sink == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    bool global = (stream->use_global_cache && out_frame->type == ESP_MEDIA_TRACK_TYPE_UNKNOWN);
    esp_capture_stream_frame_t capture_frame = {0};

    if (!global) {
        capture_frame.stream_type = track_type_to_stream_type(out_frame->type);
        if (capture_frame.stream_type == ESP_CAPTURE_STREAM_TYPE_NONE) {
            capture_frame.stream_type = first_stream_type(stream);
        }
        if (capture_frame.stream_type == ESP_CAPTURE_STREAM_TYPE_NONE) {
            return ESP_ERR_INVALID_ARG;
        }
    }

    bool forever = (timeout_ms == ESP_CAPTURE_SERVICE_WAIT_FOREVER);
    /* Timeouts are tracked in ticks against the tick counter so the poll step,
       the remaining time and the elapsed time all use the same unit. Round the
       timeout up so a sub-tick timeout still waits at least one tick. */
    TickType_t step_ticks = pdMS_TO_TICKS(ESP_CAPTURE_SERVICE_POLL_STEP_MS);
    if (step_ticks == 0) {
        step_ticks = 1;
    }
    TickType_t timeout_ticks = 0;
    if (!forever) {
        timeout_ticks = (TickType_t)(((uint64_t)timeout_ms * configTICK_RATE_HZ + 999) / 1000);
    }
    TickType_t start_tick = xTaskGetTickCount();
    esp_capture_err_t ret = ESP_CAPTURE_ERR_NOT_FOUND;
    while (true) {
        if (global) {
            ret = global_cache_try_acquire(stream, &capture_frame);
        } else {
            /* Only let the sink block when the caller asked to wait forever; a
               finite timeout must stay responsive to abort. */
            ret = esp_capture_sink_acquire_frame(stream->sink, &capture_frame, !forever);
        }
        if (forever && ret != ESP_CAPTURE_ERR_OK && ret != ESP_CAPTURE_ERR_NOT_FOUND) {
            /* The sink rejected the read without blocking (stream disabled,
               capture not started, ...). Retrying would only spin, so report
               the error instead of waiting forever. The global-cache path uses
               the same rule once every track has rejected the read. */
            break;
        }
        /* A software encoder can release a buffer without producing a picture.
           Return the slot and keep the original deadline. A NULL payload is EOS. */
        if (ret == ESP_CAPTURE_ERR_OK && capture_frame.stream_type == ESP_CAPTURE_STREAM_TYPE_VIDEO &&
            capture_frame.data != NULL && capture_frame.size == 0) {
            ret = esp_capture_sink_release_frame(stream->sink, &capture_frame);
            if (ret != ESP_CAPTURE_ERR_OK) {
                break;
            }
            ret = ESP_CAPTURE_ERR_NOT_FOUND;
        }
        if (ret == ESP_CAPTURE_ERR_OK) {
            esp_err_t map_ret = capture_frame_to_media_frame(stream, &capture_frame, out_frame);
            if (map_ret != ESP_OK) {
                /* No track matches this frame: hand it back so the sink queue does not stall. */
                esp_capture_sink_release_frame(stream->sink, &capture_frame);
            }
            return map_ret;
        }
        if (stream->provider_aborted) {
            ret = ESP_CAPTURE_ERR_INVALID_STATE;
            break;
        }
        if (timeout_ms == 0) {
            ret = ESP_CAPTURE_ERR_TIMEOUT;
            break;
        }
        /* A blocking sink read can return NOT_FOUND immediately, so every path sleeps. */
        TickType_t delay = step_ticks;
        if (!forever && capture_acquire_timed_out(start_tick, timeout_ticks, &delay)) {
            ret = ESP_CAPTURE_ERR_TIMEOUT;
            break;
        }
        vTaskDelay(delay);
    }
    return capture_err_to_esp(ret);
}

static esp_err_t provider_release_frame(void *ctx, esp_media_frame_t *frame)
{
    capture_stream_t *stream = (capture_stream_t *)ctx;
    if (stream == NULL || frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!stream->configured || stream->sink == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_capture_stream_frame_t capture_frame = {
        .stream_type = track_type_to_stream_type(frame->type),
        .pts = frame->pts,
        .data = frame->data,
        .size = frame->size,
    };
    return capture_err_to_esp(esp_capture_sink_release_frame(stream->sink, &capture_frame));
}

static esp_err_t capture_stream_restore_after_abort(capture_stream_t *stream)
{
    if (stream == NULL || !stream->provider_aborted || !stream->enabled || stream->sink == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = capture_err_to_esp(
        esp_capture_sink_enable(stream->sink, ESP_CAPTURE_RUN_MODE_ALWAYS));
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        /* Workaround remove when capture fixed for it */
        ret = ESP_OK;
    }
    if (ret == ESP_OK) {
        stream->provider_aborted = false;
    }
    return ret;
}

static esp_err_t capture_service_restore_aborted_streams(esp_capture_service_t *service)
{
    if (service == NULL || service->streams == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = ESP_OK;
    for (uint16_t j = 0; j < service->stream_num; j++) {
        esp_err_t restore_ret = capture_stream_restore_after_abort(&service->streams[j]);
        if (restore_ret != ESP_OK && ret == ESP_OK) {
            ret = restore_ret;
        }
    }
    return ret;
}

static esp_err_t provider_abort(void *ctx)
{
    return capture_stream_abort_provider((capture_stream_t *)ctx, true);
}

static esp_err_t provider_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    if (out_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    void *buffer = out_frame->data;
    size_t buffer_size = out_frame->size;
    esp_err_t ret = provider_acquire_frame(ctx, out_frame, timeout_ms);
    if (ret != ESP_OK) {
        return ret;
    }
    do {
        if (out_frame->size > buffer_size) {
            ret = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (out_frame->size > 0 && buffer == NULL) {
            ret = ESP_ERR_INVALID_ARG;
            break;
        }
        size_t capture_size = out_frame->size;
        if (capture_size > 0) {
            memcpy(buffer, out_frame->data, capture_size);
        }
        ret = provider_release_frame(ctx, out_frame);
        /* Always hand the caller-owned buffer back, even when release fails, so
           we never leak a capture-owned pointer out of the service. */
        out_frame->data = buffer;
        out_frame->size = capture_size;
        return ret;
    } while (0);
    provider_release_frame(ctx, out_frame);
    out_frame->data = buffer;
    out_frame->size = buffer_size;
    return ret;
}

static esp_err_t capture_service_on_start(esp_service_t *base)
{
    esp_capture_service_t *service = (esp_capture_service_t *)base;
    if (!service->configured || service->capture == NULL) {
        /* Nothing to capture: refuse to enter RUNNING with no capture behind it */
        ESP_LOGE(TAG, "Start rejected: no setup has been applied");
        return ESP_ERR_INVALID_STATE;
    }
    return capture_service_start_writers(service);
}

static esp_err_t capture_service_on_stop(esp_service_t *base)
{
    esp_capture_service_t *service = (esp_capture_service_t *)base;
    if (!service->configured || service->capture == NULL) {
        return ESP_OK;
    }
    if (service->streams != NULL) {
        for (uint16_t j = 0; j < service->stream_num; j++) {
            (void)capture_stream_abort_provider(&service->streams[j], false);
        }
    }
    esp_capture_err_t ret = esp_capture_stop(service->capture);
    /* esp_capture 1.1 returns INVALID_STATE only when already stopped. */
    return ret == ESP_CAPTURE_ERR_INVALID_STATE ? ESP_OK : capture_err_to_esp(ret);
}

static esp_err_t capture_service_on_deinit(esp_service_t *base)
{
    esp_capture_service_t *service = (esp_capture_service_t *)base;
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    destroy_capture(service);
    if (service->deinit_cb != NULL) {
        esp_err_t cb_ret = service->deinit_cb(service, service->user_data);
        if (cb_ret != ESP_OK) {
            /* Keep the callback, streams and scheduler name so destroy can be retried. */
            return cb_ret;
        }
        service->user_data = NULL;
        service->deinit_cb = NULL;
    }
    /* The base service frees its name after on_deinit returns success. */
    if (scheduler_names == service->media.base.name) {
        scheduler_names = NULL;
    }
    release_service_resources(service);
    return ESP_OK;
}

static esp_err_t capture_service_find_stream(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                             capture_stream_t **out_stream)
{
    if (service == NULL || out_stream == NULL || stream >= service->max_stream_num) {
        return ESP_ERR_INVALID_ARG;
    }
    if (service->streams == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    capture_stream_t *stream_state = &service->streams[stream];
    if (!stream_state->configured) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_stream = stream_state;
    return ESP_OK;
}

static void destroy_stream(capture_stream_t *stream)
{
    /* The slot address is the ctx of any provider linked to this stream and the
       link survives a re-apply, so keep the link-scoped fields. */
    esp_media_provider_event_cb_t event_cb = stream->event_cb;
    void *event_ctx = stream->event_ctx;
    bool use_global_cache = stream->use_global_cache;
    char *storage_url = NULL;
    char *storage_dir = stream->storage_dir;
    char *last_url = NULL;
    if (stream->service != NULL) {
        taskENTER_CRITICAL(&stream->service->url_lock);
        storage_url = stream->storage_url;
        last_url = stream->last_storage_url;
        stream->storage_url = NULL;
        stream->last_storage_url = NULL;
        taskEXIT_CRITICAL(&stream->service->url_lock);
    } else {
        storage_url = stream->storage_url;
        last_url = stream->last_storage_url;
    }
    free(storage_url);
    free(storage_dir);
    free(last_url);
    memset(stream, 0, sizeof(*stream));
    stream->event_cb = event_cb;
    stream->event_ctx = event_ctx;
    stream->use_global_cache = use_global_cache;
}

static void destroy_capture(esp_capture_service_t *service)
{
    if (service->capture != NULL) {
        esp_capture_stop(service->capture);
    }
    if (service->streams != NULL) {
        for (uint16_t i = 0; i < service->stream_num; i++) {
            destroy_stream(&service->streams[i]);
        }
    }
    if (service->capture != NULL) {
        esp_capture_close(service->capture);
        service->capture = NULL;
    }
    service->configured = false;
    service->audio_src = NULL;
    service->video_src = NULL;
}

static void release_service_resources(esp_capture_service_t *service)
{
    free(service->streams);
    service->streams = NULL;
    service->stream_num = 0;
}

esp_err_t capture_service_teardown(esp_capture_service_t *service)
{
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(ESP_SERVICE_BASE(service), &state) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }
    if (state != ESP_SERVICE_STATE_INITIALIZED && state != ESP_SERVICE_STATE_ERROR &&
        state != ESP_SERVICE_STATE_PAUSED) {
        return ESP_ERR_INVALID_STATE;
    }
    destroy_capture(service);
    return ESP_OK;
}

esp_err_t esp_capture_service_create(const esp_capture_service_cfg_t *cfg, esp_capture_service_t **out_service)
{
    if (cfg == NULL || out_service == NULL || cfg->max_stream_num == 0) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid create arguments");
    }
    esp_capture_service_t *service = calloc(1, sizeof(*service));
    if (service == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NO_MEM, "Allocate service failed");
    }
    service->max_stream_num = cfg->max_stream_num;
    /* Stream slots live as long as the service: their addresses are handed out
       as provider ctx, so re-applying setup must not reallocate them. */
    service->streams = calloc(cfg->max_stream_num, sizeof(capture_stream_t));
    if (service->streams == NULL) {
        release_service_resources(service);
        free(service);
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NO_MEM, "Allocate service resources failed");
    }
    portMUX_INITIALIZE(&service->provider_lock);
    portMUX_INITIALIZE(&service->url_lock);
    service->stream_num = cfg->max_stream_num;
    static const esp_media_service_ops_t s_media_ops = {
        .get_role = media_get_role,
        .get_provider = media_get_provider,
        .set_provider = NULL,
        .set_request = media_set_request,
    };
    static const esp_service_ops_t s_service_ops = {
        .on_deinit = capture_service_on_deinit,
        .on_start = capture_service_on_start,
        .on_stop = capture_service_on_stop,
    };

    // TODO only support one service currently
    esp_media_service_config_t media_cfg = {
        .name = cfg->name ? cfg->name : ESP_CAPTURE_SERVICE_NAME,
        .service_ops = &s_service_ops,
        .media_ops = &s_media_ops,
    };
    esp_err_t ret = esp_media_service_init(&service->media, &media_cfg);
    if (ret != ESP_OK) {
        release_service_resources(service);
        free(service);
        CAPTURE_SERVICE_RET_FOR(ret, "Initialize media service failed");
    }
    /* esp_capture has one process-wide scheduler hook. The name is re-bound to
       the instance being started (see capture_service_start_writers()) and is
       cleared in on_deinit so it never outlives the instance that owns it. */
    scheduler_names = service->media.base.name;
    esp_capture_err_t capt_ret = esp_capture_set_thread_scheduler(capture_service_scheduler);
    if (capt_ret != ESP_CAPTURE_ERR_OK) {
        /* on_deinit releases the stream slots and the storage lock */
        esp_media_service_deinit(&service->media.base);
        free(service);
        CAPTURE_SERVICE_RET_FOR(capture_err_to_esp(capt_ret), "Set scheduler failed");
    }
    *out_service = service;
    return ESP_OK;
}

esp_err_t esp_capture_service_destroy(esp_capture_service_t *service)
{
    if (service == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid service");
    }
    /* Only ESP_OK frees the handle. A deinit error leaves the instance for retry. */
    esp_err_t ret = esp_media_service_deinit(&service->media.base);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s:%d Deinitialize media service failed", __func__, __LINE__);
        return ret;
    }
    free(service);
    return ESP_OK;
}

esp_err_t esp_capture_service_set_deinit_cb(esp_capture_service_t *service,
                                            esp_capture_service_deinit_cb_t deinit_cb,
                                            void *user_data)
{
    if (service == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid service");
    }
    service->deinit_cb = deinit_cb;
    service->user_data = user_data;
    return ESP_OK;
}

static bool service_is_running(esp_capture_service_t *service)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(ESP_SERVICE_BASE(service), &state) != ESP_OK) {
        return false;
    }
    return state == ESP_SERVICE_STATE_RUNNING;
}

esp_err_t esp_capture_service_set_audio_src_fixed_caps(esp_capture_service_t *service,
                                                       const esp_capture_audio_info_t *fixed_caps)
{
    if (service == NULL || fixed_caps == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid fixed caps");
    }
    if (service_is_running(service)) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Service is running");
    }
    if (service->audio_src == NULL || service->audio_src->set_fixed_caps == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_FOUND, "Audio source unavailable");
    }
    CAPTURE_SERVICE_RET_CHK(capture_err_to_esp(service->audio_src->set_fixed_caps(service->audio_src, fixed_caps)),
            "Set fixed caps failed");
    return ESP_OK;
}

esp_err_t esp_capture_service_set_video_src_fixed_caps(esp_capture_service_t *service,
                                                       const esp_capture_video_info_t *fixed_caps)
{
    if (service == NULL || fixed_caps == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid fixed caps");
    }
    if (service_is_running(service)) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Service is running");
    }
    if (service->video_src == NULL || service->video_src->set_fixed_caps == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_FOUND, "Video source unavailable");
    }
    return capture_err_to_esp(service->video_src->set_fixed_caps(service->video_src, fixed_caps));
}

esp_err_t esp_capture_service_get_capture_handle(esp_capture_service_t *service,
                                                 esp_capture_handle_t *out_capture)
{
    if (service == NULL || out_capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid capture handle arguments");
    }
    if (service->capture == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_capture = service->capture;
    return ESP_OK;
}

esp_err_t esp_capture_service_get_sink_handle(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                              esp_capture_sink_handle_t *out_sink)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    if (out_sink == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid sink output");
    }
    *out_sink = stream_state->sink;
    return ESP_OK;
}

esp_err_t esp_capture_service_get_provider(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                           esp_media_provider_t *out_provider)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    if (out_provider == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid provider output");
    }
    static const esp_media_provider_ops_t s_provider_ops = {
        .get_track_num = provider_get_track_num,
        .get_track_info = provider_get_track_info,
        .set_event_cb = provider_set_event_cb,
        .acquire_frame = provider_acquire_frame,
        .read_frame = provider_read_frame,
        .release_frame = provider_release_frame,
        .abort = provider_abort,
    };
    out_provider->ops = &s_provider_ops;
    /* Slot address is stable for the life of the service. */
    out_provider->ctx = stream_state;
    return ESP_OK;
}

esp_err_t esp_capture_service_set_storage_url(esp_capture_service_t *service, esp_media_stream_id_t stream, const char *url)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    /* Resolve the container type for the new URL:
         - infer from the URL extension when recognizable;
         - otherwise keep the muxer type already configured by setup;
         - otherwise fall back to the default container.
       This lets callers pass signed/extension-less URLs once a muxer type is
       known, instead of being rejected for an unknown extension.
       All checks run before any state (or directory) is touched. */
    esp_muxer_type_t muxer_type = stream_state->muxer.muxer_type;
    if (url != NULL) {
        esp_muxer_type_t guessed = ESP_CAPTURE_SERVICE_MUXER_NONE;
        if (guess_muxer_type(url, &guessed) == ESP_OK) {
            muxer_type = guessed;
        } else if (muxer_type == ESP_CAPTURE_SERVICE_MUXER_NONE) {
            ret = guess_muxer_type(NULL, &muxer_type);
            if (ret != ESP_OK) {
                CAPTURE_SERVICE_RET_FOR(ret, "Resolve muxer type failed");
            }
        }
        /* A muxer that is already bound to a container cannot switch type. The
           caller must stop recording and re-apply setup to change container. */
        if (stream_state->storage_configured && stream_state->muxer.muxer_type != muxer_type) {
            CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Muxer type cannot change");
        }
    }
    if (!stream_state->storage_configured && service_is_running(service)) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Cannot add a storage muxer while running");
    }

    char *copy = NULL;
    if (url != NULL) {
        copy = strdup(url);
        if (copy == NULL) {
            CAPTURE_SERVICE_RET_FOR(ESP_ERR_NO_MEM, "Copy storage URL failed");
        }
    }
    ret = capture_service_ensure_storage_url_parent(url);
    if (ret != ESP_OK) {
        free(copy);
        CAPTURE_SERVICE_RET_FOR(ret, "Prepare storage directory failed");
    }
    taskENTER_CRITICAL(&service->url_lock);
    char *old = stream_state->storage_url;
    stream_state->storage_url = copy;
    taskEXIT_CRITICAL(&service->url_lock);
    free(old);
    if (url != NULL) {
        stream_state->muxer.muxer_type = muxer_type;
    }

    /* When the muxer is already added, the slice url_pattern callback reads
       storage_url lazily, so a new URL automatically applies to the next record
       (stop_record -> set_storage_url -> start_record) without rebinding. */
    if (stream_state->storage_configured) {
        return ESP_OK;
    }
    /* Defer adding the muxer until start so the URL/type can change repeatedly
       while stopped. */
    stream_state->storage_pending = true;
    return ESP_OK;
}

esp_err_t esp_capture_service_get_last_storage_url(esp_capture_service_t *service,
                                                   esp_media_stream_id_t stream,
                                                   const char **out_url)
{
    if (out_url == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid URL output");
    }
    *out_url = NULL;
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    /* Unsafe: the muxer thread may free this pointer as soon as this call returns.
       The lock cannot keep it alive for the caller. Use copy_last_storage_url(). */
    *out_url = stream_state->last_storage_url;
    return (*out_url == NULL) ? ESP_ERR_NOT_FOUND : ESP_OK;
}

esp_err_t esp_capture_service_copy_last_storage_url(esp_capture_service_t *service,
                                                    esp_media_stream_id_t stream,
                                                    char *buf, size_t buf_size)
{
    if (buf == NULL || buf_size == 0) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid URL buffer");
    }
    buf[0] = '\0';
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    return copy_last_storage_url(stream_state, buf, buf_size, NULL);
}

static esp_err_t copy_last_storage_url(capture_stream_t *stream, char *buf, size_t buf_size, char **out_dup)
{
    if (stream->service == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    portMUX_TYPE *lock = &stream->service->url_lock;
    if (buf != NULL) {
        esp_err_t ret = ESP_OK;
        taskENTER_CRITICAL(lock);
        if (stream->last_storage_url == NULL) {
            ret = ESP_ERR_NOT_FOUND;
        } else {
            size_t len = strlen(stream->last_storage_url);
            if (len >= buf_size) {
                ret = ESP_ERR_INVALID_SIZE;
            } else {
                memcpy(buf, stream->last_storage_url, len + 1);
            }
        }
        taskEXIT_CRITICAL(lock);
        return ret;
    }

    /* malloc takes the heap spinlock, so it stays outside url_lock. */
    char *copy = NULL;
    size_t cap = 0;
    for (;;) {
        bool copied = false;
        taskENTER_CRITICAL(lock);
        const char *src = stream->last_storage_url;
        size_t len = (src == NULL) ? 0 : strlen(src);
        if (src != NULL && copy != NULL && len < cap) {
            memcpy(copy, src, len + 1);
            copied = true;
        }
        taskEXIT_CRITICAL(lock);
        if (src == NULL) {
            free(copy);
            return ESP_ERR_NOT_FOUND;
        }
        if (copied) {
            *out_dup = copy;
            return ESP_OK;
        }
        free(copy);
        cap = len + 1;
        copy = malloc(cap);
        if (copy == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
}

esp_err_t esp_capture_service_get_storage_file_info(esp_capture_service_t *service,
                                                    esp_media_stream_id_t stream,
                                                    const char *url,
                                                    esp_capture_service_storage_file_info_t *out_info)
{
    if (out_info == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid file info output");
    }
    memset(out_info, 0, sizeof(*out_info));

    const char *path = (url != NULL && url[0] != '\0') ? url : NULL;
    char *last_url = NULL;
    if (path == NULL) {
        capture_stream_t *stream_state = NULL;
        esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
        if (ret != ESP_OK) {
            CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
        }
        ret = copy_last_storage_url(stream_state, NULL, 0, &last_url);
        if (ret != ESP_OK) {
            CAPTURE_SERVICE_RET_FOR(ret, "Resolve storage URL failed");
        }
        path = last_url;
    }
    if (path == NULL || path[0] == '\0') {
        free(last_url);
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Storage path is empty");
    }

    struct stat st;
    esp_err_t ret = ESP_OK;
    if (stat(path, &st) != 0) {
        if (errno == ENOENT) {
            ESP_LOGE(TAG, "Storage file not found");
            ret = ESP_ERR_NOT_FOUND;
        } else {
            ESP_LOGE(TAG, "stat(%s) failed: errno %d (%s)", path, errno, strerror(errno));
            ret = ESP_FAIL;
        }
    } else if (!S_ISREG(st.st_mode)) {
        ESP_LOGE(TAG, "Storage path is not a regular file");
        ret = ESP_ERR_NOT_FOUND;
    } else {
        out_info->size = (int64_t)st.st_size;
        out_info->mtime = (int64_t)st.st_mtime;
        out_info->ctime = (int64_t)st.st_ctime;
    }
    free(last_url);
    return ret;
}

esp_err_t esp_capture_service_start_record(esp_capture_service_t *service, esp_media_stream_id_t stream)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    bool pending = stream_state->storage_pending;
    if (pending) {
        stream_state->muxer.auto_record = true;
    } else if (!stream_state->storage_configured) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Storage is not configured");
    }
    taskENTER_CRITICAL(&service->url_lock);
    stream_state->next_slice_index = 0;
    taskEXIT_CRITICAL(&service->url_lock);
    if (pending) {
        return ESP_OK;
    }
    CAPTURE_SERVICE_RET_CHK(capture_err_to_esp(esp_capture_sink_enable_muxer(stream_state->sink, true)),
                            "Start record failed");
    return ESP_OK;
}

esp_err_t esp_capture_service_stop_record(esp_capture_service_t *service, esp_media_stream_id_t stream)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    CAPTURE_SERVICE_RET_CHK(capture_err_to_esp(esp_capture_sink_enable_muxer(stream_state->sink, false)),
            "Stop record failed");
    return ESP_OK;
}

esp_err_t esp_capture_service_enable_stream(esp_capture_service_t *service, esp_media_stream_id_t stream, bool enable)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    ret = capture_err_to_esp(esp_capture_sink_enable(
        stream_state->sink, enable ? ESP_CAPTURE_RUN_MODE_ALWAYS : ESP_CAPTURE_RUN_MODE_DISABLE));
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Set stream state failed");
    }
    /* Record the run-state only once the sink accepted it, so
       capture_stream_restore_after_abort() follows the real sink state. */
    stream_state->enabled = enable;
    if (enable) {
        stream_state->provider_aborted = false;
    }
    return ESP_OK;
}

esp_err_t esp_capture_service_enable_track(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                           esp_media_track_type_t track_type, bool enable)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    esp_capture_stream_type_t stream_type = track_type_to_stream_type(track_type);
    if (stream_type == ESP_CAPTURE_STREAM_TYPE_NONE) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Unsupported track type %d", (int)track_type);
    }
    if (enable) {
        ESP_LOGW(TAG, "Capture stream disable is static; enable requires sink re-setup");
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* esp_capture only allows disabling a sink stream while its path is not
       running, and a RUNNING service has always started its capture. */
    if (service_is_running(service)) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Track can only be disabled while stopped");
    }
    CAPTURE_SERVICE_RET_CHK(capture_err_to_esp(esp_capture_sink_disable_stream(stream_state->sink, stream_type)),
            "Disable track failed");
    return ESP_OK;
}

esp_err_t esp_capture_service_one_shot(esp_capture_service_t *service, esp_media_stream_id_t stream)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    CAPTURE_SERVICE_RET_CHK(capture_err_to_esp(
                esp_capture_sink_enable(stream_state->sink, ESP_CAPTURE_RUN_MODE_ONESHOT)),
            "Trigger one-shot failed");
    return ESP_OK;
}

esp_err_t esp_capture_service_acquire_frame(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                            esp_media_frame_t *frame, uint32_t timeout_ms)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    if (frame == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid frame");
    }
    ret = provider_acquire_frame(stream_state, frame, timeout_ms);
    if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
        CAPTURE_SERVICE_RET_FOR(ret, "Acquire frame failed");
    }
    return ret;
}

esp_err_t esp_capture_service_read_frame(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                         esp_media_frame_t *frame, uint32_t timeout_ms)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    ret = provider_read_frame(stream_state, frame, timeout_ms);
    if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
        CAPTURE_SERVICE_RET_FOR(ret, "Read frame failed");
    }
    return ret;
}

esp_err_t esp_capture_service_release_frame(esp_capture_service_t *service, esp_media_stream_id_t stream,
                                            esp_media_frame_t *frame)
{
    capture_stream_t *stream_state = NULL;
    esp_err_t ret = capture_service_find_stream(service, stream, &stream_state);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Find stream failed");
    }
    if (frame == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid frame");
    }
    CAPTURE_SERVICE_RET_CHK(provider_release_frame(stream_state, frame), "Release frame failed");
    return ESP_OK;
}

bool esp_capture_service_is_storage_slice(const char *record_path, const char *url)
{
    if (!record_path || !url) {
        return false;
    }
    /* Slice zero uses the original path. Later slices insert _N before the muxer extension. */
    if (strcmp(url, record_path) == 0) {
        return true;
    }
    const char *dot = esp_capture_service_path_extension(record_path);
    size_t stem_len = dot ? (size_t)(dot - record_path) : strlen(record_path);
    if (strncmp(url, record_path, stem_len) != 0 || url[stem_len] != '_') {
        return false;
    }
    const char *p = url + stem_len + 1;
    if (*p < '0' || *p > '9') {
        return false;
    }
    while (*p >= '0' && *p <= '9') {
        p++;
    }
    return dot ? strcmp(p, dot) == 0 : (p[0] == '.' && p[1] != '\0' && strchr(p, '/') == NULL);
}
