/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define PLAYER_FAKE_WAV_STEREO_48K_URL  "file:///ut_wav/stereo48k.wav"
#define PLAYER_FAKE_WAV_STEREO_16K_URL  "file:///ut_wav/stereo16k.wav"
#define PLAYER_FAKE_WAV_MONO_16K_URL    "file:///ut_wav/mono16k.wav"

/**
 * @brief  Mount the read-only in-memory WAV VFS for unit tests (idempotent)
 *
 * @return
 *       - ESP_OK  Mounted (or already mounted)
 *       - Others  VFS registration failure
 */
esp_err_t player_fake_wav_mount(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
