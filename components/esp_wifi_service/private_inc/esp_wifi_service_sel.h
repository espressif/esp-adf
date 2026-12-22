/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif.h"
#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_scan.h"
#include "esp_wifi_service_selector.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define WIFI_SEL_US_PER_SECOND  1000000LL

/**
 * @brief  Selector handle
 */
typedef void *esp_wifi_service_selector_handle_t;

/**
 * @brief  Selector internal event IDs
 */
typedef enum {
    ESP_WIFI_SERVICE_SELECTOR_EVT_CANDIDATE = 0,          /*!< Candidate selected from scan result */
    ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCHING,              /*!< Selector decided to switch/connect */
    ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCH_FAILED,          /*!< Switch/connect failed */
    ESP_WIFI_SERVICE_SELECTOR_EVT_BLACKLISTED,            /*!< BSSID blacklisted */
    ESP_WIFI_SERVICE_SELECTOR_EVT_RSSI_LOW,               /*!< RSSI below threshold */
    ESP_WIFI_SERVICE_SELECTOR_EVT_ACCESS_FAILED,          /*!< Access check failed */
    ESP_WIFI_SERVICE_SELECTOR_EVT_LATENCY_DEGRADED,       /*!< Latency degraded */
    ESP_WIFI_SERVICE_SELECTOR_EVT_THROUGHPUT_DEGRADED,    /*!< Throughput degraded */
    ESP_WIFI_SERVICE_SELECTOR_EVT_STA_CONFIG,             /*!< Station config is about to be applied */
    ESP_WIFI_SERVICE_SELECTOR_EVT_DIRECT_CONNECT_RESULT,  /*!< Terminal result of one direct connect request */
} esp_wifi_service_selector_event_t;

/**
 * @brief  Selector -> service event callback
 *
 *         The selector emits only selection-decision related events
 *         (candidate, switching, blacklist, switch failure, connectivity)
 *         and the terminal result of one direct connect request.
 *
 * @param[in]  evt        Selector event id
 * @param[in]  data       Payload pointer; lifetime is bounded by the callback
 * @param[in]  user_data  User data supplied in ::esp_wifi_service_selector_config_t
 */
typedef void (*esp_wifi_service_selector_event_cb_t)(esp_wifi_service_selector_event_t evt, void *data,
                                                     void *user_data);

/**
 * @brief  Initialization parameters for ::esp_wifi_service_selector_init
 */
typedef struct {
    esp_wifi_service_profile_mgr_t         profile_manager;  /*!< From ::esp_wifi_service_profile_mgr_init */
    const esp_wifi_service_selector_cfg_t *selector_cfg;     /*!< Selector configuration; NULL uses built-in defaults */
    esp_wifi_service_scan_handle_t         scan_agent;       /*!< Shared Wi-Fi scan agent */
    esp_wifi_service_selector_event_cb_t   event_cb;         /*!< Selector event callback */
    void                                  *user_data;        /*!< User data passed to @c event_cb */
} esp_wifi_service_selector_config_t;

/**
 * @brief  Allocate selector and load profiles via profile manager
 *
 * @param[in]   cfg         Configuration (must provide @c profile_manager; @c selector_cfg may be NULL for defaults).
 * @param[out]  out_handle  Selector handle on success
 *
 * @return
 *       - ESP_OK     On success
 *       - ESP_ERR_*  On invalid argument, load failure, or out of memory
 */
esp_err_t esp_wifi_service_selector_init(const esp_wifi_service_selector_config_t *cfg,
                                         esp_wifi_service_selector_handle_t *out_handle);

/**
 * @brief  Set or clear the shared Wi-Fi scan agent used by the selector
 *
 * @param[in]  handle      Selector handle from ::esp_wifi_service_selector_init
 * @param[in]  scan_agent  Scan agent handle; NULL detaches the current agent
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If @p handle is NULL or not initialized
 */
esp_err_t esp_wifi_service_selector_set_scan_agent(esp_wifi_service_selector_handle_t handle,
                                                   esp_wifi_service_scan_handle_t scan_agent);

/**
 * @brief  Set or clear the station netif whose address events the selector takes as its own
 *
 * @note  IP_EVENT_STA_GOT_IP of another netif neither finishes a direct request nor restarts health
 *         monitors. Clear it before the netif is destroyed.
 *
 * @param[in]  handle     Selector handle from ::esp_wifi_service_selector_init
 * @param[in]  sta_netif  Station netif; NULL accepts events of any interface again
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If @p handle is NULL or not initialized
 */
esp_err_t esp_wifi_service_selector_set_sta_netif(esp_wifi_service_selector_handle_t handle, esp_netif_t *sta_netif);

/**
 * @brief  Stop selector if started, unregister handlers, free controller
 *
 * @note   Must not be called from inside a selector event callback.
 *
 * @param[in]  handle  Selector handle from ::esp_wifi_service_selector_init
 */
void esp_wifi_service_selector_deinit(esp_wifi_service_selector_handle_t handle);

/**
 * @brief  Start selector logic (register WIFI / IP handlers, timers, optional connectivity probe).
 *
 * @param[in]  handle  Selector handle
 *
 * @return
 *       - ESP_OK     On success
 *       - ESP_ERR_*  On failure
 */
esp_err_t esp_wifi_service_selector_start(esp_wifi_service_selector_handle_t handle);

