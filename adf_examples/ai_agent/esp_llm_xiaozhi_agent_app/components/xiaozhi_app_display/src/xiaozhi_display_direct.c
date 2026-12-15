/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "xiaozhi_display_priv.h"

#include <stdlib.h>
#include <string.h>

#include "dev_display_lcd.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#if CONFIG_SOC_MIPI_DSI_SUPPORTED
#include "esp_lcd_mipi_dsi.h"
#endif  /* CONFIG_SOC_MIPI_DSI_SUPPORTED */
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define DIRECT_STRIP_LINES  16
#define DIRECT_DMA_TIMEOUT_MS 500

static const char *TAG = "XZ_DISPLAY_DIRECT";

typedef enum {
    DIRECT_CB_NONE = 0,
    DIRECT_CB_IO,
    DIRECT_CB_DSI,
} direct_cb_kind_t;

typedef struct {
    xiaozhi_board_lcd_t                  lcd;
    StaticSemaphore_t                    dma_done_buf;
    SemaphoreHandle_t                    dma_done;
    direct_cb_kind_t                     cb_kind;
    uint16_t                            *dma_buf;
    uint16_t                             strip_lines;
    uint16_t                             last_w;
    uint16_t                             last_h;
    const xiaozhi_app_display_emotion_t *table;
    size_t                               count;
    xiaozhi_player_t                    *player;
} direct_ctx_t;

static IRAM_ATTR bool signal_dma_done(direct_ctx_t *d)
{
    BaseType_t woken = pdFALSE;
    if (xPortInIsrContext()) {
        (void)xSemaphoreGiveFromISR(d->dma_done, &woken);
        return woken == pdTRUE;
    }
    (void)xSemaphoreGive(d->dma_done);
    return false;
}

static IRAM_ATTR bool on_io_color_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event,
                                        void *ctx)
{
    (void)io;
    (void)event;
    return signal_dma_done((direct_ctx_t *)ctx);
}

#if CONFIG_SOC_MIPI_DSI_SUPPORTED
static IRAM_ATTR bool on_dpi_color_done(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *event,
                                         void *ctx)
{
    (void)panel;
    (void)event;
    return signal_dma_done((direct_ctx_t *)ctx);
}
#endif  /* CONFIG_SOC_MIPI_DSI_SUPPORTED */

