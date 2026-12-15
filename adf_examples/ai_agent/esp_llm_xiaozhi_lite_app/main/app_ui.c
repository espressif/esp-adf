/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "esp_board_manager.h"

#ifdef CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT
#include "dev_button.h"
#endif  /* CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT */

#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
#include "dev_display_lcd.h"
#include "esp_board_manager_includes.h"
#include "esp_lv_adapter.h"
#include "font_awesome.h"
#include "lvgl.h"
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */

#include "app_priv.h"

static const char *const TAG = "XZ_UI";

#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
#define APP_UI_STACK_BYTES  (7168U)
#define APP_UI_SPI_LINES    (4)
#define APP_UI_LOCK_MS      (200)
#define APP_UI_BG           (0x121212U)
#define APP_UI_PAD          (8)

LV_FONT_DECLARE(font_puhui_14_1);
LV_FONT_DECLARE(font_awesome_30_4);

struct app_screen {
    lv_display_t *display;
    lv_obj_t     *status;
    lv_obj_t     *emotion;
    lv_obj_t     *message;
    bool          lcd_inited;
    bool          adapter_inited;
};

static const char *emotion_glyph(const char *name)
{
    static const struct {
        const char *from;
        const char *to;
    } alias[] = {
        {"warning", "triangle_exclamation"},
        {"cloud_off", "cloud_slash"},
        {"cloud_download", "cloud_arrow_down"},
        {"download", "cloud_arrow_down"},
        {"cancel", "circle_xmark"},
        {"robot_2", "user_robot"},
    };
    const char *glyph = font_awesome_get_utf8(name);
    if (glyph != NULL) {
        return glyph;
    }
    for (size_t i = 0; i < sizeof(alias) / sizeof(alias[0]); i++) {
        if (strcmp(name, alias[i].from) == 0) {
            return font_awesome_get_utf8(alias[i].to);
        }
    }
    return font_awesome_get_utf8("neutral");
}

static esp_err_t register_panel(struct app_screen *screen, dev_display_lcd_handles_t *lcd,
                                dev_display_lcd_config_t *cfg)
{
    esp_lv_adapter_display_config_t disp;
    if (lcd == NULL || lcd->panel_handle == NULL || cfg == NULL || cfg->sub_type == NULL ||
        cfg->lcd_width == 0 || cfg->lcd_height == 0) {
        ESP_LOGE(TAG, "Start display failed: LCD configuration is incomplete");
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_DSI) == 0) {
        disp = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(lcd->panel_handle, lcd->io_handle, cfg->lcd_width,
                                                          cfg->lcd_height, ESP_LV_ADAPTER_ROTATE_0);
    } else if (strcmp(cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB) == 0 ||
               strcmp(cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB_3WIRE_SPI) == 0) {
        disp = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(lcd->panel_handle, lcd->io_handle, cfg->lcd_width,
                                                         cfg->lcd_height, ESP_LV_ADAPTER_ROTATE_0);
    } else {
        /* SPI stays in internal RAM. A PSRAM framebuffer makes the driver allocate a
         * bounce buffer on every flush, which fails once WakeNet is resident. */
        disp = ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(lcd->panel_handle, lcd->io_handle,
                                                                       cfg->lcd_width, cfg->lcd_height,
                                                                       ESP_LV_ADAPTER_ROTATE_0);
        disp.profile.buffer_height = APP_UI_SPI_LINES;
    }
    disp.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE;
#ifdef CONFIG_SPIRAM
    if (strcmp(cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_SPI) != 0) {
        disp.profile.use_psram = true;
    }
