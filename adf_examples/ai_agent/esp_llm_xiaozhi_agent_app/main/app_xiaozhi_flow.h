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
 * @brief  Show a status, sentence, and face, then play a prompt
 *
 *         When @p wait is true, blocks while the prompt plays; when false, starts
 *         playback without waiting (safe from an event callback). NULL text or
 *         sound fields are skipped. Not thread-safe. Not ISR-safe.
 *
 * @param[in]  player          Prompt player; NULL skips the sound
 * @param[in]  status          Status line; NULL leaves it unchanged
 * @param[in]  message         Sentence; NULL leaves it unchanged
 * @param[in]  emotion         Face name; NULL leaves it unchanged
 * @param[in]  sound_basename  SPIFFS prompt name; NULL or empty skips playback
 * @param[in]  wait            True to wait for completion, false for async playback
 */
void app_xiaozhi_alert(esp_player_service_t *player,
                       const char *status,
                       const char *message,
                       const char *emotion,
                       const char *sound_basename,
                       bool wait);

/**
 * @brief  Voice-session screens
 *
 *         Standby clears the sentence. The other values leave it.
 */
typedef enum {
    APP_XIAOZHI_SESSION_STANDBY    = 0,  /*!< Standby, neutral face, empty sentence */
    APP_XIAOZHI_SESSION_CONNECTING = 1,  /*!< Connecting, neutral face */
    APP_XIAOZHI_SESSION_LISTENING  = 2,  /*!< Listening, neutral face */
    APP_XIAOZHI_SESSION_SPEAKING   = 3,  /*!< Speaking; the face stays as it is */
    APP_XIAOZHI_SESSION_OFFLINE    = 4,  /*!< Offline, sad face */
} app_xiaozhi_session_t;

/**
 * @brief  Show one voice-session screen
 *
 *         Not thread-safe. Not ISR-safe. Provisioning, activation, and OTA
 *         keep their own alerts.
 *
 * @param[in]  session  Screen to show
 */
void app_xiaozhi_show_session(app_xiaozhi_session_t session);

/**
 * @brief  Check in, offer OTA, and wait until the device is activated
 *
 *         Blocks until activation finishes or version check retries are exhausted.
 *         A successful OTA reboots and does not return. Not thread-safe. Not ISR-safe.
 *
 * @param[in]  player  Prompt player; NULL skips sounds
 *
 * @return
 *       - ESP_OK    On success
 *       - ESP_FAIL  If the version check retries are exhausted
 *       - Others    Error returned by the last version check
 */
esp_err_t app_xiaozhi_run_activation(esp_player_service_t *player);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
