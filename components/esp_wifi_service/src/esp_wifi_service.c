/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_timer.h"
#include "lwip/priv/tcp_priv.h"
#include "esp_wifi.h"
#include "adf_event_hub.h"
#include "esp_wifi_service.h"
#include "esp_wifi_service_comm.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_scan.h"
#include "esp_wifi_service_sel.h"

static const char *TAG = "WIFI_SERVICE";
static const char *DEFAULT_SERVICE_NAME = "wifi_service";
static const char *DEFAULT_STA_NETIF_IFKEY = "WIFI_STA_DEF";
/* One initial retransmission interval and one coarse timer tick for its acknowledgement */
#define WIFI_SERVICE_FIN_TIMEOUT_MS  (LWIP_TCP_RTO_TIME + TCP_SLOW_INTERVAL)
#define WIFI_SERVICE_FIN_POLL_MS     10
#define WIFI_SERVICE_FIN_POLL_TICKS  (pdMS_TO_TICKS(WIFI_SERVICE_FIN_POLL_MS) + 1)  /* At least one tick */

typedef struct {
    struct esp_wifi_service *svc;
    esp_wifi_service_prov_t  handle;
    atomic_bool              started;
} wifi_agent_item_t;

typedef struct {
    wifi_agent_item_t *items;
    size_t             num;
} wifi_agent_ctx_t;

/**
 * @brief  One blocking legacy connect call
 */
typedef struct wifi_connect_waiter {
    uint32_t                    id;       /*!< Selector request id */
    esp_err_t                   result;   /*!< Latched return status */
    bool                        settled;  /*!< True once a terminal outcome is latched */
    bool                        ended;    /*!< True after the request failed without IP */
    SemaphoreHandle_t           sem;      /*!< Binary semaphore given when settled */
    struct wifi_connect_waiter *next;     /*!< Next blocking waiter */
} wifi_connect_waiter_t;

/**
 * @brief  Wi-Fi service instance
 */
struct esp_wifi_service {
    esp_service_t                       base;                        /*!< Base service object */
    esp_wifi_service_profile_mgr_t      profile_manager;             /*!< Shared profile store */
    esp_wifi_service_selector_handle_t  selector;                    /*!< Selector handle */
    esp_wifi_service_scan_handle_t      scan_agent;                  /*!< Shared scan agent */
    wifi_agent_ctx_t                    prov;                        /*!< Provisioning agents */
    esp_netif_t                        *netif_sta;                   /*!< Default station netif */
    esp_event_handler_instance_t        wifi_sta_connected_inst;     /*!< STA connected handler */
    esp_event_handler_instance_t        wifi_sta_disconnected_inst;  /*!< STA disconnected handler */
    esp_event_handler_instance_t        ip_sta_got_ip_inst;          /*!< STA got-IP handler */
    esp_event_handler_instance_t        ip_sta_lost_ip_inst;         /*!< STA lost-IP handler */
    SemaphoreHandle_t                   wait_lock;                   /*!< Protects connect_waiters */
    wifi_connect_waiter_t              *connect_waiters;             /*!< Blocking legacy connect waiters */
    SemaphoreHandle_t                   mode_lock;                   /*!< Serialises provisioning, selector and direct
                                                                         request mode changes */
};

static const char *wifi_prov_event_to_name(esp_wifi_service_prov_event_id_t event_id)
{
    switch (event_id) {
        case ESP_WIFI_SERVICE_PROV_EVT_STARTED:
            return "PROV_STARTED";
        case ESP_WIFI_SERVICE_PROV_EVT_STOPPED:
            return "PROV_STOPPED";
        case ESP_WIFI_SERVICE_PROV_EVT_PEER_CONNECTED:
            return "PROV_PEER_CONNECTED";
        case ESP_WIFI_SERVICE_PROV_EVT_PEER_DISCONNECTED:
            return "PROV_PEER_DISCONNECTED";
        case ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED:
            return "PROV_CREDENTIAL_RECEIVED";
        case ESP_WIFI_SERVICE_PROV_EVT_ERROR:
            return "PROV_ERROR";
        case ESP_WIFI_SERVICE_PROV_EVT_CUSTOM_DATA_RECEIVED:
            return "PROV_CUSTOM_DATA_RECEIVED";
        case ESP_WIFI_SERVICE_PROV_EVT_STA_CONFIG:
            return "PROV_STA_CONFIG";
        default:
            return "PROV_UNKNOWN";
    }
}

static const char *wifi_service_agent_name(esp_wifi_service_prov_t agent)
{
    const char *name = NULL;
    esp_err_t ret = esp_wifi_service_prov_get_name(agent, &name);
    return (ret == ESP_OK && name) ? name : "unknown";
}

static const char *wifi_selector_event_to_name(esp_wifi_service_selector_event_t event_id)
{
    switch (event_id) {
        case ESP_WIFI_SERVICE_SELECTOR_EVT_CANDIDATE:
            return "SELECTOR_CANDIDATE";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCHING:
            return "SELECTOR_SWITCHING";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCH_FAILED:
            return "SELECTOR_SWITCH_FAILED";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_BLACKLISTED:
            return "SELECTOR_BLACKLISTED";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_RSSI_LOW:
            return "SELECTOR_RSSI_LOW";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_ACCESS_FAILED:
            return "SELECTOR_ACCESS_FAILED";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_LATENCY_DEGRADED:
            return "SELECTOR_LATENCY_DEGRADED";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_THROUGHPUT_DEGRADED:
            return "SELECTOR_THROUGHPUT_DEGRADED";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_STA_CONFIG:
            return "SELECTOR_STA_CONFIG";
        case ESP_WIFI_SERVICE_SELECTOR_EVT_DIRECT_CONNECT_RESULT:
            return "SELECTOR_DIRECT_CONNECT_RESULT";
        default:
            return "SELECTOR_UNKNOWN";
    }
}

typedef struct {
    size_t   alloc_len;
    uint8_t  data[];
} wifi_service_payload_t;

static void wifi_service_release_payload(const void *payload, void *ctx)
{
    /* ctx is the allocation base; payload points past the length header */
    wifi_service_payload_t *buf = ctx;
    memset(buf->data, 0, buf->alloc_len);
    heap_caps_free(buf);
}

static esp_err_t wifi_service_publish_owned(esp_wifi_service_t *service, uint16_t event_id,
                                            wifi_service_payload_t *buf, uint16_t payload_len)
{
    esp_err_t ret = esp_service_publish_event(&service->base, event_id, buf ? buf->data : NULL, payload_len,
                                              buf ? wifi_service_release_payload : NULL, buf);
    esp_service_state_t state;
    if (ret == ESP_ERR_INVALID_STATE && esp_service_get_state(&service->base, &state) == ESP_OK &&
        state == ESP_SERVICE_STATE_STOPPING) {
        /* Shutdown notifications are suppressed, not failed provisioning work. */
        return ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Publish failed: event_id=%u, err=%s", (unsigned)event_id, esp_err_to_name(ret));
    }
    return ret;
}

static wifi_service_payload_t *wifi_service_payload_alloc(size_t len)
{
    return heap_caps_calloc_prefer(1, sizeof(wifi_service_payload_t) + len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_DEFAULT);
}

