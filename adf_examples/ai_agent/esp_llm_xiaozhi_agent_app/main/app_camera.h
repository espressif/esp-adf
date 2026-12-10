/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#if CONFIG_XIAOZHI_ENABLE_CAMERA

/**
 * @brief  Capture one complete JPEG from the board camera
 *
 *         Opens the camera for a single frame and then releases it. The caller
 *         owns @p out_data and must free() it. Blocks until one frame arrives
 *         or the attempts are exhausted. Not thread-safe. Not ISR-safe.
 *
 * @param[out]  out_data  Receives a heap JPEG buffer
 * @param[out]  out_size  Receives the JPEG size in bytes
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If an argument is NULL
 *       - ESP_ERR_NOT_FOUND    If the board has no camera, or no complete JPEG arrived
 *       - ESP_ERR_NO_MEM       If the copy buffer cannot be allocated
 *       - Others               Error returned by the camera or capture service
 */
esp_err_t app_camera_capture_jpeg(uint8_t **out_data, size_t *out_size);

#endif  /* CONFIG_XIAOZHI_ENABLE_CAMERA */

#ifdef __cplusplus
}
#endif  /* __cplusplus */
