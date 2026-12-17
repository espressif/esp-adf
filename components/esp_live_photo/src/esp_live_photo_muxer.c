/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <sys/time.h>
#include <time.h>
#include "sdkconfig.h"
#include "esp_live_photo_muxer.h"
#include "esp_log.h"

#define TAG  "LIVE_PHOTO_MUXER"

#ifdef CONFIG_IDF_TARGET
#define LIVE_PHOTO_DEFAULT_MODEL  CONFIG_IDF_TARGET
#else
#define LIVE_PHOTO_DEFAULT_MODEL  "ESP32"
#endif  /* CONFIG_IDF_TARGET */

/* Path prefix handed to the inner MP4 muxer, the instance pointer is encoded after it */
#define LIVE_PHOTO_INNER_URL_PREFIX     "lp:"
/* Upper bound of digits used by numeric fields of the XMP template */
#define LIVE_PHOTO_XMP_NUM_MAX_DIGITS   (20)
/* Upper bound of whitespace filler appended to the XMP to make `Item:Padding` exact */
#define LIVE_PHOTO_XMP_FILLER_MAX       (LIVE_PHOTO_XMP_NUM_MAX_DIGITS)
/* Stdio buffer and reserve chunk sizes to avoid many small FatFS writes */
#define LIVE_PHOTO_DEFAULT_IO_BUF_SIZE  (16 * 1024)
#define LIVE_PHOTO_RESERVE_CHUNK_SIZE   (16 * 1024)

/**
 * @brief  Default stdio file writer with explicit I/O buffer
 */
typedef struct {
    FILE    *fp;      /*!< Underlying file stream */
    uint8_t *io_buf;  /*!< Optional full-buffering stdio buffer */
} live_photo_default_writer_t;

/**
 * @brief  Runtime writer context for embedded MP4 output
 */
typedef struct {
    esp_muxer_file_writer_t  io;
    uint32_t                 mp4_size;
    uint32_t                 mp4_offset;
    uint32_t                 pos;
    void                    *ctx;
} mp4_writer_ctx_t;

/**
 * @brief  Internal EXIF fields used for cover JPEG rewrite
 */
typedef struct {
    char      make[32];
    char      model[32];
    char      date_time[72];
    char      date_time_original[20];
    char      date_time_digitized[20];
    uint8_t   exif_version[4];
    uint32_t  pixel_x_dim;
    uint32_t  pixel_y_dim;
    uint16_t  orientation;
    bool      has_exif_version;
} live_photo_exif_info_t;

/**
 * @brief  Live photo muxer instance
 */
typedef struct {
    esp_muxer_handle_t      mp4_muxer;
    mp4_muxer_config_t      mp4_config;        /*!< User configuration (user URL pattern is used for the output file) */
    mp4_muxer_config_t      mp4_inner_config;  /*!< Configuration of the embedded MP4 muxer */
    mp4_writer_ctx_t        writer_ctx;
    live_photo_exif_info_t  exif_info;         /*!< Defaults overlaid with fields parsed from the cover JPEG */
    live_photo_exif_info_t  user_exif;         /*!< Fields set by `esp_live_photo_muxer_set_exif_info`, take priority */
    uint8_t                *cover;
    uint32_t                cover_len;
    uint32_t                cover_pts;
    uint32_t                first_video_pts;
    bool                    has_video_pts;
    uint32_t                write_count;
    bool                    write_err;
} live_photo_muxer_t;

/**
 * @brief  Wrapper handle used by esp_muxer registration table
 *
 * @note  This mirrors the leading fields of the esp_muxer handle, esp_muxer offers no public API to get the
 *        container type and the child handle. `get_live_photo_muxer` always checks `type` before using `child`
 *        so that a handle of another container type is rejected instead of being reinterpreted
 */
typedef struct {
    esp_muxer_type_t    type;
    esp_muxer_handle_t  child;
} esp_muxer_info_t;

/**
 * @brief  Close muxer instance and finalize JPEG cover rewrite
 */
static esp_muxer_err_t live_photo_close(esp_muxer_handle_t muxer);

static const char xmp_ns[] = "http://ns.adobe.com/xap/1.0/";

static int writer_seek(mp4_writer_ctx_t *w, uint32_t pos)
{
    return w->io.on_seek(w->ctx, w->mp4_offset + pos);
}

static esp_muxer_err_t writer_write_all(mp4_writer_ctx_t *w, const void *data, uint32_t len)
{
    if (len == 0) {
        return ESP_MUXER_ERR_OK;
    }
    // Writer returns bytes written, short write is treated as failure
    if (w->io.on_write(w->ctx, (void *)data, (int)len) != (int)len) {
        ESP_LOGE(TAG, "Fail to write %d bytes", (int)len);
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    return ESP_MUXER_ERR_OK;
}

static live_photo_muxer_t *get_live_photo_muxer(esp_muxer_handle_t muxer)
{
    esp_muxer_info_t *info = (esp_muxer_info_t *)muxer;
    if (info == NULL || info->type != ESP_MUXER_TYPE_LIVE_PHOTO || info->child == NULL) {
        return NULL;
    }
    return (live_photo_muxer_t *)info->child;
}

/**
 * @brief  URL pattern of the inner MP4 muxer
 *
 * @note  `esp_muxer_file_writer_t.on_open` has no user context, so the instance pointer is encoded into the path
 *        and decoded again in `live_photo_on_open`. This keeps multiple live photo muxers independent
 */
static int live_photo_inner_url(esp_muxer_slice_info_t *info, void *ctx)
{
    if (info == NULL || info->file_path == NULL || info->len <= 0 || ctx == NULL) {
        return -1;
    }
    int n = snprintf(info->file_path, info->len, LIVE_PHOTO_INNER_URL_PREFIX "%" PRIxPTR, (uintptr_t)ctx);
    return (n > 0 && n < info->len) ? 0 : -1;
}

static void *live_photo_on_open(char *path)
{
    const size_t prefix_len = sizeof(LIVE_PHOTO_INNER_URL_PREFIX) - 1;
    if (path == NULL || strncmp(path, LIVE_PHOTO_INNER_URL_PREFIX, prefix_len) != 0) {
        ESP_LOGE(TAG, "Unexpected inner MP4 path");
        return NULL;
    }
    char *end = NULL;
    uintptr_t addr = (uintptr_t)strtoull(path + prefix_len, &end, 16);
    if (addr == 0 || end == path + prefix_len || *end != '\0') {
        ESP_LOGE(TAG, "Wrong inner MP4 path %s", path);
        return NULL;
    }
    live_photo_muxer_t *m = (live_photo_muxer_t *)addr;
    // Output file is already opened by `live_photo_check_file`
    if (m->writer_ctx.ctx == NULL) {
        ESP_LOGE(TAG, "Live photo output file not opened yet");
        return NULL;
    }
    return &m->writer_ctx;
}

static int live_photo_on_write(void *writer, void *buffer, int len)
{
    mp4_writer_ctx_t *w = (mp4_writer_ctx_t *)writer;
    w->pos += len;
    if (w->pos > w->mp4_size) {
        w->mp4_size = w->pos;
    }
    return w->io.on_write(w->ctx, buffer, len);
}

static int live_photo_on_seek(void *writer, uint64_t pos)
{
    mp4_writer_ctx_t *w = (mp4_writer_ctx_t *)writer;
    w->pos = (uint32_t)pos;
    return writer_seek(w, (uint32_t)pos);
}

static int live_photo_on_close(void *writer)
{
    return 0;
}

static void set_default_exif_datetime(live_photo_exif_info_t *exif_info)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0 && tv.tv_sec > 0) {
        time_t now = (time_t)tv.tv_sec;
        struct tm tm_now;
        if (localtime_r(&now, &tm_now) != NULL) {
            snprintf(exif_info->date_time, sizeof(exif_info->date_time),
                     "%04d:%02d:%02d %02d:%02d:%02d",
                     tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                     tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
            return;
        }
    }
    snprintf(exif_info->date_time, sizeof(exif_info->date_time), "2026:01:01 00:00:00");
}

