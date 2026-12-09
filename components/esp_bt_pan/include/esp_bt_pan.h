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
#include "esp_pan_api.h"

#include "esp_bt_hub.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_BT_PAN_MAX_DEVICE_NAME_LEN               ESP_BT_HUB_MAX_DEV_NAME_LEN
#define ESP_BT_PAN_MAX_LINKS                         (4)
#define ESP_BT_PAN_INIT_TIMEOUT_MS                   (10000)
#define ESP_BT_PAN_DEINIT_TIMEOUT_MS                 (10000)
#define ESP_BT_PAN_RX_DRAIN_TIMEOUT_MS               (1000)
#define ESP_BT_PAN_UPLINK_CALLBACK_DRAIN_TIMEOUT_MS  (1000)
#define ESP_BT_PAN_PRODUCER_DRAIN_TIMEOUT_MS         (1000)
#define ESP_BT_PAN_WORKER_STACK_SIZE                 (4096)
#define ESP_BT_PAN_WORKER_PRIORITY                   (5)
#define ESP_BT_PAN_EVENT_QUEUE_SIZE                  (12)
#define ESP_BT_PAN_RX_POOL_SIZE                      (4)
#define ESP_BT_PAN_MAX_NETIF_LEASES                  (4)

/**
 * @brief  PAN network interface mode
 */
typedef enum {
    ESP_BT_PAN_NETIF_AUTO = 0,  /*!< Select from one configured role; disable for multi-role */
    ESP_BT_PAN_NETIF_NONE,      /*!< Do not create an esp-netif instance */
    ESP_BT_PAN_NETIF_PANU,      /*!< DHCP client network interface for a PANU link */
    ESP_BT_PAN_NETIF_GN,        /*!< Static IPv4 hub address and DHCP server for GN peers */
    ESP_BT_PAN_NETIF_NAP,       /*!< DHCP server network interface for a NAP */
} esp_bt_pan_netif_mode_t;

/**
 * @brief  PAN lifecycle state
 */
typedef enum {
    ESP_BT_PAN_STATE_UNINITIALIZED = 0,  /*!< No PAN resources exist */
    ESP_BT_PAN_STATE_INIT_SUBMITTED,     /*!< Profile initialization was submitted */
    ESP_BT_PAN_STATE_PROFILE_READY,      /*!< Profile initialized; role registration is pending */
    ESP_BT_PAN_STATE_ROLE_READY,         /*!< Profile and configured roles are ready */
    ESP_BT_PAN_STATE_DEINIT_SUBMITTED,   /*!< Profile deinitialization was submitted */
    ESP_BT_PAN_STATE_FAULT,              /*!< Lifecycle failed and requires deinitialization; a runtime fault keeps the resources until `esp_bt_pan_deinit()` */
} esp_bt_pan_state_t;

/**
 * @brief  PAN application event
 */
typedef enum {
    ESP_BT_PAN_EVENT_READY = 0,         /*!< Profile and roles are ready */
    ESP_BT_PAN_EVENT_STOPPED,           /*!< Profile, netif, and hub client were released; no event follows */
    ESP_BT_PAN_EVENT_LINK_OPENED,       /*!< A link opened successfully */
    ESP_BT_PAN_EVENT_LINK_CLOSED,       /*!< A link closed */
    ESP_BT_PAN_EVENT_LINK_REJECTED,     /*!< A link was rejected because the link table is full */
    ESP_BT_PAN_EVENT_CONGESTION,        /*!< Link congestion changed */
    ESP_BT_PAN_EVENT_RX_DROPPED,        /*!< An RX packet was dropped before esp-netif delivery */
    ESP_BT_PAN_EVENT_FAULT,             /*!< A lifecycle or worker fault occurred */
    ESP_BT_PAN_EVENT_LINK_OPEN_FAILED,  /*!< A link open attempt failed */
} esp_bt_pan_event_t;

