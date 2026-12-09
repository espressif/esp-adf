/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_err.h"
#include "esp_wifi_service_prov_http.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Start SoftAP
 *
 *         The SoftAP is a process-wide singleton without reference counting.
 *
 * @param[in]  softap_cfg  SoftAP configuration
 * @param[in]  owner_name  Agent name that owns the SoftAP; read during start to request the DNS task settings
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid arguments, or a non-empty password that is not 8..63 printable ASCII
 *       - ESP_ERR_INVALID_STATE  If SoftAP is already started or a default AP netif (WIFI_AP_DEF) already exists
 *       - ESP_ERR_NO_MEM         Out of memory
 *       - ESP_FAIL               If the default AP netif cannot be created
 *       - Others                 Errors returned by the Wi-Fi driver or esp_netif
 */
esp_err_t wifi_prov_softap_start(const esp_wifi_service_prov_softap_config_t *softap_cfg, const char *owner_name);

/**
 * @brief  Stop SoftAP
 *
 *         Stops the captive DNS task, tears down the SoftAP and frees its context.
 *         Does nothing if the SoftAP is not started.
 *
 * @note  Blocks until the DNS task has exited, logging a warning while it is still running.
 */
void wifi_prov_softap_stop(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
