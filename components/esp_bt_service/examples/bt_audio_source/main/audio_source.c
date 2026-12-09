/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "esp_fourcc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_timer.h"

#include "esp_player_service.h"
#include "esp_player_service_playback.h"
#include "esp_player_service_setup.h"

#include "audio_source.h"

#define FRAME_MS 10
#define FRAME_US (FRAME_MS * 1000)
#define LATE_US (50 * 1000)
#define POLL_MS 5

#define AUDIO_SOURCE_STREAMS 1
#define SD_RING_FRAMES 20
#define SD_MEDIA_BYTES (48000 * 2 * 2 / 100)
#define SD_RING_BYTES (SD_MEDIA_BYTES * SD_RING_FRAMES)
#define SD_WAIT_MS 20
#define SD_URL_MAX 280
#define SD_CTRL_STACK 4096
#define SD_CTRL_PRIO 4

static const char *TAG = "AUDIO_SRC";

/**
 * @brief  Media stream state and provider callbacks
 */
// clang-format off
typedef struct audio_source_stream {
    struct audio_source          *source;    /*!< Owning audio source */
    esp_media_track_info_t        track;     /*!< Reported media track */
    uint32_t                      bytes;     /*!< Bytes in one frame */
    SemaphoreHandle_t             lock;      /*!< Stream state lock */
    SemaphoreHandle_t             wake;      /*!< Abort wake signal */
    uint8_t                      *frame;     /*!< Last acquired frame */
    int64_t                       next_us;   /*!< Next frame deadline */
    uint32_t                      frames;    /*!< Delivered frame count */
    bool                          running;   /*!< Service running state */
    bool                          aborted;   /*!< Provider abort state */
    esp_media_provider_event_cb_t event_cb;  /*!< Media provider event callback */
    void                         *event_ctx; /*!< Media provider callback context */
} audio_source_stream_t;
// clang-format on

/**
 * @brief  Audio source service object
 */
// clang-format off
struct audio_source {
    esp_media_service_t    media;                         /*!< Media service base */
    audio_source_stream_t  stream[AUDIO_SOURCE_STREAMS]; /*!< Media stream */
    esp_player_service_t  *sd_player;                     /*!< SD media decoder */
    StreamBufferHandle_t   sd_ring;                       /*!< Decoded PCM ring */
    StaticStreamBuffer_t   sd_ring_struct;                /*!< Ring control block */
    uint8_t               *sd_ring_buf;                   /*!< Ring storage */
    SemaphoreHandle_t      sd_ctrl_sem;                   /*!< Replay task signal */
    SemaphoreHandle_t      sd_ctrl_done;                  /*!< Replay task completion */
    SemaphoreHandle_t      sd_api_lock;                   /*!< Media API lock */
    char                   sd_url[SD_URL_MAX];            /*!< Current media URL */
    _Atomic bool           sd_active;                     /*!< Media source active state */
    _Atomic bool           sd_stopping;                   /*!< Decoder stop request */
    _Atomic bool           sd_replay;                     /*!< Replay request */
    _Atomic bool           sd_failed;                     /*!< Decoder failure state */
    bool                   sd_task_running;               /*!< Replay task running state */
    _Atomic uint32_t       sd_frames;                     /*!< Delivered frame count */
    _Atomic int32_t        sd_peak;                       /*!< Decoded PCM peak */
};
// clang-format on

static const uint32_t s_sample_rate[AUDIO_SOURCE_STREAMS] = {48000};
static const uint8_t s_channels[AUDIO_SOURCE_STREAMS] = {2};

static void notify_abort(audio_source_stream_t *stream)
{
    esp_media_provider_event_cb_t cb = NULL;
    void *ctx = NULL;

    xSemaphoreTake(stream->lock, portMAX_DELAY);
    if (!stream->aborted) {
        stream->aborted = true;
        cb = stream->event_cb;
        ctx = stream->event_ctx;
    }
    xSemaphoreGive(stream->lock);
    xSemaphoreGive(stream->wake);
    if (cb != NULL) {
        cb(ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT, NULL, ctx);
    }
}

