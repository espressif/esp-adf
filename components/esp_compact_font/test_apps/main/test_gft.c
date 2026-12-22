/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_timer.h"
#include "esp_vfs.h"
#include "sdkconfig.h"
#include "test_helpers.h"

#if !CONFIG_ESP_COMPACT_FONT_GFT
#error "CONFIG_ESP_COMPACT_FONT_GFT must be enabled by default"
#endif  /* !CONFIG_ESP_COMPACT_FONT_GFT */

#define GFTFS_MOUNT   "/cfgft"
#define GFTFS_PATH    "/cfgft/ascii.gft"
#define GFTFS_MAX_FD  4

typedef struct {
    bool    used;
    size_t  pos;
} gftfs_fd_t;

static const uint8_t *s_gftfs_data;
static size_t s_gftfs_size;
static bool s_gftfs_mounted;
static gftfs_fd_t s_gftfs_fds[GFTFS_MAX_FD];

static bool gftfs_path_match(const char *path)
{
    return path && (strcmp(path, GFTFS_PATH) == 0 ||
                    strcmp(path, "ascii.gft") == 0 ||
                    strcmp(path, "/ascii.gft") == 0);
}

static int gftfs_open(const char *path, int flags, int mode)
{
    int fd;

    (void)flags;
    (void)mode;
    if (!gftfs_path_match(path) || s_gftfs_data == NULL) {
        errno = ENOENT;
        return -1;
    }
    for (fd = 0; fd < GFTFS_MAX_FD; ++fd) {
        if (!s_gftfs_fds[fd].used) {
            s_gftfs_fds[fd].used = true;
            s_gftfs_fds[fd].pos = 0;
            return fd;
        }
    }
    errno = EMFILE;
    return -1;
}

static ssize_t gftfs_read(int fd, void *dst, size_t size)
{
    size_t remain;
    size_t n;

    if (fd < 0 || fd >= GFTFS_MAX_FD || !s_gftfs_fds[fd].used || dst == NULL) {
        errno = EBADF;
        return -1;
    }
    if (s_gftfs_fds[fd].pos >= s_gftfs_size) {
        return 0;
    }
    remain = s_gftfs_size - s_gftfs_fds[fd].pos;
    n = size < remain ? size : remain;
    memcpy(dst, s_gftfs_data + s_gftfs_fds[fd].pos, n);
    s_gftfs_fds[fd].pos += n;
    return (ssize_t)n;
}

static ssize_t gftfs_write(int fd, const void *data, size_t size)
{
    (void)fd;
    (void)data;
    (void)size;
    errno = EROFS;
    return -1;
}

