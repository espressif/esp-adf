/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_media_provider.h"

#include "ut_media_sink.h"

#define READ_MS        20
#define TASK_STACK     4096
#define TASK_PRIORITY  4
#define FRAME_MS       10

typedef struct {
    ut_media_sink_t        *sink;
    esp_media_provider_t    provider;
    esp_media_track_info_t  track;
    SemaphoreHandle_t       lock;   /*!< Guards task, restart, track and stats */
    SemaphoreHandle_t       wake;   /*!< Given for every frame that was read */
    ut_sink_stats_t         stats;  /*!< What this stream received */
    TaskHandle_t            task;
    bool                    stop_task;
    bool                    restart;      /*!< A track was announced while the reader was on its way out */
    int32_t                 last_sample;  /*!< First-channel sample before the current one */
    uint32_t                gap;          /*!< Silent frames since the last loud frame */
    bool                    loud_run;     /*!< Inside a run of loud frames */
} ut_sink_slot_t;

struct ut_media_sink {
    esp_media_service_t  service;
    ut_sink_slot_t       slot[UT_SINK_STREAMS];
    bool                 running;
    bool                 need_global_cache;
};

static bool linked(const ut_sink_slot_t *slot)
{
    return slot->provider.ops != NULL;
}

static void account(ut_sink_slot_t *slot, const esp_media_frame_t *frame)
{
    const int16_t *samples = frame->data;
    size_t step = (slot->track.info.audio.channel != 0) ? slot->track.info.audio.channel : 2;
    bool loud = false;
    bool unequal = false;
    int32_t peak = 0;
    uint32_t crossings = 0;
    uint32_t samples_count = 0;
    int32_t previous = slot->last_sample;

    for (size_t i = 0; i + step <= frame->size / 2; i += step) {
        int32_t sample = samples[i];
        int32_t magnitude = (sample < 0) ? -sample : sample;
        if (sample != 0) {
            loud = true;
            if ((previous < 0 && sample > 0) || (previous > 0 && sample < 0)) {
                crossings++;
            }
            previous = sample;
            samples_count++;
        }
        if (magnitude > peak) {
            peak = magnitude;
        }
        if (step == 2 && i + 1 < frame->size / 2 && sample != samples[i + 1]) {
            unequal = true;
        }
    }
    slot->last_sample = previous;

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    ut_sink_stats_t *stats = &slot->stats;
    stats->frames++;
    stats->unequal += unequal;
    stats->bytes += (uint32_t)frame->size;
    if (stats->frames == 1) {
        stats->first_pts = frame->pts;
    } else if (frame->pts - stats->last_pts != FRAME_MS) {
        stats->pts_breaks++;
    }
    stats->last_pts = frame->pts;
    if (loud) {
        if (slot->gap > stats->max_gap) {
            stats->max_gap = slot->gap;
        }
        slot->gap = 0;
        if (!slot->loud_run) {
            stats->loud_runs++;
            slot->loud_run = true;
        }
        stats->loud++;
        stats->crossings += crossings;
        stats->samples += samples_count;
    } else {
        stats->silent++;
        slot->loud_run = false;
        if (stats->loud > 0) {
            slot->gap++;
        }
    }
    if (peak > stats->peak) {
        stats->peak = peak;
    }
    if ((frame->flags & ESP_MEDIA_FRAME_FLAG_EOS) != 0) {
        stats->eos++;
    } else if (stats->eos > 0) {
        stats->after_eos++;
    }
    xSemaphoreGive(slot->lock);
    xSemaphoreGive(slot->wake);
}

/* Reads until the sink stops, the provider is aborted or the track is removed. */
static void reader_run(ut_sink_slot_t *slot)
{
    uint32_t control = ESP_MEDIA_FRAME_FLAG_TRACK_CHANGED | ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED;

    while (!slot->stop_task) {
        esp_media_frame_t frame = {.track_id = slot->track.id, .type = ESP_MEDIA_TRACK_TYPE_AUDIO};
        esp_err_t ret = esp_media_provider_acquire_frame(&slot->provider, &frame, READ_MS);
        if (ret == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (ret == ESP_ERR_NOT_FOUND) {
            /* The source announced its track again. */
            if (esp_media_provider_get_track_info(&slot->provider, 0, &slot->track) != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(READ_MS));
            }
            continue;
        }
        if (ret != ESP_OK) {
            break;
        }
        bool removed = (frame.flags & ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED) != 0;
        if ((frame.flags & control) == 0 && frame.data != NULL && frame.size != 0) {
            account(slot, &frame);
        }
        esp_media_provider_release_frame(&slot->provider, &frame);
        if (removed) {
            break;
        }
    }
}

