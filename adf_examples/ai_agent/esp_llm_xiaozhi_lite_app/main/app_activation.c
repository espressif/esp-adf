/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <string.h>

#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_log.h"
#include "soc/soc_caps.h"
#if SOC_HMAC_SUPPORTED
#include "esp_hmac.h"
#endif  /* SOC_HMAC_SUPPORTED */

#include "app_priv.h"
#include "esp_xiaozhi_info.h"

#define APP_INFO_ATTEMPTS        (10U)
#define APP_ACTIVATE_ATTEMPTS    (10U)
#define APP_ACTIVATE_PENDING_MS  (3000U)
#define APP_ACTIVATION_POLL_MS   (10000U)
#define APP_RETRY_BASE_SEC       (10U)
#define APP_RETRY_MAX_SEC        (60U)

static const char *const TAG = "XZ_ACTIVATION";

#if SOC_HMAC_SUPPORTED && defined(ESP_EFUSE_BLOCK_USR_DATA)
static bool read_efuse_serial(char *out, size_t capacity)
{
    uint8_t raw[32] = {0};
    if (esp_efuse_read_field_blob(ESP_EFUSE_USER_DATA, raw, sizeof(raw) * 8) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    while (len < sizeof(raw) && raw[len] != 0) {
        if (raw[len] < 0x20 || raw[len] > 0x7E) {
            ESP_LOGW(TAG, "Read eFuse serial: non-textual value, using activation v1");
            return false;
        }
        len++;
    }
    bool nonblank = false;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] != ' ') {
            nonblank = true;
            break;
        }
    }
    bool zero_pad = true;
    for (size_t i = len; i < sizeof(raw); i++) {
        if (raw[i] != 0) {
            zero_pad = false;
            break;
        }
    }
    if (len > 0 && nonblank && zero_pad && len < capacity) {
        memcpy(out, raw, len);
        out[len] = '\0';
        return true;
    }
    for (size_t i = 0; i < sizeof(raw); i++) {
        if (raw[i] != 0) {
            ESP_LOGW(TAG, "Read eFuse serial: blank or non-textual value, using activation v1");
            break;
        }
    }
    return false;
}

static esp_err_t sign_efuse_challenge(void *ctx, const uint8_t *challenge, size_t length, uint8_t hmac[32])
{
    (void)ctx;
    esp_err_t ret = esp_hmac_calculate(HMAC_KEY0, challenge, length, hmac);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HMAC calculation failed: %s", esp_err_to_name(ret));
    }
    return ret;
}
#endif  /* SOC_HMAC_SUPPORTED && defined(ESP_EFUSE_BLOCK_USR_DATA) */

static esp_err_t announce_code(app_t *app, const esp_xiaozhi_chat_info_t *info)
{
    ESP_LOGI(TAG, "Activate 'device': %s, code %s",
             info->activation_message != NULL ? info->activation_message : "",
             info->activation_code != NULL ? info->activation_code : "");
    app_ui_set(app, "激活设备", "link", info->activation_code);
    esp_err_t ret = app_prompt(app, "activation.ogg");
    if (ret != ESP_OK || info->activation_code == NULL) {
        return ret;
    }
    for (const char *digit = info->activation_code; *digit != '\0'; digit++) {
        if (*digit >= '0' && *digit <= '9') {
            char name[] = {*digit, '.', 'o', 'g', 'g', '\0'};
            ret = app_prompt(app, name);
            if (ret != ESP_OK) {
                return ret;  /* Prompt helper already logged. */
            }
        }
    }
    return ESP_OK;
}

