/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_ambient_led.h"

/**
 * Firmware-default configuration in the native gui_led export format.
 *
 * To replace it, export a 1280x720 configuration from gui_led and save the
 * header as led_vision_ambient_config.h. The calibration points use pixel
 * coordinates in the capture frame.
 */
static const esp_ambient_led_cfg_t s_vertical_cfg = {
    .pts = {
        .ctrl_points = {
            {.x = 1078.0, .y = 529.5},
            {.x = 650.0, .y = 642.0},
            {.x = 232.0, .y = 543.0},
            {.x = 370.0, .y = 412.5},
            {.x = 422.0, .y = 376.5},
            {.x = 652.0, .y = 361.5},
            {.x = 874.0, .y = 367.5},
            {.x = 934.0, .y = 403.5},
        },
        .start_corner = ESP_AMBIENT_LED_CORNER_TL,
        .winding      = ESP_AMBIENT_LED_WIND_CW,
    },
    .image = {
        .width  = 1280,
        .height = 720,
        .format = ESP_AMBIENT_LED_FORMAT_RGB565_BE,
    },
    .roi_number = {
        .roi_number = {
            .top_bottom = 32,
            .right_left = 18,
        },
        .scale = {
            .top    = 0.15,
            .bottom = 0.15,
            .left   = 0.15,
            .right  = 0.15,
        },
        .start_corner = ESP_AMBIENT_LED_CORNER_TL,
        .winding      = ESP_AMBIENT_LED_WIND_CW,
    },
    .shift = {
        .max_shift = {
            .top    = 0.25,
            .bottom = 0.25,
            .left   = 0.25,
            .right  = 0.25,
        },
        .shift_step = {
            .top    = 0.05,
            .bottom = 0.05,
            .left   = 0.05,
            .right  = 0.05,
        },
        .roi_th = {
            .top    = 40.0,
            .bottom = 40.0,
            .left   = 40.0,
            .right  = 40.0,
        },
        .delay_frames      = 2,
        .recover_frames    = 4,
        .rg_ratio_min      = 0.0f,
        .rg_ratio_max      = 0.2f,
        .bg_ratio_min      = 0.0f,
        .bg_ratio_max      = 0.2f,
        .shift_match_count = {0, 0, 0, 0},
        .start_index       = {0, 0, 0, 0},
        .joint_shift       = 0,
    },
    .sample_filter = {
        .r_min          = 60,
        .r_max          = 255,
        .g_min          = 60,
        .g_max          = 255,
        .b_min          = 60,
        .b_max          = 255,
        .rg_ratio_min   = 0.8f,
        .rg_ratio_max   = 1.25f,
        .bg_ratio_min   = 0.8f,
        .bg_ratio_max   = 1.25f,
        .mode           = ESP_AMBIENT_LED_SAMPLE_MODE_MEAN,
        .min_ok_percent = 0,
    },
};
