/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "esp_check.h"
#include "esp_player_service_playback.h"

#include "esp_player.h"
#include "esp_player_service.h"

#include "esp_video_player_service.h"

static const char *TAG = "VIDEO_PLAYER_CTRL";

static esp_err_t require_video(esp_player_service_t *service)
{
    esp_player_service_info_t info = {0};
    ESP_RETURN_ON_ERROR(esp_player_service_get_info(service, &info), TAG, "Get player info");
    return info.video_render ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

esp_err_t esp_video_player_service_get_track_num(esp_player_service_t *service,
                                                 esp_media_stream_id_t stream,
                                                 esp_player_track_type_t type,
                                                 uint16_t *out_num)
{
    if (out_num == NULL || type >= ESP_PLAYER_TRACK_TYPE_MAX) {
        ESP_LOGE(TAG, "Get track num failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(require_video(service), TAG, "Check video output");
    return esp_player_service_get_track_num(service, stream, type, out_num);
}

esp_err_t esp_video_player_service_get_track_info(esp_player_service_t *service,
                                                  esp_media_stream_id_t stream,
                                                  esp_player_track_type_t type,
                                                  uint16_t track_idx,
                                                  esp_player_track_info_t *out_info)
{
    if (out_info == NULL || type >= ESP_PLAYER_TRACK_TYPE_MAX) {
        ESP_LOGE(TAG, "Get track info failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(require_video(service), TAG, "Check video output");
    return esp_player_service_get_track_info(service, stream, type, track_idx, out_info);
}

esp_err_t esp_video_player_service_enable_track(esp_player_service_t *service,
                                                esp_media_stream_id_t stream,
                                                esp_player_track_type_t type,
                                                uint16_t track_idx,
                                                bool enable)
{
    if (type >= ESP_PLAYER_TRACK_TYPE_MAX) {
        ESP_LOGE(TAG, "Enable track failed: invalid track type");
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(require_video(service), TAG, "Check video output");
    return esp_player_service_enable_track(service, stream, type, track_idx, enable);
}