/**
 * @brief  PAN semantic event data
 *
 *         The callback receives a pointer to this structure. The structure and all nested data remain
 *         valid only until the callback returns. `local_role`, `peer_role`, and `remote_bda` apply to
 *         link events (`ESP_BT_PAN_EVENT_LINK_OPENED`, `ESP_BT_PAN_EVENT_LINK_OPEN_FAILED`,
 *         `ESP_BT_PAN_EVENT_LINK_REJECTED`, and `ESP_BT_PAN_EVENT_LINK_CLOSED` with the last active
 *         link metadata).
 */
typedef struct {
    esp_err_t       status;              /*!< Semantic operation result */
    uint16_t        handle;              /*!< Link handle, or `ESP_PAN_INVALID_HANDLE` */
    esp_pan_role_t  local_role;          /*!< Local role for link events (last active on close) */
    esp_pan_role_t  peer_role;           /*!< Peer role for link events (last active on close) */
    esp_bd_addr_t   remote_bda;          /*!< Peer address for link events (last active on close) */
    bool            congested;           /*!< Congestion state for a congestion event */
    uint32_t        dropped_rx_packets;  /*!< Cumulative dropped RX packet count */
} esp_bt_pan_event_data_t;

/**
 * @brief  PAN runtime statistics
 */
typedef struct {
    uint32_t  dropped_rx_packets;      /*!< RX packets dropped because the pool or queue was full */
    uint32_t  dropped_control_events;  /*!< Control events dropped because the queue was full */
    uint32_t  rejected_links;          /*!< Links rejected because the link table was full */
} esp_bt_pan_stats_t;

/**
 * @brief  Generation-checked PAN netif lease
 *
 *         Applications must treat all fields as read-only.
 */
typedef struct {
    uint32_t  generation;  /*!< PAN lifecycle generation */
    uint32_t  token;       /*!< Unique lease token */
} esp_bt_pan_netif_lease_t;

/**
 * @brief  PAN esp-netif configuration
 *
 *         A single PAN role creates a matching network interface automatically (PANU DHCP client,
 *         GN static hub address plus DHCP server, NAP DHCP server). GN and NAP default to
 *         192.168.100.1/24. GN does not forward to an uplink. Set mode to `ESP_BT_PAN_NETIF_NONE`
 *         to disable netif integration.
 */
typedef struct {
    esp_bt_pan_netif_mode_t  mode;          /*!< Network interface mode */
    esp_netif_ip_info_t      ip_info;       /*!< Static IPv4 information for GN or NAP. A custom non-zero IP
                                             *   requires a non-zero netmask (`esp_bt_pan_init()` otherwise fails);
                                             *   a zero `gw` defaults to the IP */
    esp_netif_t             *uplink_netif;  /*!< Optional application-owned NAP uplink. NAP tracks this exact netif.
                                             *   NULL tracks no uplink: `fallback_dns` is the only DNS source and
                                             *   forwarding stays disabled while it is unset. Ignored by PANU and GN.
                                             *   Must outlive `esp_bt_pan_deinit()`. The default netif is never used,
                                             *   because it can be the PAN netif itself */
    esp_ip4_addr_t           fallback_dns;  /*!< Optional DNS used when the uplink has none */
    int                      route_prio;    /*!< Zero selects PANU 60 and GN/NAP 30.
                                             *   Auto default follows IDF route priority.
                                             *   Force it with esp_netif_set_default_netif()
                                             *   during a valid lease, then clear or restore it */
} esp_bt_pan_netif_config_t;

/**
 * @brief  PAN event callback
 *
 *         Runs on the PAN worker task. Not ISR-safe. Must not block. `esp_bt_pan_init()` and
 *         `esp_bt_pan_deinit()` from this callback return `ESP_ERR_INVALID_STATE`. `data` remains
 *         valid only until the callback returns.
 *
 * @param[in]  event     PAN callback event
 * @param[in]  data      Semantic PAN event data
 * @param[in]  user_ctx  User context supplied during initialization
 */
typedef void (*esp_bt_pan_event_cb_t)(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx);

