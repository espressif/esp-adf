/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_service.h"
#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_scan.h"
#include "esp_wifi_service_selector.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Wi-Fi service event identifiers
 *
 * @note  Non-empty payloads are copied and owned by the hub until the delivery is released, so queue-mode
 *        subscribers receive stable data. The @c config pointer of ESP_WIFI_SERVICE_EVENT_STA_CONFIG is the
 *        exception: it refers to the live STA config and is valid only during synchronous callback delivery.
 */
typedef enum {
    ESP_WIFI_SERVICE_EVENT_CONNECTED                    = 101,  /*!< Wi-Fi service reports connected */
    ESP_WIFI_SERVICE_EVENT_DISCONNECTED                 = 102,  /*!< Wi-Fi service reports disconnected */
    ESP_WIFI_SERVICE_EVENT_PROV_STARTED                 = 103,  /*!< Provisioning transport started */
    ESP_WIFI_SERVICE_EVENT_PROV_STOPPED                 = 104,  /*!< Provisioning transport stopped */
    ESP_WIFI_SERVICE_EVENT_PROV_PEER_CONNECTED          = 105,  /*!< Provisioning peer connected */
    ESP_WIFI_SERVICE_EVENT_PROV_PEER_DISCONNECTED       = 106,  /*!< Provisioning peer disconnected */
    ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED     = 107,  /*!< Provisioning credential received */
    ESP_WIFI_SERVICE_EVENT_PROV_CUSTOM_DATA_RECEIVED    = 108,  /*!< Provisioning custom data received */
    ESP_WIFI_SERVICE_EVENT_PROV_ERROR                   = 109,  /*!< Provisioning runtime error */
    ESP_WIFI_SERVICE_EVENT_STA_CONFIG                   = 110,  /*!< STA config can be adjusted before connect */
    ESP_WIFI_SERVICE_EVENT_STA_GOT_IP                   = 111,  /*!< Wi-Fi service reports station got IP */
    ESP_WIFI_SERVICE_EVENT_STA_LOST_IP                  = 112,  /*!< Wi-Fi service reports station lost IP */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_CANDIDATE           = 113,  /*!< Selector candidate chosen from scan result */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCHING           = 114,  /*!< Selector decided to switch/connect */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED       = 115,  /*!< Selector switch/connect failed */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_BLACKLISTED         = 116,  /*!< Selector blacklisted one BSSID */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_ACCESS_FAILED       = 117,  /*!< Selector probe access check failed */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_LATENCY_DEGRADED    = 118,  /*!< Selector latency check degraded */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_THROUGHPUT_DEGRADED = 119,  /*!< Selector throughput check degraded */
    ESP_WIFI_SERVICE_EVENT_SELECTOR_RSSI_LOW            = 120,  /*!< Selector RSSI check is below threshold */
    ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT        = 121,  /*!< Terminal result of one direct connect request */
} esp_wifi_service_event_t;

/**
 * @brief  Opaque Wi-Fi service handle
 */
typedef struct esp_wifi_service esp_wifi_service_t;

/**
 * @brief  Wi-Fi service configuration
 */
typedef struct {
    const char                            *name;             /*!< Service instance name for service manager */
    esp_wifi_service_profile_mgr_t         profile_manager;  /*!< Required profile manager handle;
                                                                  created and owned by the caller */
    esp_wifi_service_prov_t               *prov_list;        /*!< Provisioning handle array owned by application */
    size_t                                 prov_num;         /*!< Number of entries in prov_list */
    const esp_wifi_service_selector_cfg_t *selector_policy;  /*!< Selector policy; NULL uses built-in defaults */
} esp_wifi_service_config_t;

/**
 * @brief  One direct connection request
 *
 *         Zero-initialize and set at least ssid and max_attempts. The caller owns both strings
 *         and may release them as soon as esp_wifi_service_request_connect_ex() returns.
 */