static esp_err_t wifi_service_publish_event(esp_wifi_service_t *service, uint16_t event_id, const void *payload,
                                            uint16_t payload_len)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Publish failed: service is NULL");
    if (!payload) {
        payload_len = 0;
    }
    if (payload_len == 0) {
        return wifi_service_publish_owned(service, event_id, NULL, 0);
    }
    /* Callers pass IDF event data or stack frames that queue-mode subscribers would read too late */
    wifi_service_payload_t *buf = wifi_service_payload_alloc(payload_len);
    ESP_RETURN_ON_FALSE(buf, ESP_ERR_NO_MEM, TAG, "Publish failed: no memory for payload, event_id=%u",
                        (unsigned)event_id);
    buf->alloc_len = payload_len;
    memcpy(buf->data, payload, payload_len);
    return wifi_service_publish_owned(service, event_id, buf, payload_len);
}

static size_t wifi_service_string_len(const char *s)
{
    return s ? strlen(s) + 1 : 0;
}

static uint8_t *wifi_service_copy_string(uint8_t *tail, const char *src, const char **dst)
{
    if (!src) {
        *dst = NULL;
        return tail;
    }
    size_t len = strlen(src) + 1;
    memcpy(tail, src, len);
    *dst = (const char *)tail;
    return tail + len;
}

static esp_err_t wifi_service_publish_prov_event(esp_wifi_service_t *service, uint16_t event_id,
                                                 esp_wifi_service_prov_event_id_t prov_evt,
                                                 const esp_wifi_service_prov_event_t *src)
{
    const char *ssid = NULL;
    const char *password = NULL;
    const char *err_msg = NULL;
    const uint8_t *custom_data = NULL;
    switch (prov_evt) {
        case ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED:
            ssid = src->data.credential.ssid;
            password = src->data.credential.password;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_ERROR:
            err_msg = src->data.error.err_msg;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_CUSTOM_DATA_RECEIVED:
            custom_data = src->data.custom_data.data;
            break;
        default:
            break;
    }
    const size_t data_len = custom_data ? src->data.custom_data.data_len : 0;
    const size_t alloc_len = sizeof(*src) + data_len + wifi_service_string_len(src->name) +
                             wifi_service_string_len(ssid) + wifi_service_string_len(password) +
                             wifi_service_string_len(err_msg);
    wifi_service_payload_t *buf = wifi_service_payload_alloc(alloc_len);
    ESP_RETURN_ON_FALSE(buf, ESP_ERR_NO_MEM, TAG, "Publish failed: no memory for payload, event_id=%u",
                        (unsigned)event_id);
    buf->alloc_len = alloc_len;
    esp_wifi_service_prov_event_t *copy = (esp_wifi_service_prov_event_t *)buf->data;
    memcpy(copy, src, sizeof(*copy));
    uint8_t *tail = buf->data + sizeof(*copy);
    tail = wifi_service_copy_string(tail, src->name, &copy->name);
    switch (prov_evt) {
        case ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED:
            tail = wifi_service_copy_string(tail, ssid, &copy->data.credential.ssid);
            tail = wifi_service_copy_string(tail, password, &copy->data.credential.password);
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_ERROR:
            tail = wifi_service_copy_string(tail, err_msg, &copy->data.error.err_msg);
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_CUSTOM_DATA_RECEIVED:
            if (data_len) {
                memcpy(tail, custom_data, data_len);
                copy->data.custom_data.data = tail;
            } else {
                copy->data.custom_data.data = NULL;
                copy->data.custom_data.data_len = 0;
            }
            break;
        default:
            break;
    }
    return wifi_service_publish_owned(service, event_id, buf, sizeof(*copy));
}

static void wifi_service_unlink_waiter_locked(esp_wifi_service_t *service, wifi_connect_waiter_t *waiter)
{
    wifi_connect_waiter_t **link = &service->connect_waiters;
    while (*link) {
        if (*link == waiter) {
            *link = waiter->next;
            waiter->next = NULL;
            return;
        }
        link = &(*link)->next;
    }
}

static void wifi_service_settle_waiter_locked(wifi_connect_waiter_t *waiter, esp_err_t result)
{
    if (waiter->settled) {
        return;
    }
    waiter->settled = true;
    waiter->result = result;
    xSemaphoreGive(waiter->sem);
}

