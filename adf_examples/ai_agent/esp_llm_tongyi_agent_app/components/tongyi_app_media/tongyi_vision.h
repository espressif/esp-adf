/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Opaque Tongyi vision subsystem (camera, LCD preview, latest JPEG cache)
 */
typedef struct tongyi_vision tongyi_vision_t;

/**
 * @brief  Initialize camera, LCD preview player, and JPEG cache
 *
 * @param[out]  out_vision  Receives the created vision handle; must point to NULL
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_NOT_FOUND      When LCD or camera is missing on the board
 *       - ESP_ERR_NOT_SUPPORTED  When built without CONFIG_TONGYI_APP_MODE_VISION
 *       - Others                 Error returned by board or video services
 */
esp_err_t tongyi_vision_create(tongyi_vision_t **out_vision);

/**
 * @brief  Start the LCD player, camera capture, and single-reader preview task
 *
 * @param[in]  vision  Vision handle from tongyi_vision_create()
 *
 * @return
 *       - ESP_OK  On success (including when @p vision is NULL)
 *       - Others  Error returned while starting services or preview thread
 */
esp_err_t tongyi_vision_start(tongyi_vision_t *vision);

/**
 * @brief  Stop the preview task, camera capture, and LCD player
 *
 *         Waits for explicit preview task exit before stopping underlying
 *         services. Returns ESP_ERR_TIMEOUT if the preview task does not exit
 *         in time, leaving resources intact for retry.
 *
 * @param[in]  vision  Vision handle; NULL is a no-op
 *
 * @return
 *       - ESP_OK           On success
 *       - ESP_ERR_TIMEOUT  If the preview task did not exit in time
 *       - Others           First error returned while stopping services
 */
esp_err_t tongyi_vision_stop(tongyi_vision_t *vision);

/**
 * @brief  Copy the latest complete JPEG frame captured by the preview task
 *
 *         Waits up to 1000 ms for the first cached JPEG if none has arrived yet.
 *         Caller frees @p *out_data with free().
 *
 * @param[in]   vision    Running vision handle
 * @param[out]  out_data  Receives malloc'd JPEG bytes
 * @param[out]  out_size  Receives JPEG byte length
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If an output pointer is NULL
 *       - ESP_ERR_INVALID_STATE  If vision is not ready
 *       - ESP_ERR_NOT_SUPPORTED  If built without CONFIG_TONGYI_APP_MODE_VISION
 *       - ESP_ERR_TIMEOUT        If no complete JPEG arrived within timeout
 *       - ESP_ERR_NO_MEM         If allocation failed
 */
esp_err_t tongyi_vision_capture_jpeg(tongyi_vision_t *vision, uint8_t **out_data, size_t *out_size);

/**
 * @brief  Stop and destroy all vision resources
 *
 *         Retains handles and board devices if stopping the preview task or
 *         destroying a service fails so the caller can retry safely.
 *
 * @param[in,out]  vision  Address of a vision handle; cleared on full teardown
 *
 * @return
 *       - ESP_OK  On success (including when @p *vision is NULL)
 *       - Others  First error encountered during teardown
 */
esp_err_t tongyi_vision_destroy(tongyi_vision_t **vision);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
