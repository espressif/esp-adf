/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "esp_gmf_oal_mem.h"
#include "esp_gmf_oal_thread.h"
#include "lite_audio_priv.h"

#define LITE_DEFAULT_RATE       (16000U)
#define LITE_DEFAULT_FRAME_MS   (20U)
#define LITE_DEFAULT_QUEUE      (8192U)
#define LITE_DEFAULT_MAX_FRAME  (16384U)
#define LITE_STOP_TIMEOUT_MS    (3000U)
#define LITE_ALL_TASK_BITS  \
    (LITE_CODEC_READY | LITE_CODEC_DONE | LITE_RECORD_READY | LITE_RECORD_DONE | LITE_TONE_DONE)
#define LITE_MIN_QUEUE_BYTES    (LITE_PCM_CHUNK + sizeof(lite_packet_t) + 16U)
#define LITE_QUEUE_ALIGNMENT    (8U)
#define LITE_QUEUE_PREFIX       (sizeof(uint32_t))
#define LITE_MAX_BUFFER_BYTES   (1024U * 1024U)
#define LITE_MIN_IO_STACK       (2048U)
#define LITE_MIN_CODEC_STACK    (4096U)
#define LITE_AUTO_OPUS_STACK    (32768U)
#define LITE_AUTO_DECODE_STACK  (16384U)
#define LITE_AUTO_WAKE_STACK    (8192U)
#define LITE_AUTO_RECORD_STACK  (4096U)

static const char *const TAG = "LITE_AUDIO";

TickType_t lite_wait_ticks(uint32_t timeout_ms)
{
    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    return ticks == 0 && timeout_ms != 0 ? 1 : ticks;
}

esp_err_t lite_audio_err(esp_audio_err_t ret, const char *operation)
{
    if (ret == ESP_AUDIO_ERR_OK) {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "%s failed: audio codec error %d", operation, ret);
    switch (ret) {
        case ESP_AUDIO_ERR_MEM_LACK:
            return ESP_ERR_NO_MEM;
        case ESP_AUDIO_ERR_NOT_SUPPORT:
            return ESP_ERR_NOT_SUPPORTED;
        case ESP_AUDIO_ERR_INVALID_PARAMETER:
            return ESP_ERR_INVALID_ARG;
        default:
            return ESP_FAIL;
    }
}

size_t lite_queue_record_size(size_t payload_size)
{
    /* GMF adds a four-byte header. Pad records so metadata and PCM stay aligned. */
    size_t size = sizeof(lite_packet_t) + payload_size + LITE_QUEUE_PREFIX + sizeof(uint32_t);
    return (size + LITE_QUEUE_ALIGNMENT - 1) / LITE_QUEUE_ALIGNMENT * LITE_QUEUE_ALIGNMENT - sizeof(uint32_t);
}

static lite_packet_t *queue_packet(void *record)
{
    return (lite_packet_t *)((uint8_t *)record + LITE_QUEUE_PREFIX);
}

esp_err_t lite_queue_read(esp_gmf_data_queue_t *queue, lite_packet_t **out_packet, uint32_t timeout_ms)
{
    void *data = NULL;
    int size = 0;
    int ret = esp_gmf_data_queue_acquire_read(queue, &data, &size, timeout_ms);
    if (ret != 0) {
        return ret == ESP_GMF_IO_TIMEOUT ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }
    lite_packet_t *packet = queue_packet(data);
    if (size < (int)lite_queue_record_size(0) || (size_t)size != lite_queue_record_size(packet->size)) {
        esp_gmf_data_queue_release_read(queue);
        return ESP_FAIL;
    }
    *out_packet = packet;
    return ESP_OK;
}

esp_err_t lite_queue_write(esp_gmf_data_queue_t *queue, const lite_packet_t *packet, const void *data,
                           uint32_t timeout_ms)
{
    void *buffer = NULL;
    int size = (int)lite_queue_record_size(packet->size);
    int ret = esp_gmf_data_queue_acquire_write(queue, &buffer, size, timeout_ms);
    if (ret != 0) {
        return ret == ESP_GMF_IO_ABORT ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }
    lite_packet_t *stored = queue_packet(buffer);
    memcpy(stored, packet, sizeof(*packet));
    if (packet->size != 0) {
        memcpy(stored + 1, data, packet->size);
    }
    return esp_gmf_data_queue_release_write(queue, size) == 0 ? ESP_OK : ESP_FAIL;
}

