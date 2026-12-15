/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "xiaozhi_display_priv.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_efc_codec.h"
#include "esp_extractor.h"
#include "esp_log.h"
#include "impl/esp_mjpeg_extractor.h"
#include "jpeg_decoder.h"
#include "sdkconfig.h"

#define DEFAULT_FRAME_MS  100
#define MJPEG_POOL_SIZE   (128 * 1024)

static const char *TAG = "XZ_EMOTION_CODEC";

struct xiaozhi_codec {
    xiaozhi_app_display_emotion_kind_t  kind;
    uint16_t                            w;
    uint16_t                            h;
    uint16_t                            max_w;
    uint16_t                            max_h;
    bool                                want_alpha;
    bool                                emitted;

    /* Shared decoded pixel buffer (RGB565 or RGB565A8) */
    uint16_t *pixels;
    size_t    cap;

    /* RGB565 borrowed descriptor */
    const xiaozhi_app_display_rgb565_t *raw;

    /* EFC state */
    uint8_t              *efc_blob;
    size_t                efc_blob_size;
    esp_efc_dec_handle_t  efc;
    int                   efc_frame;
    int                   efc_count;

    /* MJPEG state */
    FILE                       *mjpeg_file;
    uint32_t                    mjpeg_file_size;
    uint32_t                    mjpeg_period_ms;
    esp_extractor_handle_t      extractor;
    esp_extractor_config_t      ext_cfg;
    esp_extractor_frame_info_t  ext_frame;
    bool                        ext_held;
    bool                        mjpeg_rewind;
};

#define XZ_MAX_EMOTION_FILE_BYTES  (2U * 1024U * 1024U)

static esp_err_t read_whole_file(const char *path, uint8_t **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "Open file failed: %s is missing", path);
        return ESP_ERR_NOT_FOUND;
    }
    long len = 0;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) <= 0 ||
        (unsigned long)len > XZ_MAX_EMOTION_FILE_BYTES || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        ESP_LOGE(TAG, "Open file failed: %s has an invalid size", path);
        return ESP_FAIL;
    }
    uint8_t *buf = malloc((size_t)len);
    if (buf == NULL) {
        fclose(f);
        ESP_LOGE(TAG, "Open file failed: no memory for %s", path);
        return ESP_ERR_NO_MEM;
    }
    size_t n = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (n != (size_t)len) {
        free(buf);
        ESP_LOGE(TAG, "Open file failed: short read of %s", path);
        return ESP_FAIL;
    }
    *out_data = buf;
    *out_size = n;
    return ESP_OK;
}

static esp_err_t decode_jpeg(xiaozhi_codec_t *c, const uint8_t *data, size_t size)
{
    if (data == NULL || size == 0 || size > UINT32_MAX) {
        ESP_LOGE(TAG, "Decode JPEG failed: input is empty");
        return ESP_ERR_INVALID_ARG;
    }
    esp_jpeg_image_cfg_t cfg = {
        .indata = (uint8_t *)data,
        .indata_size = (uint32_t)size,
        .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = JPEG_IMAGE_SCALE_0,
    };
    esp_jpeg_image_output_t info = {0};
    if (esp_jpeg_get_image_info(&cfg, &info) != ESP_OK ||
        info.width == 0 || info.height == 0 ||
        info.width > c->max_w || info.height > c->max_h) {
        ESP_LOGE(TAG, "Decode JPEG failed: invalid or exceeds %ux%u", c->max_w, c->max_h);
        return ESP_ERR_INVALID_SIZE;
    }
    size_t bytes = (size_t)info.width * info.height * sizeof(uint16_t);
    if (bytes > c->cap) {
        uint16_t *buf = realloc(c->pixels, bytes);
        if (buf == NULL) {
            ESP_LOGE(TAG, "Decode JPEG failed: no memory");
            return ESP_ERR_NO_MEM;
        }
        c->pixels = buf;
        c->cap = bytes;
    }
    cfg.outbuf = (uint8_t *)c->pixels;
    cfg.outbuf_size = (uint32_t)bytes;
    esp_jpeg_image_output_t out = {0};
    if (esp_jpeg_decode(&cfg, &out) != ESP_OK || out.width != info.width || out.height != info.height) {
        ESP_LOGE(TAG, "Decode JPEG failed: decoder returned an error");
        return ESP_FAIL;
    }
    c->w = out.width;
    c->h = out.height;
    return ESP_OK;
}

