#include <stdio.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "unity.h"
#include "unity_test_utils_memory.h"

#include "test_bt_service_ut.h"

#define TEST_MEMORY_LEAK_THRESHOLD  8192

extern void esp_bt_service_ut_force_link(void);

static void init_nvs(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        TEST_ESP_OK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    TEST_ESP_OK(ret);
}

void setUp(void)
{
    unity_utils_record_free_mem();
    ut_prepare();
}

void tearDown(void)
{
    vTaskDelay(pdMS_TO_TICKS(100));
    unity_utils_evaluate_leaks_direct(TEST_MEMORY_LEAK_THRESHOLD);
}

void app_main(void)
{
    init_nvs();
    esp_bt_service_ut_force_link();

    printf("Running esp_bt_service unit tests\n");
    UNITY_BEGIN();
    unity_run_tests_by_tag("[esp_bt_service]", false);
    UNITY_END();
    printf("ESP_BT_SERVICE_UT_DONE\n");
    fflush(stdout);
}
