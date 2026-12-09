/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Session setup applied before start
 *
 *         A module is started only when its setup selects something: `audio` needs a Classic or LE role,
 *         `pan` a PAN role. `connectable` and `discoverable` are this service's visibility request rather
 *         than an exclusive controller setting: Classic scan mode is cast as this service's `esp_bt_hub`
 *         client vote (merged upward across all hub clients), and LE advertising follows `connectable`
 *         whenever an LE role is active. Other hub clients can keep the merged Classic scan mode more
 *         visible; in particular, when `pan.role` includes ESP_PAN_ROLE_GN or ESP_PAN_ROLE_NAP,
 *         `esp_bt_pan` independently votes connectable and general-discoverable until PAN stops
 *         (ESP_PAN_ROLE_PANU casts no scan-mode vote).
 */
typedef struct {
    esp_bt_service_audio_setup_t  audio;         /*!< Bluetooth audio roles */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    esp_bt_service_pan_setup_t    pan;           /*!< PAN roles and network interface */
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
    bool                          connectable;   /*!< Service visibility vote: accept incoming connections */
    bool                          discoverable;  /*!< Service visibility vote: be discoverable by remote devices */
} esp_bt_service_setup_t;

/**
 * @brief  Default initializer for esp_bt_service_setup_t
 */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#define ESP_BT_SERVICE_SETUP_DEFAULT()  {                  \
    .audio        = ESP_BT_SERVICE_AUDIO_SETUP_DEFAULT(),  \
    .pan          = ESP_BT_SERVICE_PAN_SETUP_DEFAULT(),    \
    .connectable  = true,                                  \
    .discoverable = true,                                  \
}
#else
#define ESP_BT_SERVICE_SETUP_DEFAULT()  {                  \
    .audio        = ESP_BT_SERVICE_AUDIO_SETUP_DEFAULT(),  \
    .connectable  = true,                                  \
    .discoverable = true,                                  \
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

/**
 * @brief  Discovery run time when esp_bt_service_discovery_params_t::timeout_ms is 0
 */
#define ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS  10000

/**
 * @brief  Longest discovery run time: the longest inquiry the Classic controller accepts
 */
#define ESP_BT_SERVICE_DISCOVERY_MAX_MS  (48 * 1280)

/**
 * @brief  Parameters of one discovery
 */
typedef struct {
    esp_bt_service_tech_t  tech;        /*!< Technologies to search, ESP_BT_SERVICE_TECH_* bits */
    uint32_t               timeout_ms;  /*!< How long to search, at most ESP_BT_SERVICE_DISCOVERY_MAX_MS; 0 uses ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS */
} esp_bt_service_discovery_params_t;

/**
 * @brief  Default initializer for esp_bt_service_discovery_params_t
 */
#define ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT()  {    \
    .tech       = ESP_BT_SERVICE_TECH_ALL,              \
    .timeout_ms = ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS,  \
}

/**
 * @brief  Service status snapshot
 */
typedef struct {
    esp_service_state_t         state;         /*!< Service lifecycle state */
    esp_bt_service_host_mode_t  host_mode;     /*!< Owner of the hub lifecycle */
    esp_bt_hub_state_t          host_state;    /*!< Hub lifecycle state */
    bool                        connectable;   /*!< Configured connectable vote (not merged controller scan mode) */
    bool                        discoverable;  /*!< Configured discoverable vote (not merged controller scan mode) */
    uint32_t                    modules_up;    /*!< esp_bt_service_module_t bits of the modules that are started */
    esp_bt_service_tech_t       discovering;   /*!< Technologies with a discovery in progress */
    uint16_t                    devices;       /*!< Devices in the device table */
} esp_bt_service_status_t;

/**
 * @brief  Apply the session setup
 *
 *         May be called while the service is stopped, any number of times.
 *         Pass NULL to restore ESP_BT_SERVICE_SETUP_DEFAULT().
 *
 * @param[in]  service  Service handle
 * @param[in]  setup    Setup to apply; NULL restores the defaults
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service is running or a lifecycle operation is active
 */
esp_err_t esp_bt_service_apply_setup(esp_bt_service_t *service, const esp_bt_service_setup_t *setup);

/**
 * @brief  Get a snapshot of the service and hub state
 *
 * @param[in]   service     Service handle
 * @param[out]  out_status  Receives the snapshot
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  service or out_status is NULL
 *       - Others               Error returned by esp_bt_hub_state_get()
 */
