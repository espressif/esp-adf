/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "esp_bt_service_priv.h"

void bt_service_addr_to_str(char out[ESP_BT_SERVICE_ADDR_LEN], const uint8_t addr[6], bool reverse)
{
    for (size_t i = 0; i < 6; i++) {
        uint8_t byte = reverse ? addr[5 - i] : addr[i];
        snprintf(&out[i * 3], 4, i < 5 ? "%02X:" : "%02X", byte);
    }
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

bool bt_service_addr_from_str(const char *str, uint8_t addr[6])
{
    if (str == NULL || addr == NULL) {
        return false;
    }
    if (strnlen(str, ESP_BT_SERVICE_ADDR_LEN) != ESP_BT_SERVICE_ADDR_LEN - 1) {
        return false;
    }
    for (size_t i = 0; i < 6; i++) {
        int high = hex_value(str[i * 3]);
        int low = hex_value(str[i * 3 + 1]);
        if (high < 0 || low < 0 || (i < 5 && str[i * 3 + 2] != ':')) {
            return false;
        }
        addr[i] = (uint8_t)((high << 4) | low);
    }
    return true;
}
