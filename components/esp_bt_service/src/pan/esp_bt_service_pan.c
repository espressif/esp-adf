/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_bt_service_pan.h"

#include "esp_bt_service_pan_priv.h"

static const char *TAG = "BT_SVC_PAN";

static bt_service_pan_t *pan_of(esp_bt_service_t *service)
{
    return service->module[BT_SERVICE_MODULE_PAN].ctx;
}

static esp_err_t pan_init(esp_bt_service_t *service, void **out_ctx)
{
    bt_service_pan_t *pan = calloc(1, sizeof(*pan));

    ESP_RETURN_ON_FALSE(pan != NULL, ESP_ERR_NO_MEM, TAG, "Init failed: no mem");

    pan->service = service;
    pan->backend = bt_service_pan_backend_default();
    *out_ctx = pan;
    return ESP_OK;
}

static void pan_deinit(void *ctx)
{
    free(ctx);
}

static esp_err_t pan_start(void *ctx)
{
    bt_service_pan_t *pan = ctx;
    esp_bt_service_t *service = pan->service;
    esp_bt_pan_config_t cfg = ESP_BT_PAN_CONFIG_DEFAULT();

    xSemaphoreTake(service->lock, portMAX_DELAY);
    cfg.pan_cfg.role = service->setup.pan.role;
    cfg.netif = service->setup.pan.netif;
    xSemaphoreGive(service->lock);
    cfg.event_cb = bt_service_pan_event_cb;
    cfg.event_user_ctx = pan;
    pan->cfg = cfg;
    if (cfg.pan_cfg.role == 0) {
        return ESP_OK;
    }

    esp_err_t ret = pan->backend->init(&pan->cfg);
    if (ret != ESP_OK) {
        /* FAULT keeps the profile registered: release it now, and again from stop() if that fails. */
        esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
        if (pan->backend->get_state(&state) == ESP_OK && state == ESP_BT_PAN_STATE_FAULT) {
            pan->up = (pan->backend->deinit() != ESP_OK);
        }
        return ret;
    }
    pan->up = true;
    return ESP_OK;
}

static esp_err_t pan_stop(void *ctx)
{
    bt_service_pan_t *pan = ctx;
    esp_err_t ret;

    pan->stopping = true;
    ret = pan->backend->deinit();
    pan->stopping = false;
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: %s", esp_err_to_name(ret));
        return ret;
    }
    pan->up = false;
    return ESP_OK;
}

static bool pan_is_up(void *ctx)
{
    return ((bt_service_pan_t *)ctx)->up;
}

static bool pan_uses_classic(void *ctx)
{
    return ((bt_service_pan_t *)ctx)->cfg.pan_cfg.role != 0;
}

static void dispatch_state(esp_bt_service_t *service, uint8_t event, esp_err_t reason)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
    esp_bt_service_pan_state_payload_t payload = {0};

    switch (event) {
        case ESP_BT_PAN_EVENT_READY:
            state = ESP_BT_PAN_STATE_ROLE_READY;
            break;
        case ESP_BT_PAN_EVENT_FAULT:
            state = ESP_BT_PAN_STATE_FAULT;
            break;
        default:
            break;
    }
    payload.state = state;
    payload.reason = reason;
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_PAN_STATE, &payload, sizeof(payload));
}

static void dispatch_link(esp_bt_service_t *service, uint8_t event, const esp_bt_pan_event_data_t *ev)
{
    esp_bt_service_pan_link_payload_t payload = {0};

    payload.opened = (event == ESP_BT_PAN_EVENT_LINK_OPENED) && (ev->status == ESP_OK);
    payload.rejected = (event == ESP_BT_PAN_EVENT_LINK_REJECTED);
    payload.handle = ev->handle;
    payload.local_role = ev->local_role;
    payload.peer_role = ev->peer_role;
    payload.status = ev->status;
    bt_service_addr_to_str(payload.addr, ev->remote_bda, false);
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_PAN_LINK, &payload, sizeof(payload));
}

