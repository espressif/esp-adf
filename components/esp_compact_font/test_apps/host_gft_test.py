#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0
"""Host unit test and benchmark for GFT font generation, decoding, and recent enhancements.

Tests:
  1. Verifies test_apps/assets/ascii_16_2bpp.gft decodes 100% identically to ascii_16_2bpp.gfh.
  2. Exercises tools/mk_gft.py generation across 1/2/4 bpp (and 4bpp 2x4 tiles) from a real TTF/OTF.
  3. Verifies round-trip decode, VFS/file streaming, cache + cache_stats, direct_index on GFH,
     and esp_compact_font_draw_rgb565_rect clipping.
  4. Benchmarks GFT vs GFH (file size, open time, decode us/glyph, MAE/PSNR vs GFH).

Usage:
  python3 test_apps/host_gft_test.py [--font /path/to/font.ttf] [--px 36]
  HOST_SANITIZE=1 python3 test_apps/host_gft_test.py
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMP = HERE.parent
TOOLS = COMP / 'tools'
ASSETS = HERE / 'assets'

sys.path.insert(0, str(TOOLS))
import mk_gfh  # noqa: E402
import mk_gft  # noqa: E402
from raster import ensure_raster, parse_ra8  # noqa: E402

HARNESS_C = r'''
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_compact_font.h"
#include "esp_compact_font_cache.h"

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint8_t *read_all(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    long sz;
    uint8_t *buf;
    if (!fp) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0 || (sz = ftell(fp)) < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = (size_t)sz;
    return buf;
}

static int assert_eq_glyphs(esp_compact_font_handle_t a, esp_compact_font_handle_t b, int exact)
{
    uint32_t na = esp_compact_font_glyph_count(a);
    uint32_t nb = esp_compact_font_glyph_count(b);
    uint8_t ba[ESP_COMPACT_FONT_GLYPH_MAX];
    uint8_t bb[ESP_COMPACT_FONT_GLYPH_MAX];
    double se = 0.0;
    double sae = 0.0;
    uint64_t px_n = 0;

    if (na != nb || na == 0) {
        fprintf(stderr, "FAIL: count mismatch %u vs %u\n", na, nb);
        return 1;
    }
    if (esp_compact_font_get_base_pixel(a) != esp_compact_font_get_base_pixel(b)) {
        fprintf(stderr, "FAIL: base_px mismatch\n");
        return 1;
    }
    for (uint32_t i = 0; i < na; i++) {
        uint32_t cpa = 0, cpb = 0;
        esp_compact_font_glyph_t ga, gb;
        if (esp_compact_font_codepoint(a, i, &cpa) != ESP_COMPACT_FONT_OK ||
            esp_compact_font_codepoint(b, i, &cpb) != ESP_COMPACT_FONT_OK ||
            cpa != cpb) {
            fprintf(stderr, "FAIL: cp mismatch at %u\n", i);
            return 1;
        }
        if (esp_compact_font_decode(a, cpa, ba, sizeof(ba), &ga) != ESP_COMPACT_FONT_OK ||
            esp_compact_font_decode(b, cpb, bb, sizeof(bb), &gb) != ESP_COMPACT_FONT_OK) {
            fprintf(stderr, "FAIL: decode failed at U+%04X\n", cpa);
            return 1;
        }
        if (ga.w != gb.w || ga.h != gb.h || ga.advance != gb.advance) {
            fprintf(stderr, "FAIL: metrics mismatch at U+%04X (%dx%d adv %d vs %dx%d adv %d)\n",
                    cpa, ga.w, ga.h, ga.advance, gb.w, gb.h, gb.advance);
            return 1;
        }
        size_t n = (size_t)ga.w * (size_t)ga.h;
        if (exact) {
            if (ga.left != gb.left || ga.top != gb.top) {
                fprintf(stderr, "FAIL: bearing mismatch at U+%04X (%d,%d vs %d,%d)\n",
                        cpa, ga.left, ga.top, gb.left, gb.top);
                return 1;
            }
            if (n > 0 && memcmp(ba, bb, n) != 0) {
                fprintf(stderr, "FAIL: pixel mismatch at U+%04X\n", cpa);
                return 1;
            }
        }
        for (size_t k = 0; k < n; k++) {
            double d = (double)ba[k] - (double)bb[k];
            sae += fabs(d);
            se += d * d;
        }
        px_n += n;
    }
    if (!exact && px_n > 0) {
        double mae = sae / (double)px_n;
        double mse = se / (double)px_n;
        double psnr = mse > 0.0 ? 10.0 * log10((255.0 * 255.0) / mse) : 99.99;
        printf("  quality vs gfh: MAE=%.2f PSNR=%.2f dB\n", mae, psnr);
    }
    return 0;
}

static int test_asset_exact(const char *gfh_path, const char *gft_path)
{
    size_t gfh_len = 0, gft_len = 0;
    uint8_t *gfh_buf = read_all(gfh_path, &gfh_len);
    uint8_t *gft_buf = read_all(gft_path, &gft_len);
    esp_compact_font_cfg_t cfg = {0};
    esp_compact_font_handle_t gfh = NULL, gft = NULL, gft_file = NULL, gfh_dir = NULL;
    esp_compact_font_cache_cfg_t ccfg = {0};
    esp_compact_font_cache_handle_t cache = NULL;
    int rc = 1;

    if (!gfh_buf || !gft_buf) {
        fprintf(stderr, "FAIL: missing assets\n");
        goto out;
    }
    if (esp_compact_font_open(&cfg, &gfh) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_mem_src(gfh, gfh_buf, gfh_len) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_open(&cfg, &gft) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_mem_src(gft, gft_buf, gft_len) != ESP_COMPACT_FONT_OK) {
        fprintf(stderr, "FAIL: open mem assets\n");
        goto out;
    }
    if (strcmp(esp_compact_font_name(gft), "gft") != 0) {
        fprintf(stderr, "FAIL: unexpected codec name %s\n", esp_compact_font_name(gft));
        goto out;
    }
    if (assert_eq_glyphs(gfh, gft, 1) != 0) {
        goto out;
    }

    /* Streaming file source matches mem source 100% */
    if (esp_compact_font_open(&cfg, &gft_file) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_file_src(gft_file, gft_path) != ESP_COMPACT_FONT_OK) {
        fprintf(stderr, "FAIL: open gft file src\n");
        goto out;
    }
    if (assert_eq_glyphs(gft, gft_file, 1) != 0) {
        goto out;
    }

    /* direct_index on GFH matches cached index 100% */
    cfg.direct_index = true;
    if (esp_compact_font_open(&cfg, &gfh_dir) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_mem_src(gfh_dir, gfh_buf, gfh_len) != ESP_COMPACT_FONT_OK) {
        fprintf(stderr, "FAIL: open gfh direct_index\n");
        goto out;
    }
    if (assert_eq_glyphs(gfh, gfh_dir, 1) != 0) {
        goto out;
    }

    /* Cache + cache_stats + draw_rgb565_rect */
    ccfg.slots = 32;
    if (esp_compact_font_cache_create(&ccfg, &cache) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_cache_bind(gft, cache) != ESP_COMPACT_FONT_OK) {
        fprintf(stderr, "FAIL: cache create/bind\n");
        goto out;
    }
    esp_compact_font_glyph_t g;
    if (esp_compact_font_get(gft, 'A', &g) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_get(gft, 'A', &g) != ESP_COMPACT_FONT_OK) {
        fprintf(stderr, "FAIL: cache get\n");
        goto out;
    }
    uint32_t hits = 0, misses = 0;
    int slots = 0, resident = 0;
    esp_compact_font_cache_stats(cache, &hits, &misses, NULL, NULL, &slots, &resident);
    if (hits != 1 || misses != 1 || slots != 32 || resident != 1) {
        fprintf(stderr, "FAIL: cache stats h=%u m=%u s=%d r=%d\n", hits, misses, slots, resident);
        goto out;
    }
    uint16_t fb[48 * 48];
    memset(fb, 0xFF, sizeof(fb));
    int adv = 0;
    if (esp_compact_font_draw_rgb565_rect(gft, fb, 48, 8, 8, 24, 32, 6, 26, 'A', 0x0000, &adv) != ESP_COMPACT_FONT_OK || adv <= 0) {
        fprintf(stderr, "FAIL: draw_rgb565_rect\n");
        goto out;
    }
    int ink = 0;
    for (int i = 0; i < 48 * 48; i++) {
        if (fb[i] != 0xFFFF) {
            int x = i % 48, y = i / 48;
            if (x < 8 || x >= 24 || y < 8 || y >= 32) {
                fprintf(stderr, "FAIL: draw_rgb565_rect wrote outside clip at (%d,%d)\n", x, y);
                goto out;
            }
            ink++;
        }
    }
    if (ink == 0) {
        fprintf(stderr, "FAIL: draw_rgb565_rect drew zero pixels\n");
        goto out;
    }
    esp_compact_font_cache_bind(gft, NULL);
    esp_compact_font_cache_destroy(cache);

    printf("PASS: ascii_16_2bpp exact match (gfh=%zu B, gft=%zu B), stream, direct_index, cache_stats, draw_rgb565_rect\n",
           gfh_len, gft_len);
    rc = 0;
out:
    esp_compact_font_close(gfh);
    esp_compact_font_close(gft);
    esp_compact_font_close(gft_file);
    esp_compact_font_close(gfh_dir);
    free(gfh_buf);
    free(gft_buf);
    return rc;
}

static int bench_pair(const char *label, const char *gfh_path, const char *gft_path, int rounds)
{
    size_t gfh_len = 0, gft_len = 0;
    uint8_t *gfh_buf = read_all(gfh_path, &gfh_len);
    uint8_t *gft_buf = read_all(gft_path, &gft_len);
    uint8_t *alpha = malloc(ESP_COMPACT_FONT_GLYPH_MAX);
    esp_compact_font_cfg_t cfg = {0};
    esp_compact_font_handle_t gfh = NULL, gft = NULL;
    uint64_t t0, gfh_open, gft_open, gfh_dec, gft_dec;
    uint32_t n;
    int rc = 1;

    if (!gfh_buf || !gft_buf || !alpha) {
        goto out;
    }
    t0 = now_us();
    if (esp_compact_font_open(&cfg, &gfh) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_mem_src(gfh, gfh_buf, gfh_len) != ESP_COMPACT_FONT_OK) {
        goto out;
    }
    gfh_open = now_us() - t0;

    t0 = now_us();
    if (esp_compact_font_open(&cfg, &gft) != ESP_COMPACT_FONT_OK ||
        esp_compact_font_set_mem_src(gft, gft_buf, gft_len) != ESP_COMPACT_FONT_OK) {
        goto out;
    }
    gft_open = now_us() - t0;

    if (assert_eq_glyphs(gfh, gft, 0) != 0) {
        goto out;
    }
    n = esp_compact_font_glyph_count(gfh);

    t0 = now_us();
    for (int r = 0; r < rounds; r++) {
        for (uint32_t i = 0; i < n; i++) {
            if (esp_compact_font_decode_at(gfh, i, alpha, ESP_COMPACT_FONT_GLYPH_MAX, NULL) != ESP_COMPACT_FONT_OK) {
                fprintf(stderr, "FAIL: gfh decode_at %u\n", i);
                goto out;
            }
        }
    }
    gfh_dec = now_us() - t0;

    t0 = now_us();
    for (int r = 0; r < rounds; r++) {
        for (uint32_t i = 0; i < n; i++) {
            if (esp_compact_font_decode_at(gft, i, alpha, ESP_COMPACT_FONT_GLYPH_MAX, NULL) != ESP_COMPACT_FONT_OK) {
                fprintf(stderr, "FAIL: gft decode_at %u\n", i);
                goto out;
            }
        }
    }
    gft_dec = now_us() - t0;

    double total = (double)n * (double)rounds;
    double gfh_us = (double)gfh_dec / total;
    double gft_us = (double)gft_dec / total;
    printf("BENCH %-10s glyphs=%u | GFH=%7.1f KB open=%4llu us dec=%.2f us/gl | GFT=%7.1f KB open=%4llu us dec=%.2f us/gl | size=%.2fx speed=%.2fx\n",
           label, n,
           (double)gfh_len / 1024.0, (unsigned long long)gfh_open, gfh_us,
           (double)gft_len / 1024.0, (unsigned long long)gft_open, gft_us,
           (double)gft_len / (double)gfh_len,
           gft_us > 0.0 ? gfh_us / gft_us : 0.0);
    rc = 0;
out:
    esp_compact_font_close(gfh);
    esp_compact_font_close(gft);
    free(gfh_buf);
    free(gft_buf);
    free(alpha);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        return 1;
    }
    if (strcmp(argv[1], "exact") == 0 && argc == 4) {
        return test_asset_exact(argv[2], argv[3]);
    }
    if (strcmp(argv[1], "bench") == 0 && argc == 6) {
        return bench_pair(argv[2], argv[3], argv[4], atoi(argv[5]));
    }
    return 1;
}
'''


def find_default_font() -> Path:
    candidates = [
        Path('/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'),
        Path('/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc'),
    ]
    for p in candidates:
        if p.is_file():
            return p
    raise SystemExit('No font found; pass --font /path/to/font.ttf')


def compile_harness(td: Path) -> Path:
    stub = td / 'esp_log.h'
    stub.write_text('''#pragma once
#include <stdio.h>
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E (%s): " fmt "\\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W (%s): " fmt "\\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); (void)(fmt); } while (0)
#define ESP_LOGD(tag, fmt, ...) do { (void)(tag); (void)(fmt); } while (0)
''')
    harness = td / 'host_gft.c'
    harness.write_text(HARNESS_C)
    out = td / 'host_gft'
    cmd = [
        os.environ.get('CC', 'gcc'),
        '-O2', '-Wall', '-Wextra', '-std=c11', '-D_GNU_SOURCE',
        f'-I{COMP / "include"}', f'-I{COMP / "private_inc"}', f'-I{td}',
    ]
    if os.environ.get('HOST_SANITIZE', '0') == '1':
        cmd += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    cmd += [
        '-o', str(out),
        str(harness),
        str(COMP / 'src/esp_cf.c'),
        str(COMP / 'src/esp_cf_cache.c'),
        str(COMP / 'src/esp_cf_gfh.c'),
        str(COMP / 'src/gfh_dec.c'),
        str(COMP / 'src/esp_cf_gft.c'),
        str(COMP / 'src/esp_cf_scale.c'),
        str(COMP / 'src/esp_cf_blend.c'),
        str(COMP / 'src/esp_cf_draw.c'),
        f'-Wl,-T,{COMP / "examples/font_benchmark/host_codec.ld"}',
        '-lm',
    ]
    subprocess.check_call(cmd)
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--font', type=Path, default=None, help='Source TTF/OTF/TTC font')
    ap.add_argument('--cps', type=Path, default=None, help='Optional codepoints file')
    ap.add_argument('--px', type=int, default=36, help='Pixel size (default: 36)')
    ap.add_argument('--rounds', type=int, default=50, help='Benchmark decode rounds')
    args = ap.parse_args()

    font = args.font or find_default_font()
    raster = ensure_raster(TOOLS)

    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        bin_p = compile_harness(td_p)

        # 1. Verify checked-in ascii_16_2bpp.gft matches ascii_16_2bpp.gfh identically
        subprocess.check_call([
            str(bin_p), 'exact',
            str(ASSETS / 'ascii_16_2bpp.gfh'),
            str(ASSETS / 'ascii_16_2bpp.gft'),
        ])

        # 2. Generate 1/2/4 bpp + 4bpp-2x4 fonts via mk_gft.py & compare against GFH
        if args.cps and args.cps.is_file():
            cps_p = args.cps
        else:
            cps_p = td_p / 'cps.txt'
            cps = list(range(0x20, 0x7F))
            cps_p.write_text('\n'.join(f'0x{c:X}' for c in cps))

        ra8_p = td_p / 'sample.ra8'
        subprocess.check_call([str(raster), str(font), str(args.px), str(ra8_p), str(cps_p)])
        got_px, ents = parse_ra8(ra8_p.read_bytes())

        for bpp, tile_2x4, tag in [(1, False, '1bpp'), (2, False, '2bpp'), (4, False, '4bpp'), (4, True, '4bpp_2x4')]:
            gfh_p = td_p / f'test_{bpp}.gfh'
            gft_p = td_p / f'test_{tag}.gft'
            if not gfh_p.exists():
                mk_gfh.write_gfh(gfh_p, got_px, ents, bpp)
            if not tile_2x4:
                subprocess.check_call([
                    sys.executable, str(TOOLS / 'mk_gft.py'),
                    '--font', str(font), '--cps', str(cps_p),
                    '--px', str(args.px), '--bpp', str(bpp),
                    '-o', str(gft_p),
                ])
            else:
                mk_gft.write_gft(gft_p, got_px, ents, bpp=bpp, K=512, tile_2x4=True)
            subprocess.check_call([
                str(bin_p), 'bench', tag, str(gfh_p), str(gft_p), str(args.rounds),
            ])

    print('host gft test ok')


if __name__ == '__main__':
    main()
