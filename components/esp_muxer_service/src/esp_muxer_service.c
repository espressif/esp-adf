/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_check.h"
#include "esp_fourcc.h"
#include "esp_log.h"
#include "esp_muxer_service_err.h"
#include "esp_muxer_service_ops.h"
#include "esp_muxer_service_priv.h"
#include "esp_muxer_scheduler.h"

static const char *TAG = "MUXER_SVC";

#define FAKE_STORAGE_DIR_PREFIX  "/fake"
#define STORAGE_DIR_MAX_DEPTH    2
#define MUXER_EXIT_TIMEOUT_MS    3000
#define MUXER_STREAM_WRITE_POLL_MS  20
#define MUXER_ACQUIRE_RETRY_MS      10

typedef union {
    ts_muxer_config_t   ts_cfg;
    mp4_muxer_config_t  mp4_cfg;
    flv_muxer_config_t  flv_cfg;
    wav_muxer_config_t  wav_cfg;
    caf_muxer_config_t  caf_cfg;
    ogg_muxer_config_t  ogg_cfg;
    avi_muxer_config_t  avi_cfg;
} muxer_service_all_cfg_t;

static char *muxer_strdup_or_null(const char *str)
{
    return str == NULL ? NULL : strdup(str);
}

static bool muxer_is_stopped(esp_muxer_service_t *service)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    return esp_service_get_state(ESP_SERVICE_BASE(service), &state) == ESP_OK &&
           state == ESP_SERVICE_STATE_INITIALIZED;
}

static bool is_fake_storage_dir(const char *dir)
{
    size_t prefix_len = strlen(FAKE_STORAGE_DIR_PREFIX);
    return strncmp(dir, FAKE_STORAGE_DIR_PREFIX, prefix_len) == 0 &&
           (dir[prefix_len] == '\0' || dir[prefix_len] == '/');
}