typedef struct {
    const char *ssid;          /*!< Non-empty NUL-terminated SSID */
    const char *password;      /*!< NUL-terminated password or NULL for an open network */
    uint8_t     prio;          /*!< Profile priority, 0 to ESP_WIFI_SERVICE_PROFILE_PRIORITY_MAX */
    uint8_t     max_attempts;  /*!< Total connection attempts including the first, 1 to 255 */
    uint32_t    wait_sec;      /*!< Total wait in seconds across attempts, 0 for asynchronous submission */
} esp_wifi_service_connect_cfg_t;

/**
 * @brief  Create Wi-Fi service instance
 *
 * @note  The caller is responsible for creating the profile manager before calling this function and
 *        destroying it after @c esp_wifi_service_destroy succeeds. The same handle should be passed to
 *        each provisioning config so that all components share one profile store.
 * @note  The service owns the Wi-Fi driver and the default STA netif, so only one instance can exist per application
 *
 * @param[in]   cfg          Required configuration; @c profile_manager must be a valid, initialised handle
 * @param[out]  out_service  Created service handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid argument
 *       - ESP_ERR_NO_MEM         Out of memory
 *       - ESP_ERR_INVALID_STATE  Wi-Fi driver already initialized or default STA netif already exists
 *       - Others                 Errors returned by the Wi-Fi driver or netif initialization
 */
esp_err_t esp_wifi_service_create(const esp_wifi_service_config_t *cfg, esp_wifi_service_t **out_service);

/**
 * @brief  Destroy the service
 *
 * @note  Single-owner operation, never from subscriber, service or selector event callbacks. Success
 *        frees the instance; failure retains it for teardown retry. Stop all
 *        external callers first; do not manually free a failed instance.
 *        Before the driver is stopped, the call waits for TCP connections of the station that still owe their
 *        peer a FIN, so a socket closed right before the call delivers its FIN. The wait ends as soon as none is
 *        left, when the link is down, or after `CONFIG_LWIP_TCP_RTO_TIME` plus 500 ms (2 s with the IDF defaults).
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid argument
 *       - Others               Cleanup error; instance retained for retry
 */
esp_err_t esp_wifi_service_destroy(esp_wifi_service_t *service);

/**
 * @brief  Get profile manager handle owned by service
 *
 * @param[in]   service      Service handle
 * @param[out]  manager_out  Profile manager handle owned by service
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  NULL argument
 */
esp_err_t esp_wifi_service_get_profile_manager(esp_wifi_service_t *service,
                                               esp_wifi_service_profile_mgr_t *manager_out);

/**
 * @brief  Get the shared scan handle owned by service
 *
 * @note  Selector, provisioning transports, and application code should share
 *        this agent so scan requests can be coalesced and receive the same
 *        driver scan records.
 *
 * @param[in]   service          Service handle
 * @param[out]  scan_handle_out  Scan handle owned by service
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  NULL argument
 */
esp_err_t esp_wifi_service_get_scan_handle(esp_wifi_service_t *service,
                                           esp_wifi_service_scan_handle_t *scan_handle_out);

/**
 * @brief  Start all provisioning instances
 *
 * @note  The call waits for a concurrent mode change to finish; called from an event callback it returns
 *        ESP_ERR_INVALID_STATE instead of waiting.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid argument
 *       - ESP_ERR_INVALID_STATE  Called from an event callback during a concurrent mode change
 *       - Others                 Provisioning-specific error
 */
esp_err_t esp_wifi_service_start_provisioning(esp_wifi_service_t *service);

/**
 * @brief  Stop all started provisioning instances
 *
 * @note  The call waits for a concurrent mode change to finish; called from an event callback it returns
 *        ESP_ERR_INVALID_STATE instead of waiting.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid argument
 *       - ESP_ERR_INVALID_STATE  Called from an event callback during a concurrent mode change
 *       - Others                 Provisioning-specific error
 */