/**
 * @brief  Stop timers, unregister WIFI / IP handlers, and tear down connectivity probe
 *
 * @note  Waits (bounded) for an in-flight check timer callback before removing the scan callback;
 *         must not be called from inside a selector event callback. A disconnect event still owed
 *         by a cancelled direct attempt is discarded. Before freeing them, stop waits for an in-flight
 *         probe or throughput start/stop to finish.
 *
 * @param[in]  handle  Selector handle
 */
void esp_wifi_service_selector_stop(esp_wifi_service_selector_handle_t handle);

/**
 * @brief  Query whether selector logic is started
 *
 * @param[in]   handle       Selector handle
 * @param[out]  started_out  True if selector is started
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid argument
 */
esp_err_t esp_wifi_service_selector_is_started(esp_wifi_service_selector_handle_t handle, bool *started_out);

/**
 * @brief  Direct connection settings for one selector reservation
 */
typedef struct {
    uint32_t  id;            /*!< Generation assigned by reserve_connect */
    bool      extended;      /*!< Report early failure and support cancellation */
    uint8_t   max_attempts;  /*!< Total driver connection attempts */
    int64_t   deadline_us;   /*!< Absolute monotonic deadline or zero for nonblocking submission */
} esp_wifi_service_sel_connect_t;

/**
 * @brief  Internal direct-connect completion payload
 */
typedef struct {
    esp_wifi_service_direct_connect_result_t  pub;  /*!< Public result forwarded to subscribers */
    uint32_t                                  id;   /*!< Request id from reserve_connect() */
} esp_wifi_service_sel_direct_result_t;

/**
 * @brief  Reserve direct connection ownership before writing the profile
 *
 * @param[in]      handle   Selector handle
 * @param[in,out]  request  Caller settings; receives the request ID on success
 *
 * @return
 *       - ESP_OK                 On success; release once after submission or wait, even on error
 *       - ESP_ERR_INVALID_ARG    Invalid handle or request
 *       - ESP_ERR_INVALID_STATE  Another direct request is active
 */
esp_err_t esp_wifi_service_selector_reserve_connect(esp_wifi_service_selector_handle_t handle,
                                                    esp_wifi_service_sel_connect_t *request);

/**
 * @brief  Release the caller's reservation without stopping an accepted asynchronous request
 *
 * @param[in]  handle  Selector handle
 * @param[in]  id      ID returned by reserve_connect
 */
void esp_wifi_service_selector_release_connect(esp_wifi_service_selector_handle_t handle, uint32_t id);

/**
 * @brief  Query whether a reserved direct request is still preparing
 *
 * @param[in]   handle         Selector handle from ::esp_wifi_service_selector_init
 * @param[in]   id             Request ID returned by ::esp_wifi_service_selector_reserve_connect
 * @param[out]  preparing_out  True if the request with @p id is still reserved and preparing
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid handle or argument
 */
esp_err_t esp_wifi_service_selector_is_connect_preparing(esp_wifi_service_selector_handle_t handle, uint32_t id,
                                                         bool *preparing_out);

/**
 * @brief  Tell whether no direct connect request is active or owes a disconnect event
 *
 *         False while a direct request is preparing, leaving its previous AP or connecting to its target,
 *         so a caller that waits for an IP address does not take the previous AP's address for the result;
 *         the validated address is reported through ::ESP_WIFI_SERVICE_SELECTOR_EVT_DIRECT_CONNECT_RESULT.
 *
 * @param[in]  handle  Selector handle
 *
 * @return
 *       - True  when the station is left to automatic selection; false if @p handle is NULL
 */
bool esp_wifi_service_selector_direct_idle(esp_wifi_service_selector_handle_t handle);

/**
 * @brief  Apply the saved profile directly and wait for completion if a deadline is set
 *
 * @param[in]  handle   Selector handle
 * @param[in]  profile  Caller-owned enabled profile, copied before return
 * @param[in]  request  Reserved request; valid until return
 *
 * @return
 *       - ESP_OK                 On acceptance or successful wait
 *       - ESP_ERR_INVALID_ARG    Invalid argument, or a STA config subscriber rewrote the SSID
 *       - ESP_ERR_INVALID_STATE  Selector stopped, reservation cancelled, or the station was disconnected by
 *                                another caller while connecting
 *       - ESP_ERR_WIFI_PASSWORD  The target AP rejected the credentials
 *       - ESP_ERR_TIMEOUT        Deadline expired
 *       - ESP_FAIL               Attempts exhausted
 *       - Others                 Wi-Fi driver error
 */
esp_err_t esp_wifi_service_selector_request_connect(esp_wifi_service_selector_handle_t handle,
                                                    const esp_wifi_service_profile_t *profile,
                                                    const esp_wifi_service_sel_connect_t *request);

/**
 * @brief  Request one scan + selection cycle
 *
 * @note  Returns ESP_OK at once while a cancelled direct attempt still owes a disconnect event; the scan
 *         starts when that event arrives or after the first scan retry interval.
 *
 * @param[in]  handle  Selector handle
 *
 * @return
 *       - ESP_OK     On success or throttled
 *       - ESP_ERR_*  On invalid state
 */
esp_err_t esp_wifi_service_selector_request_reeval(esp_wifi_service_selector_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
