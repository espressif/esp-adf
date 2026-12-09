/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "sdkconfig.h"

#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi_service_prov.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE

/**
 * @brief  Transport scheme for the network provisioning agent
 */
typedef enum {
    ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,  /*!< SoftAP transport with HTTP server */
    ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE,     /*!< BLE transport with GATT server */
} esp_wifi_service_prov_network_scheme_t;

/**
 * @brief  Security version for the network provisioning agent
 */
typedef enum {
    ESP_WIFI_SERVICE_PROV_NETWORK_SEC_0,  /*!< No security (plain-text) */
    ESP_WIFI_SERVICE_PROV_NETWORK_SEC_1,  /*!< X25519 key exchange with PoP authentication */
    ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,  /*!< SRP6a based authentication and key exchange */
} esp_wifi_service_prov_network_security_t;

/**
 * @brief  Security 2 credential source
 *
 *         Either a username/password pair (dev mode, salt and verifier are generated
 *         on the fly) or pre-computed salt and verifier bytes. When @c sec2_username
 *         is non-NULL the username/password path is used; otherwise the salt/verifier
 *         fields are consumed.
 */
typedef struct {
    const char *sec2_username;      /*!< Optional username for dev-mode SRP generation */
    const char *sec2_password;      /*!< Optional password for dev-mode SRP generation */
    const char *sec2_salt;          /*!< Pre-computed salt bytes; used when @c sec2_username is NULL */
    uint16_t    sec2_salt_len;      /*!< Length of @c sec2_salt in bytes */
    const char *sec2_verifier;      /*!< Pre-computed verifier bytes; used when @c sec2_username is NULL */
    uint16_t    sec2_verifier_len;  /*!< Length of @c sec2_verifier in bytes */
} esp_wifi_service_prov_network_sec2_t;

/**
 * @brief  network provisioning agent configuration
 */
typedef struct {
    const char                               *name;              /*!< Provisioning name; NULL uses default "network" */
    esp_wifi_service_prov_network_scheme_t    scheme;            /*!< Transport scheme */
    esp_wifi_service_prov_network_security_t  security;          /*!< Security version */
    const char                               *pop;               /*!< PoP for security 1; NULL for none */
    esp_wifi_service_prov_network_sec2_t      sec2;              /*!< Security 2 parameters; ignored unless
                                                                      @c security is SEC_2 */
    const char                               *service_name;      /*!< SoftAP SSID or BLE device name;
                                                                      NULL uses PROV_XXXXXX */
    const char                               *service_key;       /*!< SoftAP WPA2 password; NULL for open AP,
                                                                      ignored for BLE */
    bool                                      keep_ble_on;       /*!< Keep BLE on after provisioning (BLE only) */
    uint8_t                                   default_priority;  /*!< Default priority for submitted credentials */
    esp_wifi_service_profile_mgr_t            profile_manager;   /*!< Profile manager; created and owned by caller */
} esp_wifi_service_prov_network_config_t;

/**
 * @brief  Create network provisioning instance
 *
 * @param[in]   config    Network provisioning configuration
 * @param[out]  out_prov  Created provisioning handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid arguments, or the scheme or security value is out of range
 *       - ESP_ERR_NOT_SUPPORTED  The selected scheme or security version is not compiled
 *       - ESP_ERR_NO_MEM         Out of memory
 */
esp_err_t esp_wifi_service_prov_network_create(const esp_wifi_service_prov_network_config_t *config,
                                               esp_wifi_service_prov_t *out_prov);

/**
 * @brief  Destroy network provisioning instance
 *
 * @note  A session ended by the manager itself is released here.
 *        On failure the instance is kept; retry after ESP_ERR_INVALID_STATE or Others
 *
 * @param[in]  prov  Network provisioning handle
 *
 * @return
 *       - ESP_OK                 Instance released and freed
 *       - ESP_ERR_INVALID_ARG    @p prov is NULL
 *       - ESP_ERR_INVALID_STATE  Manager is still running, or the reset timer is still armed
 *       - Others                 Reset timer stop or delete failed; the instance is kept
 */
esp_err_t esp_wifi_service_prov_network_destroy(esp_wifi_service_prov_t prov);

#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */

#ifdef __cplusplus
}
#endif  /* __cplusplus */
