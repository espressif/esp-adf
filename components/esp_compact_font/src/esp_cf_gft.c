/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * GFT1 codec: 1/2/4-bit 4x4 (or 2x4) tile codebook + zero/above RLE +
 * canonical 15-bit Huffman bitstream + zero-RAM 32-glyph block-delta index.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#include "soc/soc_caps.h"
#define GFT_HOT_ATTR IRAM_ATTR
#else
#define GFT_HOT_ATTR
#endif

#include "esp_compact_font_priv.h"

#define GFT_MAGIC       0x31544647u  /* "GFT1" */
#if defined(CONFIG_ESP_COMPACT_FONT_GFT_LUT_LOW_RAM)
#define GFT_LUT_BITS    8
#elif defined(CONFIG_ESP_COMPACT_FONT_GFT_LUT_BALANCED)
#define GFT_LUT_BITS    10
#elif defined(CONFIG_ESP_COMPACT_FONT_GFT_LUT_BITS)
#define GFT_LUT_BITS    CONFIG_ESP_COMPACT_FONT_GFT_LUT_BITS
#else
#define GFT_LUT_BITS    12
#endif
#define GFT_LUT_SIZE    (1u << GFT_LUT_BITS)
#define GFT_MAX_PAIRS   512
#define GFT_MAX_SYMS    (1056 + GFT_MAX_PAIRS)
#define GFT_FLAG_2X4    0x0002u
#define GFT_FLAG_PAIRS  0x0004u
#define GFT_FLAG_BLK_LEFT 0x0008u

typedef struct __attribute__((packed)) {
    uint32_t  magic;
    uint8_t   bpp;
    uint8_t   base_px;
    int8_t    ascent;
    int8_t    descent;
    int8_t    min_left;
    int8_t    max_top;
    uint16_t  num_syms;
    uint16_t  K;
    uint16_t  flags;
    uint32_t  num_glyphs;
    uint32_t  num_blocks;
    uint32_t  stream_len;
} gft_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t  base_cp;
    uint32_t  base_off;
    uint32_t  first_gi;
    uint16_t  count;
    uint16_t  pad;
} gft_block_t;

typedef struct __attribute__((packed)) {
    uint16_t  cp_delta;
    uint16_t  rel_off;
    uint32_t  m32;
} gft_entry_t;

typedef struct {
    uint32_t  w[4];
} gft_tile_a8_t;

#if defined(ESP_PLATFORM) && SOC_CPU_HAS_PIE
typedef struct {
    const uint8_t       *src;
    uint8_t             *dst;
    int                  w;
    int                  h;
    const gft_tile_a8_t *cb;
    const uint16_t      *lut;
    uint32_t             K;
    const uint16_t      *first_code;
    const uint16_t      *first_sym;
    const uint16_t      *len_count;
    const uint16_t      *sym_sorted;
    const uint32_t      *pair_lut;
} gft_pie_ctx_t;

void esp_cf_gft_zero_a8_pie(uint8_t *dst, size_t n);
int esp_cf_gft_decode_4x4_pie(const gft_pie_ctx_t *ctx);
#endif

typedef struct {
    gft_hdr_t          hdr;
    size_t             blocks_off;
    size_t             entries_off;
    size_t             stream_off;
    const gft_block_t *blocks;
    const gft_entry_t *entries;
    const uint8_t     *stream;
    gft_block_t       *blocks_owned;
    gft_entry_t       *entries_owned;
    gft_tile_a8_t     *cb_a8_aligned;
    void              *cb_a8_raw;
    uint32_t          *pair_lut;
    uint16_t          *sym_sorted;
    uint16_t           num_pairs;
    uint16_t           lut[GFT_LUT_SIZE];
    uint16_t           first_code[16];
    uint16_t           first_sym[16];
    uint16_t           len_count[16];
    uint32_t           tail[]; /* 4B-aligned: pair_lut[num_pairs] then sym_sorted[num_syms] */
} gft_priv_t;

