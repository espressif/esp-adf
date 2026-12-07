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

#define UT_SINK_STREAMS  2  /*!< Sink streams, in the order of the service streams that carry received audio */

/**
 * @brief  What a sink stream received from its provider
 */
typedef struct {
    uint32_t  frames;      /*!< Frames read */
    uint32_t  bytes;       /*!< Payload bytes read */
    uint32_t  loud;        /*!< Frames with a non-zero sample */
    uint32_t  silent;      /*!< Frames without a non-zero sample */
    uint32_t  eos;         /*!< Frames that carry the EOS flag */
    uint32_t  after_eos;   /*!< Frames read after an EOS frame */
    uint32_t  unequal;     /*!< Frames of two channels that differ */
    uint32_t  loud_runs;   /*!< Runs of loud frames, one per stretch of audio */
    uint32_t  max_gap;     /*!< Longest run of silent frames between two loud frames */
    int32_t   peak;        /*!< Largest sample magnitude */
    uint32_t  crossings;   /*!< Sign changes of the first channel over loud frames */
    uint32_t  samples;     /*!< First-channel samples of loud frames */
    int64_t   first_pts;   /*!< pts of the first frame */
    int64_t   last_pts;    /*!< pts of the last frame */
    uint32_t  pts_breaks;  /*!< Frames whose pts is not 10 ms after the previous one */
    uint32_t  aborts;      /*!< TRACKS_ABORT events of the provider */
    uint32_t  added;       /*!< TRACK_ADDED events of the provider */
} ut_sink_stats_t;

/**
 * @brief  Media sink of the tests: a service that links to the service streams and measures what arrives
 */
typedef struct ut_media_sink ut_media_sink_t;

/**
 * @brief  Create the sink in its stopped state
 *
 * @return
 *       - Sink  NULL when memory is missing
 */
ut_media_sink_t *ut_sink_create(void);

/**
 * @brief  Stop, unlink and free the sink
 *
 * @param[in]  sink  Sink from ut_sink_create()
 */
void ut_sink_destroy(ut_media_sink_t *sink);

/**
 * @brief  Make the sink ask for one arrival-order cache at the next link
 *
 * @param[in]  sink    Sink
 * @param[in]  needed  Whether the sink requests the global cache
 */
void ut_sink_request_global_cache(ut_media_sink_t *sink, bool needed);

/**
 * @brief  Link a sink stream to a source stream of the service
 *
 * @param[in]  sink           Sink
 * @param[in]  stream         Sink stream
 * @param[in]  source         Bluetooth service
 * @param[in]  source_stream  Service stream that carries received audio
 *
 * @return
 *       - ESP_OK  Linked
 *       - Others  Error of esp_media_service_link()
 */
esp_err_t ut_sink_link(ut_media_sink_t *sink, esp_media_stream_id_t stream, esp_bt_service_t *source,
                       esp_media_stream_id_t source_stream);

/**
 * @brief  Unlink a sink stream; as the player service does, the sink aborts the provider of the source
 *
 * @param[in]  sink    Sink
 * @param[in]  stream  Sink stream
 */
void ut_sink_unlink(ut_media_sink_t *sink, esp_media_stream_id_t stream);

/**
 * @brief  Start reading the linked streams
 *
 * @param[in]  sink  Sink
 *
 * @return
 *       - ESP_OK  Running
 *       - Others  Error of esp_service_start()
 */
esp_err_t ut_sink_start(ut_media_sink_t *sink);

/**
 * @brief  Stop reading; as the player service does, the sink aborts the provider of every linked stream
 *
 * @param[in]  sink  Sink
 *
 * @return
 *       - ESP_OK  Stopped
 *       - Others  Error of esp_service_stop()
 */
esp_err_t ut_sink_stop(ut_media_sink_t *sink);

/**
 * @brief  Copy what a sink stream received so far
 *
 * @param[in]   sink    Sink
 * @param[in]   stream  Sink stream
 * @param[out]  out     Statistics
 */
void ut_sink_stats(ut_media_sink_t *sink, esp_media_stream_id_t stream, ut_sink_stats_t *out);

/**
 * @brief  Wait until a sink stream received at least the given counts
 *
 *         Only frames, loud, eos, aborts and added of `least` take part.
 *
 * @param[in]  sink        Sink
 * @param[in]  stream      Sink stream
 * @param[in]  least       Counts to reach
 * @param[in]  timeout_ms  How long to wait
 *
 * @return
 *       - true   Every count was reached
 *       - false  The time ran out
 */
bool ut_sink_wait(ut_media_sink_t *sink, esp_media_stream_id_t stream, const ut_sink_stats_t *least,
                  uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