static esp_err_t ensure_storage_dir(const char *dir)
{
    if (dir == NULL) {
        return ESP_OK;
    }
    if (dir[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (is_fake_storage_dir(dir)) {
        return ESP_OK;
    }

    char *path = strdup(dir);
    ESP_RETURN_ON_FALSE(path != NULL, ESP_ERR_NO_MEM, TAG, "no mem");
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }

    uint8_t depth = 0;
    for (char *p = path; *p != '\0';) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        depth++;
        while (*p != '\0' && *p != '/') {
            p++;
        }
    }
    if (depth == 0 || depth > STORAGE_DIR_MAX_DEPTH) {
        ESP_LOGE(TAG, "Storage directory depth %u is unsupported: %s (maximum %u)",
                 depth, dir, STORAGE_DIR_MAX_DEPTH);
        free(path);
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret = ESP_OK;
    char *component = path + (path[0] == '/' ? 1 : 0);
    while (component != NULL && *component != '\0') {
        char *separator = strchr(component, '/');
        if (separator != NULL) {
            *separator = '\0';
        }
        struct stat st;
        if (stat(path, &st) == 0) {
            if (!S_ISDIR(st.st_mode)) {
                ret = ESP_ERR_INVALID_STATE;
                break;
            }
        } else if (mkdir(path, 0755) != 0 && errno != EEXIST) {
            ESP_LOGE(TAG, "Failed to create storage directory %s: errno %d (%s)",
                     path, errno, strerror(errno));
            ret = ESP_FAIL;
            break;
        }
        if (separator == NULL) {
            break;
        }
        *separator = '/';
        component = separator + 1;
    }
    free(path);
    return ret;
}

static esp_err_t muxer_err_to_esp(esp_muxer_err_t err)
{
    return (esp_err_t)err;
}

static size_t muxer_config_size(esp_muxer_type_t type)
{
    switch (type) {
        case ESP_MUXER_TYPE_TS:
            return sizeof(ts_muxer_config_t);
        case ESP_MUXER_TYPE_MP4:
            return sizeof(mp4_muxer_config_t);
        case ESP_MUXER_TYPE_FLV:
            return sizeof(flv_muxer_config_t);
        case ESP_MUXER_TYPE_WAV:
            return sizeof(wav_muxer_config_t);
        case ESP_MUXER_TYPE_CAF:
            return sizeof(caf_muxer_config_t);
        case ESP_MUXER_TYPE_OGG:
            return sizeof(ogg_muxer_config_t);
        case ESP_MUXER_TYPE_AVI:
            return sizeof(avi_muxer_config_t);
        default:
            return 0;
    }
}

static const char *muxer_extension(esp_muxer_type_t type)
{
    switch (type) {
        case ESP_MUXER_TYPE_TS:
            return "ts";
        case ESP_MUXER_TYPE_MP4:
            return "mp4";
        case ESP_MUXER_TYPE_FLV:
            return "flv";
        case ESP_MUXER_TYPE_WAV:
            return "wav";
        case ESP_MUXER_TYPE_CAF:
            return "caf";
        case ESP_MUXER_TYPE_OGG:
            return "ogg";
        case ESP_MUXER_TYPE_AVI:
            return "avi";
        default:
            return "bin";
    }
}

/* Extension dot inside the last path component, NULL if none; a leading dot (hidden file) is not an extension */
static const char *path_extension(const char *path)
{
    if (path == NULL) {
        return NULL;
    }
    const char *name = strrchr(path, '/');
    name = name != NULL ? name + 1 : path;
    const char *dot = strrchr(name, '.');
    return (dot != NULL && dot > name) ? dot : NULL;
}

static esp_muxer_type_t muxer_type_from_extension(const char *url, bool *recognized)
{
    const char *dot = path_extension(url);
    if (recognized != NULL) {
        *recognized = true;
    }
    if (dot == NULL || dot[1] == '\0') {
        if (recognized != NULL) {
            *recognized = false;
        }
        return ESP_MUXER_TYPE_TS;
    }
    if (strcasecmp(dot + 1, "ts") == 0) {
        return ESP_MUXER_TYPE_TS;
    }
    if (strcasecmp(dot + 1, "mp4") == 0) {
        return ESP_MUXER_TYPE_MP4;
    }
    if (strcasecmp(dot + 1, "flv") == 0) {
        return ESP_MUXER_TYPE_FLV;
    }
    if (strcasecmp(dot + 1, "wav") == 0) {
        return ESP_MUXER_TYPE_WAV;
    }
    if (strcasecmp(dot + 1, "caf") == 0) {
        return ESP_MUXER_TYPE_CAF;
    }
    if (strcasecmp(dot + 1, "ogg") == 0) {
        return ESP_MUXER_TYPE_OGG;
    }
    if (strcasecmp(dot + 1, "avi") == 0) {
        return ESP_MUXER_TYPE_AVI;
    }
    if (recognized != NULL) {
        *recognized = false;
    }
    return ESP_MUXER_TYPE_TS;
}

/* With storage enabled, a recognized storage URL extension decides the container type, whatever the call order */
static esp_muxer_type_t muxer_resolve_type(const char *storage_url, esp_muxer_service_mode_t mode,
                                           esp_muxer_type_t fallback)
{
    if (storage_url == NULL || mode == ESP_MUXER_SERVICE_MODE_STREAMING_ONLY) {
        return fallback;
    }
    bool recognized = false;
    esp_muxer_type_t url_type = muxer_type_from_extension(storage_url, &recognized);
    return recognized ? url_type : fallback;
}

static void muxer_get_media_thread_cfg(const esp_muxer_service_t *service, media_lib_thread_cfg_t *out_cfg)
{
    esp_service_thread_cfg_t default_cfg = {
        .stack_size = MUXER_SCHED_TASK_STACK_SIZE,
        .priority = MUXER_SCHED_TASK_PRIORITY,
        .core_id = MUXER_SCHED_TASK_CORE_ID,
    };
    esp_service_thread_cfg_t cfg = default_cfg;
    esp_service_thread_request_t request = {
        .service_name = service->media.base.name ? service->media.base.name : ESP_MUXER_SERVICE_NAME,
        .thread_name = ESP_MUXER_SCHED_TASK,
    };
    esp_service_scheduler_get_thread_cfg(&request, &default_cfg, &cfg);
    out_cfg->stack_size = cfg.stack_size;
    out_cfg->priority = cfg.priority;
    out_cfg->core_id = (uint8_t)(cfg.core_id < 0 ? 0 : cfg.core_id);
}

static esp_muxer_audio_codec_t to_muxer_audio_codec(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_FOURCC_AAC:
            return ESP_MUXER_ADEC_AAC;
        case ESP_FOURCC_PCM:
            return ESP_MUXER_ADEC_PCM;
        case ESP_FOURCC_MP3:
            return ESP_MUXER_ADEC_MP3;
        case ESP_FOURCC_ALAW:
            return ESP_MUXER_ADEC_G711_A;
        case ESP_FOURCC_ULAW:
            return ESP_MUXER_ADEC_G711_U;
        case ESP_FOURCC_OPUS:
            return ESP_MUXER_ADEC_OPUS;
        default:
            return ESP_MUXER_ADEC_NONE;
    }
}

static esp_muxer_video_codec_t to_muxer_video_codec(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_FOURCC_H264:
            return ESP_MUXER_VDEC_H264;
        case ESP_FOURCC_MJPG:
            return ESP_MUXER_VDEC_MJPEG;
        default:
            return ESP_MUXER_VDEC_NONE;
    }
}

