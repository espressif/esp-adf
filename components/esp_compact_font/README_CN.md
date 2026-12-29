# ESP Compact Font — 面向 ESP32 的快速紧凑字体渲染

[![Component Registry](https://components.espressif.com/components/espressif/esp_compact_font/badge.svg)](https://components.espressif.com/components/espressif/esp_compact_font)
[English](./README.md)

**ESP Compact Font 是面向带显示屏的 ESP32 设备的轻量字体渲染组件。** 它帮助你在不依赖 LVGL 的情况下减小字库占用并高效绘制文字。

面向资源受限的嵌入式产品，它支持 UTF-8 文本、运行时字号缩放、可选字形缓存，以及卡拉 OK 式的逐段文字高亮。它特别适合中文界面以及其他需要覆盖大量 CJK 字符的应用。

## 主要特性

- **高压缩字库存储** — **GFT**（默认开启，近无损图块码本 + RLE + 规范 Huffman；4-bpp CJK 相比 GFH 体积减少最高 **75.5%**）与 **GFH**（无损 Huffman + 垂直 XOR）支持 1、2、4 位灰度字库压缩。
- **快速字形解码** — GFT 通过小型共享码本直接解码 4×4 图块，配合块差分索引（在 ESP32-P4 上支持 IRAM 128 位 PIE SIMD 加速）。
- **可配置索引缓存** — `direct_index` 可在“将索引缓存在 RAM 以获得最佳速度”（默认 `false`）与“直接从 Flash XIP / 文件查表以节省 RAM”（`true`，XIP 上略慢）之间切换。
- **运行时字号缩放** — 把一份字库缩放到不同像素尺寸，而不必为每种字号各存一份字体文件。
- **卡拉 OK 式高亮** — 按高亮色逐步显现文字，与音频播放或其他定时事件同步。
- **可选字形缓存** — 复用已解码字形，减少重复解码，并提供 `esp_compact_font_cache_stats()` 统计接口。
- **灵活的字库来源** — 从内存或带缓冲的文件系统路径加载，并可选择把字库数据拷入 RAM。
- **不依赖 LVGL** — 可在独立应用中使用，也可与现有图形框架一起使用。
- **多种输出格式** — 可绘制到 RGB565（含带裁剪的 `esp_compact_font_draw_rgb565_rect()`）、RGB888、灰度或单色表面。

## 核心亮点：无需外置 SD 卡即可实现全量中文字库渲染

借助 **GFT**，在低成本 ESP32 设备上**不接外置 SD 卡、不依赖 PSRAM**，直接从内置/模组 **SPI Flash（XIP）** 渲染全量 CJK 字库变为现实：

- **30,289 字全量 CJK @ `36 px`（`Noto Sans CJK` 基本区 + Ext-A + Ext-B+ + 兼容区）：**
  GFT 仅需 **`1.98 MB`（1-bpp）**、**`2.23 MB`（2-bpp）** 或 **`2.38 MB`（4-bpp）** —— 可与固件一起直接放进 **4 MB–8 MB Flash**（而 GFH 在 2/4-bpp 下需要 **4.79 MB / 9.70 MB**）。
- **6 万字超大 CJK @ `36 px`（含生僻字估算）：**
  即使在 4-bpp 高画质下，GFT 也仅约 **`~3.97–4.79 MB`** —— **8 MB Flash 即可免 SD 卡直装**（而 GFH 在 2/4-bpp 下需 **~9.59 MB / ~19.37 MB**）。
- **无需 PSRAM 即可流畅运行：**
  配合 `direct_index = true`，GFT 在 Flash XIP 上实现 **0 B 索引 RAM**，渲染 9,620 字 CJK 仅占 **`22.7–31.4 KB` 内部 SRAM** —— 已在 **4 MB Flash、无 PSRAM 的 ESP32-C3 @ 160 MHz** 上实测 **`47–52 µs/字形`**、**`4.9 ms` 秒开**。
- **显著降低 BOM 与硬件复杂度：**
  无需 microSD 卡座与 TF 卡成本，节省 SDMMC/SPI 引脚与文件系统挂载开销，避免插拔与卡片损坏带来的可靠性风险，开机即可直接渲染全量中文内容。

## 适用场景

ESP Compact Font 适合需要在有限 Flash、RAM 或算力下高效绘制文字的嵌入式产品。

- **智能显示与控制面板：** 菜单、设置、状态信息和设备标签。
- **中文界面：** 在不引入笨重运行时字体引擎的情况下显示 CJK 字符和标点。
- **电子书与 AI 助手：** 在内存受限的设备上显示大量文字。
- **卡拉 OK 与同步文本：** 随播放逐步高亮歌词。
- **嵌入式仪表盘与界面系统：** 高效绘制频繁更新的文字。

## 支持的字体格式

| 格式 | 说明 |
| --- | --- |
| **GFT** *（默认 `y`）* | 图块码本字库（`4×4` 或 `2×4` 图块）+ 零/上行 RLE + `8×4` 图块对超符号 + 规范 Huffman，支持 1、2、4 bpp。**大字库 CJK 场景下体积最小、解码最快、索引 RAM 最低。** |
| **GFH** *（始终链接）* | 无损 Huffman 编码字库（垂直 XOR 预测），支持 1、2、4 bpp 灰度字形。 |
| **LVGL 二进制（`.bin`）** | 可选支持由 `lv_font_conv` 生成的字体二进制。不需要链接 LVGL 库。 |
| **GFZ** | 可选的 2 bpp 字体格式，按字形使用 Zstandard 压缩。默认关闭，并需要额外的解码器代码。 |

### 相比 GFH，GFT 的优势

在中文字库（CJK）场景下，**GFT** 在体积、解码速度、打开延迟和内存占用上都显著优于 **GFH**：

- **体积大幅缩小（尤其 2/4 bpp）** — 共享图块码本固定仅 `3–6 KB`（无论字库是 9,600 字还是 60,000 字）。在 9,620 字 `36 px` CJK 上，GFT 相比 GFH 缩小 **22%（1-bpp）**、**52%（2-bpp）**、**72%（4-bpp）**；在 30,289 字 `36 px` CJK 上缩小 **22% / 53% / 76%**（4-bpp 缩小 **4.1 倍**）。
- **解码快 2×–4×** — 查表贴图 + 零/上行 RLE + `8×4` 水平图块对超符号一次 Huffman 符号即可输出 16–32 个像素，在 ESP32-P4 上还提供 IRAM 128 位 PIE SIMD 加速。
- **Flash XIP 打开快约 8.5×** — 在 ESP32-S3 上，GFT 打开 9,620 字字库仅需 **`4.9 ms`**，而 GFH 需要 **`42–44 ms`**。
- **索引更省内存（`~8.5 B/字` vs `16 B/字`）** — GFT 采用 8 字节块差分索引（每 32 字一个 16 B 块头），缓存在 RAM 时比 GFH 省约 47% 索引内存；开启 `direct_index = true` 时索引 RAM 为 **0 B**。
- **解码代码极小** — ESP32-S3（Xtensa）上 `esp_cf_gft.c` 仅 `4.9 KB` `.text`；ESP32-P4（RISC-V）含 PIE 汇编共 `6.8 KB`。
- **取舍说明** — GFT 为基于 `K` 项图块码本（默认 `K=512`）的近无损压缩（当字库唯一图块数 `<= K` 时为 100% 逐像素无损）。若必须严格无损，请选择 **GFH**。

技术细节见 [GFH、GFT 与 GFZ 格式与算法](./format.md)。

## 性能对比

下面的主机基准在相同字形上对比 **GFT**、**GFH** 与 **LVGL** 字体二进制。编译选项为 `-O2`，并关闭字形缓存。

**测试语料：** 9,620 个 CJK 表意文字和标点，使用 36 像素的 Noto Sans CJK 子集。

| 格式 | LVGL 大小 | GFH 大小 | GFT 大小 | GFH 解码 | GFT 解码 | GFT 对比 GFH |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1-bpp | 1,335 KB | 788 KB | **617 KB** | 4.12 µs/字形 | **1.29 µs/字形** | **体积 −22%，快 3.2×** |
| 2-bpp | 1,778 KB | 1,473 KB | **701 KB** | 5.38 µs/字形 | **1.23 µs/字形** | **体积 −52%，快 4.4×** |
| 4-bpp | 3,066 KB | 2,969 KB | **822 KB** | 7.06 µs/字形 | **1.99 µs/字形** | **体积 −72%，快 3.5×** |

*（此前主机 `-O2` 下 LVGL 解码速度为 2.71 / 9.14 / 9.90 µs/字形，对应 1 / 2 / 4-bpp。）*

### ESP32-S3 板端结果

测自 **ESP32-S3 @ 240 MHz**、**8 MB Octal PSRAM @ 80 MHz**、**16 MB Flash（DIO 80 MHz）**。每次均以 `36 px` 无缓存完整解码全部 9,620 个字形，所有结果 `bad=0`。

**Flash XIP（`prefer_ram=0`，`direct_index=1` — 零 RAM 索引）：**

| 格式 | GFH 打开 | GFT 打开 | GFH 完整解码 | GFT 完整解码 | GFH 解码 | GFT 解码 | GFH RAM | GFT RAM |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1-bpp | 43.7 ms | **4.9 ms** | 1,244.1 ms | **678.3 ms** | 129.32 µs/字形 | **70.50 µs/字形** | 18.0 KB | **22.2 KB** |
| 2-bpp | 45.9 ms | **4.9 ms** | 1,830.9 ms | **726.4 ms** | 190.32 µs/字形 | **75.51 µs/字形** | 16.9 KB | **22.2 KB** |
| 4-bpp | 41.5 ms | **4.9 ms** | 2,181.3 ms | **795.0 ms** | 226.74 µs/字形 | **82.63 µs/字形** | 16.6 KB | **30.6 KB** |

*（GFH 在 Flash XIP 上将 `direct_index=0` 时，RAM 增至 172.2–173.6 KB，解码速度小幅提升至 128.76 / 188.29 / 226.16 µs/字形。）*

**PSRAM 副本（`prefer_ram=1`）：**

| 格式 | GFH 打开 | GFT 打开 | GFH 完整解码 | GFT 完整解码 | GFH 解码 | GFT 解码 | GFH RAM | GFT RAM |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1-bpp | 112.2 ms | **59.6 ms** | 1,232.1 ms | **670.2 ms** | 128.08 µs/字形 | **69.66 µs/字形** | 992.8 KB | **661.2 KB** |
| 2-bpp | 176.3 ms | **67.5 ms** | 1,797.6 ms | **718.5 ms** | 186.86 µs/字形 | **74.68 µs/字形** | 1,712.7 KB | **743.1 KB** |
| 4-bpp | 313.4 ms | **80.1 ms** | 2,145.7 ms | **783.7 ms** | 223.04 µs/字形 | **81.46 µs/字形** | 3,252.4 KB | **882.6 KB** |

`prefer_ram=1` 时打开时间包含把字库复制到 PSRAM 的耗时；完整解码时间为无缓存解码全部 9,620 个字形的耗时。

**此前 LVGL 基线（`prefer_ram=1`，ESP32-S3 240 MHz / 80 MHz PSRAM）：** 打开 164.1 / 194.2 / 279.2 ms；解码 182.64 / 436.92 / 456.57 µs/字形（1 / 2 / 4-bpp）。在 4-bpp 下，**GFT 比 LVGL 快 5.6×、体积小 3.7×**。

### ESP32-C3 板端结果

测自 **ESP32-C3 @ 160 MHz**（最高主频）、**4 MB Flash（QIO 80 MHz，无 PSRAM）**，配置见 `examples/font_benchmark/sdkconfig.defaults.esp32c3`。每次均以 `36 px` 无缓存完整解码全部 9,620 个字形，所有结果 `bad=0`。启动时可用堆为 `314 KB`（`198 KB` + `113 KB` 两段内部 SRAM）。

**Flash XIP（`prefer_ram=0`，`direct_index=1` — 零 RAM 索引）：**

| 格式 | 文件大小 | GFH 打开 | GFT 打开 | GFH 完整解码 | GFT 完整解码 | GFH 解码 | GFT 解码 | GFH 查表+解码 | GFT 查表+解码 | GFH RAM | GFT RAM |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1-bpp | 787.6 / **616.5 KB** | 21.1 ms | **5.0 ms** | 1,427.6 ms | **454.7 ms** | 148.39 µs/字形 | **47.26 µs/字形** | 159.09 µs/字形 | **58.48 µs/字形** | 18.0 KB | **22.7 KB** |
| 2-bpp | 1,473.4 / **700.5 KB** | 20.7 ms | **4.9 ms** | 1,776.6 ms | **477.9 ms** | 184.67 µs/字形 | **49.67 µs/字形** | 195.96 µs/字形 | **61.05 µs/字形** | 16.9 KB | **22.7 KB** |
| 4-bpp | 2,969.4 / **822.4 KB** | 18.3 ms | **5.0 ms** | 1,883.1 ms | **502.9 ms** | 195.74 µs/字形 | **52.27 µs/字形** | 207.73 µs/字形 | **64.16 µs/字形** | 16.6 KB | **31.4 KB** |

**Flash XIP（`prefer_ram=0`，`direct_index=0` — RAM 缓存索引）：**

- **GFT** 可轻松放入内部 SRAM，并使随机码点 `查表+解码` 提速 **约 10%**：
  - 1-bpp：打开 `5.2 ms`，解码 **`46.09 µs/字形`**，查表+解码 **`52.67 µs/字形`**，RAM `105.4 KB`
  - 2-bpp：打开 `5.3 ms`，解码 **`48.43 µs/字形`**，查表+解码 **`55.19 µs/字形`**，RAM `105.4 KB`
  - 4-bpp：打开 `6.0 ms`，解码 **`50.87 µs/字形`**，查表+解码 **`57.63 µs/字形`**，RAM `114.1 KB`
- **GFH** 在此 314 KB 分片堆上开启 `direct_index=0` 会因 `154 KB` 索引 + `32 KB` 临时缓冲分配失败而无法绑定；ESP32-C3 上请配合 `direct_index=1` 使用。

三份 GFT 字库（`1 + 2 + 4-bpp` 共 **`2.14 MB`**）可同时放进 **4 MB Flash**，且解码速度比 GFH 快 **3.1×–3.7×**。

> **为什么上述表格中 ESP32-C3（160 MHz）比 ESP32-S3（240 MHz）更快？**
> 1. **非对齐访存代码生成（RISC-V vs Xtensa）：** ESP32-C3 硬件支持非对齐读写，GCC 会将 `gft_decode_glyph()` 中的 2/4 字节 `memcpy()` 图块拷贝与位缓冲填充内联为单条指令；而在严格对齐的 ESP32-S3（Xtensa）上，GCC 会生成外部 `callx8 memcpy` 调用（函数内共有 23 处 `memcpy` 重定位）。
> 2. **热点表内存位置：** S3 基准使用了 `psram_malloc`，把 GFT 的 8 KB Huffman LUT、8 KB 图块码本和 2 KB `pair_lut` 放在 80 MHz Octal PSRAM 中（与位流竞争 32 KB DCache）；而 C3 无 PSRAM，热点表全部位于零等待内部 SRAM。
> 3. **Flash XIP 模式：** C3 基准运行在 **QIO 80 MHz**（4 线），而 S3 基准运行在 **DIO 80 MHz**（2 线）。

**大字库 CJK 实测与 6 万字估算（30,289 字实测 @ `36 px`，Noto Sans CJK Regular）：**

| bpp | GFH 实测 | GFT 实测（`K=512`） | GFT / GFH | 6 万字估算（GFH / GFT） |
| --- | ---: | ---: | ---: | ---: |
| 1-bpp | 2.54 MB | **1.98 MB** | **0.777×（−22.3%）** | ~5.08 MB / **~3.97 MB** |
| 2-bpp | 4.79 MB | **2.23 MB** | **0.466×（−53.4%）** | ~9.59 MB / **~4.50 MB** |
| 4-bpp | 9.70 MB | **2.38 MB** | **0.245×（−75.5%）** | ~19.37 MB / **~4.79 MB** |

**可选 GFZ 基准：** 在同一 9,620 字 2-bpp 语料上，GFZ 主机测得 1,623 KB 和 3.89 µs/字形——比 GFH 和 GFT 都更大、更慢。

## 资源占用

下面的数据使用同一套 9,620 字、36 px 语料。RAM 是在字库保留于 Flash（`prefer_ram=0`）时，通过 `esp_compact_font_set_mem_src()` 前后 `heap_caps_get_free_size()` 差值测得。

### RAM

当 `direct_index=false`（默认）时，GFH/GFZ 会把 `16 B/字` 索引拷入 RAM（`9,620 × 16 = 153,920 B`），GFT 会把更紧凑的块差分索引拷入 RAM（`~8.5 B/字`，约 `81 KB`）。设置 `direct_index=true` 后直接从 Flash XIP / 内存映射查表，**索引 RAM 为 0 B**（XIP 上略慢）。若开启 `prefer_ram=true`，GFT 直接指向 RAM 副本，不再重复拷贝索引。

| 格式 | 常驻 RAM（`direct_index=false`） | 常驻 RAM（`direct_index=true`） | 说明 |
| --- | ---: | ---: | --- |
| **GFT 1/2-bpp** | ~99 KB | **~17.6–18.1 KB** *（Fast）* / **~11.6–12.1 KB** *（Balanced）* | A8 码本（`~5.5–8.2 KB`）+ LUT |
| **GFT 4-bpp** | ~108 KB | **~26.5 KB** *（Fast）* / **~20.5 KB** *（Balanced）* | A8 码本 + LUT + 图块对表 |
| **GFH 1-bpp** | 173.6 KB | **18.0 KB** | 12 位 Huffman 表（17.8 KB） |
| **GFH 2-bpp** | 172.6 KB | **16.9 KB** | 12 位 Huffman 表（16.7 KB） |
| **GFH 4-bpp** | 172.2 KB | **16.6 KB** | 12 位 Huffman 表（16.4 KB） |
| **GFZ 2-bpp** | ~195 KB | ~41 KB | zstd 工作区（41.1 KB，`ZSTD_DEC_LIT_CAP=4096`） |
| **LVGL `.bin`** | ~308 KB | — | 共享索引 + 每字 16 B 记录 |

> **GFT 内存与速度档位（`ESP_COMPACT_FONT_GFT_LUT_MODE`，无需重新生成字库）：**
> - **Fast** *（默认，12-bit LUT，`8 KB`）*：基准速度（主机 `0.16 µs/字形`；ESP32-P4 PIE 必需）。
> - **Balanced** *（10-bit LUT，`2 KB`，**省 6 KB**）*：约慢 `1.1×–1.4×`（主机 `0.17–0.22 µs/字形`，仍比 GFH 快 `4.0×–9.1×`）。
> - **Low RAM** *（8-bit LUT，`512 B`，**省 7.5 KB**，非 PIE）*：约慢 `1.9×–3.0×`（主机 `0.31–0.48 µs/字形`，仍比 GFH 快 `2.4×–3.1×`）。

`prefer_ram` 会在 `direct_index=true` 常驻 RAM 之外再复制一份字库文件。解码单个字形时调用方缓冲区最大为 `80 × 80 = 6,400` 字节。可选缓存每个槽 48 字节（默认 512 槽为 24,576 字节），外加每个已缓存字形的一份 A8 蒙版（`宽 × 高`）。

### 指令内存

使用 GCC 14.2.0 编译的目标文件 `.text` 大小：

| 模块 | ESP32-S3（Xtensa） | ESP32-C3（RISC-V） | ESP32-P4（RISC-V + PIE） |
| --- | ---: | ---: | ---: |
| `esp_cf_gft.c` + `esp_cf_gft_pie.S` | **4,888 B** | **5,574 B** | **5,460 + 1,360 B** |
| `esp_cf_gfh.c` + `gfh_dec.c` | 4,404 B | 3,886 B | 3,886 B |
| `esp_cf_lvgl.c` | — | 5,670 B | 5,670 B |
| `esp_cf_gfz.c` + `zstd_dec.c` | — | 16,504 B | 16,558 B |

`GFH` 始终链接；`GFT` 默认开启（`CONFIG_ESP_COMPACT_FONT_GFT`）；`LVGL` 与 `GFZ` 分别由 `CONFIG_ESP_COMPACT_FONT_LVGL` 和 `CONFIG_ESP_COMPACT_FONT_GFZ` 控制。

## 快速开始

基本流程很直接：打开渲染器，加载字库，选择像素尺寸，然后把 UTF-8 文本画到显示缓冲区上。

```c
#include <stdlib.h>
#include "esp_compact_font.h"

static void *my_malloc(size_t size, void *ctx)
{
    (void)ctx;
    return malloc(size);
}

static void my_free(void *ptr, void *ctx)
{
    (void)ctx;
    free(ptr);
}

void draw_text(uint16_t *framebuffer, int width, int height,
               const uint8_t *gfh_data, size_t gfh_size)
{
    esp_compact_font_cfg_t cfg = {0};
    esp_compact_font_handle_t font = NULL;

    cfg.alloc.malloc = my_malloc;
    cfg.alloc.free = my_free;

    if (esp_compact_font_open(&cfg, &font) != ESP_COMPACT_FONT_OK) {
        return;
    }

    if (esp_compact_font_set_mem_src(font, gfh_data, gfh_size)
        == ESP_COMPACT_FONT_OK) {
        esp_compact_font_surface_t dst = {
            .buffer = framebuffer,
            .stride = width * 2,
            .width = width,
            .height = height,
            .format = ESP_COMPACT_FONT_SURFACE_RGB565,
        };

        esp_compact_font_set_pixel(font, 24);

        esp_compact_font_draw_utf8(
            font, &dst, 16, 40, "Hello World",
            ESP_COMPACT_FONT_MAKE_COLOR_RGB565(0, 0, 0), NULL);
    }

    esp_compact_font_close(font);
}
```

把示例中的字库数据、帧缓冲和分配器换成应用自己提供的。该示例使用 RGB565 目标表面和 24 像素的绘制尺寸。

**注意：** 传给 `esp_compact_font_set_mem_src()` 的缓冲区在字库使用期间必须保持有效。

对于频繁绘制的文字，可以启用字形缓存以减少重复解码。更完整的配置见 [字体基准示例](./examples/font_benchmark)。

## 卡拉 OK 式文字高亮

ESP Compact Font 支持按水平方向逐步绘制字形，因此可以实现卡拉 OK 歌词、跟读高亮和同步文字动画，而无需为不同高亮状态各维护一份字库。

基本做法是先用普通颜色画完整字形，再随着播放进度用高亮色重画已唱到的部分。

```c
int advance = 0;

uint32_t normal = ESP_COMPACT_FONT_MAKE_COLOR_RGB565(0xB4, 0xAE, 0xA4);
uint32_t highlight = ESP_COMPACT_FONT_MAKE_COLOR_RGB565(0xC4, 0x3A, 0x2A);

/* 用普通颜色画完整字形。 */
esp_compact_font_draw(font, &dst, x, baseline, cp, normal, &advance);

/* sung_percent 范围为 0 到 100。 */
esp_compact_font_set_draw_range(font, 0, sung_percent);

esp_compact_font_draw(font, &dst, x, baseline, cp, highlight, NULL);
```

`esp_compact_font_set_draw_range()` 把水平绘制窗口设为字形位图宽度的百分比：`0` 是左缘，`100` 是右缘。

绘制范围是**一次性**的：下一次 `esp_compact_font_draw()` 调用会用掉它，然后清除。每次绘制局部字形都要重新设置范围。

- `esp_compact_font_draw()` 把已配置的范围应用到下一次字形绘制。
- `esp_compact_font_draw_utf8()` 把同一个范围应用到字符串中的每个码点。
- `esp_compact_font_draw_glyph()` 忽略绘制范围。

要让整行同步高亮，把播放进度映射到当前字形，并且只绘制新露出的部分。这样可以避免不必要地重画已经高亮的文字。

相关绘制方法见 [字体基准示例](./examples/font_benchmark)。

## 内存与缓存

ESP Compact Font 同时支持内存字库源和文件系统字库源。

- **内存源：** `esp_compact_font_set_mem_src()` 使用调用方提供的缓冲区。缓冲区在使用期间必须保持有效。
- **文件系统源：** `esp_compact_font_set_file_src()` 从带缓冲的文件句柄读取字库数据。GFT、GFH、GFZ 和 LVGL 源可以按字形读取，而不必把整份字库拷入内存。
- **索引缓存（`direct_index`）：** 默认（`direct_index = false`）会把字形索引缓存在 RAM 中以获得最快查表速度（GFT 约 `8.5 B/字`，GFH/GFZ 为 `16 B/字`）；设为 `true` 时直接从 Flash XIP / 内存映射查表（索引 RAM 为 **0 B**，XIP 上略慢）或按需从文件读取。
- **加载到 RAM：** `prefer_ram` 选项会在可能时请求把字库镜像拷贝到所配置分配器的内存中。这会多用 RAM，并可以减少绘制时的文件系统访问。当 `prefer_ram = true` 时，GFT 不会再重复拷贝索引。
- **字形缓存：** 可选的共享缓存保存已解码字形以便复用。可通过 `esp_compact_font_cache_stats()` 查询命中、未命中、解码/缩放耗时及占用情况。

### 典型流程

1. 准备应用所需的字库图集和字形数据。
2. 运行对应的生成工具以产出 GFT、GFH 或 GFZ 文件，或用 `lv_font_conv` 生成 LVGL `.bin`。
3. 把生成的文件编进固件，或存到文件系统上。
4. 用 `esp_compact_font_set_mem_src()` 或 `esp_compact_font_set_file_src()` 加载字库。

**应该选哪种格式？**

- **GFT（默认）：** 体积最小、解码最快、打开最快、RAM 最低——尤其适合 2/4-bpp CJK 字库。
- **GFH：** 当需要严格逐像素无损存储时使用。
- **GFZ：** 仅当明确需要按字形 Zstandard 封装、且能接受额外解码器占用时再考虑。

文件布局、编码细节和压缩算法见 [GFH、GFT 与 GFZ 格式与算法](./format.md)。

## 字库生成工具

在开发电脑上生成紧凑字库文件，然后把它们打包进 ESP-IDF 应用，或在运行时从文件系统加载。

| 工具 | 输出 | 说明 |
| --- | --- | --- |
| [`tools/mk_gft.py`](./tools/mk_gft.py) | GFT | 生成 1、2 或 4 bpp 图块码本字库（`4×4` 或 `2×4` 图块，RLE + 图块对 + Huffman）。**推荐默认。** |
| [`tools/mk_gfh.py`](./tools/mk_gfh.py) | GFH | 生成 1、2 或 4 bpp 无损 Huffman 编码字库。 |
| [`tools/mk_gfz.py`](./tools/mk_gfz.py) | GFZ | 生成按字形使用 Zstandard 压缩的 2 bpp 字库。 |
| [`lv_font_conv`](https://github.com/lvgl/lv_font_conv) | LVGL `.bin` | LVGL 官方转换器。本组件解码该文件，并不重新实现编码器。 |


## 示例与文档

| 资源 | 说明 |
| --- | --- |
| [字体基准](./examples/font_benchmark) | 在显示屏上对比字库大小和解码性能。 |
| [测试应用](./test_apps) | 覆盖 GFT、GFH、GFZ、LVGL、缓存、`direct_index`、绘制和文件系统加载的 Unity 测试。 |
| [GFH / GFT / GFZ 格式文档](./format.md) | 详细的格式布局、图块码本、Huffman 编码、XOR 编码和压缩算法。 |


## 许可证

Espressif Modified MIT。详情见 [LICENSE](./LICENSE)。

可选的 LVGL 二进制解码器保留 LVGL Kft 原有的 MIT 声明。可选的 Zstandard 解码器保留其 BSD-3-Clause 声明。

## 技术支持

技术支持请使用以下链接：

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题报告与功能请求：[GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
