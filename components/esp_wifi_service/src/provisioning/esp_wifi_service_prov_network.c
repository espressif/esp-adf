/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_prov_network.h"

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE
#include "network_provisioning/manager.h"
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP
#include "network_provisioning/scheme_softap.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP */
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
#include "network_provisioning/scheme_ble.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
#include "esp_srp.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */

static const char *TAG = "WIFI_PROV_NET";

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE

#define NET_PROV_DEFAULT_NAME      "network"
#define NET_PROV_SERVICE_PREFIX    "PROV_"
#define NET_PROV_SERVICE_NAME_MAX  16
#define NET_PROV_AP_NETIF_KEY      "WIFI_AP_DEF"
#define NET_PROV_SALT_LEN          16

#define NET_PROV_BIT_STARTED        BIT0
#define NET_PROV_BIT_GOT_IP         BIT1
#define NET_PROV_BIT_CRED_RECV      BIT2
#define NET_PROV_BIT_CRED_SUCCESS   BIT3
#define NET_PROV_BIT_CRED_FAIL      BIT4
#define NET_PROV_BIT_END            BIT5
#define NET_PROV_SM_RESET_DELAY_US  1000
#define NET_PROV_EVT_STOP_SYNC      1
#define NET_PROV_EVT_STOP_FLUSH     2
#define NET_PROV_STOP_SYNC_WAIT_MS  5000

ESP_EVENT_DEFINE_BASE(WIFI_PROV_NET_INTERNAL_EVENT);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0)
#define NET_PROV_SUPPORTS_KEEP_BLE_ON  1
#else
#define NET_PROV_SUPPORTS_KEEP_BLE_ON  0
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 4, 0) */

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#define NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA  1
#else
#define NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA  0
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0) */

/**
 * @brief  Runtime state for the network provisioning agent
 */
typedef struct {
    struct esp_wifi_service_prov_base         base;             /*!< Common provisioning base; must be first */
    esp_wifi_service_profile_mgr_t            profile_manager;  /*!< Profile manager for credential storage */
    esp_wifi_service_prov_network_scheme_t    scheme;           /*!< Selected transport scheme */
    esp_wifi_service_prov_network_security_t  security;         /*!< Selected security version */
    const char                               *pop;              /*!< PoP string for security 1 */
    const char                               *service_name;     /*!< SoftAP SSID or BLE device name */
    const char                               *service_key;      /*!< SoftAP WPA2 password */
    esp_netif_t                              *ap_netif;         /*!< AP netif created for the SoftAP scheme */
    bool                                      ap_netif_owned;   /*!< True when this agent created ap_netif */
    bool                                      keep_ble_on;      /*!< Keep BLE stack on after provisioning */
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    /** Custom 128-bit GATT service UUID */
    uint8_t  ble_service_uuid[ESP_WIFI_SERVICE_PROV_NETWORK_BLE_UUID_LEN];
    bool     has_uuid;          /*!< True when ble_service_uuid is set */
    uint8_t *ble_mfg_data;      /*!< Custom BLE manufacturer data */
    size_t   ble_mfg_data_len;  /*!< Length of ble_mfg_data in bytes */
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
    bool  ble_start_attempted;                                    /*!< True once BLE start was attempted */
#endif                                                            /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
#endif                                                            /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
    uint8_t                                   default_priority;   /*!< Default credential priority */
    /** Generated PROV_XXXXXX */
    char                                      service_name_buf[NET_PROV_SERVICE_NAME_MAX];
    char                                     *sec2_salt;          /*!< Generated or borrowed salt for security 2 */
    int                                       sec2_salt_len;      /*!< Length of sec2_salt */
    char                                     *sec2_verifier;      /*!< Generated or borrowed verifier for security 2 */
    int                                       sec2_verifier_len;  /*!< Length of sec2_verifier */
    bool                                      sec2_owned;         /*!< True when salt/verifier were generated
                                                                       and must be freed */
    EventGroupHandle_t                        events;             /*!< State-machine event bits */
    SemaphoreHandle_t                         stop_sync_sem;      /*!< Sync stop_provisioning via sys_evt */
    esp_timer_handle_t                        reset_timer;        /*!< Rearm provisioning after a failed attempt */
    atomic_int                                running;            /*!< 1 while provisioning is active */
    bool                                      mgr_live;           /*!< Manager, IP handler and SoftAP netif
                                                                       are still held */
    /** SSID from CRED_RECV */
    char                                      recv_ssid[ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 1];
    /** Password from CRED_RECV */
    char                                      recv_pass[ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN + 1];
} wifi_prov_network_t;

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
static const uint8_t s_ble_default_service_uuid[ESP_WIFI_SERVICE_PROV_NETWORK_BLE_UUID_LEN] = {
    0x07, 0xed, 0x9b, 0x2d, 0x0f, 0x06, 0x7c, 0x87,
    0x9b, 0x43, 0x43, 0x6b, 0x4d, 0x24, 0x75, 0x17,
};
/* The BLE scheme keeps this pointer for the life of the process, so the storage must outlive every agent */
static uint8_t s_ble_service_uuid[ESP_WIFI_SERVICE_PROV_NETWORK_BLE_UUID_LEN];
/* The BLE scheme allocates a new copy on every set and never frees the previous one, so record what it holds */
static uint8_t *s_ble_mfg_data;
static size_t s_ble_mfg_data_len;
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
/* IDF < 6.0 protocomm frees custom_manufacturer_data on stop while scheme_ble keeps the dangling pointer */
static bool s_ble_mfg_data_consumed;
#endif  /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */

static void net_reset_sm_timer_cb(void *arg)
{
    wifi_prov_network_t *prov = (wifi_prov_network_t *)arg;
    if (!prov || !atomic_load(&prov->running)) {
        return;
    }
    esp_err_t ret = network_prov_mgr_reset_wifi_sm_state_on_failure();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Reset provisioning state after failure failed: %s", esp_err_to_name(ret));
        return;
    }
    ESP_LOGI(TAG, "Provisioning state reset after a failed attempt");
}

static void net_schedule_sm_reset(wifi_prov_network_t *prov)
{
    if (!prov->reset_timer) {
        return;
    }
    esp_err_t stop_ret = esp_timer_stop(prov->reset_timer);
    if (stop_ret != ESP_OK && stop_ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Stop reset timer failed: %s", esp_err_to_name(stop_ret));
    }
    esp_err_t ret = esp_timer_start_once(prov->reset_timer, NET_PROV_SM_RESET_DELAY_US);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Schedule provisioning reset failed: %s", esp_err_to_name(ret));
    }
}

static void net_event_handler(void *user_data, network_prov_cb_event_t event, void *event_data)
{
    wifi_prov_network_t *prov = (wifi_prov_network_t *)user_data;
    if (!prov) {
        return;
    }

    switch (event) {
        case NETWORK_PROV_START:
            atomic_store(&prov->running, 1);
            xEventGroupSetBits(prov->events, NET_PROV_BIT_STARTED);
            esp_wifi_service_prov_dispatch_event(&prov->base, ESP_WIFI_SERVICE_PROV_EVT_STARTED, NULL);
            break;

        case NETWORK_PROV_SET_WIFI_STA_CONFIG: {
            wifi_config_t *cfg = (wifi_config_t *)event_data;
            if (cfg) {
                esp_wifi_service_prov_event_t evt = {
                    .name = prov->base.name,
                    .data.sta_config = {.config = cfg},
                };
                esp_wifi_service_prov_dispatch_event(&prov->base, ESP_WIFI_SERVICE_PROV_EVT_STA_CONFIG, &evt);
            }
            break;
        }

        case NETWORK_PROV_WIFI_CRED_RECV: {
            wifi_sta_config_t *sta = (wifi_sta_config_t *)event_data;
            if (sta) {
                memset(prov->recv_ssid, 0, sizeof(prov->recv_ssid));
                memset(prov->recv_pass, 0, sizeof(prov->recv_pass));
                memcpy(prov->recv_ssid, sta->ssid, strnlen((const char *)sta->ssid, sizeof(sta->ssid)));
                memcpy(prov->recv_pass, sta->password, strnlen((const char *)sta->password, sizeof(sta->password)));
                xEventGroupSetBits(prov->events, NET_PROV_BIT_CRED_RECV);
            }
            break;
        }

        case NETWORK_PROV_WIFI_CRED_SUCCESS: {
            xEventGroupSetBits(prov->events, NET_PROV_BIT_CRED_SUCCESS);
            if (prov->profile_manager && (xEventGroupGetBits(prov->events) & NET_PROV_BIT_CRED_RECV)) {
                esp_wifi_service_profile_t profile = {
                    .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
                    .priority = prov->default_priority,
                };
                strlcpy(profile.ssid, prov->recv_ssid, sizeof(profile.ssid));
                strlcpy(profile.password, prov->recv_pass, sizeof(profile.password));
                esp_err_t add_ret = esp_wifi_service_profile_mgr_add(prov->profile_manager, &profile);
                if (add_ret != ESP_OK) {
                    ESP_LOGE(TAG, "Profile add failed: ssid='%s' err=%s", prov->recv_ssid, esp_err_to_name(add_ret));
                } else {
                    esp_wifi_service_profile_mgr_set_last_working(prov->profile_manager, prov->recv_ssid);
                }
            }
            esp_wifi_service_prov_event_t evt = {
                .name = prov->base.name,
                .data.credential = {
                    .ssid = prov->recv_ssid,
                    .password = prov->recv_pass,
                    .priority = prov->default_priority,
                },
            };
            esp_wifi_service_prov_dispatch_event(&prov->base, ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED, &evt);
            break;
        }

        case NETWORK_PROV_WIFI_CRED_FAIL: {
            network_prov_wifi_sta_fail_reason_t *reason = (network_prov_wifi_sta_fail_reason_t *)event_data;
            esp_wifi_service_prov_error_type_t err_type = ESP_WIFI_SERVICE_PROV_ERR_APPLY_FAILED;
            if (reason && *reason == NETWORK_PROV_WIFI_STA_AUTH_ERROR) {
                err_type = ESP_WIFI_SERVICE_PROV_ERR_INVALID_CREDENTIAL;
            }
            esp_wifi_service_prov_event_t evt = {
                .name = prov->base.name,
                .data.error = {
                    .type = err_type,
                    .err_code = reason ? (esp_err_t)*reason : ESP_FAIL,
                    .err_msg = "Network provisioning Wi-Fi connection failed",
                },
            };
            xEventGroupSetBits(prov->events, NET_PROV_BIT_CRED_FAIL);
            esp_wifi_service_prov_dispatch_event(&prov->base, ESP_WIFI_SERVICE_PROV_EVT_ERROR, &evt);
            /* The manager stays in FAIL and rejects another apply until this reset.
             * Defer it: this callback runs while the manager lock is held. */
            net_schedule_sm_reset(prov);
            break;
        }

        case NETWORK_PROV_END:
            xEventGroupSetBits(prov->events, NET_PROV_BIT_END);
            esp_wifi_service_prov_dispatch_event(&prov->base, ESP_WIFI_SERVICE_PROV_EVT_STOPPED, NULL);
            atomic_store(&prov->running, 0);
            break;

        default:
            break;
    }
}

