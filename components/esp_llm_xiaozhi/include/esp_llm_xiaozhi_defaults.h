/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "sdkconfig.h"

#include "esp_fourcc.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/** @brief  Default Xiaozhi audio codec */
#define ESP_LLM_XIAOZHI_DEFAULT_AUDIO_CODEC  ESP_FOURCC_OPUS
/** @brief  Default Xiaozhi audio sample rate in Hz */
#define ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE  16000U
/** @brief  Opus does not use PCM bits-per-sample */
#define ESP_LLM_XIAOZHI_DEFAULT_AUDIO_BITS   0U

/** @brief  Microphone Opus frame duration in milliseconds, independent of the downlink */
#define ESP_LLM_XIAOZHI_UPLINK_FRAME_SIZE_MS  60U

/** @brief  Default frame duration announced in the audio hello message */
#ifdef CONFIG_ESP_LLM_XIAOZHI_DOWNLINK_FRAME_SIZE_MS
#define ESP_LLM_XIAOZHI_DEFAULT_DOWNLINK_FRAME_SIZE_MS  CONFIG_ESP_LLM_XIAOZHI_DOWNLINK_FRAME_SIZE_MS
#else
#define ESP_LLM_XIAOZHI_DEFAULT_DOWNLINK_FRAME_SIZE_MS  60
#endif  /* CONFIG_ESP_LLM_XIAOZHI_DOWNLINK_FRAME_SIZE_MS */

#ifdef __cplusplus
}
#endif  /* __cplusplus */
