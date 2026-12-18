/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "adf_event_hub.h"
#include "esp_config_storage.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_spiffs.h"
#include "esp_service.h"
#include "esp_wifi.h"
#include "esp_wifi_service.h"
#include "nvs_flash.h"

#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
#include "esp_mac.h"
#include "esp_wifi_service_prov_http.h"
#include "soc/soc_caps.h"
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */

#include "app_agent.h"
#include "xiaozhi_app_display.h"
#include "app_xiaozhi_flow.h"
#include "app_xiaozhi_ota.h"
#include "app_xiaozhi_strings.h"

#define APP_WIFI_PROFILE_COUNT     3
#define APP_WIFI_PROFILE_PRIORITY  5
#define APP_WIFI_GOT_IP_BIT        BIT0

static const char *TAG = "APP_MAIN";

typedef struct {
    esp_config_storage_t            storage;
    esp_wifi_service_profile_mgr_t  profile_manager;
    esp_wifi_service_t             *wifi;
#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
    esp_wifi_service_prov_t  http_prov;
    char                     ap_ssid[32];
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */
    EventGroupHandle_t    net_events;
    esp_player_service_t *prompt_player;
} app_network_t;

static void mark_sta_got_ip(app_network_t *network)
{
    if (network != NULL && network->net_events != NULL) {
        xEventGroupSetBits(network->net_events, APP_WIFI_GOT_IP_BIT);
    }
}

static void wifi_service_event_handler(const adf_event_t *event, void *ctx)
{
    app_network_t *network = (app_network_t *)ctx;
    if (event == NULL || network == NULL) {
        return;
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_STA_GOT_IP) {
        ESP_LOGD(TAG, "Wi-Fi STA: got IP");
        char msg[96];
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            snprintf(msg, sizeof(msg), "%s%s", XZ_STR_CONNECTED_TO, (const char *)ap.ssid);
        } else {
            snprintf(msg, sizeof(msg), "%s", XZ_STR_CONNECTED);
        }
        xiaozhi_app_display_set_message(msg);
        xiaozhi_app_display_set_emotion("happy");
        mark_sta_got_ip(network);
    } else if (event->event_id == ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCHING) {
        app_xiaozhi_show_session(APP_XIAOZHI_SESSION_CONNECTING);
    } else if (event->event_id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED ||
               event->event_id == ESP_WIFI_SERVICE_EVENT_STA_LOST_IP) {
        xiaozhi_app_display_set_status(XZ_STR_REGISTERING_NETWORK);
        xiaozhi_app_display_set_emotion("neutral");
    } else if (event->event_id == ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED) {
        ESP_LOGD(TAG, "Provisioning: credentials saved");
    } else if (event->event_id == ESP_WIFI_SERVICE_EVENT_PROV_STARTED) {
#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
        char hint[160];
        snprintf(hint, sizeof(hint), "手机连接热点 %s，浏览器访问 http://192.168.4.1", network->ap_ssid);
        app_xiaozhi_alert(network->prompt_player, XZ_STR_WIFI_CONFIG_MODE,
                          hint, "thinking", XZ_SOUND_WIFICONFIG, false);
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */
    }
}

static esp_err_t app_network_stop(app_network_t *network)
{
    if (network == NULL) {
        return ESP_OK;
    }
    if (network->wifi != NULL) {
        (void)esp_service_stop(ESP_SERVICE_BASE(network->wifi));
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(network->wifi), NULL, ADF_EVENT_ANY_ID);
        esp_err_t ret = esp_wifi_service_destroy(network->wifi);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy Wi-Fi service failed: %s", esp_err_to_name(ret));
            return ret;
        }
        network->wifi = NULL;
    }
#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
    if (network->http_prov != NULL) {
        esp_wifi_service_prov_http_destroy(network->http_prov);
        network->http_prov = NULL;
    }
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */
    if (network->profile_manager != NULL) {
        esp_wifi_service_profile_mgr_deinit(network->profile_manager);
        network->profile_manager = NULL;
    }
    if (network->storage != NULL) {
        esp_config_storage_deinit(network->storage);
        network->storage = NULL;
    }
    if (network->net_events != NULL) {
        vEventGroupDelete(network->net_events);
        network->net_events = NULL;
    }
    network->prompt_player = NULL;
    return ESP_OK;
}

