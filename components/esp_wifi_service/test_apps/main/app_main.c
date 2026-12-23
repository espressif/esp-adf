/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "nvs_flash.h"
#include "unity.h"

#include "test_utils.h"

#define UNITY_START_DELAY_MS    100
#define UNITY_PRE_END_FLUSH_MS  500
#define UNITY_FLUSH_DELAY_MS    20

static void nvs_init_for_wifi(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void unity_worker(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(UNITY_START_DELAY_MS));
    UNITY_BEGIN();
    unity_run_tests_by_tag("[wifi_service]", false);
    /* Drain pending async driver/RPC logs before UNITY_END() prints the summary line. */
    vTaskDelay(pdMS_TO_TICKS(UNITY_PRE_END_FLUSH_MS));
    UNITY_END();
    /* Let USB-Serial-JTAG drain UNITY_END() output before writing via VFS stdout. */
    vTaskDelay(pdMS_TO_TICKS(UNITY_FLUSH_DELAY_MS));
    printf("<<< ESP_WIFI_SERVICE_UT_DONE >>>\n");
    fflush(stdout);
    vTaskDelete(NULL);
}

void app_main(void)
{
    nvs_init_for_wifi();
#if CONFIG_WIFI_SERVICE_TEST_FAST
    /* Avoid printing the entire PHY rate table on every driver restart. */
    esp_log_level_set("wifi", ESP_LOG_ERROR);
    esp_log_level_set("wifi_init", ESP_LOG_WARN);
#endif  /* CONFIG_WIFI_SERVICE_TEST_FAST */
    xTaskCreatePinnedToCore(unity_worker, "wifi_svc_ut", UNITY_FREERTOS_STACK_SIZE, NULL,
                            UNITY_FREERTOS_PRIORITY, NULL, UNITY_FREERTOS_CPU);
}
