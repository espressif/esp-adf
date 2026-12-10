/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "esp_err.h"
#include "esp_player_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Confirm the running image when it is pending rollback verification
 *
 *         Returns ESP_OK when there is no running partition or it is not pending.
 *         Not thread-safe. Not ISR-safe.
 *
 * @return
 *       - ESP_OK  On success, including when confirmation is not required
 *       - Others  Error returned by esp_ota_service_confirm_update()
 */
esp_err_t app_xiaozhi_ota_confirm_if_pending(void);

/**
 * @brief  Download @p firmware_url and reboot into the new image
 *
 *         Blocks until the download finishes, fails, or times out after 10 minutes.
 *         On success this function reboots and does not return. On failure the
 *         caller can continue the chat flow. Not thread-safe. Not ISR-safe.
 *
 * @param[in]  player            Prompt player; NULL skips the upgrade sound
 * @param[in]  firmware_url      HTTPS firmware URL; required
 * @param[in]  firmware_version  Version shown on the screen; NULL is allowed
 *
 * @return
 *       - ESP_OK               Not returned; success reboots
 *       - ESP_ERR_INVALID_ARG  If firmware_url is NULL, empty, or not HTTPS
 *       - ESP_ERR_NO_MEM       If the wait event group cannot be created
 *       - ESP_ERR_TIMEOUT      If the download does not finish within 10 minutes
 *       - ESP_FAIL             If the OTA session reports a failed item
 *       - Others               Error returned by the OTA service
 */
esp_err_t app_xiaozhi_ota_upgrade(esp_player_service_t *player,
                                  const char *firmware_url,
                                  const char *firmware_version);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