static int on_sd_pcm(uint8_t *pcm_data, uint32_t pcm_size, void *ctx)
{
    audio_source_t *source = ctx;
    const int16_t *samples = (const int16_t *)pcm_data;
    int32_t peak = atomic_load(&source->sd_peak);

    for (uint32_t i = 0; i < pcm_size / sizeof(samples[0]); i++) {
        int32_t mag = (samples[i] < 0) ? -samples[i] : samples[i];
        if (mag > peak) {
            peak = mag;
        }
    }
    atomic_store(&source->sd_peak, peak);

    size_t offset = 0;
    while (offset < pcm_size && !atomic_load(&source->sd_stopping)) {
        size_t sent =
            xStreamBufferSend(source->sd_ring, pcm_data + offset, pcm_size - offset, pdMS_TO_TICKS(SD_WAIT_MS));
        offset += sent;
    }
    return 0;
}

static esp_err_t on_sd_player_event(const esp_player_service_event_msg_t *msg, void *ctx)
{
    audio_source_t *source = ctx;

    if (msg->type == ESP_PLAYER_SERVICE_EVENT_FINISHED) {
        atomic_store(&source->sd_replay, true);
        xSemaphoreGive(source->sd_ctrl_sem);
    } else if (msg->type == ESP_PLAYER_SERVICE_EVENT_ERROR) {
        ESP_LOGE(TAG, "SD media playback error");
        atomic_store(&source->sd_failed, true);
        xSemaphoreGive(source->sd_ctrl_sem);
    }
    return ESP_OK;
}

static void sd_ctrl_task(void *arg)
{
    audio_source_t *source = arg;

    while (!atomic_load(&source->sd_stopping)) {
        xSemaphoreTake(source->sd_ctrl_sem, pdMS_TO_TICKS(100));
        if (atomic_load(&source->sd_stopping)) {
            break;
        }
        if (atomic_exchange(&source->sd_failed, false)) {
            atomic_store(&source->sd_active, false);
            break;
        }
        if (atomic_exchange(&source->sd_replay, false) && source->sd_player != NULL) {
            esp_player_service_stop(source->sd_player, 0);
            if (atomic_load(&source->sd_stopping)) {
                break;
            }
            esp_err_t ret = esp_player_service_set_url(source->sd_player, 0, source->sd_url);
            if (atomic_load(&source->sd_stopping)) {
                break;
            }
            if (ret == ESP_OK) {
                ret = esp_player_service_play(source->sd_player, 0);
            }
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Loop replay failed: %s", esp_err_to_name(ret));
                atomic_store(&source->sd_active, false);
                break;
            }
        }
    }
    xSemaphoreGive(source->sd_ctrl_done);
    vTaskDelete(NULL);
}

static void stop_sd_player_locked(audio_source_t *source)
{
    atomic_store(&source->sd_active, false);
    atomic_store(&source->sd_stopping, true);
    if (source->sd_ctrl_sem != NULL) {
        xSemaphoreGive(source->sd_ctrl_sem);
    }
    if (source->sd_task_running && source->sd_ctrl_done != NULL) {
        xSemaphoreTake(source->sd_ctrl_done, portMAX_DELAY);
        source->sd_task_running = false;
    }
    if (source->sd_player != NULL) {
        esp_player_service_stop(source->sd_player, 0);
        esp_service_stop(ESP_SERVICE_BASE(source->sd_player));
        esp_player_service_destroy(source->sd_player);
        source->sd_player = NULL;
    }
    if (source->sd_ring != NULL) {
        xStreamBufferReset(source->sd_ring);
    }
}

static esp_err_t provider_get_track_num(void *ctx, uint16_t *out_num)
{
    *out_num = 1;
    return ESP_OK;
}

static esp_err_t provider_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    audio_source_stream_t *stream = ctx;

    if (index != 0) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_info = stream->track;
    return ESP_OK;
}

static esp_err_t provider_set_event_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    audio_source_stream_t *stream = ctx;

    xSemaphoreTake(stream->lock, portMAX_DELAY);
    stream->event_cb = cb;
    stream->event_ctx = event_ctx;
    xSemaphoreGive(stream->lock);
    return ESP_OK;
}

