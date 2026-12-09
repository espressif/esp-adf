/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_media_service.h"

#include "esp_bt_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define UT_SOURCE_STREAMS   2   /*!< Source streams: 0 for call audio, 1 for media */
#define UT_SOURCE_FRAME_MS  10  /*!< Length of the PCM frames a test queues */
#define UT_SOURCE_FRAMES    96  /*!< Frames a stream keeps for the consumer */

/**
 * @brief  What a source stream gave its consumer and what the consumer did to it
 */
typedef struct {
    uint32_t  frames;         /*!< Frames the consumer took */
    uint32_t  bytes;          /*!< Bytes the consumer took */
    uint32_t  aborts;         /*!< abort() calls */
    uint32_t  refused;        /*!< Frames a test could not queue because the stream was full */
    uint32_t  cb_sets;        /*!< Non-NULL event callback registrations */
    uint32_t  cb_clears;      /*!< NULL event callback clears */
    uint32_t  cb_calls;       /*!< Event callback invocations */
    bool      cb_registered;  /*!< True while an event callback is registered */
} ut_source_stats_t;

/**
 * @brief  PCM source of the tests: a service that hands queued PCM frames to a linked sink
 *
 *         It acts as a relink-recoverable test double: get_provider() clears the aborted
 *         state so a stream aborted by a sink delivers again on relink (unlike
 *         esp_audio_capture_service, which recovers on service start or
 *         esp_capture_service_enable_stream(..., true)).
 */
typedef struct ut_pcm_source ut_pcm_source_t;

/**
 * @brief  Create the source in its stopped state without tracks
 *
 * @return
 *       - Source  NULL when memory is missing
 */
ut_pcm_source_t *ut_source_create(void);

/**
 * @brief  Service base of the source, for esp_media_service calls of a test
 *
 * @param[in]  source  Source from ut_source_create()
 *
 * @return
 *       - Handle  of the service, never NULL
 */
esp_service_t *ut_source_base(ut_pcm_source_t *source);

/**
 * @brief  Stop, unlink and free the source
 *
 * @param[in]  source  Source from ut_source_create()
 */
void ut_source_destroy(ut_pcm_source_t *source);

/**
 * @brief  Set the PCM a stream delivers; this is also the track the stream reports
 *
 * @param[in]  source       Source
 * @param[in]  stream       0 for call audio, 1 for media
 * @param[in]  codec        Codec of the track, ESP_FOURCC_*; the frames are handed over as they are
 * @param[in]  sample_rate  Sample rate in Hz
 * @param[in]  channels     Channels
 * @param[in]  bits         Bits per sample
 *
 * @return
 *       - ESP_OK               Format is set
 *       - ESP_ERR_INVALID_ARG  A stream id or a format field is 0, or the memory is missing
 */
esp_err_t ut_source_set_format(ut_pcm_source_t *source, esp_media_stream_id_t stream, esp_media_codec_fourcc_t codec,
                               uint32_t sample_rate, uint8_t channels, uint8_t bits);

/**
 * @brief  Queue one frame of PCM
 *
 *         A full stream refuses the frame and counts it.
 *
 * @param[in]  source  Source
 * @param[in]  stream  0 for call audio, 1 for media
 * @param[in]  pcm     Frame bytes; at most one UT_SOURCE_FRAME_MS frame of the format
 * @param[in]  bytes   Bytes to copy
 *
 * @return
 *       - ESP_OK               Frame is queued
 *       - ESP_ERR_INVALID_ARG  A stream id is out of range
 *       - ESP_ERR_NO_MEM       The stream is full or the memory is missing
 */
esp_err_t ut_source_push(ut_pcm_source_t *source, esp_media_stream_id_t stream, const void *pcm, uint32_t bytes);

/**
 * @brief  Queue frames of a 997 Hz tone that continues from one call to the next
 *
 * @param[in]  source  Source
 * @param[in]  stream  0 for call audio, 1 for media
 * @param[in]  frames  Frames of UT_SOURCE_FRAME_MS to queue
 *
 * @return
 *       - Frames  queued
 */
int ut_source_push_tone(ut_pcm_source_t *source, esp_media_stream_id_t stream, uint32_t frames);

/**
 * @brief  Link a source stream to a sink stream of the Bluetooth service
 *
 * @param[in]  source       Source
 * @param[in]  stream       0 for call audio, 1 for media
 * @param[in]  sink         Bluetooth service
 * @param[in]  sink_stream  Service stream that carries audio to send
 *
 * @return
 *       - ESP_OK  Linked
 *       - Others  Error of esp_media_service_link()
 */
esp_err_t ut_source_link(ut_pcm_source_t *source, esp_media_stream_id_t stream, esp_bt_service_t *sink,
                         esp_media_stream_id_t sink_stream);

/**
 * @brief  Unlink a source stream from the Bluetooth service
 *
 * @param[in]  source       Source
 * @param[in]  sink         Bluetooth service
 * @param[in]  sink_stream  Service stream it was linked to
 *
 * @return
 *       - ESP_OK  Unlinked
 *       - Others  Error of esp_media_service_unlink()
 */
esp_err_t ut_source_unlink(ut_pcm_source_t *source, esp_bt_service_t *sink, esp_media_stream_id_t sink_stream);

/**
 * @brief  Start the source
 *
 * @param[in]  source  Source
 *
 * @return
 *       - ESP_OK  Running
 *       - Others  Error of esp_service_start()
 */
esp_err_t ut_source_start(ut_pcm_source_t *source);

/**
 * @brief  Stop the source; as esp_capture_service does, it tells its consumers that the tracks are gone
 *
 * @param[in]  source  Source
 *
 * @return
 *       - ESP_OK  Stopped
 *       - Others  Error of esp_service_stop()
 */
esp_err_t ut_source_stop(ut_pcm_source_t *source);

/**
 * @brief  Copy what a stream gave its consumer so far
 *
 * @param[in]   source  Source
 * @param[in]   stream  0 for call audio, 1 for media
 * @param[out]  out     Statistics
 */
void ut_source_stats(ut_pcm_source_t *source, esp_media_stream_id_t stream, ut_source_stats_t *out);

/**
 * @brief  Wait until the consumer of a stream took at least the given frames
 *
 * @param[in]  source      Source
 * @param[in]  stream      0 for call audio, 1 for media
 * @param[in]  frames      Frames to reach
 * @param[in]  timeout_ms  How long to wait
 *
 * @return
 *       - true   The count was reached
 *       - false  The time ran out
 */
bool ut_source_wait(ut_pcm_source_t *source, esp_media_stream_id_t stream, uint32_t frames, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
