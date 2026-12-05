/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <string.h>

#include "esp_check.h"
#include "esp_config_storage.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_service.h"
#include "esp_wifi_service.h"
#include "nvs_flash.h"

#include "led_vision_pipeline.h"

#define WIFI_PROFILE_PRIORITY  10

/** @brief  Application-owned network resources in dependency order. */
typedef struct {
    esp_config_storage_t            storage;           /*!< Persistent profile backend */
    esp_wifi_service_profile_mgr_t  profile_manager;   /*!< Single menuconfig profile */
    esp_wifi_service_t             *wifi;              /*!< Owns driver, STA netif and reconnect logic */
    esp_event_handler_instance_t    ip_handler;        /*!< Reports HTTP addresses after the server starts */
    bool                            nvs_initialized;   /*!< Owns the NVS initialization */
    bool                            event_loop_owned;  /*!< Owns the default event loop */
} app_network_t;

static const char *const TAG = "LED_VISION";

static esp_err_t app_network_stop(app_network_t *network)
{
    if (network->ip_handler != NULL) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                                  network->ip_handler), TAG,
                            "Unregister HTTP address handler failed; network resources retained");
        network->ip_handler = NULL;
    }
    if (network->wifi != NULL) {
        ESP_RETURN_ON_ERROR(esp_wifi_service_destroy(network->wifi), TAG,
                            "Destroy Wi-Fi service failed; network resources retained");
        network->wifi = NULL;
    }
    if (network->profile_manager != NULL) {
        esp_wifi_service_profile_mgr_deinit(network->profile_manager);
        network->profile_manager = NULL;
    }
    if (network->storage != NULL) {
        esp_config_storage_deinit(network->storage);
        network->storage = NULL;
    }
    if (network->event_loop_owned) {
        ESP_RETURN_ON_ERROR(esp_event_loop_delete_default(), TAG, "Delete default event loop failed");
        network->event_loop_owned = false;
    }
    if (network->nvs_initialized) {
        ESP_RETURN_ON_ERROR(nvs_flash_deinit(), TAG, "Deinitialize NVS failed");
        network->nvs_initialized = false;
    }
    /* ESP-NETIF has no supported global deinit; the service destroys its STA netif. */
    return ESP_OK;
}

static esp_err_t app_network_start(app_network_t *network)
{
    ESP_LOGI(TAG, "[ 1 ] Initialize Wi-Fi (background connection)");
    if (CONFIG_EXAMPLE_WIFI_SSID[0] == '\0') {
        ESP_LOGW(TAG, "Start 'Wi-Fi': SSID is empty, local camera-to-LED output remains available");
        return ESP_ERR_NOT_FOUND;
    }
    esp_wifi_service_profile_t profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = WIFI_PROFILE_PRIORITY,
    };
    ESP_RETURN_ON_FALSE(strlcpy(profile.ssid, CONFIG_EXAMPLE_WIFI_SSID, sizeof(profile.ssid)) < sizeof(profile.ssid) &&
                            strlcpy(profile.password, CONFIG_EXAMPLE_WIFI_PASSWORD,
                                    sizeof(profile.password)) < sizeof(profile.password),
                        ESP_ERR_INVALID_ARG, TAG, "Configure Wi-Fi profile failed: SSID or password is too long");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "Erase NVS failed");
        ret = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Initialize NVS failed");
    network->nvs_initialized = true;
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Initialize ESP-NETIF failed");
    ret = esp_event_loop_create_default();
    if (ret == ESP_OK) {
        network->event_loop_owned = true;
    } else {
        ESP_RETURN_ON_FALSE(ret == ESP_ERR_INVALID_STATE, ret, TAG, "Create default event loop failed");
    }
    static const esp_config_storage_nvs_t storage_cfg = {
        .nvs_namespace = "led_vision_wifi",
        .key_primary = "prof_p",
        .key_backup = "prof_b",
    };
    ESP_RETURN_ON_ERROR(esp_config_storage_init_nvs(&storage_cfg, &network->storage), TAG,
                        "Initialize Wi-Fi profile storage failed");
    const esp_wifi_service_profile_mgr_cfg_t profile_cfg = {
        .max_profiles = 1,
        .storage = network->storage,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_service_profile_mgr_init(&profile_cfg, &network->profile_manager), TAG,
                        "Initialize Wi-Fi profile manager failed");
    esp_wifi_service_profile_t saved_profile = {0};
    ret = esp_wifi_service_profile_mgr_get(network->profile_manager, profile.ssid, &saved_profile);
    if (ret == ESP_ERR_NOT_FOUND) {
        /* A different menuconfig SSID replaces the single saved profile. */
        ESP_RETURN_ON_ERROR(esp_wifi_service_profile_mgr_clear_all(network->profile_manager), TAG,
                            "Clear previous Wi-Fi profile failed");
    } else {
        ESP_RETURN_ON_ERROR(ret, TAG, "Read saved Wi-Fi profile failed");
    }
    ESP_RETURN_ON_ERROR(esp_wifi_service_profile_mgr_add(network->profile_manager, &profile), TAG,
                        "Save Wi-Fi profile failed");
    const esp_wifi_service_config_t wifi_cfg = {
        .name = "led_vision_wifi",
        .profile_manager = network->profile_manager,
    };
    ESP_RETURN_ON_ERROR(esp_wifi_service_create(&wifi_cfg, &network->wifi), TAG, "Create Wi-Fi service failed");

    ESP_RETURN_ON_ERROR(esp_service_start(ESP_SERVICE_BASE(network->wifi)), TAG, "Start Wi-Fi service failed");
    return ESP_OK;
}