void lite_codec_wake(esp_lite_audio_service_t *service)
{
    if (service != NULL && service->wake_sem != NULL) {
        (void)xSemaphoreGive(service->wake_sem);
    }
}

static void release_event(const void *payload, void *ctx)
{
    (void)ctx;
    esp_gmf_oal_free((void *)payload);
}

void lite_emit(esp_lite_audio_service_t *service, esp_lite_audio_event_id_t id, esp_err_t error)
{
    esp_err_t ret = ESP_OK;
    if (id == ESP_LITE_AUDIO_EVENT_ERROR) {
        esp_err_t *payload = esp_gmf_oal_malloc(sizeof(*payload));
        if (payload == NULL) {
            ESP_LOGW(TAG, "Publish audio event: no memory for event %d", id);
            return;
        }
        *payload = error;
        ret = esp_service_publish_event(ESP_SERVICE_BASE(service), id, payload, sizeof(*payload), release_event, NULL);
    } else {
        ret = esp_service_publish_event(ESP_SERVICE_BASE(service), id, NULL, 0, NULL, NULL);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Publish audio event %d: %s", id, esp_err_to_name(ret));
    }
}

void lite_fail(esp_lite_audio_service_t *service, esp_err_t error, const char *operation)
{
    int expected = ESP_OK;
    if (atomic_compare_exchange_strong(&service->error, &expected, error)) {
        ESP_LOGE(TAG, "%s failed: %s", operation, esp_err_to_name(error));
        lite_emit(service, ESP_LITE_AUDIO_EVENT_ERROR, error);
    }
    atomic_store(&service->stopping, true);
    lite_record_abort(service);
    lite_codec_wake(service);
}

static bool valid_task(const esp_service_thread_cfg_t *cfg, uint32_t min_stack)
{
    return cfg->stack_size >= min_stack && cfg->stack_size <= LITE_MAX_BUFFER_BYTES &&
           cfg->priority > tskIDLE_PRIORITY && cfg->priority < configMAX_PRIORITIES &&
           (cfg->core_id == ESP_SERVICE_THREAD_CORE_NO_AFFINITY ||
            (cfg->core_id >= 0 && cfg->core_id < portNUM_PROCESSORS));
}

static esp_err_t task_create(esp_lite_audio_service_t *service, TaskFunction_t function, const char *name,
                             const esp_service_thread_cfg_t *cfg, uint32_t min_stack, EventBits_t done_bit)
{
    esp_service_thread_cfg_t thread_cfg = *cfg;
    const char *svc_name = ESP_SERVICE_BASE(service)->name;
    esp_service_thread_request_t request = {
        .service_name = (svc_name != NULL && svc_name[0] != '\0') ? svc_name : "lite_audio",
        .thread_name = name,
    };
    if (esp_service_scheduler_get_thread_cfg(&request, cfg, &thread_cfg) != ESP_OK ||
        !valid_task(&thread_cfg, min_stack)) {
        thread_cfg = *cfg;
    }
    int core = thread_cfg.core_id == ESP_SERVICE_THREAD_CORE_NO_AFFINITY ? tskNO_AFFINITY : (int)thread_cfg.core_id;
    if (esp_gmf_oal_thread_create(NULL, name, function, service, thread_cfg.stack_size,
                                  thread_cfg.priority, thread_cfg.is_ext, core) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Create '%s' failed: no memory for %" PRIu32 " stack bytes", name, thread_cfg.stack_size);
        return ESP_ERR_NO_MEM;
    }
    service->started_tasks |= done_bit;
    return ESP_OK;
}

