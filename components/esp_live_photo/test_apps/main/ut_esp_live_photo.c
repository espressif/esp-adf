/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_err.h"
#include "esp_live_photo_extractor.h"
#include "esp_live_photo_muxer.h"
#include "esp_mjpeg_extractor.h"
#include "esp_mp4_extractor.h"
#include "esp_vfs.h"
#include "mp4_muxer.h"
#include "unity.h"

#define LIVE_PHOTO_FRAME_NUM        10
#define LIVE_PHOTO_JPEG_LEN         46
#define LIVE_PHOTO_COVER_IDX        3
#define LIVE_PHOTO_RAM_SIZE         (64 * 1024)
#define LIVE_PHOTO_COVER_RESERVE    (8 * 1024)
#define LIVE_PHOTO_LARGE_RESERVE    (32 * 1024)
#define LIVE_PHOTO_MAX_WRITE_CALLS  (16)
#define LIVE_PHOTO_PATH             "/lp/live.lp"

typedef struct {
    uint8_t  *data;
    size_t    cap;
    size_t    size;
    size_t    pos;
    uint32_t  write_calls;
    bool      fail_after_seek0;
    bool      fail_write;
} ram_file_t;

static uint8_t s_ram_data[LIVE_PHOTO_RAM_SIZE];
static ram_file_t s_ram;
static esp_vfs_t s_vfs;
static uint8_t s_frames[LIVE_PHOTO_FRAME_NUM][LIVE_PHOTO_JPEG_LEN];
static uint32_t s_crc[LIVE_PHOTO_FRAME_NUM];
static uint32_t s_pts[LIVE_PHOTO_FRAME_NUM];

