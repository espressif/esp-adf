/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "xiaozhi_display_priv.h"

#include <stdlib.h>
#include <string.h>

#include "dev_display_lcd.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lvgl.h"

/* Linked by LVGL v9 but not re-exported by lvgl.h */
extern void lv_image_cache_drop(const void *src);

LV_FONT_DECLARE(font_puhui_20_4);

#define LVGL_POLL_MS          20
#define LVGL_LOCK_TIMEOUT_MS  200
#define LVGL_SPI_BUF_LINES    20

static const char *TAG = "XZ_DISPLAY_LVGL";

typedef struct {
    uint8_t        *data;
    size_t          cap;
    lv_image_dsc_t  dsc;
} lvgl_slot_t;

typedef struct {
    xiaozhi_board_lcd_t                  lcd;
    lv_display_t                        *disp;
    bool                                 own_lvgl;
    lv_obj_t                            *status_label;
    lv_obj_t                            *message_label;
    lv_obj_t                            *face_stage;
    lv_obj_t                            *face_img;
    lv_obj_t                            *face_label;
    lv_timer_t                          *timer;
    lv_image_dsc_t                       static_rgb565_dsc;
    const xiaozhi_app_display_emotion_t *table;
    size_t                               count;
    const xiaozhi_app_display_emotion_t *current;
    bool                                 current_failed;
    xiaozhi_player_t                    *player;
    SemaphoreHandle_t                    frame_lock;
    lvgl_slot_t                          slots[2];
    int                                  disp_slot;
    int                                  pending_slot;
    bool                                 pending_still;
    bool                                 pending_error;
    const xiaozhi_app_display_emotion_t *active_entry;
    uint32_t                             active_gen;
} lvgl_ctx_t;

static esp_err_t start_lvgl_adapter(lvgl_ctx_t *lv, int *out_w, int *out_h)
{
    esp_err_t ret = xiaozhi_board_lcd_acquire(&lv->lcd);
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
#if CONFIG_SOC_CPU_CORES_NUM > 1
    adapter_cfg.task_core_id = 1;
#else
    adapter_cfg.task_core_id = 0;
#endif  /* CONFIG_SOC_CPU_CORES_NUM > 1 */
#ifdef CONFIG_SPIRAM
    adapter_cfg.stack_in_psram = true;
#endif  /* CONFIG_SPIRAM */
    ret = esp_lv_adapter_init(&adapter_cfg);
    if (ret != ESP_OK) {
        xiaozhi_board_lcd_release(&lv->lcd);
        ESP_LOGE(TAG, "Init failed: LVGL adapter returned %s", esp_err_to_name(ret));
        return ret;
    }
    lv->own_lvgl = true;

    esp_lv_adapter_display_config_t disp_cfg;
    bool spi_panel = false;
    if (strcmp(lv->lcd.sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_DSI) == 0) {
        disp_cfg = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(lv->lcd.panel, lv->lcd.io,
                                                              lv->lcd.width, lv->lcd.height,
                                                              ESP_LV_ADAPTER_ROTATE_0);
        disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE;
    } else if (strcmp(lv->lcd.sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB) == 0 ||
               strcmp(lv->lcd.sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB_3WIRE_SPI) == 0) {
        disp_cfg = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(lv->lcd.panel, lv->lcd.io,
                                                             lv->lcd.width, lv->lcd.height,
                                                             ESP_LV_ADAPTER_ROTATE_0);
        disp_cfg.tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE;
    } else {
        /* 20-line internal DMA buffer avoids per-flush bounce malloc under WakeNet. */
        spi_panel = true;
        disp_cfg = ESP_LV_ADAPTER_DISPLAY_SPI_WITHOUT_PSRAM_DEFAULT_CONFIG(lv->lcd.panel, lv->lcd.io,
                                                                           lv->lcd.width, lv->lcd.height,
                                                                           ESP_LV_ADAPTER_ROTATE_0);
        disp_cfg.profile.buffer_height = LVGL_SPI_BUF_LINES;
    }
#ifdef CONFIG_SPIRAM
    if (!spi_panel) {
        disp_cfg.profile.use_psram = true;
    }
#endif  /* CONFIG_SPIRAM */

    lv->disp = esp_lv_adapter_register_display(&disp_cfg);
    if (lv->disp == NULL || esp_lv_adapter_start() != ESP_OK) {
        ESP_LOGE(TAG, "Init failed: LVGL display registration failed");
        return ESP_FAIL;
    }
    *out_w = lv->lcd.width;
    *out_h = lv->lcd.height;
    ESP_LOGD(TAG, "Register 'lvgl': %ux%u %s", lv->lcd.width, lv->lcd.height, lv->lcd.sub_type);
    return ESP_OK;
}