static muxer_service_track_state_t *track_state(esp_muxer_service_t *service, esp_media_track_type_t type)
{
    if (type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return &service->tracks[ESP_MUXER_SERVICE_TRACK_AUDIO];
    }
    if (type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        return &service->tracks[ESP_MUXER_SERVICE_TRACK_VIDEO];
    }
    return NULL;
}

static int streaming_data_cb(esp_muxer_data_info_t *data, void *ctx)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)ctx;
    if (service == NULL || data == NULL || data->data == NULL || data->size == 0 || service->stream_queue == NULL) {
        return -1;
    }
    void *buffer = NULL;
    /* While the worker runs, stop / upstream abort must unblock a full queue.
     * After it has exited, esp_muxer_close() still flushes the container tail.
     * A full queue then drops that tail instead of failing the file close. */
    while (true) {
        if (service->task_running && (service->task_stop || service->src_aborted)) {
            return -1;
        }
        int ret = esp_gmf_data_queue_acquire_write(service->stream_queue, &buffer, (int)data->size,
                                                   MUXER_STREAM_WRITE_POLL_MS);
        if (ret == 0 && buffer != NULL) {
            break;
        }
        if (ret != ESP_GMF_IO_TIMEOUT) {
            return service->task_running ? -1 : 0;
        }
        if (!service->task_running) {
            ESP_LOGW(TAG, "Drop streaming tail; queue full during close");
            return 0;
        }
    }
    memcpy(buffer, data->data, data->size);
    return esp_gmf_data_queue_release_write(service->stream_queue, (int)data->size) == 0 ? 0 : -1;
}

static int storage_url_pattern(esp_muxer_slice_info_t *info, void *ctx)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)ctx;
    if (service == NULL || info == NULL || info->file_path == NULL || info->len <= 0) {
        return -1;
    }
    const char *base = service->storage_url ? service->storage_url : service->storage_dir;
    if (base == NULL) {
        return -1;
    }
    if (service->storage_url != NULL) {
        if (info->slice_index == 0) {
            return snprintf(info->file_path, info->len, "%s", base) < info->len ? 0 : -1;
        }
        /* Only a dot in the file name is an extension: "/sdcard/v1.0/clip" must not become "/sdcard/v1_1.0/clip" */
        const char *dot = path_extension(base);
        if (dot != NULL) {
            int prefix_len = dot - base;
            return snprintf(info->file_path, info->len, "%.*s_%d%s", prefix_len, base,
                            info->slice_index, dot)
                           < info->len
                       ? 0
                       : -1;
        }
        return snprintf(info->file_path, info->len, "%s_%d.%s", base, info->slice_index,
                        muxer_extension(service->muxer_type))
                       < info->len
                   ? 0
                   : -1;
    }
    return snprintf(info->file_path, info->len, "%s/muxed_%d.%s", base, info->slice_index,
                    muxer_extension(service->muxer_type))
                   < info->len
               ? 0
               : -1;
}

static bool storage_configured(const esp_muxer_service_t *service)
{
    return service->storage_url != NULL || service->storage_dir != NULL;
}

static bool storage_enabled(const esp_muxer_service_t *service)
{
    return service->mode == ESP_MUXER_SERVICE_MODE_STORAGE_ONLY ||
           service->mode == ESP_MUXER_SERVICE_MODE_BOTH;
}

static bool streaming_enabled(const esp_muxer_service_t *service)
{
    return service->mode == ESP_MUXER_SERVICE_MODE_STREAMING_ONLY ||
           service->mode == ESP_MUXER_SERVICE_MODE_BOTH;
}

/* Only TS and FLV deliver a live byte stream. MP4 rewrites its header, and the other types do not stream */
static bool muxer_type_supports_streaming(esp_muxer_type_t muxer_type)
{
    return muxer_type == ESP_MUXER_TYPE_TS || muxer_type == ESP_MUXER_TYPE_FLV;
}

/* Unpublish the stream queue, wake its reader and wait until no reader still uses it, then free it */
static void destroy_stream_queue(esp_muxer_service_t *service)
{
    taskENTER_CRITICAL(&service->stream_mux);
    esp_gmf_data_queue_t *stream_q = service->stream_queue;
    service->stream_queue = NULL;
    taskEXIT_CRITICAL(&service->stream_mux);
    if (stream_q == NULL) {
        return;
    }
    /* Makes a blocked acquire return and waits until a held block is released */
    esp_gmf_data_queue_wakeup(stream_q);
    int waited_ms = 0;
    bool logged = false;
    while (true) {
        taskENTER_CRITICAL(&service->stream_mux);
        bool busy = service->stream_busy;
        taskEXIT_CRITICAL(&service->stream_mux);
        if (!busy) {
            break;
        }
        media_lib_thread_sleep(MUXER_ACQUIRE_RETRY_MS);
        waited_ms += MUXER_ACQUIRE_RETRY_MS;
        if (!logged && waited_ms >= MUXER_EXIT_TIMEOUT_MS) {
            ESP_LOGW(TAG, "Streaming reader still busy after %d ms", MUXER_EXIT_TIMEOUT_MS);
            logged = true;
        }
    }
    esp_gmf_data_queue_destroy(stream_q);
}