static off_t gftfs_lseek(int fd, off_t offset, int whence)
{
    size_t pos;

    if (fd < 0 || fd >= GFTFS_MAX_FD || !s_gftfs_fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    if (whence == SEEK_SET) {
        pos = (size_t)offset;
    } else if (whence == SEEK_CUR) {
        pos = s_gftfs_fds[fd].pos + (size_t)offset;
    } else if (whence == SEEK_END) {
        pos = s_gftfs_size + (size_t)offset;
    } else {
        errno = EINVAL;
        return -1;
    }
    if (pos > s_gftfs_size) {
        errno = EINVAL;
        return -1;
    }
    s_gftfs_fds[fd].pos = pos;
    return (off_t)pos;
}

static int gftfs_close(int fd)
{
    if (fd < 0 || fd >= GFTFS_MAX_FD || !s_gftfs_fds[fd].used) {
        errno = EBADF;
        return -1;
    }
    s_gftfs_fds[fd].used = false;
    s_gftfs_fds[fd].pos = 0;
    return 0;
}

static void gftfs_fill_stat(struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0444;
    st->st_size = (off_t)s_gftfs_size;
    st->st_nlink = 1;
}

static int gftfs_fstat(int fd, struct stat *st)
{
    if (fd < 0 || fd >= GFTFS_MAX_FD || !s_gftfs_fds[fd].used || st == NULL) {
        errno = EBADF;
        return -1;
    }
    gftfs_fill_stat(st);
    return 0;
}

static int gftfs_stat(const char *path, struct stat *st)
{
    if (st == NULL || !gftfs_path_match(path) || s_gftfs_data == NULL) {
        errno = ENOENT;
        return -1;
    }
    gftfs_fill_stat(st);
    return 0;
}

static esp_err_t gftfs_mount(const uint8_t *data, size_t size)
{
    static const esp_vfs_t vfs = {
        .flags = ESP_VFS_FLAG_DEFAULT,
        .open = gftfs_open,
        .read = gftfs_read,
        .write = gftfs_write,
        .lseek = gftfs_lseek,
        .close = gftfs_close,
        .fstat = gftfs_fstat,
        .stat = gftfs_stat,
    };

    if (data == NULL || size == 0 || s_gftfs_mounted) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(s_gftfs_fds, 0, sizeof(s_gftfs_fds));
    s_gftfs_data = data;
    s_gftfs_size = size;
    if (esp_vfs_register(GFTFS_MOUNT, &vfs, NULL) != ESP_OK) {
        s_gftfs_data = NULL;
        s_gftfs_size = 0;
        return ESP_FAIL;
    }
    s_gftfs_mounted = true;
    return ESP_OK;
}

static void gftfs_unmount(void)
{
    if (!s_gftfs_mounted) {
        return;
    }
    (void)esp_vfs_unregister(GFTFS_MOUNT);
    memset(s_gftfs_fds, 0, sizeof(s_gftfs_fds));
    s_gftfs_data = NULL;
    s_gftfs_size = 0;
    s_gftfs_mounted = false;
}

TEST_CASE("gft matches gfh 100 percent on shared ascii atlas", "[esp_compact_font]")
{
    esp_compact_font_handle_t gfh = test_open_mem_src(test_font_mem(), test_font_len());
    esp_compact_font_handle_t gft = test_open_mem_src(test_gft_mem(), test_gft_len());
    static uint8_t a[ESP_COMPACT_FONT_GLYPH_MAX];
    static uint8_t b[ESP_COMPACT_FONT_GLYPH_MAX];
    esp_compact_font_metrics_t ma;
    esp_compact_font_metrics_t mb;
    uint32_t count;
    uint32_t i;

    TEST_ASSERT_EQUAL_STRING("gfh", esp_compact_font_name(gfh));
    TEST_ASSERT_EQUAL_STRING("gft", esp_compact_font_name(gft));
    count = esp_compact_font_glyph_count(gfh);
    TEST_ASSERT_EQUAL(count, esp_compact_font_glyph_count(gft));
    TEST_ASSERT_EQUAL(esp_compact_font_get_base_pixel(gfh), esp_compact_font_get_base_pixel(gft));

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_metrics(gfh, &ma));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_metrics(gft, &mb));
    TEST_ASSERT_EQUAL(ma.ascent, mb.ascent);
    TEST_ASSERT_EQUAL(ma.descent, mb.descent);

    for (i = 0; i < count; ++i) {
        uint32_t cp_h = 0;
        uint32_t cp_t = 0;
        esp_compact_font_glyph_t ga;
        esp_compact_font_glyph_t gb;
        size_t need;

        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_codepoint(gfh, i, &cp_h));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_codepoint(gft, i, &cp_t));
        TEST_ASSERT_EQUAL_UINT32(cp_h, cp_t);

        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(gfh, cp_h, a, sizeof(a), &ga));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(gft, cp_t, b, sizeof(b), &gb));
        TEST_ASSERT_EQUAL(ga.w, gb.w);
        TEST_ASSERT_EQUAL(ga.h, gb.h);
        TEST_ASSERT_EQUAL(ga.left, gb.left);
        TEST_ASSERT_EQUAL(ga.top, gb.top);
        TEST_ASSERT_EQUAL(ga.advance, gb.advance);
        need = (size_t)ga.w * (size_t)ga.h;
        if (need == 0) {
            TEST_ASSERT_NULL(ga.alpha);
            TEST_ASSERT_NULL(gb.alpha);
        } else {
            TEST_ASSERT_EQUAL_UINT8_ARRAY(a, b, need);
        }

        /* Also verify decode_at matches decode */
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode_at(gft, i, b, sizeof(b), &gb));
        if (need > 0) {
            TEST_ASSERT_EQUAL_UINT8_ARRAY(a, b, need);
        }
    }

    /* Missing codepoint returns NOT_FOUND */
    {
        bool existed = true;
        esp_compact_font_glyph_t gb;
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_exists(gft, 0x4E00, &existed));
        TEST_ASSERT_FALSE(existed);
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_ERR_NOT_FOUND,
                          esp_compact_font_decode(gft, 0x4E00, b, sizeof(b), &gb));
    }

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gfh));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gft));
}

