/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"
#include "esp_media_provider.h"
#include "esp_timer.h"

#include "ut_pcm_source.h"

#define TONE_HZ         997.0f
#define TONE_AMPLITUDE  20000
#define TWO_PI          6.2831853f
#define POLL_MS         5
#define SAMPLE_BYTES    2  /*!< Bytes of one sample of the tone generator */

typedef struct {
    ut_pcm_source_t               *source;
    esp_media_track_info_t         track;   /*!< Reported to the consumer; type is 0 until the format is set */
    SemaphoreHandle_t              lock;    /*!< Guards the queue, the counters, the aborted flag and the callback */
    SemaphoreHandle_t              wake;    /*!< Given when a frame is queued or the stream is aborted */
    uint8_t                       *frames;  /*!< UT_SOURCE_FRAMES frames of the stream format */
    uint16_t                       size[UT_SOURCE_FRAMES];
    int                            head;     /*!< Slot the consumer takes next */
    int                            count;    /*!< Queued frames */
    bool                           held;     /*!< The consumer holds the frame it took last */
    bool                           aborted;  /*!< A sink aborted the stream; nothing is delivered until the next link */
    uint32_t                       frame_bytes;
    uint32_t                       served;  /*!< Frames handed over, for the pts */
    float                          phase;   /*!< Tone generator */
    esp_media_provider_event_cb_t  event_cb;
    void                          *event_ctx;
    ut_source_stats_t              stats;
} ut_source_slot_t;

struct ut_pcm_source {
    esp_media_service_t  service;
    ut_source_slot_t     slot[UT_SOURCE_STREAMS];
};

static bool valid_stream(esp_media_stream_id_t stream)
{
    return stream < UT_SOURCE_STREAMS;
}

/* Tells the consumer that the stream is over; runs outside the lock because the callback may look at the stream. */
static void notify_abort(ut_source_slot_t *slot)
{
    esp_media_provider_event_cb_t cb = NULL;
    void *ctx = NULL;

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    if (!slot->aborted) {
        slot->aborted = true;
        slot->stats.aborts++;
        cb = slot->event_cb;
        ctx = slot->event_ctx;
        if (cb != NULL) {
            slot->stats.cb_calls++;
        }
    }
    xSemaphoreGive(slot->lock);
    xSemaphoreGive(slot->wake);
    if (cb != NULL) {
        cb(ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT, NULL, ctx);
    }
}

static esp_err_t source_get_track_num(void *ctx, uint16_t *out_num)
{
    ut_source_slot_t *slot = ctx;

    *out_num = (slot->track.type == ESP_MEDIA_TRACK_TYPE_AUDIO) ? 1 : 0;
    return ESP_OK;
}

static esp_err_t source_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    ut_source_slot_t *slot = ctx;

    if (index != 0 || slot->track.type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_info = slot->track;
    return ESP_OK;
}

static esp_err_t source_set_event_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    ut_source_slot_t *slot = ctx;

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    slot->event_cb = cb;
    slot->event_ctx = event_ctx;
    if (cb != NULL) {
        slot->stats.cb_sets++;
        slot->stats.cb_registered = true;
    } else {
        slot->stats.cb_clears++;
        slot->stats.cb_registered = false;
    }
    xSemaphoreGive(slot->lock);
    return ESP_OK;
}

static esp_err_t source_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    ut_source_slot_t *slot = ctx;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    for (uint32_t waited = 0;; waited += POLL_MS) {
        xSemaphoreTake(slot->lock, portMAX_DELAY);
        if (slot->aborted) {
            xSemaphoreGive(slot->lock);
            return ESP_ERR_INVALID_STATE;
        }
        if (slot->count > 0) {
            int slot_index = slot->head;
            slot->head = (slot->head + 1) % UT_SOURCE_FRAMES;
            slot->count--;
            slot->held = true;
            slot->stats.frames++;
            slot->stats.bytes += slot->size[slot_index];
            out_frame->track_id = slot->track.id;
            out_frame->type = ESP_MEDIA_TRACK_TYPE_AUDIO;
            out_frame->data = slot->frames + (size_t)slot_index * slot->frame_bytes;
            out_frame->size = slot->size[slot_index];
            out_frame->pts = (int64_t)slot->served * UT_SOURCE_FRAME_MS;
            out_frame->dts = out_frame->pts;
            out_frame->flags = 0;
            slot->served++;
            xSemaphoreGive(slot->lock);
            return ESP_OK;
        }
        xSemaphoreGive(slot->lock);
        if (timeout_ms == 0 || esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        xSemaphoreTake(slot->wake, pdMS_TO_TICKS(POLL_MS));
    }
}

static esp_err_t source_release_frame(void *ctx, esp_media_frame_t *frame)
{
    ut_source_slot_t *slot = ctx;

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    slot->held = false;
    xSemaphoreGive(slot->lock);
    return ESP_OK;
}