esp_err_t app_activation(app_t *app)
{
    if (app == NULL) {
        ESP_LOGE(TAG, "Activate device failed: argument is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    char serial[33] = {0};
    esp_xiaozhi_chat_bootstrap_config_t bootstrap = {0};
    const esp_xiaozhi_chat_bootstrap_config_t *bootstrap_ptr = NULL;
#if SOC_HMAC_SUPPORTED && defined(ESP_EFUSE_BLOCK_USR_DATA)
    if (read_efuse_serial(serial, sizeof(serial))) {
        bootstrap.serial_number = serial;
        bootstrap.sign_challenge = sign_efuse_challenge;
        bootstrap_ptr = &bootstrap;
        ESP_LOGD(TAG, "Activate 'device': v2 serial %s", serial);
    }
#else
    (void)serial;
    (void)bootstrap;
#endif  /* SOC_HMAC_SUPPORTED && defined(ESP_EFUSE_BLOCK_USR_DATA) */
    bool announced = false;
    bool ota_attempted = false;
    unsigned failures = 0;
    unsigned retry_delay_s = APP_RETRY_BASE_SEC;
    for (;;) {
        app_ui_set(app, "检查版本…", NULL, NULL);
        esp_xiaozhi_chat_info_t info = {0};
        esp_err_t ret = esp_xiaozhi_chat_get_info_with_config(&info, bootstrap_ptr);
        if (ret != ESP_OK) {
            esp_xiaozhi_chat_free_info(&info);
            failures++;
            ESP_LOGW(TAG, "Get activation: attempt %u/%u, %s", failures, APP_INFO_ATTEMPTS, esp_err_to_name(ret));
            if (failures >= APP_INFO_ATTEMPTS) {
                ESP_LOGE(TAG, "Activate device failed: retries exhausted");
                return ret;
            }
            char msg[72];
            snprintf(msg, sizeof(msg), "检查更新失败，%u秒后重试 (%u/%u)",
                     retry_delay_s, failures, APP_INFO_ATTEMPTS);
            app_ui_set(app, "错误", "cloud_off", msg);
            (void)app_prompt(app, "exclamation.ogg");
            vTaskDelay(pdMS_TO_TICKS(retry_delay_s * 1000U));
            if (retry_delay_s < APP_RETRY_MAX_SEC) {
                retry_delay_s *= 2U;
                if (retry_delay_s > APP_RETRY_MAX_SEC) {
                    retry_delay_s = APP_RETRY_MAX_SEC;
                }
            }
            continue;
        }
        failures = 0;
        retry_delay_s = APP_RETRY_BASE_SEC;
        if (info.has_new_version && !ota_attempted) {
            ota_attempted = true;
            ret = app_ota_update(app, &info);
            if (ret != ESP_OK) {
                esp_xiaozhi_chat_free_info(&info);
                return ret;
            }
        }
        bool pending = info.has_activation_code || info.has_activation_challenge;
        if (!pending) {
            if (info.has_mqtt_config) {
                app->transport = ESP_LLM_XIAOZHI_TRANSPORT_MQTT;
            } else if (info.has_websocket_config) {
                app->transport = ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET;
            } else {
                app->transport = ESP_LLM_XIAOZHI_TRANSPORT_AUTO;
            }
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGI(TAG, "Create 'activation': ready");
            return ESP_OK;
        }
        if (info.has_activation_code && !announced) {
            esp_err_t prompt_ret = announce_code(app, &info);
            if (prompt_ret != ESP_OK) {
                ESP_LOGW(TAG, "Announce activation code failed: %s", esp_err_to_name(prompt_ret));
            } else {
                announced = true;
            }
        }
        if (info.has_activation_challenge) {
            bool activated = false;
            for (unsigned attempt = 0; attempt < APP_ACTIVATE_ATTEMPTS; attempt++) {
                ESP_LOGD(TAG, "Activate device: attempt %u/%u", attempt + 1, APP_ACTIVATE_ATTEMPTS);
                esp_err_t act_ret = esp_xiaozhi_chat_activate(&info, bootstrap_ptr);
                if (act_ret == ESP_OK) {
                    activated = true;
                    break;
                }
                if (act_ret == ESP_ERR_TIMEOUT) {
                    vTaskDelay(pdMS_TO_TICKS(APP_ACTIVATE_PENDING_MS));
                } else {
                    ESP_LOGW(TAG, "Activate device failed: %s", esp_err_to_name(act_ret));
                    vTaskDelay(pdMS_TO_TICKS(APP_ACTIVATION_POLL_MS));
                }
            }
            if (!activated) {
                ESP_LOGW(TAG, "Activation challenge still pending after %u attempts; refreshing server info",
                         APP_ACTIVATE_ATTEMPTS);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(APP_ACTIVATION_POLL_MS));
        }
        esp_xiaozhi_chat_free_info(&info);
    }
}
