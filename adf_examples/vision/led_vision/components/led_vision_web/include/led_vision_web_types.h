/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/** @brief  Pipeline-owned context; HTTP only borrows and forwards this pointer. */
typedef struct led_vision_sys led_vision_sys_t;

/** @brief  Camera-only state borrowed by the sensor-control callbacks. */
typedef struct led_vision_camera_ctrl_context led_vision_camera_ctrl_context_t;

/** @brief  Application-level color adjustment applied after esp_ambient_led. */
typedef struct {
    int32_t  saturation_percent;      /*!< Output saturation multiplier in percent */
    int32_t  value_percent;           /*!< Output brightness multiplier in percent */
    bool     hue_attraction_enabled;  /*!< Enable hue-center attraction */
    int32_t  hue_range_degrees;       /*!< Attraction half-range in degrees */
    int32_t  hue_strength_percent;    /*!< Attraction strength in percent */
    int32_t  min_saturation_percent;  /*!< Saturation threshold for hue attraction */
    int32_t  hue_center_count;        /*!< Number of equally spaced hue centers */
} led_vision_color_policy_cfg_t;

/** @brief  Runtime SC101IOT exposure, metering, and color-processing controls. */
typedef struct {
    /* Automatic exposure and metering. */

    bool     exposure_auto;     /*!< 0x0070[1:0]: AEC and AGC both enabled */
    int32_t  ae_target;         /*!< 0x0072[6:0], target luma is ae_target * 2 */
    int32_t  ae_weights[16];    /*!< 4x4 metering weights, row-major, each 0..3 */
    bool     front_light_mode;  /*!< 0x0070[6], front-light compensation */
    bool     back_light_mode;   /*!< 0x0086[7], back-light compensation */

    /* Manual exposure. */

    int32_t  integration_time;  /*!< {0x008d, 0x008e}, sensor-native value */
    int32_t  global_gain;       /*!< {0x008b[3:0], 0x008c}, sensor-native value */

    /* White balance. */

    bool     awb_enabled;    /*!< 0x00b0[0], automatic white balance */
    int32_t  awb_red_gain;   /*!< 0x00c9, sensor-native red gain */
    int32_t  awb_blue_gain;  /*!< 0x00c8, sensor-native blue gain */

    /* Sensor image controls. */

    bool     gamma_enabled;             /*!< 0x00f5[1], active-low enable */
    bool     color_correction_enabled;  /*!< 0x00f5[2], active-low enable */
    bool     saturation_enabled;        /*!< 0x00f5[5], active-low enable */
    int32_t  blue_saturation;           /*!< 0x0149, Cb gain divided by 128 */
    int32_t  red_saturation;            /*!< 0x014a, Cr gain divided by 128 */
    bool     contrast_enabled;          /*!< 0x00f5[6], active-low enable */
    int32_t  contrast;                  /*!< 0x014b, coefficient divided by 64 */
} led_vision_camera_ctrl_t;

/** @brief  Caller-owned frame copy; release with led_vision_pipeline_snapshot_release(). */
typedef struct {
    /* Owned frame buffer. */

    uint8_t *data;    /*!< Owned JPEG frame copy */
    void    *handle;  /*!< Opaque release token */

    /* Image metadata. */

    size_t  size;    /*!< Number of bytes in data */
    int     width;   /*!< Width in pixels */
    int     height;  /*!< Height in pixels */
} led_vision_snapshot_t;

#ifdef __cplusplus
}
#endif  /* __cplusplus */
