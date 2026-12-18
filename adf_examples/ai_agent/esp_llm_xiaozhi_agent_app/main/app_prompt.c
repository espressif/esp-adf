/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "app_prompt.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_player_service_playback.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app_media.h"

static const char *TAG = "APP_PROMPT";

#define PROMPT_URI_MAX  64
#define PROMPT_WAIT_MS  30000

static esp_err_t stream_busy(esp_player_service_t *player, esp_media_stream_id_t stream, bool *out_busy)
{
    if (player == NULL || out_busy == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_player_state_t state = ESP_PLAYER_STATE_IDLE;
    esp_err_t ret = esp_player_service_get_state(player, stream, &state);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Query prompt stream %u state failed: %s", (unsigned)stream, esp_err_to_name(ret));
        return ret;
    }
    *out_busy = state == ESP_PLAYER_STATE_PREPARING ||
                state == ESP_PLAYER_STATE_PLAYING ||
                state == ESP_PLAYER_STATE_PAUSED;
    return ESP_OK;
}

static esp_err_t wait_stream_idle(esp_player_service_t *player, esp_media_stream_id_t stream)
{
    for (int i = 0; i < PROMPT_WAIT_MS / 50; i++) {
        bool busy = false;
        esp_err_t ret = stream_busy(player, stream, &busy);
        if (ret != ESP_OK) {
            return ret;
        }
        if (!busy) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "Prompt wait: timed out");
    return ESP_ERR_TIMEOUT;
}

esp_err_t app_prompt_play(esp_player_service_t *player, const char *spiffs_basename, bool wait)
{
    if (player == NULL || spiffs_basename == NULL || spiffs_basename[0] == '\0') {
        ESP_LOGE(TAG, "Play prompt failed: player or file name is invalid");
        return ESP_ERR_INVALID_ARG;
    }

    char uri[PROMPT_URI_MAX];
    int n = snprintf(uri, sizeof(uri), "file://spiffs/%s", spiffs_basename);
    if (n < 0 || n >= (int)sizeof(uri)) {
        ESP_LOGE(TAG, "Play prompt failed: URI does not fit");
        return ESP_ERR_INVALID_ARG;
    }

    const esp_media_stream_id_t stream = APP_MEDIA_PROMPT_STREAM;
    bool busy = false;
    esp_err_t ret = stream_busy(player, stream, &busy);
    if (ret != ESP_OK) {
        return ret;
    }
    if (busy) {
        ret = esp_player_service_stop(player, stream);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Stop active prompt failed: %s", esp_err_to_name(ret));
            return ret;
        }
        if (wait) {
            esp_err_t idle = wait_stream_idle(player, stream);
            if (idle != ESP_OK) {
                return idle;
            }
        }
    }

    ret = esp_player_service_set_url(player, stream, uri);
    if (ret == ESP_OK) {
        ret = esp_player_service_play(player, stream);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Play '%s': %s", spiffs_basename, esp_err_to_name(ret));
        return ret;
    }
    return wait ? wait_stream_idle(player, stream) : ESP_OK;
}