static void net_ip_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    wifi_prov_network_t *prov = (wifi_prov_network_t *)arg;
    if (!prov || id != IP_EVENT_STA_GOT_IP) {
        return;
    }
    xEventGroupSetBits(prov->events, NET_PROV_BIT_GOT_IP);
}

static esp_err_t net_build_service_name(wifi_prov_network_t *prov)
{
    if (prov->service_name) {
        return ESP_OK;
    }
    uint8_t mac[6] = {0};
    esp_err_t ret = esp_wifi_get_mac(WIFI_IF_STA, mac);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get STA MAC failed: %s", esp_err_to_name(ret));
        return ret;
    }
    snprintf(prov->service_name_buf, sizeof(prov->service_name_buf), "%s%02X%02X%02X",
             NET_PROV_SERVICE_PREFIX, mac[3], mac[4], mac[5]);
    prov->service_name = prov->service_name_buf;
    return ESP_OK;
}

static esp_err_t net_prepare_sec2(wifi_prov_network_t *prov, const esp_wifi_service_prov_network_config_t *cfg)
{
    if (cfg->sec2.sec2_username) {
        const char *username = cfg->sec2.sec2_username;
        const char *password = cfg->sec2.sec2_password ? cfg->sec2.sec2_password : "";
        int ulen = (int)strlen(username);
        int plen = (int)strlen(password);
        esp_err_t ret = esp_srp_gen_salt_verifier(username, ulen, password, plen,
                                                  &prov->sec2_salt, NET_PROV_SALT_LEN,
                                                  &prov->sec2_verifier, &prov->sec2_verifier_len);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SRP salt/verifier generation failed: %s", esp_err_to_name(ret));
            return ret;
        }
        prov->sec2_owned = true;
        prov->sec2_salt_len = NET_PROV_SALT_LEN;
    } else {
        prov->sec2_salt = (char *)cfg->sec2.sec2_salt;
        prov->sec2_salt_len = cfg->sec2.sec2_salt_len;
        prov->sec2_verifier = (char *)cfg->sec2.sec2_verifier;
        prov->sec2_verifier_len = cfg->sec2.sec2_verifier_len;
        prov->sec2_owned = false;
    }
    return ESP_OK;
}