static void set_default_exif(live_photo_exif_info_t *exif_info)
{
    memset(exif_info, 0, sizeof(*exif_info));
    snprintf(exif_info->make, sizeof(exif_info->make), "Espressif");
    snprintf(exif_info->model, sizeof(exif_info->model), "%s", LIVE_PHOTO_DEFAULT_MODEL);
    exif_info->orientation = 1;
    // ExifVersion is mandatory in the Exif IFD, default to Exif 2.32
    memcpy(exif_info->exif_version, "0232", sizeof(exif_info->exif_version));
    exif_info->has_exif_version = true;
    set_default_exif_datetime(exif_info);
}

/**
 * @brief  Get EXIF fields used for the cover, user settings take priority over defaults and cover EXIF
 */
static void get_effective_exif(const live_photo_muxer_t *m, live_photo_exif_info_t *out)
{
    *out = m->exif_info;
    if (m->user_exif.make[0] != '\0') {
        memcpy(out->make, m->user_exif.make, sizeof(out->make));
    }
    if (m->user_exif.model[0] != '\0') {
        memcpy(out->model, m->user_exif.model, sizeof(out->model));
    }
    if (m->user_exif.date_time[0] != '\0') {
        memcpy(out->date_time, m->user_exif.date_time, sizeof(out->date_time));
    }
    if (m->user_exif.orientation != 0) {
        out->orientation = m->user_exif.orientation;
    }
    if (out->orientation == 0) {
        out->orientation = 1;
    }
}

static void write_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
}

static void write_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFF);
}