static void reader_task(void *arg)
{
    ut_sink_slot_t *slot = arg;
    bool again = true;

    while (again) {
        reader_run(slot);
        xSemaphoreTake(slot->lock, portMAX_DELAY);
        /* A track announced while this reader was on its way out is read by the same task. */
        again = slot->restart && !slot->stop_task;
        slot->restart = false;
        if (!again) {
            slot->task = NULL;
        }
        xSemaphoreGive(slot->lock);
    }
    vTaskDelete(NULL);
}

static void reader_start(ut_sink_slot_t *slot)
{
    if (!linked(slot) || !slot->sink->running) {
        return;
    }
    xSemaphoreTake(slot->lock, portMAX_DELAY);
    if (slot->task != NULL) {
        slot->restart = true;
        slot->stop_task = false;
    } else {
        slot->stop_task = false;
        if (xTaskCreate(reader_task, "ut_sink", TASK_STACK / sizeof(StackType_t), slot, TASK_PRIORITY, &slot->task)
            != pdPASS) {
            slot->task = NULL;
        }
    }
    xSemaphoreGive(slot->lock);
}

static void reader_stop(ut_sink_slot_t *slot)
{
    slot->stop_task = true;
    if (linked(slot)) {
        esp_media_provider_abort(&slot->provider);
    }
    while (slot->task != NULL) {
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

static void on_provider_event(esp_media_provider_event_t event, const esp_media_track_info_t *info, void *ctx)
{
    ut_sink_slot_t *slot = ctx;

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    if (event == ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT) {
        slot->stats.aborts++;
    } else if (event == ESP_MEDIA_PROVIDER_EVENT_TRACK_ADDED && info != NULL) {
        slot->track = *info;
        slot->stats.added++;
    }
    xSemaphoreGive(slot->lock);
    if (event == ESP_MEDIA_PROVIDER_EVENT_TRACK_ADDED) {
        reader_start(slot);
    }
}

static esp_err_t sink_get_role(esp_service_t *service, esp_media_role_t *out_role)
{
    (void)service;
    *out_role = ESP_MEDIA_ROLE_SINK;
    return ESP_OK;
}

static esp_err_t sink_get_request(esp_service_t *service, esp_media_stream_id_t stream,
                                  esp_media_service_request_t *out_request)
{
    ut_media_sink_t *sink = (ut_media_sink_t *)service;

    if (stream >= UT_SINK_STREAMS) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_request, 0, sizeof(*out_request));
    out_request->need_global_cache = sink->need_global_cache;
    return ESP_OK;
}

static esp_err_t sink_set_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                   const esp_media_provider_t *provider)
{
    ut_media_sink_t *sink = (ut_media_sink_t *)service;

    if (stream >= UT_SINK_STREAMS) {
        return ESP_ERR_INVALID_ARG;
    }
    ut_sink_slot_t *slot = &sink->slot[stream];
    if (linked(slot)) {
        reader_stop(slot);
        esp_media_provider_set_event_cb(&slot->provider, NULL, NULL);
    }
    memset(&slot->provider, 0, sizeof(slot->provider));
    memset(&slot->track, 0, sizeof(slot->track));
    if (provider == NULL) {
        return ESP_OK;
    }
    slot->provider = *provider;
    esp_media_provider_get_track_info(&slot->provider, 0, &slot->track);
    esp_media_provider_set_event_cb(&slot->provider, on_provider_event, slot);
    reader_start(slot);
    return ESP_OK;
}

static esp_err_t sink_on_start(esp_service_t *service)
{
    ut_media_sink_t *sink = (ut_media_sink_t *)service;

    sink->running = true;
    for (esp_media_stream_id_t stream = 0; stream < UT_SINK_STREAMS; stream++) {
        reader_start(&sink->slot[stream]);
    }
    return ESP_OK;
}