static void gft_compare_file_vs_mem(bool prefer_ram)
{
    esp_compact_font_handle_t mem_font;
    esp_compact_font_handle_t file_font;
    static uint8_t mem_dst[ESP_COMPACT_FONT_GLYPH_MAX];
    static uint8_t file_dst[ESP_COMPACT_FONT_GLYPH_MAX];
    uint32_t count;
    uint32_t i;

    /* First open() keeps the VFS fd-table mutex, about 100 bytes. */
    test_heap_tolerance(128);
    TEST_ASSERT_EQUAL(ESP_OK, gftfs_mount(test_gft_mem(), test_gft_len()));

    mem_font = test_open_font(prefer_ram);
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                      esp_compact_font_set_mem_src(mem_font, test_gft_mem(), test_gft_len()));

    file_font = test_open_font(prefer_ram);
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                      esp_compact_font_set_file_src(file_font, GFTFS_PATH));

    TEST_ASSERT_EQUAL_STRING("gft", esp_compact_font_name(file_font));
    count = esp_compact_font_glyph_count(mem_font);
    TEST_ASSERT_EQUAL(count, esp_compact_font_glyph_count(file_font));

    for (i = 0; i < count; ++i) {
        uint32_t cp = 0;
        esp_compact_font_glyph_t mg;
        esp_compact_font_glyph_t fg;
        size_t need;

        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_codepoint(mem_font, i, &cp));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(mem_font, cp, mem_dst, sizeof(mem_dst), &mg));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(file_font, cp, file_dst, sizeof(file_dst), &fg));
        TEST_ASSERT_EQUAL(mg.w, fg.w);
        TEST_ASSERT_EQUAL(mg.h, fg.h);
        TEST_ASSERT_EQUAL(mg.left, fg.left);
        TEST_ASSERT_EQUAL(mg.top, fg.top);
        TEST_ASSERT_EQUAL(mg.advance, fg.advance);
        need = (size_t)mg.w * (size_t)mg.h;
        if (need > 0) {
            TEST_ASSERT_EQUAL_UINT8_ARRAY(mem_dst, file_dst, need);
        }
    }

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(mem_font));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(file_font));
    gftfs_unmount();
}

TEST_CASE("gft set_file_src via vfs matches set_mem_src", "[esp_compact_font]")
{
    gft_compare_file_vs_mem(false);
}

TEST_CASE("gft set_file_src prefer_ram via vfs matches set_mem_src", "[esp_compact_font]")
{
    gft_compare_file_vs_mem(true);
}