/**
 * @brief  Bluetooth PAN module configuration
 *
 *         Start from `ESP_BT_PAN_CONFIG_DEFAULT()`. The application owns every network interface except
 *         the PAN netif itself. A NAP uplink is supplied through `netif.uplink_netif`: the pointer is
 *         copied at init, so create that netif before `esp_bt_pan_init()`, for example with
 *         `esp_netif_create_default_wifi_sta()`, or look it up with `esp_netif_get_handle_from_ifkey()`
 *         when another module owns it. It may connect before or after init.
 */
typedef struct {
    esp_pan_cfg_t              pan_cfg;            /*!< IDF PAN role and security configuration */
    esp_bt_pan_netif_config_t  netif;              /*!< Network interface configuration */
    esp_bt_pan_event_cb_t      event_cb;           /*!< Optional application event callback */
    void                      *event_user_ctx;     /*!< Application event context */
    uint32_t                   init_timeout_ms;    /*!< Wait for profile and role readiness, in ms */
    uint32_t                   deinit_timeout_ms;  /*!< Wait for profile and resource release, in ms */
} esp_bt_pan_config_t;

#define ESP_BT_PAN_NETIF_CONFIG_DEFAULT()  {  \
    .mode = ESP_BT_PAN_NETIF_AUTO,            \
}

#define ESP_BT_PAN_CONFIG_DEFAULT()  {                       \
    .pan_cfg           = ESP_PAN_DEFAULT_CONFIG(),           \
    .netif             = ESP_BT_PAN_NETIF_CONFIG_DEFAULT(),  \
    .init_timeout_ms   = ESP_BT_PAN_INIT_TIMEOUT_MS,         \
    .deinit_timeout_ms = ESP_BT_PAN_DEINIT_TIMEOUT_MS,       \
}

/**
 * @brief  Initialize Bluetooth PAN
 *
 *         This blocking call returns `ESP_OK` only after `ESP_PAN_INIT_EVT` and a successful
 *         `ESP_PAN_SET_ROLE_EVT`. The worker, bounded queues, and RX pool are created before profile
 *         initialization. After the role is registered, every role submits `ESP_BT_COD_SRVC_NETWORKING`
 *         through `esp_bt_gap_set_cod()` with `ESP_BT_SET_COD_SERVICE_CLASS`. That mode only ORs
 *         service-class bits, so major, minor, and other service bits stay unchanged. The call
 *         returns when the Classic host accepts the command; this stack has no completion event.
 *         GN and NAP then request connectable plus general discoverable scan mode, which is queued
 *         after that command. A failed submission follows the role-ready fault path.
 *         `esp_bt_pan_deinit()` does not clear the Networking bit. PANU peer selection and discovery
 *         are controlled by the application through `esp_bt_hub_classic`.
 *         The application must call `esp_bt_hub_init()` and `esp_bt_hub_start()` on a Bluedroid host
 *         with Classic capability before this function. If readiness exceeds `init_timeout_ms`, the
 *         state becomes `ESP_BT_PAN_STATE_FAULT` and this function returns `ESP_ERR_TIMEOUT`. That
 *         timeout does not cancel an accepted profile. When this function fails after its resources
 *         exist, the worker releases them and reports `ESP_BT_PAN_EVENT_STOPPED` before this function
 *         returns. When it leaves the module in `ESP_BT_PAN_STATE_FAULT`, call
 *         `esp_bt_pan_deinit()` before `esp_bt_hub_stop()` or another `esp_bt_pan_init()`. Any other
 *         failure leaves the state `ESP_BT_PAN_STATE_UNINITIALIZED` and needs no cleanup call. Not ISR-safe.
 *         One PAN module exists per device, because the Bluedroid PAN profile keeps a single control
 *         block and callback slot. This function therefore creates no instance handle, and every
 *         function in this header acts on that module.
 *
 * @param[in]  config  PAN module configuration. The module copies it
 *
 * @return
 *       - ESP_OK                 Profile and configured roles are ready
 *       - ESP_ERR_INVALID_ARG    `config`, a timeout, a role, or the role/netif pair is invalid
 *       - ESP_ERR_INVALID_STATE  Already initialized, deinitializing, hub is not running, or called
 *                                from the PAN worker or BTC callback
 *       - ESP_ERR_NO_MEM         Worker, queue, or network interface allocation failed
 *       - ESP_ERR_TIMEOUT        Readiness exceeded `init_timeout_ms`, or an uplink callback did not
 *                                drain; state is FAULT until deinit
 *       - ESP_ERR_NOT_FOUND      PAN reported no connection during initialization
 *       - ESP_FAIL               Registered roles do not match the requested roles
 *       - Others                 Hub, PAN, esp-netif, Networking service-class, or scan-mode submission failed
 */
