/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "sdkconfig.h"

#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi_service_prov.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#if CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE

/**
 * @brief  BLUFI provisioning configuration
 */
typedef struct {
    const char                     *name;              /*!< Provisioning name; NULL uses default */
    const char                     *device_name;       /*!< Optional hub device name; 31 characters at most */
    uint8_t                         default_priority;  /*!< Default priority for submitted credentials */
    esp_wifi_service_profile_mgr_t  profile_manager;   /*!< Profile manager handle; created and owned by caller */
} esp_wifi_service_prov_blufi_config_t;

/**
 * @brief  Prepare BLUFI on the initialized ESP Bluetooth Hub
 *
 *         Call after `esp_bt_hub_init()` and before `esp_bt_hub_start()`. Not ISR-safe. May block.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  Hub is not initialized, or BLUFI is already prepared
 *       - ESP_ERR_NO_MEM         NimBLE BTC task allocation failed
 *       - ESP_FAIL               NimBLE GATT server or BTC task initialization failed
 */
esp_err_t esp_wifi_service_prov_blufi_hub_prepare(void);

/**
 * @brief  Release the BLUFI native-stack registration
 *
 *         Call after `esp_bt_hub_stop()` and before `esp_bt_hub_deinit()`. Not ISR-safe. May block.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  BLUFI is not prepared, or the hub runtime is not stopped
 */
esp_err_t esp_wifi_service_prov_blufi_hub_release(void);

/**
 * @brief  Create BLUFI provisioning instance
 *
 * @param[in]   config    BLUFI provisioning configuration
 * @param[out]  out_prov  Created provisioning handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid arguments
 *       - ESP_ERR_NO_MEM         Out of memory
 */
esp_err_t esp_wifi_service_prov_blufi_create(const esp_wifi_service_prov_blufi_config_t *config,
                                             esp_wifi_service_prov_t *out_prov);

/**
 * @brief  Destroy BLUFI provisioning instance
 *
 * @note  On failure the instance and its hub handles are kept; retry after ESP_ERR_INVALID_STATE or Others
 *
 * @param[in]  prov  BLUFI provisioning handle
 *
 * @return
 *       - ESP_OK                 Instance released and freed
 *       - ESP_ERR_INVALID_ARG    @p prov is NULL, or a hub handle held by the instance is stale or unknown
 *       - ESP_ERR_INVALID_STATE  Hub host context is missing, starting or stopping, or the client still owns a lease
 *       - Others                 Classic scan mode was not applied on client close
 */
esp_err_t esp_wifi_service_prov_blufi_destroy(esp_wifi_service_prov_t prov);

#endif  /* CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE */

#ifdef __cplusplus
}
#endif  /* __cplusplus */