static uint16_t read_u16_endian(const uint8_t *p, bool little_endian)
{
    if (little_endian) {
        return (uint16_t)(p[0] | (p[1] << 8));
    }
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t read_u32_endian(const uint8_t *p, bool little_endian)
{
    if (little_endian) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static size_t strnlen_s(const char *s, size_t max_len)
{
    if (s == NULL) {
        return 0;
    }
    size_t n = 0;
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

/* Size of the value area used by an ASCII entry, values up to 4 bytes are stored inline in the entry */
static uint32_t exif_ascii_value_size(uint32_t count)
{
    if (count <= 4) {
        return 0;
    }
    // Keep following values on a word (2-byte) boundary as required by TIFF
    return (count + 1) & ~1u;
}

static void exif_put_ascii(uint8_t *tiff, uint8_t *entry, uint16_t tag, const char *str, uint32_t count,
                           uint32_t *data_cursor)
{
    write_be16(entry + 0, tag);
    write_be16(entry + 2, 2);
    write_be32(entry + 4, count);
    if (count <= 4) {
        // Value fits into the value field, remaining bytes are already zero
        memcpy(entry + 8, str, count - 1);
        return;
    }
    write_be32(entry + 8, *data_cursor);
    memcpy(tiff + *data_cursor, str, count - 1);
    *data_cursor += exif_ascii_value_size(count);
}

static void exif_put_short(uint8_t *entry, uint16_t tag, uint16_t value)
{
    write_be16(entry + 0, tag);
    write_be16(entry + 2, 3);
    write_be32(entry + 4, 1);
    write_be16(entry + 8, value);
}

static void exif_put_long(uint8_t *entry, uint16_t tag, uint32_t value)
{
    write_be16(entry + 0, tag);
    write_be16(entry + 2, 4);
    write_be32(entry + 4, 1);
    write_be32(entry + 8, value);
}

/**
 * @brief  Build EXIF APP1 payload ("Exif\0\0" + TIFF)
 *
 * @note  Entries of each IFD are written in ascending tag order and value offsets are word aligned (TIFF 6.0)
 *        When `buf` is NULL only the payload size is calculated
 *
 * @return  Payload length, 0 on failure
 */
static uint32_t build_exif_payload(uint8_t *buf, uint32_t buf_size, const live_photo_exif_info_t *info)
{
    if (info == NULL) {
        return 0;
    }
    bool has_make = info->make[0] != '\0';
    bool has_model = info->model[0] != '\0';
    bool has_dt = info->date_time[0] != '\0';
    bool has_dto = info->date_time_original[0] != '\0';
    bool has_dtd = info->date_time_digitized[0] != '\0';
    bool has_px = info->pixel_x_dim > 0;
    bool has_py = info->pixel_y_dim > 0;
    static const uint8_t default_exif_version[4] = {'0', '2', '3', '2'};
    const uint8_t *exif_version = info->has_exif_version ? info->exif_version : default_exif_version;

    // IFD0: Make(0x010F) Model(0x0110) Orientation(0x0112) DateTime(0x0132) ExifIFD(0x8769)
    uint32_t entry_count = (has_make ? 1 : 0) + (has_model ? 1 : 0) + 1 + (has_dt ? 1 : 0) + 1;
    // Exif IFD: ExifVersion(0x9000) DateTimeOriginal(0x9003) DateTimeDigitized(0x9004)
    //           PixelXDimension(0xA002) PixelYDimension(0xA003)
    uint32_t sub_entry_count = 1 + (has_dto ? 1 : 0) + (has_dtd ? 1 : 0) + (has_px ? 1 : 0) + (has_py ? 1 : 0);

    uint32_t make_len = has_make ? (uint32_t)strnlen_s(info->make, sizeof(info->make) - 1) + 1 : 0;
    uint32_t model_len = has_model ? (uint32_t)strnlen_s(info->model, sizeof(info->model) - 1) + 1 : 0;
    uint32_t dt_len = has_dt ? (uint32_t)strnlen_s(info->date_time, sizeof(info->date_time) - 1) + 1 : 0;
    uint32_t dto_len = has_dto ? (uint32_t)strnlen_s(info->date_time_original, sizeof(info->date_time_original) - 1) + 1 : 0;
    uint32_t dtd_len = has_dtd ? (uint32_t)strnlen_s(info->date_time_digitized, sizeof(info->date_time_digitized) - 1) + 1 : 0;

    uint32_t tiff_ifd0_off = 8;
    uint32_t ifd0_size = 2 + entry_count * 12 + 4;
    uint32_t extra_off = tiff_ifd0_off + ifd0_size;
    uint32_t ifd0_data_len = exif_ascii_value_size(make_len) + exif_ascii_value_size(model_len)
                             + exif_ascii_value_size(dt_len);
    uint32_t sub_ifd_off = extra_off + ifd0_data_len;
    uint32_t sub_ifd_size = 2 + sub_entry_count * 12 + 4 + exif_ascii_value_size(dto_len)
                            + exif_ascii_value_size(dtd_len);
    uint32_t tiff_size = sub_ifd_off + sub_ifd_size;
    uint32_t payload_len = 6 + tiff_size;
    if (buf == NULL) {
        return payload_len;
    }
    if (payload_len > buf_size) {
        return 0;
    }

    memset(buf, 0, payload_len);
    memcpy(buf, "Exif\0\0", 6);
    uint8_t *tiff = buf + 6;
    tiff[0] = 'M';
    tiff[1] = 'M';
    write_be16(tiff + 2, 0x002A);
    write_be32(tiff + 4, tiff_ifd0_off);

    uint8_t *ifd0 = tiff + tiff_ifd0_off;
    write_be16(ifd0, (uint16_t)entry_count);
    uint32_t entry_idx = 0;
    uint32_t data_cursor = extra_off;

    if (has_make) {
        exif_put_ascii(tiff, ifd0 + 2 + entry_idx * 12, 0x010F, info->make, make_len, &data_cursor);
        entry_idx++;
    }
    if (has_model) {
        exif_put_ascii(tiff, ifd0 + 2 + entry_idx * 12, 0x0110, info->model, model_len, &data_cursor);
        entry_idx++;
    }
    exif_put_short(ifd0 + 2 + entry_idx * 12, 0x0112, info->orientation ? info->orientation : 1);
    entry_idx++;
    if (has_dt) {
        exif_put_ascii(tiff, ifd0 + 2 + entry_idx * 12, 0x0132, info->date_time, dt_len, &data_cursor);
        entry_idx++;
    }
    exif_put_long(ifd0 + 2 + entry_idx * 12, 0x8769, sub_ifd_off);
    entry_idx++;
    // Next IFD offset is already zero

    uint8_t *sub_ifd = tiff + sub_ifd_off;
    write_be16(sub_ifd, (uint16_t)sub_entry_count);
    uint32_t sub_idx = 0;
    uint32_t sub_data_cursor = sub_ifd_off + 2 + sub_entry_count * 12 + 4;
    uint8_t *se = sub_ifd + 2 + sub_idx * 12;
    write_be16(se + 0, 0x9000);
    write_be16(se + 2, 7);
    write_be32(se + 4, 4);
    memcpy(se + 8, exif_version, 4);
    sub_idx++;
    if (has_dto) {
        exif_put_ascii(tiff, sub_ifd + 2 + sub_idx * 12, 0x9003, info->date_time_original, dto_len, &sub_data_cursor);
        sub_idx++;
    }
    if (has_dtd) {
        exif_put_ascii(tiff, sub_ifd + 2 + sub_idx * 12, 0x9004, info->date_time_digitized, dtd_len, &sub_data_cursor);
        sub_idx++;
    }
    if (has_px) {
        exif_put_long(sub_ifd + 2 + sub_idx * 12, 0xA002, info->pixel_x_dim);
        sub_idx++;
    }
    if (has_py) {
        exif_put_long(sub_ifd + 2 + sub_idx * 12, 0xA003, info->pixel_y_dim);
        sub_idx++;
    }
    return payload_len;
}

static bool copy_exif_ascii_from_ifd(const uint8_t *tiff, uint32_t tiff_len, bool little_endian, const uint8_t *entry,
                                     char *dst, size_t dst_size)
{
    uint32_t count = read_u32_endian(entry + 4, little_endian);
    if (dst == NULL || dst_size == 0 || count == 0) {
        return false;
    }
    const uint8_t *src = NULL;
    uint32_t src_len = 0;
    if (count <= 4) {
        src = entry + 8;
        src_len = count;
    } else {
        uint32_t off = read_u32_endian(entry + 8, little_endian);
        // Written as subtraction so that a huge `count` can not wrap the bound check
        if (off >= tiff_len || count > tiff_len - off) {
            return false;
        }
        src = tiff + off;
        src_len = count;
    }
    size_t n = src_len;
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    return true;
}

static bool copy_exif_long_from_ifd(const uint8_t *tiff, uint32_t tiff_len, bool little_endian, const uint8_t *entry,
                                    uint32_t *value)
{
    uint16_t type = read_u16_endian(entry + 2, little_endian);
    uint32_t count = read_u32_endian(entry + 4, little_endian);
    if (value == NULL || type != 4 || count != 1) {
        return false;
    }
    (void)tiff;
    (void)tiff_len;
    *value = read_u32_endian(entry + 8, little_endian);
    return true;
}

static void fill_exif_info(live_photo_exif_info_t *exif_info, const uint8_t *tiff, uint32_t tiff_len,
                           const uint8_t *ent, bool little_endian)
{
    uint16_t tag = read_u16_endian(ent + 0, little_endian);
    uint16_t type = read_u16_endian(ent + 2, little_endian);
    uint32_t count = read_u32_endian(ent + 4, little_endian);
    if (tag == 0x0112 && type == 3 && count == 1) {
        exif_info->orientation = read_u16_endian(ent + 8, little_endian);
    } else if (tag == 0x010F && type == 2) {
        copy_exif_ascii_from_ifd(tiff, tiff_len, little_endian, ent, exif_info->make, sizeof(exif_info->make));
    } else if (tag == 0x0110 && type == 2) {
        copy_exif_ascii_from_ifd(tiff, tiff_len, little_endian, ent, exif_info->model, sizeof(exif_info->model));
    } else if (tag == 0x0132 && type == 2) {
        copy_exif_ascii_from_ifd(tiff, tiff_len, little_endian, ent, exif_info->date_time, sizeof(exif_info->date_time));
    }
    else if (tag == 0x9003 && type == 2) {
        copy_exif_ascii_from_ifd(tiff, tiff_len, little_endian, ent,
                                 exif_info->date_time_original, sizeof(exif_info->date_time_original));
    } else if (tag == 0x9004 && type == 2) {
        copy_exif_ascii_from_ifd(tiff, tiff_len, little_endian, ent,
                                 exif_info->date_time_digitized, sizeof(exif_info->date_time_digitized));
    } else if (tag == 0xA002 && type == 4 && count == 1) {
        copy_exif_long_from_ifd(tiff, tiff_len, little_endian, ent, &exif_info->pixel_x_dim);
    } else if (tag == 0xA003 && type == 4 && count == 1) {
        copy_exif_long_from_ifd(tiff, tiff_len, little_endian, ent, &exif_info->pixel_y_dim);
    }
}

static void try_extract_basic_exif_info(const uint8_t *jpeg, uint32_t jpeg_len, live_photo_exif_info_t *exif_info)
{
    if (jpeg == NULL || exif_info == NULL || jpeg_len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        return;
    }
    uint32_t i = 2;
    while (i + 4 < jpeg_len) {
        if (jpeg[i] != 0xFF) {
            i++;
            continue;
        }
        while (i < jpeg_len && jpeg[i] == 0xFF) {
            i++;
        }
        if (i >= jpeg_len) {
            break;
        }
        uint8_t marker = jpeg[i++];
        if (marker == 0xD9 || marker == 0xDA) {
            break;
        }
        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01 || marker == 0xD8) {
            continue;
        }
        if (i + 2 > jpeg_len) {
            break;
        }
        uint16_t seg_len = (uint16_t)((jpeg[i] << 8) | jpeg[i + 1]);
        if (seg_len < 2 || i + seg_len > jpeg_len) {
            break;
        }
        if (marker == 0xC0 || marker == 0xC2) {
            if (seg_len >= 7 && i + 6 < jpeg_len) {
                uint16_t height = (uint16_t)((jpeg[i + 3] << 8) | jpeg[i + 4]);
                uint16_t width = (uint16_t)((jpeg[i + 5] << 8) | jpeg[i + 6]);
                if (exif_info->pixel_x_dim == 0 || exif_info->pixel_y_dim == 0) {
                    exif_info->pixel_x_dim = width;
                    exif_info->pixel_y_dim = height;
                    ESP_LOGI(TAG, "SOF(%02X): Width: %u, Height: %u", marker, width, height);
                }
            }
        }
        else if (marker == 0xE1 && seg_len >= 8 && memcmp(jpeg + i + 2, "Exif\0\0", 6) == 0) {
            const uint8_t *tiff = jpeg + i + 8;
            uint32_t tiff_len = (uint32_t)seg_len - 8;
            if (tiff_len < 8) {
                break;
            }
            bool little_endian = (tiff[0] == 'I' && tiff[1] == 'I');
            bool big_endian = (tiff[0] == 'M' && tiff[1] == 'M');
            if (!little_endian && !big_endian) {
                break;
            }
            uint16_t magic = read_u16_endian(tiff + 2, little_endian);
            if (magic != 0x2A) {
                break;
            }
            uint32_t ifd0_off = read_u32_endian(tiff + 4, little_endian);
            if (ifd0_off > tiff_len - 2) {
                break;
            }
            uint16_t entry_count = read_u16_endian(tiff + ifd0_off, little_endian);
            uint32_t entries_off = ifd0_off + 2;
            for (uint32_t n = 0; n < entry_count; n++) {
                uint32_t ent_off = entries_off + n * 12;
                if (ent_off + 12 > tiff_len) {
                    break;
                }
                const uint8_t *ent = tiff + ent_off;
                uint16_t tag = read_u16_endian(ent + 0, little_endian);
                if (tag != 0x8769) {
                    fill_exif_info(exif_info, tiff, tiff_len, ent, little_endian);
                } else {
                    uint32_t sub_ifd_off = read_u32_endian(ent + 8, little_endian);
                    if (sub_ifd_off > tiff_len - 2) {
                        continue;
                    }
                    uint16_t sub_entry_count = read_u16_endian(tiff + sub_ifd_off, little_endian);
                    uint32_t sub_entries_off = sub_ifd_off + 2;
                    for (uint32_t sn = 0; sn < sub_entry_count; sn++) {
                        uint32_t sub_ent_off = sub_entries_off + sn * 12;
                        if (sub_ent_off + 12 > tiff_len) {
                            break;
                        }
                        const uint8_t *sub_ent = tiff + sub_ent_off;
                        fill_exif_info(exif_info, tiff, tiff_len, sub_ent, little_endian);
                    }
                }
            }
            break;
        }
        i += seg_len;
    }
}

/**
 * @brief  Build Motion Photo XMP
 *
 * @note  When `buf` is NULL only the length is calculated
 *
 * @param[out]  buf       Output buffer (can be NULL)
 * @param[in]   buf_size  Output buffer size
 * @param[in]   pts_us    Presentation timestamp of the cover in the video (unit microsecond)
 * @param[in]   padding   Bytes between the cover JPEG EOI and the MP4 start (`Item:Padding` of primary item)
 * @param[in]   filler    Whitespace count appended inside the XMP so that `padding` matches the real layout
 * @param[in]   mp4_size  MP4 size (`Item:Length` of the motion photo item)
 *
 * @return  XMP length, 0 on failure
 */
static uint32_t build_xmp(char *buf, uint32_t buf_size, uint32_t pts_us, uint32_t padding, uint32_t filler,
                          uint32_t mp4_size)
{
    static const char *kTpl =
        R"(<x:xmpmeta xmlns:x="adobe:ns:meta/" x:xmptk="Adobe XMP Core Test.SNAPSHOT">
<rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">
    <rdf:Description rdf:about=""
        xmlns:GCamera="http://ns.google.com/photos/1.0/camera/"
        xmlns:Container="http://ns.google.com/photos/1.0/container/"
        xmlns:Item="http://ns.google.com/photos/1.0/container/item/"
    GCamera:MotionPhoto="1"
    GCamera:MotionPhotoVersion="1"
    GCamera:MotionPhotoPresentationTimestampUs="%u">
    <Container:Directory>
        <rdf:Seq>
        <rdf:li rdf:parseType="Resource">
            <Container:Item
            Item:Mime="image/jpeg"
            Item:Semantic="Primary"
            Item:Padding="%u"/>
        </rdf:li>
        <rdf:li rdf:parseType="Resource">
            <Container:Item
            Item:Mime="video/mp4"
            Item:Semantic="MotionPhoto"
            Item:Length="%u"
            Item:Padding="0"/>
        </rdf:li>
        </rdf:Seq>
    </Container:Directory>
    </rdf:Description>
</rdf:RDF>
%*s</x:xmpmeta>)";
    int n = snprintf(buf, buf_size, kTpl, (unsigned int)pts_us, (unsigned int)padding, (unsigned int)mp4_size,
                     (int)filler, "");
    if (n <= 0 || (buf != NULL && n >= (int)buf_size)) {
        return 0;
    }
    return (uint32_t)n;
}

static uint32_t count_digits(uint32_t v)
{
    uint32_t n = 1;
    while (v >= 10) {
        v /= 10;
        n++;
    }
    return n;
}

static uint32_t get_cover_pts_us(const live_photo_muxer_t *m)
{
    // Cover pts uses the same time base as video packets, the MP4 timeline starts from the first video packet
    uint32_t pts = m->cover_pts;
    if (m->has_video_pts) {
        pts = pts > m->first_video_pts ? pts - m->first_video_pts : 0;
    }
    uint64_t pts_us = (uint64_t)pts * 1000;
    return pts_us > UINT32_MAX ? UINT32_MAX : (uint32_t)pts_us;
}

static int find_jpeg_eoi(const uint8_t *jpeg, uint32_t len)
{
    if (len < 2) {
        return -1;
    }
    for (int i = (int)len - 2; i >= 0; i--) {
        if (jpeg[i] == 0xFF && jpeg[i + 1] == 0xD9) {
            return i + 2;
        }
    }
    return -1;
}

/**
 * @brief  Write JPEG segments except old APP1 blocks
 *
 * @note  When `dry_run` is set nothing is written, only the output length is calculated
 */
static esp_muxer_err_t write_jpeg_without_old_app1(live_photo_muxer_t *m, const uint8_t *buf, uint32_t eoi,
                                                   bool dry_run, uint32_t *out_len)
{
    uint32_t i = 2;
    uint32_t total = 0;
    esp_muxer_err_t ret = ESP_MUXER_ERR_OK;

    while (i + 1 < eoi) {
        if (buf[i] != 0xFF) {
            i++;
            continue;
        }
        while (i < eoi && buf[i] == 0xFF) {
            i++;
        }
        if (i >= eoi) {
            break;
        }
        uint8_t marker = buf[i++];
        if (marker == 0xD9) {
            break;
        }
        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01 || marker == 0xD8) {
            continue;
        }
        if (i + 2 > eoi) {
            return ESP_MUXER_ERR_FAIL;
        }
        uint16_t seg_len = (buf[i] << 8) | buf[i + 1];
        if (seg_len < 2 || i + seg_len > eoi) {
            return ESP_MUXER_ERR_FAIL;
        }

        uint32_t seg_start = i - 2;
        uint32_t seg_total = (uint32_t)seg_len + 2;

        if (marker == 0xE1) {
            // Drop all old APP1 blocks (EXIF/XMP) and rebuild them from API input.
            i += seg_len;
            continue;
        }

        if (!dry_run) {
            ret = writer_write_all(&m->writer_ctx, buf + seg_start, seg_total);
            if (ret != ESP_MUXER_ERR_OK) {
                return ret;
            }
        }
        total += seg_total;

        if (marker == 0xDA) {
            uint32_t data_start = i + seg_len;
            if (data_start > eoi) {
                return ESP_MUXER_ERR_FAIL;
            }
            if (!dry_run) {
                ret = writer_write_all(&m->writer_ctx, buf + data_start, eoi - data_start);
                if (ret != ESP_MUXER_ERR_OK) {
                    return ret;
                }
            }
            total += eoi - data_start;
            break;
        }
        i += seg_len;
    }
    if (out_len) {
        *out_len = total;
    }
    return ESP_MUXER_ERR_OK;
}

