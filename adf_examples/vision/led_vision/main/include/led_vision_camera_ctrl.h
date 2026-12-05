/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"

#include "led_vision_web_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/** @brief  Sensor controls borrow the descriptor and own register serialization. */
struct led_vision_camera_ctrl_context {
    int                fd;        /*!< V4L2 descriptor owned by the pipeline */
    SemaphoreHandle_t  reg_lock;  /*!< Owns serialization for paged register transactions */
};

/**
 * @brief  Initialize serialization for paged SC101IOT register transactions
 *
 *         SC101IOT exposes a global page-select register.  The page selection and the
 *         following register access must therefore be serialized as one transaction.
 *         Init/deinit belong to the single pipeline lifecycle; stop all users before deinit.
 *
 * @param[in,out]  ctx  Sensor controls that own the register lock and borrow the descriptor
 *
 * @return
 *       - ESP_OK               Register lock is ready
 *       - ESP_ERR_INVALID_ARG  ctx is NULL
 *       - ESP_ERR_NO_MEM       Register mutex allocation failed
 */
esp_err_t led_vision_camera_ctrl_init(led_vision_camera_ctrl_context_t *ctx);

/**
 * @brief  Release the sensor register lock after all control users have stopped
 *
 * @param[in,out]  ctx  Sensor controls to release; borrowed descriptor is unchanged; NULL is ignored
 */
void led_vision_camera_ctrl_deinit(led_vision_camera_ctrl_context_t *ctx);

/**
 * @brief  Apply the example's deterministic SC101IOT startup policy
 *
 *         The AE 4x4 weights are written as the datasheet-defined raw register values
 *         00 FF FF FF instead of relying on the sensor's observed cold-boot state.
 * @param[in]  ctx  Sensor controls with a valid borrowed V4L2 descriptor
 * @return
 *       - ESP_OK                 Startup controls applied
 *       - ESP_ERR_INVALID_STATE  Camera or register lock is unavailable
 *       - ESP_ERR_TIMEOUT        Register lock timed out (1000 ms)
 *       - ESP_FAIL               Sensor-register I/O failed
 */
esp_err_t led_vision_camera_ctrl_apply_defaults(led_vision_camera_ctrl_context_t *ctx);

/**
 * @brief  Read SC101IOT exposure, metering, and color-processing controls
 *
 * @param[in]   ctx  Sensor controls with a valid borrowed V4L2 descriptor
 * @param[out]  out  Current sensor-native controls
 *
 * @return
 *       - ESP_OK                 Controls read
 *       - ESP_ERR_INVALID_STATE  Camera/lock is unavailable or AEC and AGC modes differ
 *       - ESP_ERR_INVALID_ARG    out is NULL
 *       - ESP_ERR_TIMEOUT        Register lock timed out (1000 ms)
 *       - ESP_FAIL               Sensor-register ioctl failed
 */
esp_err_t led_vision_camera_ctrl_get(led_vision_camera_ctrl_context_t *ctx, led_vision_camera_ctrl_t *out);

/**
 * @brief  Apply SC101IOT exposure, metering, and color-processing controls
 *
 * @param[in]  ctx   Sensor controls with a valid borrowed V4L2 descriptor
 * @param[in]  ctrl  Sensor-native controls to apply
 *
 * @return
 *       - ESP_OK                 Controls applied
 *       - ESP_ERR_INVALID_ARG    ctrl is NULL or fields are out of range
 *       - ESP_ERR_INVALID_STATE  Camera/lock is unavailable
 *       - ESP_ERR_TIMEOUT        Register lock timed out (1000 ms)
 *       - ESP_FAIL               Sensor-register ioctl failed
 *
 * @note  get/set serialize page selection and all registers as one transaction.
 *       An I/O failure can leave partial changes; read back the actual sensor state.
 */
esp_err_t led_vision_camera_ctrl_set(led_vision_camera_ctrl_context_t *ctx, const led_vision_camera_ctrl_t *ctrl);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
