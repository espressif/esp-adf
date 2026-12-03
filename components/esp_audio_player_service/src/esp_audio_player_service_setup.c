/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "esp_log.h"

#include "esp_audio_player_service_setup.h"
#include "internal/esp_audio_player_service_priv.h"

static const char *TAG = "AUDIO_PLAYER_SERVICE_SETUP";

static bool aps_parent_outlet_diverged(esp_player_service_t *service,
                                       const esp_player_service_setup_t *cached)
{
    esp_player_service_info_t info = {0};
    if (esp_player_service_get_info(service, &info) != ESP_OK) {
        return false;
    }
    void *expected_codec = (cached->out_writer != NULL) ? NULL : cached->codec_dev;
    if (info.codec_dev != expected_codec) {
        return true;
    }
    if (info.codec_dev != NULL) {
        return false;
    }
    /* No codec in the parent: a live render then means a custom writer */
    return info.audio_render != NULL && cached->out_writer == NULL;
}

esp_err_t esp_audio_player_service_apply_setup(esp_player_service_t *service,
                                               const esp_audio_player_service_setup_t *cfg)
{
    if (service == NULL || cfg == NULL) {
        ESP_LOGE(TAG, "Apply setup failed: service or cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    if (!esp_audio_player_service_is_attached(service)) {
        ESP_LOGE(TAG, "Apply setup failed: service was not created by audio / video create");
        return ESP_ERR_NOT_FOUND;
    }

    esp_player_service_setup_t parent = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    (void)esp_audio_player_service_fill_parent_setup(service, &parent);

    parent.fixed_out_sample_info = cfg->fixed_out_sample_info;

    if (cfg->dev_name != NULL) {
        parent.out_writer = NULL;
        parent.out_ctx = NULL;
        parent.codec_dev = esp_audio_player_service_select_codec(cfg->dev_name);
        if (parent.codec_dev == NULL) {
            ESP_LOGE(TAG, "Board DAC '%s' not found", cfg->dev_name);
            return ESP_ERR_NOT_FOUND;
        }
    } else if (aps_parent_outlet_diverged(service, &parent)) {
        ESP_LOGE(TAG, "Apply setup failed: audio outlet was set by esp_player_service_apply_setup(); "
                      "set dev_name, or change the format there");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = esp_player_service_apply_setup(service, &parent);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to apply parent setup: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_audio_player_service_cache_parent_setup(service, &parent);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to cache parent setup: %s", esp_err_to_name(ret));
    }
    return ret;
}
