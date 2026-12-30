/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdlib.h>

#include <string.h>

#include "esp_wifi_service_prov_http.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "nvs_flash.h"

#include "esp_service.h"
#include "esp_wifi_service.h"
#include "esp_wifi_service_profile_mgr.h"
#include "esp_wifi.h"

#include "adf_lang_core.h"
#include "adf_lang_event.h"
#include "adf_lang_wifi.h"

#define WIFI_SERVICE_NAME  "adf_lang_wifi"
#define WIFI_PROFILES_MAX  16
#define WIFI_PROFILE_PRIO  1

_Static_assert(sizeof(((adf_lang_wifi_info_t *)0)->ap_ssid) == ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 1,
               "ap_ssid size drifted from esp_wifi_service");

/**
 * @brief  Wi-Fi binding handle
 */
struct adf_lang_wifi {
    esp_wifi_service_prov_t         provision;                                        /*!< Optional SoftAP endpoint */
    char                            ssid[ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 1];  /*!< Provisioning SoftAP SSID */
    char                            password[64];                                     /*!< SoftAP password buffer */
    esp_wifi_service_t             *svc;                                              /*!< Wi-Fi service */
    esp_config_storage_t            storage;                                          /*!< Owned NVS profile storage */
    esp_wifi_service_profile_mgr_t  mgr;                                              /*!< Saved network list */

    adf_event_sub_token_t     event_sub;   /*!< Exact Event Hub subscription */
    uint32_t                  gen;         /*!< Service instance generation */
    bool                      connecting;  /*!< Blocking connect in progress */
    adf_lang_cleanup_entry_t  cleanup;     /*!< Deferred rollback entry */
};

/**
 * @brief  Accumulator passed to esp_wifi_service_profile_mgr_foreach()
 */
typedef struct {
    adf_lang_wifi_profile_t *profiles;  /*!< Caller-owned buffer */
    size_t                   capacity;  /*!< Maximum entries */
    size_t                   count;     /*!< Entries copied */
} profile_list_t;

static const char *TAG = "ADF_LANG_WIFI";

static const esp_config_storage_nvs_t s_nvs = {
    .nvs_namespace = "adf_wifi",
    .key_primary   = "pri",
    .key_backup    = "bak",
};

static void wifi_event_handler(const adf_event_t *event, void *ctx)
{
    struct adf_lang_wifi *h = (struct adf_lang_wifi *)ctx;
    if (h == NULL) {
        return;
    }
    adf_lang_wifi_evt_t type;
    uint32_t value = 0;
    char ip[sizeof("255.255.255.255")] = {0};
    switch (event->event_id) {
        case ESP_WIFI_SERVICE_EVENT_CONNECTED:
            type = ADF_LANG_WIFI_EVT_CONNECTED;
            break;
        case ESP_WIFI_SERVICE_EVENT_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *lost = event->payload;
            type = ADF_LANG_WIFI_EVT_DISCONNECTED;
            value = lost && event->payload_len >= sizeof(*lost) ? lost->reason : 0;
            break;
        }
        case ESP_WIFI_SERVICE_EVENT_STA_GOT_IP: {
            const ip_event_got_ip_t *got = event->payload;
            type = ADF_LANG_WIFI_EVT_GOT_IP;
            if (got && event->payload_len >= sizeof(*got)) {
                value = got->ip_info.ip.addr;
                snprintf(ip, sizeof(ip), IPSTR, IP2STR(&got->ip_info.ip));
            }
            break;
        }
        case ESP_WIFI_SERVICE_EVENT_STA_LOST_IP:
            type = ADF_LANG_WIFI_EVT_LOST_IP;
            break;
        case ESP_WIFI_SERVICE_EVENT_PROV_STARTED:
            type = ADF_LANG_WIFI_EVT_PROV_STARTED;
            break;
        case ESP_WIFI_SERVICE_EVENT_PROV_STOPPED:
            type = ADF_LANG_WIFI_EVT_PROV_STOPPED;
            break;
        case ESP_WIFI_SERVICE_EVENT_PROV_ERROR:
            type = ADF_LANG_WIFI_EVT_PROV_ERROR;
            break;
        default:
            return;
    }
    esp_err_t err = type == ADF_LANG_WIFI_EVT_PROV_ERROR ? ESP_FAIL : ESP_OK;
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_WIFI, h, h->gen, ADF_LANG_OP_INVALID, type, -1, err, value, ip, false);
}

