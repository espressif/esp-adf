/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <math.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"

#include "adf_lang.h"

#define TONE_FREQ_HZ      (500.0f)
#define TONE_SAMPLE_RATE  (16000U)
#define TONE_FRAME_LEN    (320U)
#define TONE_FRAME_COUNT  (50U)
#define TONE_AMPLITUDE    (8000.0f)
#define TONE_TWO_PI       (6.2831853f)
#define TONE_DRAIN_MS     (250U)

static const char *TAG = "FIRST_TONE";

void app_main(void)
{
    const adf_lang_build_info_t *info = adf_lang_board_build_info();
    ESP_LOGI(TAG, "Board=%s adf_lang=%s (%s) idf=%s", info->board, info->version, info->revision, info->idf);

    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.volume = 75;

    adf_lang_player_handle_t player = NULL;
    esp_err_t ret = adf_lang_player_create(&cfg, &player);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create player failed: %s", esp_err_to_name(ret));
        return;
    }

    ret = adf_lang_player_start(player);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start player failed: %s", esp_err_to_name(ret));
        (void)adf_lang_player_destroy(player);
        return;
    }

    int16_t pcm[TONE_FRAME_LEN];
    for (uint32_t frame = 0; frame < TONE_FRAME_COUNT && ret == ESP_OK; frame++) {
        for (uint32_t i = 0; i < TONE_FRAME_LEN; i++) {
            float sample = (float)(frame * TONE_FRAME_LEN + i);
            pcm[i] = (int16_t)(TONE_AMPLITUDE * sinf(TONE_TWO_PI * TONE_FREQ_HZ * sample / (float)TONE_SAMPLE_RATE));
        }
        ret = adf_lang_player_write_pcm(player, 0, pcm, sizeof(pcm), TONE_SAMPLE_RATE, 1, 16);
    }
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(TONE_DRAIN_MS));
    }

    esp_err_t stop_ret = adf_lang_player_stop(player);
    esp_err_t destroy_ret = adf_lang_player_destroy(player);
    if (ret == ESP_OK && stop_ret != ESP_OK) {
        ret = stop_ret;
    }
    if (ret == ESP_OK && destroy_ret != ESP_OK) {
        ret = destroy_ret;
    }

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "FIRST_TONE_DONE");
    } else {
        ESP_LOGE(TAG, "Play tone failed: %s", esp_err_to_name(ret));
    }
}
