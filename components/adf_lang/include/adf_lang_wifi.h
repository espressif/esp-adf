/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default Wi-Fi configuration: four saved networks
 */
#define ADF_LANG_WIFI_CFG_DEFAULT()  {  \
    .max_profiles       = 4,            \
    .provision_password = NULL,         \
}

typedef struct adf_lang_wifi *adf_lang_wifi_handle_t;

/**
 * @brief  Wi-Fi events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_WIFI)
 */
typedef enum {
    ADF_LANG_WIFI_EVT_CONNECTED    = 1,  /*!< Associated with the access point */
    ADF_LANG_WIFI_EVT_DISCONNECTED = 2,  /*!< Association lost; value is the Wi-Fi reason code, or 0 if unavailable */
    ADF_LANG_WIFI_EVT_GOT_IP       = 3,  /*!< Station got an address; `text` is dotted IPv4, `value` the raw address */
    ADF_LANG_WIFI_EVT_LOST_IP      = 4,  /*!< Station lost its address */
    ADF_LANG_WIFI_EVT_SCAN_RESULT  = 5,  /*!< SSID in text, channel in stream, positive RSSI loss in value */
    ADF_LANG_WIFI_EVT_SCAN_DONE    = 6,  /*!< Total AP count in value, including omitted entries */
    ADF_LANG_WIFI_EVT_PROV_STARTED = 7,  /*!< SoftAP ready */
    ADF_LANG_WIFI_EVT_PROV_STOPPED = 8,  /*!< Provisioning finished */
    ADF_LANG_WIFI_EVT_PROV_ERROR   = 9,  /*!< Provisioning failed */
} adf_lang_wifi_evt_t;

/**
 * @brief  Wi-Fi create configuration
 */
typedef struct {
    uint8_t     max_profiles;        /*!< Saved networks kept in NVS, 1-16 */
    const char *provision_password;  /*!< Optional HTTP SoftAP password copied during create */
} adf_lang_wifi_cfg_t;

/**
 * @brief  Station and provisioning addresses without credentials
 */
typedef struct {
    char  ip[16];       /*!< Station IPv4 address, empty until acquired */
    char  ap_ssid[33];  /*!< Provisioning network SSID, empty when inactive */
    char  ap_ip[16];    /*!< Provisioning HTTP host, empty until ready */
} adf_lang_wifi_info_t;

/**
 * @brief  Read current station and provisioning addresses
 *
 * @param[in]   handle  Service handle
 * @param[out]  out     Current snapshot
 *
 * @return
 *       - ESP_OK               Snapshot available
 *       - ESP_ERR_INVALID_ARG  Invalid handle or output
 */
esp_err_t adf_lang_wifi_get_info(adf_lang_wifi_handle_t handle, adf_lang_wifi_info_t *out);

/**
 * @brief  Saved network metadata without credentials
 */
typedef struct {
    char     ssid[33];  /*!< Network name */
    bool     enabled;   /*!< Eligible for connection */
    uint8_t  priority;  /*!< Higher values are preferred */
} adf_lang_wifi_profile_t;

/**
 * @brief  Request a scan and deliver up to ten strongest networks via poll
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_wifi_scan(adf_lang_wifi_handle_t handle);

/**
 * @brief  List saved networks without passwords
 *
 * @param[in]   handle    Wi-Fi handle
 * @param[out]  profiles  Metadata array
 * @param[in]   capacity  Array length
 * @param[out]  count     Entries written
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_wifi_profiles(adf_lang_wifi_handle_t handle, adf_lang_wifi_profile_t *profiles,
                                 size_t capacity, size_t *count);

/**
 * @brief  Change automatic connection eligibility
 *
 * @param[in]  handle  Wi-Fi handle
 * @param[in]  ssid    Network name
 * @param[in]  enable  Allow selection
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_wifi_enable_profile(adf_lang_wifi_handle_t handle, const char *ssid, bool enable);

/**
 * @brief  Remove one saved network
 *
 * @param[in]  handle  Wi-Fi handle
 * @param[in]  ssid    Network name
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_wifi_forget(adf_lang_wifi_handle_t handle, const char *ssid);

/**
 * @brief  Control the password-protected HTTP SoftAP
 *
 * @param[in]  handle  Wi-Fi handle
 * @param[in]  enable  Start or stop provisioning
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_wifi_provision(adf_lang_wifi_handle_t handle, bool enable);

/**
 * @brief  Request asynchronous network selection from saved profiles
 *
 * @note  Starting selection can stop provisioning.
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - ESP_OK                 Request accepted
 *       - ESP_ERR_INVALID_STATE  Closed handle or connection in progress
 *       - Others                 Selector or profile error
 */