static void read_ipv4(const char *key, char *out, size_t size)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey(key);
    esp_netif_ip_info_t info;
    if (netif && esp_netif_is_netif_up(netif) && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
        snprintf(out, size, IPSTR, IP2STR(&info.ip));
    }
}

static void scan_done(esp_err_t err, uint16_t count, const wifi_ap_record_t *records, void *ctx)
{
    adf_lang_wifi_handle_t h = ctx;
    for (uint16_t i = 0; err == ESP_OK && i < count && i < 10; ++i) {
        char ssid[ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 1];
        memcpy(ssid, records[i].ssid, ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN);
        ssid[ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN] = '\0';
        adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_WIFI, h, h->gen, ADF_LANG_OP_INVALID,
                              ADF_LANG_WIFI_EVT_SCAN_RESULT, records[i].primary, ESP_OK, -records[i].rssi,
                              ssid, false);
    }
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_WIFI, h, h->gen, ADF_LANG_OP_INVALID,
                          ADF_LANG_WIFI_EVT_SCAN_DONE, -1, err, count, NULL, false);
}

static bool copy_profile(const esp_wifi_service_profile_t *profile, void *ctx)
{
    profile_list_t *list = ctx;
    adf_lang_wifi_profile_t *out = &list->profiles[list->count++];
    strlcpy(out->ssid, profile->ssid, sizeof(out->ssid));
    out->enabled = (profile->flags & ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED) != 0;
    out->priority = profile->priority;
    return list->count < list->capacity;
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(wifi)

esp_err_t adf_lang_wifi_create(const adf_lang_wifi_cfg_t *cfg, adf_lang_wifi_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create failed: out is NULL");
    adf_lang_wifi_cfg_t local = ADF_LANG_WIFI_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    ESP_RETURN_ON_FALSE(local.max_profiles >= 1 && local.max_profiles <= WIFI_PROFILES_MAX, ESP_ERR_INVALID_ARG, TAG,
                        "Create failed: max_profiles %u out of 1..%d", local.max_profiles, WIFI_PROFILES_MAX);
    /* Returns ESP_OK when NVS is already initialized; a full or outdated partition is left for the app to erase */
    esp_err_t ret = nvs_flash_init();
    ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: NVS init returned %s; erase NVS and retry", esp_err_to_name(ret));

    struct adf_lang_wifi *h = calloc(1, sizeof(*h));
    ESP_RETURN_ON_FALSE(h != NULL, ESP_ERR_NO_MEM, TAG, "Create failed: no memory for handle");
    ret = adf_lang_core_acquire_publisher(ADF_LANG_EVENT_SRC_WIFI, h, &h->gen);
    if (ret != ESP_OK) {
        free(h);
        ESP_LOGE(TAG, "Create failed: acquire publisher returned %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_config_storage_init_nvs(&s_nvs, &h->storage);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: profile storage returned %s", esp_err_to_name(ret));
    esp_wifi_service_profile_mgr_cfg_t mgr_cfg = {
        .storage = h->storage,
        .max_profiles = local.max_profiles,
    };
    ret = esp_wifi_service_profile_mgr_init(&mgr_cfg, &h->mgr);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: profile manager returned %s", esp_err_to_name(ret));
    if (local.provision_password) {
#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
        size_t len = strlcpy(h->password, local.provision_password, sizeof(h->password));
        ESP_GOTO_ON_FALSE(len >= 8 && len < sizeof(h->password), ESP_ERR_INVALID_ARG, fail, TAG,
                          "SoftAP password length");
        /* Remote Wi-Fi boards have no local ESP_MAC_WIFI_SOFTAP address. */
        uint8_t mac[6];
        ret = esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
        ESP_GOTO_ON_ERROR(ret, fail, TAG, "Read board address");
        snprintf(h->ssid, sizeof(h->ssid), "ESP_SVC_%02X%02X%02X", mac[3], mac[4], mac[5]);
        esp_wifi_service_prov_http_config_t http = {
            .profile_manager = h->mgr,
            .softap = {.ssid = h->ssid, .password = h->password},
            .default_priority = WIFI_PROFILE_PRIO,
        };
        ret = esp_wifi_service_prov_http_create(&http, &h->provision);
        ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create provisioning endpoint");
#else
        ret = ESP_ERR_NOT_SUPPORTED;
        goto fail;
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE */
    }
    esp_wifi_service_config_t svc_cfg = {
        .name = WIFI_SERVICE_NAME,
        .profile_manager = h->mgr,
        .prov_list = h->provision ? &h->provision : NULL,
        .prov_num = h->provision ? 1 : 0,
        .selector_policy = NULL,
    };
    ret = esp_wifi_service_create(&svc_cfg, &h->svc);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: Wi-Fi service returned %s", esp_err_to_name(ret));
    ret = adf_lang_core_subscribe_ex(ESP_SERVICE_BASE(h->svc), wifi_event_handler, h, &h->event_sub);
    ESP_GOTO_ON_ERROR(ret, fail, TAG, "Create failed: event subscription rejected");
    *out = h;
    return ESP_OK;

fail:
    ADF_LANG_ROLLBACK_CREATE(wifi, h);
    return ret;
}

esp_err_t adf_lang_wifi_destroy(adf_lang_wifi_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy failed: handle is NULL");
    ESP_RETURN_ON_FALSE(!handle->connecting, ESP_ERR_INVALID_STATE, TAG, "Destroy failed: connect in progress");
    esp_service_t *svc = ESP_SERVICE_BASE(handle->svc);
    esp_err_t ret = adf_lang_core_teardown_subscription(svc, &handle->event_sub, handle, handle->gen);
    ESP_RETURN_ON_ERROR(ret, TAG, "Destroy failed: event subscription teardown returned %s", esp_err_to_name(ret));
    if (handle->svc != NULL) {
        /* A failed destroy retains the instance, which still borrows the profile manager
         * below: stop here so the retry finds everything alive. */
        esp_err_t dret = esp_wifi_service_destroy(handle->svc);
        ESP_RETURN_ON_ERROR(dret, TAG, "Destroy failed: Wi-Fi service returned %s", esp_err_to_name(dret));
        handle->svc = NULL;
    }
#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
    if (handle->provision) {
        esp_wifi_service_prov_http_destroy(handle->provision);
    }
    explicit_bzero(handle->password, sizeof(handle->password));
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE */
    // Scan callbacks are drained by service destruction, after the subscription barrier.
    adf_lang_event_purge_handle(handle, handle->gen);
    if (handle->mgr != NULL) {
        esp_wifi_service_profile_mgr_deinit(handle->mgr);
        handle->mgr = NULL;
    }
    if (handle->storage != NULL) {
        esp_config_storage_deinit(handle->storage);
        handle->storage = NULL;
    }
    adf_lang_core_release_publisher(ADF_LANG_EVENT_SRC_WIFI, handle);
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_wifi_destroy_abandoned(adf_lang_wifi_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Destroy abandoned failed: handle is NULL");
    if (handle->connecting) {
        ESP_LOGW(TAG, "Destroy abandoned: clearing stuck connecting flag");
        handle->connecting = false;
    }
    return adf_lang_wifi_destroy(handle);
}

esp_err_t adf_lang_wifi_start(adf_lang_wifi_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Start failed: bad handle");
    esp_err_t ret = esp_service_start(ESP_SERVICE_BASE(handle->svc));
    ESP_RETURN_ON_ERROR(ret, TAG, "Start failed: %s", esp_err_to_name(ret));
#if CONFIG_ADF_LANG_WIFI_LOW_LATENCY
    // This service exclusively owns the station driver until teardown.
    ret = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to disable modem sleep: %s", esp_err_to_name(ret));
    }
#endif  /* CONFIG_ADF_LANG_WIFI_LOW_LATENCY */
    return ESP_OK;
}

esp_err_t adf_lang_wifi_stop(adf_lang_wifi_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL, ESP_ERR_INVALID_ARG, TAG, "Stop failed: bad handle");
    return esp_service_stop(ESP_SERVICE_BASE(handle->svc));
}

esp_err_t adf_lang_wifi_get_info(adf_lang_wifi_handle_t handle, adf_lang_wifi_info_t *out)
{
    ESP_RETURN_ON_FALSE(handle && out, ESP_ERR_INVALID_ARG, TAG, "Invalid Wi-Fi query");
    *out = (adf_lang_wifi_info_t) {0};
    read_ipv4("WIFI_STA_DEF", out->ip, sizeof(out->ip));
    bool active = false;
    ESP_RETURN_ON_ERROR(adf_lang_wifi_is_provisioning(handle, &active), TAG, "Read provisioning state");
    if (active) {
        strlcpy(out->ap_ssid, handle->ssid, sizeof(out->ap_ssid));
        read_ipv4("WIFI_AP_DEF", out->ap_ip, sizeof(out->ap_ip));
    }
    return ESP_OK;
}

esp_err_t adf_lang_wifi_connect(adf_lang_wifi_handle_t handle, const char *ssid, const char *password, uint32_t wait_s)
{
    ESP_RETURN_ON_FALSE(handle != NULL && handle->svc != NULL && ssid != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Connect failed: handle or ssid is NULL");
    ESP_RETURN_ON_FALSE(!handle->connecting, ESP_ERR_INVALID_STATE, TAG, "Connect failed: connect already in progress");
    handle->connecting = true;
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = ssid,
        .password = password,
        .prio = WIFI_PROFILE_PRIO,
        .max_attempts = wait_s ? 3 : 1,
        .wait_sec = wait_s,
    };
    esp_err_t ret = esp_wifi_service_request_connect_ex(handle->svc, &cfg);
    handle->connecting = false;
    ESP_RETURN_ON_ERROR(ret, TAG, "Connect failed: %s", esp_err_to_name(ret));
    return ESP_OK;
}

esp_err_t adf_lang_wifi_scan(adf_lang_wifi_handle_t handle)
{
    if (!handle || handle->connecting) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_wifi_service_scan_handle_t scan;
    ESP_RETURN_ON_ERROR(esp_wifi_service_get_scan_handle(handle->svc, &scan), TAG, "Get scan agent");
    return esp_wifi_service_scan_request(scan, NULL, scan_done, handle);
}

esp_err_t adf_lang_wifi_profiles(adf_lang_wifi_handle_t handle, adf_lang_wifi_profile_t *profiles,
                                 size_t capacity, size_t *count)
{
    if (!handle || !profiles || !capacity || !count) {
        return ESP_ERR_INVALID_ARG;
    }
    profile_list_t list = {.profiles = profiles, .capacity = capacity};
    esp_err_t ret = esp_wifi_service_profile_mgr_foreach(handle->mgr, copy_profile, &list);
    *count = list.count;
    return ret;
}

esp_err_t adf_lang_wifi_enable_profile(adf_lang_wifi_handle_t handle, const char *ssid, bool enable)
{
    return handle ? esp_wifi_service_profile_mgr_set_enabled(handle->mgr, ssid, enable) : ESP_ERR_INVALID_STATE;
}

esp_err_t adf_lang_wifi_forget(adf_lang_wifi_handle_t handle, const char *ssid)
{
    return handle ? esp_wifi_service_profile_mgr_delete(handle->mgr, ssid) : ESP_ERR_INVALID_STATE;
}

esp_err_t adf_lang_wifi_provision(adf_lang_wifi_handle_t handle, bool enable)
{
    if (!handle || !handle->provision) {
        return ESP_ERR_INVALID_STATE;
    }
    return enable ? esp_wifi_service_start_provisioning(handle->svc) : esp_wifi_service_stop_provisioning(handle->svc);
}

esp_err_t adf_lang_wifi_request_reeval(adf_lang_wifi_handle_t handle)
{
    if (!handle || handle->connecting) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_wifi_service_request_reeval(handle->svc);
}

esp_err_t adf_lang_wifi_is_provisioning(adf_lang_wifi_handle_t handle, bool *running)
{
    return handle ? esp_wifi_service_is_provisioning_running(handle->svc, running) : ESP_ERR_INVALID_STATE;
}

void *adf_lang_wifi_native(adf_lang_wifi_handle_t handle)
{
    return handle != NULL ? handle->svc : NULL;
}

uint32_t adf_lang_wifi_get_instance_gen(adf_lang_wifi_handle_t handle)
{
    return handle != NULL ? handle->gen : 0U;
}