esp_err_t esp_wifi_service_stop_provisioning(esp_wifi_service_t *service);

/**
 * @brief  Query provisioning running state
 *
 * @param[in]   service      Service handle
 * @param[out]  running_out  True if any provisioning instance is running
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid argument
 */
esp_err_t esp_wifi_service_is_provisioning_running(esp_wifi_service_t *service, bool *running_out);

/**
 * @brief  Save a Wi-Fi profile and request connection to the specified SSID
 *
 * @note  This API stores or updates the profile as enabled, stops provisioning, starts
 *        the selector if needed, and asks the selector to connect to the specified saved
 *        profile directly without running a scan/re-evaluation cycle. The driver scans all channels and
 *        ranks matching BSSIDs by signal strength; an ESP_WIFI_SERVICE_EVENT_STA_CONFIG subscriber may set
 *        another scan method. It tries once and waits for IP or timeout even on an asynchronous failure, except
 *        that an authentication failure ends the wait at once with ESP_ERR_WIFI_PASSWORD. After an asynchronous
 *        failure, the wait continues for a late IP address or the timeout, except that an explicit stop or
 *        start_provisioning ends it with ESP_ERR_INVALID_STATE (destroying a started service stops it first).
 *        The wait ends when the selector has finished the request with the target's IP address, or when the
 *        station gets an IP address after the request ended; an IP address of the previous AP or of another netif
 *        does not end it.
 *        Use esp_wifi_service_request_connect_ex() for bounded retries and early failure reporting.
 *        An ESP_WIFI_SERVICE_EVENT_STA_CONFIG subscriber must not change the SSID, otherwise the request fails
 *        with ESP_ERR_INVALID_ARG before any attempt, and automatic selection continues.
 *        A legacy request already in flight is replaced and reported as cancelled with ESP_ERR_INVALID_STATE.
 *        A legacy request that ends with ESP_FAIL resumes automatic selection. An authentication failure or an
 *        explicit station disconnect does not.
 *        The call waits for a concurrent provisioning start or stop, service start or stop, or re-evaluation
 *        to finish; called from an event callback it returns ESP_ERR_INVALID_STATE instead of waiting.
 *
 * @param[in]  service   Service handle
 * @param[in]  ssid      NUL-terminated SSID
 * @param[in]  password  NUL-terminated password; NULL is treated as an empty password
 * @param[in]  prio      Profile priority, 0 to ::ESP_WIFI_SERVICE_PROFILE_PRIORITY_MAX
 * @param[in]  wait_sec  Seconds to wait for STA got IP; 0 returns after the request is accepted and the outcome
 *                       is then reported through ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT; the wait is
 *                       unbounded when it exceeds the FreeRTOS tick range
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid argument
 *       - ESP_ERR_WIFI_PASSWORD  The target AP rejected the credentials
 *       - ESP_ERR_INVALID_STATE  An extended direct request is active, the service is not ready, the request
 *                                was cancelled during its preparation, or it was replaced by another legacy
 *                                request
 *       - ESP_ERR_TIMEOUT  @p wait_sec is non-zero and STA did not get IP in time
 *       - Others           From profile manager or selector
 */
esp_err_t esp_wifi_service_request_connect(esp_wifi_service_t *service, char *ssid, char *password, uint8_t prio,
                                           uint32_t wait_sec);

