/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default service name for esp_lite_audio_service_create()
 *
 *         Worker tasks request scheduler overrides under this name when
 *         cfg->name is not set.
 */
#define ESP_LITE_AUDIO_SERVICE_NAME  "lite_audio"

/**
 * @brief  Scheduler thread names for esp_lite_audio_service
 *
 *         Tune stack / priority / core through esp_service_scheduler_set_cb().
 *         Requests use cfg.name (ESP_LITE_AUDIO_SERVICE_NAME is "lite_audio").
 *
 *         Task flow:
 *           - lite_record: Board ADC capture, channel selection, and optional WakeNet
 *           - lite_codec:  Uplink encode, downlink / tone decode, resample, volume, and Board DAC output
 */

/** Shared encode, decode, resample, and DAC output worker task */
#define ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME  "lite_codec"

/** Capture ADC read and optional WakeNet worker task */
#define ESP_LITE_AUDIO_SERVICE_RECORD_TASK_NAME  "lite_record"

#ifdef __cplusplus
}
#endif  /* __cplusplus */