static uint32_t frame_crc(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFF;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static int ram_open(const char *path, int flags, int mode)
{
    (void)path;
    (void)mode;
    if (s_ram.data == NULL) {
        return -1;
    }
    if (flags & O_TRUNC) {
        s_ram.size = 0;
    }
    s_ram.pos = 0;
    return 0;
}

static int ram_close(int fd)
{
    (void)fd;
    return 0;
}

static ssize_t ram_write(int fd, const void *data, size_t size)
{
    (void)fd;
    if (s_ram.fail_write || s_ram.pos + size > s_ram.cap) {
        return -1;
    }
    memcpy(s_ram.data + s_ram.pos, data, size);
    s_ram.pos += size;
    if (s_ram.pos > s_ram.size) {
        s_ram.size = s_ram.pos;
    }
    s_ram.write_calls++;
    return (ssize_t)size;
}

static ssize_t ram_read(int fd, void *dst, size_t size)
{
    (void)fd;
    if (s_ram.pos >= s_ram.size) {
        return 0;
    }
    if (s_ram.pos + size > s_ram.size) {
        size = s_ram.size - s_ram.pos;
    }
    memcpy(dst, s_ram.data + s_ram.pos, size);
    s_ram.pos += size;
    return (ssize_t)size;
}

static off_t ram_lseek(int fd, off_t offset, int whence)
{
    off_t next = 0;
    (void)fd;
    if (whence == SEEK_SET) {
        next = offset;
    } else if (whence == SEEK_CUR) {
        next = (off_t)s_ram.pos + offset;
    } else if (whence == SEEK_END) {
        next = (off_t)s_ram.size + offset;
    } else {
        return -1;
    }
    if (next < 0 || (size_t)next > s_ram.cap) {
        return -1;
    }
    s_ram.pos = (size_t)next;
    if (s_ram.fail_after_seek0 && whence == SEEK_SET && offset == 0) {
        s_ram.fail_write = true;
    }
    return next;
}

static int ram_fstat(int fd, struct stat *st)
{
    (void)fd;
    if (st == NULL) {
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG | 0644;
    st->st_size = (off_t)s_ram.size;
    return 0;
}

static void ram_mount(void)
{
    memset(s_ram_data, 0, sizeof(s_ram_data));
    memset(&s_ram, 0, sizeof(s_ram));
    s_ram.data = s_ram_data;
    s_ram.cap = sizeof(s_ram_data);
    (void)esp_vfs_unregister("/lp");
    memset(&s_vfs, 0, sizeof(s_vfs));
    s_vfs.flags = ESP_VFS_FLAG_DEFAULT;
    s_vfs.open = ram_open;
    s_vfs.close = ram_close;
    s_vfs.write = ram_write;
    s_vfs.read = ram_read;
    s_vfs.lseek = ram_lseek;
    s_vfs.fstat = ram_fstat;
    TEST_ASSERT_EQUAL(ESP_OK, esp_vfs_register("/lp", &s_vfs, NULL));
}

static void ram_unmount(void)
{
    (void)esp_vfs_unregister("/lp");
    s_ram.data = NULL;
}

static int live_photo_url(char *file_path, int len, int slice_idx)
{
    (void)slice_idx;
    if (file_path == NULL || len <= 1) {
        return -1;
    }
    strncpy(file_path, LIVE_PHOTO_PATH, len - 1);
    file_path[len - 1] = '\0';
    return 0;
}

static esp_muxer_handle_t open_muxer_with_reserve(uint32_t reserve_cover_size)
{
    esp_live_photo_muxer_config_t cfg = {0};
    esp_muxer_config_t *base = &cfg.mp4_config.base_config;
    base->muxer_type = ESP_MUXER_TYPE_LIVE_PHOTO;
    base->url_pattern = live_photo_url;
    base->slice_duration = ESP_MUXER_MAX_SLICE_DURATION;
    base->ram_cache_size = 4 * 1024;
    base->no_packet_overwrite = true;
    cfg.mp4_config.display_in_order = true;
    cfg.reserve_cover_size = reserve_cover_size;
    return esp_muxer_open(base, sizeof(cfg));
}

static esp_muxer_handle_t open_muxer(void)
{
    return open_muxer_with_reserve(LIVE_PHOTO_COVER_RESERVE);
}

static void build_fake_jpeg(uint8_t *dst, uint8_t id)
{
    /* Include a 16x16 baseline frame header so MJPEG can probe the same frames. */
    static const uint8_t header[] = {
        0xFF, 0xD8, 0xFF, 0xC0, 0, 11, 8, 0, 16, 0, 16, 1, 1, 0x11, 0,
        0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0,
    };
    memcpy(dst, header, sizeof(header));
    for (size_t i = sizeof(header); i < LIVE_PHOTO_JPEG_LEN - 2; i++) {
        dst[i] = (uint8_t)(0x20 + id + i);
    }
    dst[LIVE_PHOTO_JPEG_LEN - 2] = 0xFF;
    dst[LIVE_PHOTO_JPEG_LEN - 1] = 0xD9;
}

static void prepare_frames(void)
{
    for (int i = 0; i < LIVE_PHOTO_FRAME_NUM; i++) {
        build_fake_jpeg(s_frames[i], (uint8_t)i);
        s_crc[i] = frame_crc(s_frames[i], LIVE_PHOTO_JPEG_LEN);
        s_pts[i] = (uint32_t)i * 100;
    }
}

/*
 * esp_muxer writes one stts delta for every sample (mp4_muxer_write_mdhd / mp4_muxer_write_stts).
 * timescale = sample_count * 1000000 / (last_pts - first_pts)
 * sample_delta = span * timescale / 1000 / sample_count
 * The extractor returns sample i as i * sample_delta * 1000 / timescale.
 * A span of 0 (one packet at pts 0) makes MP4 close fail before the missing-cover check.
 */
static uint32_t mp4_sample_pts(uint32_t sample_idx, uint32_t sample_num, uint32_t span_ms)
{
    uint64_t timescale;
    uint64_t delta;

    if (span_ms == 0 || sample_num == 0) {
        return 0;
    }
    timescale = (uint64_t)sample_num * 1000000 / span_ms;
    delta = timescale * span_ms / 1000 / sample_num;
    if (timescale == 0) {
        return 0;
    }
    return (uint32_t)((uint64_t)sample_idx * delta * 1000 / timescale);
}

static int ext_read(void *buffer, uint32_t size, void *ctx)
{
    ram_file_t *file = (ram_file_t *)ctx;
    if (file->pos >= file->size) {
        return 0;
    }
    if (file->pos + size > file->size) {
        size = (uint32_t)(file->size - file->pos);
    }
    memcpy(buffer, file->data + file->pos, size);
    file->pos += size;
    return (int)size;
}

static int ext_seek(uint32_t position, void *ctx)
{
    ram_file_t *file = (ram_file_t *)ctx;
    if (position > file->size) {
        return -1;
    }
    file->pos = position;
    return 0;
}

static uint32_t ext_size(void *ctx)
{
    return (uint32_t)((ram_file_t *)ctx)->size;
}

static void register_muxers(void)
{
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, mp4_muxer_register());
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_live_photo_muxer_register());
}