static bool blit_strip(direct_ctx_t *d, int x, int y, int w, int h)
{
    if (d->cb_kind != DIRECT_CB_NONE) {
        (void)xSemaphoreTake(d->dma_done, 0);
    }
    if (esp_lcd_panel_draw_bitmap(d->lcd.panel, x, y, x + w, y + h, d->dma_buf) != ESP_OK) {
        return false;
    }
    if (d->cb_kind != DIRECT_CB_NONE) {
        if (xSemaphoreTake(d->dma_done, pdMS_TO_TICKS(DIRECT_DMA_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGW(TAG, "Blit strip timed out after %d ms", DIRECT_DMA_TIMEOUT_MS);
            return false;
        }
    }
    return true;
}

static bool fill_rect_black(direct_ctx_t *d, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) {
        return true;
    }
    int max_lines = d->strip_lines;
    memset(d->dma_buf, 0, (size_t)w * (size_t)(h < max_lines ? h : max_lines) * sizeof(uint16_t));
    for (int row = 0; row < h; row += max_lines) {
        int lines = (h - row < max_lines) ? (h - row) : max_lines;
        if (!blit_strip(d, x, y + row, w, lines)) {
            return false;
        }
    }
    return true;
}

static void on_player_frame(const xiaozhi_frame_t *frame, void *ctx)
{
    direct_ctx_t *d = ctx;
    if (frame == NULL || frame->rgb565 == NULL ||
        frame->width == 0 || frame->height == 0 ||
        frame->width > d->lcd.width || frame->height > d->lcd.height) {
        return;
    }

    /* Clear previous footprint when switching to a smaller asset to prevent stale borders. */
    if (frame->width < d->last_w || frame->height < d->last_h) {
        int prev_x = (d->lcd.width - d->last_w) / 2;
        int prev_y = (d->lcd.height - d->last_h) / 2;
        (void)fill_rect_black(d, prev_x, prev_y, d->last_w, d->last_h);
    }
    d->last_w = frame->width;
    d->last_h = frame->height;

    int x = (d->lcd.width - frame->width) / 2;
    int y = (d->lcd.height - frame->height) / 2;
    int max_lines = d->strip_lines;

    for (int row = 0; row < frame->height; row += max_lines) {
        int lines = (frame->height - row < max_lines) ? (frame->height - row) : max_lines;
        size_t count = (size_t)frame->width * (size_t)lines;
        const uint16_t *src = frame->rgb565 + (size_t)row * (size_t)frame->width;
        if (d->lcd.swap_rgb565_bytes) {
            for (size_t i = 0; i < count; ++i) {
                d->dma_buf[i] = __builtin_bswap16(src[i]);
            }
        } else {
            memcpy(d->dma_buf, src, count * sizeof(uint16_t));
        }
        if (!blit_strip(d, x, y + row, frame->width, lines)) {
            ESP_LOGW(TAG, "Blit frame: failed at row %d", row);
            return;
        }
    }
}

static void direct_set_emotion(const char *emotion, void *ctx)
{
    direct_ctx_t *d = ctx;
    const xiaozhi_app_display_emotion_t *entry = xiaozhi_emotion_lookup(d->table, d->count, emotion);
    if (entry != NULL) {
        xiaozhi_player_set(d->player, entry, 0);
    }
}

static void direct_deinit(void *ctx)
{
    direct_ctx_t *d = ctx;
    if (d == NULL) {
        return;
    }
    xiaozhi_player_destroy(d->player);
    d->player = NULL;
    if (d->cb_kind == DIRECT_CB_IO) {
        const esp_lcd_panel_io_callbacks_t empty = {0};
        (void)esp_lcd_panel_io_register_event_callbacks(d->lcd.io, &empty, NULL);
        d->cb_kind = DIRECT_CB_NONE;
#if CONFIG_SOC_MIPI_DSI_SUPPORTED
    } else if (d->cb_kind == DIRECT_CB_DSI) {
        const esp_lcd_dpi_panel_event_callbacks_t empty = {0};
        (void)esp_lcd_dpi_panel_register_event_callbacks(d->lcd.panel, &empty, NULL);
        d->cb_kind = DIRECT_CB_NONE;
#endif  /* CONFIG_SOC_MIPI_DSI_SUPPORTED */
    }
    if (d->dma_done != NULL) {
        vSemaphoreDelete(d->dma_done);
        d->dma_done = NULL;
    }
    xiaozhi_board_lcd_release(&d->lcd);
    free(d->dma_buf);
    free(d);
}

static const xiaozhi_app_display_ops_t s_direct_ops = {
    .set_emotion = direct_set_emotion,
    .deinit      = direct_deinit,
};

static bool sub_type_uses_io_cb(const char *sub_type)
{
    return sub_type != NULL &&
           (strcmp(sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_SPI) == 0 ||
            strcmp(sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_I80) == 0 ||
            strcmp(sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_PARLIO) == 0);
}

esp_err_t xiaozhi_display_backend_init(const xiaozhi_app_display_cfg_t *cfg,
                                       const xiaozhi_app_display_emotion_t *table, size_t count,
                                       const xiaozhi_app_display_ops_t **ops, void **ctx)
{
    (void)cfg;
    /* Internal RAM keeps ISR callback context cache-safe when SPIRAM_MALLOC_ALWAYSINTERNAL=0. */
    direct_ctx_t *d = heap_caps_calloc(1, sizeof(*d), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (d == NULL) {
        ESP_LOGE(TAG, "Init failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    d->table = table;
    d->count = count;

    esp_err_t ret = xiaozhi_board_lcd_acquire(&d->lcd);
    if (ret != ESP_OK) {
        direct_deinit(d);
        /* helper already logged */
        return ret;
    }
    if (!d->lcd.is_rgb565) {
        ESP_LOGE(TAG, "Init failed: direct backend only supports RGB565 panels");
        direct_deinit(d);
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint16_t strip = d->lcd.height < DIRECT_STRIP_LINES ? d->lcd.height : DIRECT_STRIP_LINES;
    d->dma_buf = heap_caps_calloc((size_t)d->lcd.width * strip, sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (d->dma_buf == NULL && strip > 1) {
        strip = 1;
        d->dma_buf = heap_caps_calloc((size_t)d->lcd.width, sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    if (d->dma_buf == NULL) {
        ESP_LOGE(TAG, "Init failed: DMA strip allocation failed");
        direct_deinit(d);
        return ESP_ERR_NO_MEM;
    }
    d->strip_lines = strip;

    if (d->lcd.sub_type != NULL &&
        strcmp(d->lcd.sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_DSI) == 0) {
#if CONFIG_SOC_MIPI_DSI_SUPPORTED
        d->dma_done = xSemaphoreCreateBinaryStatic(&d->dma_done_buf);
        const esp_lcd_dpi_panel_event_callbacks_t cbs = {
            .on_color_trans_done = on_dpi_color_done,
        };
        if (d->dma_done == NULL ||
            esp_lcd_dpi_panel_register_event_callbacks(d->lcd.panel, &cbs, d) != ESP_OK) {
            ESP_LOGE(TAG, "Init failed: DPI callback registration failed");
            direct_deinit(d);
            return ESP_FAIL;
        }
        d->cb_kind = DIRECT_CB_DSI;
#else
        ESP_LOGE(TAG, "Init failed: MIPI-DSI is not supported on this target");
        direct_deinit(d);
        return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_SOC_MIPI_DSI_SUPPORTED */
    } else if (sub_type_uses_io_cb(d->lcd.sub_type) && d->lcd.io != NULL) {
        d->dma_done = xSemaphoreCreateBinaryStatic(&d->dma_done_buf);
        const esp_lcd_panel_io_callbacks_t cbs = {
            .on_color_trans_done = on_io_color_done,
        };
        if (d->dma_done == NULL ||
            esp_lcd_panel_io_register_event_callbacks(d->lcd.io, &cbs, d) != ESP_OK) {
            ESP_LOGE(TAG, "Init failed: DMA callback registration failed");
            direct_deinit(d);
            return ESP_FAIL;
        }
        d->cb_kind = DIRECT_CB_IO;
    }

    if (!fill_rect_black(d, 0, 0, d->lcd.width, d->lcd.height)) {
        ESP_LOGE(TAG, "Init failed: screen clear failed");
        direct_deinit(d);
        return ESP_FAIL;
    }

    xiaozhi_player_cfg_t pcfg = {
        .table = table,
        .count = count,
        .max_w = d->lcd.width,
        .max_h = d->lcd.height,
        .want_alpha = false,
        .fallback_next = true,
        .on_frame = on_player_frame,
        .ctx = d,
    };
    ret = xiaozhi_player_create(&pcfg, &d->player);
    if (ret != ESP_OK) {
        direct_deinit(d);
        /* helper already logged */
        return ret;
    }
    xiaozhi_player_set(d->player, &table[0], 0);

    *ops = &s_direct_ops;
    *ctx = d;
    ESP_LOGI(TAG, "Create 'display': direct %ux%u strip %u",
             d->lcd.width, d->lcd.height, d->strip_lines);
    return ESP_OK;
}
