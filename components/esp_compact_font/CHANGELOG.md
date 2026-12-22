# Changelog

## v1.1.0

### Features

- Add **GFT** (`GFT1`) tile-codebook atlas codec (`1/2/4-bpp`, `4x4` and `2x4` tiles, zero/above-row tile RLE, optional `8x4` tile-pair super-symbols, 15-bit canonical Huffman, block-delta index, and `tools/mk_gft.py` encoder), enabled by default via `CONFIG_ESP_COMPACT_FONT_GFT`
- Add 128-bit RISC-V PIE SIMD acceleration in IRAM for GFT `4x4` decoding (`src/esp_cf_gft_pie.S`) and RGB565 span blending (`src/esp_cf_blend_pie.S`) on ESP32-P4, plus a faster 5-bit C RGB565 blend path
- Add `direct_index` configuration and `esp_compact_font_set_direct_index()` API across GFH, GFZ, and GFT to choose between RAM-cached index lookup (default `false`, fastest) and direct Flash XIP / file lookup (`true`, zero index RAM)
- Add `esp_compact_font_draw_rgb565_rect()` for clipped RGB565 glyph rendering
- Add `esp_compact_font_cache_stats()` profiling counters (`hits`, `misses`, `decode_us`, `scale_us`, `slots`, `resident`) and optimize cache-hit lookup to skip glyph table search
- Use buffered `FILE*` (1 KB DMA-capable `setvbuf`) for VFS/filesystem font streaming
- Add GFT unit tests (`test_apps/main/test_gft.c`, `test_apps/host_gft_test.py`, `test_apps/assets/ascii_16_2bpp.gft`) and update `examples/font_benchmark`, `format.md`, `README.md`, and `README_CN.md` with GFT benchmarks and ESP32-S3 results

### Bug Fixes

- Replace RV32 Zbb `min`/`zext.h` instructions in `src/esp_cf_gft_pie.S` with pure RV32I equivalents for compatibility with ESP-IDF v5.5 / GCC 14.2 toolchains
- Free temporary index buffer on error path in `src/esp_cf_gfz.c`

## v1.0.1~1

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the `font_benchmark` example

## v1.0.1

### Changes

- Add ESP32-S31 support for the `font_benchmark` example

## v1.0.0

### Features

- Initial version of `esp_compact_font`