void lite_task_exit(esp_lite_audio_service_t *service, EventBits_t done_bit)
{
    ESP_LOGD(TAG, "Exit task '%s': min free stack %u B", pcTaskGetName(NULL),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xEventGroupSetBits(service->tasks, done_bit);
    esp_gmf_oal_thread_delete(NULL);
}

static void lite_codec_task(void *arg)
{
    esp_lite_audio_service_t *service = arg;
    lite_record_enc_t *enc = NULL;
    lite_playback_ctx_t *play = NULL;
    esp_err_t ret = lite_record_enc_open(service, &enc);
    if (ret == ESP_OK) {
        ret = lite_playback_open(service, &play);
    }
    if (ret != ESP_OK) {
        lite_fail(service, ret, "Start codec");
        xEventGroupSetBits(service->tasks, LITE_CODEC_READY);
        goto cleanup;
    }
    xEventGroupSetBits(service->tasks, LITE_CODEC_READY);

    while (!atomic_load(&service->stopping)) {
        bool did_work = lite_record_enc_step(service, enc);
        TickType_t wait = portMAX_DELAY;
        if (lite_playback_tone_step(service, play)) {
            did_work = true;
        } else if (lite_playback_stream_step(service, play, did_work ? 0 : LITE_IDLE_WAIT_MS, &wait)) {
            did_work = true;
        }
        if (!did_work && !atomic_load(&service->stopping)) {
            (void)xSemaphoreTake(service->wake_sem, wait);
        }
    }

cleanup:
    lite_record_enc_close(enc);
    lite_playback_close(service, play);
    lite_task_exit(service, LITE_CODEC_DONE);
}

static bool valid_audio_bits(uint8_t bits, bool allow_wide_pcm)
{
    return bits == 0 || bits == 16 || (allow_wide_pcm && (bits == 24 || bits == 32));
}

static bool valid_audio(const esp_media_audio_info_t *info, bool allow_wide_pcm)
{
    return info->sample_rate >= 8000 && info->sample_rate <= 96000 && info->channel >= 1 && info->channel <= 2 &&
           valid_audio_bits(info->bits_per_sample, allow_wide_pcm);
}

static bool valid_opus_rate(uint32_t sample_rate)
{
    return sample_rate == 8000U || sample_rate == 12000U || sample_rate == 16000U ||
           sample_rate == 24000U || sample_rate == 48000U;
}

static bool valid_aac_rate(uint32_t sample_rate)
{
    return sample_rate == 8000U || sample_rate == 11025U || sample_rate == 12000U ||
           sample_rate == 16000U || sample_rate == 22050U || sample_rate == 24000U ||
           sample_rate == 32000U || sample_rate == 44100U || sample_rate == 48000U ||
           sample_rate == 64000U || sample_rate == 88200U || sample_rate == 96000U;
}

static esp_err_t validate_record_cfg(const esp_lite_audio_service_cfg_t *in, const esp_lite_audio_service_cfg_t *out)
{
    const esp_lite_audio_record_cfg_t *record = &out->record;
#ifndef CONFIG_ESP_LITE_AUDIO_WAKEWORD
    if ((record->afe.mask & ESP_LITE_AUDIO_AFE_WAKEWORD) != 0) {
        ESP_LOGE(TAG, "Create failed: WakeNet compiled out");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* CONFIG_ESP_LITE_AUDIO_WAKEWORD */
    if (!lite_record_codec_supported(record->audio_info.codec)) {
        ESP_LOGE(TAG, "Create failed: unsupported record codec 0x%08" PRIx32, record->audio_info.codec);
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint64_t pcm_bytes = (uint64_t)record->audio_info.sample_rate * record->frame_ms * sizeof(int16_t) / 1000;
    if (out->audio_info.sample_rate != record->audio_info.sample_rate) {
        pcm_bytes += sizeof(int16_t) * 4U;
    }
    if ((record->afe.mask & ~ESP_LITE_AUDIO_AFE_WAKEWORD) != 0 ||
        (in->record.afe.wake.model_partition != NULL && in->record.afe.wake.model_partition[0] == '\0') ||
        !valid_audio(&record->audio_info, false) || record->audio_info.channel != 1 ||
        record->mic_gain_db < -1 || record->mic_gain_db > 60 ||
        record->frame_ms < 5 || record->frame_ms > 120 ||
        (record->audio_info.codec == ESP_AUDIO_TYPE_OPUS &&
         (!lite_record_opus_frame_ms_valid(record->frame_ms) ||
          !valid_opus_rate(record->audio_info.sample_rate))) ||
        (record->audio_info.codec == ESP_AUDIO_TYPE_AMRNB &&
         record->audio_info.sample_rate != 8000U) ||
        (record->audio_info.codec == ESP_AUDIO_TYPE_AAC &&
         !valid_aac_rate(record->audio_info.sample_rate)) ||
        (record->audio_info.sample_rate * record->frame_ms) % 1000 != 0 ||
        (out->audio_info.sample_rate * record->frame_ms) % 1000 != 0 ||
        ((record->afe.mask & ESP_LITE_AUDIO_AFE_WAKEWORD) != 0 &&
         record->audio_info.sample_rate != LITE_DEFAULT_RATE) ||
        lite_queue_record_size(pcm_bytes) + sizeof(int) > out->queue_bytes) {
        ESP_LOGE(TAG, "Create failed: invalid record config");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t validate_playback_cfg(const esp_lite_audio_playback_cfg_t *playback)
{
    const esp_media_audio_info_t *filter = &playback->audio_info;
    bool allow_wide = filter->codec == ESP_AUDIO_TYPE_UNSUPPORT || filter->codec == ESP_AUDIO_TYPE_PCM;
    if ((filter->codec != ESP_AUDIO_TYPE_UNSUPPORT && !lite_playback_codec_supported(filter->codec)) ||
        (filter->sample_rate != 0 && (filter->sample_rate < 8000 || filter->sample_rate > 96000)) ||
        (filter->channel != 0 && (filter->channel < 1 || filter->channel > 2)) ||
        !valid_audio_bits(filter->bits_per_sample, allow_wide) || playback->volume > 100) {
        ESP_LOGE(TAG, "Create failed: invalid playback config");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t normalize_and_validate(const esp_lite_audio_service_cfg_t *in, esp_lite_audio_service_cfg_t *out)
{
    *out = *in;
    out->name = NULL;
    out->record.afe.wake.model_partition = NULL;
    if (out->queue_bytes == 0) {
        out->queue_bytes = LITE_DEFAULT_QUEUE;
    }
    if (out->max_frame_bytes == 0) {
        out->max_frame_bytes = LITE_DEFAULT_MAX_FRAME;
    }
    if (out->audio_info.codec == ESP_AUDIO_TYPE_UNSUPPORT) {
        out->audio_info.codec = ESP_AUDIO_TYPE_PCM;
    }
    if (out->audio_info.sample_rate == 0) {
        out->audio_info.sample_rate = LITE_DEFAULT_RATE;
    }
    if (out->audio_info.bits_per_sample == 0) {
        out->audio_info.bits_per_sample = 16;
    }
    if (out->audio_info.channel == 0) {
        out->audio_info.channel = 1;
    }
    if (out->record.frame_ms == 0) {
        out->record.frame_ms = LITE_DEFAULT_FRAME_MS;
    }

    bool rec_en = out->record.enable;
    bool play_en = out->playback.enable;
    if (rec_en) {
        if (out->record.audio_info.codec == ESP_AUDIO_TYPE_UNSUPPORT) {
            out->record.audio_info.codec = ESP_AUDIO_TYPE_PCM;
        }
        if (out->record.audio_info.sample_rate == 0) {
            out->record.audio_info.sample_rate = out->audio_info.sample_rate;
        }
        if (out->record.audio_info.bits_per_sample == 0) {
            out->record.audio_info.bits_per_sample = out->audio_info.bits_per_sample;
        }
        if (out->record.audio_info.channel == 0) {
            out->record.audio_info.channel = 1;
        }
    }
    if (out->codec_task.stack_size == 0) {
        if (rec_en && out->record.audio_info.codec == ESP_AUDIO_TYPE_OPUS) {
            out->codec_task.stack_size = LITE_AUTO_OPUS_STACK;
        } else if (play_en || (rec_en && out->record.audio_info.codec != ESP_AUDIO_TYPE_PCM)) {
            out->codec_task.stack_size = LITE_AUTO_DECODE_STACK;
        } else {
            out->codec_task.stack_size = LITE_MIN_CODEC_STACK;
        }
    }
    if (rec_en && out->record_task.stack_size == 0) {
        out->record_task.stack_size =
            (out->record.afe.mask & ESP_LITE_AUDIO_AFE_WAKEWORD) != 0 ? LITE_AUTO_WAKE_STACK : LITE_AUTO_RECORD_STACK;
    }
    if ((!rec_en && !play_en) ||
        out->queue_bytes < LITE_MIN_QUEUE_BYTES || out->queue_bytes > LITE_MAX_BUFFER_BYTES ||
        out->max_frame_bytes < LITE_PCM_CHUNK || out->max_frame_bytes > LITE_MAX_BUFFER_BYTES ||
        !valid_audio(&out->audio_info, false) ||
        !valid_task(&out->codec_task, LITE_MIN_CODEC_STACK) ||
        (rec_en && !valid_task(&out->record_task, LITE_MIN_IO_STACK))) {
        ESP_LOGE(TAG, "Create failed: invalid service config");
        return ESP_ERR_INVALID_ARG;
    }
    if (rec_en) {
        esp_err_t ret = validate_record_cfg(in, out);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (play_en) {
        return validate_playback_cfg(&out->playback);
    }
    return ESP_OK;
}

static esp_err_t stop_runtime(esp_lite_audio_service_t *service)
{
    atomic_store(&service->stopping, true);
    lite_record_abort(service);
    lite_codec_wake(service);
    EventBits_t wait = service->started_tasks;
    if (wait == 0) {
        return ESP_OK;
    }
    EventBits_t bits =
        xEventGroupWaitBits(service->tasks, wait, pdFALSE, pdTRUE, lite_wait_ticks(LITE_STOP_TIMEOUT_MS));
    service->started_tasks &= ~bits;
    if ((bits & wait) != wait) {
        ESP_LOGW(TAG, "Stop audio: task acknowledgement 0x%x timed out", (unsigned)(wait & ~bits));
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static esp_err_t wait_ready(esp_lite_audio_service_t *service, EventBits_t ready)
{
    EventBits_t bits =
        xEventGroupWaitBits(service->tasks, ready, pdFALSE, pdTRUE, lite_wait_ticks(LITE_STOP_TIMEOUT_MS));
    esp_err_t error = atomic_load(&service->error);
    if (error != ESP_OK) {
        /* lite_fail already logged */
        return error;
    }
    if ((bits & ready) != ready) {
        ESP_LOGE(TAG, "Start audio failed: task readiness timed out");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static esp_err_t acquire_record_idle(esp_lite_audio_service_t *service, bool reset_queues, const char *operation)
{
    if (service->record.provider_lock == NULL) {
        return ESP_OK;
    }
    lite_record_abort(service);
    if (xSemaphoreTake(service->record.provider_lock, lite_wait_ticks(LITE_STOP_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "%s: record provider is busy", operation);
        return ESP_ERR_TIMEOUT;
    }
    if (service->record.borrowed != NULL) {
        xSemaphoreGive(service->record.provider_lock);
        ESP_LOGE(TAG, "%s failed: release the record frame first", operation);
        return ESP_ERR_INVALID_STATE;
    }
    if (reset_queues) {
        TickType_t deadline = xTaskGetTickCount() + lite_wait_ticks(LITE_STOP_TIMEOUT_MS);
        while (atomic_load(&service->record.reader_state) == LITE_READER_ABORTING &&
               (int32_t)(deadline - xTaskGetTickCount()) > 0) {
            vTaskDelay(1);
        }
        if (service->record.pcm != NULL) {
            esp_gmf_data_queue_reset(service->record.pcm);
        }
        esp_gmf_data_queue_reset(service->record.encoded);
    }
    xSemaphoreGive(service->record.provider_lock);
    return ESP_OK;
}

static esp_err_t acquire_tone_idle(esp_lite_audio_service_t *service, const char *operation)
{
    if (service->playback.tone_lock == NULL) {
        return ESP_OK;
    }
    if (xSemaphoreTake(service->playback.tone_lock, lite_wait_ticks(LITE_STOP_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "%s: play_tone is still active", operation);
        return ESP_ERR_TIMEOUT;
    }
    bool busy = atomic_load(&service->playback.tone_waiters) != 0;
    if (!busy) {
        atomic_store(&service->playback.tone_req, NULL);
        atomic_store(&service->playback.tone_playing, false);
    }
    xSemaphoreGive(service->playback.tone_lock);
    if (busy) {
        ESP_LOGE(TAG, "%s failed: play_tone caller is still pending", operation);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static esp_err_t service_start(esp_service_t *base)
{
    esp_lite_audio_service_t *service = (esp_lite_audio_service_t *)base;
    if (service->started_tasks != 0) {
        ESP_LOGE(TAG, "Start audio failed: task is still active");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = acquire_record_idle(service, true, "Start audio");
    if (ret != ESP_OK) {
        return ret;
    }
    ret = acquire_tone_idle(service, "Start audio");
    if (ret != ESP_OK) {
        return ret;
    }
    xEventGroupClearBits(service->tasks, LITE_ALL_TASK_BITS);
    (void)xSemaphoreTake(service->wake_sem, 0);
    atomic_store(&service->stopping, false);
    atomic_store(&service->record.aborted, false);
    atomic_store(&service->error, ESP_OK);

    ret = task_create(service, lite_codec_task, ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME,
                      &service->cfg.codec_task, LITE_MIN_CODEC_STACK, LITE_CODEC_DONE);
    if (ret == ESP_OK) {
        ret = wait_ready(service, LITE_CODEC_READY);
    }
    if (ret == ESP_OK && service->cfg.record.enable) {
        ret = task_create(service, lite_record_task, ESP_LITE_AUDIO_SERVICE_RECORD_TASK_NAME,
                          &service->cfg.record_task, LITE_MIN_IO_STACK, LITE_RECORD_DONE);
        if (ret == ESP_OK) {
            ret = wait_ready(service, LITE_RECORD_READY);
        }
    }
    if (ret != ESP_OK && stop_runtime(service) != ESP_OK) {
        ESP_LOGW(TAG, "Start audio rollback: resources retained for stop retry");
    }
    return ret;
}

static esp_err_t service_stop(esp_service_t *base)
{
    return stop_runtime((esp_lite_audio_service_t *)base);
}

static esp_err_t media_role(esp_service_t *base, esp_media_role_t *role)
{
    esp_lite_audio_service_t *service = (esp_lite_audio_service_t *)base;
    *role = (service->cfg.record.enable ? ESP_MEDIA_ROLE_SRC : 0) | (service->cfg.playback.enable ? ESP_MEDIA_ROLE_SINK : 0);
    return ESP_OK;
}

static esp_err_t media_get_provider(esp_service_t *base, esp_media_stream_id_t stream, esp_media_provider_t *provider)
{
    esp_lite_audio_service_t *service = (esp_lite_audio_service_t *)base;
    if (!service->cfg.record.enable || stream != ESP_LITE_AUDIO_STREAM_RECORD) {
        ESP_LOGE(TAG, "Get record provider failed: unavailable stream %u", stream);
        return ESP_ERR_NOT_SUPPORTED;
    }
    *provider = (esp_media_provider_t) {.ops = &lite_record_provider_ops, .ctx = service};
    return ESP_OK;
}

bool lite_playback_track_matches(const esp_media_audio_info_t *track, const esp_media_audio_info_t *expected)
{
    bool allow_wide = track->codec == ESP_AUDIO_TYPE_PCM;
    return lite_playback_codec_supported(track->codec) && valid_audio(track, allow_wide) &&
           (expected->codec == ESP_AUDIO_TYPE_UNSUPPORT || track->codec == expected->codec) &&
           (expected->sample_rate == 0 || track->sample_rate == expected->sample_rate) &&
           (expected->channel == 0 || track->channel == expected->channel) &&
           (expected->bits_per_sample == 0 || track->bits_per_sample == 0 ||
            track->bits_per_sample == expected->bits_per_sample);
}

static esp_err_t media_set_provider(esp_service_t *base, esp_media_stream_id_t stream,
                                    const esp_media_provider_t *provider)
{
    esp_lite_audio_service_t *service = (esp_lite_audio_service_t *)base;
    if (!service->cfg.playback.enable || stream != ESP_LITE_AUDIO_STREAM_PLAYBACK) {
        ESP_LOGE(TAG, "Set playback provider failed: unavailable stream %u", stream);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (service->started_tasks != 0) {
        ESP_LOGE(TAG, "Set playback provider failed: stop audio before linking or unlinking");
        return ESP_ERR_INVALID_STATE;
    }
    if (provider == NULL) {
        service->playback.provider = (esp_media_provider_t) {0};
        service->playback.track_id = 0;
        service->playback.track_format = (esp_media_audio_info_t) {0};
        return ESP_OK;
    }
    if (provider->ops == NULL || provider->ops->get_track_num == NULL || provider->ops->get_track_info == NULL ||
        provider->ops->acquire_frame == NULL || provider->ops->release_frame == NULL) {
        ESP_LOGE(TAG, "Set playback provider failed: incomplete operations");
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t count = 0;
    esp_err_t ret = esp_media_provider_get_track_num(provider, &count);
    const esp_media_audio_info_t *expected = &service->cfg.playback.audio_info;
    for (uint16_t i = 0; ret == ESP_OK && i < count; i++) {
        esp_media_track_info_t info = {0};
        ret = esp_media_provider_get_track_info(provider, i, &info);
        if (ret != ESP_OK || info.type != ESP_MEDIA_TRACK_TYPE_AUDIO ||
            !lite_playback_track_matches(&info.info.audio, expected)) {
            continue;
        }
        service->playback.provider = *provider;
        service->playback.track_id = info.id;
        service->playback.track_format = info.info.audio;
        if (service->playback.track_format.bits_per_sample == 0) {
            service->playback.track_format.bits_per_sample =
                expected->bits_per_sample != 0 ? expected->bits_per_sample : 16;
        }
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Set playback provider failed: no matching audio track (%s)", esp_err_to_name(ret));
    return ret == ESP_OK ? ESP_ERR_NOT_SUPPORTED : ret;
}

static const esp_service_ops_t service_ops = {
    .on_start = service_start,
    .on_stop  = service_stop,
};

static const esp_media_service_ops_t media_ops = {
    .get_role     = media_role,
    .get_provider = media_get_provider,
    .set_provider = media_set_provider,
};

static esp_err_t check_control(const esp_lite_audio_service_t *service, bool check_record, bool require_running,
                               const char *operation)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "%s failed: service is NULL", operation);
        return ESP_ERR_INVALID_ARG;
    }
    bool enabled = check_record ? service->cfg.record.enable : service->cfg.playback.enable;
    if (!enabled || (require_running && atomic_load(&service->stopping))) {
        ESP_LOGE(TAG, "%s failed: %s disabled or stopped", operation, check_record ? "record" : "playback");
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t esp_lite_audio_service_create(const esp_lite_audio_service_cfg_t *cfg,
                                        esp_lite_audio_service_t **out_service)
{
    if (out_service == NULL || *out_service != NULL) {
        ESP_LOGE(TAG, "Create failed: out_service is NULL or already initialized");
        return ESP_ERR_INVALID_ARG;
    }
    esp_lite_audio_service_cfg_t defaults = ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
    const esp_lite_audio_service_cfg_t *raw = cfg != NULL ? cfg : &defaults;
    esp_lite_audio_service_cfg_t normalized = {0};
    esp_err_t ret = normalize_and_validate(raw, &normalized);
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    esp_lite_audio_service_t *service = esp_gmf_oal_calloc(1, sizeof(*service));
    if (service == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for service context");
        return ESP_ERR_NO_MEM;
    }
    service->cfg = normalized;
    atomic_init(&service->stopping, true);
    atomic_init(&service->error, ESP_OK);
    atomic_init(&service->record.enabled, true);
    atomic_init(&service->record.aborted, true);
    atomic_init(&service->record.reader_state, LITE_READER_IDLE);
    atomic_init(&service->record.generation, 1);
    atomic_init(&service->playback.tone_req, NULL);
    atomic_init(&service->playback.tone_waiters, 0);
    atomic_init(&service->playback.tone_playing, false);
    atomic_init(&service->playback.tone_result, ESP_OK);
    atomic_init(&service->playback.stream_enabled, true);
    atomic_init(&service->playback.stream_generation, 1);
    atomic_init(&service->playback.volume, normalized.playback.volume);

    bool base_initialized = false;
    service->tasks = xEventGroupCreate();
    service->wake_sem = xSemaphoreCreateBinary();
    if (normalized.playback.enable) {
        service->playback.tone_lock = xSemaphoreCreateMutex();
    }
    if (service->tasks == NULL || service->wake_sem == NULL ||
        (normalized.playback.enable && service->playback.tone_lock == NULL)) {
        ESP_LOGE(TAG, "Create failed: no memory for synchronization primitives");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    esp_media_service_config_t base_cfg = {
        .name = raw->name != NULL ? raw->name : ESP_LITE_AUDIO_SERVICE_NAME,
        .service_ops = &service_ops,
        .media_ops = &media_ops,
    };
    ret = esp_media_service_init(&service->base, &base_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create failed: media service init failed (%s)", esp_err_to_name(ret));
        goto fail;
    }
    base_initialized = true;
    if (normalized.record.enable && (normalized.record.afe.mask & ESP_LITE_AUDIO_AFE_WAKEWORD) != 0) {
        const char *partition =
            raw->record.afe.wake.model_partition != NULL ? raw->record.afe.wake.model_partition : "model";
        service->cfg.record.afe.wake.model_partition = esp_gmf_oal_strdup(partition);
        if (service->cfg.record.afe.wake.model_partition == NULL) {
            ESP_LOGE(TAG, "Create failed: no memory for model partition");
            ret = ESP_ERR_NO_MEM;
            goto fail;
        }
    }
    ret = lite_record_create(service);
    if (ret != ESP_OK) {
        /* helper already logged */
        goto fail;
    }
    *out_service = service;
    ESP_LOGI(TAG, "Create '%s': record=%d playback=%d", ESP_SERVICE_BASE(service)->name,
             normalized.record.enable, normalized.playback.enable);
    return ESP_OK;

fail:
    lite_record_destroy(service);
    if (base_initialized) {
        esp_media_service_deinit(ESP_SERVICE_BASE(service));
    }
    if (service->playback.tone_lock != NULL) {
        vSemaphoreDelete(service->playback.tone_lock);
    }
    if (service->wake_sem != NULL) {
        vSemaphoreDelete(service->wake_sem);
    }
    if (service->tasks != NULL) {
        vEventGroupDelete(service->tasks);
    }
    esp_gmf_oal_free((void *)service->cfg.record.afe.wake.model_partition);
    esp_gmf_oal_free(service);
    return ret;
}

esp_err_t esp_lite_audio_service_destroy(esp_lite_audio_service_t **service)
{
    if (service == NULL || *service == NULL) {
        ESP_LOGE(TAG, "Destroy failed: service handle is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_lite_audio_service_t *ctx = *service;
    if (ctx->started_tasks != 0 || ctx->playback.provider.ops != NULL) {
        ESP_LOGE(TAG, "Destroy failed: stop and unlink audio first");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = acquire_record_idle(ctx, false, "Destroy audio");
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    ret = acquire_tone_idle(ctx, "Destroy audio");
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    ret = esp_media_service_deinit(ESP_SERVICE_BASE(ctx));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy failed: media service deinit failed (%s)", esp_err_to_name(ret));
        return ret;
    }
    lite_record_destroy(ctx);
    if (ctx->playback.tone_lock != NULL) {
        vSemaphoreDelete(ctx->playback.tone_lock);
    }
    vSemaphoreDelete(ctx->wake_sem);
    vEventGroupDelete(ctx->tasks);
    esp_gmf_oal_free((void *)ctx->cfg.record.afe.wake.model_partition);
    esp_gmf_oal_free(ctx);
    *service = NULL;
    return ESP_OK;
}

esp_err_t esp_lite_audio_service_enable_record(esp_lite_audio_service_t *service, bool enabled)
{
    esp_err_t ret = check_control(service, true, true, "Enable record");
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    atomic_store(&service->record.enabled, enabled);
    atomic_fetch_add(&service->record.generation, 1);
    lite_codec_wake(service);
    return ESP_OK;
}

esp_err_t esp_lite_audio_service_set_volume(esp_lite_audio_service_t *service, uint8_t volume)
{
    if (volume > 100) {
        ESP_LOGE(TAG, "Set volume failed: invalid volume %u", (unsigned)volume);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = check_control(service, false, false, "Set volume");
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    atomic_store(&service->playback.volume, volume);
    return ESP_OK;
}

esp_err_t esp_lite_audio_service_enable_playback(esp_lite_audio_service_t *service, bool enable)
{
    esp_err_t ret = check_control(service, false, false, "Enable playback");
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    atomic_store(&service->playback.stream_enabled, enable);
    atomic_fetch_add(&service->playback.stream_generation, 1);
    lite_codec_wake(service);
    return ESP_OK;
}
