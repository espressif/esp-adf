/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include "esp_check.h"
#include "esp_log.h"

#include "esp_bt_service_priv.h"

static const char *TAG = "BT_SVC_HOST";

#define CLIENT_NAME  "bt_svc"

esp_err_t bt_service_host_bringup(esp_bt_service_t *service)
{
    const bt_service_backend_t *backend = service->backend;
    esp_bt_hub_state_t state = ESP_BT_HUB_STATE_STOPPED;

    if (service->host_mode == ESP_BT_SERVICE_HOST_EXTERNAL) {
        ESP_RETURN_ON_ERROR(backend->hub_state_get(&state), TAG, "Get hub state failed");
        ESP_RETURN_ON_FALSE(state == ESP_BT_HUB_STATE_RUNNING, ESP_ERR_INVALID_STATE, TAG, "Hub is not running");
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(backend->hub_state_get(&state), TAG, "Get hub state failed");
    switch (state) {
        case ESP_BT_HUB_STATE_STOPPED: {
            service->hub_init_pending = true;
            esp_err_t init_ret = backend->hub_init(&service->hub_config);
            if (init_ret != ESP_OK) {
                ESP_LOGE(TAG, "Init hub failed: %s", esp_err_to_name(init_ret));
                return init_ret;
            }
            service->hub_init_pending = false;
            service->hub_inited_here = true;
            ESP_RETURN_ON_ERROR(backend->hub_state_get(&state), TAG, "Get hub state failed");
            break;
        }
        case ESP_BT_HUB_STATE_RUNNING:
            return ESP_OK;
        case ESP_BT_HUB_STATE_INITIALIZED:
            break;
        default:
            ESP_LOGE(TAG, "Bringup hub failed: unexpected state %d", (int)state);
            return ESP_ERR_INVALID_STATE;
    }

    if (state == ESP_BT_HUB_STATE_RUNNING) {
        return ESP_OK;
    }
    if (state != ESP_BT_HUB_STATE_INITIALIZED) {
        ESP_LOGE(TAG, "Bringup hub failed: unexpected state %d", (int)state);
        return ESP_ERR_INVALID_STATE;
    }

    service->hub_start_pending = true;
    esp_err_t ret = backend->hub_start();
    if (ret == ESP_OK) {
        service->hub_start_pending = false;
        service->hub_started_here = true;
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Start hub failed: %s", esp_err_to_name(ret));
    return ret;
}

esp_err_t bt_service_host_open_client(esp_bt_service_t *service)
{
    return service->backend->client_open(CLIENT_NAME, &service->client);
}

esp_err_t bt_service_host_set_visibility(esp_bt_service_t *service, bool connectable, bool discoverable)
{
    const bt_service_backend_t *backend = service->backend;

    if (bt_service_modules_use_classic(service)) {
        esp_bt_hub_discoverable_t level = discoverable ? ESP_BT_HUB_DISCOVERABLE_GENERAL : ESP_BT_HUB_DISCOVERABLE_NONE;
        ESP_RETURN_ON_ERROR(backend->classic_scan_mode_set(service->client, connectable, level), TAG,
                            "Set scan mode failed");
    }
    return ESP_OK;
}

esp_err_t bt_service_host_apply_visibility(esp_bt_service_t *service)
{
    bool connectable = false;
    bool discoverable = false;

    xSemaphoreTake(service->lock, portMAX_DELAY);
    connectable = service->setup.connectable;
    discoverable = service->setup.discoverable;
    xSemaphoreGive(service->lock);

    return bt_service_host_set_visibility(service, connectable, discoverable);
}

esp_err_t bt_service_host_teardown(esp_bt_service_t *service)
{
    const bt_service_backend_t *backend = service->backend;
    esp_bt_hub_state_t state = ESP_BT_HUB_STATE_STOPPED;
    bool inited = service->hub_inited_here;
    bool init_pending = service->hub_init_pending;
    bool started = service->hub_started_here;
    bool start_pending = service->hub_start_pending;
    esp_err_t ret;

    if (service->client != NULL) {
        ret = backend->client_close(service->client);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Close hub client failed: %s", esp_err_to_name(ret));
            return ret;
        }
        service->client = NULL;
    }
    if (started || start_pending) {
        ret = backend->hub_state_get(&state);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Get hub state failed: %s", esp_err_to_name(ret));
            return ret;
        }
        /* A failed start can leave the hub in FAULT; stopping is what retries its rollback. */
        if (state != ESP_BT_HUB_STATE_INITIALIZED && state != ESP_BT_HUB_STATE_STOPPED) {
            ret = backend->hub_stop();
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Stop hub failed: %s", esp_err_to_name(ret));
                return ret;
            }
        }
        service->hub_started_here = false;
        service->hub_start_pending = false;
    }
    if (inited || init_pending) {
        if (init_pending) {
            ret = backend->hub_state_get(&state);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Get hub state failed: %s", esp_err_to_name(ret));
                return ret;
            }
            if (state == ESP_BT_HUB_STATE_STOPPED) {
                service->hub_init_pending = false;
                return ESP_OK;
            }
        }
        ret = backend->hub_deinit();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Deinit hub failed: %s", esp_err_to_name(ret));
            return ret;
        }
        service->hub_inited_here = false;
        service->hub_init_pending = false;
    }
    return ESP_OK;
}