static inline void log_http_address(const esp_netif_ip_info_t *ip_info)
{
    ESP_LOGI(TAG, "Connect 'Wi-Fi': ready, IPv4=" IPSTR, IP2STR(&ip_info->ip));
    ESP_LOGI(TAG, "HTTP configuration UI: http://" IPSTR "/set", IP2STR(&ip_info->ip));
}

static void app_network_on_ip(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    const ip_event_got_ip_t *event = event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP && event != NULL && event->ip_info.ip.addr != 0) {
        log_http_address(&event->ip_info);
    }
}

void app_main(void)
{
    /* Network callbacks and processing tasks outlive app_main. */
    static app_network_t network;
    static led_vision_sys_t *sys;
    static led_vision_web_handle_t http;
    esp_err_t ret = ESP_OK;

    esp_log_level_set("ESP_GMF_TASK", ESP_LOG_WARN);
    esp_log_level_set("ESP_GMF_PORT", ESP_LOG_WARN);
    esp_log_level_set("wifi", ESP_LOG_WARN);

    esp_err_t network_ret = app_network_start(&network);
    if (network_ret != ESP_OK) {
        (void)app_network_stop(&network);  /* Cleanup logs errors and retains any resources still in use. */
        ESP_LOGW(TAG, "Network unavailable (%s); starting local camera-to-LED output", esp_err_to_name(network_ret));
    }

    ESP_GOTO_ON_ERROR(led_vision_pipeline_open(&sys), cleanup, TAG, "Open LED Vision pipeline failed");
    ESP_GOTO_ON_ERROR(led_vision_pipeline_run(sys), cleanup, TAG, "Run LED Vision pipeline failed");
    if (network_ret == ESP_OK) {
        esp_err_t http_ret = led_vision_web_create(&http);
        if (http_ret == ESP_OK) {
            http_ret = led_vision_pipeline_start_http(sys, http);
        }
        if (http_ret != ESP_OK) {
            if (led_vision_web_delete(&http) == ESP_OK) {
                (void)app_network_stop(&network);
            }
            ESP_LOGW(TAG, "HTTP UI unavailable (%s); local camera-to-LED output continues", esp_err_to_name(http_ret));
        } else {
            ESP_LOGI(TAG, "[ 7 ] Start 'HTTP UI': port=80");
            /* Register after HTTP starts, then query IPv4 to cover an earlier connection. */
            esp_err_t ip_ret = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                                   app_network_on_ip, NULL, &network.ip_handler);
            if (ip_ret != ESP_OK) {
                ESP_LOGW(TAG, "Register HTTP address handler failed: %s", esp_err_to_name(ip_ret));
            }
            esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            esp_netif_ip_info_t ip_info = {0};
            if (netif != NULL && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                log_http_address(&ip_info);
            } else {
                ESP_LOGI(TAG, "HTTP UI is waiting for Wi-Fi; local camera-to-LED output continues");
            }
        }
    }
    ESP_LOGI(TAG, "Start 'LED Vision': ready");
    return;

cleanup:
    ESP_LOGE(TAG, "Start LED Vision failed: %s", esp_err_to_name(ret));
    if (led_vision_web_delete(&http) != ESP_OK) {
        return;  /* HTTP may still borrow sys; stop already logged the failure. */
    }
    if (sys != NULL) {
        esp_err_t cleanup_ret = led_vision_pipeline_close(&sys);
        if (cleanup_ret != ESP_OK) {
            ESP_LOGE(TAG, "Pipeline cleanup failed: %s; remaining resources retained", esp_err_to_name(cleanup_ret));
        }
    }
    (void)app_network_stop(&network);  /* Cleanup logs errors and retains dependencies on failure. */
}
