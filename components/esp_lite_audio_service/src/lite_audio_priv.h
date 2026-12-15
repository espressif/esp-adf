/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_err.h"

#include "esp_audio_types.h"
#include "esp_gmf_data_queue.h"
#include "esp_lite_audio_service.h"
#include "esp_media_provider.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define LITE_PCM_CHUNK     (1024U)
#define LITE_IDLE_WAIT_MS  (10U)

#define LITE_CODEC_READY   BIT0
#define LITE_CODEC_DONE    BIT1
#define LITE_RECORD_READY  BIT2
#define LITE_RECORD_DONE   BIT3
#define LITE_TONE_DONE     BIT4

/**
 * @brief  Opaque record encoder state owned by codec_task
 */
typedef struct lite_record_enc lite_record_enc_t;

/**
 * @brief  Opaque playback decoder, converter, and DAC state owned by codec_task
 */
typedef struct lite_playback_ctx lite_playback_ctx_t;

/**
 * @brief  Opaque local tone file session handed synchronously from play_tone() to codec_task
 */
typedef struct lite_tone lite_tone_t;

/**
 * @brief  Header stored ahead of every queued record PCM or encoded payload
 */
typedef struct {
    int64_t   pts;         /*!< Timestamp in microseconds */
    uint32_t  generation;  /*!< Enable/disable cancellation epoch */
    uint32_t  size;        /*!< Payload size in bytes */
} lite_packet_t;

#define LITE_READER_IDLE      (0)
#define LITE_READER_WAITING   (1)
#define LITE_READER_ABORTING  (2)

/**
 * @brief  Cross-thread record queues, provider lock, and gate state
 */
typedef struct {
    esp_gmf_data_queue_t *pcm;            /*!< Record PCM queue to codec_task (NULL for PCM output) */
    esp_gmf_data_queue_t *encoded;        /*!< Output encoded/PCM queue for media provider */
    SemaphoreHandle_t     provider_lock;  /*!< Serializes provider acquire/release and resets */
    lite_packet_t        *borrowed;       /*!< Currently acquired packet awaiting release */
    atomic_bool           enabled;        /*!< Record delivery gate */
    atomic_bool           aborted;        /*!< Set when provider is aborted or service stops */
    atomic_int            reader_state;   /*!< Coordinates queue wakeup without deadlocking borrowed reads */
    atomic_uint           generation;     /*!< Bumped on enable_record() to drop stale packets */
} lite_record_t;

/**
 * @brief  Cross-thread playback provider, tone handoff, and control state
 */
typedef struct {
    esp_media_provider_t    provider;           /*!< Linked downlink media provider */
    uint16_t                track_id;           /*!< Selected audio track id on provider */
    esp_media_audio_info_t  track_format;       /*!< Expected downlink audio format */
    SemaphoreHandle_t       tone_lock;          /*!< Serializes concurrent play_tone() callers */
    _Atomic(lite_tone_t *)  tone_req;           /*!< Active tone session lent to codec_task */
    atomic_uint             tone_waiters;       /*!< Active + queued play_tone() callers (guards destroy) */
    atomic_bool             tone_playing;       /*!< True while tones own playback (pauses downlink) */
    atomic_int              tone_result;        /*!< Completion status reported by codec_task */
    atomic_bool             stream_enabled;     /*!< Downlink playback gate */
    atomic_uint             stream_generation;  /*!< Cancellation epoch for downlink stream */
    atomic_uint             volume;             /*!< Output volume percent (0..100) */
} lite_playback_t;

/**
 * @brief  Internal state for one esp_lite_audio_service instance
 */
struct esp_lite_audio_service {
    esp_media_service_t           base;           /*!< Must stay first for ESP_SERVICE_BASE() */
    esp_lite_audio_service_cfg_t  cfg;            /*!< Validated configuration snapshot */
    lite_record_t                 record;         /*!< Record-side shared state */
    lite_playback_t               playback;       /*!< Playback-side shared state */
    EventGroupHandle_t            tasks;          /*!< Worker ready/done synchronization bits */
    EventBits_t                   started_tasks;  /*!< Bitmask of spawned worker done bits */
    SemaphoreHandle_t             wake_sem;       /*!< Wakes codec_task on queued work or state change */
    atomic_bool                   stopping;       /*!< True while stopped or stopping */
    atomic_int                    error;          /*!< First fatal asynchronous error code */
};

/**
 * @brief  Media provider callbacks exported for the record stream
 */
extern const esp_media_provider_ops_t lite_record_provider_ops;

/**
 * @brief  Convert a non-zero millisecond timeout to at least one FreeRTOS tick
 *
 * @param[in]  timeout_ms  Timeout in milliseconds
 *
 * @return
 *       - Equivalent  tick count (clamped to >= 1 when timeout_ms > 0)
 */
