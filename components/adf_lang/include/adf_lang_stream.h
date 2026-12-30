/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdint.h>

#include "adf_lang_types.h"
#include "adf_lang_rtsp.h"
#include "adf_lang_rtmp.h"
#include "adf_lang_sip.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Stop the endpoint, remove its links and free the handle
 *
 * @note  On teardown error the handle remains valid and ownership stays with
 *         the caller. A failed stop leaves links intact. After unlink, the node can be unavailable even
 *         while the handle is retained for a destroy retry. Retry outside the event callback.
 *
 * @param[in]  handle  Handle from protocol creation; invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Callback-origin teardown would wait on a foreign publisher
 *       - ESP_ERR_NO_MEM         Event Hub quiescence allocation failed; retry is safe
 *       - ESP_ERR_TIMEOUT        Endpoint shutdown timed out, retry shutdown before releasing the handle
 *       - Others                 Error from subscription or service teardown
 */
esp_err_t adf_lang_stream_destroy(adf_lang_stream_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(stream);

/**
 * @brief  Set the RTSP or RTMP URL; only while stopped
 *
 * @param[in]  handle  Stream handle
 * @param[in]  url     Media URL
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle or url is NULL
 *       - ESP_ERR_INVALID_STATE  The endpoint is running
 */
esp_err_t adf_lang_stream_set_url(adf_lang_stream_handle_t handle, const char *url);

/**
 * @brief  Start the session
 *
 * @param[in]  handle  Stream handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Already running or no URL set
 *       - Others                 Error from the native service
 */
esp_err_t adf_lang_stream_start(adf_lang_stream_handle_t handle);

/**
 * @brief  Tear the session down
 *
 * @param[in]  handle  Stream handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle transition is active or called from Event Hub dispatch
 *       - ESP_ERR_TIMEOUT        Endpoint shutdown timed out, retry shutdown before releasing the handle
 *       - Others                 Error returned by the service stop hook
 */
esp_err_t adf_lang_stream_stop(adf_lang_stream_handle_t handle);

/**
 * @brief  Media node of the endpoint; SIP uses separate uplink and downlink streams
 *
 * @param[in]  handle  Stream handle
 *
 * @return
 *       - Pointer  Borrowed node valid until teardown, or NULL for a missing or closing handle
 */
adf_lang_node_handle_t adf_lang_stream_node(adf_lang_stream_handle_t handle);

/**
 * @brief  Read the instance generation used to identify stream events
 *
 * @param[in]  handle  Stream handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_stream_get_instance_gen(adf_lang_stream_handle_t handle);

/**
 * @brief  Underlying native media service
 *
 * @note  Owned by adf_lang; valid until adf_lang_stream_destroy() returns ESP_OK.
 *
 * @param[in]  handle  Stream handle
 *
 * @return
 *       - Pointer  Borrowed service pointer, or NULL if unavailable
 */
void *adf_lang_stream_native(adf_lang_stream_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
