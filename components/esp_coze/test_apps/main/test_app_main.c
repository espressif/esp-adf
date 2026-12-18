/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>

#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_idf_version.h"
#include "esp_netif.h"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "psa/crypto.h"
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0) */

#include "unity.h"
#include "unity_test_runner.h"
#include "unity_test_utils_memory.h"

#define TEST_MEMORY_LEAK_THRESHOLD  (1024)

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
extern void esp_coze_test_warmup_jwt(void);
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0) */

static char *TAG = "test_app_main";

void setUp(void)
{
    unity_utils_record_free_mem();
}

void tearDown(void)
{
    unity_utils_evaluate_leaks_direct(TEST_MEMORY_LEAK_THRESHOLD);
}

void app_main()
{

    printf(
    " _            _                                        \n"
    "| |          | |                                       \n"
    "| |_ ___  ___| |_    ___  ___ _ __     ___ ___ _______ \n"
    "| __/ _ \\/ __| __|  / _ \\/ __| '_ \\   / __/ _ \\_  / _ \\\n"
    "| ||  __/\\__ \\ |_  |  __/\\__ \\ |_) | | (_| (_) / /  __/\n"
    " \\__\\___||___/\\__|  \\___||___/ .__/   \\___\\___/___\\___|\n"
    "                             | |                       \n"
    "                             |_|                       \n"
    );

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    /* Warm up PSA Crypto + RSA signing lazy allocations before Unity leak tracking starts. */
    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_crypto_init failed");
        abort();
    }
    esp_coze_test_warmup_jwt();
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0) */

    ESP_LOGI(TAG, "Unity: esp_coze (offline tests for chat / tts / asr / jwt; no network required)");

    unity_run_menu();
}