static void wifi_service_on_selector_event(esp_wifi_service_selector_event_t evt, void *data, void *user_data)
{
    esp_wifi_service_t *service = (esp_wifi_service_t *)user_data;
    if (!service) {
        ESP_LOGE(TAG, "Selector event handling failed: service is NULL");
        return;
    }

    uint16_t service_event_id = 0;
    uint16_t payload_len = 0;
    switch (evt) {
        case ESP_WIFI_SERVICE_SELECTOR_EVT_CANDIDATE:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_CANDIDATE;
            payload_len = sizeof(esp_wifi_service_selector_candidate_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCHING:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCHING;
            payload_len = sizeof(esp_wifi_service_selector_switch_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_SWITCH_FAILED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED;
            payload_len = 0;
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_BLACKLISTED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_BLACKLISTED;
            payload_len = sizeof(esp_wifi_service_selector_blacklisted_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_RSSI_LOW:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_RSSI_LOW;
            payload_len = sizeof(esp_wifi_service_selector_rssi_low_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_ACCESS_FAILED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_ACCESS_FAILED;
            payload_len = sizeof(esp_wifi_service_selector_access_failed_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_LATENCY_DEGRADED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_LATENCY_DEGRADED;
            payload_len = sizeof(esp_wifi_service_selector_latency_degraded_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_THROUGHPUT_DEGRADED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_SELECTOR_THROUGHPUT_DEGRADED;
            payload_len = sizeof(esp_wifi_service_selector_throughput_degraded_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_STA_CONFIG:
            service_event_id = ESP_WIFI_SERVICE_EVENT_STA_CONFIG;
            payload_len = sizeof(esp_wifi_service_sta_config_event_t);
            break;
        case ESP_WIFI_SERVICE_SELECTOR_EVT_DIRECT_CONNECT_RESULT:
            service_event_id = ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT;
            payload_len = sizeof(esp_wifi_service_direct_connect_result_t);
            /* The request is finished by now, so a woken caller cannot cancel it on return */
            if (data) {
                const esp_wifi_service_sel_direct_result_t *res =
                    (const esp_wifi_service_sel_direct_result_t *)data;
                if (service->wait_lock) {
                    xSemaphoreTake(service->wait_lock, portMAX_DELAY);
                    for (wifi_connect_waiter_t *waiter = service->connect_waiters; waiter; waiter = waiter->next) {
                        if (waiter->settled) {
                            continue;
                        }
                        if (res->pub.result == ESP_OK) {
                            if (waiter->id == res->id || waiter->ended) {
                                wifi_service_settle_waiter_locked(waiter, ESP_OK);
                            }
                        } else if (res->pub.result == ESP_FAIL) {
                            if (waiter->id == res->id) {
                                waiter->ended = true;
                            }
                        } else if (waiter->id == res->id) {
                            wifi_service_settle_waiter_locked(waiter, res->pub.result);
                        }
                    }
                    xSemaphoreGive(service->wait_lock);
                }
                data = (void *)&res->pub;
            }
            break;
        default:
            ESP_LOGW(TAG, "Selector event handling failed: unsupported event=%u", (unsigned)evt);
            return;
    }
    if (!data) {
        payload_len = 0;
    }

    ESP_LOGD(TAG, "Selector event '%s': forwarding", wifi_selector_event_to_name(evt));
    esp_err_t ret = wifi_service_publish_event(service, service_event_id, data, payload_len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Selector event publish failed: event_id=%u", (unsigned)service_event_id);
    }
}

static bool wifi_service_has_enabled_profile_cb(const esp_wifi_service_profile_t *p, void *ctx)
{
    bool *found = (bool *)ctx;
    if (p->flags & ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED) {
        *found = true;
        return false;
    }
    return true;
}

static bool wifi_service_has_enabled_profile(esp_wifi_service_t *service)
{
    if (!service || !service->profile_manager) {
        return false;
    }
    bool found = false;
    esp_wifi_service_profile_mgr_foreach(service->profile_manager, wifi_service_has_enabled_profile_cb, &found);
    return found;
}

static esp_err_t wifi_service_lock_mode(esp_wifi_service_t *service)
{
    bool dispatching = false;
    esp_err_t ret = adf_event_hub_is_dispatching(&dispatching);
    if (ret != ESP_OK) {
        return ret;
    }
    /* A callback published by the running mode change runs on the holder's task; the recursive mutex re-grants it */
    if (dispatching && xSemaphoreGetMutexHolder(service->mode_lock) == xTaskGetCurrentTaskHandle()) {
        ESP_LOGW(TAG, "Lock mode failed: called from a callback of the running mode change");
        return ESP_ERR_INVALID_STATE;
    }
    /* The holder may wait for the task that runs an agent or timer callback, so a callback must not block here */
    if (xSemaphoreTakeRecursive(service->mode_lock, dispatching ? 0 : portMAX_DELAY) != pdTRUE) {
        ESP_LOGW(TAG, "Lock mode failed: busy and called from an event callback");
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static esp_err_t wifi_service_start_selector(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Start selector failed: service is NULL");
    if (!service->selector) {
        ESP_LOGE(TAG, "Start selector failed: selector is NULL");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_wifi_service_selector_start(service->selector);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start selector failed: err=%s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "Start selector: done");
    return ESP_OK;
}

static void wifi_service_stop_selector(esp_wifi_service_t *service)
{
    if (!service || !service->selector) {
        return;
    }
    esp_wifi_service_selector_stop(service->selector);
    if (service->wait_lock) {
        xSemaphoreTake(service->wait_lock, portMAX_DELAY);
        for (wifi_connect_waiter_t *waiter = service->connect_waiters; waiter; waiter = waiter->next) {
            if (!waiter->settled) {
                wifi_service_settle_waiter_locked(waiter, ESP_ERR_INVALID_STATE);
            }
        }
        xSemaphoreGive(service->wait_lock);
    }
}

static void wifi_service_on_wifi_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    esp_wifi_service_t *service = (esp_wifi_service_t *)arg;
    if (!service || event_base != WIFI_EVENT) {
        return;
    }

    switch (event_id) {
        case WIFI_EVENT_STA_CONNECTED:
            wifi_service_publish_event(service, ESP_WIFI_SERVICE_EVENT_CONNECTED, event_data,
                                       sizeof(wifi_event_sta_connected_t));
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            wifi_service_publish_event(service, ESP_WIFI_SERVICE_EVENT_DISCONNECTED, event_data,
                                       sizeof(wifi_event_sta_disconnected_t));
            break;
        default:
            break;
    }
}

/* A GOT IP while a direct request runs is judged by the selector and reported as the request result */
static bool wifi_service_ip_ends_connect_wait(esp_wifi_service_t *service)
{
    return !service->selector || esp_wifi_service_selector_direct_idle(service->selector);
}

/* An address of another interface is neither the result of a direct request nor this station's address */
static bool wifi_service_got_ip_is_sta(const esp_wifi_service_t *service, const void *event_data)
{
    const ip_event_got_ip_t *got_ip = event_data;
    return got_ip && service->netif_sta && got_ip->esp_netif == service->netif_sta;
}

static void wifi_service_on_ip_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    esp_wifi_service_t *service = (esp_wifi_service_t *)arg;
    if (!service || event_base != IP_EVENT) {
        return;
    }

    switch (event_id) {
        case IP_EVENT_STA_GOT_IP:
            if (!wifi_service_got_ip_is_sta(service, event_data)) {
                break;
            }
            if (wifi_service_ip_ends_connect_wait(service) && service->wait_lock) {
                xSemaphoreTake(service->wait_lock, portMAX_DELAY);
                for (wifi_connect_waiter_t *waiter = service->connect_waiters; waiter; waiter = waiter->next) {
                    if (!waiter->settled && waiter->ended) {
                        wifi_service_settle_waiter_locked(waiter, ESP_OK);
                    }
                }
                xSemaphoreGive(service->wait_lock);
            }
            wifi_service_publish_event(service, ESP_WIFI_SERVICE_EVENT_STA_GOT_IP, event_data,
                                       sizeof(ip_event_got_ip_t));
            break;
        case IP_EVENT_STA_LOST_IP:
            wifi_service_publish_event(service, ESP_WIFI_SERVICE_EVENT_STA_LOST_IP, NULL, 0);
            break;
        default:
            break;
    }
}

static void wifi_service_unregister_sta_event_handlers(esp_wifi_service_t *service)
{
    if (!service) {
        return;
    }
    if (service->wifi_sta_connected_inst) {
        esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, service->wifi_sta_connected_inst);
        service->wifi_sta_connected_inst = NULL;
    }
    if (service->wifi_sta_disconnected_inst) {
        esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                              service->wifi_sta_disconnected_inst);
        service->wifi_sta_disconnected_inst = NULL;
    }
    if (service->ip_sta_got_ip_inst) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, service->ip_sta_got_ip_inst);
        service->ip_sta_got_ip_inst = NULL;
    }
    if (service->ip_sta_lost_ip_inst) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_LOST_IP, service->ip_sta_lost_ip_inst);
        service->ip_sta_lost_ip_inst = NULL;
    }
}

static esp_err_t wifi_service_register_sta_event_handlers(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Register sta handlers failed: service is NULL");
    esp_err_t ret = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED,
                                                        wifi_service_on_wifi_event, service,
                                                        &service->wifi_sta_connected_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Register sta handlers failed: connect handler, err=%s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_service_on_wifi_event,
                                              service, &service->wifi_sta_disconnected_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Register sta handlers failed: disconnect handler, err=%s", esp_err_to_name(ret));
        wifi_service_unregister_sta_event_handlers(service);
        return ret;
    }
    ret = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_service_on_ip_event, service,
                                              &service->ip_sta_got_ip_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Register sta handlers failed: got ip handler, err=%s", esp_err_to_name(ret));
        wifi_service_unregister_sta_event_handlers(service);
        return ret;
    }
    ret = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP, wifi_service_on_ip_event, service,
                                              &service->ip_sta_lost_ip_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Register sta handlers failed: lost ip handler, err=%s", esp_err_to_name(ret));
        wifi_service_unregister_sta_event_handlers(service);
        return ret;
    }
    return ESP_OK;
}

bool esp_wifi_service_tcp_fin_pending(struct netif *sta, const struct tcp_pcb *pcb)
{
    if (pcb->state != FIN_WAIT_1 && pcb->state != CLOSING && pcb->state != LAST_ACK &&
        !tcp_is_flag_set(pcb, TF_CLOSEPEND)) {
        return false;
    }
    if (pcb->netif_idx != NETIF_NO_INDEX) {
        return pcb->netif_idx == netif_get_index(sta);
    }
#if LWIP_IPV6
    if (IP_IS_V6_VAL(pcb->local_ip)) {
        return netif_get_ip6_addr_match(sta, ip_2_ip6(&pcb->local_ip)) >= 0;
    }
#endif  /* LWIP_IPV6 */
    return ip_addr_cmp(&pcb->local_ip, netif_ip_addr4(sta));
}