static esp_err_t net_map_security(esp_wifi_service_prov_network_security_t security, network_prov_security_t *out)
{
    switch (security) {
#if CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0
        case ESP_WIFI_SERVICE_PROV_NETWORK_SEC_0:
            *out = NETWORK_PROV_SECURITY_0;
            return ESP_OK;
#endif  /* CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0 */
#if CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
        case ESP_WIFI_SERVICE_PROV_NETWORK_SEC_1:
            *out = NETWORK_PROV_SECURITY_1;
            return ESP_OK;
#endif  /* CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1 */
        case ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2:
            *out = NETWORK_PROV_SECURITY_2;
            return ESP_OK;
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
}

static esp_err_t net_prepare_softap_netif(wifi_prov_network_t *prov)
{
    if (prov->scheme != ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP) {
        return ESP_OK;
    }
    if (esp_netif_get_handle_from_ifkey(NET_PROV_AP_NETIF_KEY)) {
        return ESP_OK;
    }
    esp_netif_t *netif = esp_netif_create_default_wifi_ap();
    if (!netif) {
        ESP_LOGE(TAG, "Create default Wi-Fi AP netif failed");
        return ESP_FAIL;
    }
    prov->ap_netif = netif;
    prov->ap_netif_owned = true;
    return ESP_OK;
}

static void net_release_softap_netif(wifi_prov_network_t *prov)
{
    if (!prov->ap_netif_owned) {
        return;
    }
    esp_netif_destroy_default_wifi(prov->ap_netif);
    prov->ap_netif = NULL;
    prov->ap_netif_owned = false;
}

static void net_stop_sync_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    SemaphoreHandle_t *done = (SemaphoreHandle_t *)data;
    if (id == NET_PROV_EVT_STOP_SYNC) {
        network_prov_mgr_stop_provisioning();
    }
    if (done && *done) {
        xSemaphoreGive(*done);
    }
}

/* Upstream network_prov_mgr_stop_provisioning() holds prov_ctx_lock across
 * esp_event_handler_unregister(), which inverts lock order with
 * network_prov_mgr_event_handler_internal() running on sys_evt. Run it on
 * sys_evt so both paths never execute concurrently. */