esp_err_t esp_bt_service_get_status(esp_bt_service_t *service, esp_bt_service_status_t *out_status);

/**
 * @brief  Search for devices
 *
 *         Classic inquiry and the LE scan run side by side and each one ends when the time
 *         limit passes. A device is reported as ESP_BT_SERVICE_EVENT_DEVICE_FOUND once its
 *         name is known, once per run and technology; devices without a name are only listed
 *         by esp_bt_service_get_devices(). Every device stays in the device table until the
 *         table is full or the service restarts. The end of each technology is reported as
 *         ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED. Stopping the service ends a running
 *         discovery without that event.
 *
 * @note  Not for event callbacks. May block. Thread-safe while running.
 *
 * @param[in]  service  Service handle
 * @param[in]  params   Technologies and duration; NULL searches both for the default time
 *
 * @return
 *       - ESP_OK                 Discovery is running for every requested technology
 *       - ESP_ERR_INVALID_ARG    service is NULL, `tech` is not a ESP_BT_SERVICE_TECH_* value, or `timeout_ms` is too long
 *       - ESP_ERR_INVALID_STATE  Service is not running, or one of the technologies is already being discovered
 *       - ESP_ERR_NOT_SUPPORTED  A requested technology cannot discover on this host
 *       - Others                 Error returned by the hub; nothing is left running
 */
esp_err_t esp_bt_service_start_discovery(esp_bt_service_t *service, const esp_bt_service_discovery_params_t *params);

/**
 * @brief  End a running discovery
 *
 *         The stop record is allocated before any timer or lease is touched.
 *         Every requested technology whose lease is then released has its
 *         discovering state cleared before this call returns, so
 *         esp_bt_service_start_discovery() may be called again for that
 *         technology immediately. Each released technology is reported later,
 *         on the event task and in call order, as
 *         ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED with its own reason. A
 *         technology whose lease is still held keeps running and is not reported
 *         stopped.
 *
 * @note  Not for event callbacks. May block. Thread-safe while running.
 *
 * @param[in]  service  Service handle
 * @param[in]  tech     ESP_BT_SERVICE_TECH_* bits of the discoveries to stop
 *
 * @return
 *       - ESP_OK                 Every requested discovery is stopped
 *       - ESP_ERR_INVALID_ARG    service is NULL or `tech` is not a ESP_BT_SERVICE_TECH_* value
 *       - ESP_ERR_INVALID_STATE  Service is not running, or none of the technologies is being discovered
 *       - ESP_ERR_NO_MEM         No memory for the stop record; discovery is unchanged
 *       - Others                 Error returned by the hub; running if lease held, else DISCOVERY_STOPPED carries it
 */
esp_err_t esp_bt_service_stop_discovery(esp_bt_service_t *service, esp_bt_service_tech_t tech);

/**
 * @brief  Change the visibility while the service runs
 *
 *         The new values are kept for the following starts. The Classic scan mode is cast as this
 *         service's `esp_bt_hub` client vote and LE advertising follows `connectable`. Other hub
 *         clients (including `esp_bt_pan` while running ESP_PAN_ROLE_GN or ESP_PAN_ROLE_NAP) can
 *         keep the merged Classic scan mode connectable and generally discoverable even when this
 *         service votes false. On failure, previously applied host and module visibility is rolled
 *         back to the prior settings (logging an error if any restoration fails), and `setup`
 *         retains the prior settings.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service       Service handle
 * @param[in]  connectable   Service vote for accepting incoming connections
 * @param[in]  discoverable  Service vote for Classic discoverability
 *
 * @return
 *       - ESP_OK                 Service's visibility vote was applied (merged scan mode depends on all hub clients)
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service is not running
 *       - Others                 Error returned by the hub or a module
 */
esp_err_t esp_bt_service_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable);

/**
 * @brief  Copy the device table
 *
 *         `devices` is the caller's buffer: one entry is `sizeof(esp_bt_service_device_info_t)` bytes,
 *         so the whole table takes that times ESP_BT_SERVICE_MAX_DEVICES.
 *
 * @param[in]   service    Service handle
 * @param[out]  devices    Receives up to `max` entries, most recently seen first
 * @param[in]   max        Capacity of `devices`
 * @param[out]  out_count  Number of entries written
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  service, devices or out_count is NULL, or `max` is 0
 */
esp_err_t esp_bt_service_get_devices(esp_bt_service_t *service, esp_bt_service_device_info_t *devices, uint16_t max,
                                     uint16_t *out_count);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