static inline uint32_t gft_bitrev(uint32_t v, int n)
{
    uint32_t r = 0;
    for (int i = 0; i < n; i++) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

static inline uint16_t gft_ru16(const uint8_t *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static inline uint32_t gft_ru32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline int gft_read_block(const esp_cf_t *font, const gft_priv_t *priv,
                                 uint32_t bi, gft_block_t *out)
{
    if (__builtin_expect(bi >= priv->hdr.num_blocks, 0)) {
        return -1;
    }
    if (__builtin_expect(priv->blocks != NULL, 1)) {
        *out = priv->blocks[bi];
        return 0;
    }
    return esp_cf_read((esp_cf_t *)font,
                       priv->blocks_off + (size_t)bi * sizeof(*out),
                       out, sizeof(*out)) ? 0 : -1;
}

static inline int gft_read_entry(const esp_cf_t *font, const gft_priv_t *priv,
                                 uint32_t gi, gft_entry_t *out)
{
    if (__builtin_expect(gi >= priv->hdr.num_glyphs, 0)) {
        return -1;
    }
    if (__builtin_expect(priv->entries != NULL, 1)) {
        *out = priv->entries[gi];
        return 0;
    }
    return esp_cf_read((esp_cf_t *)font,
                       priv->entries_off + (size_t)gi * sizeof(*out),
                       out, sizeof(*out)) ? 0 : -1;
}

static uint32_t gft_glyph_end_off(const esp_cf_t *font, const gft_priv_t *priv,
                                  uint32_t bi, const gft_block_t *blk, uint32_t gi)
{
    for (uint32_t next_gi = gi + 1; next_gi < priv->hdr.num_glyphs; next_gi++) {
        gft_entry_t ne;
        if (gft_read_entry(font, priv, next_gi, &ne) != 0) {
            break;
        }
        if (ne.rel_off == 0xFFFFu) {
            continue;
        }
        if (next_gi < blk->first_gi + blk->count) {
            return blk->base_off + ne.rel_off;
        }
        for (uint32_t nbi = bi + 1; nbi < priv->hdr.num_blocks; nbi++) {
            gft_block_t nb;
            if (gft_read_block(font, priv, nbi, &nb) != 0) {
                break;
            }
            if (next_gi < nb.first_gi + nb.count) {
                return nb.base_off + ne.rel_off;
            }
        }
        break;
    }
    return priv->hdr.stream_len > 8 ? priv->hdr.stream_len - 8 : priv->hdr.stream_len;
}

static int GFT_HOT_ATTR gft_fill_glyph(const esp_cf_t *font, const gft_priv_t *priv,
                                       uint32_t bi, const gft_block_t *blk,
                                       uint32_t gi, const gft_entry_t *ent,
                                       esp_cf_glyph_t *out)
{
    uint32_t m = ent->m32;
    int w = (int)(m & 0x7Fu);
    int h = (int)((m >> 7) & 0x7Fu);
    int adv = (int)((m >> 14) & 0x7Fu);
    int base_left = (priv->hdr.flags & GFT_FLAG_BLK_LEFT)
                        ? (int)(int8_t)(blk->pad & 0xFFu)
                        : (int)priv->hdr.min_left;
    int left = base_left + (int)((m >> 21) & 0x1Fu);
    int top = (int)priv->hdr.max_top - (int)((m >> 26) & 0x3Fu);

    out->cp = blk->base_cp + ent->cp_delta;
    out->advance = (int8_t)adv;
    if (esp_cf_store_i8(left, &out->left) != 0 ||
        esp_cf_store_i8(top, &out->top) != 0) {
        return -1;
    }
    out->w = (int8_t)w;
    out->h = (int8_t)h;
    if (__builtin_expect(ent->rel_off == 0xFFFFu || w == 0 || h == 0, 0)) {
        out->w = 0;
        out->h = 0;
        out->data_off = 0;
        out->frame_len = 0;
        return 0;
    }
    uint32_t start_off = blk->base_off + ent->rel_off;
    out->data_off = start_off;
    if (__builtin_expect(priv->stream != NULL, 1)) {
        /* Memory-mapped / Flash XIP / PSRAM stream: skip scanning next entry! */
        out->frame_len = 1;
        return 0;
    }
    uint32_t end_off = gft_glyph_end_off(font, priv, bi, blk, gi);
    uint32_t flen = (end_off > start_off) ? (end_off - start_off) : 0;
    if (flen + 8u <= 0xFFFFu && start_off + flen + 8u <= priv->hdr.stream_len) {
        flen += 8u;
    } else if (start_off < priv->hdr.stream_len) {
        flen = priv->hdr.stream_len - start_off;
        if (flen > 0xFFFFu) {
            flen = 0xFFFFu;
        }
    }
    out->frame_len = (uint16_t)flen;
    return 0;
}

static int gft_lookup_cp(const esp_cf_t *font, uint32_t cp, esp_cf_glyph_t *out)
{
    const gft_priv_t *priv = esp_cf_priv((esp_cf_t *)font);
    if (!priv || priv->hdr.num_blocks == 0) {
        return -1;
    }
    uint32_t lo = 0;
    uint32_t hi = priv->hdr.num_blocks - 1;
    while (lo < hi) {
        uint32_t mid = (lo + hi + 1u) >> 1;
        gft_block_t mb;
        if (gft_read_block(font, priv, mid, &mb) != 0) {
            return -1;
        }
        if (mb.base_cp <= cp) {
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    gft_block_t blk;
    if (gft_read_block(font, priv, lo, &blk) != 0 || cp < blk.base_cp) {
        return -1;
    }
    uint32_t target_d = cp - blk.base_cp;
    if (target_d > 0xFFFFu) {
        return -1;
    }
    if (blk.count == 0 || blk.first_gi > priv->hdr.num_glyphs ||
        blk.count > priv->hdr.num_glyphs - blk.first_gi) {
        return -1;
    }
    if (priv->entries != NULL) {
        uint32_t l = blk.first_gi;
        uint32_t r = blk.first_gi + blk.count;
        while (l < r) {
            uint32_t m = (l + r) >> 1;
            const gft_entry_t *ent = &priv->entries[m];
            if (ent->cp_delta == target_d) {
                return gft_fill_glyph(font, priv, lo, &blk, m, ent, out);
            }
            if (ent->cp_delta < target_d) {
                l = m + 1u;
            } else {
                r = m;
            }
        }
        return -1;
    }
    if (blk.count > 32u) {
        return -1;
    }
    gft_entry_t blk_ents[32];
    if (!esp_cf_read((esp_cf_t *)font,
                     priv->entries_off + (size_t)blk.first_gi * sizeof(blk_ents[0]),
                     blk_ents, (size_t)blk.count * sizeof(blk_ents[0]))) {
        return -1;
    }
    uint32_t l = 0;
    uint32_t r = blk.count;
    while (l < r) {
        uint32_t m = (l + r) >> 1;
        const gft_entry_t *ent = &blk_ents[m];
        if (ent->cp_delta == target_d) {
            return gft_fill_glyph(font, priv, lo, &blk, blk.first_gi + m, ent, out);
        }
        if (ent->cp_delta < target_d) {
            l = m + 1u;
        } else {
            r = m;
        }
    }
    return -1;
}

static int GFT_HOT_ATTR gft_lookup_at(const esp_cf_t *font, uint32_t index, esp_cf_glyph_t *out)
{
    const gft_priv_t *priv = esp_cf_priv((esp_cf_t *)font);
    if (!priv || index >= priv->hdr.num_glyphs || priv->hdr.num_blocks == 0) {
        return -1;
    }
    uint32_t bi = index >> 5;
    if (bi >= priv->hdr.num_blocks) {
        bi = priv->hdr.num_blocks - 1;
    }
    gft_block_t blk;
    if (gft_read_block(font, priv, bi, &blk) != 0) {
        return -1;
    }
    if (__builtin_expect(index < blk.first_gi || index >= blk.first_gi + blk.count, 0)) {
        uint32_t lo = 0;
        uint32_t hi = priv->hdr.num_blocks - 1;
        while (lo < hi) {
            uint32_t mid = (lo + hi + 1u) >> 1;
            if (gft_read_block(font, priv, mid, &blk) != 0) {
                return -1;
            }
            if (blk.first_gi <= index) {
                lo = mid;
            } else {
                hi = mid - 1u;
            }
        }
        bi = lo;
        if (gft_read_block(font, priv, bi, &blk) != 0) {
            return -1;
        }
    }
    gft_entry_t ent;
    if (gft_read_entry(font, priv, index, &ent) != 0) {
        return -1;
    }
    return gft_fill_glyph(font, priv, bi, &blk, index, &ent, out);
}

static int GFT_HOT_ATTR gft_decode_glyph(esp_cf_t *font, const esp_cf_glyph_t *glyph,
                                         uint8_t *dst, size_t dst_cap)
{
    const gft_priv_t *priv = esp_cf_priv(font);
    if (!priv || !glyph || !dst) {
        return -1;
    }
    int w = glyph->w;
    int h = glyph->h;
    size_t need = (size_t)w * (size_t)h;
    if (w <= 0 || h <= 0 || need > dst_cap || glyph->frame_len == 0) {
        return -1;
    }

    const uint8_t *src;
    const uint8_t *src_end;
    if (priv->stream) {
        if (glyph->data_off >= priv->hdr.stream_len) {
            return -1;
        }
        src = priv->stream + glyph->data_off;
        src_end = priv->stream + priv->hdr.stream_len;
    } else {
        if (glyph->data_off >= priv->hdr.stream_len) {
            return -1;
        }
        src = esp_cf_read(font, priv->stream_off + glyph->data_off, NULL, glyph->frame_len);
        if (!src) {
            return -1;
        }
        src_end = src + glyph->frame_len;
    }
    size_t avail = (size_t)(src_end - src);
    if (__builtin_expect(avail < 4u, 0)) {
        return -1;
    }

#if defined(ESP_PLATFORM) && SOC_CPU_HAS_PIE && (GFT_LUT_BITS == 12)
    if (__builtin_expect((priv->hdr.flags & GFT_FLAG_2X4) == 0, 1)) {
        size_t p_bw = (size_t)((w + 3) >> 2);
        size_t p_bh = (size_t)((h + 3) >> 2);
        /* Worst-case PIE read: 4 B initial prefetch + up to 15 bits (<= 2 B)
         * per tile + 2 B refill granularity. Keep the PIE loop untouched for
         * zero perf drop on normal glyphs; fall back to bounded C near EOF. */
        if (__builtin_expect(avail >= p_bw * p_bh * 2u + 8u, 1)) {
            gft_pie_ctx_t ctx = {
                .src        = src,
                .dst        = dst,
                .w          = w,
                .h          = h,
                .cb         = priv->cb_a8_aligned,
                .lut        = priv->lut,
                .K          = priv->hdr.K,
                .first_code = priv->first_code,
                .first_sym  = priv->first_sym,
                .len_count  = priv->len_count,
                .sym_sorted = priv->sym_sorted,
                .pair_lut   = priv->pair_lut,
            };
            return esp_cf_gft_decode_4x4_pie(&ctx);
        }
    }
    esp_cf_gft_zero_a8_pie(dst, need);
#else
    memset(dst, 0, need);
#endif

    int is_2x4 = (priv->hdr.flags & GFT_FLAG_2X4) ? 1 : 0;
    int bw = is_2x4 ? ((w + 1) >> 1) : ((w + 3) >> 2);
    int bh = (h + 3) >> 2;

    uint32_t bitbuf = gft_ru32(src);
    src += 4;
    int bitcnt = 32;

    const uint16_t K = priv->hdr.K;
    const gft_tile_a8_t *cb = priv->cb_a8_aligned;

    for (int ty = 0; ty < bh; ty++) {
        int y0 = ty << 2;
        int rem_h = h - y0;
        uint8_t *row_base = dst + (size_t)y0 * (size_t)w;
        int tx = 0;

        while (tx < bw) {
            if (bitcnt < 16) {
                if (__builtin_expect(src + 2 <= src_end, 1)) {
                    bitbuf |= ((uint32_t)gft_ru16(src) << bitcnt);
                    src += 2;
                    bitcnt += 16;
                } else if (src < src_end) {
                    bitbuf |= ((uint32_t)(*src++) << bitcnt);
                    bitcnt += 8;
                }
            }
            uint16_t entry = priv->lut[bitbuf & (GFT_LUT_SIZE - 1u)];
            uint16_t sym = 0;
            if (__builtin_expect(entry != 0, 1)) {
                int len = entry & 0xFu;
                if (__builtin_expect(len > bitcnt, 0)) {
                    return -1;
                }
                sym = entry >> 4;
                bitbuf >>= len;
                bitcnt -= len;
            } else {
                uint32_t c = 0;
                int matched = 0;
                for (int l = 1; l <= 15; l++) {
                    if (__builtin_expect(bitcnt <= 0, 0)) {
                        return -1;
                    }
                    c = (c << 1) | (bitbuf & 1u);
                    bitbuf >>= 1;
                    bitcnt--;
                    if (l > (int)GFT_LUT_BITS) {
                        uint32_t fc = priv->first_code[l];
                        uint32_t cnt = priv->len_count[l];
                        if (c >= fc && (c - fc) < cnt) {
                            sym = priv->sym_sorted[priv->first_sym[l] + (c - fc)];
                            matched = 1;
                            break;
                        }
                    }
                }
                if (!matched) {
                    return -1;
                }
            }

            if (sym < K) {
                if (__builtin_expect(!is_2x4, 1)) {
                    int x0 = tx << 2;
                    int rem_w = w - x0;
                    const uint32_t *t = cb[sym].w;
                    uint8_t *p = row_base + x0;
                    if (__builtin_expect(rem_w >= 4 && rem_h >= 4, 1)) {
                        memcpy(p,             &t[0], 4);
                        memcpy(p + w,         &t[1], 4);
                        memcpy(p + 2 * w,     &t[2], 4);
                        memcpy(p + 3 * w,     &t[3], 4);
                    } else {
                        int cw = rem_w < 4 ? rem_w : 4;
                        int ch = rem_h < 4 ? rem_h : 4;
                        const uint8_t *tb = (const uint8_t *)t;
                        for (int ry = 0; ry < ch; ry++) {
                            memcpy(p + ry * w, tb + (ry << 2), (size_t)cw);
                        }
                    }
                } else {
                    int x0 = tx << 1;
                    int rem_w = w - x0;
                    const uint16_t *t2 = (const uint16_t *)cb[sym].w;
                    uint8_t *p = row_base + x0;
                    if (__builtin_expect(rem_w >= 2 && rem_h >= 4, 1)) {
                        memcpy(p,         &t2[0], 2);
                        memcpy(p + w,     &t2[1], 2);
                        memcpy(p + 2 * w, &t2[2], 2);
                        memcpy(p + 3 * w, &t2[3], 2);
                    } else {
                        int cw = rem_w < 2 ? rem_w : 2;
                        int ch = rem_h < 4 ? rem_h : 4;
                        const uint8_t *tb = (const uint8_t *)t2;
                        for (int ry = 0; ry < ch; ry++) {
                            memcpy(p + ry * w, tb + (ry << 1), (size_t)cw);
                        }
                    }
                }
                tx++;
            } else if (sym < (uint16_t)(K + 8u)) {
                tx += (int)(sym - K) + 1;
            } else if (sym < (uint16_t)(K + 16u)) {
                int run = (int)(sym - (K + 8u)) + 1;
                if (tx + run > bw) {
                    run = bw - tx;
                }
                if (ty > 0 && run > 0) {
                    int x0 = is_2x4 ? (tx << 1) : (tx << 2);
                    int copy_w = is_2x4 ? (run << 1) : (run << 2);
                    if (x0 + copy_w > w) {
                        copy_w = w - x0;
                    }
                    int ch = rem_h < 4 ? rem_h : 4;
                    if (copy_w > 0) {
                        uint8_t *p = row_base + x0;
                        const uint8_t *above = p - 4 * w;
                        for (int ry = 0; ry < ch; ry++) {
                            memcpy(p + ry * w, above + ry * w, (size_t)copy_w);
                        }
                    }
                }
                tx += run;
            } else {
                /* Horizontal 4x4 tile pair super-symbol (lossless 8x4 bigram) */
                uint32_t pi = (uint32_t)sym - ((uint32_t)K + 16u);
                if (__builtin_expect(is_2x4 || pi >= priv->num_pairs, 0)) {
                    return -1;
                }
                uint32_t lr = priv->pair_lut[pi];
                const uint32_t *tL = cb[lr & 0xFFFFu].w;
                const uint32_t *tR = cb[lr >> 16].w;
                int x0 = tx << 2;
                int rem_w = w - x0;
                uint8_t *p = row_base + x0;
                if (__builtin_expect(rem_w >= 8 && rem_h >= 4, 1)) {
                    memcpy(p,             &tL[0], 4); memcpy(p + 4,             &tR[0], 4);
                    memcpy(p + w,         &tL[1], 4); memcpy(p + w + 4,         &tR[1], 4);
                    memcpy(p + 2 * w,     &tL[2], 4); memcpy(p + 2 * w + 4,     &tR[2], 4);
                    memcpy(p + 3 * w,     &tL[3], 4); memcpy(p + 3 * w + 4,     &tR[3], 4);
                } else {
                    int ch = rem_h < 4 ? rem_h : 4;
                    int cwL = rem_w < 4 ? rem_w : 4;
                    const uint8_t *tbL = (const uint8_t *)tL;
                    for (int ry = 0; ry < ch; ry++) {
                        memcpy(p + ry * w, tbL + (ry << 2), (size_t)cwL);
                    }
                    if (rem_w > 4) {
                        int cwR = (rem_w - 4) < 4 ? (rem_w - 4) : 4;
                        const uint8_t *tbR = (const uint8_t *)tR;
                        for (int ry = 0; ry < ch; ry++) {
                            memcpy(p + ry * w + 4, tbR + (ry << 2), (size_t)cwR);
                        }
                    }
                }
                tx += 2;
            }
        }
    }
    return 0;
}

static void gft_release(esp_cf_t *font)
{
    gft_priv_t *priv = esp_cf_priv(font);
    if (!priv) {
        return;
    }
    esp_cf_release(font, priv->blocks_owned);
    esp_cf_release(font, priv->entries_owned);
    esp_cf_release(font, priv->cb_a8_raw);
    esp_cf_free(font, priv);
    esp_cf_set_priv(font, NULL);
}

static int gft_bind(esp_cf_t *font, const uint8_t *file, size_t len)
{
    gft_hdr_t hdr;
    if (len < sizeof(hdr) || !esp_cf_read(font, 0, &hdr, sizeof(hdr))) {
        return -1;
    }
    if (hdr.magic != GFT_MAGIC || hdr.num_glyphs == 0 || hdr.num_blocks == 0 ||
        hdr.base_px == 0 || hdr.K == 0 || hdr.K > GFT_MAX_SYMS - 16u ||
        hdr.num_syms > GFT_MAX_SYMS || hdr.num_syms < (uint32_t)hdr.K + 16u) {
        return -1;
    }
    if ((hdr.flags & GFT_FLAG_2X4) && ((hdr.flags & GFT_FLAG_PAIRS) || hdr.bpp != 4)) {
        return -1;
    }
    if (!(hdr.flags & GFT_FLAG_PAIRS) && hdr.num_syms != (uint32_t)hdr.K + 16u) {
        return -1;
    }
    if (hdr.bpp != 1 && hdr.bpp != 2 && hdr.bpp != 4) {
        return -1;
    }

    size_t off = sizeof(hdr);
    if ((size_t)hdr.num_blocks > (len - off) / sizeof(gft_block_t)) {
        return -1;
    }
    size_t blocks_bytes = (size_t)hdr.num_blocks * sizeof(gft_block_t);
    size_t blocks_off = off;
    off += blocks_bytes;

    if ((size_t)hdr.num_glyphs > (len - off) / sizeof(gft_entry_t)) {
        return -1;
    }
    size_t entries_bytes = (size_t)hdr.num_glyphs * sizeof(gft_entry_t);
    size_t entries_off = off;
    off += entries_bytes;

    size_t hlen_bytes = ((size_t)hdr.num_syms + 1u) / 2u;
    if (hlen_bytes > len - off) {
        return -1;
    }
    size_t hlen_off = off;
    off += hlen_bytes;

    size_t cb_unit = (hdr.bpp == 1) ? 2u : ((hdr.bpp == 2) ? 4u : ((hdr.flags & GFT_FLAG_2X4) ? 4u : 8u));
    if ((size_t)hdr.K > (len - off) / cb_unit) {
        return -1;
    }
    size_t cb_bytes = (size_t)hdr.K * cb_unit;
    size_t cb_off = off;
    off += cb_bytes;

    uint16_t num_pairs = (hdr.flags & GFT_FLAG_PAIRS) ? (uint16_t)(hdr.num_syms - (hdr.K + 16u)) : 0u;
    if (num_pairs > GFT_MAX_PAIRS) {
        return -1;
    }
    size_t pair_bytes = (size_t)num_pairs * 4u;
    if (pair_bytes > len - off) {
        return -1;
    }
    size_t pair_off = off;
    off += pair_bytes;

    if (hdr.stream_len > len - off || hdr.stream_len < 8) {
        return -1;
    }
    size_t stream_off = off;

    size_t sym_bytes = (size_t)hdr.num_syms * sizeof(uint16_t);
    size_t priv_bytes = sizeof(gft_priv_t) + pair_bytes + sym_bytes;
    gft_priv_t *priv = esp_cf_malloc(font, priv_bytes);
    if (!priv) {
        return -1;
    }
    memset(priv, 0, priv_bytes);
    priv->pair_lut = pair_bytes ? priv->tail : NULL;
    priv->sym_sorted = (uint16_t *)(void *)((uint8_t *)priv->tail + pair_bytes);
    priv->hdr = hdr;
    priv->num_pairs = num_pairs;
    priv->blocks_off = blocks_off;
    priv->entries_off = entries_off;
    priv->stream_off = stream_off;
    size_t idx_ram = 0;
    if (file) {
        priv->blocks = (const gft_block_t *)(file + blocks_off);
        priv->entries = (const gft_entry_t *)(file + entries_off);
        priv->stream = file + stream_off;
    }
    /* Cache index tables in RAM when direct_index is off and the source is not
     * already owned in RAM (e.g. Flash XIP or VFS file stream). Fall back to
     * direct XIP/stream reads gracefully if memory allocation fails. */
    if (!font->direct_index && !font->src_owned) {
        priv->blocks_owned = esp_cf_retain(font, blocks_bytes);
        if (priv->blocks_owned) {
            if (!esp_cf_read(font, blocks_off, priv->blocks_owned, blocks_bytes)) {
                esp_cf_release(font, priv->blocks_owned);
                esp_cf_free(font, priv);
                return -1;
            }
            priv->blocks = priv->blocks_owned;
            idx_ram += blocks_bytes;
        }
        priv->entries_owned = esp_cf_retain(font, entries_bytes);
        if (priv->entries_owned) {
            if (!esp_cf_read(font, entries_off, priv->entries_owned, entries_bytes)) {
                esp_cf_release(font, priv->blocks_owned);
                esp_cf_release(font, priv->entries_owned);
                esp_cf_free(font, priv);
                return -1;
            }
            priv->entries = priv->entries_owned;
            idx_ram += entries_bytes;
        }
    } else if (!file) {
        /* Streaming with direct_index: keep only the compact block table (16 B
         * per 32 glyphs) so cp lookup stays at a single 256-byte entry read. */
        priv->blocks_owned = esp_cf_retain(font, blocks_bytes);
        if (priv->blocks_owned) {
            if (!esp_cf_read(font, blocks_off, priv->blocks_owned, blocks_bytes)) {
                esp_cf_release(font, priv->blocks_owned);
                esp_cf_free(font, priv);
                return -1;
            }
            priv->blocks = priv->blocks_owned;
            idx_ram += blocks_bytes;
        }
    }
    if (priv->blocks != NULL) {
        uint32_t prev_cp = 0;
        for (uint32_t i = 0; i < hdr.num_blocks; i++) {
            const gft_block_t *b = &priv->blocks[i];
            if (b->count == 0 || b->first_gi > hdr.num_glyphs ||
                b->count > hdr.num_glyphs - b->first_gi ||
                (i > 0 && b->base_cp <= prev_cp)) {
                esp_cf_release(font, priv->blocks_owned);
                esp_cf_release(font, priv->entries_owned);
                esp_cf_free(font, priv);
                return -1;
            }
            prev_cp = b->base_cp;
        }
    }
    if (pair_bytes > 0) {
        if (!esp_cf_read(font, pair_off, priv->pair_lut, pair_bytes)) {
            esp_cf_release(font, priv->blocks_owned);
            esp_cf_release(font, priv->entries_owned);
            esp_cf_free(font, priv);
            return -1;
        }
        for (uint16_t i = 0; i < num_pairs; i++) {
            uint32_t lr = priv->pair_lut[i];
            if ((lr & 0xFFFFu) >= hdr.K || (lr >> 16) >= hdr.K) {
                esp_cf_release(font, priv->blocks_owned);
                esp_cf_release(font, priv->entries_owned);
                esp_cf_free(font, priv);
                return -1;
            }
        }
    }

    uint8_t hlen_raw[(GFT_MAX_SYMS + 1) / 2];
    if (!esp_cf_read(font, hlen_off, hlen_raw, hlen_bytes)) {
        esp_cf_release(font, priv->blocks_owned);
        esp_cf_release(font, priv->entries_owned);
        esp_cf_free(font, priv);
        return -1;
    }

    uint8_t lens[GFT_MAX_SYMS];
    for (uint16_t i = 0; i < hdr.num_syms; i++) {
        uint8_t b = hlen_raw[i >> 1];
        uint8_t l = (i & 1u) ? (b >> 4) : (b & 0xFu);
        lens[i] = l;
        if (l > 0 && l < 16) {
            priv->len_count[l]++;
        }
    }

    uint16_t offsets[16];
    uint16_t sym_off = 0;
    uint32_t code = 0;
    for (int l = 1; l <= 15; l++) {
        priv->first_code[l] = (uint16_t)code;
        priv->first_sym[l] = sym_off;
        offsets[l] = sym_off;
        sym_off += priv->len_count[l];
        code = (code + priv->len_count[l]) << 1;
    }
    for (uint16_t s = 0; s < hdr.num_syms; s++) {
        uint8_t l = lens[s];
        if (l > 0 && l < 16) {
            priv->sym_sorted[offsets[l]++] = s;
        }
    }
    for (int l = 1; l <= (int)GFT_LUT_BITS; l++) {
        uint32_t c = priv->first_code[l];
        uint16_t s_idx = priv->first_sym[l];
        for (uint16_t j = 0; j < priv->len_count[l]; j++) {
            uint16_t sym = priv->sym_sorted[s_idx + j];
            uint32_t rc = gft_bitrev(c + j, l);
            uint16_t entry = (uint16_t)((sym << 4) | l);
            uint32_t step = 1u << l;
            for (uint32_t k = rc; k < GFT_LUT_SIZE; k += step) {
                priv->lut[k] = entry;
            }
        }
    }

    size_t cb_alloc = (size_t)hdr.K * sizeof(gft_tile_a8_t) + 16u;
    priv->cb_a8_raw = esp_cf_retain(font, cb_alloc);
    if (!priv->cb_a8_raw) {
        esp_cf_release(font, priv->blocks_owned);
        esp_cf_release(font, priv->entries_owned);
        esp_cf_free(font, priv);
        return -1;
    }
    priv->cb_a8_aligned = (gft_tile_a8_t *)(((uintptr_t)priv->cb_a8_raw + 15u) & ~(uintptr_t)15u);

    const uint8_t *cb_src = esp_cf_read(font, cb_off, NULL, cb_bytes);
    if (!cb_src) {
        esp_cf_release(font, priv->blocks_owned);
        esp_cf_release(font, priv->entries_owned);
        esp_cf_release(font, priv->cb_a8_raw);
        esp_cf_free(font, priv);
        return -1;
    }

    if (hdr.bpp == 1) {
        for (uint16_t k = 0; k < hdr.K; k++) {
            uint16_t m = gft_ru16(cb_src + (size_t)k * 2u);
            uint8_t *d = (uint8_t *)&priv->cb_a8_aligned[k];
            for (int i = 0; i < 16; i++) {
                d[i] = ((m >> i) & 1u) ? 255u : 0u;
            }
        }
    } else if (hdr.bpp == 2) {
        static const uint8_t lut2[4] = {0, 85, 170, 255};
        for (uint16_t k = 0; k < hdr.K; k++) {
            uint32_t m = gft_ru32(cb_src + (size_t)k * 4u);
            uint8_t *d = (uint8_t *)&priv->cb_a8_aligned[k];
            for (int i = 0; i < 16; i++) {
                d[i] = lut2[(m >> (2 * i)) & 3u];
            }
        }
    } else if (hdr.flags & GFT_FLAG_2X4) {
        for (uint16_t k = 0; k < hdr.K; k++) {
            const uint8_t *s = cb_src + (size_t)k * 4u;
            uint8_t *d = (uint8_t *)&priv->cb_a8_aligned[k];
            for (int i = 0; i < 4; i++) {
                uint8_t b = s[i];
                d[2 * i]     = (uint8_t)((b & 0xFu) * 17u);
                d[2 * i + 1] = (uint8_t)((b >> 4) * 17u);
            }
        }
    } else {
        for (uint16_t k = 0; k < hdr.K; k++) {
            const uint8_t *s = cb_src + (size_t)k * 8u;
            uint8_t *d = (uint8_t *)&priv->cb_a8_aligned[k];
            for (int i = 0; i < 8; i++) {
                uint8_t b = s[i];
                d[2 * i]     = (uint8_t)((b & 0xFu) * 17u);
                d[2 * i + 1] = (uint8_t)((b >> 4) * 17u);
            }
        }
    }

    font->count = hdr.num_glyphs;
    font->base_px = hdr.base_px;
    font->ascent = hdr.ascent;
    font->descent = hdr.descent;
    font->payload_off = stream_off;
    font->payload = file ? (file + stream_off) : NULL;
    font->lookup_cp = gft_lookup_cp;
    font->lookup_at = gft_lookup_at;
    esp_cf_set_priv(font, priv);
    esp_cf_set_extra(font, cb_alloc + idx_ram + pair_bytes + sym_bytes);

    if (esp_cf_probe_first(font) != 0) {
        return -1;
    }
    return 0;
}

ESP_COMPACT_FONT_REG(gft) = {
    .name    = "gft",
    .ext     = "gft",
    .magic   = GFT_MAGIC,
    .bind    = gft_bind,
    .decode  = gft_decode_glyph,
    .release = gft_release,
};
