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
 * @brief  Sink streams that carry audio to send; the order of the uplink table
 */
typedef enum {
    BT_SERVICE_AUDIO_UPLINK_VOICE = 0,
    BT_SERVICE_AUDIO_UPLINK_MEDIA,
    BT_SERVICE_AUDIO_UPLINK_MAX,
} bt_service_uplink_id_t;

/**
 * @brief  One uplink: a sink stream with its PCM source and its encode task
 */
typedef struct bt_service_uplink bt_service_uplink_t;

struct bt_service_audio;

/**
 * @brief  Create the uplinks of the audio module, one per sink stream
 *
 *         Call before any link; destroy with bt_service_uplink_deinit().
 *
 * @param[in]  audio  Audio module state
 *
 * @return
 *       - ESP_OK          On success
 *       - ESP_ERR_NO_MEM  An uplink could not be created; nothing is left behind
 */
esp_err_t bt_service_uplink_init(struct bt_service_audio *audio);

/**
 * @brief  Destroy the uplinks
 *
 * @note  Every source has to be unlinked and the service stopped before this call.
 *
 * @param[in]  audio  Audio module state
 */
void bt_service_uplink_deinit(struct bt_service_audio *audio);

/**
 * @brief  Let the uplinks read their sources again; called when the service starts
 *
 * @param[in]  audio  Audio module state
 */
void bt_service_uplink_start(struct bt_service_audio *audio);

/**
 * @brief  Stop every uplink before esp_bt_audio is deinitialized
 *
 *         Stops the encode tasks, aborts the source of every linked stream so that
 *         the source stops filling its queues, and releases every retained stream
 *         handle. The links stay; how an aborted source recovers depends on its
 *         implementation (for example, restarting or re-enabling
 *         esp_audio_capture_service, or relinking sources that clear abort on link).
 *
 * @param[in]  audio  Audio module state
 *
 * @return
 *       - ESP_OK           Every task has exited
 *       - ESP_ERR_TIMEOUT  A task did not exit; its stream handle may still be held
 */
esp_err_t bt_service_uplink_stop(struct bt_service_audio *audio);

/**
 * @brief  Hand a started stream with its retained handle to the uplink of its context
 *
 *         Takes ownership of the handle when `stream->retained` is set, and gives it
 *         back at once when the service is stopping.
 *
 * @note  Runs on the service event task.
 *
 * @param[in]  audio   Audio module state
 * @param[in]  stream  Snapshot of the started stream
 */
void bt_service_uplink_stream_started(struct bt_service_audio *audio, const bt_service_audio_stream_t *stream);

/**
 * @brief  Report that a stream an uplink follows stopped or was released by the package
 *
 * @note  Runs on the service event task. A handle no uplink follows is ignored.
 *
 * @param[in]  audio   Audio module state
 * @param[in]  handle  Stream handle as the package reported it
 */
void bt_service_uplink_stream_ended(struct bt_service_audio *audio, esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Report that the downlink received one packet of call audio
 *
 *         The uplink of the call answers each such packet with one encoded frame, so
 *         it sends at the pace of the link. Never blocks.
 *
 * @param[in]  audio  Audio module state
 */
void bt_service_uplink_pulse(struct bt_service_audio *audio);

/**
 * @brief  Set the PCM source of a sink stream; NULL unlinks it
 *
 *         A source that is linked while the service runs is read at once, also when
 *         no stream is active: a capture source blocks its pipeline when nobody
 *         reads. Linking the source that is already linked again only wakes the
 *         task (which lets sources that clear abort on link deliver again). Another
 *         source replaces the current one; the replaced one is aborted.
 *
 * @param[in]  audio     Audio module state
 * @param[in]  stream    Service stream, UL_VOICE or UL_MEDIA
 * @param[in]  provider  Provider of the source, NULL to unlink
 *
 * @return
 *       - ESP_OK                 Source is set
 *       - ESP_ERR_INVALID_ARG    audio is NULL, or provider is NULL or has no ops
 *       - ESP_ERR_NOT_SUPPORTED  `stream` carries no audio to send
 *       - ESP_ERR_INVALID_STATE  The uplink does not exist
 *       - ESP_ERR_NO_MEM         The task could not be started
 */
esp_err_t bt_service_uplink_set_provider(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                         const esp_media_provider_t *provider);

/**
 * @brief  Apply the link request of the uplink of a stream
 *
 * @param[in]   audio        Audio module state
 * @param[in]   stream       Service stream, UL_VOICE or UL_MEDIA
 * @param[out]  out_request  Receives the request; the uplink reads track by track
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    audio or out_request is NULL
 *       - ESP_ERR_NOT_SUPPORTED  `stream` carries no audio to send
 */
esp_err_t bt_service_uplink_get_request(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                        esp_media_service_request_t *out_request);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