TEST_CASE("gft cache stats and draw_rgb565_rect", "[esp_compact_font]")
{
    esp_compact_font_cache_cfg_t cfg;
    esp_compact_font_cache_handle_t cache = NULL;
    esp_compact_font_handle_t gft = test_open_mem_src(test_gft_mem(), test_gft_len());
    static uint16_t fb[48 * 48];
    esp_compact_font_glyph_t g;
    uint32_t hits = 0;
    uint32_t misses = 0;
    uint64_t decode_us = 0;
    uint64_t scale_us = 0;
    int slots = 0;
    int resident = 0;
    int adv = 0;
    int ink = 0;
    int i;

    memset(&cfg, 0, sizeof(cfg));
    test_alloc_fill(&cfg.alloc);
    cfg.slots = 32;
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_cache_create(&cfg, &cache));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_cache_bind(gft, cache));

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_get(gft, 'A', &g));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_get(gft, 'A', &g));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_set_pixel(gft, 24));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_get(gft, 'A', &g));

    esp_compact_font_cache_stats(cache, &hits, &misses, &decode_us, &scale_us, &slots, &resident);
    TEST_ASSERT_EQUAL_UINT32(1, hits);
    TEST_ASSERT_EQUAL_UINT32(2, misses);
    TEST_ASSERT_EQUAL(32, slots);
    TEST_ASSERT_EQUAL(2, resident);

    /* Verify draw_rgb565_rect validates args and clips cleanly */
    memset(fb, 0xFF, sizeof(fb));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_ERR_INVALID_ARG,
                      esp_compact_font_draw_rgb565_rect(NULL, fb, 48, 0, 0, 48, 48, 0, 30, 'A', 0, &adv));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_ERR_INVALID_ARG,
                      esp_compact_font_draw_rgb565_rect(gft, fb, 48, 20, 0, 10, 48, 0, 30, 'A', 0, &adv));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                      esp_compact_font_draw_rgb565_rect(gft, fb, 48, 8, 8, 24, 32, 6, 26, 'A', 0x0000, &adv));
    TEST_ASSERT_TRUE(adv > 0);
    for (i = 0; i < 48 * 48; ++i) {
        int x = i % 48;
        int y = i / 48;
        if (fb[i] != 0xFFFF) {
            TEST_ASSERT_TRUE(x >= 8 && x < 24 && y >= 8 && y < 32);
            ink++;
        }
    }
    TEST_ASSERT_TRUE(ink > 0);

    esp_compact_font_cache_stats(NULL, &hits, &misses, &decode_us, &scale_us, &slots, &resident);
    TEST_ASSERT_EQUAL_UINT32(0, hits);
    TEST_ASSERT_EQUAL_UINT32(0, misses);

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_cache_bind(gft, NULL));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_cache_destroy(cache));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gft));
}

TEST_CASE("direct_index matches cached index on gfh and gft", "[esp_compact_font]")
{
    esp_compact_font_cfg_t cfg;
    esp_compact_font_handle_t cached = test_open_mem_font();
    esp_compact_font_handle_t direct = NULL;
    esp_compact_font_handle_t gft_cached = test_open_mem_src(test_gft_mem(), test_gft_len());
    esp_compact_font_handle_t gft_direct = NULL;
    static uint8_t a[ESP_COMPACT_FONT_GLYPH_MAX];
    static uint8_t b[ESP_COMPACT_FONT_GLYPH_MAX];
    uint32_t count;
    uint32_t i;

    memset(&cfg, 0, sizeof(cfg));
    test_alloc_fill(&cfg.alloc);
    cfg.direct_index = true;
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_open(&cfg, &direct));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                      esp_compact_font_set_mem_src(direct, test_font_mem(), test_font_len()));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_open(&cfg, &gft_direct));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                      esp_compact_font_set_mem_src(gft_direct, test_gft_mem(), test_gft_len()));

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_ERR_INVALID_ARG, esp_compact_font_set_direct_index(NULL, true));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_set_direct_index(direct, true));

    count = esp_compact_font_glyph_count(cached);
    TEST_ASSERT_EQUAL(count, esp_compact_font_glyph_count(direct));
    TEST_ASSERT_EQUAL(count, esp_compact_font_glyph_count(gft_cached));
    TEST_ASSERT_EQUAL(count, esp_compact_font_glyph_count(gft_direct));
    for (i = 0; i < count; ++i) {
        uint32_t cp = 0;
        esp_compact_font_glyph_t ga;
        esp_compact_font_glyph_t gb;
        size_t need;

        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_codepoint(cached, i, &cp));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(cached, cp, a, sizeof(a), &ga));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(direct, cp, b, sizeof(b), &gb));
        TEST_ASSERT_EQUAL(ga.w, gb.w);
        TEST_ASSERT_EQUAL(ga.h, gb.h);
        TEST_ASSERT_EQUAL(ga.advance, gb.advance);
        need = (size_t)ga.w * (size_t)ga.h;
        if (need > 0) {
            TEST_ASSERT_EQUAL_UINT8_ARRAY(a, b, need);
        }

        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(gft_cached, cp, a, sizeof(a), &ga));
        TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                          esp_compact_font_decode(gft_direct, cp, b, sizeof(b), &gb));
        TEST_ASSERT_EQUAL(ga.w, gb.w);
        TEST_ASSERT_EQUAL(ga.h, gb.h);
        TEST_ASSERT_EQUAL(ga.advance, gb.advance);
        need = (size_t)ga.w * (size_t)ga.h;
        if (need > 0) {
            TEST_ASSERT_EQUAL_UINT8_ARRAY(a, b, need);
        }
    }

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(cached));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(direct));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gft_cached));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gft_direct));
}