esp_err_t adf_lang_wifi_request_reeval(adf_lang_wifi_handle_t handle);

/**
 * @brief  Check whether a provisioning endpoint is running
 *
 * @param[in]   handle   Wi-Fi handle
 * @param[out]  running  Receives provisioning state
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid arguments or service error
 */
esp_err_t adf_lang_wifi_is_provisioning(adf_lang_wifi_handle_t handle, bool *running);

/**
 * @brief  Create the Wi-Fi station service; networks are saved in the NVS namespace "adf_wifi"
 *
 * @note  Do not combine with the Arduino WiFi library or the MicroPython network module.
 *         Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                         On success
 *       - ESP_ERR_INVALID_ARG            Output is NULL or cfg has an invalid profile count
 *       - ESP_ERR_NVS_NO_FREE_PAGES      NVS has no free pages
 *       - ESP_ERR_NO_MEM                 Allocation failed
 *       - ESP_ERR_INVALID_STATE          Another instance is still active
 *       - ESP_ERR_NVS_NEW_VERSION_FOUND  NVS contains a newer, incompatible data format
 *       - Others                         Error from the Wi-Fi service
 */
esp_err_t adf_lang_wifi_create(const adf_lang_wifi_cfg_t *cfg, adf_lang_wifi_handle_t *out);

/**
 * @brief  Disconnect, stop Wi-Fi and free the handle
 *
 * @note  On teardown error the handle remains valid and ownership stays with
 *         the caller; retry destroy after leaving any Event Hub callback.
 *
 * @param[in]  handle  Handle from adf_lang_wifi_create(); invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Connect is in progress or teardown would wait on a callback
 *       - ESP_ERR_NO_MEM         Event Hub quiescence allocation failed; retry is safe
 *       - Others                 Error from subscription or service teardown
 */
esp_err_t adf_lang_wifi_destroy(adf_lang_wifi_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(wifi);

/**
 * @brief  Destroy a Wi-Fi handle after its connect task was deleted
 *
 *         Soft-reset path only. Clears a stuck `connecting` flag left by a
 *         MicroPython thread that `mp_thread_deinit()` already deleted, then
 *         runs the normal destroy sequence.
 *
 * @param[in]  handle  Wi-Fi handle, invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 Handle destroyed
 *       - ESP_ERR_INVALID_ARG    Missing handle
 *       - ESP_ERR_INVALID_STATE  Teardown cannot complete yet
 *       - Others                 Error from adf_lang_wifi_destroy(), retry without freeing the handle
 */
esp_err_t adf_lang_wifi_destroy_abandoned(adf_lang_wifi_handle_t handle);

/**
 * @brief  Start Wi-Fi; connects to the best saved network if any
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Already started
 *       - Others                 Error from the Wi-Fi service
 */
esp_err_t adf_lang_wifi_start(adf_lang_wifi_handle_t handle);

/**
 * @brief  Stop Wi-Fi
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle transition is active or called from Event Hub dispatch
 *       - Others                 Error returned by the service stop hook
 */
esp_err_t adf_lang_wifi_stop(adf_lang_wifi_handle_t handle);

/**
 * @brief  Save a network and connect to it
 *
 * @note  Blocks up to wait_s seconds for an address when wait_s is not zero.
 *
 * @param[in]  handle    Started Wi-Fi handle
 * @param[in]  ssid      Network name
 * @param[in]  password  Passphrase, or NULL for an open network
 * @param[in]  wait_s    Seconds to wait for an address, 0 returns at once
 *
 * @return
 *       - ESP_OK                 On success; with wait_s 0 the address comes later as ADF_LANG_WIFI_EVT_GOT_IP
 *       - ESP_ERR_INVALID_ARG    handle or ssid is NULL
 *       - ESP_ERR_TIMEOUT        No address within wait_s
 *       - ESP_ERR_INVALID_STATE  A connection attempt is already in progress
 *       - Others                 Error from the Wi-Fi service
 */
esp_err_t adf_lang_wifi_connect(adf_lang_wifi_handle_t handle, const char *ssid, const char *password, uint32_t wait_s);

/**
 * @brief  Underlying esp_wifi_service_t *
 *
 * @note  Owned by adf_lang; valid until adf_lang_wifi_destroy() returns ESP_OK.
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - Pointer  Borrowed service pointer, or NULL if unavailable
 */
void *adf_lang_wifi_native(adf_lang_wifi_handle_t handle);

/**
 * @brief  Read the instance generation used to identify wifi events
 *
 * @param[in]  handle  Wi-Fi handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_wifi_get_instance_gen(adf_lang_wifi_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