static esp_err_t source_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    if (out_frame == NULL || out_frame->data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    void *buffer = out_frame->data;
    size_t capacity = out_frame->size;
    esp_err_t ret = source_acquire_frame(ctx, out_frame, timeout_ms);
    if (ret != ESP_OK) {
        return ret;
    }
    if (out_frame->size > capacity) {
        source_release_frame(ctx, out_frame);
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(buffer, out_frame->data, out_frame->size);
    out_frame->data = buffer;
    return source_release_frame(ctx, out_frame);
}

static esp_err_t source_abort(void *ctx)
{
    notify_abort(ctx);
    return ESP_OK;
}

static const esp_media_provider_ops_t s_provider_ops = {
    .get_track_num  = source_get_track_num,
    .get_track_info = source_get_track_info,
    .set_event_cb   = source_set_event_cb,
    .acquire_frame  = source_acquire_frame,
    .read_frame     = source_read_frame,
    .release_frame  = source_release_frame,
    .abort          = source_abort,
};

static esp_err_t source_get_role(esp_service_t *service, esp_media_role_t *out_role)
{
    *out_role = ESP_MEDIA_ROLE_SRC;
    return ESP_OK;
}

/* Test double behavior: clear aborted in get_provider() so relinking recovers the stream (unlike
   esp_audio_capture_service, which recovers on service start or esp_capture_service_enable_stream(..., true)). */
static esp_err_t source_get_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                     esp_media_provider_t *out_provider)
{
    ut_pcm_source_t *source = (ut_pcm_source_t *)service;

    if (!valid_stream(stream) || out_provider == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(source->slot[stream].lock, portMAX_DELAY);
    source->slot[stream].aborted = false;
    xSemaphoreGive(source->slot[stream].lock);
    out_provider->ops = &s_provider_ops;
    out_provider->ctx = &source->slot[stream];
    return ESP_OK;
}

static esp_err_t source_on_stop(esp_service_t *service)
{
    ut_pcm_source_t *source = (ut_pcm_source_t *)service;

    for (esp_media_stream_id_t stream = 0; stream < UT_SOURCE_STREAMS; stream++) {
        ut_source_slot_t *slot = &source->slot[stream];
        esp_media_provider_event_cb_t cb = NULL;
        void *ctx = NULL;

        xSemaphoreTake(slot->lock, portMAX_DELAY);
        if (!slot->aborted) {
            slot->aborted = true;
            slot->stats.aborts++;
        }
        cb = slot->event_cb;
        ctx = slot->event_ctx;
        if (cb != NULL) {
            slot->stats.cb_calls++;
        }
        xSemaphoreGive(slot->lock);
        xSemaphoreGive(slot->wake);
        if (cb != NULL) {
            cb(ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT, NULL, ctx);
        }
    }
    return ESP_OK;
}

static const esp_service_ops_t s_service_ops = {
    .on_stop = source_on_stop,
};

static const esp_media_service_ops_t s_media_ops = {
    .get_role     = source_get_role,
    .get_provider = source_get_provider,
};

ut_pcm_source_t *ut_source_create(void)
{
    ut_pcm_source_t *source = calloc(1, sizeof(*source));
    if (source == NULL) {
        return NULL;
    }
    esp_media_service_config_t cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();

    cfg.name = "ut_source";
    cfg.service_ops = &s_service_ops;
    cfg.media_ops = &s_media_ops;
    if (esp_media_service_init(&source->service, &cfg) != ESP_OK) {
        free(source);
        return NULL;
    }
    for (esp_media_stream_id_t stream = 0; stream < UT_SOURCE_STREAMS; stream++) {
        ut_source_slot_t *slot = &source->slot[stream];

        slot->source = source;
        slot->track.id = (uint16_t)(stream + 1);
        slot->lock = xSemaphoreCreateMutex();
        slot->wake = xSemaphoreCreateBinary();
        if (slot->lock == NULL || slot->wake == NULL) {
            ut_source_destroy(source);
            return NULL;
        }
    }
    return source;
}

esp_service_t *ut_source_base(ut_pcm_source_t *source)
{
    return ESP_SERVICE_BASE(&source->service);
}

void ut_source_destroy(ut_pcm_source_t *source)
{
    if (source == NULL) {
        return;
    }
    /* Stopping the service tells the consumers, which still needs the locks. */
    esp_media_service_deinit(ESP_SERVICE_BASE(&source->service));
    for (esp_media_stream_id_t stream = 0; stream < UT_SOURCE_STREAMS; stream++) {
        ut_source_slot_t *slot = &source->slot[stream];

        free(slot->frames);
        if (slot->lock != NULL) {
            vSemaphoreDelete(slot->lock);
        }
        if (slot->wake != NULL) {
            vSemaphoreDelete(slot->wake);
        }
    }
    free(source);
}

esp_err_t ut_source_set_format(ut_pcm_source_t *source, esp_media_stream_id_t stream, esp_media_codec_fourcc_t codec,
                               uint32_t sample_rate, uint8_t channels, uint8_t bits)
{
    if (source == NULL || !valid_stream(stream) || codec == 0 || sample_rate == 0 || channels == 0 || bits == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    ut_source_slot_t *slot = &source->slot[stream];
    uint32_t frame_bytes = (uint32_t)sample_rate * channels * (bits / 8) * UT_SOURCE_FRAME_MS / 1000;
    uint8_t *frames = heap_caps_calloc(UT_SOURCE_FRAMES, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (frames == NULL) {
        return ESP_ERR_NO_MEM;
    }
    free(slot->frames);
    slot->frames = frames;
    slot->frame_bytes = frame_bytes;
    slot->track.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
    slot->track.info.audio.codec = codec;
    slot->track.info.audio.sample_rate = sample_rate;
    slot->track.info.audio.channel = channels;
    slot->track.info.audio.bits_per_sample = bits;
    slot->head = 0;
    slot->count = 0;
    slot->held = false;
    slot->served = 0;
    slot->phase = 0.0f;
    return ESP_OK;
}

esp_err_t ut_source_push(ut_pcm_source_t *source, esp_media_stream_id_t stream, const void *pcm, uint32_t bytes)
{
    if (source == NULL || !valid_stream(stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    ut_source_slot_t *slot = &source->slot[stream];
    esp_err_t ret = ESP_OK;

    if (bytes > slot->frame_bytes) {
        bytes = slot->frame_bytes;
    }
    xSemaphoreTake(slot->lock, portMAX_DELAY);
    int capacity = UT_SOURCE_FRAMES - (slot->held ? 1 : 0);
    if (slot->frames == NULL || slot->count >= capacity) {
        slot->stats.refused++;
        ret = ESP_ERR_NO_MEM;
    } else {
        int index = (slot->head + slot->count) % UT_SOURCE_FRAMES;
        memcpy(slot->frames + (size_t)index * slot->frame_bytes, pcm, bytes);
        slot->size[index] = (uint16_t)bytes;
        slot->count++;
    }
    xSemaphoreGive(slot->lock);
    if (ret == ESP_OK) {
        xSemaphoreGive(slot->wake);
    }
    return ret;
}

int ut_source_push_tone(ut_pcm_source_t *source, esp_media_stream_id_t stream, uint32_t frames)
{
    if (source == NULL || !valid_stream(stream)) {
        return 0;
    }
    ut_source_slot_t *slot = &source->slot[stream];
    int channels = slot->track.info.audio.channel;
    int queued = 0;
    uint32_t frame_bytes = slot->frame_bytes;

    if (frame_bytes == 0 || slot->track.info.audio.bits_per_sample != 16) {
        return 0;
    }
    uint8_t *frame = malloc(frame_bytes);
    if (frame == NULL) {
        return 0;
    }
    int samples = (int)(frame_bytes / (channels * SAMPLE_BYTES));
    for (uint32_t f = 0; f < frames; f++) {
        int16_t *pcm = (int16_t *)frame;

        for (int i = 0; i < samples; i++) {
            int16_t value = (int16_t)(sinf(slot->phase) * TONE_AMPLITUDE);

            for (int c = 0; c < channels; c++) {
                pcm[i * channels + c] = value;
            }
            slot->phase += TWO_PI * TONE_HZ / (float)slot->track.info.audio.sample_rate;
            if (slot->phase >= TWO_PI) {
                slot->phase -= TWO_PI;
            }
        }
        if (ut_source_push(source, stream, frame, frame_bytes) != ESP_OK) {
            break;
        }
        queued++;
    }
    free(frame);
    return queued;
}

esp_err_t ut_source_link(ut_pcm_source_t *source, esp_media_stream_id_t stream, esp_bt_service_t *sink,
                         esp_media_stream_id_t sink_stream)
{
    return esp_media_service_link(ESP_SERVICE_BASE(&source->service), stream, ESP_SERVICE_BASE(sink), sink_stream);
}

esp_err_t ut_source_unlink(ut_pcm_source_t *source, esp_bt_service_t *sink, esp_media_stream_id_t sink_stream)
{
    return esp_media_service_unlink(ESP_SERVICE_BASE(&source->service), 0, ESP_SERVICE_BASE(sink), sink_stream);
}

esp_err_t ut_source_start(ut_pcm_source_t *source)
{
    return esp_service_start(ESP_SERVICE_BASE(&source->service));
}

esp_err_t ut_source_stop(ut_pcm_source_t *source)
{
    return esp_service_stop(ESP_SERVICE_BASE(&source->service));
}

void ut_source_stats(ut_pcm_source_t *source, esp_media_stream_id_t stream, ut_source_stats_t *out)
{
    ut_source_slot_t *slot = &source->slot[stream];

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    *out = slot->stats;
    xSemaphoreGive(slot->lock);
}

bool ut_source_wait(ut_pcm_source_t *source, esp_media_stream_id_t stream, uint32_t frames, uint32_t timeout_ms)
{
    ut_source_slot_t *slot = &source->slot[stream];

    for (uint32_t waited = 0;; waited += POLL_MS) {
        ut_source_stats_t stats = {0};

        ut_source_stats(source, stream, &stats);
        if (stats.frames >= frames) {
            return true;
        }
        if (waited >= timeout_ms) {
            return false;
        }
        /* One tick at least, so a slow tick rate does not turn the wait into a busy loop. */
        xSemaphoreTake(slot->wake, (pdMS_TO_TICKS(POLL_MS) != 0) ? pdMS_TO_TICKS(POLL_MS) : 1);
    }
}
