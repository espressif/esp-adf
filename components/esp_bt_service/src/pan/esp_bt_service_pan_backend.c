/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include "esp_bt_service_pan_priv.h"

const bt_service_pan_backend_t *bt_service_pan_backend_default(void)
{
    static const bt_service_pan_backend_t backend = {
        .init = esp_bt_pan_init,
        .deinit = esp_bt_pan_deinit,
        .get_state = esp_bt_pan_get_state,
        .get_stats = esp_bt_pan_get_stats,
        .connect = esp_bt_pan_connect,
        .disconnect = esp_bt_pan_disconnect,
    };
    return &backend;
}