static esp_err_t reject_muxer_track(muxer_service_track_state_t *state, const char *reason)
{
    if (!state->rejected) {
        ESP_LOGW(TAG, "Skip track: %s", reason);
        state->rejected = true;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t add_muxer_track(esp_muxer_service_t *service, const esp_media_track_info_t *info)
{
    if (service->muxer == NULL || info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    muxer_service_track_state_t *state = track_state(service, info->type);
    if (state == NULL || state->active) {
        return ESP_OK;
    }
    if (state->rejected) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (info->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        /* No codec specific info in esp_media_track_info_t: the muxer relies on in-band headers */
        esp_muxer_audio_stream_info_t audio = {
            .codec = to_muxer_audio_codec(info->info.audio.codec),
            .channel = info->info.audio.channel,
            .bits_per_sample = info->info.audio.bits_per_sample,
            .sample_rate = info->info.audio.sample_rate,
        };
        if (audio.codec == ESP_MUXER_ADEC_NONE) {
            return reject_muxer_track(state, "audio codec");
        }
        ESP_RETURN_ON_ERROR(muxer_err_to_esp(esp_muxer_add_audio_stream(service->muxer, &audio,
                                                                        &state->stream_index)),
                            TAG, "add audio stream");
    } else if (info->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        esp_muxer_video_stream_info_t video = {
            .codec = to_muxer_video_codec(info->info.video.codec),
            .width = info->info.video.width,
            .height = info->info.video.height,
            .fps = (uint8_t)info->info.video.fps,
        };
        if (video.codec == ESP_MUXER_VDEC_NONE) {
            return reject_muxer_track(state, "video codec");
        }
        if (video.fps != info->info.video.fps) {
            return reject_muxer_track(state, "fps does not fit uint8_t");
        }
        ESP_RETURN_ON_ERROR(muxer_err_to_esp(esp_muxer_add_video_stream(service->muxer, &video,
                                                                        &state->stream_index)),
                            TAG, "add video stream");
    }
    state->active = true;
    return ESP_OK;
}

static void provider_event_handler(esp_media_provider_event_t event, const esp_media_track_info_t *info, void *ctx)
{
    (void)info;
    esp_muxer_service_t *service = (esp_muxer_service_t *)ctx;
    if (service == NULL) {
        return;
    }
    if (event == ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT) {
        /* Source waits for our held frame. The worker leaves once it sees this flag. */
        service->src_aborted = true;
    }
    /* TRACK_ADDED is applied by the worker before the first packet. Update and remove are not applied. */
}

static esp_err_t configure_muxer_tracks(esp_muxer_service_t *service)
{
    uint16_t track_num = 0;
    ESP_RETURN_ON_ERROR(esp_media_provider_get_track_num(&service->provider, &track_num), TAG, "track num");
    bool any_active = false;
    bool any_rejected = false;
    for (uint16_t i = 0; i < track_num; i++) {
        esp_media_track_info_t info = {0};
        esp_err_t ret = esp_media_provider_get_track_info(&service->provider, i, &info);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Skip track %u: %s", (unsigned)i, esp_err_to_name(ret));
            any_rejected = true;
            continue;
        }
        ret = add_muxer_track(service, &info);
        if (ret != ESP_OK) {
            any_rejected = true;
            continue;
        }
        muxer_service_track_state_t *state = track_state(service, info.type);
        if (state != NULL && state->active) {
            any_active = true;
        }
    }
    /* No tracks yet is fine: a source may publish them before the first packet.
     * Every published track was rejected, so there is nothing to mux. */
    if (!any_active && any_rejected) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t open_muxer(esp_muxer_service_t *service)
{
    if (storage_enabled(service) && !storage_configured(service)) {
        return ESP_ERR_INVALID_STATE;
    }
    /* set_storage_url() may switch the type after setup, so check again here */
    ESP_RETURN_ON_FALSE(!streaming_enabled(service) || muxer_type_supports_streaming(service->muxer_type),
                        ESP_ERR_NOT_SUPPORTED, TAG, "muxer type %d cannot stream", (int)service->muxer_type);
    bool queue_created = false;
    if (streaming_enabled(service) && service->stream_queue == NULL) {
        uint32_t cache_size = service->streaming_cache_size > 0 ? service->streaming_cache_size :
                                                                ESP_MUXER_SERVICE_DEFAULT_QUEUE_SIZE;
        esp_gmf_data_queue_t *stream_q = esp_gmf_data_queue_create(cache_size);
        ESP_RETURN_ON_FALSE(stream_q != NULL, ESP_ERR_NO_MEM, TAG, "stream queue");
        taskENTER_CRITICAL(&service->stream_mux);
        service->stream_queue = stream_q;
        taskEXIT_CRITICAL(&service->stream_mux);
        queue_created = true;
    }

    muxer_service_all_cfg_t cfg = {0};
    esp_muxer_config_t *base_cfg = &cfg.ts_cfg.base_config;
    base_cfg->muxer_type = service->muxer_type;
    base_cfg->slice_duration = service->slice_duration > 0 ? service->slice_duration : ESP_MUXER_SERVICE_DEFAULT_SLICE_DUR;
    base_cfg->ram_cache_size = service->ram_cache_size;
    base_cfg->ctx = service;
    if (storage_enabled(service) && storage_configured(service)) {
        base_cfg->url_pattern_ex = storage_url_pattern;
    }
    if (streaming_enabled(service)) {
        base_cfg->data_cb = streaming_data_cb;
    }

    size_t cfg_size = muxer_config_size(service->muxer_type);
    esp_err_t ret = ESP_OK;
    if (cfg_size == 0) {
        ESP_LOGE(TAG, "muxer type");
        ret = ESP_ERR_NOT_SUPPORTED;
        goto cleanup_queue;
    }
    service->muxer = esp_muxer_open(base_cfg, cfg_size);
    if (service->muxer == NULL) {
        ESP_LOGE(TAG, "open muxer");
        ret = ESP_FAIL;
        goto cleanup_queue;
    }
    ret = configure_muxer_tracks(service);
    if (ret != ESP_OK) {
        esp_muxer_close(service->muxer);
        service->muxer = NULL;
        goto cleanup_queue;
    }
    return ESP_OK;

cleanup_queue:
    if (queue_created) {
        destroy_stream_queue(service);
    }
    return ret;
}

/* Map a 64-bit source timestamp to the muxer's 32-bit ms timeline, relative to the run's first frame */
static uint32_t muxer_rebase_ts(const esp_muxer_service_t *service, int64_t ts)
{
    int64_t rel = ts - service->pts_base;
    if (rel <= 0) {
        return 0;
    }
    return rel > (int64_t)UINT32_MAX ? UINT32_MAX : (uint32_t)rel;
}

static esp_err_t add_frame_packet(esp_muxer_service_t *service, const esp_media_frame_t *frame)
{
    /* add_*_stream must finish before the first add_*_packet. Query tracks published since open. */
    if (!service->pts_base_set) {
        esp_err_t added = configure_muxer_tracks(service);
        if (added != ESP_OK) {
            return added;
        }
    }
    muxer_service_track_state_t *state = track_state(service, frame->type);
    /* No stream for this type, or it arrived after the first packet. Leave opened streams unchanged. */
    if (state == NULL || !state->active) {
        if (state != NULL && service->pts_base_set && !state->drop_logged) {
            ESP_LOGW(TAG, "Drop %s frames; the stream was not added before the first packet",
                     frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO ? "audio" : "video");
            state->drop_logged = true;
        }
        return ESP_OK;
    }
    if (service->muxer == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Absolute source time bases would wrap or slice early on the 32-bit muxer pts, so rebase per run */
    if (!service->pts_base_set) {
        service->pts_base = frame->pts < 0 ? 0 : frame->pts;
        service->pts_base_set = true;
    }
    uint32_t pts = muxer_rebase_ts(service, frame->pts);
    if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        esp_muxer_audio_packet_t packet = {
            .data = frame->data,
            .len = (int)frame->size,
            .pts = pts,
        };
        return muxer_err_to_esp(esp_muxer_add_audio_packet(service->muxer, state->stream_index, &packet));
    }
    esp_muxer_video_packet_t packet = {
        .data = frame->data,
        .len = (int)frame->size,
        .pts = pts,
        .dts = frame->dts < 0 ? pts : muxer_rebase_ts(service, frame->dts),
        .key_frame = (frame->flags & ESP_MEDIA_FRAME_FLAG_KEY) != 0,
    };
    return muxer_err_to_esp(esp_muxer_add_video_packet(service->muxer, state->stream_index, &packet));
}

static void muxer_task(void *arg)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)arg;
    /* task_running was set by muxer_on_start before the thread was created */
    /* src_aborted stays set until the next start. Clearing it here would hide the abort. */
    while (!service->task_stop && !service->src_aborted) {
        esp_media_frame_t frame = {0};
        esp_err_t ret = esp_media_provider_acquire_frame(&service->provider, &frame, 20);
        if (ret != ESP_OK) {
            if (service->src_aborted || service->task_stop) {
                break;
            }
            /* No frame yet: back off so a low-priority task can run */
            media_lib_thread_sleep(MUXER_ACQUIRE_RETRY_MS);
            continue;
        }
        if (!service->task_stop && frame.size > 0 && frame.data != NULL &&
            (frame.type == ESP_MEDIA_TRACK_TYPE_AUDIO || frame.type == ESP_MEDIA_TRACK_TYPE_VIDEO)) {
            ret = add_frame_packet(service, &frame);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "Add packet failed: %s", esp_err_to_name(ret));
            }
        }
        esp_media_provider_release_frame(&service->provider, &frame);
    }
    service->task_running = false;
    media_lib_thread_destroy(NULL);
}

