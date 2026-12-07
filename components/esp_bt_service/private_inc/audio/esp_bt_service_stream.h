/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_bt_audio_stream.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define BT_SERVICE_AUDIO_CODEC_CFG_MAX  64  /*!< Codec configuration bytes kept in a stream snapshot */

/**
 * @brief  Properties of a Bluetooth audio stream, copied inside the package event callback
 */
typedef struct {
    esp_bt_audio_stream_handle_t      handle;  /*!< Identity, or an owned reference when `retained` is set */
    esp_bt_audio_stream_state_t       state;
    esp_bt_audio_stream_dir_t         direction;
    esp_bt_audio_stream_profile_t     profile;
    uint32_t                          context;
    esp_bt_audio_stream_codec_type_t  codec_type;
    uint32_t                          sample_rate;
    uint32_t                          channels;   /*!< 1 or 2 */
    uint32_t                          locations;  /*!< Audio channel location bitmask (ESP_BT_AUDIO_AUDIO_LOC_*) */
    uint32_t                          bits;
    uint32_t                          codec_cfg_size;  /*!< Bytes copied into codec_cfg */
    uint8_t                           codec_cfg[BT_SERVICE_AUDIO_CODEC_CFG_MAX];
    bool                              retained;  /*!< The callback retained `handle`; the receiver releases it */
} bt_service_audio_stream_t;

#ifdef __cplusplus
}
#endif  /* __cplusplus */
