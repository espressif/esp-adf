/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "sdkconfig.h"

#if CONFIG_ADF_LANG_TEST_STANDALONE_CLI
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_cli_service.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

static int cli_hil_command(void *ctx, int argc, char **argv)
{
    atomic_uint *events = ctx;
    if (argc && !strcmp(argv[0], "hil_ping")) {
        atomic_fetch_or(events, BIT0);
        puts("HIL_CLI_PING");
    } else {
        atomic_fetch_or(events, BIT1);
    }
    return 0;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret != ESP_OK) {
        printf("HIL_CLI_FAIL nvs %d\n", ret);
        return;
    }
    nvs_handle_t nvs;
    ret = nvs_open("adf_cli_hil", NVS_READWRITE, &nvs);
    if (ret != ESP_OK) {
        printf("HIL_CLI_FAIL open %d\n", ret);
        return;
    }
    int32_t result = 0;
    if (nvs_get_i32(nvs, "result", &result) == ESP_OK) {
        nvs_erase_key(nvs, "result");
        nvs_commit(nvs);
        nvs_close(nvs);
        printf("HIL_CLI_%s result=%ld\n", result == 1 ? "OK" : "FAIL", (long)result);
        return;
    }

    atomic_uint events = 0;
    esp_cli_service_config_t cfg = ESP_CLI_SERVICE_CONFIG_DEFAULT();
    esp_cli_service_t *cli = NULL;
    esp_console_cmd_t cmd = {.command = "hil_ping", .func_w_context = cli_hil_command, .context = &events};
    ret = esp_cli_service_create(&cfg, &cli);
    if (ret == ESP_OK) {
        ret = esp_cli_service_register_static_command(cli, &cmd);
    }
    cmd.command = "hil_stop";
    if (ret != ESP_OK || esp_cli_service_register_static_command(cli, &cmd) != ESP_OK ||
        esp_service_start(ESP_SERVICE_BASE(cli)) != ESP_OK) {
        puts("HIL_CLI_FAIL start");
        if (cli) {
            esp_cli_service_destroy(cli);
        }
        nvs_close(nvs);
        return;
    }
    puts("HIL_CLI_READY");
    TickType_t start = xTaskGetTickCount();
    while (!(atomic_load(&events) & BIT1) && xTaskGetTickCount() - start < pdMS_TO_TICKS(60000)) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    bool ok = atomic_load(&events) == (BIT0 | BIT1);
    ok &= esp_service_stop(ESP_SERVICE_BASE(cli)) == ESP_OK;
    ok &= esp_cli_service_destroy(cli) == ESP_OK;
    result = ok ? 1 : -1;
    if (nvs_set_i32(nvs, "result", result) != ESP_OK || nvs_commit(nvs) != ESP_OK) {
        nvs_close(nvs);
        return;
    }
    nvs_close(nvs);
    /* Console deletion can detach stdio. Verify after boot reinitializes it. */
    esp_restart();
}
#else
#include "esp_log.h"
#include "unity.h"

void app_main(void)
{
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_log_level_set("*", ESP_LOG_WARN);
#endif  /* CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG */
    unity_run_menu();
}
#endif  /* CONFIG_ADF_LANG_TEST_STANDALONE_CLI */