/**
 * @brief  Calculate cover length except the XMP text
 *
 * @note  Cover layout: SOI | EXIF APP1 | XMP APP1 header | XMP | JPEG without old APP1 | padding | MP4
 */
static esp_muxer_err_t calc_cover_fixed_len(live_photo_muxer_t *m, const uint8_t *jpeg, uint32_t eoi,
                                            const live_photo_exif_info_t *exif, uint32_t *fixed_len)
{
    uint32_t body_len = 0;
    esp_muxer_err_t ret = write_jpeg_without_old_app1(m, jpeg, eoi, true, &body_len);
    if (ret != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "Wrong JPEG segments");
        return ret;
    }
    uint32_t exif_len = build_exif_payload(NULL, 0, exif);
    if (exif_len == 0) {
        return ESP_MUXER_ERR_FAIL;
    }
    *fixed_len = 2 + (4 + exif_len) + (4 + (uint32_t)sizeof(xmp_ns)) + body_len;
    return ESP_MUXER_ERR_OK;
}

static bool is_valid_jpeg(const uint8_t *jpeg, uint32_t len, int *eoi)
{
    if (jpeg == NULL || len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) {
        return false;
    }
    *eoi = find_jpeg_eoi(jpeg, len);
    return *eoi >= 4;
}