static esp_err_t muxer_get_request_impl(esp_muxer_service_t *service, esp_media_stream_id_t stream,
                                        esp_media_service_request_t *request)
{
    if (service == NULL || request == NULL || stream != ESP_MEDIA_DEFAULT_STREAM) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(request, 0, sizeof(*request));
    request->need_global_cache = true;
    return ESP_OK;
}

static esp_err_t muxer_set_provider_impl(esp_muxer_service_t *service, esp_media_stream_id_t stream,
                                         const esp_media_provider_t *provider)
{
    if (service == NULL || stream != ESP_MEDIA_DEFAULT_STREAM) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_FALSE(muxer_is_stopped(service), ESP_ERR_INVALID_STATE, TAG, "bad state");
    if (service->provider.ops != NULL) {
        esp_media_provider_set_event_cb(&service->provider, NULL, NULL);
    }
    if (provider == NULL || provider->ops == NULL) {
        memset(&service->provider, 0, sizeof(service->provider));
        return ESP_OK;
    }
    service->provider = *provider;
    return esp_media_provider_set_event_cb(&service->provider, provider_event_handler, service);
}

static esp_err_t muxer_on_start(esp_service_t *base)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)base;
    /* A sink without a linked source can never produce output; report it instead of a silent RUNNING */
    ESP_RETURN_ON_FALSE(service->provider.ops != NULL, ESP_ERR_INVALID_STATE, TAG, "no source linked");
    /* Streams already published are added here. Later ones are added until the first packet. */
    memset(service->tracks, 0, sizeof(service->tracks));
    ESP_RETURN_ON_ERROR(open_muxer(service), TAG, "open");

    media_lib_thread_cfg_t task_cfg = {0};
    muxer_get_media_thread_cfg(service, &task_cfg);
    service->task_stop = false;
    service->src_aborted = false;
    service->pts_base_set = false;
    service->pts_base = 0;
    /* Mark running before the worker is scheduled so a stop that wins the race still waits for its exit */
    service->task_running = true;
    if (media_lib_thread_create(&service->task, ESP_MUXER_SCHED_TASK, muxer_task, service,
                                task_cfg.stack_size, task_cfg.priority, task_cfg.core_id) != ESP_OK) {
        service->task_running = false;
        service->task = NULL;
        esp_muxer_close(service->muxer);
        service->muxer = NULL;
        destroy_stream_queue(service);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t muxer_on_stop(esp_service_t *base)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)base;
    service->task_stop = true;
    /* Wake a streaming write first: provider abort waits until the worker releases its held frame */
    if (service->stream_queue != NULL) {
        esp_gmf_data_queue_wakeup(service->stream_queue);
    }
    if (service->provider.ops != NULL) {
        esp_media_provider_abort(&service->provider);
    }
    if (service->task != NULL) {
        for (int remaining = MUXER_EXIT_TIMEOUT_MS; service->task_running; remaining -= 10) {
            if (remaining <= 0) {
                ESP_LOGE(TAG, "muxer exit timeout");
                return ESP_ERR_TIMEOUT;
            }
            media_lib_thread_sleep(10);
        }
        service->task = NULL;
    }
    if (service->muxer != NULL) {
        esp_muxer_close(service->muxer);
        service->muxer = NULL;
    }
    destroy_stream_queue(service);
    return ESP_OK;
}

static esp_err_t muxer_on_deinit(esp_service_t *base)
{
    esp_muxer_service_t *service = (esp_muxer_service_t *)base;
    if (service->provider.ops != NULL) {
        esp_media_provider_set_event_cb(&service->provider, NULL, NULL);
    }
    destroy_stream_queue(service);
    if (service->storage_dir != NULL) {
        free(service->storage_dir);
        service->storage_dir = NULL;
    }
    if (service->storage_url != NULL) {
        free(service->storage_url);
        service->storage_url = NULL;
    }
    return ESP_OK;
}

static esp_err_t muxer_get_role(esp_service_t *base, esp_media_role_t *out_role)
{
    (void)base;
    if (out_role == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_role = ESP_MEDIA_ROLE_SINK;
    return ESP_OK;
}

static esp_err_t muxer_set_provider(esp_service_t *base, esp_media_stream_id_t stream,
                                    const esp_media_provider_t *provider)
{
    return muxer_set_provider_impl((esp_muxer_service_t *)base, stream, provider);
}

static esp_err_t muxer_get_request(esp_service_t *base, esp_media_stream_id_t stream,
                                   esp_media_service_request_t *request)
{
    return muxer_get_request_impl((esp_muxer_service_t *)base, stream, request);
}

static const esp_service_ops_t s_muxer_service_ops = {
    .on_start  = muxer_on_start,
    .on_stop   = muxer_on_stop,
    .on_deinit = muxer_on_deinit,
};

static const esp_media_service_ops_t s_muxer_media_ops = {
    .get_role     = muxer_get_role,
    .set_provider = muxer_set_provider,
    .get_request  = muxer_get_request,
};

esp_err_t esp_muxer_service_create(const esp_muxer_service_cfg_t *cfg,
                                   esp_muxer_service_t **out_service)
{
    ESP_RETURN_ON_FALSE(cfg != NULL && out_service != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid arg");
    *out_service = NULL;

    esp_muxer_service_t *service = calloc(1, sizeof(*service));
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_NO_MEM, TAG, "no mem");

    service->muxer_type = ESP_MUXER_TYPE_TS;
    service->mode = ESP_MUXER_SERVICE_MODE_STORAGE_ONLY;
    portMUX_TYPE unlocked_mux = portMUX_INITIALIZER_UNLOCKED;
    service->stream_mux = unlocked_mux;

    esp_media_service_config_t media_cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();
    media_cfg.name = cfg->name ? cfg->name : ESP_MUXER_SERVICE_NAME;
    media_cfg.service_ops = &s_muxer_service_ops;
    media_cfg.media_ops = &s_muxer_media_ops;
    esp_err_t ret = esp_media_service_init(&service->media, &media_cfg);
    if (ret != ESP_OK) {
        free(service);
        RET_FOR(ret, "media init failed");
    }

    *out_service = service;
    return ESP_OK;
}

esp_err_t esp_muxer_service_setup(esp_muxer_service_t *service, const esp_muxer_service_setup_t *setup)
{
    ESP_RETURN_ON_FALSE(service != NULL && setup != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid arg");
    ESP_RETURN_ON_FALSE(muxer_is_stopped(service), ESP_ERR_INVALID_STATE, TAG, "bad state");
    ESP_RETURN_ON_FALSE(muxer_config_size(setup->muxer_type) > 0, ESP_ERR_NOT_SUPPORTED, TAG, "muxer type");
    ESP_RETURN_ON_FALSE(setup->mode <= ESP_MUXER_SERVICE_MODE_BOTH, ESP_ERR_INVALID_ARG, TAG, "mode");
    /* A storage URL set earlier keeps deciding the type, so a later setup cannot put TS data in a ".mp4" file */
    esp_muxer_type_t muxer_type = muxer_resolve_type(service->storage_url, setup->mode, setup->muxer_type);
    ESP_RETURN_ON_FALSE(setup->mode == ESP_MUXER_SERVICE_MODE_STORAGE_ONLY ||
                        muxer_type_supports_streaming(muxer_type),
                        ESP_ERR_NOT_SUPPORTED, TAG, "muxer type cannot stream");
    if (setup->mode != ESP_MUXER_SERVICE_MODE_STREAMING_ONLY) {
        /* Streaming only never writes files, so do not create directories for it */
        ESP_RETURN_ON_ERROR(ensure_storage_dir(setup->storage_dir), TAG, "storage dir");
    }

    char *storage_dir = muxer_strdup_or_null(setup->storage_dir);
    if (setup->storage_dir != NULL && storage_dir == NULL) {
        RET_FOR(ESP_ERR_NO_MEM, "no mem");
    }

    free(service->storage_dir);
    service->storage_dir = storage_dir;
    service->muxer_type = muxer_type;
    service->slice_duration = setup->slice_duration;
    service->ram_cache_size = setup->ram_cache_size;
    service->streaming_cache_size = setup->streaming_cache_size;
    service->mode = setup->mode;
    if (!streaming_enabled(service)) {
        destroy_stream_queue(service);
    }
    return ESP_OK;
}

esp_err_t esp_muxer_service_set_storage_url(esp_muxer_service_t *service, const char *url)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid arg");
    ESP_RETURN_ON_FALSE(muxer_is_stopped(service), ESP_ERR_INVALID_STATE, TAG, "bad state");
    if (url == NULL) {
        /* Clear the URL so storage_dir is used again; the current muxer_type is kept */
        free(service->storage_url);
        service->storage_url = NULL;
        return ESP_OK;
    }
    char *copy = strdup(url);
    ESP_RETURN_ON_FALSE(copy != NULL, ESP_ERR_NO_MEM, TAG, "no mem");
    free(service->storage_url);
    service->storage_url = copy;
    service->muxer_type = muxer_resolve_type(copy, service->mode, service->muxer_type);
    return ESP_OK;
}

/* Leave the reader section; consume drops the block, otherwise it stays in the queue for the next acquire */
static esp_err_t stream_reader_finish(esp_muxer_service_t *service, bool consume)
{
    /* Use the queue the block came from: stop may already have unpublished stream_queue and waits for this release */
    taskENTER_CRITICAL(&service->stream_mux);
    esp_gmf_data_queue_t *stream_q = service->stream_held_q;
    taskEXIT_CRITICAL(&service->stream_mux);
    ESP_RETURN_ON_FALSE(stream_q != NULL, ESP_ERR_INVALID_STATE, TAG, "no acquired data");
    /* stream_busy is still set, so stop keeps the queue alive until the flags are cleared below */
    int ret = consume ? esp_gmf_data_queue_release_read(stream_q) : esp_gmf_data_queue_peek_release(stream_q);
    taskENTER_CRITICAL(&service->stream_mux);
    service->stream_held_q = NULL;
    service->stream_busy = false;
    taskEXIT_CRITICAL(&service->stream_mux);
    return ret == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_muxer_service_acquire_streaming_data(esp_muxer_service_t *service, const uint8_t **out_data,
                                                   size_t *out_size, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_data != NULL && out_size != NULL, ESP_ERR_INVALID_ARG,
                        TAG, "invalid arg");
    /* Mark the reader busy so stop cannot free the queue while it is used here */
    taskENTER_CRITICAL(&service->stream_mux);
    esp_gmf_data_queue_t *stream_q = streaming_enabled(service) ? service->stream_queue : NULL;
    bool busy = service->stream_busy;
    if (stream_q != NULL && !busy) {
        service->stream_busy = true;
    }
    taskEXIT_CRITICAL(&service->stream_mux);
    ESP_RETURN_ON_FALSE(stream_q != NULL, ESP_ERR_INVALID_STATE, TAG, "no stream queue");
    ESP_RETURN_ON_FALSE(!busy, ESP_ERR_INVALID_STATE, TAG, "previous data not released");
    void *buffer = NULL;
    int size = 0;
    int ret = esp_gmf_data_queue_acquire_read(stream_q, &buffer, &size, muxer_queue_timeout_ms(timeout_ms));
    taskENTER_CRITICAL(&service->stream_mux);
    service->stream_held_q = ret == 0 ? stream_q : NULL;
    service->stream_busy = ret == 0;
    taskEXIT_CRITICAL(&service->stream_mux);
    if (ret != 0) {
        RET_FOR(ret == ESP_GMF_IO_TIMEOUT ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE,
                "acquire streaming data failed");
    }
    *out_data = (const uint8_t *)buffer;
    *out_size = size < 0 ? 0 : (size_t)size;
    return ESP_OK;
}

esp_err_t esp_muxer_service_read_streaming_data(esp_muxer_service_t *service, uint8_t *buffer,
                                                size_t *inout_size, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(buffer != NULL && inout_size != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid arg");
    const uint8_t *data = NULL;
    size_t size = 0;
    esp_err_t ret = esp_muxer_service_acquire_streaming_data(service, &data, &size, timeout_ms);
    if (ret != ESP_OK) {
        RET_FOR(ret, "acquire streaming data failed ret %d", ret);
    }
    if (*inout_size < size) {
        /* Drop the read lock but keep the block so a retry with a larger buffer gets the same data */
        stream_reader_finish(service, false);
        *inout_size = size;
        RET_FOR(ESP_ERR_INVALID_SIZE, "buffer too small need:%u", (unsigned)size);
    }
    if (size > 0) {
        memcpy(buffer, data, size);
    }
    *inout_size = size;
    return stream_reader_finish(service, true);
}

esp_err_t esp_muxer_service_release_streaming_data(esp_muxer_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid arg");
    return stream_reader_finish(service, true);
}
