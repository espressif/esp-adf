/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdkconfig.h"
#include "esp_idf_version.h"

#if CONFIG_IDF_TARGET_ESP32P4 && ESP_IDF_VERSION == ESP_IDF_VERSION_VAL(6, 1, 1)
#include "hal/cache_ll.h"

/* IDFGH-18624: random L1 D-cache arbitration can livelock before setup().
 * Use the reset-default arbitration recommended by the chip team, retaining
 * the existing I-cache, L2-cache and DBUS timeout settings.
 * https://github.com/espressif/esp-idf/issues/19369
 * Remove this version-scoped compatibility code when upgrading the SDK.
 */
__attribute__((constructor(101))) static void adf_arduino_cache_compat(void)
{
    cache_ll_preload_set_strategy(1, CACHE_TYPE_DATA, CACHE_LL_ID_ALL,
                                  CACHE_LL_PRELOAD_UNTIL_FETCH_DONE);
}
#endif  /* CONFIG_IDF_TARGET_ESP32P4 && ESP_IDF_VERSION == ESP_IDF_VERSION_VAL(6, 1, 1) */
