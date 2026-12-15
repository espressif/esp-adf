/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Emotion resource kind
 */
typedef enum {
    XIAOZHI_APP_DISPLAY_EMOTION_IMAGE = 0,  /*!< LVGL image descriptor (with-text only) */
    XIAOZHI_APP_DISPLAY_EMOTION_EFC,        /*!< EFC animation file */
    XIAOZHI_APP_DISPLAY_EMOTION_MJPEG,      /*!< MJPEG animation file */
    XIAOZHI_APP_DISPLAY_EMOTION_RGB565,     /*!< Borrowed native-endian RGB565 descriptor */
    XIAOZHI_APP_DISPLAY_EMOTION_JPEG,       /*!< Baseline JPEG file */
} xiaozhi_app_display_emotion_kind_t;

/**
 * @brief  Borrowed RGB565 image descriptor
 */
typedef struct {
    const uint16_t *pixels;  /*!< Native-endian RGB565 samples, borrowed until deinit */
    uint16_t        width;   /*!< Image width in pixels */
    uint16_t        height;  /*!< Image height in pixels */
} xiaozhi_app_display_rgb565_t;

/**
 * @brief  One emotion resource entry
 *
 *         The first entry is the fallback for unknown names. Borrowed through
 *         xiaozhi_app_display_deinit().
 */
typedef struct {
    const char                         *name;           /*!< Server emotion name */
    xiaozhi_app_display_emotion_kind_t  kind;           /*!< How src is interpreted */
    const void                         *src;            /*!< LVGL descriptor, RGB565 descriptor, or file path */
    const char                         *fallback_text;  /*!< Text shown when the asset cannot be drawn */
} xiaozhi_app_display_emotion_t;

/**
 * @brief  Custom display backend callbacks
 *
 *         Provide this in xiaozhi_app_display_cfg_t to plug in a custom screen
 *         (e.g., OLED, e-paper, or a custom UI) without modifying this component.
 *         Any callback may be NULL to ignore that operation.
 */
typedef struct {
    void (*set_status)(const char *status, void *ctx);    /*!< Show a status line; NULL shows an empty line */
    void (*set_emotion)(const char *emotion, void *ctx);  /*!< Show an emotion name; NULL selects the fallback */
    void (*set_message)(const char *message, void *ctx);  /*!< Show one sentence; NULL shows an empty line */
    void (*deinit)(void *ctx);                            /*!< Release backend resources */
} xiaozhi_app_display_ops_t;

/**
 * @brief  Display configuration
 *
 *         All fields are optional. Pass NULL to xiaozhi_app_display_init() or
 *         initialize with XIAOZHI_APP_DISPLAY_CFG_DEFAULT(). Borrowed pointers
 *         must remain valid until xiaozhi_app_display_deinit().
 */
typedef struct {
    const xiaozhi_app_display_ops_t     *custom_ops;     /*!< Optional custom backend; bypasses built-in LCD */
    void                                *custom_ctx;     /*!< Opaque context passed to custom_ops */
    const xiaozhi_app_display_emotion_t *emotions;       /*!< Optional emotion table; NULL uses built-in table */
    size_t                               emotion_count;  /*!< Number of entries in emotions */
    void                                *lv_parent;      /*!< Optional lv_obj_t parent (with-text only) */
    const void                          *font;           /*!< Optional lv_font_t for labels (with-text only) */
    const char                          *title;          /*!< Initial status text; NULL uses built-in title */
    int32_t                              bg_color;       /*!< Default screen background 0xRRGGBB; <0 uses built-in */
} xiaozhi_app_display_cfg_t;

#define XIAOZHI_APP_DISPLAY_CFG_DEFAULT()  ((xiaozhi_app_display_cfg_t) {.bg_color = -1})

/**
 * @brief  Initialize the display
 *
 *         Uses custom_ops when provided; otherwise starts the Kconfig-selected
 *         built-in screen (with-text LVGL or picture-only direct LCD).
 *         A missing board LCD is logged and treated as success (headless mode).
 *         Thread-safe with set_* and deinit. Not ISR-safe.
 *
 * @param[in]  cfg  Configuration; NULL selects defaults
 *
 * @return
 *       - ESP_OK                 On success, including a board without an LCD
 *       - ESP_ERR_INVALID_ARG    If the emotion table or board LCD configuration is invalid
 *       - ESP_ERR_INVALID_STATE  If already initialized, or the panel handle is missing
 *       - ESP_ERR_INVALID_SIZE   If the LVGL parent has no usable size
 *       - ESP_ERR_NO_MEM         If allocation fails
 *       - ESP_FAIL               If the LVGL or direct LCD backend fails to start
 *       - Others                 Error returned by the board manager
 */
esp_err_t xiaozhi_app_display_init(const xiaozhi_app_display_cfg_t *cfg);

/**
 * @brief  Stop animation and release display resources
 *
 *         Call before unmounting SPIFFS. Thread-safe. Not ISR-safe.
 */
void xiaozhi_app_display_deinit(void);

/**
 * @brief  Show a short status string
 *
 *         Thread-safe. Not ISR-safe. NULL is shown as an empty line.
 *         A missing display ignores the call.
 *
 * @param[in]  status  Status text
 */
void xiaozhi_app_display_set_status(const char *status);

/**
 * @brief  Show the face for an emotion name
 *
 *         Thread-safe. Not ISR-safe. Unknown, NULL, or empty names fall back
 *         to the first emotion entry. A missing display ignores the call.
 *
 *         Built-in emotion names: "neutral", "happy", "laughing", "funny",
 *         "sad", "angry", "crying", "embarrassed", "surprised", "shocked",
 *         "thinking", "relaxed", "delicious", "confident", "sleepy", "silly",
 *         "confused" (and "loving", "winking", "cool", "kissy" in text mode).
 *
 * @param[in]  emotion  Server emotion name
 */
void xiaozhi_app_display_set_emotion(const char *emotion);

/**
 * @brief  Show one sentence
 *
 *         Thread-safe. Not ISR-safe. NULL is shown as an empty line.
 *         A missing display ignores the call.
 *
 * @param[in]  message  Sentence text
 */
void xiaozhi_app_display_set_message(const char *message);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