static int mjpeg_read_cb(void *buf, uint32_t size, void *ctx)
{
    xiaozhi_codec_t *c = ctx;
    if (c == NULL || c->mjpeg_file == NULL || buf == NULL || size > INT_MAX) {
        return -1;
    }
    size_t n = fread(buf, 1, size, c->mjpeg_file);
    return (n == 0 && ferror(c->mjpeg_file)) ? -1 : (int)n;
}

static int mjpeg_seek_cb(uint32_t pos, void *ctx)
{
    xiaozhi_codec_t *c = ctx;
    return (c != NULL && c->mjpeg_file != NULL && fseek(c->mjpeg_file, (long)pos, SEEK_SET) == 0) ? 0 : -1;
}

static uint32_t mjpeg_size_cb(void *ctx)
{
    xiaozhi_codec_t *c = ctx;
    return c != NULL ? c->mjpeg_file_size : 0;
}

static void mjpeg_release_frame(xiaozhi_codec_t *c)
{
    if (c->ext_held) {
        (void)esp_extractor_release_frame(c->extractor, &c->ext_frame);
        c->ext_held = false;
        memset(&c->ext_frame, 0, sizeof(c->ext_frame));
    }
}

static esp_err_t mjpeg_open_extractor(xiaozhi_codec_t *c)
{
    memset(&c->ext_cfg, 0, sizeof(c->ext_cfg));
    c->ext_cfg.type = ESP_EXTRACTOR_TYPE_MJPEG;
    c->ext_cfg.extract_mask = ESP_EXTRACT_MASK_VIDEO;
    c->ext_cfg.in_read_cb = mjpeg_read_cb;
    c->ext_cfg.in_seek_cb = mjpeg_seek_cb;
    c->ext_cfg.in_size_cb = mjpeg_size_cb;
    c->ext_cfg.in_ctx = c;
    c->ext_cfg.out_pool_size = MJPEG_POOL_SIZE;
    c->ext_cfg.out_align = 16;

    if (esp_extractor_open(&c->ext_cfg, &c->extractor) != ESP_EXTRACTOR_ERR_OK ||
        esp_extractor_parse_stream(c->extractor) != ESP_EXTRACTOR_ERR_OK) {
        return ESP_FAIL;
    }
    c->mjpeg_period_ms = DEFAULT_FRAME_MS;
    uint16_t num = 0;
    esp_extractor_stream_info_t info = {0};
    if (esp_extractor_get_stream_num(c->extractor, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, &num) == ESP_EXTRACTOR_ERR_OK &&
        num > 0 &&
        esp_extractor_get_stream_info(c->extractor, ESP_EXTRACTOR_STREAM_TYPE_VIDEO, 0, &info)
            == ESP_EXTRACTOR_ERR_OK &&
        info.video_info.fps > 0) {
        c->mjpeg_period_ms = 1000 / info.video_info.fps;
        if (c->mjpeg_period_ms == 0) {
            c->mjpeg_period_ms = 1;
        }
    }
    return ESP_OK;
}

static esp_err_t mjpeg_rewind(xiaozhi_codec_t *c)
{
    mjpeg_release_frame(c);
    if (c->extractor != NULL && esp_extractor_seek(c->extractor, 0) == ESP_EXTRACTOR_ERR_OK) {
        return ESP_OK;
    }
    if (c->extractor != NULL) {
        esp_extractor_close(c->extractor);
        c->extractor = NULL;
    }
    return fseek(c->mjpeg_file, 0, SEEK_SET) == 0 ? mjpeg_open_extractor(c) : ESP_FAIL;
}

static esp_err_t open_mjpeg(xiaozhi_codec_t *c, const char *path)
{
    esp_extractor_err_t reg = esp_mjpeg_extractor_register();
    if (reg != ESP_EXTRACTOR_ERR_OK && reg != ESP_EXTRACTOR_ERR_ALREADY_EXIST) {
        ESP_LOGE(TAG, "MJPEG extractor register failed: %d", (int)reg);
        return ESP_FAIL;
    }
    c->mjpeg_file = fopen(path, "rb");
    long len = 0;
    if (c->mjpeg_file == NULL || fseek(c->mjpeg_file, 0, SEEK_END) != 0 ||
        (len = ftell(c->mjpeg_file)) <= 0 || (unsigned long)len > UINT32_MAX ||
        fseek(c->mjpeg_file, 0, SEEK_SET) != 0) {
        ESP_LOGE(TAG, "Open MJPEG failed: %s is missing or empty", path);
        return ESP_ERR_NOT_FOUND;
    }
    c->mjpeg_file_size = (uint32_t)len;
    return mjpeg_open_extractor(c);
}