static void net_stop_provisioning_serialized(wifi_prov_network_t *prov)
{
    TaskHandle_t sys_evt = xTaskGetHandle("sys_evt");
    if (sys_evt == NULL || sys_evt == xTaskGetCurrentTaskHandle() || prov->stop_sync_sem == NULL) {
        network_prov_mgr_stop_provisioning();
        return;
    }

    esp_event_handler_instance_t inst = NULL;
    if (esp_event_handler_instance_register(WIFI_PROV_NET_INTERNAL_EVENT, ESP_EVENT_ANY_ID,
                                            net_stop_sync_handler, NULL, &inst) != ESP_OK) {
        network_prov_mgr_stop_provisioning();
        return;
    }

    xSemaphoreTake(prov->stop_sync_sem, 0);
    if (esp_event_post(WIFI_PROV_NET_INTERNAL_EVENT, NET_PROV_EVT_STOP_SYNC,
                       &prov->stop_sync_sem, sizeof(prov->stop_sync_sem),
                       pdMS_TO_TICKS(NET_PROV_STOP_SYNC_WAIT_MS)) == ESP_OK) {
        while (xSemaphoreTake(prov->stop_sync_sem, pdMS_TO_TICKS(NET_PROV_STOP_SYNC_WAIT_MS)) != pdTRUE) {
            ESP_LOGW(TAG, "Still waiting for network provisioning stop on sys_evt");
        }
        /* Flush deferred esp_event_handler_cleanup events queued by stop on sys_evt */
        if (esp_event_post(WIFI_PROV_NET_INTERNAL_EVENT, NET_PROV_EVT_STOP_FLUSH,
                           &prov->stop_sync_sem, sizeof(prov->stop_sync_sem),
                           pdMS_TO_TICKS(NET_PROV_STOP_SYNC_WAIT_MS)) == ESP_OK) {
            while (xSemaphoreTake(prov->stop_sync_sem, pdMS_TO_TICKS(NET_PROV_STOP_SYNC_WAIT_MS)) != pdTRUE) {
                ESP_LOGW(TAG, "Still waiting for network provisioning cleanup flush on sys_evt");
            }
        } else {
            ESP_LOGW(TAG, "Post stop flush event failed");
        }
    } else {
        ESP_LOGW(TAG, "Post stop sync event failed, stopping network provisioning directly");
        network_prov_mgr_stop_provisioning();
    }
    esp_event_handler_instance_unregister(WIFI_PROV_NET_INTERNAL_EVENT, ESP_EVENT_ANY_ID, inst);
}

static void net_release_runtime(wifi_prov_network_t *prov)
{
    if (prov->reset_timer) {
        esp_err_t stop_ret = esp_timer_stop(prov->reset_timer);
        if (stop_ret != ESP_OK && stop_ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Stop reset timer failed: %s", esp_err_to_name(stop_ret));
        }
    }
    net_stop_provisioning_serialized(prov);
    network_prov_mgr_wait();
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ip_handler);
    network_prov_mgr_deinit();
    net_release_softap_netif(prov);
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE && !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
    if (prov->ble_start_attempted) {
        if (s_ble_mfg_data) {
            s_ble_mfg_data_consumed = true;
        }
        prov->ble_start_attempted = false;
    }
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE && !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
    prov->mgr_live = false;
}

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
static bool net_ble_mfg_data_applied(const wifi_prov_network_t *prov)
{
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
    if (s_ble_mfg_data_consumed) {
        return false;
    }
#endif  /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
    if (!s_ble_mfg_data || s_ble_mfg_data_len != prov->ble_mfg_data_len) {
        return false;
    }
    return memcmp(s_ble_mfg_data, prov->ble_mfg_data, s_ble_mfg_data_len) == 0;
}

