/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_extractor_defaults.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "bt_audio_sink_demo.h"

static const char *TAG = "BT_EXAMPLE";

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        esp_err_t erased = nvs_flash_erase();
        if (erased != ESP_OK) {
            ESP_LOGE(TAG, "Erase NVS failed: %s", esp_err_to_name(erased));
        }
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init NVS failed: %s", esp_err_to_name(ret));
        return;
    }
    ESP_ERROR_CHECK(esp_extractor_register_default());
    ESP_ERROR_CHECK(esp_audio_dec_register_default());
    ESP_ERROR_CHECK(esp_audio_enc_register_default());
    ESP_LOGI(TAG, "BT service example is ready");
    bt_audio_sink_demo_start();
}
