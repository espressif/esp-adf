/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * A8 span blends. RGB565 keeps the PIE path. RGB888, gray, and 1-bit are C.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_attr.h"
#include "soc/soc_caps.h"
#define CF_BLEND_HOT_ATTR IRAM_ATTR
#else
#define CF_BLEND_HOT_ATTR
#endif  /* ESP_PLATFORM */

#include "esp_compact_font_priv.h"

#if defined(ESP_PLATFORM) && defined(SOC_CPU_HAS_PIE) && SOC_CPU_HAS_PIE
extern void esp_cf_blend_rgb565_asm(uint16_t *row, int x, const uint8_t *alpha,
                                    int w, uint16_t color);
#endif  /* ESP_PLATFORM && SOC_CPU_HAS_PIE */

static inline uint16_t blend_px565_fast(uint16_t dst, uint32_t fg32, uint16_t color, uint8_t a)
{
    uint32_t a5 = (uint32_t)(a + 4u) >> 3;
    if (a5 == 0u) {
        return dst;
    }
    if (a5 >= 32u) {
        return color;
    }
    uint32_t bg32 = ((uint32_t)dst | ((uint32_t)dst << 16)) & 0x07E0F81Fu;
    uint32_t res = ((fg32 * a5 + bg32 * (32u - a5)) >> 5) & 0x07E0F81Fu;
    return (uint16_t)(res | (res >> 16));
}

static void CF_BLEND_HOT_ATTR blend_rgb565_c(uint16_t *row, int x, const uint8_t *alpha,
                                             int w, uint16_t color)
{
    uint16_t *dst = row + x;
    uint32_t fg32 = ((uint32_t)color | ((uint32_t)color << 16)) & 0x07E0F81Fu;
    uint32_t fg2  = (uint32_t)color | ((uint32_t)color << 16);
    int i = 0;

    for (; i + 4 <= w; i += 4) {
        uint32_t a4;
        memcpy(&a4, alpha + i, 4);
        if (a4 == 0u) {
            continue;
        }
        if (a4 == 0xFFFFFFFFu) {
            memcpy(dst + i, &fg2, 4);
            memcpy(dst + i + 2, &fg2, 4);
            continue;
        }
        uint8_t a0 = (uint8_t)(a4);
        uint8_t a1 = (uint8_t)(a4 >> 8);
        uint8_t a2 = (uint8_t)(a4 >> 16);
        uint8_t a3 = (uint8_t)(a4 >> 24);
        if (a0) dst[i + 0] = (a0 >= 252u) ? color : blend_px565_fast(dst[i + 0], fg32, color, a0);
        if (a1) dst[i + 1] = (a1 >= 252u) ? color : blend_px565_fast(dst[i + 1], fg32, color, a1);
        if (a2) dst[i + 2] = (a2 >= 252u) ? color : blend_px565_fast(dst[i + 2], fg32, color, a2);
        if (a3) dst[i + 3] = (a3 >= 252u) ? color : blend_px565_fast(dst[i + 3], fg32, color, a3);
    }
    for (; i < w; ++i) {
        uint8_t a = alpha[i];
        if (!a) {
            continue;
        }
        if (a >= 252u) {
            dst[i] = color;
            continue;
        }
        dst[i] = blend_px565_fast(dst[i], fg32, color, a);
    }
}

void CF_BLEND_HOT_ATTR esp_compact_font_blend_rgb565(uint16_t *row, int x, const uint8_t *alpha,
                                                     int w, uint16_t color)
{
    if (!row || !alpha || w <= 0) {
        return;
    }
#if defined(ESP_PLATFORM) && defined(SOC_CPU_HAS_PIE) && SOC_CPU_HAS_PIE
    if (w >= 4) {
        esp_cf_blend_rgb565_asm(row, x, alpha, w, color);
    } else
#endif  /* ESP_PLATFORM && SOC_CPU_HAS_PIE */
    {
        blend_rgb565_c(row, x, alpha, w, color);
    }
}

void esp_compact_font_blend_rgb888(uint8_t *row, int x, const uint8_t *alpha,
                                   int w, uint32_t color)
{
    uint8_t fr = (uint8_t)((color >> 16) & 0xFF);
    uint8_t fg = (uint8_t)((color >> 8) & 0xFF);
    uint8_t fb = (uint8_t)(color & 0xFF);
    uint8_t *p = row + (size_t)x * 3;
    int i;

    if (!row || !alpha || w <= 0) {
        return;
    }
    for (i = 0; i < w; ++i, p += 3) {
        uint8_t a = alpha[i];
        uint32_t ib;

        if (!a) {
            continue;
        }
        if (a == 255) {
            p[0] = fr;
            p[1] = fg;
            p[2] = fb;
            continue;
        }
        ib = 256u - a;
        p[0] = (uint8_t)((fr * a + p[0] * ib) >> 8);
        p[1] = (uint8_t)((fg * a + p[1] * ib) >> 8);
        p[2] = (uint8_t)((fb * a + p[2] * ib) >> 8);
    }
}

void esp_compact_font_blend_gray(uint8_t *row, int x, const uint8_t *alpha, int w, uint8_t ink)
{
    uint8_t *p = row + x;
    int i;

    if (!row || !alpha || w <= 0) {
        return;
    }
    for (i = 0; i < w; ++i) {
        uint8_t a = alpha[i];
        uint32_t ib;

        if (!a) {
            continue;
        }
        if (a == 255) {
            p[i] = ink;
            continue;
        }
        ib = 256u - a;
        p[i] = (uint8_t)((ink * a + p[i] * ib) >> 8);
    }
}

void esp_compact_font_blend_mono(uint8_t *row, int x, const uint8_t *alpha, int w, int ink)
{
    int i;

    if (!row || !alpha || w <= 0) {
        return;
    }
    for (i = 0; i < w; ++i) {
        int px;
        uint8_t mask;

        if (alpha[i] < 128) {
            continue;
        }
        px = x + i;
        mask = (uint8_t)(0x80u >> (px & 7));
        if (ink) {
            row[px >> 3] |= mask;
        } else {
            row[px >> 3] &= (uint8_t)~mask;
        }
    }
}