static esp_err_t app_network_start(app_network_t *network, esp_player_service_t *prompt_player)
{
    if (network == NULL) {
        ESP_LOGE(TAG, "Start network failed: network is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    network->prompt_player = prompt_player;

    network->net_events = xEventGroupCreate();
    if (network->net_events == NULL) {
        ESP_LOGE(TAG, "Start network failed: no memory");
        return ESP_ERR_NO_MEM;
    }

    static const esp_config_storage_nvs_t nvs_cfg = {
        .nvs_namespace = "xz_wifi",
        .key_primary = "prof_p",
        .key_backup = "prof_b",
    };
    esp_err_t ret = esp_config_storage_init_nvs(&nvs_cfg, &network->storage);
    if (ret != ESP_OK) {
        goto fail;
    }

    esp_wifi_service_profile_mgr_cfg_t profile_cfg = {
        .max_profiles = APP_WIFI_PROFILE_COUNT,
        .storage = network->storage,
    };
    ret = esp_wifi_service_profile_mgr_init(&profile_cfg, &network->profile_manager);
    if (ret != ESP_OK) {
        goto fail;
    }

    /* Xiaozhi starts the config AP only when no SSID is saved. A running SoftAP
       DNS hijack keeps the AP netif as default and getaddrinfo fails for the OTA host. */
    uint8_t saved_profiles = 0;
    (void)esp_wifi_service_profile_mgr_count(network->profile_manager, &saved_profiles);
    const bool need_prov = (strlen(CONFIG_XIAOZHI_WIFI_SSID) == 0) && (saved_profiles == 0);

#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
    if (need_prov) {
        uint8_t mac[6] = {0};
        /* Same as xiaozhi-esp32 WifiConfigurationAp::GetSsid(): "Xiaozhi-%02X%02X". */
#if SOC_WIFI_SUPPORTED
        esp_err_t mac_ret = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
#else
        esp_err_t mac_ret = esp_read_mac(mac, ESP_MAC_BASE);
#endif  /* SOC_WIFI_SUPPORTED */
        if (mac_ret == ESP_OK) {
            snprintf(network->ap_ssid, sizeof(network->ap_ssid), "Xiaozhi-%02X%02X", mac[4], mac[5]);
        } else {
            snprintf(network->ap_ssid, sizeof(network->ap_ssid), "Xiaozhi");
        }
        const esp_wifi_service_prov_http_config_t http_cfg = {
            .name = "xz-http-prov",
            .profile_manager = network->profile_manager,
            .softap = {
                .ssid = network->ap_ssid,
                .password = "",
                .channel = 0,
                .max_connection = 4,
            },
            .default_priority = APP_WIFI_PROFILE_PRIORITY,
        };
        ret = esp_wifi_service_prov_http_create(&http_cfg, &network->http_prov);
        if (ret != ESP_OK) {
            goto fail;
        }
    }
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */

    esp_wifi_service_prov_t *prov_list = NULL;
    size_t prov_num = 0;
#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
    if (need_prov && network->http_prov != NULL) {
        prov_list = &network->http_prov;
        prov_num = 1;
    }
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */

    esp_wifi_service_config_t wifi_cfg = {
        .name = "xiaozhi_wifi",
        .profile_manager = network->profile_manager,
        .prov_list = prov_list,
        .prov_num = prov_num,
    };
    ret = esp_wifi_service_create(&wifi_cfg, &network->wifi);
    if (ret != ESP_OK) {
        goto fail;
    }

    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.handler = wifi_service_event_handler;
    sub.handler_ctx = network;
    ret = esp_service_event_subscribe(ESP_SERVICE_BASE(network->wifi), &sub);
    if (ret != ESP_OK) {
        goto fail;
    }

    ret = esp_service_start(ESP_SERVICE_BASE(network->wifi));
    if (ret != ESP_OK) {
        goto fail;
    }

    if (strlen(CONFIG_XIAOZHI_WIFI_SSID) > 0) {
        char ssid[] = CONFIG_XIAOZHI_WIFI_SSID;
        char password[] = CONFIG_XIAOZHI_WIFI_PASSWORD;
        ESP_LOGD(TAG, "Connect: menuconfig SSID");
        ret = esp_wifi_service_request_connect(network->wifi, ssid, password,
                                               (uint8_t)APP_WIFI_PROFILE_PRIORITY, 0);
        if (ret != ESP_OK) {
            goto fail;
        }
    } else {
        ESP_LOGD(TAG, "Connect: saved Wi-Fi profile");
        ret = esp_wifi_service_request_reeval(network->wifi);
        if (ret == ESP_ERR_NOT_FOUND) {
#if CONFIG_XIAOZHI_WIFI_HTTP_PROV
            ret = ESP_OK;
            ESP_LOGD(TAG, "Provision: SoftAP %s", network->ap_ssid);
#else
            ret = ESP_ERR_NOT_FOUND;
            goto fail;
#endif  /* CONFIG_XIAOZHI_WIFI_HTTP_PROV */
        } else if (ret != ESP_OK) {
            goto fail;
        } else {
            ESP_LOGD(TAG, "Connect: saved profile accepted");
        }
    }

    /* Same as xiaozhi-esp32: no app-level Wi-Fi / provisioning deadline. */
    ESP_LOGD(TAG, "Wait for STA IP");
    EventBits_t bits = xEventGroupWaitBits(network->net_events, APP_WIFI_GOT_IP_BIT,
                                           pdFALSE, pdFALSE, portMAX_DELAY);
    if ((bits & APP_WIFI_GOT_IP_BIT) == 0) {
        ret = ESP_ERR_TIMEOUT;
        goto fail;
    }

    /* Same as xiaozhi leaving config mode before CheckVersion: drop SoftAP so STA is default. */
    bool prov_running = false;
    if (esp_wifi_service_is_provisioning_running(network->wifi, &prov_running) == ESP_OK && prov_running) {
        ESP_LOGD(TAG, "STA connected: stop provisioning");
        (void)esp_wifi_service_stop_provisioning(network->wifi);
    }
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta != NULL) {
        esp_netif_set_default_netif(sta);
    }

    ESP_LOGI(TAG, "Start 'network': Wi-Fi connected");
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Start network failed: %s", esp_err_to_name(ret));
    app_network_stop(network);
    return ret;
}

static esp_err_t app_platform_start(void)
{
    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start platform failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_event_loop_create_default();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start platform failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start platform failed: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_vfs_spiffs_conf_t spiffs_conf = {
        .base_path = "/spiffs",
        .partition_label = "spiffs_data",
        .max_files = 12,
        .format_if_mount_failed = true,
    };
    ret = esp_vfs_spiffs_register(&spiffs_conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start platform failed: %s", esp_err_to_name(ret));
        return ret;
    }
    /* Init display already logged on failure */
    return xiaozhi_app_display_init(NULL);
}

static void app_platform_stop(void)
{
    xiaozhi_app_display_deinit();
    (void)esp_vfs_spiffs_unregister("spiffs_data");
    (void)nvs_flash_deinit();
    (void)esp_event_loop_delete_default();
    (void)esp_netif_deinit();
}

void app_main(void)
{
    /* Wi-Fi callbacks retain this context after app_main returns. */
    static app_network_t network;
    app_agent_t *agent = NULL;
    esp_err_t result = app_platform_start();
    if (result == ESP_OK) {
        xiaozhi_app_display_set_status(XZ_STR_INITIALIZING);
        xiaozhi_app_display_set_emotion(NULL);
    }

    if (result == ESP_OK) {
        result = app_agent_create(&agent);
    }
    if (result == ESP_OK) {
        /* Confirm pending OTA image once local platform and agent self-checks pass. */
        (void)app_xiaozhi_ota_confirm_if_pending();
        result = app_network_start(&network, app_agent_get_player(agent));
    }
    if (result == ESP_OK) {
        result = app_xiaozhi_run_activation(app_agent_get_player(agent));
    }
    if (result == ESP_OK) {
        result = app_agent_start(agent);
    }

    if (result == ESP_OK) {
        ESP_LOGI(TAG, "Start 'xiaozhi_agent': ready");
        if (CONFIG_XIAOZHI_RUN_TIME_SEC == 0) {
            /* The services own their tasks. Let IDF reclaim the main task stack. */
            return;
        }
        for (int i = 0; i < CONFIG_XIAOZHI_RUN_TIME_SEC; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    /* Detach Wi-Fi callbacks from the borrowed prompt player before destroying the agent. */
    if (network.wifi != NULL) {
        (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(network.wifi), NULL, ADF_EVENT_ANY_ID);
    }
    network.prompt_player = NULL;
    if (agent != NULL) {
        esp_err_t ret = app_agent_destroy(&agent);
        if (ret != ESP_OK && result == ESP_OK) {
            result = ret;
        }
        if (agent != NULL) {
            ESP_LOGE(TAG, "Skip network and platform teardown: active agent remains");
            return;
        }
    }
    esp_err_t net_ret = app_network_stop(&network);
    if (net_ret != ESP_OK) {
        if (result == ESP_OK) {
            result = net_ret;
        }
        ESP_LOGE(TAG, "Skip platform teardown: active network remains");
        return;
    }
    app_platform_stop();

    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Stop application failed: %s", esp_err_to_name(result));
    }
}