static esp_err_t net_ble_apply_mfg_data(const uint8_t *data, size_t len)
{
    uint8_t *applied = heap_caps_malloc_prefer(len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (!applied) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(applied, data, len);
    esp_err_t ret = network_prov_scheme_ble_set_mfg_data((uint8_t *)data, (ssize_t)len);
    if (ret != ESP_OK) {
        heap_caps_free(applied);
        if (ret == ESP_ERR_NO_MEM) {
            /* network_provisioning 1.5.0 assigns custom_manufacturer_data from malloc before the NULL check,
             * so a failed set drops the previous library data. */
            heap_caps_free(s_ble_mfg_data);
            s_ble_mfg_data = NULL;
            s_ble_mfg_data_len = 0;
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
            s_ble_mfg_data_consumed = false;
#endif  /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
        }
        return ret;
    }
    heap_caps_free(s_ble_mfg_data);
    s_ble_mfg_data = applied;
    s_ble_mfg_data_len = len;
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
    s_ble_mfg_data_consumed = false;
#endif  /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
    return ESP_OK;
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */

static esp_err_t net_start(esp_wifi_service_prov_t handle)
{
    wifi_prov_network_t *prov = (wifi_prov_network_t *)handle;
    ESP_RETURN_ON_FALSE(prov, ESP_ERR_INVALID_ARG, TAG, "Start failed: invalid handle");

    esp_err_t ret = net_build_service_name(prov);
    if (ret != ESP_OK) {
        return ret;
    }

    network_prov_mgr_config_t mgr_cfg = {
        .scheme_event_handler = NETWORK_PROV_EVENT_HANDLER_NONE,
        .app_event_handler = {
            .event_cb = net_event_handler,
            .user_data = prov,
        },
    };
    if (prov->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP) {
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP
        mgr_cfg.scheme = network_prov_scheme_softap;
#else
        ESP_LOGE(TAG, "Start failed: SoftAP scheme not compiled");
        return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP */
    } else {
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
        mgr_cfg.scheme = network_prov_scheme_ble;
        if (prov->keep_ble_on) {
#if NET_PROV_SUPPORTS_KEEP_BLE_ON
            network_prov_mgr_keep_ble_on(1);
#endif  /* NET_PROV_SUPPORTS_KEEP_BLE_ON */
        }
#else
        ESP_LOGE(TAG, "Start failed: BLE scheme not compiled");
        return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
    }

    network_prov_security_t sec;
    ret = net_map_security(prov->security, &sec);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: security version not compiled");
        return ret;
    }

    if (prov->mgr_live) {
        net_release_runtime(prov);
    }

    ret = network_prov_mgr_init(mgr_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Manager init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    prov->mgr_live = true;

    ret = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, net_ip_handler, prov);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "IP handler register failed: %s", esp_err_to_name(ret));
        net_release_runtime(prov);
        return ret;
    }

    const void *sec_params = NULL;
    network_prov_security2_params_t sec2_params = {0};
#if CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
    if (sec == NETWORK_PROV_SECURITY_1) {
        sec_params = (const void *)prov->pop;
    } else
#endif  /* CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1 */
        if (sec == NETWORK_PROV_SECURITY_2) {
            sec2_params.salt = prov->sec2_salt;
            sec2_params.salt_len = (uint16_t)prov->sec2_salt_len;
            sec2_params.verifier = prov->sec2_verifier;
            sec2_params.verifier_len = (uint16_t)prov->sec2_verifier_len;
            sec_params = &sec2_params;
        }

    ret = net_prepare_softap_netif(prov);
    if (ret != ESP_OK) {
        net_release_runtime(prov);
        return ret;
    }

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    if (prov->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE) {
        memcpy(s_ble_service_uuid, prov->has_uuid ? prov->ble_service_uuid : s_ble_default_service_uuid,
               sizeof(s_ble_service_uuid));
        ret = network_prov_scheme_ble_set_service_uuid(s_ble_service_uuid);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Set BLE service UUID failed: %s", esp_err_to_name(ret));
            net_release_runtime(prov);
            return ret;
        }
        if (prov->ble_mfg_data && !net_ble_mfg_data_applied(prov)) {
            ret = net_ble_apply_mfg_data(prov->ble_mfg_data, prov->ble_mfg_data_len);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Set BLE mfg data failed: %s", esp_err_to_name(ret));
                net_release_runtime(prov);
                return ret;
            }
        }
#if !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA
        else if (!prov->ble_mfg_data && s_ble_mfg_data && s_ble_mfg_data_consumed) {
            ret = net_ble_apply_mfg_data(s_ble_mfg_data, s_ble_mfg_data_len);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Refresh BLE mfg data failed: %s", esp_err_to_name(ret));
                net_release_runtime(prov);
                return ret;
            }
        }
        prov->ble_start_attempted = true;
#endif  /* !NET_PROV_PROTOCOMM_COPIES_BLE_MFG_DATA */
    }
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */

    ret = network_prov_mgr_start_provisioning(sec, sec_params, prov->service_name, prov->service_key);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start provisioning failed: %s", esp_err_to_name(ret));
        net_release_runtime(prov);
        return ret;
    }

    return ESP_OK;
}