static esp_err_t provider_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    audio_source_stream_t *stream = ctx;
    audio_source_t *source = stream->source;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    TickType_t poll = pdMS_TO_TICKS(POLL_MS);

    if (poll == 0) {
        poll = 1;
    }
    for (;;) {
        xSemaphoreTake(stream->lock, portMAX_DELAY);
        if (stream->aborted) {
            xSemaphoreGive(stream->lock);
            return ESP_ERR_INVALID_STATE;
        }
        int64_t now = esp_timer_get_time();
        if (stream->running && now >= stream->next_us) {
            if (!atomic_load(&source->sd_active)) {
                xSemaphoreGive(stream->lock);
                return ESP_ERR_INVALID_STATE;
            }
            size_t got = xStreamBufferReceive(source->sd_ring, stream->frame, stream->bytes, 0);
            if (got < stream->bytes) {
                memset(stream->frame + got, 0, stream->bytes - got);
            }
            stream->frames++;
            atomic_fetch_add(&source->sd_frames, 1);
            stream->next_us = (now - stream->next_us > LATE_US) ? now + FRAME_US : stream->next_us + FRAME_US;
            out_frame->track_id = stream->track.id;
            out_frame->type = ESP_MEDIA_TRACK_TYPE_AUDIO;
            out_frame->data = stream->frame;
            out_frame->size = stream->bytes;
            out_frame->pts = (int64_t)stream->frames * FRAME_MS;
            out_frame->dts = out_frame->pts;
            out_frame->flags = 0;
            xSemaphoreGive(stream->lock);
            return ESP_OK;
        }
        xSemaphoreGive(stream->lock);
        if (timeout_ms == 0 || esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        xSemaphoreTake(stream->wake, poll);
    }
}

static esp_err_t provider_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    if (out_frame == NULL || out_frame->data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *buffer = out_frame->data;
    size_t capacity = out_frame->size;
    esp_err_t ret = provider_acquire_frame(ctx, out_frame, timeout_ms);

    if (ret != ESP_OK) {
        return ret;
    }
    if (out_frame->size > capacity) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buffer, out_frame->data, out_frame->size);
    out_frame->data = buffer;
    return ESP_OK;
}

static esp_err_t provider_release_frame(void *ctx, esp_media_frame_t *frame)
{
    return ESP_OK;
}

static esp_err_t provider_abort(void *ctx)
{
    notify_abort(ctx);
    return ESP_OK;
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

static esp_err_t media_get_role(esp_service_t *service, esp_media_role_t *out_role)
{
    *out_role = ESP_MEDIA_ROLE_SRC;
    return ESP_OK;
}

static esp_err_t media_get_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                    esp_media_provider_t *out_provider)
{
    audio_source_t *source = (audio_source_t *)service;

    if (stream >= AUDIO_SOURCE_STREAMS || out_provider == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(source->stream[stream].lock, portMAX_DELAY);
    source->stream[stream].aborted = false;
    xSemaphoreGive(source->stream[stream].lock);
    out_provider->ops = &s_provider_ops;
    out_provider->ctx = &source->stream[stream];
    return ESP_OK;
}

static const esp_media_service_ops_t s_media_ops = {
    .get_role = media_get_role,
    .get_provider = media_get_provider,
};

static esp_err_t source_on_start(esp_service_t *service)
{
    audio_source_t *source = (audio_source_t *)service;
    int64_t now = esp_timer_get_time();

    for (int i = 0; i < AUDIO_SOURCE_STREAMS; i++) {
        xSemaphoreTake(source->stream[i].lock, portMAX_DELAY);
        source->stream[i].running = true;
        source->stream[i].next_us = now;
        source->stream[i].frames = 0;
        xSemaphoreGive(source->stream[i].lock);
    }
    return ESP_OK;
}

static esp_err_t source_on_stop(esp_service_t *service)
{
    audio_source_t *source = (audio_source_t *)service;

    for (int i = 0; i < AUDIO_SOURCE_STREAMS; i++) {
        xSemaphoreTake(source->stream[i].lock, portMAX_DELAY);
        source->stream[i].running = false;
        xSemaphoreGive(source->stream[i].lock);
        notify_abort(&source->stream[i]);
    }
    return ESP_OK;
}

static const esp_service_ops_t s_service_ops = {
    .on_start = source_on_start,
    .on_stop = source_on_stop,
};

esp_err_t audio_source_create(const audio_source_cfg_t *cfg, audio_source_t **out_source)
{
    if (out_source == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_source = NULL;
    audio_source_t *source = calloc(1, sizeof(*source));
    if (source == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_media_service_config_t media_cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();

    media_cfg.name = (cfg != NULL && cfg->name != NULL) ? cfg->name : "audio_source";
    media_cfg.service_ops = &s_service_ops;
    media_cfg.media_ops = &s_media_ops;
    for (int i = 0; i < AUDIO_SOURCE_STREAMS; i++) {
        audio_source_stream_t *stream = &source->stream[i];

        stream->source = source;
        stream->track.id = 1;
        stream->track.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
        stream->track.info.audio.codec = ESP_FOURCC_PCM;
        stream->track.info.audio.sample_rate = s_sample_rate[i];
        stream->track.info.audio.bits_per_sample = 16;
        stream->track.info.audio.channel = s_channels[i];
        stream->bytes = s_sample_rate[i] * s_channels[i] * 2 / 100;
        stream->lock = xSemaphoreCreateMutex();
        stream->wake = xSemaphoreCreateBinary();
        stream->frame = malloc(stream->bytes);
        if (stream->lock == NULL || stream->wake == NULL || stream->frame == NULL) {
            audio_source_destroy(source);
            return ESP_ERR_NO_MEM;
        }
    }
    source->sd_ring_buf = heap_caps_malloc(SD_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (source->sd_ring_buf == NULL) {
        source->sd_ring_buf = malloc(SD_RING_BYTES);
    }
    source->sd_ctrl_sem = xSemaphoreCreateBinary();
    source->sd_ctrl_done = xSemaphoreCreateBinary();
    source->sd_api_lock = xSemaphoreCreateMutex();
    if (source->sd_ring_buf == NULL || source->sd_ctrl_sem == NULL || source->sd_ctrl_done == NULL ||
        source->sd_api_lock == NULL) {
        audio_source_destroy(source);
        return ESP_ERR_NO_MEM;
    }
    source->sd_ring = xStreamBufferCreateStatic(SD_RING_BYTES, 1, source->sd_ring_buf, &source->sd_ring_struct);
    esp_err_t ret = esp_media_service_init(&source->media, &media_cfg);
    if (ret != ESP_OK) {
        audio_source_destroy(source);
        return ret;
    }
    *out_source = source;
    return ESP_OK;
}

esp_err_t audio_source_destroy(audio_source_t *source)
{
    if (source == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (source->sd_api_lock != NULL) {
        xSemaphoreTake(source->sd_api_lock, portMAX_DELAY);
        stop_sd_player_locked(source);
        xSemaphoreGive(source->sd_api_lock);
    }
    esp_err_t ret = esp_media_service_deinit(ESP_SERVICE_BASE(&source->media));
    for (int i = 0; i < AUDIO_SOURCE_STREAMS; i++) {
        audio_source_stream_t *stream = &source->stream[i];

        free(stream->frame);
        if (stream->lock != NULL) {
            vSemaphoreDelete(stream->lock);
        }
        if (stream->wake != NULL) {
            vSemaphoreDelete(stream->wake);
        }
    }
    if (source->sd_ring != NULL) {
        vStreamBufferDelete(source->sd_ring);
    }
    free(source->sd_ring_buf);
    if (source->sd_ctrl_sem != NULL) {
        vSemaphoreDelete(source->sd_ctrl_sem);
    }
    if (source->sd_ctrl_done != NULL) {
        vSemaphoreDelete(source->sd_ctrl_done);
    }
    if (source->sd_api_lock != NULL) {
        vSemaphoreDelete(source->sd_api_lock);
    }
    free(source);
    return ret;
}

esp_service_t *audio_source_base(audio_source_t *source)
{
    return ESP_SERVICE_BASE(&source->media);
}

esp_err_t audio_source_set_media_file(audio_source_t *source, const char *path)
{
    if (source == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(source->sd_api_lock, portMAX_DELAY);
    stop_sd_player_locked(source);

    if (path == NULL || path[0] == '\0') {
        source->sd_url[0] = '\0';
        xSemaphoreGive(source->sd_api_lock);
        ESP_LOGI(TAG, "Stopped UL_MEDIA file source");
        return ESP_OK;
    }

    int written = 0;
    if (strstr(path, "://") != NULL) {
        written = snprintf(source->sd_url, sizeof(source->sd_url), "%s", path);
    } else if (path[0] == '/') {
        struct stat st = {0};
        if (stat(path, &st) != 0) {
            xSemaphoreGive(source->sd_api_lock);
            ESP_LOGW(TAG, "Media file not found: %s", path);
            return ESP_ERR_NOT_FOUND;
        }
        written = snprintf(source->sd_url, sizeof(source->sd_url), "file://%s", path);
    } else {
        xSemaphoreGive(source->sd_api_lock);
        return ESP_ERR_INVALID_ARG;
    }
    if (written < 0 || (size_t)written >= sizeof(source->sd_url)) {
        source->sd_url[0] = '\0';
        xSemaphoreGive(source->sd_api_lock);
        return ESP_ERR_INVALID_ARG;
    }

    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.name = "sd_src";
    cfg.max_stream_num = 1;
    esp_err_t ret = esp_player_service_create(&cfg, &source->sd_player);
    if (ret == ESP_OK) {
        esp_player_service_setup_t setup = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
        setup.out_writer = on_sd_pcm;
        setup.out_ctx = source;
        setup.fixed_out_sample_info.sample_rate = 48000;
        setup.fixed_out_sample_info.bits_per_sample = 16;
        setup.fixed_out_sample_info.channel = 2;
        ret = esp_player_service_apply_setup(source->sd_player, &setup);
    }
    if (ret == ESP_OK) {
        ret = esp_player_service_set_event_cb(source->sd_player, on_sd_player_event, source);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(source->sd_player));
    }
    if (ret == ESP_OK) {
        ret = esp_player_service_set_url(source->sd_player, 0, source->sd_url);
    }
    if (ret == ESP_OK) {
        atomic_store(&source->sd_stopping, false);
        atomic_store(&source->sd_replay, false);
        atomic_store(&source->sd_failed, false);
        atomic_store(&source->sd_frames, 0);
        atomic_store(&source->sd_peak, 0);
        atomic_store(&source->sd_active, true);
        ret = esp_player_service_play(source->sd_player, 0);
    }
    if (ret == ESP_OK) {
        xSemaphoreTake(source->sd_ctrl_done, 0);
        if (xTaskCreate(sd_ctrl_task, "sd_ctrl", SD_CTRL_STACK, source, SD_CTRL_PRIO, NULL) != pdPASS) {
            ret = ESP_ERR_NO_MEM;
        } else {
            source->sd_task_running = true;
        }
    }
    if (ret != ESP_OK) {
        stop_sd_player_locked(source);
        xSemaphoreGive(source->sd_api_lock);
        ESP_LOGE(TAG, "Start SD media %s failed: %s", source->sd_url, esp_err_to_name(ret));
        return ret;
    }

    xSemaphoreGive(source->sd_api_lock);
    ESP_LOGI(TAG, "Streaming %s on UL_MEDIA", source->sd_url);
    return ESP_OK;
}

void audio_source_get_sd_stats(audio_source_t *source, bool *out_active, uint32_t *out_frames, int32_t *out_peak)
{
    bool active = false;
    uint32_t frames = 0;
    int32_t peak = 0;

    if (source != NULL) {
        active = atomic_load(&source->sd_active);
        frames = atomic_load(&source->sd_frames);
        peak = atomic_load(&source->sd_peak);
    }
    if (out_active != NULL) {
        *out_active = active;
    }
    if (out_frames != NULL) {
        *out_frames = frames;
    }
    if (out_peak != NULL) {
        *out_peak = peak;
    }
}