static void unregister_muxers(void)
{
    esp_live_photo_muxer_unregister();
    esp_muxer_unreg(ESP_MUXER_TYPE_MP4);
}

TEST_CASE("reject bad muxer and extractor arguments", "[esp_live_photo]")
{
    uint8_t jpeg[LIVE_PHOTO_JPEG_LEN];
    uint8_t bad[4] = {1, 2, 3, 4};
    esp_live_photo_muxer_cover_info_t cover = {0};
    esp_live_photo_exif_info_t exif = {
        .make = "espressif",
        .model = "ut",
        .orientation = 1,
    };
    esp_muxer_video_stream_info_t video = {
        .codec = ESP_MUXER_VDEC_MJPEG,
        .width = 16,
        .height = 16,
        .fps = 10,
        .min_packet_duration = 100,
    };
    int stream = -1;
    esp_muxer_handle_t muxer = NULL;

    ram_mount();
    register_muxers();
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_INV_ARG, esp_live_photo_extractor_read_cover_frame(NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_cover_jpeg(NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_exif_info(NULL, NULL));

    muxer = open_muxer();
    TEST_ASSERT_NOT_NULL(muxer);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_cover_jpeg(muxer, NULL));
    cover.jpeg = NULL;
    cover.jpeg_len = 0;
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_cover_jpeg(muxer, &cover));
    cover.jpeg = bad;
    cover.jpeg_len = sizeof(bad);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_cover_jpeg(muxer, &cover));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_INVALID_ARG, esp_live_photo_muxer_set_exif_info(muxer, NULL));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_live_photo_muxer_set_exif_info(muxer, &exif));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_stream(muxer, &video, &stream));

    build_fake_jpeg(jpeg, 0);
    esp_muxer_video_packet_t packet = {
        .data = jpeg,
        .len = LIVE_PHOTO_JPEG_LEN,
        .pts = 0,
        .dts = 0,
        .key_frame = true,
    };
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_packet(muxer, stream, &packet));
    // One packet at pts 0 has MP4 duration 0, so close never reaches the missing-cover check
    packet.pts = 100;
    packet.dts = 100;
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_packet(muxer, stream, &packet));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_WRONG_STATE, esp_muxer_close(muxer));

    unregister_muxers();
    ram_unmount();
}

static void check_auto_type(esp_extractor_config_t cfg, esp_extractor_type_t expected)
{
    esp_extractor_handle_t extractor = NULL;
    esp_extractor_type_t detected = ESP_EXTRACTOR_TYPE_NONE;
    cfg.type = ESP_EXTRACTOR_TYPE_NONE;
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_open(&cfg, &extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_parse_stream(extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_get_extractor_type(extractor, &detected));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_close(extractor));
    TEST_ASSERT_EQUAL(expected, detected);
}

