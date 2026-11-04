/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "dhcpserver/dhcpserver.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_types.h"
#include "esp_pan_api.h"

#include "esp_bt_pan_netif.h"

#define ETH_MULTICAST_BIT    (0x01)
#define PAN_PANU_ROUTE_PRIO  (60)
#define PAN_HUB_ROUTE_PRIO   (30)
#define PAN_DEFAULT_IPV4     ESP_IP4TOADDR(192, 168, 100, 1)
#define PAN_DEFAULT_NETMASK  ESP_IP4TOADDR(255, 255, 255, 0)

/**
 * @brief  One open PAN link known to the network driver
 */
typedef struct {
    uint16_t  handle;                     /*!< PAN connection handle */
    uint8_t   peer_mac[ESP_BD_ADDR_LEN];  /*!< Peer Ethernet address */
    bool      congested;                  /*!< True when the link cannot accept data */
} pan_link_t;

/**
 * @brief  esp-netif driver glue for one PAN network interface
 */
typedef struct {
    esp_netif_driver_base_t  base;                         /*!< Driver base for esp-netif */
    pan_link_t               links[ESP_BT_PAN_MAX_LINKS];  /*!< Open PAN links */
    uint8_t                  link_count;                   /*!< Number of open links */
    uint8_t                  mac[ESP_BD_ADDR_LEN];         /*!< Interface MAC address */
    esp_bt_pan_netif_mode_t  mode;                         /*!< Selected netif mode */
    esp_netif_t             *uplink_netif;                 /*!< Application-owned NAP uplink */
    esp_ip4_addr_t           fallback_dns;                 /*!< DNS used when the uplink has none */
    esp_ip4_addr_t           offered_dns;                  /*!< DNS address committed to PAN DHCP */
    portMUX_TYPE             lock;                         /*!< Protects the link table */
    bool                     netif_up;                     /*!< True after start and connected actions */
    bool                     dhcps_running;                /*!< True while the DHCP server is started */
    bool                     forwarding_ready;             /*!< True while NAP NAPT is enabled */
    bool                     dhcp_dns_offer_set;           /*!< True after that DHCP DNS offer is committed */
} pan_netif_glue_t;

/**
 * @brief  One IP event that updates NAP uplink availability
 */
typedef struct {
    int32_t  event_id;    /*!< `IP_EVENT` identifier to register */
    bool     available;   /*!< True when this event means the uplink has an address */
    bool     registered;  /*!< True while the handler is registered */
} pan_uplink_event_registration_t;

static const char *TAG = "BT_PAN_NETIF";
static esp_netif_t *s_netif;
static pan_netif_glue_t *s_glue;
static esp_bt_pan_rx_release_cb_t s_rx_release_cb;
static void *s_rx_release_ctx;
static esp_bt_pan_uplink_event_cb_t s_uplink_event_cb;
static void *s_uplink_event_ctx;
static portMUX_TYPE s_event_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_uplink_callbacks_in_flight;

static pan_uplink_event_registration_t s_uplink_ip_events[] = {
    {IP_EVENT_STA_GOT_IP, true, false},
    {IP_EVENT_ETH_GOT_IP, true, false},
    {IP_EVENT_PPP_GOT_IP, true, false},
    {IP_EVENT_STA_LOST_IP, false, false},
    {IP_EVENT_ETH_LOST_IP, false, false},
    {IP_EVENT_PPP_LOST_IP, false, false},
};

static void uplink_ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
    esp_bt_pan_uplink_event_cb_t callback = NULL;
    void *callback_ctx = NULL;
    bool available = false;

    portENTER_CRITICAL(&s_event_lock);
    if (s_glue != NULL && event != NULL && event->esp_netif == s_glue->uplink_netif) {
        callback = s_uplink_event_cb;
        callback_ctx = s_uplink_event_ctx;
        for (size_t i = 0; i < sizeof(s_uplink_ip_events) / sizeof(s_uplink_ip_events[0]); i++) {
            if (s_uplink_ip_events[i].event_id == event_id) {
                available = s_uplink_ip_events[i].available;
                break;
            }
        }
        if (callback != NULL) {
            s_uplink_callbacks_in_flight++;
        }
    }
    portEXIT_CRITICAL(&s_event_lock);
    if (callback != NULL) {
        callback(available, callback_ctx);
        portENTER_CRITICAL(&s_event_lock);
        s_uplink_callbacks_in_flight--;
        portEXIT_CRITICAL(&s_event_lock);
    }
}

static esp_err_t wait_for_uplink_callbacks(void)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(ESP_BT_PAN_UPLINK_CALLBACK_DRAIN_TIMEOUT_MS);
    for (;;) {
        portENTER_CRITICAL(&s_event_lock);
        bool callbacks_drained = s_uplink_callbacks_in_flight == 0;
        portEXIT_CRITICAL(&s_event_lock);
        if (callbacks_drained) {
            return ESP_OK;
        }
        if (xTaskGetTickCount() - start >= timeout) {
            ESP_LOGW(TAG, "Deinitialize deferred: uplink callbacks did not drain after %u ms",
                     ESP_BT_PAN_UPLINK_CALLBACK_DRAIN_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

static esp_err_t unregister_uplink_events(void)
{
    esp_err_t result = ESP_OK;
    /* Unregistering blocks until a running callback returns, so bound that wait first. */
    result = wait_for_uplink_callbacks();
    if (result != ESP_OK) {
        return result;
    }
    for (size_t i = 0; i < sizeof(s_uplink_ip_events) / sizeof(s_uplink_ip_events[0]); i++) {
        if (!s_uplink_ip_events[i].registered) {
            continue;
        }
        esp_err_t ret = esp_event_handler_unregister(IP_EVENT, s_uplink_ip_events[i].event_id,
                                                     uplink_ip_event_handler);
        if (ret == ESP_OK || ret == ESP_ERR_NOT_FOUND) {
            s_uplink_ip_events[i].registered = false;
        } else if (result == ESP_OK) {
            result = ret;
        }
    }
    if (result == ESP_OK) {
        portENTER_CRITICAL(&s_event_lock);
        s_uplink_event_cb = NULL;
        s_uplink_event_ctx = NULL;
        portEXIT_CRITICAL(&s_event_lock);
        result = wait_for_uplink_callbacks();
    }
    return result;
}

static bool uplink_events_registered(void)
{
    for (size_t i = 0; i < sizeof(s_uplink_ip_events) / sizeof(s_uplink_ip_events[0]); i++) {
        if (s_uplink_ip_events[i].registered) {
            return true;
        }
    }
    return false;
}

static bool uplink_events_pending(void)
{
    portENTER_CRITICAL(&s_event_lock);
    bool in_flight = s_uplink_callbacks_in_flight != 0;
    portEXIT_CRITICAL(&s_event_lock);
    return in_flight || uplink_events_registered();
}

static esp_err_t register_uplink_events(pan_netif_glue_t *glue)
{
    if (glue->mode != ESP_BT_PAN_NETIF_NAP || glue->uplink_netif == NULL) {
        return ESP_OK;
    }
    for (size_t i = 0; i < sizeof(s_uplink_ip_events) / sizeof(s_uplink_ip_events[0]); i++) {
        esp_err_t ret = esp_event_handler_register(IP_EVENT, s_uplink_ip_events[i].event_id,
                                                   uplink_ip_event_handler, NULL);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Register uplink event %" PRIi32 " failed: %s",
                     s_uplink_ip_events[i].event_id, esp_err_to_name(ret));
            esp_err_t cleanup_ret = unregister_uplink_events();
            return cleanup_ret == ESP_OK ? ret : cleanup_ret;
        }
        s_uplink_ip_events[i].registered = true;
    }
    return ESP_OK;
}

static void copy_links(pan_netif_glue_t *glue, pan_link_t *links, uint8_t *link_count)
{
    portENTER_CRITICAL(&glue->lock);
    *link_count = glue->link_count;
    memcpy(links, glue->links, glue->link_count * sizeof(links[0]));
    portEXIT_CRITICAL(&glue->lock);
}

static uint16_t find_link(const pan_link_t *links, uint8_t link_count, const uint8_t *mac)
{
    for (uint8_t i = 0; i < link_count; i++) {
        if (memcmp(links[i].peer_mac, mac, ESP_BD_ADDR_LEN) == 0) {
            return links[i].handle;
        }
    }
    return ESP_PAN_INVALID_HANDLE;
}

static bool link_is_congested(const pan_link_t *links, uint8_t link_count, uint16_t handle)
{
    for (uint8_t i = 0; i < link_count; i++) {
        if (links[i].handle == handle) {
            return links[i].congested;
        }
    }
    return true;
}

static esp_err_t send_frame(uint16_t handle, uint8_t *frame, size_t len)
{
    uint16_t protocol = ((uint16_t)frame[ESP_BT_PAN_ETH_TYPE_OFFSET] << 8) | frame[ESP_BT_PAN_ETH_TYPE_OFFSET + 1];
    uint16_t payload_len = (uint16_t)(len - ESP_BT_PAN_ETH_HEADER_LEN);
    return esp_pan_write(handle, frame, frame + ESP_BD_ADDR_LEN, protocol, payload_len,
                         frame + ESP_BT_PAN_ETH_HEADER_LEN, false);
}

static esp_err_t pan_transmit(void *handle, void *data, size_t len)
{
    pan_netif_glue_t *glue = (pan_netif_glue_t *)handle;
    pan_link_t links[ESP_BT_PAN_MAX_LINKS];
    uint8_t link_count;

    if (glue == NULL || data == NULL || len < ESP_BT_PAN_ETH_HEADER_LEN ||
        len - ESP_BT_PAN_ETH_HEADER_LEN > ESP_PAN_MAX_WRITE_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    copy_links(glue, links, &link_count);
    if (link_count == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t *frame = (uint8_t *)data;
    if ((frame[0] & ETH_MULTICAST_BIT) != 0) {
        for (uint8_t i = 0; i < link_count; i++) {
            if (links[i].congested) {
                continue;
            }
            /* PAN_WriteBuf floods every connected link; one call is one transmission per peer. */
            if (send_frame(links[i].handle, frame, len) != ESP_OK) {
                return ESP_ERR_NO_MEM;
            }
            return ESP_OK;
        }
        return ESP_ERR_NO_MEM;
    }

    uint16_t out_handle = find_link(links, link_count, frame);
    if (out_handle == ESP_PAN_INVALID_HANDLE && link_count == 1) {
        out_handle = links[0].handle;
    }
    if (out_handle == ESP_PAN_INVALID_HANDLE) {
        ESP_LOGW(TAG, "Transmit: no PAN link for destination MAC");
        return ESP_ERR_NOT_FOUND;
    }
    if (link_is_congested(links, link_count, out_handle)) {
        return ESP_ERR_NO_MEM;
    }
    return send_frame(out_handle, frame, len);
}

static void pan_free_rx_buffer(void *handle, void *buffer)
{
    esp_bt_pan_rx_release_cb_t callback;
    void *callback_ctx;

    (void)handle;
    portENTER_CRITICAL(&s_event_lock);
    callback = s_rx_release_cb;
    callback_ctx = s_rx_release_ctx;
    portEXIT_CRITICAL(&s_event_lock);
    if (callback != NULL) {
        callback(buffer, callback_ctx);
    }
}

static esp_err_t pan_post_attach(esp_netif_t *netif, void *args)
{
    pan_netif_glue_t *glue = (pan_netif_glue_t *)args;
    esp_netif_driver_ifconfig_t driver_cfg = {
        .handle = glue,
        .transmit = pan_transmit,
        .driver_free_rx_buffer = pan_free_rx_buffer,
    };

    glue->base.netif = netif;
    esp_err_t ret = esp_netif_set_driver_config(netif, &driver_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Attach failed: set driver config returned %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_netif_set_mac(netif, glue->mac);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Attach failed: set MAC returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static bool add_link(pan_netif_glue_t *glue, uint16_t handle, const uint8_t *peer_bda)
{
    bool added = false;
    portENTER_CRITICAL(&glue->lock);
    for (uint8_t i = 0; i < glue->link_count; i++) {
        if (glue->links[i].handle == handle) {
            portEXIT_CRITICAL(&glue->lock);
            return true;
        }
    }
    if (glue->link_count < ESP_BT_PAN_MAX_LINKS) {
        pan_link_t *link = &glue->links[glue->link_count++];
        *link = (pan_link_t) {
            .handle = handle,
            .congested = false,
        };
        memcpy(link->peer_mac, peer_bda, ESP_BD_ADDR_LEN);
        added = true;
    }
    portEXIT_CRITICAL(&glue->lock);
    return added;
}

static void remove_link(pan_netif_glue_t *glue, uint16_t handle)
{
    portENTER_CRITICAL(&glue->lock);
    for (uint8_t i = 0; i < glue->link_count; i++) {
        if (glue->links[i].handle == handle) {
            glue->link_count--;
            glue->links[i] = glue->links[glue->link_count];
            break;
        }
    }
    portEXIT_CRITICAL(&glue->lock);
}

static uint8_t get_link_count(pan_netif_glue_t *glue)
{
    uint8_t link_count;
    portENTER_CRITICAL(&glue->lock);
    link_count = glue->link_count;
    portEXIT_CRITICAL(&glue->lock);
    return link_count;
}

static bool nap_dhcp_dns_matches(const pan_netif_glue_t *glue, uint32_t dns_addr)
{
    return glue->dhcp_dns_offer_set && glue->offered_dns.addr == dns_addr;
}

static esp_err_t select_nap_dns(const pan_netif_glue_t *glue, esp_netif_dns_info_t *dns)
{
    *dns = (esp_netif_dns_info_t) {0};
    if (glue->uplink_netif != NULL &&
        esp_netif_get_dns_info(glue->uplink_netif, ESP_NETIF_DNS_MAIN, dns) == ESP_OK &&
        dns->ip.type == ESP_IPADDR_TYPE_V4 && dns->ip.u_addr.ip4.addr != 0) {
        dns->ip.type = ESP_IPADDR_TYPE_V4;
        return ESP_OK;
    }
    if (glue->fallback_dns.addr != 0) {
        dns->ip.type = ESP_IPADDR_TYPE_V4;
        dns->ip.u_addr.ip4.addr = glue->fallback_dns.addr;
        return ESP_OK;
    }
    if (glue->dhcp_dns_offer_set && glue->offered_dns.addr != 0) {
        dns->ip.type = ESP_IPADDR_TYPE_V4;
        dns->ip.u_addr.ip4.addr = glue->offered_dns.addr;
        return ESP_OK;
    }
    ESP_LOGW(TAG, "NAP forwarding deferred: uplink DNS is unavailable");
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t configure_nap_dhcp_dns(pan_netif_glue_t *glue, const esp_netif_dns_info_t *dns)
{
    esp_netif_dns_info_t dns_copy = *dns;
    esp_err_t ret = esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns_copy);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Set NAP DHCP DNS failed: set DNS returned %s", esp_err_to_name(ret));
        return ret;
    }

    glue->offered_dns.addr = dns->ip.u_addr.ip4.addr;
    glue->dhcp_dns_offer_set = true;
    return ESP_OK;
}

static esp_err_t enable_nap_napt(pan_netif_glue_t *glue)
{
#if CONFIG_LWIP_IPV4_NAPT
    esp_err_t ret = esp_netif_napt_enable(s_netif);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Enable NAP NAPT failed: %s", esp_err_to_name(ret));
        return ret;
    }
    glue->forwarding_ready = true;
    return ESP_OK;
#else
    ESP_LOGW(TAG, "Enable NAP NAPT failed: CONFIG_LWIP_IPV4_NAPT is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_LWIP_IPV4_NAPT */
}

static esp_err_t disable_nap_napt(pan_netif_glue_t *glue)
{
#if CONFIG_LWIP_IPV4_NAPT
    if (!glue->forwarding_ready) {
        return ESP_OK;
    }
    esp_err_t ret = esp_netif_napt_disable(s_netif);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Disable NAP NAPT failed: %s", esp_err_to_name(ret));
        return ret;
    }
    glue->forwarding_ready = false;
    return ESP_OK;
#else
    glue->forwarding_ready = false;
    return ESP_OK;
#endif  /* CONFIG_LWIP_IPV4_NAPT */
}

static esp_err_t apply_nap_forwarding(pan_netif_glue_t *glue)
{
    esp_netif_dns_info_t dns = {0};
    esp_err_t ret = select_nap_dns(glue, &dns);
    if (ret != ESP_OK) {
        return ret;  /* select_nap_dns already logged */
    }
    if (!nap_dhcp_dns_matches(glue, dns.ip.u_addr.ip4.addr)) {
        ret = configure_nap_dhcp_dns(glue, &dns);
        if (ret != ESP_OK) {
            return ret;  /* configure_nap_dhcp_dns already logged */
        }
    }
    return enable_nap_napt(glue);
}

static void release_failed_init(pan_netif_glue_t *glue)
{
    esp_netif_destroy(s_netif);
    s_netif = NULL;
    esp_bt_pan_netif_disarm_rx_release();
    portENTER_CRITICAL(&s_event_lock);
    s_glue = NULL;
    s_uplink_event_cb = NULL;
    s_uplink_event_ctx = NULL;
    portEXIT_CRITICAL(&s_event_lock);
    free(glue);
}

esp_err_t esp_bt_pan_netif_init(const esp_bt_pan_netif_config_t *config, const uint8_t *bda,
                                esp_bt_pan_rx_release_cb_t release_cb, void *release_ctx,
                                esp_bt_pan_uplink_event_cb_t uplink_event_cb, void *uplink_event_ctx)
{
    if (config == NULL || bda == NULL || config->mode == ESP_BT_PAN_NETIF_NONE || s_netif != NULL) {
        ESP_LOGE(TAG, "Initialize failed: invalid config, address, mode, or state");
        return ESP_ERR_INVALID_ARG;
    }

    pan_netif_glue_t *glue = calloc(1, sizeof(pan_netif_glue_t));
    if (glue == NULL) {
        ESP_LOGE(TAG, "Initialize failed: no memory for network glue");
        return ESP_ERR_NO_MEM;
    }
    glue->base.post_attach = pan_post_attach;
    glue->mode = config->mode;
    glue->uplink_netif = config->uplink_netif;
    glue->fallback_dns = config->fallback_dns;
    portENTER_CRITICAL(&s_event_lock);
    s_rx_release_cb = release_cb;
    s_rx_release_ctx = release_ctx;
    s_uplink_event_cb = uplink_event_cb;
    s_uplink_event_ctx = uplink_event_ctx;
    portEXIT_CRITICAL(&s_event_lock);
    glue->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    memcpy(glue->mac, bda, ESP_BD_ADDR_LEN);

    esp_netif_ip_info_t ip_info = config->ip_info;

    esp_netif_inherent_config_t base_cfg = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base_cfg.if_key = "BT_PAN";
    base_cfg.if_desc = "bt_pan";
    base_cfg.route_prio = config->route_prio;
    if (base_cfg.route_prio == 0) {
        base_cfg.route_prio = config->mode == ESP_BT_PAN_NETIF_PANU ? PAN_PANU_ROUTE_PRIO : PAN_HUB_ROUTE_PRIO;
    }
    const esp_netif_flags_t dhcp_role_mask = (esp_netif_flags_t)(ESP_NETIF_DHCP_CLIENT | ESP_NETIF_DHCP_SERVER);
    esp_netif_flags_t flags = (esp_netif_flags_t)(base_cfg.flags & ~dhcp_role_mask);
    if (config->mode == ESP_BT_PAN_NETIF_PANU) {
        base_cfg.flags = (esp_netif_flags_t)(flags | ESP_NETIF_DHCP_CLIENT);
    } else {
        base_cfg.flags = (esp_netif_flags_t)(flags | ESP_NETIF_DHCP_SERVER);
        if (ip_info.ip.addr == 0) {
            ip_info.ip.addr = PAN_DEFAULT_IPV4;
            ip_info.netmask.addr = PAN_DEFAULT_NETMASK;
        }
        if (ip_info.gw.addr == 0) {
            ip_info.gw.addr = ip_info.ip.addr;
        }
        base_cfg.ip_info = &ip_info;
    }

    esp_netif_config_t netif_cfg = {
        .base = &base_cfg,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    s_netif = esp_netif_new(&netif_cfg);
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "Initialize failed: esp-netif allocation failed");
        esp_bt_pan_netif_disarm_rx_release();
        portENTER_CRITICAL(&s_event_lock);
        s_uplink_event_cb = NULL;
        s_uplink_event_ctx = NULL;
        portEXIT_CRITICAL(&s_event_lock);
        free(glue);
        return ESP_ERR_NO_MEM;
    }
    portENTER_CRITICAL(&s_event_lock);
    s_glue = glue;
    portEXIT_CRITICAL(&s_event_lock);

    esp_err_t ret = esp_netif_attach(s_netif, glue);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Initialize failed: attach returned %s", esp_err_to_name(ret));
        release_failed_init(glue);
        return ret;
    }
    if (config->mode != ESP_BT_PAN_NETIF_PANU) {
        dhcps_offer_t dns_offer = OFFER_DNS;
        ret = esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &dns_offer,
                                     sizeof(dns_offer));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Initialize failed: DHCP DNS offer returned %s", esp_err_to_name(ret));
            release_failed_init(glue);
            return ret;
        }
        glue->dhcp_dns_offer_set = true;
    }
    ret = register_uplink_events(glue);
    if (ret != ESP_OK) {
        if (uplink_events_pending()) {
            ESP_LOGW(TAG, "Initialize kept the netif: an uplink straggler is still draining");
            return ret;
        }
        esp_netif_destroy(s_netif);
        s_netif = NULL;
        esp_bt_pan_netif_disarm_rx_release();
        portENTER_CRITICAL(&s_event_lock);
        s_glue = NULL;
        s_uplink_event_cb = NULL;
        s_uplink_event_ctx = NULL;
        portEXIT_CRITICAL(&s_event_lock);
        free(glue);
        return ret;
    }
    return ESP_OK;
}

void esp_bt_pan_netif_disarm_rx_release(void)
{
    portENTER_CRITICAL(&s_event_lock);
    s_rx_release_cb = NULL;
    s_rx_release_ctx = NULL;
    portEXIT_CRITICAL(&s_event_lock);
}

esp_err_t esp_bt_pan_netif_deinit(void)
{
    if (s_netif == NULL || s_glue == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = unregister_uplink_events();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Deinitialize deferred: unregister uplink events returned %s", esp_err_to_name(ret));
        return ret;
    }

    if (s_glue->dhcps_running) {
        ret = esp_netif_dhcps_stop(s_netif);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Deinitialize deferred: stop DHCP server returned %s", esp_err_to_name(ret));
            return ret;
        }
        s_glue->dhcps_running = false;
    }
    ret = disable_nap_napt(s_glue);
    if (ret != ESP_OK) {
        return ret;  /* disable_nap_napt already logged */
    }
    if (s_glue->netif_up) {
        esp_netif_action_disconnected(s_netif, 0, 0, 0);
        esp_netif_action_stop(s_netif, 0, 0, 0);
    }
    esp_netif_destroy(s_netif);
    pan_netif_glue_t *glue = s_glue;
    s_netif = NULL;
    portENTER_CRITICAL(&s_event_lock);
    s_glue = NULL;
    portEXIT_CRITICAL(&s_event_lock);
    free(glue);
    return ESP_OK;
}

bool esp_bt_pan_netif_on_open(uint16_t handle, const uint8_t *peer_bda)
{
    if (s_glue == NULL || peer_bda == NULL) {
        ESP_LOGE(TAG, "Open link failed: netif is not initialized or peer address is NULL");
        return false;
    }
    if (!add_link(s_glue, handle, peer_bda)) {
        ESP_LOGW(TAG, "Open link rejected: link table capacity is %u", ESP_BT_PAN_MAX_LINKS);
        return false;
    }
    if (!s_glue->netif_up) {
        esp_netif_action_start(s_netif, 0, 0, 0);
        esp_netif_action_connected(s_netif, 0, 0, 0);
        s_glue->netif_up = true;
    }
    if (s_glue->mode == ESP_BT_PAN_NETIF_NAP && !s_glue->forwarding_ready) {
        esp_err_t fwd_ret = apply_nap_forwarding(s_glue);
        if (fwd_ret != ESP_OK && fwd_ret != ESP_ERR_NOT_FOUND) {
            /* apply_nap_forwarding already logged */
        }
    }
    if ((s_glue->mode == ESP_BT_PAN_NETIF_NAP || s_glue->mode == ESP_BT_PAN_NETIF_GN) && !s_glue->dhcps_running) {
        esp_err_t ret = esp_netif_dhcps_start(s_netif);
        if (ret == ESP_OK || ret == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            s_glue->dhcps_running = true;
        } else {
            ESP_LOGW(TAG, "Start DHCP server failed: %s", esp_err_to_name(ret));
        }
    }
    return true;
}

void esp_bt_pan_netif_on_close(uint16_t handle)
{
    if (s_glue == NULL) {
        return;
    }
    remove_link(s_glue, handle);
    if (get_link_count(s_glue) != 0) {
        return;
    }
    bool cleanup_failed = false;
    if (s_glue->dhcps_running) {
        esp_err_t ret = esp_netif_dhcps_stop(s_netif);
        if (ret == ESP_OK) {
            s_glue->dhcps_running = false;
        } else {
            cleanup_failed = true;
            ESP_LOGW(TAG, "Close link: stop DHCP server returned %s", esp_err_to_name(ret));
        }
    }
    esp_err_t napt_ret = disable_nap_napt(s_glue);
    if (napt_ret != ESP_OK) {
        cleanup_failed = true;
    }
    if (!cleanup_failed && s_glue->netif_up) {
        esp_netif_action_disconnected(s_netif, 0, 0, 0);
        esp_netif_action_stop(s_netif, 0, 0, 0);
        s_glue->netif_up = false;
    }
}

void esp_bt_pan_netif_on_congestion(uint16_t handle, bool congested)
{
    if (s_glue == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_glue->lock);
    for (uint8_t i = 0; i < s_glue->link_count; i++) {
        if (s_glue->links[i].handle == handle) {
            s_glue->links[i].congested = congested;
            break;
        }
    }
    portEXIT_CRITICAL(&s_glue->lock);
}

esp_err_t esp_bt_pan_netif_receive_frame(uint16_t handle, uint8_t *frame, size_t frame_len)
{
    if (s_netif == NULL || s_glue == NULL || frame == NULL || frame_len <= ESP_BT_PAN_ETH_HEADER_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_glue->lock);
    for (uint8_t i = 0; i < s_glue->link_count; i++) {
        if (s_glue->links[i].handle == handle) {
            memcpy(s_glue->links[i].peer_mac, frame + ESP_BD_ADDR_LEN, ESP_BD_ADDR_LEN);
            break;
        }
    }
    portEXIT_CRITICAL(&s_glue->lock);

    return esp_netif_receive(s_netif, frame, frame_len, NULL);
}

esp_netif_t *esp_bt_pan_netif_get(void)
{
    return s_netif;
}

esp_err_t esp_bt_pan_netif_on_uplink_changed(bool available)
{
    if (s_glue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_glue->mode != ESP_BT_PAN_NETIF_NAP || !s_glue->netif_up) {
        return ESP_OK;
    }
    if (!available) {
        return disable_nap_napt(s_glue);
    }
    return apply_nap_forwarding(s_glue);
}