/**
 * @brief  Check whether the rewritten cover fits into the reserved space before MP4 data
 *
 * @note  XMP numeric fields are counted with their maximum width, exact check is done again when closing
 */
static esp_muxer_err_t check_cover_fit(live_photo_muxer_t *m, const uint8_t *jpeg, uint32_t jpeg_len)
{
    int eoi = 0;
    if (is_valid_jpeg(jpeg, jpeg_len, &eoi) == false) {
        ESP_LOGE(TAG, "Wrong JPEG image");
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    live_photo_exif_info_t exif;
    get_effective_exif(m, &exif);
    uint32_t fixed_len = 0;
    if (calc_cover_fixed_len(m, jpeg, (uint32_t)eoi, &exif, &fixed_len) != ESP_MUXER_ERR_OK) {
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    uint32_t xmp_max = build_xmp(NULL, 0, UINT32_MAX, UINT32_MAX, LIVE_PHOTO_XMP_FILLER_MAX, UINT32_MAX);
    uint32_t mp4_offset = m->writer_ctx.mp4_offset;
    if (xmp_max == 0 || fixed_len > mp4_offset || xmp_max > mp4_offset - fixed_len) {
        ESP_LOGE(TAG, "Cover JPEG %d with metadata needs about %d bytes over reserved size %d", (int)jpeg_len,
                 (int)(fixed_len + xmp_max), (int)mp4_offset);
        return ESP_MUXER_ERR_NO_MEM;
    }
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t write_cover_with_xmp(live_photo_muxer_t *m)
{
    int eoi = 0;
    if (is_valid_jpeg(m->cover, m->cover_len, &eoi) == false) {
        ESP_LOGE(TAG, "Wrong JPEG image");
        return ESP_MUXER_ERR_FAIL;
    }
    live_photo_exif_info_t exif;
    get_effective_exif(m, &exif);
    uint32_t fixed_len = 0;
    esp_muxer_err_t ret = calc_cover_fixed_len(m, m->cover, (uint32_t)eoi, &exif, &fixed_len);
    if (ret != ESP_MUXER_ERR_OK) {
        return ret;
    }
    uint32_t mp4_offset = m->writer_ctx.mp4_offset;
    uint32_t mp4_size = m->writer_ctx.mp4_size;
    uint32_t pts_us = get_cover_pts_us(m);
    char xmp[1536];
    uint32_t xmp_len = build_xmp(xmp, sizeof(xmp), pts_us, 0, 0, mp4_size);
    if (xmp_len == 0) {
        ESP_LOGE(TAG, "Build XMP failed");
        return ESP_MUXER_ERR_FAIL;
    }
    // Whole cover must end before MP4 data, otherwise `ftyp` or `mdat` header get overwritten
    if (fixed_len > mp4_offset || xmp_len > mp4_offset - fixed_len) {
        ESP_LOGE(TAG, "Cover size %d over reserved size %d", (int)(fixed_len + xmp_len), (int)mp4_offset);
        return ESP_MUXER_ERR_EXCEED_LIMIT;
    }
    // Make `Item:Padding` equal to the real gap between cover EOI and MP4 start
    // Digits of the padding value change the XMP length, the difference is absorbed by whitespace filler
    uint32_t avail = mp4_offset - fixed_len;
    uint32_t gap = avail - xmp_len;
    uint32_t padding = gap - (count_digits(gap) - 1);
    uint32_t real_len = build_xmp(NULL, 0, pts_us, padding, 0, mp4_size);
    if (real_len == 0 || real_len > avail - padding) {
        ESP_LOGE(TAG, "Build XMP failed");
        return ESP_MUXER_ERR_FAIL;
    }
    uint32_t filler = avail - padding - real_len;
    xmp_len = build_xmp(xmp, sizeof(xmp), pts_us, padding, filler, mp4_size);
    if (xmp_len == 0 || xmp_len != avail - padding) {
        ESP_LOGE(TAG, "Build XMP failed");
        return ESP_MUXER_ERR_FAIL;
    }

    if (m->writer_ctx.io.on_seek(m->writer_ctx.ctx, 0) != 0) {
        return ESP_MUXER_ERR_FAIL;
    }
    ret = writer_write_all(&m->writer_ctx, m->cover, 2);
    if (ret != ESP_MUXER_ERR_OK) {
        return ret;
    }

    uint8_t out[512];
    uint32_t exif_len = build_exif_payload(out + 4, sizeof(out) - 4, &exif);
    if (exif_len == 0) {
        ESP_LOGE(TAG, "Build EXIF failed");
        return ESP_MUXER_ERR_FAIL;
    }
    out[0] = 0xFF;
    out[1] = 0xE1;
    write_be16(out + 2, (uint16_t)(exif_len + 2));
    ret = writer_write_all(&m->writer_ctx, out, 4 + exif_len);
    if (ret != ESP_MUXER_ERR_OK) {
        return ret;
    }

    out[0] = 0xFF;
    out[1] = 0xE1;
    write_be16(out + 2, (uint16_t)(xmp_len + sizeof(xmp_ns) + 2));
    memcpy(out + 4, xmp_ns, sizeof(xmp_ns));
    ret = writer_write_all(&m->writer_ctx, out, 4 + sizeof(xmp_ns));
    if (ret != ESP_MUXER_ERR_OK) {
        return ret;
    }
    ret = writer_write_all(&m->writer_ctx, xmp, xmp_len);
    if (ret != ESP_MUXER_ERR_OK) {
        return ret;
    }
    return write_jpeg_without_old_app1(m, m->cover, (uint32_t)eoi, false, NULL);
}

static void *default_open(char *path)
{
    live_photo_default_writer_t *w = calloc(1, sizeof(live_photo_default_writer_t));
    if (w == NULL) {
        ESP_LOGE(TAG, "No memory for default file writer");
        return NULL;
    }
    w->fp = fopen(path, "wb");
    if (w->fp == NULL) {
        ESP_LOGE(TAG, "Fail to open output file %s", path);
        free(w);
        return NULL;
    }
    w->io_buf = malloc(LIVE_PHOTO_DEFAULT_IO_BUF_SIZE);
    if (w->io_buf != NULL) {
        if (setvbuf(w->fp, (char *)w->io_buf, _IOFBF, LIVE_PHOTO_DEFAULT_IO_BUF_SIZE) != 0) {
            free(w->io_buf);
            w->io_buf = NULL;
        }
    }
    return w;
}

static int default_write(void *writer, void *buffer, int len)
{
    live_photo_default_writer_t *w = (live_photo_default_writer_t *)writer;
    if (w == NULL || w->fp == NULL || buffer == NULL || len < 0) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    return (int)fwrite(buffer, 1, (size_t)len, w->fp);
}

static int default_seek(void *writer, uint64_t pos)
{
    live_photo_default_writer_t *w = (live_photo_default_writer_t *)writer;
    if (w == NULL || w->fp == NULL) {
        return -1;
    }
    return fseek(w->fp, (long)pos, SEEK_SET);
}

static int default_close(void *writer)
{
    live_photo_default_writer_t *w = (live_photo_default_writer_t *)writer;
    if (w == NULL) {
        return -1;
    }
    int flush_ret = w->fp ? fflush(w->fp) : -1;
    int close_ret = w->fp ? fclose(w->fp) : -1;
    free(w->io_buf);
    free(w);
    return (flush_ret != 0 || close_ret != 0) ? -1 : 0;
}

static void live_photo_get_default_writer(esp_muxer_file_writer_t *writer)
{
    writer->on_open = default_open;
    writer->on_write = default_write;
    writer->on_seek = default_seek;
    writer->on_close = default_close;
}

static int live_photo_check_file(live_photo_muxer_t *m)
{
    if (m->write_err) {
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    if (m->write_count) {
        m->write_count++;
        return ESP_MUXER_ERR_OK;
    }
    char buffer[256] = {0};
    if (m->mp4_config.base_config.url_pattern_ex) {
        esp_muxer_slice_info_t slice_info = {
            .file_path = buffer,
            .len = sizeof(buffer),
            .slice_index = 0,
        };
        m->mp4_config.base_config.url_pattern_ex(&slice_info, m->mp4_config.base_config.ctx);
    } else if (m->mp4_config.base_config.url_pattern) {
        m->mp4_config.base_config.url_pattern(buffer, sizeof(buffer), 0);
    }
    m->writer_ctx.ctx = m->writer_ctx.io.on_open(buffer);
    if (m->writer_ctx.ctx == NULL) {
        m->write_err = true;
        ESP_LOGE(TAG, "Fail to open file for live photo");
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    // Reserved area is filled with zero instead of the path string kept in `buffer`
    memset(buffer, 0, sizeof(buffer));
    if (m->writer_ctx.io.on_seek(m->writer_ctx.ctx, 0) != 0) {
        m->write_err = true;
        ESP_LOGE(TAG, "Fail to seek file for live photo");
        return ESP_MUXER_ERR_WRITE_DATA;
    }
    // Reserve space for JPEG image in large chunks to minimize FatFS/SDMMC write overhead
    uint8_t *chunk_buf = calloc(1, LIVE_PHOTO_RESERVE_CHUNK_SIZE);
    const void *zero_src = chunk_buf ? (const void *)chunk_buf : (const void *)buffer;
    uint32_t chunk_cap = chunk_buf ? LIVE_PHOTO_RESERVE_CHUNK_SIZE : (uint32_t)sizeof(buffer);
    uint32_t left = m->writer_ctx.mp4_offset;
    while (left) {
        uint32_t n = left > chunk_cap ? chunk_cap : left;
        if (m->writer_ctx.io.on_write(m->writer_ctx.ctx, (void *)zero_src, (int)n) != (int)n) {
            free(chunk_buf);
            m->write_err = true;
            ESP_LOGE(TAG, "Fail to write data to file for live photo");
            return ESP_MUXER_ERR_WRITE_DATA;
        }
        left -= n;
    }
    free(chunk_buf);
    m->write_count++;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_handle_t live_photo_open(esp_muxer_config_t *cfg, uint32_t size)
{
    if (cfg == NULL || size < sizeof(esp_live_photo_muxer_config_t)) {
        ESP_LOGE(TAG, "Invalid argument cfg:%p size:%d", cfg, size);
        return NULL;
    }
    esp_live_photo_muxer_config_t *lp_cfg = (esp_live_photo_muxer_config_t *)cfg;
    live_photo_muxer_t *m = calloc(1, sizeof(live_photo_muxer_t));
    if (m == NULL) {
        ESP_LOGE(TAG, "No memory for live photo muxer");
        return NULL;
    }
    live_photo_get_default_writer(&m->writer_ctx.io);

    m->mp4_config = lp_cfg->mp4_config;
    m->writer_ctx.mp4_offset = lp_cfg->reserve_cover_size;
    set_default_exif(&m->exif_info);

    do {
        // The inner MP4 muxer writes into the single live photo file through `live_photo_on_open`
        // The URL pattern carries the instance so that multiple live photo muxers do not share output
        mp4_muxer_config_t *inner_cfg = &m->mp4_inner_config;
        *inner_cfg = m->mp4_config;
        inner_cfg->base_config.muxer_type = ESP_MUXER_TYPE_MP4;
        inner_cfg->base_config.url_pattern = NULL;
        inner_cfg->base_config.url_pattern_ex = live_photo_inner_url;
        inner_cfg->base_config.ctx = m;
        if (inner_cfg->base_config.data_cb) {
            ESP_LOGW(TAG, "Data callback is not supported for live photo, ignored");
            inner_cfg->base_config.data_cb = NULL;
        }
        // Live photo holds one MP4 only, slicing would overwrite the previous slice
        if (inner_cfg->base_config.slice_duration != ESP_MUXER_MAX_SLICE_DURATION) {
            ESP_LOGW(TAG, "File slice is not supported for live photo, disabled");
            inner_cfg->base_config.slice_duration = ESP_MUXER_MAX_SLICE_DURATION;
        }
        m->mp4_muxer = esp_muxer_open(&inner_cfg->base_config, sizeof(mp4_muxer_config_t));
        if (m->mp4_muxer == NULL) {
            ESP_LOGE(TAG, "Fail to open MP4 muxer");
            break;
        }
        esp_muxer_file_writer_t writer = {
            .on_open = live_photo_on_open,
            .on_write = live_photo_on_write,
            .on_seek = live_photo_on_seek,
            .on_close = live_photo_on_close,
        };
        esp_muxer_set_file_writer(m->mp4_muxer, &writer);
        return m;
    } while (0);

    live_photo_close(m);
    return NULL;
}

static esp_muxer_err_t live_photo_add_video_stream(esp_muxer_handle_t muxer, esp_muxer_video_stream_info_t *video_info,
                                                   int *stream_index)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    return esp_muxer_add_video_stream(m->mp4_muxer, video_info, stream_index);
}

static esp_muxer_err_t live_photo_add_audio_stream(esp_muxer_handle_t muxer, esp_muxer_audio_stream_info_t *audio_info,
                                                   int *stream_index)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    return esp_muxer_add_audio_stream(m->mp4_muxer, audio_info, stream_index);
}

static esp_muxer_err_t live_photo_set_writer(esp_muxer_handle_t muxer, esp_muxer_file_writer_t *writer)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    if (m == NULL || writer == NULL) {
        ESP_LOGE(TAG, "Invalid argument muxer:%p, writer:%p", muxer, writer);
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    if (m->writer_ctx.ctx) {
        ESP_LOGE(TAG, "Writer already under usage");
        return ESP_MUXER_ERR_NOT_SUPPORT;
    }
    m->writer_ctx.io = *writer;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t live_photo_add_video_packet(esp_muxer_handle_t muxer, int stream_index,
                                                   esp_muxer_video_packet_t *packet)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    if (live_photo_check_file(m) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "Fail to check file for video packet");
        return ESP_MUXER_ERR_FAIL;
    }
    if (packet && m->has_video_pts == false) {
        m->first_video_pts = packet->pts;
        m->has_video_pts = true;
    }
    return esp_muxer_add_video_packet(m->mp4_muxer, stream_index, packet);
}

static esp_muxer_err_t live_photo_add_audio_packet(esp_muxer_handle_t muxer, int stream_index,
                                                   esp_muxer_audio_packet_t *packet)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    if (live_photo_check_file(m) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "Fail to check file for audio packet");
        return ESP_MUXER_ERR_FAIL;
    }
    return esp_muxer_add_audio_packet(m->mp4_muxer, stream_index, packet);
}

esp_muxer_err_t esp_live_photo_muxer_set_cover_jpeg(esp_muxer_handle_t muxer, esp_live_photo_muxer_cover_info_t *cover_info)
{
    live_photo_muxer_t *m = get_live_photo_muxer(muxer);
    if (m == NULL) {
        ESP_LOGE(TAG, "Invalid argument muxer:%p", muxer);
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    if (cover_info == NULL) {
        ESP_LOGE(TAG, "Invalid cover info:%p", cover_info);
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    if (cover_info->jpeg == NULL || cover_info->jpeg_len == 0) {
        ESP_LOGE(TAG, "Invalid cover info jpeg:%p jpeg_len:%d", cover_info->jpeg, (int)cover_info->jpeg_len);
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    // EXIF fields are parsed again for each cover so that fields of a replaced cover do not remain
    live_photo_exif_info_t old_exif = m->exif_info;
    set_default_exif(&m->exif_info);
    try_extract_basic_exif_info(cover_info->jpeg, cover_info->jpeg_len, &m->exif_info);
    if (m->exif_info.orientation == 0) {
        m->exif_info.orientation = 1;
    }
    if (m->exif_info.date_time[0] == '\0') {
        set_default_exif_datetime(&m->exif_info);
    }
    esp_muxer_err_t ret = check_cover_fit(m, cover_info->jpeg, cover_info->jpeg_len);
    if (ret != ESP_MUXER_ERR_OK) {
        m->exif_info = old_exif;
        return ret;
    }
    uint8_t *copy = malloc(cover_info->jpeg_len);
    if (copy == NULL) {
        m->exif_info = old_exif;
        return ESP_MUXER_ERR_NO_MEM;
    }
    memcpy(copy, cover_info->jpeg, cover_info->jpeg_len);
    if (m->cover) {
        free(m->cover);
    }
    m->cover = copy;
    m->cover_len = cover_info->jpeg_len;
    m->cover_pts = cover_info->jpeg_pts;
    if (live_photo_check_file(m) != ESP_MUXER_ERR_OK) {
        ESP_LOGE(TAG, "Fail to check file for cover JPEG");
        return ESP_MUXER_ERR_FAIL;
    }
    return ESP_MUXER_ERR_OK;
}

esp_muxer_err_t esp_live_photo_muxer_set_exif_info(esp_muxer_handle_t muxer, const esp_live_photo_exif_info_t *exif_info)
{
    live_photo_muxer_t *m = get_live_photo_muxer(muxer);
    if (m == NULL || exif_info == NULL) {
        ESP_LOGE(TAG, "Invalid argument muxer:%p, exif_info:%p", muxer, exif_info);
        return ESP_MUXER_ERR_INVALID_ARG;
    }
    // Keep user fields apart, they override defaults and cover EXIF whatever the call order is
    memset(&m->user_exif, 0, sizeof(m->user_exif));
    m->user_exif.orientation = exif_info->orientation;
    if (exif_info->make) {
        snprintf(m->user_exif.make, sizeof(m->user_exif.make), "%s", exif_info->make);
    }
    if (exif_info->model) {
        snprintf(m->user_exif.model, sizeof(m->user_exif.model), "%s", exif_info->model);
    }
    if (exif_info->date_time) {
        snprintf(m->user_exif.date_time, sizeof(m->user_exif.date_time), "%s", exif_info->date_time);
    }
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t live_photo_close(esp_muxer_handle_t muxer)
{
    live_photo_muxer_t *m = (live_photo_muxer_t *)muxer;
    esp_muxer_err_t ret = ESP_MUXER_ERR_NOT_FOUND;
    if (m->mp4_muxer) {
        ret = esp_muxer_close(m->mp4_muxer);
        m->mp4_muxer = NULL;
        if (ret != ESP_MUXER_ERR_OK) {
            ESP_LOGE(TAG, "Fail to close MP4 muxer ret:%d", (int)ret);
        } else if (m->cover && m->cover_len) {
            ret = write_cover_with_xmp(m);
            if (ret != ESP_MUXER_ERR_OK) {
                ESP_LOGE(TAG, "Fail to write cover JPEG ret:%d", (int)ret);
            }
        } else {
            // Without cover the file does not start with a JPEG and can not be recognized as live photo
            ESP_LOGE(TAG, "Cover JPEG not set");
            ret = ESP_MUXER_ERR_WRONG_STATE;
        }
    }
    // Always close output file, even when MP4 finalize or cover rewrite failed
    if (m->writer_ctx.ctx) {
        int close_ret = m->writer_ctx.io.on_close(m->writer_ctx.ctx);
        m->writer_ctx.ctx = NULL;
        if (close_ret != 0) {
            ESP_LOGE(TAG, "Fail to close live photo file ret:%d", close_ret);
            if (ret == ESP_MUXER_ERR_OK) {
                ret = ESP_MUXER_ERR_WRITE_DATA;
            }
        }
    }
    if (m->cover) {
        free(m->cover);
        m->cover = NULL;
    }
    free(m);
    return ret;
}

esp_muxer_err_t esp_live_photo_muxer_register(void)
{
    static esp_muxer_reg_info_t s_reg = {
        .open = live_photo_open,
        .add_video_stream = live_photo_add_video_stream,
        .add_audio_stream = live_photo_add_audio_stream,
        .set_writer = live_photo_set_writer,
        .add_video_packet = live_photo_add_video_packet,
        .add_audio_packet = live_photo_add_audio_packet,
        .close = live_photo_close,
    };
    return esp_muxer_reg(ESP_MUXER_TYPE_LIVE_PHOTO, &s_reg);
}

void esp_live_photo_muxer_unregister(void)
{
    esp_muxer_unreg(ESP_MUXER_TYPE_LIVE_PHOTO);
}
