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

#include "esp_bt_audio_stream.h"

#include "esp_bt_service_stream.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Source streams that carry received audio; the order of the downlink table
 */
typedef enum {
    BT_SERVICE_AUDIO_DOWNLINK_MEDIA = 0,
    BT_SERVICE_AUDIO_DOWNLINK_VOICE,
    BT_SERVICE_AUDIO_DOWNLINK_MAX,
} bt_service_downlink_id_t;

/**
 * @brief  One downlink: a source stream with its track manager, its buffers and its decode task
 */
typedef struct bt_service_downlink bt_service_downlink_t;

struct bt_service_audio;

/**
 * @brief  Create the downlinks of the audio module, one per source stream
 *
 *         Each one gets its track manager, so a sink can link before the service starts.
 *         Call before any link; destroy with bt_service_downlink_deinit().
 *
 * @param[in]  audio  Audio module state
 *
 * @return
 *       - ESP_OK          On success
 *       - ESP_ERR_NO_MEM  A downlink could not be created; nothing is left behind
 */
esp_err_t bt_service_downlink_init(struct bt_service_audio *audio);

/**
 * @brief  Destroy the downlinks
 *
 * @note  Every sink has to be unlinked and the service stopped before this call.
 *
 * @param[in]  audio  Audio module state
 */
void bt_service_downlink_deinit(struct bt_service_audio *audio);

/**
 * @brief  Let the downlinks take new streams again; called when the service starts
 *
 * @param[in]  audio  Audio module state
 */
void bt_service_downlink_start(struct bt_service_audio *audio);

/**
 * @brief  Stop every downlink before esp_bt_audio is deinitialized
 *
 *         Stops the decode tasks, releases every retained stream handle and aborts the
 *         tracks, so a sink learns that its audio ended; the tracks stay usable for a sink
 *         that starts while the service is stopped. Call before the package deinit.
 *
 * @param[in]  audio  Audio module state
 *
 * @return
 *       - ESP_OK           Every task has exited
 *       - ESP_ERR_TIMEOUT  A task did not exit; its stream handle may still be held
 */
esp_err_t bt_service_downlink_stop(struct bt_service_audio *audio);

/**
 * @brief  Hand a started stream with its retained handle to the downlink of its context
 *
 *         A stream the downlink cannot decode, or that arrived while stopping, is released here.
 *         Takes ownership of the handle when `stream->retained` is set.
 *
 * @note  Runs on the service event task.
 *
 * @param[in]  audio   Audio module state
 * @param[in]  stream  Snapshot of the started stream
 */
void bt_service_downlink_stream_started(struct bt_service_audio *audio, const bt_service_audio_stream_t *stream);

/**
 * @brief  Report that a stream the downlink follows stopped or was released by the package
 *
 * @note  Runs on the service event task. A handle the downlink does not follow is ignored.
 *
 * @param[in]  audio   Audio module state
 * @param[in]  handle  Stream handle as the package reported it
 */
void bt_service_downlink_stream_ended(struct bt_service_audio *audio, esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Provider of a received-audio stream
 *
 *         A sink aborts the track when it stops or unlinks without telling the source, so the
 *         track is made usable again here. It is announced when it does not exist yet, so a
 *         sink that links before any audio arrives waits on its queue instead of polling.
 *
 * @param[in]   audio         Audio module state
 * @param[in]   stream        Service stream, DL_MEDIA or DL_VOICE
 * @param[out]  out_provider  Receives the provider
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    audio is NULL or out_provider is NULL
 *       - ESP_ERR_NOT_SUPPORTED  `stream` carries no received audio
 *       - ESP_ERR_NO_MEM         The track could not be added
 */
esp_err_t bt_service_downlink_get_provider(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                           esp_media_provider_t *out_provider);

/**
 * @brief  Apply the link request of the sink of a stream
 *
 * @param[in]  audio    Audio module state
 * @param[in]  stream   Service stream, DL_MEDIA or DL_VOICE
 * @param[in]  request  Request of the sink
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    audio or request is NULL
 *       - ESP_ERR_NOT_SUPPORTED  `stream` carries no received audio
 *       - ESP_ERR_NO_MEM         The cache mode could not be set
 */
esp_err_t bt_service_downlink_set_request(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                          const esp_media_service_request_t *request);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
