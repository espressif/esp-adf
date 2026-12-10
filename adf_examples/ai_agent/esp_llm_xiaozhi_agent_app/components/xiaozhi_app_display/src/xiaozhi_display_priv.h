/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_lcd_types.h"
#include "xiaozhi_app_display.h"

typedef struct {
    esp_lcd_panel_handle_t     panel;
    esp_lcd_panel_io_handle_t  io;
    const char                *sub_type;
    uint16_t                   width;
    uint16_t                   height;
    bool                       is_rgb565;
    bool                       swap_rgb565_bytes;
    bool                       owned;
} xiaozhi_board_lcd_t;

typedef struct {
    const uint16_t *rgb565;
    const uint8_t  *alpha;  /*!< Non-NULL only for EFC when want_alpha is true */
    uint16_t        width;
    uint16_t        height;
    uint32_t        gen;    /*!< Caller generation passed to xiaozhi_player_set() */
    bool            still;  /*!< True for single-frame assets (JPEG / RGB565) */
} xiaozhi_frame_t;

typedef struct xiaozhi_codec xiaozhi_codec_t;
typedef struct xiaozhi_player xiaozhi_player_t;

typedef struct {
    const xiaozhi_app_display_emotion_t *table;
    size_t                               count;
    uint16_t                             max_w;
    uint16_t                             max_h;
    bool                                 want_alpha;
    bool                                 fallback_next;
    void (*on_frame)(const xiaozhi_frame_t *frame, void *ctx);
    void (*on_error)(const xiaozhi_app_display_emotion_t *entry, uint32_t gen, void *ctx);
    void *ctx;
} xiaozhi_player_cfg_t;

/* Board LCD helper (implemented in xiaozhi_display.c) */
esp_err_t xiaozhi_board_lcd_acquire(xiaozhi_board_lcd_t *out);
void xiaozhi_board_lcd_release(xiaozhi_board_lcd_t *lcd);

/* Emotion table helpers (implemented in xiaozhi_emotion_player.c) */
const xiaozhi_app_display_emotion_t *xiaozhi_emotion_default_table(size_t *count);
esp_err_t xiaozhi_emotion_validate_table(const xiaozhi_app_display_emotion_t *table, size_t count);
const xiaozhi_app_display_emotion_t *xiaozhi_emotion_lookup(const xiaozhi_app_display_emotion_t *table,
                                                            size_t count, const char *name);

/* Unified single-worker animation player (implemented in xiaozhi_emotion_player.c) */
esp_err_t xiaozhi_player_create(const xiaozhi_player_cfg_t *cfg, xiaozhi_player_t **out);
void xiaozhi_player_set(xiaozhi_player_t *player, const xiaozhi_app_display_emotion_t *entry, uint32_t gen);
void xiaozhi_player_stop(xiaozhi_player_t *player);
void xiaozhi_player_destroy(xiaozhi_player_t *player);

/* Unified decoder for EFC / MJPEG / JPEG / RGB565 (implemented in xiaozhi_emotion_codec.c) */
esp_err_t xiaozhi_codec_open(const xiaozhi_app_display_emotion_t *entry,
                             uint16_t max_w, uint16_t max_h, bool want_alpha,
                             xiaozhi_codec_t **out);
esp_err_t xiaozhi_codec_next(xiaozhi_codec_t *codec, xiaozhi_frame_t *frame, uint32_t *delay_ms);
void xiaozhi_codec_close(xiaozhi_codec_t *codec);

/* Built-in backend entry point (compiled from either lvgl or direct backend) */
esp_err_t xiaozhi_display_backend_init(const xiaozhi_app_display_cfg_t *cfg,
                                       const xiaozhi_app_display_emotion_t *table, size_t count,
                                       const xiaozhi_app_display_ops_t **ops, void **ctx);
