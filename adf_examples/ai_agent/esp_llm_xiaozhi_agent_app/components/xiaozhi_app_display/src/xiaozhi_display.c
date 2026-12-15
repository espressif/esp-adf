/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "xiaozhi_display_priv.h"

#include <string.h>

#include "dev_display_lcd.h"
#include "esp_board_manager_includes.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "XZ_APP_DISPLAY";

static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
static portMUX_TYPE s_lock_init_mux = portMUX_INITIALIZER_UNLOCKED;

static const xiaozhi_app_display_ops_t *s_ops;
static void *s_ctx;
static bool s_inited;

static void lock_api(void)
{
    if (s_lock == NULL) {
        portENTER_CRITICAL(&s_lock_init_mux);
        if (s_lock == NULL) {
            s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        }
        portEXIT_CRITICAL(&s_lock_init_mux);
    }
    (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock_api(void)
{
    (void)xSemaphoreGive(s_lock);
}

esp_err_t xiaozhi_board_lcd_acquire(xiaozhi_board_lcd_t *out)
{
    if (out == NULL) {
        ESP_LOGE(TAG, "Open board LCD failed: output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    esp_err_t ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    if (ret != ESP_OK) {
        if (ret == ESP_BOARD_ERR_MANAGER_DEVICE_NOT_FOUND || ret == ESP_BOARD_ERR_DEVICE_NOT_FOUND) {
            ESP_LOGW(TAG, "Board LCD: no panel, running headless");
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGE(TAG, "Board LCD init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    out->owned = true;

    dev_display_lcd_handles_t *handles = NULL;
    dev_display_lcd_config_t *cfg = NULL;
    ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&handles);
    if (ret != ESP_OK || handles == NULL || handles->panel_handle == NULL) {
        xiaozhi_board_lcd_release(out);
        ESP_LOGE(TAG, "Open board LCD failed: panel handle is unavailable");
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
    }
    ret = esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&cfg);
    if (ret != ESP_OK || cfg == NULL || cfg->sub_type == NULL || cfg->lcd_width == 0 || cfg->lcd_height == 0) {
        xiaozhi_board_lcd_release(out);
        ESP_LOGE(TAG, "Open board LCD failed: configuration is invalid");
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_ARG;
    }

    out->panel = handles->panel_handle;
    out->io = handles->io_handle;
    out->sub_type = cfg->sub_type;
    out->width = cfg->lcd_width;
    out->height = cfg->lcd_height;
    out->is_rgb565 = (cfg->frame_format == DEV_DISPLAY_LCD_FRAME_FORMAT_RGB565_LE || cfg->frame_format == DEV_DISPLAY_LCD_FRAME_FORMAT_RGB565_BE);
    out->swap_rgb565_bytes = (cfg->frame_format == DEV_DISPLAY_LCD_FRAME_FORMAT_RGB565_BE);
    return ESP_OK;
}

void xiaozhi_board_lcd_release(xiaozhi_board_lcd_t *lcd)
{
    if (lcd == NULL) {
        return;
    }
    if (lcd->owned) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    }
    memset(lcd, 0, sizeof(*lcd));
}

esp_err_t xiaozhi_app_display_init(const xiaozhi_app_display_cfg_t *cfg)
{
    lock_api();
    if (s_inited) {
        unlock_api();
        ESP_LOGE(TAG, "Init failed: display already started");
        return ESP_ERR_INVALID_STATE;
    }

    xiaozhi_app_display_cfg_t effective = cfg != NULL ? *cfg : XIAOZHI_APP_DISPLAY_CFG_DEFAULT();

    if (effective.custom_ops != NULL) {
        s_ops = effective.custom_ops;
        s_ctx = effective.custom_ctx;
        s_inited = true;
        unlock_api();
        ESP_LOGI(TAG, "Create 'display': custom backend");
        return ESP_OK;
    }

    const xiaozhi_app_display_emotion_t *table = NULL;
    size_t count = 0;
    if (effective.emotions != NULL || effective.emotion_count > 0) {
        esp_err_t vret = xiaozhi_emotion_validate_table(effective.emotions, effective.emotion_count);
        if (vret != ESP_OK) {
            unlock_api();
            ESP_LOGE(TAG, "Init failed: invalid emotion table");
            return vret;
        }
        table = effective.emotions;
        count = effective.emotion_count;
    } else {
        table = xiaozhi_emotion_default_table(&count);
    }

    const xiaozhi_app_display_ops_t *ops = NULL;
    void *ctx = NULL;
    esp_err_t ret = xiaozhi_display_backend_init(&effective, table, count, &ops, &ctx);
    if (ret == ESP_ERR_NOT_FOUND) {
        s_ops = NULL;
        s_ctx = NULL;
        s_inited = true;
        unlock_api();
        return ESP_OK;
    }
    if (ret == ESP_OK) {
        s_ops = ops;
        s_ctx = ctx;
        s_inited = true;
    }
    unlock_api();
    return ret;
}

void xiaozhi_app_display_deinit(void)
{
    lock_api();
    const xiaozhi_app_display_ops_t *ops = s_ops;
    void *ctx = s_ctx;
    s_ops = NULL;
    s_ctx = NULL;
    s_inited = false;
    if (ops != NULL && ops->deinit != NULL) {
        ops->deinit(ctx);
    }
    unlock_api();
}

void xiaozhi_app_display_set_status(const char *status)
{
    const char *text = status != NULL ? status : "";
    if (status != NULL) {
        ESP_LOGD(TAG, "Set status: %s", status);
    }
    lock_api();
    if (s_inited && s_ops != NULL && s_ops->set_status != NULL) {
        s_ops->set_status(text, s_ctx);
    }
    unlock_api();
}

void xiaozhi_app_display_set_emotion(const char *emotion)
{
    const char *name = (emotion != NULL && emotion[0] != '\0') ? emotion : NULL;
    if (name != NULL) {
        ESP_LOGD(TAG, "Set emotion: %s", name);
    }
    lock_api();
    if (s_inited && s_ops != NULL && s_ops->set_emotion != NULL) {
        s_ops->set_emotion(name, s_ctx);
    }
    unlock_api();
}

void xiaozhi_app_display_set_message(const char *message)
{
    const char *text = message != NULL ? message : "";
    lock_api();
    if (s_inited && s_ops != NULL && s_ops->set_message != NULL) {
        s_ops->set_message(text, s_ctx);
    }
    unlock_api();
}
