/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_bt_pan.h"

#include "esp_bt_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  PAN module setup applied before start
 *
 *         A zero `role` leaves PAN out of the session. Security and SDP service names take the
 *         esp_bt_pan defaults; the network interface is passed on as is. The application owns
 *         every network interface except the PAN one, including a NAP uplink supplied through
 *         `netif.uplink_netif`. While PAN runs, ESP_PAN_ROLE_PANU casts no scan-mode vote on
 *         `esp_bt_hub`, whereas ESP_PAN_ROLE_GN and ESP_PAN_ROLE_NAP cause `esp_bt_pan` to
 *         independently vote connectable and general-discoverable on `esp_bt_hub` until PAN stops.
 */
typedef struct {
    esp_pan_role_mask_t        role;   /*!< Registered PAN roles: ESP_PAN_ROLE_* bits */
    esp_bt_pan_netif_config_t  netif;  /*!< Network interface configuration passed to esp_bt_pan_init() */
} esp_bt_service_pan_setup_t;

/**
 * @brief  Default initializer for esp_bt_service_pan_setup_t
 */
#define ESP_BT_SERVICE_PAN_SETUP_DEFAULT()  {    \
    .role  = 0,                                  \
    .netif = ESP_BT_PAN_NETIF_CONFIG_DEFAULT(),  \
}

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_PAN_STATE
 *
 *         Raised when the roles become ready and when PAN stops or fails on its own.
 *         A stop requested through the service raises no event.
 */
typedef struct {
    esp_bt_pan_state_t  state;   /*!< PAN lifecycle state when the event was raised */
    esp_err_t           reason;  /*!< Error reported with the event, zero when none */
} esp_bt_service_pan_state_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_PAN_LINK
 */
typedef struct {
    bool            opened;                         /*!< A link opened; otherwise it closed or was rejected */
    bool            rejected;                       /*!< The link was rejected because the link table is full */
    uint16_t        handle;                         /*!< Link handle, ESP_PAN_INVALID_HANDLE when none */
    esp_pan_role_t  local_role;                     /*!< Local role of the link */
    esp_pan_role_t  peer_role;                      /*!< Peer role of the link */
    char            addr[ESP_BT_SERVICE_ADDR_LEN];  /*!< Peer address */
    esp_err_t       status;                         /*!< Error reported with the event, zero when none */
} esp_bt_service_pan_link_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_PAN_CONGESTION
 */
typedef struct {
    uint16_t  handle;     /*!< Congested link */
    bool      congested;  /*!< Congestion state of the link */
} esp_bt_service_pan_congestion_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED
 */
typedef struct {
    uint32_t  dropped_rx_packets;  /*!< Cumulative number of dropped received packets */
} esp_bt_service_pan_rx_dropped_payload_t;

/**
 * @brief  Connect to a PAN peer
 *
 *         `local_role` is the initiator and must be registered in the setup;
 *         `peer_role` is the acceptor. The supported pairs are those of esp_bt_pan_connect().
 *         The call returns once the request is submitted; the outcome arrives as
 *         ESP_BT_SERVICE_EVENT_PAN_LINK.
 *
 * @note  Not for event callbacks. May block in the PAN stack.
 *
 * @param[in]  service     Service handle
 * @param[in]  addr        Peer address as "AA:BB:CC:DD:EE:FF"
 * @param[in]  local_role  Local initiator role
 * @param[in]  peer_role   Peer acceptor role
 *
 * @return
 *       - ESP_OK                 Connect request was submitted
 *       - ESP_ERR_INVALID_ARG    service or addr is NULL, or addr is not an address
 *       - ESP_ERR_INVALID_STATE  PAN is not started, or is not ready
 *       - Others                 esp_bt_pan_connect() rejected the request
 */
esp_err_t esp_bt_service_pan_connect(esp_bt_service_t *service, const char *addr, esp_pan_role_t local_role,
                                     esp_pan_role_t peer_role);

/**
 * @brief  Disconnect a PAN link
 *
 * @note  Not for event callbacks. May block in the PAN stack.
 *
 * @param[in]  service  Service handle
 * @param[in]  handle   Link handle
 *
 * @return
 *       - ESP_OK                 Disconnect request was submitted
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  PAN is not started, or is not ready
 *       - Others                 esp_bt_pan_disconnect() rejected the request
 */
esp_err_t esp_bt_service_pan_disconnect(esp_bt_service_t *service, uint16_t handle);

/**
 * @brief  Get the PAN lifecycle state
 *
 * @param[in]   service    Service handle
 * @param[out]  out_state  Receives ESP_BT_PAN_STATE_UNINITIALIZED when PAN is not started
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  service or out_state is NULL
 *       - Others               esp_bt_pan_get_state() rejected the request
 */
esp_err_t esp_bt_service_pan_get_state(esp_bt_service_t *service, esp_bt_pan_state_t *out_state);

/**
 * @brief  Get the PAN runtime statistics
 *
 * @param[in]   service    Service handle
 * @param[out]  out_stats  Receives zeroed statistics when PAN is not started
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  service or out_stats is NULL
 */
esp_err_t esp_bt_service_pan_get_stats(esp_bt_service_t *service, esp_bt_pan_stats_t *out_stats);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
