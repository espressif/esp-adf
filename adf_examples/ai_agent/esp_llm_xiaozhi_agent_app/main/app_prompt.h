/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "esp_player_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Play a SPIFFS prompt on the wake-up stream
 *
 *         When @p wait is true, blocks for up to 30 seconds until playback
 *         finishes; when false, returns as soon as playback starts (safe from
 *         an event callback). Not thread-safe. Not ISR-safe.
 *
 * @param[in]  player           Player from the Xiaozhi media graph
 * @param[in]  spiffs_basename  File name under file://spiffs/, such as "popup.ogg"
 * @param[in]  wait             True to wait for completion, false for async playback
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If player or the file name is invalid, or the URI does not fit
 *       - ESP_ERR_TIMEOUT      If @p wait is true and playback does not finish within 30 seconds
 *       - Others               Error returned by the player
 */
esp_err_t app_prompt_play(esp_player_service_t *player, const char *spiffs_basename, bool wait);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
