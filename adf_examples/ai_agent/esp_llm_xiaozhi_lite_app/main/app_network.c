/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "sdkconfig.h"

#ifdef CONFIG_XIAOZHI_LITE_HTTP_PROV
#include "esp_wifi_service_prov_http.h"
#endif  /* CONFIG_XIAOZHI_LITE_HTTP_PROV */

#include "app_priv.h"

#define APP_WIFI_PROFILES   (3U)
#define APP_WIFI_PRIORITY   (5U)
#define APP_MAC_BYTES       (6U)
#define APP_SOFTAP_CLIENTS  (2U)

static const char *const TAG = "XZ_NETWORK";

static void network_event(const adf_event_t *event, void *ctx)
{
    app_t *app = ctx;
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(app->events, APP_NET_READY);
    }
}

esp_err_t app_network_start(app_t *app)
{
    if (app == NULL) {
        ESP_LOGE(TAG, "Start network failed: argument is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    app_network_t *network = &app->network;
    static const esp_config_storage_nvs_t nvs = {
        .nvs_namespace = "xz_wifi",
        .key_primary = "prof_p",
        .key_backup = "prof_b",
    };
    esp_err_t ret = esp_config_storage_init_nvs(&nvs, &network->storage);
    if (ret != ESP_OK) {
        return ret;  /* Storage already logged. */
    }
    esp_wifi_service_profile_mgr_cfg_t profiles = {
        .max_profiles = APP_WIFI_PROFILES,
        .storage = network->storage,
    };
    ret = esp_wifi_service_profile_mgr_init(&profiles, &network->profiles);
    if (ret != ESP_OK) {
        goto fail;  /* Profile manager already logged. */
    }
    uint8_t count = 0;
    ret = esp_wifi_service_profile_mgr_count(network->profiles, &count);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Count Wi-Fi profiles failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    bool provision = CONFIG_XIAOZHI_LITE_WIFI_SSID[0] == '\0' && count == 0;
#ifdef CONFIG_XIAOZHI_LITE_HTTP_PROV
    {
        uint8_t mac[APP_MAC_BYTES];
        ret = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Create provisioning failed: cannot read MAC");
            goto fail;
        }
        snprintf(network->ap_ssid, sizeof(network->ap_ssid), "Xiaozhi-%02X%02X", mac[4], mac[5]);
        esp_wifi_service_prov_http_config_t cfg = {
            .name = "xz_lite_provision",
            .profile_manager = network->profiles,
            .softap = {.ssid = network->ap_ssid, .password = "", .max_connection = APP_SOFTAP_CLIENTS},
            .default_priority = APP_WIFI_PRIORITY,
        };
        ret = esp_wifi_service_prov_http_create(&cfg, &network->provisioning);
        if (ret != ESP_OK) {
            goto fail;  /* Provisioning already logged. */
        }
    }
#else
    if (provision) {
        ESP_LOGE(TAG, "Connect Wi-Fi failed: configure an SSID or enable HTTP provisioning");
        ret = ESP_ERR_NOT_FOUND;
        goto fail;
    }
#endif  /* CONFIG_XIAOZHI_LITE_HTTP_PROV */
    app_ui_set(app, "连接 Wi-Fi…", "neutral", "");
    esp_wifi_service_config_t cfg = {
        .name = "xiaozhi_lite_wifi",
        .profile_manager = network->profiles,
        .prov_list = network->provisioning != NULL ? &network->provisioning : NULL,
        .prov_num = network->provisioning != NULL ? 1 : 0,
    };
    ret = esp_wifi_service_create(&cfg, &network->service);
    if (ret != ESP_OK) {
        goto fail;  /* Wi-Fi service already logged. */
    }
    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.handler = network_event;
    sub.handler_ctx = app;
    ret = esp_service_event_subscribe(ESP_SERVICE_BASE(network->service), &sub);
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(network->service));
    }
    if (ret != ESP_OK) {
        goto fail;  /* Service already logged. */
    }
    if (CONFIG_XIAOZHI_LITE_WIFI_SSID[0] != '\0') {
        ret = esp_wifi_service_request_connect(network->service, CONFIG_XIAOZHI_LITE_WIFI_SSID,
                                               CONFIG_XIAOZHI_LITE_WIFI_PASSWORD, APP_WIFI_PRIORITY, 0);
    } else {
        ret = esp_wifi_service_request_reeval(network->service);
        if (provision && ret == ESP_ERR_NOT_FOUND) {
            ret = ESP_OK;
            ESP_LOGI(TAG, "Start 'provision': %s at http://192.168.4.1", network->ap_ssid);
            app_ui_set(app, "配网模式", "gear", "连接 Xiaozhi 热点，打开 192.168.4.1");
            (void)app_prompt(app, "wificonfig.ogg");
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Connect Wi-Fi failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(app->events, APP_NET_READY | APP_CONFIG_REQUEST,
                                               pdFALSE, pdFALSE, pdMS_TO_TICKS(APP_POLL_MS));
        if ((bits & APP_NET_READY) != 0) {
            break;
        }
        if ((bits & APP_CONFIG_REQUEST) != 0) {
            xEventGroupClearBits(app->events, APP_CONFIG_REQUEST);
#ifdef CONFIG_XIAOZHI_LITE_HTTP_PROV
            ret = esp_wifi_service_start_provisioning(network->service);
            if (ret != ESP_OK) {
                goto fail;  /* Wi-Fi service already logged. */
            }
            app_ui_set(app, "配网模式", "gear", "连接 Xiaozhi 热点，打开 192.168.4.1");
            (void)app_prompt(app, "wificonfig.ogg");
#endif  /* CONFIG_XIAOZHI_LITE_HTTP_PROV */
        }
    }
    bool running = false;
    ret = esp_wifi_service_is_provisioning_running(network->service, &running);
    if (ret == ESP_OK && running) {
        ret = esp_wifi_service_stop_provisioning(network->service);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop provisioning failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL) {
        ret = esp_netif_set_default_netif(sta);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Set default network failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    ESP_LOGI(TAG, "Start 'network': connected");
    return ESP_OK;

fail:
    (void)app_network_stop(app);
    return ret;
}

esp_err_t app_network_stop(app_t *app)
{
    if (app == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    app_network_t *network = &app->network;
    esp_err_t result = ESP_OK;
    if (network->service != NULL) {
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(network->service), NULL, ADF_EVENT_ANY_ID);
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(network->service));
        if (result == ESP_OK && ret != ESP_OK) {
            result = ret;
        }
        ret = esp_wifi_service_destroy(network->service);
        if (ret != ESP_OK) {
            if (result == ESP_OK) {
                result = ret;
            }
            ESP_LOGE(TAG, "Destroy Wi-Fi service failed: %s; retaining network dependencies",
                     esp_err_to_name(ret));
            return result;
        }
        network->service = NULL;
    }
#ifdef CONFIG_XIAOZHI_LITE_HTTP_PROV
    if (network->provisioning != NULL) {
        esp_wifi_service_prov_http_destroy(network->provisioning);
        network->provisioning = NULL;
    }
#endif  /* CONFIG_XIAOZHI_LITE_HTTP_PROV */
    if (network->profiles != NULL) {
        esp_wifi_service_profile_mgr_deinit(network->profiles);
        network->profiles = NULL;
    }
    if (network->storage != NULL) {
        esp_config_storage_deinit(network->storage);
        network->storage = NULL;
    }
    return result;
}