/* close() returns before lwIP completes the FIN exchange, so the active list is polled in the TCP/IP context */
static esp_err_t wifi_service_check_fin(void *ctx)
{
    struct netif *sta = esp_netif_get_netif_impl(ctx);
    if (sta && netif_is_up(sta) && netif_is_link_up(sta)) {
        for (const struct tcp_pcb *pcb = tcp_active_pcbs; pcb; pcb = pcb->next) {
            if (esp_wifi_service_tcp_fin_pending(sta, pcb)) {
                return ESP_ERR_NOT_FINISHED;
            }
        }
    }
    return ESP_OK;
}

static void wifi_service_wait_fin(esp_netif_t *sta)
{
    if (!sta || sys_thread_tcpip(LWIP_CORE_LOCK_QUERY_HOLDER)) {
        return;
    }
    const TickType_t start = xTaskGetTickCount();
    while (esp_netif_tcpip_exec(wifi_service_check_fin, sta) == ESP_ERR_NOT_FINISHED) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(WIFI_SERVICE_FIN_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Teardown: station FIN not acknowledged within %d ms", WIFI_SERVICE_FIN_TIMEOUT_MS);
            break;
        }
        vTaskDelay(WIFI_SERVICE_FIN_POLL_TICKS);
    }
}

static void wifi_service_teardown_wifi(esp_wifi_service_t *service)
{
    if (!service) {
        return;
    }
    if (service->selector) {
        esp_wifi_service_selector_set_sta_netif(service->selector, NULL);
    }
    wifi_service_wait_fin(service->netif_sta);
#if CONFIG_ESP_WIFI_REMOTE_ENABLED
    /* The remote station would keep its association across esp_wifi_stop(), so end it while the host still runs */
    esp_wifi_disconnect();
#endif  /* CONFIG_ESP_WIFI_REMOTE_ENABLED */
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    if (service->netif_sta) {
        esp_netif_destroy_default_wifi(service->netif_sta);
        service->netif_sta = NULL;
    }
}

static esp_err_t wifi_service_init_wifi_default(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Init wifi failed: service is NULL");

    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Init wifi failed: esp_netif_init returned %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Init wifi failed: esp_event_loop_create_default returned %s", esp_err_to_name(ret));
        return ret;
    }

    /* esp_wifi_init() reports an already initialized driver only on some IDF versions, so probe it first */
    wifi_mode_t current_mode = WIFI_MODE_NULL;
    ESP_RETURN_ON_FALSE(esp_wifi_get_mode(&current_mode) != ESP_OK, ESP_ERR_INVALID_STATE, TAG,
                        "Init wifi failed: Wi-Fi driver already initialized");
    /* esp_netif_create_default_wifi_sta() asserts when a netif with the default STA ifkey already exists */
    ESP_RETURN_ON_FALSE(!esp_netif_get_handle_from_ifkey(DEFAULT_STA_NETIF_IFKEY), ESP_ERR_INVALID_STATE, TAG,
                        "Init wifi failed: default STA netif already exists");
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    if (!netif) {
        ESP_LOGE(TAG, "Init wifi failed: create sta netif failed");
        return ESP_FAIL;
    }
    service->netif_sta = netif;
    ret = esp_wifi_service_selector_set_sta_netif(service->selector, netif);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init wifi failed: set selector station netif returned %s", esp_err_to_name(ret));
        esp_netif_destroy_default_wifi(service->netif_sta);
        service->netif_sta = NULL;
        return ret;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ret = esp_wifi_init(&init_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init wifi failed: esp_wifi_init returned %s", esp_err_to_name(ret));
        /* The driver was not initialized here, so only the netif created above is undone */
        esp_wifi_service_selector_set_sta_netif(service->selector, NULL);
        esp_netif_destroy_default_wifi(service->netif_sta);
        service->netif_sta = NULL;
        return ret;
    }
    ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init wifi failed: esp_wifi_set_storage returned %s", esp_err_to_name(ret));
        goto err;
    }
    ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init wifi failed: esp_wifi_set_mode returned %s", esp_err_to_name(ret));
        goto err;
    }
    ret = esp_wifi_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init wifi failed: esp_wifi_start returned %s", esp_err_to_name(ret));
        goto err;
    }
    ESP_LOGI(TAG, "Init wifi default: station mode started");
    return ESP_OK;

err:
    wifi_service_teardown_wifi(service);
    return ret;
}

static esp_err_t wifi_service_start_all_agents(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Start provisioning failed: service is NULL");
    bool *pre_started = NULL;
    if (service->prov.num > 0) {
        pre_started = heap_caps_calloc_prefer(service->prov.num, sizeof(bool), 2,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
        ESP_RETURN_ON_FALSE(pre_started, ESP_ERR_NO_MEM, TAG, "Start provisioning failed: no memory");
        for (size_t i = 0; i < service->prov.num; ++i) {
            pre_started[i] = service->prov.items[i].started;
        }
    }
    for (size_t i = 0; i < service->prov.num; ++i) {
        wifi_agent_item_t *item = &service->prov.items[i];
        if (item->started) {
            continue;
        }
        esp_err_t ret = esp_wifi_service_prov_start(item->handle);
        if (ret == ESP_OK) {
            item->started = true;
            ESP_LOGI(TAG, "Start provisioning: agent '%s' started (index=%u)", wifi_service_agent_name(item->handle),
                     (unsigned)i);
            continue;
        }
        ESP_LOGE(TAG, "Start provisioning failed: index=%u, err=%s", (unsigned)i, esp_err_to_name(ret));
        for (size_t j = i; j > 0; --j) {
            size_t stop_index = j - 1;
            if (!service->prov.items[stop_index].started || pre_started[stop_index]) {
                continue;
            }
            esp_err_t stop_ret = esp_wifi_service_prov_stop(service->prov.items[stop_index].handle);
            if (stop_ret != ESP_OK) {
                ESP_LOGW(TAG, "Start provisioning rollback: stop failed, index=%u, err=%s", (unsigned)stop_index,
                         esp_err_to_name(stop_ret));
                continue;
            }
            service->prov.items[stop_index].started = false;
        }
        heap_caps_free(pre_started);
        return ret;
    }
    heap_caps_free(pre_started);
    return ESP_OK;
}

static esp_err_t wifi_service_stop_all_agents(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Stop provisioning failed: service is NULL");
    esp_err_t first_error = ESP_OK;
    for (size_t i = service->prov.num; i > 0; --i) {
        size_t index = i - 1;
        wifi_agent_item_t *item = &service->prov.items[index];
        if (!item->started) {
            continue;
        }
        esp_err_t ret = esp_wifi_service_prov_stop(item->handle);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop provisioning failed: index=%u, err=%s", (unsigned)index, esp_err_to_name(ret));
            if (first_error == ESP_OK) {
                first_error = ret;
            }
            continue;
        }
        item->started = false;
        ESP_LOGI(TAG, "Stop provisioning: agent '%s' stopped (index=%u)", wifi_service_agent_name(item->handle),
                 (unsigned)index);
    }
    return first_error;
}

static esp_err_t wifi_service_on_prov_event(esp_wifi_service_prov_event_id_t event_id,
                                            const esp_wifi_service_prov_event_t *payload, void *event_ctx)
{
    wifi_agent_item_t *item = (wifi_agent_item_t *)event_ctx;
    ESP_RETURN_ON_FALSE(item && item->svc, ESP_ERR_INVALID_ARG, TAG,
                        "Provisioning event handling failed: context is NULL");
    esp_wifi_service_t *service = item->svc;

    uint16_t service_event_id = 0;
    const char *name = wifi_service_agent_name(item->handle);
    esp_wifi_service_prov_event_t prov_event = {
        .name = name,
    };
    ESP_LOGD(TAG, "Provisioning '%s': event %s published", name, wifi_prov_event_to_name(event_id));
    switch (event_id) {
        case ESP_WIFI_SERVICE_PROV_EVT_STARTED:
            item->started = true;
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_STARTED;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_STOPPED:
            item->started = false;
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_STOPPED;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_PEER_CONNECTED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_PEER_CONNECTED;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_PEER_DISCONNECTED:
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_PEER_DISCONNECTED;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED:
            ESP_RETURN_ON_FALSE(payload, ESP_ERR_INVALID_ARG, TAG,
                                "Provisioning credential event handling failed: payload is NULL");
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED;
            prov_event.data.credential = payload->data.credential;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_ERROR:
            ESP_RETURN_ON_FALSE(payload, ESP_ERR_INVALID_ARG, TAG,
                                "Provisioning error event handling failed: payload is NULL");
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_ERROR;
            prov_event.data.error = payload->data.error;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_CUSTOM_DATA_RECEIVED:
            ESP_RETURN_ON_FALSE(payload, ESP_ERR_INVALID_ARG, TAG,
                                "Provisioning custom data event handling failed: payload is NULL");
            service_event_id = ESP_WIFI_SERVICE_EVENT_PROV_CUSTOM_DATA_RECEIVED;
            prov_event.data.custom_data = payload->data.custom_data;
            break;
        case ESP_WIFI_SERVICE_PROV_EVT_STA_CONFIG: {
            ESP_RETURN_ON_FALSE(payload, ESP_ERR_INVALID_ARG, TAG,
                                "Provisioning STA config event handling failed: payload is NULL");
            service_event_id = ESP_WIFI_SERVICE_EVENT_STA_CONFIG;
            esp_err_t ret = wifi_service_publish_event(service, service_event_id, &payload->data.sta_config,
                                                       sizeof(payload->data.sta_config));
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Provisioning STA config event publish failed: event_id=%u",
                         (unsigned)service_event_id);
            }
            return ret;
        }
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret = wifi_service_publish_prov_event(service, service_event_id, event_id, &prov_event);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Provisioning event publish failed: event_id=%u", (unsigned)service_event_id);
    }
    return ret;
}

static esp_err_t wifi_service_on_init(esp_service_t *service, const esp_service_config_t *config)
{
    (void)config;
    esp_err_t ret = ESP_OK;
    esp_wifi_service_t *wifi_service = (esp_wifi_service_t *)service;
    bool wifi_inited = false;
    bool scan_inited = false;
    bool sta_handlers_registered = false;

    ESP_GOTO_ON_FALSE(wifi_service, ESP_ERR_INVALID_ARG, err, TAG, "Init failed: service is NULL");
    ESP_LOGI(TAG, "Init 'wifi_service': begin");
    ret = wifi_service_init_wifi_default(wifi_service);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: init wifi default failed");
    wifi_inited = true;

    ret = wifi_service_register_sta_event_handlers(wifi_service);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: register sta handlers failed");
    sta_handlers_registered = true;

    ret = esp_wifi_service_scan_init(&wifi_service->scan_agent);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: scan agent init failed");
    scan_inited = true;

    ret = esp_wifi_service_selector_set_scan_agent(wifi_service->selector, wifi_service->scan_agent);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: set selector scan agent failed");

    for (size_t i = 0; i < wifi_service->prov.num; ++i) {
        ret = esp_wifi_service_prov_set_scan_agent(wifi_service->prov.items[i].handle, wifi_service->scan_agent);
        ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: set provisioning scan agent failed, index=%u", (unsigned)i);
        ret = esp_wifi_service_prov_set_cb(wifi_service->prov.items[i].handle, wifi_service_on_prov_event,
                                           &wifi_service->prov.items[i]);
        ESP_GOTO_ON_ERROR(ret, err, TAG, "Init failed: provisioning callback set failed, index=%u", (unsigned)i);
        ESP_LOGI(TAG, "Init 'wifi_service': agent '%s' ready",
                 wifi_service_agent_name(wifi_service->prov.items[i].handle));
    }
    ESP_LOGI(TAG, "Init 'wifi_service': done with %u agent(s)", (unsigned)wifi_service->prov.num);
    return ESP_OK;

err:
    if (wifi_service) {
        for (size_t i = 0; i < wifi_service->prov.num; ++i) {
            esp_wifi_service_prov_set_cb(wifi_service->prov.items[i].handle, NULL, NULL);
            esp_wifi_service_prov_set_scan_agent(wifi_service->prov.items[i].handle, NULL);
        }
        esp_wifi_service_selector_set_scan_agent(wifi_service->selector, NULL);
        if (sta_handlers_registered) {
            wifi_service_unregister_sta_event_handlers(wifi_service);
        }
        if (scan_inited) {
            esp_wifi_service_scan_deinit(wifi_service->scan_agent);
            wifi_service->scan_agent = NULL;
        }
        if (wifi_inited) {
            wifi_service_teardown_wifi(wifi_service);
        }
    }
    return ret;
}

static esp_err_t wifi_service_on_deinit(esp_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Deinit failed: service is NULL");
    esp_wifi_service_t *wifi_service = (esp_wifi_service_t *)service;
    ESP_LOGI(TAG, "Deinit 'wifi_service': begin");
    esp_err_t lock_ret = wifi_service_lock_mode(wifi_service);
    if (lock_ret != ESP_OK) {
        return lock_ret;
    }
    /* Provisioning can also be started independently of base start/stop.
     * Keep all callback targets intact if such an agent cannot detach. */
    esp_err_t stop_ret = wifi_service_stop_all_agents(wifi_service);
    if (stop_ret != ESP_OK) {
        xSemaphoreGiveRecursive(wifi_service->mode_lock);
        return stop_ret;
    }
    if (wifi_service->selector) {
        esp_wifi_service_selector_deinit(wifi_service->selector);
        wifi_service->selector = NULL;
    }
    wifi_service_unregister_sta_event_handlers(wifi_service);
    for (size_t i = 0; i < wifi_service->prov.num; ++i) {
        if (wifi_service->prov.items[i].handle == NULL) {
            continue;
        }
        esp_err_t cb_ret = esp_wifi_service_prov_set_cb(wifi_service->prov.items[i].handle, NULL, NULL);
        if (cb_ret != ESP_OK) {
            ESP_LOGW(TAG, "Deinit callback clear: index=%u, err=%s", (unsigned)i, esp_err_to_name(cb_ret));
            xSemaphoreGiveRecursive(wifi_service->mode_lock);
            return cb_ret;
        }
        esp_wifi_service_prov_set_scan_agent(wifi_service->prov.items[i].handle, NULL);
        wifi_service->prov.items[i].started = false;
        wifi_service->prov.items[i].handle = NULL;
    }
    if (wifi_service->scan_agent) {
        esp_wifi_service_scan_deinit(wifi_service->scan_agent);
        wifi_service->scan_agent = NULL;
    }
    wifi_service->profile_manager = NULL;
    wifi_service_teardown_wifi(wifi_service);
    if (wifi_service->wait_lock) {
        vSemaphoreDeleteWithCaps(wifi_service->wait_lock);
        wifi_service->wait_lock = NULL;
    }
    heap_caps_free(wifi_service->prov.items);
    wifi_service->prov.items = NULL;
    wifi_service->prov.num = 0;
    xSemaphoreGiveRecursive(wifi_service->mode_lock);
    vSemaphoreDeleteWithCaps(wifi_service->mode_lock);
    wifi_service->mode_lock = NULL;
    ESP_LOGI(TAG, "Deinit 'wifi_service': done");
    return ESP_OK;
}

static esp_err_t wifi_service_on_start(esp_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Start failed: service is NULL");
    esp_wifi_service_t *wifi_service = (esp_wifi_service_t *)service;
    ESP_LOGI(TAG, "Start 'wifi_service': begin");
    esp_err_t ret = wifi_service_lock_mode(wifi_service);
    if (ret != ESP_OK) {
        return ret;
    }
    if (wifi_service_has_enabled_profile(wifi_service)) {
        ret = wifi_service_start_selector(wifi_service);
        xSemaphoreGiveRecursive(wifi_service->mode_lock);
        if (ret != ESP_OK) {
            return ret;
        }
        ESP_LOGI(TAG, "Start 'wifi_service': selector started");
        return ESP_OK;
    }
    ret = wifi_service_start_all_agents(wifi_service);
    xSemaphoreGiveRecursive(wifi_service->mode_lock);
    if (ret != ESP_OK) {
        return ret;
    }
    ESP_LOGI(TAG, "Start 'wifi_service': all agents started");
    return ESP_OK;
}

static esp_err_t wifi_service_on_stop(esp_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Stop failed: service is NULL");
    esp_wifi_service_t *wifi_service = (esp_wifi_service_t *)service;
    ESP_LOGI(TAG, "Stop 'wifi_service': begin");
    esp_err_t lock_ret = wifi_service_lock_mode(wifi_service);
    if (lock_ret != ESP_OK) {
        return lock_ret;
    }
    wifi_service_stop_selector(wifi_service);
    esp_err_t first_error = wifi_service_stop_all_agents(wifi_service);
    xSemaphoreGiveRecursive(wifi_service->mode_lock);
    ESP_LOGI(TAG, "Stop 'wifi_service': done");
    return first_error;
}

static esp_err_t wifi_service_on_pause(esp_service_t *service)
{
    (void)service;
    return ESP_OK;
}

static esp_err_t wifi_service_on_resume(esp_service_t *service)
{
    (void)service;
    return ESP_OK;
}

static esp_err_t wifi_service_on_lowpower_enter(esp_service_t *service)
{
    (void)service;
    return ESP_OK;
}

static esp_err_t wifi_service_on_lowpower_exit(esp_service_t *service)
{
    (void)service;
    return ESP_OK;
}

static const char *wifi_service_event_to_name(uint16_t event_id)
{
    switch (event_id) {
        case ESP_WIFI_SERVICE_EVENT_CONNECTED:
            return "CONNECTED";
        case ESP_WIFI_SERVICE_EVENT_DISCONNECTED:
            return "DISCONNECTED";
        case ESP_WIFI_SERVICE_EVENT_PROV_STARTED:
            return "PROV_STARTED";
        case ESP_WIFI_SERVICE_EVENT_PROV_STOPPED:
            return "PROV_STOPPED";
        case ESP_WIFI_SERVICE_EVENT_PROV_PEER_CONNECTED:
            return "PROV_PEER_CONNECTED";
        case ESP_WIFI_SERVICE_EVENT_PROV_PEER_DISCONNECTED:
            return "PROV_PEER_DISCONNECTED";
        case ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED:
            return "PROV_CREDENTIAL_RECEIVED";
        case ESP_WIFI_SERVICE_EVENT_PROV_ERROR:
            return "PROV_ERROR";
        case ESP_WIFI_SERVICE_EVENT_PROV_CUSTOM_DATA_RECEIVED:
            return "PROV_CUSTOM_DATA_RECEIVED";
        case ESP_WIFI_SERVICE_EVENT_STA_CONFIG:
            return "STA_CONFIG";
        case ESP_WIFI_SERVICE_EVENT_STA_GOT_IP:
            return "STA_GOT_IP";
        case ESP_WIFI_SERVICE_EVENT_STA_LOST_IP:
            return "STA_LOST_IP";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_CANDIDATE:
            return "SELECTOR_CANDIDATE";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCHING:
            return "SELECTOR_SWITCHING";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED:
            return "SELECTOR_SWITCH_FAILED";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_BLACKLISTED:
            return "SELECTOR_BLACKLISTED";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_RSSI_LOW:
            return "SELECTOR_RSSI_LOW";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_ACCESS_FAILED:
            return "SELECTOR_ACCESS_FAILED";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_LATENCY_DEGRADED:
            return "SELECTOR_LATENCY_DEGRADED";
        case ESP_WIFI_SERVICE_EVENT_SELECTOR_THROUGHPUT_DEGRADED:
            return "SELECTOR_THROUGHPUT_DEGRADED";
        case ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT:
            return "DIRECT_CONNECT_RESULT";
        default:
            return NULL;
    }
}

static const esp_service_ops_t s_wifi_service_ops = {
    .on_init           = wifi_service_on_init,
    .on_deinit         = wifi_service_on_deinit,
    .on_start          = wifi_service_on_start,
    .on_stop           = wifi_service_on_stop,
    .on_pause          = wifi_service_on_pause,
    .on_resume         = wifi_service_on_resume,
    .on_lowpower_enter = wifi_service_on_lowpower_enter,
    .on_lowpower_exit  = wifi_service_on_lowpower_exit,
    .event_to_name     = wifi_service_event_to_name,
};