TEST_CASE("extracted cover and video frames match checksum and pts", "[esp_live_photo]")
{
    esp_muxer_video_stream_info_t video = {
        .codec = ESP_MUXER_VDEC_MJPEG,
        .width = 16,
        .height = 16,
        .fps = 10,
        .min_packet_duration = 100,
    };
    esp_extractor_config_t extract_cfg = {
        .type = ESP_EXTRACTOR_TYPE_LIVE_PHOTO,
        .extract_mask = ESP_EXTRACT_MASK_VIDEO,
        .in_read_cb = ext_read,
        .in_seek_cb = ext_seek,
        .in_size_cb = ext_size,
        .in_ctx = &s_ram,
        .out_pool_size = 32 * 1024,
    };
    esp_muxer_handle_t muxer = NULL;
    esp_extractor_handle_t extractor = NULL;
    esp_extractor_frame_info_t frame = {0};
    int stream = -1;
    int got = 0;
    uint32_t body_len = LIVE_PHOTO_JPEG_LEN - 2;

    prepare_frames();
    ram_mount();
    register_muxers();
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mp4_extractor_register());
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_register());

    muxer = open_muxer();
    TEST_ASSERT_NOT_NULL(muxer);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_stream(muxer, &video, &stream));
    for (int i = 0; i < LIVE_PHOTO_FRAME_NUM; i++) {
        esp_muxer_video_packet_t packet = {
            .data = s_frames[i],
            .len = LIVE_PHOTO_JPEG_LEN,
            .pts = s_pts[i],
            .dts = s_pts[i],
            .key_frame = true,
        };
        TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_packet(muxer, stream, &packet));
    }
    esp_live_photo_muxer_cover_info_t cover = {
        .jpeg = s_frames[LIVE_PHOTO_COVER_IDX],
        .jpeg_len = LIVE_PHOTO_JPEG_LEN,
        .jpeg_pts = s_pts[LIVE_PHOTO_COVER_IDX],
    };
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_live_photo_muxer_set_cover_jpeg(muxer, &cover));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_close(muxer));
    TEST_ASSERT_GREATER_THAN(0, s_ram.size);

    /* A Motion Photo and MJPEG both start with JPEG SOI. Verify automatic selection
       with both extractors installed, then exercise the explicit type below. */
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mjpeg_extractor_register());
    s_ram.pos = 0;
    check_auto_type(extract_cfg, ESP_EXTRACTOR_TYPE_LIVE_PHOTO);
    ram_file_t mjpeg = {.data = (uint8_t *)s_frames, .size = sizeof(s_frames)};
    extract_cfg.in_ctx = &mjpeg;
    check_auto_type(extract_cfg, ESP_EXTRACTOR_TYPE_MJPEG);
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mjpeg_extractor_unregister());

    extract_cfg.in_ctx = &s_ram;
    s_ram.pos = 0;
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_open(&extract_cfg, &extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_parse_stream(extractor));
    memset(&frame, 0, sizeof(frame));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_read_cover_frame(extractor, &frame));
    // Stored cover is one JPEG, file offset 0 through EOI. Its CRC is the extracted buffer CRC.
    // Mux rewrite inserts EXIF and XMP, so this CRC is not the source frame CRC. The source image body is the tail.
    TEST_ASSERT_TRUE(frame.frame_size > body_len);
    TEST_ASSERT_TRUE(frame.frame_size <= s_ram.size);
    TEST_ASSERT_EQUAL_UINT8(0xFF, frame.frame_buffer[0]);
    TEST_ASSERT_EQUAL_UINT8(0xD8, frame.frame_buffer[1]);
    TEST_ASSERT_EQUAL_UINT8(0xFF, frame.frame_buffer[frame.frame_size - 2]);
    TEST_ASSERT_EQUAL_UINT8(0xD9, frame.frame_buffer[frame.frame_size - 1]);
    TEST_ASSERT_EQUAL_UINT32(frame_crc(s_ram.data, frame.frame_size), frame_crc(frame.frame_buffer, frame.frame_size));
    const uint8_t *cover_body = frame.frame_buffer + frame.frame_size - body_len;
    TEST_ASSERT_EQUAL_MEMORY(s_frames[LIVE_PHOTO_COVER_IDX] + 2, cover_body, body_len);
    TEST_ASSERT_EQUAL_UINT32(frame_crc(s_frames[LIVE_PHOTO_COVER_IDX] + 2, body_len), frame_crc(cover_body, body_len));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_release_frame(extractor, &frame));

    uint32_t span_ms = s_pts[LIVE_PHOTO_FRAME_NUM - 1] - s_pts[0];
    while (esp_extractor_read_frame(extractor, &frame) == ESP_EXTRACTOR_ERR_OK) {
        if (frame.frame_size > 0 && frame.stream_type == ESP_EXTRACTOR_STREAM_TYPE_VIDEO) {
            TEST_ASSERT_LESS_THAN_INT(LIVE_PHOTO_FRAME_NUM, got);
            TEST_ASSERT_EQUAL_UINT32(mp4_sample_pts((uint32_t)got, LIVE_PHOTO_FRAME_NUM, span_ms), frame.pts);
            TEST_ASSERT_EQUAL_UINT32(LIVE_PHOTO_JPEG_LEN, frame.frame_size);
            TEST_ASSERT_EQUAL_UINT32(s_crc[got], frame_crc(frame.frame_buffer, frame.frame_size));
            TEST_ASSERT_EQUAL_MEMORY(s_frames[got], frame.frame_buffer, LIVE_PHOTO_JPEG_LEN);
            got++;
        }
        TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_release_frame(extractor, &frame));
    }
    TEST_ASSERT_EQUAL_INT(LIVE_PHOTO_FRAME_NUM, got);

    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_close(extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_unregister());
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mp4_extractor_unregister());
    unregister_muxers();
    ram_unmount();
}

