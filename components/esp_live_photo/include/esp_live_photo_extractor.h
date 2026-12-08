/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_extractor.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Live photo extractor container type
 */
#define ESP_EXTRACTOR_TYPE_LIVE_PHOTO  ((esp_extractor_type_t)EXTRACTOR_4CC('L', 'P', 'H', 'O'))

/**
 * @brief  Register live photo extractor type to esp_extractor
 *
 * @return
 *       - ESP_EXTRACTOR_ERR_OK       On success
 *       - ESP_EXTRACTOR_ERR_INV_ARG  Invalid registration parameters
 *       - ESP_EXTRACTOR_ERR_NO_MEM   No memory for registration table
 */
esp_extractor_err_t esp_live_photo_extractor_register(void);

/**
 * @brief  Unregister live photo extractor type from esp_extractor
 *
 * @return
 *       - ESP_EXTRACTOR_ERR_OK       On success
 *       - ESP_EXTRACTOR_ERR_INV_ARG  Invalid argument
 */
esp_extractor_err_t esp_live_photo_extractor_unregister(void);

/**
 * @brief  Take the cover JPEG that parse already loaded into the output pool
 *
 * @note  Parse copies the cover JPEG into the extractor output pool once. This call returns that buffer
 *        directly: no second copy and no extra file read. The caller owns it and must call
 *        `esp_extractor_release_frame` when finished.
 *        The extractor still owns the buffer until this call. `esp_extractor_read_frame` and
 *        `esp_extractor_close` release it back to the pool when the caller has not taken it.
 *        A cover read after that release loads the JPEG again. The output pool must be larger than the cover.
 *
 * @param[in]   extractor  Extractor handle
 * @param[out]  cover      Output frame information
 *
 * @return
 *       - ESP_EXTRACTOR_ERR_OK         On success
 *       - ESP_EXTRACTOR_ERR_INV_ARG    Invalid input argument
 *       - ESP_EXTRACTOR_ERR_NOT_FOUND  Cover JPEG not found
 *       - ESP_EXTRACTOR_ERR_NO_MEM     No pool memory available
 *       - ESP_EXTRACTOR_ERR_READ       IO read failure
 */
esp_extractor_err_t esp_live_photo_extractor_read_cover_frame(esp_extractor_handle_t extractor,
                                                              esp_extractor_frame_info_t *cover);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