esp_err_t esp_wifi_service_create(const esp_wifi_service_config_t *cfg, esp_wifi_service_t **out_service)
{
    esp_err_t ret = ESP_OK;
    bool has_list = false;
    esp_wifi_service_t *service = NULL;
    bool selector_inited = false;

    ESP_GOTO_ON_FALSE(out_service, ESP_ERR_INVALID_ARG, err, TAG, "Create failed: out_service is NULL");
    ESP_GOTO_ON_FALSE(cfg && cfg->profile_manager, ESP_ERR_INVALID_ARG, err, TAG,
                      "Create failed: profile_manager is required");
    has_list = cfg->prov_list && cfg->prov_num > 0;
    ESP_GOTO_ON_FALSE(has_list || (!cfg->prov_list && cfg->prov_num == 0), ESP_ERR_INVALID_ARG, err, TAG,
                      "Create failed: invalid provisioning config");
    service = heap_caps_calloc_prefer(1, sizeof(*service), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    ESP_GOTO_ON_FALSE(service, ESP_ERR_NO_MEM, err, TAG, "Create failed: no memory");

    service->mode_lock = xSemaphoreCreateRecursiveMutexWithCaps(ESP_WIFI_SERVICE_CAPS);
    ESP_GOTO_ON_FALSE(service->mode_lock, ESP_ERR_NO_MEM, err, TAG, "Create failed: no memory for mode lock");

    service->profile_manager = cfg->profile_manager;
    service->wait_lock = xSemaphoreCreateMutexWithCaps(ESP_WIFI_SERVICE_CAPS);
    ESP_GOTO_ON_FALSE(service->wait_lock, ESP_ERR_NO_MEM, err, TAG,
                      "Create failed: no memory for connect wait lock");

    esp_wifi_service_selector_config_t selector_cfg = {
        .profile_manager = service->profile_manager,
        .selector_cfg = cfg->selector_policy,
        .event_cb = wifi_service_on_selector_event,
        .user_data = service,
    };
    ret = esp_wifi_service_selector_init(&selector_cfg, &service->selector);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Create failed: selector init failed");
    selector_inited = true;
    if (cfg->prov_list && cfg->prov_num > 0) {
        service->prov.num = cfg->prov_num;
    }
    if (service->prov.num > 0) {
        service->prov.items = heap_caps_calloc_prefer(service->prov.num, sizeof(*service->prov.items), 2,
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
        ESP_GOTO_ON_FALSE(service->prov.items, ESP_ERR_NO_MEM, err, TAG,
                          "Create failed: no memory for provisioning context");
        for (size_t i = 0; i < service->prov.num; ++i) {
            esp_wifi_service_prov_t agent = (cfg->prov_list && cfg->prov_num > 0) ? cfg->prov_list[i] : NULL;
            ESP_GOTO_ON_FALSE(agent, ESP_ERR_INVALID_ARG, err, TAG,
                              "Create failed: provisioning handle is NULL, index=%u", (unsigned)i);
            service->prov.items[i].svc = service;
            service->prov.items[i].handle = agent;
        }
    }

    esp_service_config_t base_cfg = ESP_SERVICE_CONFIG_DEFAULT();
    base_cfg.name = cfg->name ? cfg->name : DEFAULT_SERVICE_NAME;
    base_cfg.user_data = service;

    ret = esp_service_init(&service->base, &base_cfg, &s_wifi_service_ops);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "Create failed: esp_service_init failed");

    *out_service = service;
    ESP_LOGI(TAG, "Create '%s': wifi service skeleton ready", base_cfg.name);
    return ESP_OK;

err:
    if (service) {
        for (size_t i = 0; i < service->prov.num; ++i) {
            if (service->prov.items && service->prov.items[i].handle) {
                esp_wifi_service_prov_set_scan_agent(service->prov.items[i].handle, NULL);
            }
        }
        if (selector_inited && service->selector) {
            esp_wifi_service_selector_deinit(service->selector);
            service->selector = NULL;
        }
        if (service->wait_lock) {
            vSemaphoreDeleteWithCaps(service->wait_lock);
            service->wait_lock = NULL;
        }
        if (service->mode_lock) {
            vSemaphoreDeleteWithCaps(service->mode_lock);
            service->mode_lock = NULL;
        }
        heap_caps_free(service->prov.items);
        heap_caps_free(service);
    }
    return ret;
}

esp_err_t esp_wifi_service_destroy(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: service is NULL");

    esp_err_t ret = esp_service_deinit(&service->base);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy failed: esp_service_deinit returned %s", esp_err_to_name(ret));
        return ret;
    }
    heap_caps_free(service);
    ESP_LOGI(TAG, "Destroy 'wifi_service': success");
    return ESP_OK;
}

esp_err_t esp_wifi_service_get_profile_manager(esp_wifi_service_t *service, esp_wifi_service_profile_mgr_t *manager_out)
{
    ESP_RETURN_ON_FALSE(service && manager_out, ESP_ERR_INVALID_ARG, TAG,
                        "Get profile manager failed: invalid arguments");
    *manager_out = service->profile_manager;
    return ESP_OK;
}

esp_err_t esp_wifi_service_get_scan_handle(esp_wifi_service_t *service,
                                           esp_wifi_service_scan_handle_t *scan_handle_out)
{
    ESP_RETURN_ON_FALSE(service && scan_handle_out, ESP_ERR_INVALID_ARG, TAG,
                        "Get scan handle failed: invalid arguments");
    *scan_handle_out = service->scan_agent;
    return ESP_OK;
}

esp_err_t esp_wifi_service_start_provisioning(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Start provisioning failed: service is NULL");
    esp_err_t ret = wifi_service_lock_mode(service);
    if (ret != ESP_OK) {
        return ret;
    }
    wifi_service_stop_selector(service);
    esp_wifi_disconnect();
    ret = wifi_service_start_all_agents(service);
    xSemaphoreGiveRecursive(service->mode_lock);
    return ret;
}

esp_err_t esp_wifi_service_stop_provisioning(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Stop provisioning failed: service is NULL");
    esp_err_t ret = wifi_service_lock_mode(service);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = wifi_service_stop_all_agents(service);
    if (wifi_service_has_enabled_profile(service)) {
        esp_err_t selector_ret = wifi_service_start_selector(service);
        if (ret == ESP_OK) {
            ret = selector_ret;
        }
    }
    xSemaphoreGiveRecursive(service->mode_lock);
    return ret;
}

esp_err_t esp_wifi_service_is_provisioning_running(esp_wifi_service_t *service, bool *running_out)
{
    ESP_RETURN_ON_FALSE(service && running_out, ESP_ERR_INVALID_ARG, TAG,
                        "Get provisioning running state failed: invalid arguments");
    for (size_t i = 0; i < service->prov.num; ++i) {
        if (service->prov.items[i].started) {
            *running_out = true;
            return ESP_OK;
        }
    }
    *running_out = false;
    return ESP_OK;
}

static esp_err_t wifi_service_validate_connect(const esp_wifi_service_connect_cfg_t *cfg)
{
    const char *ssid = cfg->ssid;
    const char *password = cfg->password;
    const uint8_t prio = cfg->prio;
    ESP_RETURN_ON_FALSE(prio <= ESP_WIFI_SERVICE_PROFILE_PRIORITY_MAX, ESP_ERR_INVALID_ARG, TAG,
                        "Request connect failed: priority out of range");

    const size_t ssid_len = strnlen(ssid, ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 1);
    ESP_RETURN_ON_FALSE(ssid_len > 0 && ssid_len <= ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN, ESP_ERR_INVALID_ARG, TAG,
                        "Request connect failed: invalid ssid");
    if (password) {
        const size_t pass_len = strnlen(password, ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN + 1);
        ESP_RETURN_ON_FALSE(pass_len <= ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN, ESP_ERR_INVALID_ARG, TAG,
                            "Request connect failed: invalid password");
    }

    return ESP_OK;
}

static esp_err_t wifi_service_prepare_connect(esp_wifi_service_t *service, const esp_wifi_service_connect_cfg_t *cfg,
                                              const esp_wifi_service_sel_connect_t *request,
                                              esp_wifi_service_profile_t *profile)
{
    *profile = (esp_wifi_service_profile_t) {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = cfg->prio,
    };
    strlcpy(profile->ssid, cfg->ssid, sizeof(profile->ssid));
    strlcpy(profile->password, cfg->password ? cfg->password : "", sizeof(profile->password));

    esp_err_t ret = esp_wifi_service_profile_mgr_add(service->profile_manager, profile);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Request connect failed: save profile ssid='%s', err=%s", cfg->ssid, esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "Request connect: profile saved ssid='%s' priority=%u", cfg->ssid, (unsigned)cfg->prio);

    ret = wifi_service_stop_all_agents(service);
    if (ret != ESP_OK) {
        return ret;
    }

    bool preparing = false;
    ret = esp_wifi_service_selector_is_connect_preparing(service->selector, request->id, &preparing);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Request connect failed: query reservation, err=%s", esp_err_to_name(ret));
        return ret;
    }
    if (!preparing) {
        ESP_LOGW(TAG, "Request connect failed: request cancelled during preparation");
        return ESP_ERR_INVALID_STATE;
    }

    bool selector_started = false;
    ret = esp_wifi_service_selector_is_started(service->selector, &selector_started);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Request connect failed: query selector state, err=%s", esp_err_to_name(ret));
        return ret;
    }
    if (!selector_started) {
        ret = wifi_service_start_selector(service);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    return ESP_OK;
}