static esp_err_t sink_on_stop(esp_service_t *service)
{
    ut_media_sink_t *sink = (ut_media_sink_t *)service;

    sink->running = false;
    for (esp_media_stream_id_t stream = 0; stream < UT_SINK_STREAMS; stream++) {
        reader_stop(&sink->slot[stream]);
    }
    return ESP_OK;
}

static const esp_service_ops_t s_service_ops = {
    .on_start = sink_on_start,
    .on_stop  = sink_on_stop,
};

static const esp_media_service_ops_t s_media_ops = {
    .get_role     = sink_get_role,
    .get_request  = sink_get_request,
    .set_provider = sink_set_provider,
};

ut_media_sink_t *ut_sink_create(void)
{
    ut_media_sink_t *sink = calloc(1, sizeof(*sink));
    if (sink == NULL) {
        return NULL;
    }
    esp_media_service_config_t cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();

    cfg.name = "ut_sink";
    cfg.service_ops = &s_service_ops;
    cfg.media_ops = &s_media_ops;
    if (esp_media_service_init(&sink->service, &cfg) != ESP_OK) {
        free(sink);
        return NULL;
    }
    for (esp_media_stream_id_t stream = 0; stream < UT_SINK_STREAMS; stream++) {
        ut_sink_slot_t *slot = &sink->slot[stream];

        slot->sink = sink;
        slot->lock = xSemaphoreCreateMutex();
        slot->wake = xSemaphoreCreateBinary();
        if (slot->lock == NULL || slot->wake == NULL) {
            ut_sink_destroy(sink);
            return NULL;
        }
    }
    return sink;
}

void ut_sink_destroy(ut_media_sink_t *sink)
{
    if (sink == NULL) {
        return;
    }
    sink->running = false;
    for (esp_media_stream_id_t stream = 0; stream < UT_SINK_STREAMS; stream++) {
        ut_sink_slot_t *slot = &sink->slot[stream];

        sink_set_provider(ESP_SERVICE_BASE(&sink->service), stream, NULL);
        if (slot->lock != NULL) {
            vSemaphoreDelete(slot->lock);
        }
        if (slot->wake != NULL) {
            vSemaphoreDelete(slot->wake);
        }
    }
    esp_media_service_deinit(ESP_SERVICE_BASE(&sink->service));
    free(sink);
}

void ut_sink_request_global_cache(ut_media_sink_t *sink, bool needed)
{
    sink->need_global_cache = needed;
}

esp_err_t ut_sink_link(ut_media_sink_t *sink, esp_media_stream_id_t stream, esp_bt_service_t *source,
                       esp_media_stream_id_t source_stream)
{
    return esp_media_service_link(ESP_SERVICE_BASE(source), source_stream, ESP_SERVICE_BASE(&sink->service), stream);
}

void ut_sink_unlink(ut_media_sink_t *sink, esp_media_stream_id_t stream)
{
    sink_set_provider(ESP_SERVICE_BASE(&sink->service), stream, NULL);
}

esp_err_t ut_sink_start(ut_media_sink_t *sink)
{
    return esp_service_start(ESP_SERVICE_BASE(&sink->service));
}

esp_err_t ut_sink_stop(ut_media_sink_t *sink)
{
    return esp_service_stop(ESP_SERVICE_BASE(&sink->service));
}

void ut_sink_stats(ut_media_sink_t *sink, esp_media_stream_id_t stream, ut_sink_stats_t *out)
{
    ut_sink_slot_t *slot = &sink->slot[stream];

    xSemaphoreTake(slot->lock, portMAX_DELAY);
    *out = slot->stats;
    xSemaphoreGive(slot->lock);
}

bool ut_sink_wait(ut_media_sink_t *sink, esp_media_stream_id_t stream, const ut_sink_stats_t *least, uint32_t timeout_ms)
{
    ut_sink_slot_t *slot = &sink->slot[stream];
    ut_sink_stats_t now;

    for (uint32_t waited = 0;; waited += 10) {
        ut_sink_stats(sink, stream, &now);
        if (now.frames >= least->frames && now.loud >= least->loud && now.eos >= least->eos &&
            now.aborts >= least->aborts && now.added >= least->added) {
            return true;
        }
        if (waited >= timeout_ms) {
            return false;
        }
        xSemaphoreTake(slot->wake, pdMS_TO_TICKS(10));
    }
}