/**
 * @brief  Save a profile once and try the specified SSID a bounded number of times
 *
 *         A failed connection (STA disconnect before getting IP) starts the next attempt without
 *         selecting another profile. Leaving the previous AP does not count. An authentication failure
 *         reported by the target AP and a disconnect of the station requested by another caller end the
 *         request immediately; neither is retried. If the driver returns ESP_ERR_WIFI_CONN, the selector
 *         disconnects and retries once for that attempt after the disconnect event or the first scan retry
 *         interval. A refused call does not consume an attempt or extend the deadline.
 *         There is no per-attempt DHCP timeout. The driver scans all channels and ranks matching
 *         BSSIDs by signal strength unless an ESP_WIFI_SERVICE_EVENT_STA_CONFIG subscriber sets another
 *         scan method. ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT reports the outcome once for every accepted
 *         request, also when it is cancelled, with the value a blocking call returns for that outcome. With
 *         wait_sec zero, that event rather than ESP_WIFI_SERVICE_EVENT_STA_GOT_IP indicates the outcome.
 *
 * @note  Only one direct request may be active. Explicit re-evaluation, provisioning start or service
 *        stop cancels this request. Do not block from an event callback or destroy during a call.
 *        Profile storage and selector startup may allocate memory and block. An ESP_WIFI_SERVICE_EVENT_STA_CONFIG
 *        subscriber must not change the SSID, otherwise the request fails with ESP_ERR_INVALID_ARG before any attempt.
 *        Cancelling relies on the disconnect event of the Wi-Fi driver; if the driver posts none, automatic selection
 *        and later direct requests resume after the first scan retry interval.
 *        A request cancelled during its preparation leaves provisioning and the selector untouched.
 *        A request that fails before its first attempt, at submission, or with a recoverable terminal failure
 *        such as exhausted attempts, timeout or a driver error resumes automatic selection. A password rejection
 *        (ESP_ERR_WIFI_PASSWORD) and an external disconnect (ESP_ERR_INVALID_STATE) do not.
 *        The call waits for a concurrent provisioning start or stop, service start or stop, or re-evaluation
 *        to finish; called from an event callback it returns ESP_ERR_INVALID_STATE instead of waiting.
 *
 * @param[in]  service  Wi-Fi service handle
 * @param[in]  cfg      Caller-owned configuration, valid until return
 *
 * @return
 *       - ESP_OK                 Target obtained IP, or asynchronous request accepted
 *       - ESP_ERR_INVALID_ARG    Invalid handle, credentials, priority or zero attempts, or the SSID was changed
 *                                by an ESP_WIFI_SERVICE_EVENT_STA_CONFIG subscriber
 *       - ESP_ERR_WIFI_PASSWORD  The target AP rejected the credentials
 *       - ESP_ERR_INVALID_STATE  Service unavailable, another direct request active, request cancelled, or the
 *                                station was disconnected by another caller while connecting
 *       - ESP_FAIL               All attempts failed before the deadline
 *       - ESP_ERR_TIMEOUT        Total wait expired; no further attempts will start
 *       - ESP_ERR_WIFI_CONN      The driver refused the connection again or could not be disconnected
 *       - Others                 Profile, provisioning, selector or driver error
 */
esp_err_t esp_wifi_service_request_connect_ex(esp_wifi_service_t *service, const esp_wifi_service_connect_cfg_t *cfg);

/**
 * @brief  Request one Wi-Fi selector re-evaluation cycle
 *
 * @note  Cancels any active esp_wifi_service_request_connect_ex() request.
 *        This API is asynchronous. It returns after the request is accepted, not after scan
 *        results are evaluated or a connection decision is completed.
 *        If the selector is already running and no re-evaluation is in flight, this API attempts
 *        to start a Wi-Fi scan before returning. If a scan/re-evaluation is already in flight, the
 *        request is marked pending and runs after the current cycle finishes. If the selector is not
 *        running but saved profiles exist, the service starts the selector and schedules evaluation.
 *        The call waits for a concurrent mode change to finish; called from an event callback it returns
 *        ESP_ERR_INVALID_STATE instead of waiting.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 On success or when the request is throttled
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_NOT_FOUND      No Wi-Fi profile is available to evaluate
 *       - ESP_ERR_INVALID_STATE  Called from an event callback during a concurrent mode change, or the selector
 *                                handle is NULL
 *       - Others                 Selector-specific error
 */
esp_err_t esp_wifi_service_request_reeval(esp_wifi_service_t *service);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