esp_err_t esp_bt_pan_init(const esp_bt_pan_config_t *config);

/**
 * @brief  Deinitialize Bluetooth PAN
 *
 *         This blocking call returns `ESP_OK` only after `ESP_PAN_DEINIT_EVT` and release of the
 *         PAN-owned netif, profile client, worker, queues, and RX pool. `ESP_BT_PAN_EVENT_STOPPED`
 *         runs after the profile, netif, and profile client are released while the state remains
 *         `ESP_BT_PAN_STATE_DEINIT_SUBMITTED`. The same worker-side release and `ESP_BT_PAN_EVENT_STOPPED`
 *         apply when no profile release is needed; `deinit_timeout_ms` then bounds the wait for that
 *         resource cleanup. Worker runtime is destroyed after that callback returns
 *         and before this function returns. No PAN event is delivered after
 *         `ESP_BT_PAN_EVENT_STOPPED`; stack stragglers such as a late link close, data indication, or
 *         congestion change are dropped silently. Call this before `esp_bt_hub_stop()` so the Classic
 *         scan-mode vote is cleared while the hub is still running. Also call it after an init
 *         readiness timeout left `ESP_BT_PAN_STATE_FAULT`, and before another `esp_bt_pan_init()`.
 *         The timeout does not release an accepted profile; this call does, including when init
 *         readiness was not reported yet. After a runtime fault (for example a control-queue overflow),
 *         this call releases the kept profile, netif, and links and reports `ESP_BT_PAN_EVENT_STOPPED`
 *         while the state remains `ESP_BT_PAN_STATE_DEINIT_SUBMITTED`. This call does not clear the
 *         Networking service-class bit.
 *         The application remains responsible for stopping and deinitializing the hub. Not ISR-safe.
 *
 * @return
 *       - ESP_OK                 Profile, netif, and worker runtime are released
 *       - ESP_ERR_INVALID_STATE  Uninitialized, still initializing, already deinitializing, a lease or
 *                                operation is held, or called from the PAN worker or BTC callback
 *       - ESP_ERR_TIMEOUT        Deinitialization exceeded `deinit_timeout_ms`
 *       - Others                 PAN stack or owned-resource cleanup failed
 */
esp_err_t esp_bt_pan_deinit(void);

/**
 * @brief  Connect to a PAN peer
 *
 *         `local_role` is the initiator and `peer_role` is the acceptor. `local_role` must be a role
 *         registered by `esp_bt_pan_init()`. The supported pairs are PANU to PANU, PANU to GN, PANU to
 *         NAP, GN to PANU, and NAP to PANU. Any other pair returns `ESP_ERR_INVALID_ARG` before the
 *         stack is called. The PAN stack accepts only one connection that uses the local PANU role.
 *         This call returns after the request is submitted. Link completion is reported later by
 *         `ESP_BT_PAN_EVENT_LINK_OPENED` on success, `ESP_BT_PAN_EVENT_LINK_OPEN_FAILED` on open
 *         failure, or `ESP_BT_PAN_EVENT_LINK_REJECTED` when capacity is full. Not ISR-safe. May
 *         block in the PAN stack.
 *
 * @param[in]  remote_bda  Peer Bluetooth address
 * @param[in]  local_role  Local initiator role for this connection
 * @param[in]  peer_role   Peer acceptor role for this connection
 *
 * @return
 *       - ESP_OK                 Connect request was submitted
 *       - ESP_ERR_INVALID_ARG    `remote_bda` is NULL, a role is invalid, the local role is not
 *                                registered, or the initiator and acceptor pair is unsupported
 *       - ESP_ERR_INVALID_STATE  Module is not `ESP_BT_PAN_STATE_ROLE_READY`
 *       - Others                 PAN stack rejected the request
 */
esp_err_t esp_bt_pan_connect(const esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role);

/**
 * @brief  Disconnect a PAN link
 *
 *         Not ISR-safe. May block in the PAN stack.
 *
 * @param[in]  handle  PAN connection handle
 *
 * @return
 *       - ESP_OK                 Disconnect request was submitted
 *       - ESP_ERR_INVALID_ARG    `handle` is `ESP_PAN_INVALID_HANDLE`
 *       - ESP_ERR_INVALID_STATE  Module is not `ESP_BT_PAN_STATE_ROLE_READY`
 *       - Others                 PAN stack rejected the request
 */
esp_err_t esp_bt_pan_disconnect(uint16_t handle);

/**
 * @brief  Get the current PAN lifecycle state
 *
 *         Not ISR-safe. Blocks only on the PAN lock.
 *
 * @param[out]  out_state  Current lifecycle state. Unchanged on failure
 *
 * @return
 *       - ESP_OK               `out_state` receives the current state
 *       - ESP_ERR_INVALID_ARG  `out_state` is NULL
 */
esp_err_t esp_bt_pan_get_state(esp_bt_pan_state_t *out_state);

/**
 * @brief  Acquire a lease on the PAN network interface
 *
 *         Deinitialization is rejected while any lease is held. Release the lease with
 *         `esp_bt_pan_netif_lease_release()`. Not ISR-safe. Blocks only on the PAN lock.
 *
 * @param[out]  lease  Receives the lease
 *
 * @return
 *       - ESP_OK                 Lease is held
 *       - ESP_ERR_INVALID_ARG    `lease` is NULL
 *       - ESP_ERR_INVALID_STATE  PAN is not `ESP_BT_PAN_STATE_ROLE_READY`, or no netif exists
 *       - ESP_ERR_NO_MEM         All lease slots are in use
 */
esp_err_t esp_bt_pan_netif_lease_acquire(esp_bt_pan_netif_lease_t *lease);

/**
 * @brief  Resolve a PAN netif lease
 *
 *         The returned pointer is valid only while this lease remains held, and the module keeps
 *         ownership of that interface: do not destroy it or change its IPv4 information, DHCP
 *         server, or NAPT. Not ISR-safe. Blocks only on the PAN lock.
 *
 * @param[in]   lease      Lease returned by `esp_bt_pan_netif_lease_acquire()`
 * @param[out]  out_netif  Receives the leased netif
 *
 * @return
 *       - ESP_OK                 `out_netif` receives the leased netif
 *       - ESP_ERR_INVALID_ARG    `lease` or `out_netif` is NULL
 *       - ESP_ERR_INVALID_STATE  Lease is stale, no longer held, or the netif is gone
 */
esp_err_t esp_bt_pan_netif_lease_get(const esp_bt_pan_netif_lease_t *lease, esp_netif_t **out_netif);

/**
 * @brief  Release a PAN netif lease
 *
 *         On success `lease` is cleared and must not be reused. Not ISR-safe. Blocks only on the
 *         PAN lock.
 *
 * @param[in,out]  lease  Lease to release
 *
 * @return
 *       - ESP_OK                 Lease was released
 *       - ESP_ERR_INVALID_ARG    `lease` is NULL
 *       - ESP_ERR_INVALID_STATE  Lease is stale or no longer held
 */
esp_err_t esp_bt_pan_netif_lease_release(esp_bt_pan_netif_lease_t *lease);

/**
 * @brief  Copy PAN runtime statistics
 *
 *         Not ISR-safe. Blocks only on the PAN lock.
 *
 * @param[out]  stats  Destination statistics
 *
 * @return
 *       - ESP_OK               Statistics were copied
 *       - ESP_ERR_INVALID_ARG  `stats` is NULL
 */
esp_err_t esp_bt_pan_get_stats(esp_bt_pan_stats_t *stats);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