static esp_err_t next_mjpeg(xiaozhi_codec_t *c)
{
    if (c->mjpeg_rewind) {
        c->mjpeg_rewind = false;
        if (mjpeg_rewind(c) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    for (int attempt = 0; attempt < 4; ++attempt) {
        memset(&c->ext_frame, 0, sizeof(c->ext_frame));
        esp_extractor_err_t ret = esp_extractor_read_frame(c->extractor, &c->ext_frame);
        if (ret != ESP_EXTRACTOR_ERR_OK) {
            if (c->ext_frame.frame_buffer != NULL) {
                (void)esp_extractor_release_frame(c->extractor, &c->ext_frame);
            }
            if (ret == ESP_EXTRACTOR_ERR_SKIPPED) {
                continue;
            }
            if (ret == ESP_EXTRACTOR_ERR_EOS && mjpeg_rewind(c) == ESP_OK) {
                continue;
            }
            return ESP_FAIL;
        }
        bool eos = EXTRACTOR_IS_EOS(c->ext_frame.frame_flag);
        if (c->ext_frame.frame_buffer == NULL || c->ext_frame.frame_size == 0) {
            if (eos && mjpeg_rewind(c) == ESP_OK) {
                continue;
            }
            return ESP_FAIL;
        }
        c->ext_held = true;
        esp_err_t dret = decode_jpeg(c, c->ext_frame.frame_buffer, c->ext_frame.frame_size);
        mjpeg_release_frame(c);
        c->mjpeg_rewind = eos;
        return dret;
    }
    return ESP_FAIL;
}

static esp_err_t open_efc(xiaozhi_codec_t *c, const char *path)
{
#if CONFIG_XIAOZHI_APP_DISPLAY_EFC
    esp_err_t ret = read_whole_file(path, &c->efc_blob, &c->efc_blob_size);
    if (ret != ESP_OK) {
        return ret;
    }
    if (esp_efc_dec_open(c->efc_blob, c->efc_blob_size, &c->efc) != ESP_EFC_OK) {
        ESP_LOGE(TAG, "Open EFC failed: %s", path);
        return ESP_FAIL;
    }
    esp_efc_dec_info_t info = {0};
    size_t bpp = c->want_alpha ? 3U : 2U;
    if (esp_efc_dec_get_info(c->efc, &info) != ESP_EFC_OK || info.frame_count <= 0 ||
        info.width <= 0 || info.height <= 0 || info.width > c->max_w || info.height > c->max_h) {
        ESP_LOGE(TAG, "Open EFC failed: %s is %dx%d, limit %ux%u", path, info.width, info.height, c->max_w, c->max_h);
        return ESP_ERR_INVALID_SIZE;
    }
    size_t bytes = (size_t)info.width * (size_t)info.height * bpp;
    c->pixels = calloc(1, bytes);
    if (c->pixels == NULL) {
        return ESP_ERR_NO_MEM;
    }
    c->cap = bytes;
    c->w = (uint16_t)info.width;
    c->h = (uint16_t)info.height;
    c->efc_count = info.frame_count;
    return ESP_OK;
#else
    (void)c;
    (void)path;
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_EFC */
}

esp_err_t xiaozhi_codec_open(const xiaozhi_app_display_emotion_t *entry,
                             uint16_t max_w, uint16_t max_h, bool want_alpha,
                             xiaozhi_codec_t **out)
{
    if (entry == NULL || entry->src == NULL || max_w == 0 || max_h == 0 || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (entry->kind == XIAOZHI_APP_DISPLAY_EMOTION_IMAGE) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    xiaozhi_codec_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return ESP_ERR_NO_MEM;
    }
    c->kind = entry->kind;
    c->max_w = max_w;
    c->max_h = max_h;
    c->want_alpha = want_alpha;

    esp_err_t ret = ESP_OK;
    switch (entry->kind) {
        case XIAOZHI_APP_DISPLAY_EMOTION_RGB565: {
            const xiaozhi_app_display_rgb565_t *raw = entry->src;
            if (raw->pixels == NULL || raw->width == 0 || raw->height == 0 ||
                raw->width > max_w || raw->height > max_h) {
                ret = ESP_ERR_INVALID_SIZE;
            } else {
                c->raw = raw;
            }
            break;
        }
        case XIAOZHI_APP_DISPLAY_EMOTION_JPEG: {
            uint8_t *jpeg = NULL;
            size_t size = 0;
            ret = read_whole_file(entry->src, &jpeg, &size);
            if (ret == ESP_OK) {
                ret = decode_jpeg(c, jpeg, size);
            }
            free(jpeg);
            break;
        }
        case XIAOZHI_APP_DISPLAY_EMOTION_EFC:
            ret = open_efc(c, entry->src);
            break;
        case XIAOZHI_APP_DISPLAY_EMOTION_MJPEG:
            ret = open_mjpeg(c, entry->src);
            break;
        default:
            ret = ESP_ERR_NOT_SUPPORTED;
            break;
    }
    if (ret != ESP_OK) {
        xiaozhi_codec_close(c);
        return ret;
    }
    *out = c;
    return ESP_OK;
}

esp_err_t xiaozhi_codec_next(xiaozhi_codec_t *c, xiaozhi_frame_t *frame, uint32_t *delay_ms)
{
    if (c == NULL || frame == NULL || delay_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *delay_ms = 0;
    const uint16_t *pixels = c->pixels;
    const uint8_t *alpha = NULL;

    switch (c->kind) {
        case XIAOZHI_APP_DISPLAY_EMOTION_RGB565:
            if (c->emitted) {
                return ESP_ERR_NOT_FOUND;
            }
            pixels = c->raw->pixels;
            c->w = c->raw->width;
            c->h = c->raw->height;
            break;
        case XIAOZHI_APP_DISPLAY_EMOTION_JPEG:
            if (c->emitted) {
                return ESP_ERR_NOT_FOUND;
            }
            break;
        case XIAOZHI_APP_DISPLAY_EMOTION_EFC: {
#if CONFIG_XIAOZHI_APP_DISPLAY_EFC
            if (c->efc_frame >= c->efc_count) {
                esp_efc_dec_close(c->efc);
                c->efc = NULL;
                if (esp_efc_dec_open(c->efc_blob, c->efc_blob_size, &c->efc) != ESP_EFC_OK) {
                    return ESP_FAIL;
                }
                c->efc_frame = 0;
            }
            esp_efc_err_t eret = c->want_alpha
                                     ? esp_efc_dec_frame_with_alpha(c->efc, c->efc_frame++, (uint8_t *)c->pixels)
                                     : esp_efc_dec_frame(c->efc, c->efc_frame++, c->pixels);
            if (eret != ESP_EFC_OK) {
                return ESP_FAIL;
            }
            if (c->want_alpha) {
                alpha = (const uint8_t *)c->pixels + (size_t)c->w * (size_t)c->h * sizeof(uint16_t);
            }
            *delay_ms = DEFAULT_FRAME_MS;
            break;
#else
            return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_XIAOZHI_APP_DISPLAY_EFC */
        }
        case XIAOZHI_APP_DISPLAY_EMOTION_MJPEG: {
            esp_err_t ret = next_mjpeg(c);
            if (ret != ESP_OK) {
                return ret;
            }
            pixels = c->pixels;
            *delay_ms = c->mjpeg_period_ms;
            break;
        }
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }

    c->emitted = true;
    *frame = (xiaozhi_frame_t) {
        .rgb565 = pixels,
        .alpha = alpha,
        .width = c->w,
        .height = c->h,
        .still = (*delay_ms == 0),
    };
    return ESP_OK;
}

void xiaozhi_codec_close(xiaozhi_codec_t *c)
{
    if (c == NULL) {
        return;
    }
    mjpeg_release_frame(c);
    if (c->extractor != NULL) {
        esp_extractor_close(c->extractor);
    }
    if (c->mjpeg_file != NULL) {
        fclose(c->mjpeg_file);
    }
    if (c->efc != NULL) {
        esp_efc_dec_close(c->efc);
    }
    free(c->efc_blob);
    free(c->pixels);
    free(c);
}