#endif  /* CONFIG_SPIRAM */
    screen->display = esp_lv_adapter_register_display(&disp);
    if (screen->display == NULL) {
        ESP_LOGE(TAG, "Start display failed: adapter returned NULL");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static lv_obj_t *add_label(lv_obj_t *parent, const lv_font_t *font, lv_align_t align, int y, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == NULL) {
        return NULL;
    }
    int32_t width = lv_obj_get_width(parent);
    if (width > APP_UI_PAD) {
        lv_obj_set_width(label, width - APP_UI_PAD);
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_align(label, align, 0, y);
    lv_label_set_text(label, text);
    return label;
}

static esp_err_t build_screen(struct app_screen *screen)
{
    esp_err_t ret = esp_lv_adapter_lock(APP_UI_LOCK_MS);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start display failed: lock returned %s", esp_err_to_name(ret));
        return ret;
    }
    lv_obj_t *root = lv_screen_active();
    lv_obj_set_style_bg_color(root, lv_color_hex(APP_UI_BG), 0);
    lv_obj_set_style_text_color(root, lv_color_white(), 0);
    lv_obj_set_style_text_font(root, &font_puhui_14_1, 0);
    lv_obj_update_layout(root);
    screen->status = add_label(root, &font_puhui_14_1, LV_ALIGN_TOP_MID, APP_UI_PAD, "启动中…");
    screen->emotion = add_label(root, &font_awesome_30_4, LV_ALIGN_CENTER, 0, emotion_glyph("neutral"));
    screen->message = add_label(root, &font_puhui_14_1, LV_ALIGN_BOTTOM_MID, -APP_UI_PAD, "");
    esp_lv_adapter_unlock();
    if (screen->status == NULL || screen->emotion == NULL || screen->message == NULL) {
        ESP_LOGE(TAG, "Start display failed: label allocation failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t screen_stop(struct app_screen *screen)
{
    esp_err_t first_err = ESP_OK;
    if (screen->status != NULL || screen->emotion != NULL || screen->message != NULL) {
        esp_err_t  ret = esp_lv_adapter_lock(-1);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop display failed: lock returned %s", esp_err_to_name(ret));
            first_err = ret;
        } else {
            if (screen->status != NULL) {
                lv_obj_delete(screen->status);
            }
            if (screen->emotion != NULL) {
                lv_obj_delete(screen->emotion);
            }
            if (screen->message != NULL) {
                lv_obj_delete(screen->message);
            }
            screen->status = NULL;
            screen->emotion = NULL;
            screen->message = NULL;
            esp_lv_adapter_unlock();
        }
    }
    if (screen->display != NULL) {
        esp_err_t ret = esp_lv_adapter_unregister_display(screen->display);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop display failed: %s", esp_err_to_name(ret));
            if (first_err == ESP_OK) {
                first_err = ret;
            }
        }
        screen->display = NULL;
    }
    if (screen->adapter_inited) {
        esp_err_t ret = esp_lv_adapter_deinit();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop display failed: %s", esp_err_to_name(ret));
            if (first_err == ESP_OK) {
                first_err = ret;
            }
        }
        screen->adapter_inited = false;
    }
    if (screen->lcd_inited) {
        esp_err_t ret = esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop display failed: %s", esp_err_to_name(ret));
            if (first_err == ESP_OK) {
                first_err = ret;
            }
        }
        screen->lcd_inited = false;
    }
    return first_err;
}

static esp_err_t screen_start(struct app_screen *screen)
{
    esp_err_t ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    if (ret == ESP_BOARD_ERR_MANAGER_DEVICE_NOT_FOUND || ret == ESP_BOARD_ERR_DEVICE_NOT_FOUND) {
        ESP_LOGW(TAG, "Start display: board has no LCD");
        return ESP_ERR_NOT_FOUND;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start display failed: %s", esp_err_to_name(ret));
        return ret;
    }
    screen->lcd_inited = true;

    dev_display_lcd_handles_t *lcd = NULL;
    dev_display_lcd_config_t *cfg = NULL;
    ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&lcd);
    if (ret == ESP_OK) {
        ret = esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, (void **)&cfg);
    }
    if (ret != ESP_OK) {
        return ret;
    }

    esp_lv_adapter_config_t adapter = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter.task_stack_size = APP_UI_STACK_BYTES;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    adapter.task_core_id = 1;
#else
    adapter.task_core_id = 0;
#endif  /* CONFIG_SOC_CPU_CORES_NUM > 1 */
#ifdef CONFIG_SPIRAM
    adapter.stack_in_psram = true;