TickType_t lite_wait_ticks(uint32_t timeout_ms);

/**
 * @brief  Log and convert an esp_audio_err_t status code to esp_err_t
 *
 * @param[in]  ret        Audio codec library status code
 * @param[in]  operation  Short capitalized description of the attempted operation
 *
 * @return
 *       - ESP_OK                 When ret is ESP_AUDIO_ERR_OK
 *       - ESP_ERR_NO_MEM         When ret is ESP_AUDIO_ERR_MEM_LACK
 *       - ESP_ERR_NOT_SUPPORTED  When ret is ESP_AUDIO_ERR_NOT_SUPPORT
 *       - ESP_ERR_INVALID_ARG    When ret is ESP_AUDIO_ERR_INVALID_PARAMETER
 *       - ESP_FAIL               For all other codec errors
 */
esp_err_t lite_audio_err(esp_audio_err_t ret, const char *operation);

/**
 * @brief  Compute aligned GMF data-queue record size for a packet payload
 *
 * @param[in]  payload_size  Payload size in bytes
 *
 * @return
 *       - Aligned  record size in bytes including the internal packet header
 */
size_t lite_queue_record_size(size_t payload_size);

/**
 * @brief  Acquire and validate the next packet from a GMF data queue
 *
 * @param[in]   queue       Source GMF data queue
 * @param[out]  out_packet  Pointer to the acquired packet header inside the queue
 * @param[in]   timeout_ms  Wait timeout in milliseconds (or ESP_GMF_DATA_QUEUE_WAIT_FOREVER)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_TIMEOUT        If waiting for a packet timed out
 *       - ESP_ERR_INVALID_STATE  If the queue was aborted
 *       - ESP_FAIL               If the dequeued record size is invalid
 */
esp_err_t lite_queue_read(esp_gmf_data_queue_t *queue, lite_packet_t **out_packet, uint32_t timeout_ms);

/**
 * @brief  Write one packet header and payload into a GMF data queue
 *
 * @param[in]  queue       Destination GMF data queue
 * @param[in]  packet      Packet metadata header to copy
 * @param[in]  data        Payload bytes to copy (may be NULL when packet->size is 0)
 * @param[in]  timeout_ms  Wait timeout in milliseconds
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_TIMEOUT        If waiting for queue space timed out
 *       - ESP_ERR_INVALID_STATE  If the queue was aborted
 *       - ESP_FAIL               If releasing the write reservation failed
 */
esp_err_t lite_queue_write(esp_gmf_data_queue_t *queue, const lite_packet_t *packet, const void *data,
                           uint32_t timeout_ms);

/**
 * @brief  Return whether a playback track audio format matches the configured filter
 *
 * @param[in]  track     Candidate track format from provider
 * @param[in]  expected  Configured playback filter format
 *
 * @return
 *       - true  if supported and compatible with the filter
 */
bool lite_playback_track_matches(const esp_media_audio_info_t *track, const esp_media_audio_info_t *expected);

/**
 * @brief  Wake the codec worker semaphore
 *
 * @param[in]  service  Service instance (ignored when NULL)
 */
void lite_codec_wake(esp_lite_audio_service_t *service);

/**
 * @brief  Publish one domain event via esp_service_publish_event()
 *
 * @param[in]  service  Service instance
 * @param[in]  id       Domain event identifier
 * @param[in]  error    Failure status code (used for ESP_LITE_AUDIO_EVENT_ERROR)
 */
void lite_emit(esp_lite_audio_service_t *service, esp_lite_audio_event_id_t id, esp_err_t error);

/**
 * @brief  Record first asynchronous error, emit error event, and trigger worker shutdown
 *
 * @param[in]  service    Service instance
 * @param[in]  error      Failure status code
 * @param[in]  operation  Short capitalized description of the failed operation
 */
void lite_fail(esp_lite_audio_service_t *service, esp_err_t error, const char *operation);

/**
 * @brief  Signal task completion bit and delete the calling worker task
 *
 * @param[in]  service   Service instance
 * @param[in]  done_bit  Completion event bit to set before deletion
 */
void lite_task_exit(esp_lite_audio_service_t *service, EventBits_t done_bit);

/**
 * @brief  Allocate record queues and provider lock when record is enabled
 *
 * @param[in]  service  Service instance
 *
 * @return
 *       - ESP_OK          On success or when record is disabled
 *       - ESP_ERR_NO_MEM  If queue or mutex allocation fails
 */
esp_err_t lite_record_create(esp_lite_audio_service_t *service);