static void on_player_frame(const xiaozhi_frame_t *frame, void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    size_t pixels = (size_t)frame->width * frame->height;
    size_t color_bytes = pixels * sizeof(uint16_t);
    size_t alpha_bytes = frame->alpha != NULL ? pixels : 0;
    size_t total = color_bytes + alpha_bytes;
    if (pixels == 0 || total < color_bytes) {
        return;
    }

    /* Claim the non-displayed slot only if this frame belongs to the active emotion generation. */
    uint32_t gen = frame->gen;
    (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
    if (lv->active_gen != gen) {
        (void)xSemaphoreGive(lv->frame_lock);
        return;
    }
    int w = (lv->disp_slot == 0) ? 1 : 0;
    lv->pending_slot = -1;
    (void)xSemaphoreGive(lv->frame_lock);

    lvgl_slot_t *slot = &lv->slots[w];
    if (total > slot->cap) {
        uint8_t *buf = realloc(slot->data, total);
        if (buf == NULL) {
            (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
            if (lv->active_gen == gen) {
                lv->pending_error = true;
            }
            (void)xSemaphoreGive(lv->frame_lock);
            return;
        }
        slot->data = buf;
        slot->cap = total;
    }
    memcpy(slot->data, frame->rgb565, color_bytes);
    if (alpha_bytes > 0) {
        memcpy(slot->data + color_bytes, frame->alpha, alpha_bytes);
    }
    slot->dsc = (lv_image_dsc_t) {
        .header = {
            .magic = LV_IMAGE_HEADER_MAGIC,
            .cf = frame->alpha != NULL ? LV_COLOR_FORMAT_RGB565A8 : LV_COLOR_FORMAT_RGB565,
            .w = frame->width,
            .h = frame->height,
        },
        .data_size = (uint32_t)total,
        .data = slot->data,
    };

    (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
    if (lv->active_gen == gen) {
        lv->pending_slot = w;
        lv->pending_still = frame->still;
        lv->pending_error = false;
    }
    (void)xSemaphoreGive(lv->frame_lock);
}

static void on_player_error(const xiaozhi_app_display_emotion_t *entry, uint32_t gen, void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
    if (lv->active_gen == gen && lv->active_entry == entry) {
        lv->pending_slot = -1;
        lv->pending_error = true;
    }
    (void)xSemaphoreGive(lv->frame_lock);
}

static void show_fallback_locked(lvgl_ctx_t *lv)
{
    const char *text = (lv->current != NULL && lv->current->fallback_text != NULL) ? lv->current->fallback_text : "";
    lv_image_set_src(lv->face_img, NULL);
    lv_obj_add_flag(lv->face_img, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(lv->face_label, text);
    lv_obj_clear_flag(lv->face_label, LV_OBJ_FLAG_HIDDEN);
}

static void on_lvgl_timer(lv_timer_t *timer)
{
    lvgl_ctx_t *lv = lv_timer_get_user_data(timer);
    int prev_slot = -1;
    int next_slot = -1;
    bool still = false;
    bool err = false;

    (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
    if (lv->pending_slot >= 0) {
        prev_slot = lv->disp_slot;
        next_slot = lv->pending_slot;
        still = lv->pending_still;
        lv->disp_slot = next_slot;
        lv->pending_slot = -1;
        lv->pending_still = false;
    } else if (lv->pending_error) {
        err = true;
        lv->pending_error = false;
    }
    (void)xSemaphoreGive(lv->frame_lock);

    if (next_slot >= 0) {
        if (prev_slot >= 0) {
            lv_image_cache_drop(&lv->slots[prev_slot].dsc);
        }
        lv_image_cache_drop(&lv->slots[next_slot].dsc);
        lv_image_set_src(lv->face_img, &lv->slots[next_slot].dsc);
        lv_obj_clear_flag(lv->face_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(lv->face_label, LV_OBJ_FLAG_HIDDEN);
        if (still) {
            lv_timer_pause(timer);
        }
    } else if (err) {
        lv->current_failed = true;
        show_fallback_locked(lv);
        lv_timer_pause(timer);
    }
}

static void show_entry_locked(lvgl_ctx_t *lv, const xiaozhi_app_display_emotion_t *entry)
{
    lv_timer_pause(lv->timer);
    if (lv->disp_slot >= 0) {
        lv_image_cache_drop(&lv->slots[lv->disp_slot].dsc);
    }
    lv_image_set_src(lv->face_img, NULL);

    (void)xSemaphoreTake(lv->frame_lock, portMAX_DELAY);
    uint32_t gen = ++lv->active_gen;
    lv->active_entry = entry;
    lv->disp_slot = -1;
    lv->pending_slot = -1;
    lv->pending_still = false;
    lv->pending_error = false;
    (void)xSemaphoreGive(lv->frame_lock);

    lv->current = entry;
    lv->current_failed = false;

    if (entry->kind == XIAOZHI_APP_DISPLAY_EMOTION_IMAGE) {
        xiaozhi_player_stop(lv->player);
        lv_image_set_src(lv->face_img, entry->src);
        lv_obj_clear_flag(lv->face_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(lv->face_label, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (entry->kind == XIAOZHI_APP_DISPLAY_EMOTION_RGB565) {
        const xiaozhi_app_display_rgb565_t *raw = entry->src;
        xiaozhi_player_stop(lv->player);
        if (raw == NULL || raw->pixels == NULL || raw->width == 0 || raw->height == 0) {
            show_fallback_locked(lv);
            return;
        }
        lv_image_cache_drop(&lv->static_rgb565_dsc);
        lv->static_rgb565_dsc = (lv_image_dsc_t) {
            .header = {
                .magic = LV_IMAGE_HEADER_MAGIC,
                .cf = LV_COLOR_FORMAT_RGB565,
                .w = raw->width,
                .h = raw->height,
            },
            .data_size = (uint32_t)((size_t)raw->width * raw->height * sizeof(uint16_t)),
            .data = (const uint8_t *)raw->pixels,
        };
        lv_image_set_src(lv->face_img, &lv->static_rgb565_dsc);
        lv_obj_clear_flag(lv->face_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(lv->face_label, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    show_fallback_locked(lv);
    lv_timer_resume(lv->timer);
    xiaozhi_player_set(lv->player, entry, gen);
}

static void lvgl_set_status(const char *status, void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    if (esp_lv_adapter_lock(LVGL_LOCK_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "Set status: LVGL lock timeout");
        return;
    }
    lv_label_set_text(lv->status_label, status);
    esp_lv_adapter_unlock();
}

static void lvgl_set_message(const char *message, void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    if (esp_lv_adapter_lock(LVGL_LOCK_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "Set message: LVGL lock timeout");
        return;
    }
    lv_label_set_text(lv->message_label, message);
    esp_lv_adapter_unlock();
}

static void lvgl_set_emotion(const char *emotion, void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    const xiaozhi_app_display_emotion_t *entry = xiaozhi_emotion_lookup(lv->table, lv->count, emotion);
    if (entry == NULL) {
        return;
    }
    if (esp_lv_adapter_lock(LVGL_LOCK_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "Set emotion: LVGL lock timeout");
        return;
    }
    if (entry != lv->current || lv->current_failed) {
        show_entry_locked(lv, entry);
    }
    esp_lv_adapter_unlock();
}

static void lvgl_deinit(void *ctx)
{
    lvgl_ctx_t *lv = ctx;
    if (lv == NULL) {
        return;
    }
    /* Stop worker before taking LVGL lock so we never block UI rendering while waiting. */
    xiaozhi_player_destroy(lv->player);
    lv->player = NULL;

    if ((lv->timer != NULL || lv->status_label != NULL || lv->message_label != NULL || lv->face_stage != NULL) &&
        esp_lv_adapter_lock(-1) == ESP_OK) {
        if (lv->timer != NULL) {
            lv_timer_delete(lv->timer);
        }
        if (lv->disp_slot >= 0) {
            lv_image_cache_drop(&lv->slots[lv->disp_slot].dsc);
        }
        lv_image_cache_drop(&lv->static_rgb565_dsc);
        if (lv->status_label != NULL) {
            lv_obj_delete(lv->status_label);
        }
        if (lv->message_label != NULL) {
            lv_obj_delete(lv->message_label);
        }
        if (lv->face_stage != NULL) {
            lv_obj_delete(lv->face_stage);
        }
        esp_lv_adapter_unlock();
    }

    if (lv->own_lvgl) {
        if (lv->disp != NULL) {
            esp_lv_adapter_unregister_display(lv->disp);
        }
        esp_lv_adapter_deinit();
        xiaozhi_board_lcd_release(&lv->lcd);
    }
    free(lv->slots[0].data);
    free(lv->slots[1].data);
    if (lv->frame_lock != NULL) {
        vSemaphoreDelete(lv->frame_lock);
    }
    free(lv);
}

static lv_obj_t *create_band_label(lv_obj_t *parent, int width, int height, const lv_font_t *font,
                                   lv_align_t align, int y_ofs, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == NULL) {
        return NULL;
    }
    if (font != NULL) {
        lv_obj_set_style_text_font(label, font, 0);
    }
    if (width > 8) {
        lv_obj_set_width(label, width - 8);
    }
    if (height > 0) {
        lv_obj_set_height(label, height);
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, align, 0, y_ofs);
    lv_label_set_text(label, text);
    return label;
}

static const xiaozhi_app_display_ops_t s_lvgl_ops = {
    .set_status  = lvgl_set_status,
    .set_emotion = lvgl_set_emotion,
    .set_message = lvgl_set_message,
    .deinit      = lvgl_deinit,
};

esp_err_t xiaozhi_display_backend_init(const xiaozhi_app_display_cfg_t *cfg,
                                       const xiaozhi_app_display_emotion_t *table, size_t count,
                                       const xiaozhi_app_display_ops_t **ops, void **ctx)
{
    lvgl_ctx_t *lv = calloc(1, sizeof(*lv));
    if (lv == NULL) {
        ESP_LOGE(TAG, "Init failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    lv->table = table;
    lv->count = count;
    lv->disp_slot = -1;
    lv->pending_slot = -1;
    lv->frame_lock = xSemaphoreCreateMutex();
    if (lv->frame_lock == NULL) {
        ESP_LOGE(TAG, "Init failed: no memory for the frame lock");
        lvgl_deinit(lv);
        return ESP_ERR_NO_MEM;
    }

    lv_obj_t *parent = cfg->lv_parent;
    int width = 0;
    int height = 0;
    if (parent == NULL) {
        esp_err_t ret = start_lvgl_adapter(lv, &width, &height);
        if (ret != ESP_OK) {
            lvgl_deinit(lv);
            return ret;
        }
    }

    esp_err_t lock_ret = esp_lv_adapter_lock(500);
    if (lock_ret != ESP_OK) {
        ESP_LOGE(TAG, "Init failed: LVGL lock timeout");
        lvgl_deinit(lv);
        return lock_ret;
    }

    const lv_font_t *font = cfg->font != NULL ? cfg->font : (parent == NULL ? &font_puhui_20_4 : NULL);
    if (parent == NULL) {
        parent = lv_screen_active();
        uint32_t bg = cfg->bg_color >= 0 ? (uint32_t)cfg->bg_color : 0x121212;
        lv_obj_set_style_bg_color(parent, lv_color_hex(bg), 0);
        lv_obj_set_style_text_color(parent, lv_color_white(), 0);
        lv_obj_set_style_text_font(parent, font, 0);
    }
    lv_obj_update_layout(parent);
    if (width <= 0) {
        width = lv_obj_get_width(parent);
    }
    if (height <= 0) {
        height = lv_obj_get_height(parent);
    }
    if (width <= 0 || height <= 0) {
        esp_lv_adapter_unlock();
        ESP_LOGE(TAG, "Init failed: invalid parent size (%dx%d)", width, height);
        lvgl_deinit(lv);
        return ESP_ERR_INVALID_SIZE;
    }

    int text_band = height / 5;
    int face_h = height - 2 * text_band - 8;
    if (face_h <= 0) {
        face_h = height;
    }

    lv->status_label = create_band_label(parent, width, text_band, font,
                                         LV_ALIGN_TOP_MID, 8, cfg->title != NULL ? cfg->title : "小智");
    lv->message_label = create_band_label(parent, width, text_band, font,
                                          LV_ALIGN_BOTTOM_MID, -8, "");
    lv->face_stage = lv_obj_create(parent);
    if (lv->status_label == NULL || lv->message_label == NULL || lv->face_stage == NULL) {
        esp_lv_adapter_unlock();
        ESP_LOGE(TAG, "Init failed: no memory for labels");
        lvgl_deinit(lv);
        return ESP_ERR_NO_MEM;
    }

    lv_obj_set_size(lv->face_stage, width, face_h);
    lv_obj_set_style_bg_opa(lv->face_stage, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(lv->face_stage, 0, 0);
    lv_obj_set_style_pad_all(lv->face_stage, 0, 0);
    lv_obj_clear_flag(lv->face_stage, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(lv->face_stage, LV_ALIGN_CENTER, 0, 0);

    lv->face_img = lv_image_create(lv->face_stage);
    lv->face_label = lv_label_create(lv->face_stage);
    lv->timer = lv_timer_create(on_lvgl_timer, LVGL_POLL_MS, lv);
    if (lv->face_img == NULL || lv->face_label == NULL || lv->timer == NULL) {
        esp_lv_adapter_unlock();
        ESP_LOGE(TAG, "Init failed: no memory for the face");
        lvgl_deinit(lv);
        return ESP_ERR_NO_MEM;
    }
    if (font != NULL) {
        lv_obj_set_style_text_font(lv->face_label, font, 0);
    }
    lv_obj_align(lv->face_img, LV_ALIGN_CENTER, 0, 0);
    lv_obj_align(lv->face_label, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(lv->face_label, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(lv->timer);
    esp_lv_adapter_unlock();

    xiaozhi_player_cfg_t pcfg = {
        .table = table,
        .count = count,
        .max_w = (uint16_t)(width > UINT16_MAX ? UINT16_MAX : width),
        .max_h = (uint16_t)(face_h > UINT16_MAX ? UINT16_MAX : face_h),
        .want_alpha = true,
        .fallback_next = false,
        .on_frame = on_player_frame,
        .on_error = on_player_error,
        .ctx = lv,
    };
    esp_err_t ret = xiaozhi_player_create(&pcfg, &lv->player);
    if (ret != ESP_OK) {
        lvgl_deinit(lv);
        /* helper already logged */
        return ret;
    }

    if (esp_lv_adapter_lock(LVGL_LOCK_TIMEOUT_MS) == ESP_OK) {
        show_entry_locked(lv, &table[0]);
        esp_lv_adapter_unlock();
    }

    *ops = &s_lvgl_ops;
    *ctx = lv;
    ESP_LOGI(TAG, "Create 'display': LVGL %dx%d", width, height);
    return ESP_OK;
}
