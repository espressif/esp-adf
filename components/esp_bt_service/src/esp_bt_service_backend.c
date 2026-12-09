/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdbool.h>
#include <string.h>

#include "esp_bt_service_priv.h"

static esp_err_t real_classic_scan_mode_set(esp_bt_hub_client_handle_t client, bool connectable,
                                            esp_bt_hub_discoverable_t discoverable)
{
#if ESP_BT_HUB_CLASSIC_SUPPORTED
    return esp_bt_hub_classic_scan_mode_set(client, connectable, discoverable);
#else
    /* Nothing to vote for on a host without Classic. */
    return ESP_OK;
#endif  /* ESP_BT_HUB_CLASSIC_SUPPORTED */
}

static bool real_classic_discovery_supported(void)
{
    return ESP_BT_HUB_CLASSIC_SUPPORTED;
}

static bool real_le_scan_supported(void)
{
    return ESP_BT_HUB_LE_EXT_SUPPORTED;
}

/* The host ends every inquiry of the stack with this event, also the cancelled ones. */
static bt_service_gap_result_t real_classic_gap_result(uint32_t event, const void *param,
                                                       bt_service_inquiry_result_t *out)
{
#if ESP_BT_HUB_CLASSIC_SUPPORTED
    const esp_bt_gap_cb_param_t *gap = param;

    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
        return (gap != NULL && gap->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) ? BT_SERVICE_GAP_ENDED
                                                                                       : BT_SERVICE_GAP_IGNORED;
    }
    if (event != ESP_BT_GAP_DISC_RES_EVT) {
        return BT_SERVICE_GAP_IGNORED;
    }
    esp_bt_hub_classic_inquiry_result_t result;
    if (esp_bt_hub_classic_inquiry_result_parse(param, &result) != ESP_OK) {
        return BT_SERVICE_GAP_IGNORED;
    }
    memcpy(out->addr, result.addr, sizeof(out->addr));
    strlcpy(out->name, result.name, sizeof(out->name));
    out->cod = result.cod;
    out->rssi = result.rssi;
    out->has_cod = result.has_cod;
    out->has_rssi = result.has_rssi;
    return BT_SERVICE_GAP_REPORT;
#else
    return BT_SERVICE_GAP_IGNORED;
#endif  /* ESP_BT_HUB_CLASSIC_SUPPORTED */
}

static esp_err_t real_adv_report_parse(uint32_t event, const void *param, esp_bt_hub_le_adv_report_t *out)
{
#if ESP_BT_HUB_LE_SUPPORTED
#if CONFIG_BT_BLUEDROID_ENABLED
    if (event != ESP_GAP_BLE_EXT_ADV_REPORT_EVT) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#else
    if (event != BLE_GAP_EVENT_EXT_DISC) {
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */
    return esp_bt_hub_le_adv_report_parse(param, out);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_LE_SUPPORTED */
}

static esp_err_t real_classic_discovery_start(esp_bt_hub_client_handle_t client, uint8_t inquiry_len,
                                              esp_bt_hub_discovery_handle_t *out_discovery)
{
#if ESP_BT_HUB_CLASSIC_SUPPORTED
    return esp_bt_hub_classic_discovery_start(client, ESP_BT_INQ_MODE_GENERAL_INQUIRY, inquiry_len, 0, out_discovery);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_CLASSIC_SUPPORTED */
}

static esp_err_t real_classic_discovery_stop(esp_bt_hub_discovery_handle_t discovery)
{
#if ESP_BT_HUB_CLASSIC_SUPPORTED
    return esp_bt_hub_classic_discovery_stop(discovery);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_CLASSIC_SUPPORTED */
}

static esp_err_t real_le_scan_acquire(esp_bt_hub_client_handle_t client, esp_bt_hub_le_scan_handle_t *out_scan)
{
#if ESP_BT_HUB_LE_SUPPORTED
    return esp_bt_hub_le_external_scan_acquire(client, out_scan);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_LE_SUPPORTED */
}

static esp_err_t real_le_ext_scan_start(esp_bt_hub_le_scan_handle_t scan, const esp_bt_hub_le_ext_scan_params_t *params)
{
#if ESP_BT_HUB_LE_EXT_SUPPORTED
    return esp_bt_hub_le_ext_scan_start(scan, params);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_LE_EXT_SUPPORTED */
}

static esp_err_t real_le_ext_scan_stop(esp_bt_hub_le_scan_handle_t scan)
{
#if ESP_BT_HUB_LE_EXT_SUPPORTED
    return esp_bt_hub_le_ext_scan_stop(scan);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_LE_EXT_SUPPORTED */
}

static esp_err_t real_le_scan_release(esp_bt_hub_le_scan_handle_t scan)
{
#if ESP_BT_HUB_LE_SUPPORTED
    return esp_bt_hub_le_external_scan_release(scan);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* ESP_BT_HUB_LE_SUPPORTED */
}

const bt_service_backend_t *bt_service_backend_default(void)
{
    static const bt_service_backend_t backend = {
        .hub_init = esp_bt_hub_init,
        .hub_start = esp_bt_hub_start,
        .hub_stop = esp_bt_hub_stop,
        .hub_deinit = esp_bt_hub_deinit,
        .hub_state_get = esp_bt_hub_state_get,
        .hub_is_initialized = esp_bt_hub_is_initialized,
        .client_open = esp_bt_hub_client_open,
        .client_close = esp_bt_hub_client_close,
        .classic_scan_mode_set = real_classic_scan_mode_set,
        .classic_discovery_supported = real_classic_discovery_supported,
        .le_scan_supported = real_le_scan_supported,
        .gap_subscribe = esp_bt_hub_gap_subscribe,
        .gap_unsubscribe = esp_bt_hub_gap_unsubscribe,
        .classic_gap_result = real_classic_gap_result,
        .adv_report_parse = real_adv_report_parse,
        .classic_discovery_start = real_classic_discovery_start,
        .classic_discovery_stop = real_classic_discovery_stop,
        .le_scan_acquire = real_le_scan_acquire,
        .le_ext_scan_start = real_le_ext_scan_start,
        .le_ext_scan_stop = real_le_ext_scan_stop,
        .le_scan_release = real_le_scan_release,
    };
    return &backend;
}