/**
 * @brief  Abort pending record provider waits and wake the encoded queue
 *
 * @param[in]  service  Service instance
 */
void lite_record_abort(esp_lite_audio_service_t *service);

/**
 * @brief  Destroy record queues and provider lock
 *
 * @param[in]  service  Service instance
 */
void lite_record_destroy(esp_lite_audio_service_t *service);

/**
 * @brief  Record worker entry point for ADC capture and optional WakeNet
 *
 * @param[in]  arg  Pointer to esp_lite_audio_service_t instance
 */
void lite_record_task(void *arg);

/**
 * @brief  Check whether a FourCC audio codec is supported by the record encoder
 *
 * @param[in]  codec  Audio codec FourCC
 *
 * @return
 *       - true   Codec is supported
 *       - false  Codec is unsupported
 */
bool lite_record_codec_supported(esp_media_codec_fourcc_t codec);

/**
 * @brief  Check whether a frame duration in milliseconds is valid for the Opus encoder
 *
 * @param[in]  frame_ms  Frame duration in milliseconds
 *
 * @return
 *       - true   Duration is supported by Opus (5, 10, 20, 40, 60, 80, 100, or 120 ms)
 *       - false  Duration is invalid for Opus
 */
bool lite_record_opus_frame_ms_valid(uint16_t frame_ms);

/**
 * @brief  Open the record encoder for codec_task when record uses a compressed codec
 *
 * @param[in]   service  Service instance
 * @param[out]  out_enc  Receives allocated encoder context (NULL for PCM or record disabled)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If encoder frame parameters are invalid
 *       - ESP_ERR_NOT_SUPPORTED  If the configured codec is unsupported
 *       - ESP_ERR_NO_MEM         If memory allocation fails
 *       - ESP_FAIL               If opening the encoder fails
 */
esp_err_t lite_record_enc_open(esp_lite_audio_service_t *service, lite_record_enc_t **out_enc);

/**
 * @brief  Close and free the record encoder context
 *
 * @param[in]  enc  Encoder context (may be NULL)
 */
void lite_record_enc_close(lite_record_enc_t *enc);

/**
 * @brief  Process at most one queued record PCM packet into the encoded output queue
 *
 * @param[in]  service  Service instance
 * @param[in]  enc      Encoder context (NULL for PCM passthrough)
 *
 * @return
 *       - true   A packet was processed
 *       - false  No packet was ready or record is disabled
 */
bool lite_record_enc_step(esp_lite_audio_service_t *service, lite_record_enc_t *enc);

/**
 * @brief  Check whether a FourCC audio codec is supported by the playback decoder
 *
 * @param[in]  codec  Audio codec FourCC
 *
 * @return
 *       - true   Codec is supported
 *       - false  Codec is unsupported
 */
bool lite_playback_codec_supported(esp_media_codec_fourcc_t codec);

/**
 * @brief  Open board DAC and allocate playback decoder/converter state for codec_task
 *
 * @param[in]   service   Service instance
 * @param[out]  out_play  Receives allocated playback context (NULL when playback disabled)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_NO_MEM         If context allocation fails
 *       - ESP_ERR_NOT_SUPPORTED  If board audio codec support is compiled out
 *       - ESP_ERR_INVALID_STATE  If the board DAC handle is unavailable
 *       - ESP_FAIL               If opening or configuring the DAC fails
 *       - Others                 Error returned by board manager lookup
 */
esp_err_t lite_playback_open(esp_lite_audio_service_t *service, lite_playback_ctx_t **out_play);

/**
 * @brief  Close decoder, converters, and board DAC and free playback context
 *
 * @param[in]  service  Service instance
 * @param[in]  play     Playback context (may be NULL)
 */
void lite_playback_close(esp_lite_audio_service_t *service, lite_playback_ctx_t *play);

/**
 * @brief  Process one extracted frame of the active local tone if present
 *
 * @param[in]  service  Service instance
 * @param[in]  play     Playback context
 *
 * @return
 *       - true   A tone frame or completion was processed
 *       - false  No active tone work is pending
 */
bool lite_playback_tone_step(esp_lite_audio_service_t *service, lite_playback_ctx_t *play);

/**
 * @brief  Acquire and process one frame from the linked downlink media provider
 *
 * @param[in]   service     Service instance
 * @param[in]   play        Playback context
 * @param[in]   timeout_ms  Acquire wait budget in milliseconds
 * @param[out]  out_wait    Suggested wake_sem wait ticks when returning false
 *
 * @return
 *       - true   A downlink frame was acquired and handled
 *       - false  No frame was available within timeout_ms
 */
bool lite_playback_stream_step(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                               uint32_t timeout_ms, TickType_t *out_wait);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