static void pan_dispatch(esp_bt_service_t *service, void *ctx, uint8_t event, const uint8_t *data, uint16_t size)
{
    esp_bt_pan_event_data_t ev;

    if (size != sizeof(ev)) {
        return;
    }
    memcpy(&ev, data, sizeof(ev));

    switch (event) {
        case ESP_BT_PAN_EVENT_READY:
        case ESP_BT_PAN_EVENT_STOPPED:
        case ESP_BT_PAN_EVENT_FAULT:
            dispatch_state(service, event, ev.status);
            break;
        case ESP_BT_PAN_EVENT_LINK_OPENED:
        case ESP_BT_PAN_EVENT_LINK_CLOSED:
        case ESP_BT_PAN_EVENT_LINK_REJECTED:
        case ESP_BT_PAN_EVENT_LINK_OPEN_FAILED:
            dispatch_link(service, event, &ev);
            break;
        case ESP_BT_PAN_EVENT_CONGESTION: {
            esp_bt_service_pan_congestion_payload_t payload = {.handle = ev.handle, .congested = ev.congested};
            bt_service_publish(service, ESP_BT_SERVICE_EVENT_PAN_CONGESTION, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_PAN_EVENT_RX_DROPPED: {
            esp_bt_service_pan_rx_dropped_payload_t payload = {.dropped_rx_packets = ev.dropped_rx_packets};
            bt_service_publish(service, ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED, &payload, sizeof(payload));
            break;
        }
        default:
            break;
    }
}

static const char *pan_event_to_name(uint16_t event)
{
    switch (event) {
        case ESP_BT_SERVICE_EVENT_PAN_STATE:
            return "PAN_STATE";
        case ESP_BT_SERVICE_EVENT_PAN_LINK:
            return "PAN_LINK";
        case ESP_BT_SERVICE_EVENT_PAN_CONGESTION:
            return "PAN_CONGESTION";
        case ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED:
            return "PAN_RX_DROPPED";
        default:
            return NULL;
    }
}

const bt_service_module_ops_t esp_bt_service_pan_module = {
    .name          = "pan",
    .init          = pan_init,
    .deinit        = pan_deinit,
    .start         = pan_start,
    .stop          = pan_stop,
    .is_up         = pan_is_up,
    .uses_classic  = pan_uses_classic,
    .dispatch      = pan_dispatch,
    .event_to_name = pan_event_to_name,
};

void bt_service_pan_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *ctx)
{
    bt_service_pan_t *pan = ctx;

    if (pan == NULL || data == NULL) {
        return;
    }
    if (pan->stopping && event == ESP_BT_PAN_EVENT_STOPPED) {
        return;
    }
    bt_service_post(pan->service, BT_SERVICE_MODULE_PAN, (uint8_t)event, data, sizeof(*data));
}

esp_err_t esp_bt_service_pan_connect(esp_bt_service_t *service, const char *addr, esp_pan_role_t local_role,
                                     esp_pan_role_t peer_role)
{
    ESP_RETURN_ON_FALSE(service != NULL && addr != NULL, ESP_ERR_INVALID_ARG, TAG, "Connect failed: service or addr is NULL");

    esp_bd_addr_t bda = {0};
    ESP_RETURN_ON_FALSE(bt_service_addr_from_str(addr, bda), ESP_ERR_INVALID_ARG, TAG, "Connect failed: addr is not an address");

    bt_service_pan_t *pan = pan_of(service);
    ESP_RETURN_ON_FALSE(pan->up, ESP_ERR_INVALID_STATE, TAG, "Connect failed: PAN is not started");
    esp_err_t ret = pan->backend->connect(bda, local_role, peer_role);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Connect '%s' failed: %s", addr, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_bt_service_pan_disconnect(esp_bt_service_t *service, uint16_t handle)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Disconnect failed: service is NULL");

    bt_service_pan_t *pan = pan_of(service);
    ESP_RETURN_ON_FALSE(pan->up, ESP_ERR_INVALID_STATE, TAG, "Disconnect failed: PAN is not started");
    esp_err_t ret = pan->backend->disconnect(handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Disconnect failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_bt_service_pan_get_state(esp_bt_service_t *service, esp_bt_pan_state_t *out_state)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_state != NULL, ESP_ERR_INVALID_ARG, TAG, "Get state failed: invalid arg");

    bt_service_pan_t *pan = pan_of(service);
    if (!pan->up) {
        *out_state = ESP_BT_PAN_STATE_UNINITIALIZED;
        return ESP_OK;
    }
    esp_err_t ret = pan->backend->get_state(out_state);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get state failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_bt_service_pan_get_stats(esp_bt_service_t *service, esp_bt_pan_stats_t *out_stats)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_stats != NULL, ESP_ERR_INVALID_ARG, TAG, "Get stats failed: invalid arg");

    memset(out_stats, 0, sizeof(*out_stats));
    bt_service_pan_t *pan = pan_of(service);
    return pan->up ? pan->backend->get_stats(out_stats) : ESP_OK;
}