static esp_err_t wifi_service_submit_connect(esp_wifi_service_t *service, const esp_wifi_service_connect_cfg_t *cfg,
                                             const esp_wifi_service_sel_connect_t *request,
                                             const esp_wifi_service_profile_t *profile)
{
    const uint32_t wait_sec = cfg->wait_sec;
    const bool blocking_legacy = !request->extended && wait_sec;
    wifi_connect_waiter_t waiter = {0};

    if (!blocking_legacy) {
        esp_err_t ret = esp_wifi_service_selector_request_connect(service->selector, profile, request);
        if (ret == ESP_OK && !request->extended) {
            esp_wifi_service_selector_release_connect(service->selector, request->id);
        }
        return ret;
    }

    ESP_RETURN_ON_FALSE(service->wait_lock, ESP_ERR_INVALID_STATE, TAG,
                        "Request connect failed: wait lock is NULL");
    waiter.sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(waiter.sem, ESP_ERR_NO_MEM, TAG, "Request connect failed: no waiter semaphore");
    waiter.id = request->id;
    waiter.result = ESP_ERR_TIMEOUT;
    xSemaphoreTake(service->wait_lock, portMAX_DELAY);
    waiter.next = service->connect_waiters;
    service->connect_waiters = &waiter;
    xSemaphoreGive(service->wait_lock);

    esp_err_t ret = esp_wifi_service_selector_request_connect(service->selector, profile, request);
    if (ret != ESP_OK) {
        xSemaphoreTake(service->wait_lock, portMAX_DELAY);
        wifi_service_unlink_waiter_locked(service, &waiter);
        xSemaphoreGive(service->wait_lock);
        vSemaphoreDelete(waiter.sem);
        return ret;
    }
    esp_wifi_service_selector_release_connect(service->selector, request->id);

    /* pdMS_TO_TICKS() casts its argument to the 32-bit TickType_t before scaling, which wraps for long waits */
    const uint64_t wait_ticks64 = (uint64_t)wait_sec * (uint64_t)configTICK_RATE_HZ;
    const TickType_t wait_ticks = (wait_ticks64 >= (uint64_t)portMAX_DELAY) ? portMAX_DELAY : (TickType_t)wait_ticks64;
    const BaseType_t taken = xSemaphoreTake(waiter.sem, wait_ticks);
    xSemaphoreTake(service->wait_lock, portMAX_DELAY);
    wifi_service_unlink_waiter_locked(service, &waiter);
    const bool settled = waiter.settled;
    const esp_err_t wait_result = waiter.result;
    xSemaphoreGive(service->wait_lock);
    vSemaphoreDelete(waiter.sem);
    if (taken != pdTRUE && !settled) {
        ESP_LOGW(TAG, "Request connect timed out: ssid='%s', timeout=%" PRIu32 "s", cfg->ssid, wait_sec);
        return ESP_ERR_TIMEOUT;
    }
    if (wait_result == ESP_ERR_WIFI_PASSWORD) {
        ESP_LOGW(TAG, "Request connect failed: ssid='%s' rejected the password", cfg->ssid);
    } else if (wait_result == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Request connect cancelled: ssid='%s'", cfg->ssid);
    }
    return wait_result;
}

static esp_err_t wifi_service_request_connect(esp_wifi_service_t *service, const esp_wifi_service_connect_cfg_t *cfg,
                                              bool extended)
{
    ESP_RETURN_ON_FALSE(service && cfg && cfg->ssid && cfg->max_attempts, ESP_ERR_INVALID_ARG, TAG,
                        "Request connect failed: invalid arguments");
    ESP_RETURN_ON_FALSE(service->profile_manager && service->selector, ESP_ERR_INVALID_STATE, TAG,
                        "Request connect failed: missing profile manager or selector");
    esp_err_t ret = wifi_service_validate_connect(cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    esp_wifi_service_profile_t *profile = calloc(1, sizeof(*profile));
    ESP_RETURN_ON_FALSE(profile, ESP_ERR_NO_MEM, TAG, "Request connect failed: out of memory");
    ret = wifi_service_lock_mode(service);
    if (ret != ESP_OK) {
        free(profile);
        return ret;
    }
    esp_wifi_service_sel_connect_t request = {
        .extended = extended,
        .max_attempts = cfg->max_attempts,
        .deadline_us = extended && cfg->wait_sec ? esp_timer_get_time() + cfg->wait_sec * WIFI_SEL_US_PER_SECOND : 0,
    };
    ret = esp_wifi_service_selector_reserve_connect(service->selector, &request);
    const bool reserved = ret == ESP_OK;
    if (reserved) {
        ret = wifi_service_prepare_connect(service, cfg, &request, profile);
    }
    xSemaphoreGiveRecursive(service->mode_lock);
    if (reserved) {
        if (ret == ESP_OK) {
            ret = wifi_service_submit_connect(service, cfg, &request, profile);
        }
        esp_wifi_service_selector_release_connect(service->selector, request.id);
    }
    free(profile);
    return ret;
}

esp_err_t esp_wifi_service_request_connect(esp_wifi_service_t *service, char *ssid, char *password, uint8_t prio,
                                           uint32_t wait_sec)
{
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = ssid,
        .password = password,
        .prio = prio,
        .max_attempts = 1,
        .wait_sec = wait_sec,
    };
    return wifi_service_request_connect(service, &cfg, false);
}

esp_err_t esp_wifi_service_request_connect_ex(esp_wifi_service_t *service, const esp_wifi_service_connect_cfg_t *cfg)
{
    return wifi_service_request_connect(service, cfg, true);
}

esp_err_t esp_wifi_service_request_reeval(esp_wifi_service_t *service)
{
    ESP_RETURN_ON_FALSE(service, ESP_ERR_INVALID_ARG, TAG, "Request re-eval failed: service is NULL");
    ESP_RETURN_ON_FALSE(service->selector, ESP_ERR_INVALID_STATE, TAG, "Request re-eval failed: selector is NULL");
    esp_err_t ret = wifi_service_lock_mode(service);
    if (ret != ESP_OK) {
        return ret;
    }

    bool selector_started = false;
    ret = esp_wifi_service_selector_is_started(service->selector, &selector_started);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Request re-eval failed: query selector state, err=%s", esp_err_to_name(ret));
        goto unlock;
    }

    if (!selector_started) {
        uint8_t profile_count = 0;
        ret = esp_wifi_service_profile_mgr_count(service->profile_manager, &profile_count);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Request re-eval failed: query profile count, err=%s", esp_err_to_name(ret));
            goto unlock;
        }
        if (profile_count == 0) {
            ESP_LOGW(TAG, "Request re-eval skipped: no Wi-Fi profile");
            ret = ESP_ERR_NOT_FOUND;
            goto unlock;
        }
        ESP_LOGI(TAG, "Request re-eval: selector not started, starting with %u profile(s)", (unsigned)profile_count);
        ret = wifi_service_stop_all_agents(service);
        if (ret != ESP_OK) {
            goto unlock;
        }
        ret = wifi_service_start_selector(service);
        if (ret != ESP_OK) {
            goto unlock;
        }
    }

    ret = esp_wifi_service_selector_request_reeval(service->selector);

unlock:
    xSemaphoreGiveRecursive(service->mode_lock);
    return ret;
}
