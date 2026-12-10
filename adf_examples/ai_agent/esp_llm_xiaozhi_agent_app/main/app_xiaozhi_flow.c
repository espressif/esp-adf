/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "app_xiaozhi_flow.h"

#include <stdio.h>
#include <string.h>

#include "xiaozhi_app_display.h"
#include "app_prompt.h"
#include "app_xiaozhi_ota.h"
#include "app_xiaozhi_strings.h"
#include "esp_log.h"
#include "esp_xiaozhi_info.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "APP_XZ_FLOW";

#define GET_INFO_RETRY_MAX       10
#define ACTIVATION_POLL_SEC      10
#define GET_INFO_FAIL_DELAY_SEC  10

void app_xiaozhi_alert(esp_player_service_t *player, const char *status,
                       const char *message, const char *emotion,
                       const char *sound_basename, bool wait)
{
    ESP_LOGD(TAG, "Alert: [%s] %s: %s", emotion != NULL ? emotion : "-",
             status != NULL ? status : "-", message != NULL ? message : "");
    if (status != NULL) {
        xiaozhi_app_display_set_status(status);
    }
    if (message != NULL) {
        xiaozhi_app_display_set_message(message);
    }
    if (emotion != NULL) {
        xiaozhi_app_display_set_emotion(emotion);
    }
    if (player != NULL && sound_basename != NULL && sound_basename[0] != '\0') {
        (void)app_prompt_play(player, sound_basename, wait);
    }
}

void app_xiaozhi_show_session(app_xiaozhi_session_t session)
{
    switch (session) {
        case APP_XIAOZHI_SESSION_STANDBY:
            xiaozhi_app_display_set_status(XZ_STR_STANDBY);
            xiaozhi_app_display_set_emotion("neutral");
            xiaozhi_app_display_set_message("");
            break;
        case APP_XIAOZHI_SESSION_CONNECTING:
            xiaozhi_app_display_set_status(XZ_STR_CONNECTING);
            xiaozhi_app_display_set_emotion("neutral");
            break;
        case APP_XIAOZHI_SESSION_LISTENING:
            xiaozhi_app_display_set_status(XZ_STR_LISTENING);
            xiaozhi_app_display_set_emotion("neutral");
            break;
        case APP_XIAOZHI_SESSION_SPEAKING:
            xiaozhi_app_display_set_status(XZ_STR_SPEAKING);
            break;
        case APP_XIAOZHI_SESSION_OFFLINE:
            xiaozhi_app_display_set_status(XZ_STR_OFFLINE);
            xiaozhi_app_display_set_emotion("sad");
            break;
        default:
            break;
    }
}

static void show_activation_code(esp_player_service_t *player,
                                 const char *code,
                                 const char *message)
{
    if (code == NULL || message == NULL) {
        return;
    }
    app_xiaozhi_alert(player, XZ_STR_ACTIVATION, message, "thinking", XZ_SOUND_ACTIVATION, true);
    for (const char *p = code; *p != '\0'; p++) {
        if (*p >= '0' && *p <= '9') {
            char name[] = {*p, '.', 'o', 'g', 'g', '\0'};
            (void)app_prompt_play(player, name, true);
        }
    }
}

static bool activation_pending(const esp_xiaozhi_chat_info_t *info)
{
    return info != NULL && (info->has_activation_code || info->has_activation_challenge);
}

static esp_err_t get_info_with_retry(esp_xiaozhi_chat_info_t *info)
{
    int retry_delay_sec = GET_INFO_FAIL_DELAY_SEC;
    for (int attempt = 0; attempt < GET_INFO_RETRY_MAX; attempt++) {
        xiaozhi_app_display_set_status(XZ_STR_CHECKING_VERSION);
        memset(info, 0, sizeof(*info));
        esp_err_t ret = esp_xiaozhi_chat_get_info(info);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
        esp_xiaozhi_chat_free_info(info);
        ESP_LOGW(TAG, "Get info: attempt %d/%d, %s", attempt + 1, GET_INFO_RETRY_MAX,
                 esp_err_to_name(ret));
        for (int i = 0; i < retry_delay_sec; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (retry_delay_sec < 60) {
            retry_delay_sec *= 2;
        }
    }
    return ESP_FAIL;
}

static void show_activation_done(esp_player_service_t *player, const esp_xiaozhi_chat_info_t *info)
{
    char version_msg[64];
    const char *msg = "";
    if (info != NULL && info->current_version != NULL && info->current_version[0] != '\0') {
        snprintf(version_msg, sizeof(version_msg), "%s%s", XZ_STR_VERSION, info->current_version);
        msg = version_msg;
    }
    app_xiaozhi_alert(player, XZ_STR_STANDBY, msg, "neutral", XZ_SOUND_SUCCESS, true);
}

esp_err_t app_xiaozhi_run_activation(esp_player_service_t *player)
{
    xiaozhi_app_display_set_status(XZ_STR_LOADING_PROTOCOL);
    xiaozhi_app_display_set_emotion("neutral");

    esp_xiaozhi_chat_info_t info = {0};
    esp_err_t ret = get_info_with_retry(&info);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get info failed: retries exhausted");
        app_xiaozhi_alert(player, XZ_STR_ERROR, "登录服务器失败", "sad", XZ_SOUND_EXCLAMATION, true);
        return ret;
    }

    if (info.has_new_version && info.firmware_url != NULL && info.firmware_url[0] != '\0') {
        ESP_LOGD(TAG, "New firmware: %s", info.firmware_version != NULL ? info.firmware_version : "");
        esp_err_t ota_ret = app_xiaozhi_ota_upgrade(player, info.firmware_url, info.firmware_version);
        if (ota_ret != ESP_OK) {
            ESP_LOGW(TAG, "OTA: continue without upgrade, %s", esp_err_to_name(ota_ret));
        }
    }

    if (!activation_pending(&info)) {
        show_activation_done(player, &info);
        esp_xiaozhi_chat_free_info(&info);
        return ESP_OK;
    }

    xiaozhi_app_display_set_status(XZ_STR_ACTIVATION);
    if (info.has_activation_code && info.activation_code != NULL) {
        const char *msg = info.activation_message != NULL ? info.activation_message : "";
        show_activation_code(player, info.activation_code, msg);
    } else {
        app_xiaozhi_alert(player, XZ_STR_ACTIVATION,
                          info.activation_message != NULL ? info.activation_message : "",
                          "thinking", XZ_SOUND_ACTIVATION, true);
    }
    esp_xiaozhi_chat_free_info(&info);

    while (true) {
        ESP_LOGD(TAG, "Wait for device activation");
        vTaskDelay(pdMS_TO_TICKS(ACTIVATION_POLL_SEC * 1000));

        memset(&info, 0, sizeof(info));
        ret = esp_xiaozhi_chat_get_info(&info);
        if (ret != ESP_OK) {
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGW(TAG, "Activation poll: %s", esp_err_to_name(ret));
            continue;
        }
        if (!activation_pending(&info)) {
            show_activation_done(player, &info);
            esp_xiaozhi_chat_free_info(&info);
            return ESP_OK;
        }
        if (info.has_activation_challenge) {
            esp_err_t act_ret = esp_xiaozhi_chat_activate(&info, NULL);
            if (act_ret != ESP_OK && act_ret != ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "Activation challenge: %s", esp_err_to_name(act_ret));
            }
        }
        esp_xiaozhi_chat_free_info(&info);
    }
}
