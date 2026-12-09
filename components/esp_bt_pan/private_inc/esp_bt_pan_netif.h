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

#include "esp_bt_pan.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_BT_PAN_ETH_HEADER_LEN   (14)
#define ESP_BT_PAN_ETH_TYPE_OFFSET  (12)

/**
 * @brief  Release one borrowed RX frame
 *
 *         May run after `esp_bt_pan_netif_deinit()` while release routing stays armed.
 *         `esp_bt_pan_netif_disarm_rx_release()` stops further calls.
 *
 * @param[in]  buffer  Frame previously delivered to esp-netif
 * @param[in]  ctx     Context registered with `esp_bt_pan_netif_init()`
 */
typedef void (*esp_bt_pan_rx_release_cb_t)(void *buffer, void *ctx);

/**
 * @brief  Report whether the NAP uplink has an IPv4 address
 *
 * @param[in]  available  True when the uplink address is present
 * @param[in]  ctx        Context registered with `esp_bt_pan_netif_init()`
 */
typedef void (*esp_bt_pan_uplink_event_cb_t)(bool available, void *ctx);

/**
 * @brief  Create the PAN esp-netif and attach the driver
 *
 * @param[in]  config            Netif configuration copied by the driver
 * @param[in]  bda               Local Bluetooth address used as the interface MAC
 * @param[in]  release_cb        Called when esp-netif releases an RX buffer
 * @param[in]  release_ctx       Context passed to `release_cb`
 * @param[in]  uplink_event_cb   Called when a NAP uplink gains or loses IPv4
 * @param[in]  uplink_event_ctx  Context passed to `uplink_event_cb`
 *
 * @return
 *       - ESP_OK               Netif is attached
 *       - ESP_ERR_INVALID_ARG  `config` or `bda` is NULL, mode is none, or a netif already exists
 *       - ESP_ERR_NO_MEM       Glue or esp-netif allocation failed
 *       - Others               Attach or uplink registration failed
 */
esp_err_t esp_bt_pan_netif_init(const esp_bt_pan_netif_config_t *config, const uint8_t *bda,
                                esp_bt_pan_rx_release_cb_t release_cb, void *release_ctx,
                                esp_bt_pan_uplink_event_cb_t uplink_event_cb, void *uplink_event_ctx);

/**
 * @brief  Destroy the PAN esp-netif
 *
 *         Returns `ESP_OK` when no netif exists. A held uplink callback or DHCP/NAPT cleanup
 *         failure leaves the netif in place. Successful destruction keeps RX release routing so a
 *         pbuf retained past `esp_netif_destroy()` can still return its borrowed frame.
 *
 * @return
 *       - ESP_OK  Netif is released, or none existed
 *       - Others  Uplink, DHCP, or NAPT cleanup is still pending
 */
esp_err_t esp_bt_pan_netif_deinit(void);

/**
 * @brief  Disarm RX release routing
 *
 *         Clears the callback and context registered by `esp_bt_pan_netif_init()`.
 *         `esp_bt_pan_netif_deinit()` leaves that routing in place for pbufs retained past netif
 *         destruction. Disarm is valid only after every borrowed RX frame has been released. A
 *         free that already copied the callback still runs; later frees find no callback. Init
 *         failure that cannot have delivered a frame disarms as well.
 *
 * @note  Not ISR-safe. Registration, disarm, and release lookup share one lock. The release
 *         callback runs outside that lock. Safe to call when no callback is registered.
 */
void esp_bt_pan_netif_disarm_rx_release(void);

/**
 * @brief  Record an open PAN link and bring the netif up
 *
 * @param[in]  handle    PAN connection handle
 * @param[in]  peer_bda  Peer Bluetooth address
 *
 * @return
 *       - true   Link was recorded
 *       - false  Glue is missing, `peer_bda` is NULL, or the link table is full
 */
bool esp_bt_pan_netif_on_open(uint16_t handle, const uint8_t *peer_bda);

/**
 * @brief  Remove a PAN link and stop the netif when the last link closes
 *
 * @param[in]  handle  PAN connection handle
 */
void esp_bt_pan_netif_on_close(uint16_t handle);

/**
 * @brief  Update congestion for one recorded link
 *
 * @param[in]  handle     PAN connection handle
 * @param[in]  congested  True when the link cannot accept more data
 */
void esp_bt_pan_netif_on_congestion(uint16_t handle, bool congested);

/**
 * @brief  Deliver one Ethernet frame to esp-netif
 *
 * @param[in]  handle     PAN connection handle
 * @param[in]  frame      Ethernet frame. `ESP_ERR_INVALID_ARG` leaves it rejected and owned by
 *                        the caller; every other result moves ownership to esp-netif, which
 *                        returns the frame asynchronously through the release callback
 * @param[in]  frame_len  Frame length in bytes
 *
 * @return
 *       - ESP_OK               Frame entered esp-netif and returns through the release callback
 *                              once the stack consumed it
 *       - ESP_ERR_INVALID_ARG  Netif is missing, `frame` is NULL, or `frame_len` is too short.
 *                              esp-netif never took the frame, so the caller keeps ownership
 *                              and must release it
 *       - Others  `esp_netif_receive()` failed. The frame already entered
 *                 esp-netif and was, or is about to be, returned through the
 *                              release callback; the caller must not release or touch it
 */
esp_err_t esp_bt_pan_netif_receive_frame(uint16_t handle, uint8_t *frame, size_t frame_len);

/**
 * @brief  Return the PAN esp-netif
 *
 * @return
 *       - PAN  netif, or NULL when none exists
 */
esp_netif_t *esp_bt_pan_netif_get(void);

/**
 * @brief  Refresh NAP forwarding after an uplink address change
 *
 *         A lost uplink disables NAPT only. DHCP DNS, the DNS offer, and current leases stay.
 *         A gained uplink updates the DHCP DNS offer in place without restarting the DHCP server,
 *         then enables NAPT.
 *
 * @param[in]  available  True when the uplink has an IPv4 address
 *
 * @return
 *       - ESP_OK                 Forwarding matches the uplink, or this mode does not forward
 *       - ESP_ERR_INVALID_STATE  Netif glue does not exist
 *       - ESP_ERR_NOT_FOUND      No uplink, fallback, or earlier DNS is available
 *       - ESP_ERR_NOT_SUPPORTED  IPv4 NAPT is disabled
 *       - Others                 DNS, DHCP, or NAPT update failed
 */
esp_err_t esp_bt_pan_netif_on_uplink_changed(bool available);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