#endif  /* CONFIG_SPIRAM */
    ret = esp_lv_adapter_init(&adapter);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start display failed: %s", esp_err_to_name(ret));
        return ret;
    }
    screen->adapter_inited = true;
    ret = register_panel(screen, lcd, cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_lv_adapter_start();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start display failed: %s", esp_err_to_name(ret));
        return ret;
    }
    return build_screen(screen);
}
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */

#if defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT)
static void boot_click(void *handle, void *ctx)
{
    (void)handle;
    app_t *app = ctx;
    if (atomic_load(&app->agent_running)) {
        app_notify(app, APP_EVENT_TOGGLE, ESP_OK);
    } else {
        xEventGroupSetBits(app->events, APP_CONFIG_REQUEST);
    }
}
#endif  /* defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT) */

esp_err_t app_ui_start(app_t *app)
{
    if (app == NULL) {
        ESP_LOGE(TAG, "Start UI failed: argument is invalid");
        return ESP_ERR_INVALID_ARG;
    }
#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
    struct app_screen *screen = calloc(1, sizeof(*screen));
    if (screen == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = screen_start(screen);
    if (ret == ESP_ERR_NOT_FOUND) {
        free(screen);
    } else if (ret != ESP_OK) {
        if (screen_stop(screen) == ESP_OK) {
            free(screen);
        } else {
            app->screen = screen;
        }
        return ret;
    } else {
        app->screen = screen;
    }
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */
#if defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT)
    dev_button_handles_t *buttons = NULL;
    esp_err_t button_ret = esp_board_manager_get_device_handle(CONFIG_XIAOZHI_LITE_BOOT_DEVICE, (void **)&buttons);
    if (button_ret != ESP_OK || buttons == NULL || buttons->num_buttons == 0) {
        ESP_LOGW(TAG, "Start BOOT button: device '%s' unavailable", CONFIG_XIAOZHI_LITE_BOOT_DEVICE);
    } else {
        button_ret = iot_button_register_cb(buttons->button_handles[0], BUTTON_SINGLE_CLICK, NULL, boot_click, app);
        if (button_ret != ESP_OK) {
            ESP_LOGE(TAG, "Start BOOT button failed: %s", esp_err_to_name(button_ret));
            return button_ret;
        }
        app->boot_button = buttons->button_handles[0];
    }
#endif  /* defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT) */
    ESP_LOGI(TAG, "Create 'ui': ready");
    return ESP_OK;
}

void app_ui_set(app_t *app, const char *status, const char *emotion, const char *message)
{
    if (app == NULL) {
        ESP_LOGE(TAG, "Update UI failed: argument is invalid");
        return;
    }
#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
    if (app->screen == NULL || (status == NULL && emotion == NULL && message == NULL)) {
        return;
    }
    if (esp_lv_adapter_lock(APP_UI_LOCK_MS) != ESP_OK) {
        ESP_LOGW(TAG, "Update display: lock timed out");
        return;
    }
    if (status != NULL) {
        lv_label_set_text(app->screen->status, status);
    }
    if (emotion != NULL) {
        lv_label_set_text(app->screen->emotion, emotion_glyph(emotion));
    }
    if (message != NULL) {
        lv_label_set_text(app->screen->message, message);
    }
    esp_lv_adapter_unlock();
#else
    (void)status;
    (void)emotion;
    (void)message;
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */
}

esp_err_t app_ui_stop(app_t *app)
{
    if (app == NULL) {
        ESP_LOGE(TAG, "Stop UI failed: argument is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_OK;
#if defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT)
    if (app->boot_button != NULL) {
        esp_err_t button_ret = iot_button_unregister_cb(app->boot_button, BUTTON_SINGLE_CLICK, NULL);
        if (button_ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop BOOT button failed: %s", esp_err_to_name(button_ret));
            result = button_ret;
        }
        app->boot_button = NULL;
    }
#endif  /* defined(CONFIG_XIAOZHI_LITE_BOOT_BUTTON) && defined(CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT) */
#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
    if (app->screen != NULL) {
        esp_err_t ret = screen_stop(app->screen);
        if (ret != ESP_OK && result == ESP_OK) {
            result = ret;
        }
        free(app->screen);
        app->screen = NULL;
    }
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */
    return result;
}