TEST_CASE("gft vs gfh decode performance measure", "[esp_compact_font]")
{
    enum { ROUNDS = 20 };
    static uint8_t dst[ESP_COMPACT_FONT_GLYPH_MAX];
    esp_compact_font_handle_t gfh = NULL;
    esp_compact_font_handle_t gft = NULL;
    int64_t t0;
    int64_t gfh_open_us;
    int64_t gft_open_us;
    int64_t gfh_dec_us;
    int64_t gft_dec_us;
    uint32_t gfh_n;
    uint32_t gft_n;
    uint32_t i;
    int r;

    t0 = esp_timer_get_time();
    gfh = test_open_mem_src(test_font_mem(), test_font_len());
    gfh_open_us = esp_timer_get_time() - t0;

    t0 = esp_timer_get_time();
    gft = test_open_mem_src(test_gft_mem(), test_gft_len());
    gft_open_us = esp_timer_get_time() - t0;

    gfh_n = esp_compact_font_glyph_count(gfh);
    gft_n = esp_compact_font_glyph_count(gft);
    TEST_ASSERT_EQUAL(gfh_n, gft_n);

    t0 = esp_timer_get_time();
    for (r = 0; r < ROUNDS; ++r) {
        for (i = 0; i < gfh_n; ++i) {
            TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                              esp_compact_font_decode_at(gfh, i, dst, sizeof(dst), NULL));
        }
    }
    gfh_dec_us = esp_timer_get_time() - t0;

    t0 = esp_timer_get_time();
    for (r = 0; r < ROUNDS; ++r) {
        for (i = 0; i < gft_n; ++i) {
            TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK,
                              esp_compact_font_decode_at(gft, i, dst, sizeof(dst), NULL));
        }
    }
    gft_dec_us = esp_timer_get_time() - t0;

    TEST_ASSERT_TRUE(gfh_dec_us > 0);
    TEST_ASSERT_TRUE(gft_dec_us > 0);

    {
        uint32_t total = gfh_n * ROUNDS;
        printf("PERF codec=gfh bytes=%u open_us=%lld total_us=%lld us_glyph=%lld.%02lld\n",
               (unsigned)test_font_len(), (long long)gfh_open_us, (long long)gfh_dec_us,
               (long long)(gfh_dec_us / total),
               (long long)(((gfh_dec_us % total) * 100) / total));
        printf("PERF codec=gft bytes=%u open_us=%lld total_us=%lld us_glyph=%lld.%02lld\n",
               (unsigned)test_gft_len(), (long long)gft_open_us, (long long)gft_dec_us,
               (long long)(gft_dec_us / total),
               (long long)(((gft_dec_us % total) * 100) / total));
    }

    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gfh));
    TEST_ASSERT_EQUAL(ESP_COMPACT_FONT_OK, esp_compact_font_close(gft));
}