TEST_CASE("default writer batches reserved gap and MP4 writes", "[esp_live_photo]")
{
    esp_muxer_video_stream_info_t video = {
        .codec = ESP_MUXER_VDEC_MJPEG,
        .width = 16,
        .height = 16,
        .fps = 10,
        .min_packet_duration = 100,
    };
    esp_extractor_config_t extract_cfg = {
        .type = ESP_EXTRACTOR_TYPE_LIVE_PHOTO,
        .extract_mask = ESP_EXTRACT_MASK_VIDEO,
        .in_read_cb = ext_read,
        .in_seek_cb = ext_seek,
        .in_size_cb = ext_size,
        .in_ctx = &s_ram,
        .out_pool_size = 32 * 1024,
    };
    esp_muxer_handle_t muxer = NULL;
    esp_extractor_handle_t extractor = NULL;
    esp_extractor_frame_info_t frame = {0};
    int stream = -1;

    prepare_frames();
    ram_mount();
    register_muxers();
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mp4_extractor_register());
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_register());

    muxer = open_muxer_with_reserve(LIVE_PHOTO_LARGE_RESERVE);
    TEST_ASSERT_NOT_NULL(muxer);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_stream(muxer, &video, &stream));
    for (int i = 0; i < LIVE_PHOTO_FRAME_NUM; i++) {
        esp_muxer_video_packet_t packet = {
            .data = s_frames[i],
            .len = LIVE_PHOTO_JPEG_LEN,
            .pts = s_pts[i],
            .dts = s_pts[i],
            .key_frame = true,
        };
        TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_packet(muxer, stream, &packet));
    }
    esp_live_photo_muxer_cover_info_t cover = {
        .jpeg = s_frames[LIVE_PHOTO_COVER_IDX],
        .jpeg_len = LIVE_PHOTO_JPEG_LEN,
        .jpeg_pts = s_pts[LIVE_PHOTO_COVER_IDX],
    };
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_live_photo_muxer_set_cover_jpeg(muxer, &cover));
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_close(muxer));
    TEST_ASSERT_GREATER_THAN(LIVE_PHOTO_LARGE_RESERVE, s_ram.size);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(LIVE_PHOTO_MAX_WRITE_CALLS, s_ram.write_calls);

    s_ram.pos = 0;
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_open(&extract_cfg, &extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_parse_stream(extractor));
    memset(&frame, 0, sizeof(frame));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_read_cover_frame(extractor, &frame));
    TEST_ASSERT_TRUE(frame.frame_size > LIVE_PHOTO_JPEG_LEN - 2);
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_release_frame(extractor, &frame));

    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_close(extractor));
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_live_photo_extractor_unregister());
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_mp4_extractor_unregister());
    unregister_muxers();
    ram_unmount();
}

TEST_CASE("default writer reports flush failure on close", "[esp_live_photo]")
{
    esp_muxer_video_stream_info_t video = {
        .codec = ESP_MUXER_VDEC_MJPEG,
        .width = 16,
        .height = 16,
        .fps = 10,
        .min_packet_duration = 100,
    };
    esp_muxer_handle_t muxer = NULL;
    int stream = -1;

    prepare_frames();
    ram_mount();
    register_muxers();

    muxer = open_muxer();
    TEST_ASSERT_NOT_NULL(muxer);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_stream(muxer, &video, &stream));
    for (int i = 0; i < 2; i++) {
        esp_muxer_video_packet_t packet = {
            .data = s_frames[i],
            .len = LIVE_PHOTO_JPEG_LEN,
            .pts = s_pts[i],
            .dts = s_pts[i],
            .key_frame = true,
        };
        TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_add_video_packet(muxer, stream, &packet));
    }
    esp_live_photo_muxer_cover_info_t cover = {
        .jpeg = s_frames[0],
        .jpeg_len = LIVE_PHOTO_JPEG_LEN,
        .jpeg_pts = s_pts[0],
    };
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_live_photo_muxer_set_cover_jpeg(muxer, &cover));

    /* Fail writes right after cover rewrite seeks to 0 so the 16 KB stdio buffer
       fails inside default_close() -> fflush() rather than fwrite(). */
    s_ram.fail_after_seek0 = true;
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_WRITE_DATA, esp_muxer_close(muxer));

    unregister_muxers();
    ram_unmount();
}