static esp_err_t net_stop(esp_wifi_service_prov_t handle)
{
    wifi_prov_network_t *prov = (wifi_prov_network_t *)handle;
    ESP_RETURN_ON_FALSE(prov, ESP_ERR_INVALID_ARG, TAG, "Stop failed: invalid handle");

    if (prov->mgr_live) {
        net_release_runtime(prov);
    }
    atomic_store(&prov->running, 0);
    return ESP_OK;
}

static esp_err_t net_send(esp_wifi_service_prov_t handle, const uint8_t *data, uint32_t data_len)
{
    (void)handle;
    (void)data;
    (void)data_len;
    return ESP_ERR_NOT_SUPPORTED;
}

static const esp_wifi_service_prov_ops_t s_net_ops = {
    .start = net_start,
    .stop  = net_stop,
    .send  = net_send,
};

esp_err_t esp_wifi_service_prov_network_create(const esp_wifi_service_prov_network_config_t *config,
                                               esp_wifi_service_prov_t *out_prov)
{
    ESP_RETURN_ON_FALSE(config && out_prov, ESP_ERR_INVALID_ARG, TAG, "Create failed: invalid arguments");
    ESP_RETURN_ON_FALSE(config->profile_manager, ESP_ERR_INVALID_ARG, TAG, "Create failed: profile manager is NULL");

    if (config->scheme != ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP
        && config->scheme != ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE) {
        ESP_LOGE(TAG, "Create failed: invalid scheme %d", config->scheme);
        return ESP_ERR_INVALID_ARG;
    }
    if (config->security != ESP_WIFI_SERVICE_PROV_NETWORK_SEC_0
        && config->security != ESP_WIFI_SERVICE_PROV_NETWORK_SEC_1
        && config->security != ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2) {
        ESP_LOGE(TAG, "Create failed: invalid security version %d", config->security);
        return ESP_ERR_INVALID_ARG;
    }

#if !CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP
    if (config->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP) {
        ESP_LOGE(TAG, "Create failed: SoftAP scheme not compiled");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP */
#if !CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    if (config->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE) {
        ESP_LOGE(TAG, "Create failed: BLE scheme not compiled");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
#if !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0
    if (config->security == ESP_WIFI_SERVICE_PROV_NETWORK_SEC_0) {
        ESP_LOGE(TAG, "Create failed: security version 0 is not compiled");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0 */
#if !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
    if (config->security == ESP_WIFI_SERVICE_PROV_NETWORK_SEC_1) {
        ESP_LOGE(TAG, "Create failed: security version 1 is not compiled");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1 */
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    if (config->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
        && ((config->ble.mfg_data && config->ble.mfg_data_len == 0)
            || (!config->ble.mfg_data && config->ble.mfg_data_len > 0))) {
        ESP_LOGE(TAG, "Create failed: BLE mfg_data and mfg_data_len do not match");
        return ESP_ERR_INVALID_ARG;
    }
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */

    wifi_prov_network_t *prov = calloc(1, sizeof(wifi_prov_network_t));
    ESP_RETURN_ON_FALSE(prov, ESP_ERR_NO_MEM, TAG, "Create failed: out of memory");

    prov->profile_manager = config->profile_manager;
    prov->scheme = config->scheme;
    prov->security = config->security;
    prov->pop = config->pop;
    prov->service_name = config->service_name;
    prov->service_key = config->service_key;
    prov->keep_ble_on = config->keep_ble_on;
    prov->default_priority = config->default_priority;
    atomic_init(&prov->running, 0);

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    if (config->scheme == ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE) {
        if (config->ble.service_uuid) {
            memcpy(prov->ble_service_uuid, config->ble.service_uuid, sizeof(prov->ble_service_uuid));
            prov->has_uuid = true;
        }
        if (config->ble.mfg_data) {
            prov->ble_mfg_data = malloc(config->ble.mfg_data_len);
            if (!prov->ble_mfg_data) {
                ESP_LOGE(TAG, "Create failed: BLE mfg_data allocation failed");
                free(prov);
                return ESP_ERR_NO_MEM;
            }
            memcpy(prov->ble_mfg_data, config->ble.mfg_data, config->ble.mfg_data_len);
            prov->ble_mfg_data_len = config->ble.mfg_data_len;
        }
    }
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */

    if (config->security == ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2) {
        esp_err_t ret = net_prepare_sec2(prov, config);
        if (ret != ESP_OK) {
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
            free(prov->ble_mfg_data);
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
            free(prov);
            return ret;
        }
    }

    prov->events = xEventGroupCreate();
    prov->stop_sync_sem = xSemaphoreCreateBinary();
    if (!prov->events || !prov->stop_sync_sem) {
        ESP_LOGE(TAG, "Create failed: synchronization primitive allocation failed");
        if (prov->stop_sync_sem) {
            vSemaphoreDelete(prov->stop_sync_sem);
        }
        if (prov->events) {
            vEventGroupDelete(prov->events);
        }
        if (prov->sec2_owned) {
            free(prov->sec2_salt);
            free(prov->sec2_verifier);
        }
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
        free(prov->ble_mfg_data);
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
        free(prov);
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = net_reset_sm_timer_cb,
        .arg = prov,
        .name = "net_prov_sm_reset",
    };
    esp_err_t timer_ret = esp_timer_create(&timer_args, &prov->reset_timer);
    if (timer_ret != ESP_OK) {
        ESP_LOGE(TAG, "Create failed: reset timer: %s", esp_err_to_name(timer_ret));
        vSemaphoreDelete(prov->stop_sync_sem);
        vEventGroupDelete(prov->events);
        if (prov->sec2_owned) {
            free(prov->sec2_salt);
            free(prov->sec2_verifier);
        }
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
        free(prov->ble_mfg_data);
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
        free(prov);
        return timer_ret;
    }

    const esp_wifi_service_prov_config_t base_cfg = {
        .name = config->name ? config->name : NET_PROV_DEFAULT_NAME,
        .ops = &s_net_ops,
        .default_priority = config->default_priority,
    };
    esp_err_t ret = esp_wifi_service_prov_init(&prov->base, &base_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Base init failed: %s", esp_err_to_name(ret));
        esp_timer_delete(prov->reset_timer);
        vSemaphoreDelete(prov->stop_sync_sem);
        vEventGroupDelete(prov->events);
        if (prov->sec2_owned) {
            free(prov->sec2_salt);
            free(prov->sec2_verifier);
        }
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
        free(prov->ble_mfg_data);
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
        free(prov);
        return ret;
    }

    *out_prov = &prov->base;
    ESP_LOGI(TAG, "Create '%s': scheme=%d security=%d", prov->base.name, prov->scheme, prov->security);
    return ESP_OK;
}

esp_err_t esp_wifi_service_prov_network_destroy(esp_wifi_service_prov_t prov_handle)
{
    ESP_RETURN_ON_FALSE(prov_handle, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: invalid handle");
    wifi_prov_network_t *prov = (wifi_prov_network_t *)prov_handle;

    if (atomic_load(&prov->running)) {
        ESP_LOGE(TAG, "Destroy failed: manager still running");
        return ESP_ERR_INVALID_STATE;
    }

    if (prov->mgr_live) {
        net_release_runtime(prov);
    }

    if (prov->reset_timer) {
        esp_err_t stop_ret = esp_timer_stop(prov->reset_timer);
        if (stop_ret != ESP_OK && stop_ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "Destroy failed: stop reset timer %s", esp_err_to_name(stop_ret));
            return stop_ret;
        }
        esp_err_t del_ret = esp_timer_delete(prov->reset_timer);
        if (del_ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy failed: delete reset timer %s", esp_err_to_name(del_ret));
            return del_ret;
        }
        prov->reset_timer = NULL;
    }

    esp_wifi_service_prov_deinit(&prov->base);
    if (prov->stop_sync_sem) {
        vSemaphoreDelete(prov->stop_sync_sem);
    }
    if (prov->events) {
        vEventGroupDelete(prov->events);
    }
    if (prov->sec2_owned) {
        free(prov->sec2_salt);
        free(prov->sec2_verifier);
    }
#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
    free(prov->ble_mfg_data);
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
    free(prov);
    return ESP_OK;
}

#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */
