/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "esp_live_photo_extractor.h"
#include "esp_mp4_extractor.h"
#include "reg/esp_extractor_reg.h"
#include "reg/mem_pool.h"
#include "esp_log.h"

#define TAG  "LIVE_PHOTO_EXT"

#define LIVE_PHOTO_MP4_POOL_SIZE     (256)
#define LIVE_PHOTO_SCAN_SIZE_MAX     (2048 * 1024)
/* Header bytes read at open to locate XMP, covers EXIF (<= 64 KB) and XMP (<= 64 KB) APP1 segments */
#define LIVE_PHOTO_HEADER_SCAN_SIZE  (128 * 1024)

/**
 * @brief  Live photo extractor instance data
 */
typedef struct {
    uint32_t                mp4_offset;
    uint32_t                jpeg_size;
    uint8_t                *cover_cache;   /*!< Cover JPEG in the output pool after parse.
                                                 Owned here until `esp_live_photo_extractor_read_cover_frame` hands it
                                                 to the caller, or until a media frame read or close releases it */
    esp_extractor_handle_t  mp4_extractor;
} live_photo_extractor_t;

/**
 * @brief  Small window reader over the input cache, used to scan data larger than the scan buffer
 */
typedef struct {
    data_cache_t  *cache;
    uint8_t       *buf;
    uint32_t       size;   /*!< Buffer capacity */
    uint32_t       start;  /*!< File position of `buf[0]` */
    uint32_t       len;    /*!< Valid bytes in `buf` */
} lp_reader_t;

static esp_extractor_err_t live_photo_close(extractor_t *extractor);
static esp_extractor_err_t live_photo_load_cover(extractor_t *extractor);
static void live_photo_release_cover(extractor_t *extractor);

static int lp_reader_byte(lp_reader_t *r, uint32_t pos)
{
    if (pos < r->start || pos - r->start >= r->len) {
        if (data_cache_seek(r->cache, pos) != 0) {
            return -1;
        }
        int rd = data_cache_read(r->cache, r->buf, r->size);
        if (rd <= 0) {
            return -1;
        }
        r->start = pos;
        r->len = (uint32_t)rd;
    }
    return r->buf[pos - r->start];
}

/* Bounded search, `buf` is raw file data without NUL terminator */
static int32_t lp_mem_find(const uint8_t *buf, uint32_t len, uint32_t from, const char *needle)
{
    uint32_t n = (uint32_t)strlen(needle);
    if (n == 0 || len < n) {
        return -1;
    }
    for (uint32_t i = from; i <= len - n; i++) {
        if (buf[i] == (uint8_t)needle[0] && memcmp(buf + i, needle, n) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* Parse offset keys inside XMP packet `[start, end)`, return 0 if not found */
static uint32_t parse_offset_in_xmp_packet(const uint8_t *buf, uint32_t start, uint32_t end)
{
    static const char *keys[] = {
        "MicroVideoOffset=\"", NULL,
        "MotionPhotoOffset=\"", NULL,
        "<Container:Directory>", "Semantic=\"MotionPhoto\"", "Length=\"", NULL};
    for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        int32_t p = (int32_t)start;
        while (keys[i]) {
            if (p >= 0) {
                p = lp_mem_find(buf, end, (uint32_t)p, keys[i]);
                if (p >= 0) {
                    p += (int32_t)strlen(keys[i]);
                }
            }
            i++;
        }
        if (p < 0) {
            continue;
        }
        // Bounded decimal parse instead of `atoi` which may run past the packet
        uint64_t value = 0;
        uint32_t pos = (uint32_t)p;
        while (pos < end && buf[pos] >= '0' && buf[pos] <= '9') {
            value = value * 10 + (buf[pos] - '0');
            if (value > UINT32_MAX) {
                value = 0;
                break;
            }
            pos++;
        }
        if (value > 0) {
            return (uint32_t)value;
        }
    }
    return 0;
}

/**
 * @brief  Get MP4 length counted from file end from XMP metadata
 *
 * @return  Length from file end, 0 if not found
 */
static uint32_t parse_offset_from_xmp(const uint8_t *buf, uint32_t len)
{
    const char smp_start[] = "<x:xmpmeta";
    const char smp_end[] = "</x:xmpmeta>";
    uint32_t pos = 0;
    // Each XMP packet is searched once, keys are only searched inside `<x:xmpmeta>...</x:xmpmeta>`
    while (pos < len) {
        int32_t start = lp_mem_find(buf, len, pos, smp_start);
        if (start < 0) {
            break;
        }
        int32_t end = lp_mem_find(buf, len, (uint32_t)start + sizeof(smp_start) - 1, smp_end);
        if (end < 0) {
            break;
        }
        uint32_t offset = parse_offset_in_xmp_packet(buf, (uint32_t)start, (uint32_t)end);
        if (offset > 0) {
            return offset;
        }
        pos = (uint32_t)end + sizeof(smp_end) - 1;
    }
    return 0;
}

/**
 * @brief  Find JPEG end (position after EOI) within `[0, limit)`
 *
 * @return  JPEG size, 0 if not found
 */
static uint32_t find_jpeg_end(lp_reader_t *r, uint32_t limit)
{
    uint32_t i = 2;
    int b0 = 0;
    int b1 = 0;
    while (i + 1 < limit) {
        if ((b0 = lp_reader_byte(r, i)) < 0) {
            return 0;
        }
        if (b0 != 0xFF) {
            i++;
            continue;
        }
        while (i < limit && (b0 = lp_reader_byte(r, i)) == 0xFF) {
            i++;
        }
        if (i >= limit || b0 < 0) {
            break;
        }

        uint8_t marker = (uint8_t)b0;
        i++;
        if (marker == 0xD9) {  // EOI
            return i;
        }

        if (marker == 0xD8) {  // SOI again
            continue;
        }

        if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            continue;  // RSTn / TEM (no length)
        }

        if (i + 2 > limit) {
            return 0;
        }
        if ((b0 = lp_reader_byte(r, i)) < 0 || (b1 = lp_reader_byte(r, i + 1)) < 0) {
            return 0;
        }
        uint16_t seg_len = (uint16_t)((b0 << 8) | b1);

        if (marker == 0xDA) {  // SOS
            i += seg_len;
            while (i + 1 < limit) {
                if ((b0 = lp_reader_byte(r, i)) < 0) {
                    return 0;
                }
                if (b0 == 0xFF) {
                    if ((b1 = lp_reader_byte(r, i + 1)) < 0) {
                        return 0;
                    }
                    if (b1 == 0x00) {
                        i += 2;
                        continue;
                    }  // stuffed
                    if (b1 == 0xD9) {
                        return i + 2;
                    }
                }
                i++;
            }
            break;
        }

        if (seg_len < 2) {
            return 0;
        }
        i += seg_len;
    }

    return 0;
}

/**
 * @brief  Fallback when metadata is missing: find MP4 `ftyp` box after JPEG end
 *
 * @return  Absolute MP4 offset, 0 if not found
 */
static uint32_t find_mp4_by_ftyp(lp_reader_t *r, uint32_t jpeg_end, uint32_t total)
{
    uint32_t scan_end = total;
    if (total - jpeg_end > LIVE_PHOTO_SCAN_SIZE_MAX) {
        scan_end = jpeg_end + LIVE_PHOTO_SCAN_SIZE_MAX;
    }
    static const uint8_t ftyp[4] = {'f', 't', 'y', 'p'};
    for (uint32_t i = jpeg_end + 4; i + 4 <= scan_end; i++) {
        uint32_t k = 0;
        for (; k < 4; k++) {
            int b = lp_reader_byte(r, i + k);
            if (b < 0) {
                return 0;
            }
            if (b != ftyp[k]) {
                break;
            }
        }
        if (k == 4) {
            return i - 4;
        }
    }
    return 0;
}

static int lp_inner_read(void *buffer, uint32_t size, void *ctx)
{
    extractor_t *extractor = (extractor_t *)ctx;
    return data_cache_read(extractor->cache, buffer, size);
}

static int lp_inner_seek(uint32_t position, void *ctx)
{
    extractor_t *extractor = (extractor_t *)ctx;
    uint32_t mp4_offset = ((live_photo_extractor_t *)extractor->extractor_inst)->mp4_offset;
    return data_cache_seek(extractor->cache, mp4_offset + position);
}

static uint32_t lp_inner_size(void *ctx)
{
    extractor_t *extractor = (extractor_t *)ctx;
    uint32_t mp4_offset = ((live_photo_extractor_t *)extractor->extractor_inst)->mp4_offset;
    uint32_t total = data_cache_get_file_size(extractor->cache);
    if (total <= mp4_offset) {
        return 0;
    }
    return total - mp4_offset;
}

static esp_extractor_err_t live_photo_probe(uint8_t *buffer, uint32_t size, uint32_t *sub_type)
{
    (void)sub_type;
    if (size < 12) {
        return ESP_EXTRACTOR_ERR_NEED_MORE_BUF;
    }
    if (buffer[0] != 0xFF || buffer[1] != 0xD8) {
        return ESP_EXTRACTOR_ERR_FAIL;
    }
    /* JPEG and MJPEG share the SOI marker. Only claim marked Motion Photos during auto-detection.
       Callers selecting LIVE_PHOTO explicitly can still use the JPEG/MP4 fallback in live_photo_locate. */
    if (lp_mem_find(buffer, size, 2, "MotionPhoto") >= 0 || lp_mem_find(buffer, size, 2, "MicroVideo") >= 0) {
        return ESP_EXTRACTOR_ERR_OK;
    }
    return ESP_EXTRACTOR_ERR_FAIL;
}

/**
 * @brief  Locate MP4 start and cover JPEG size
 *
 * @note  Only a small header buffer is used to find the size, and that buffer is released before return.
 *        The cover JPEG itself is copied into the output pool after the MP4 stream is parsed.
 */
static esp_extractor_err_t live_photo_locate(extractor_t *extractor, uint32_t total, uint32_t *mp4_offset,
                                             uint32_t *jpeg_size)
{
    uint32_t probe = total > LIVE_PHOTO_HEADER_SCAN_SIZE ? LIVE_PHOTO_HEADER_SCAN_SIZE : total;
    uint32_t pool_size = mem_pool_get_size(extractor->output_pool);
    if (probe > pool_size) {
        probe = pool_size;
    }
    if (probe < 4) {
        ESP_LOGE(TAG, "File or pool too small extractor:%p", extractor);
        return ESP_EXTRACTOR_ERR_WRONG_HEADER;
    }
    uint8_t *buf = extractor_malloc_output_pool(extractor, probe, NULL);
    if (buf == NULL) {
        ESP_LOGE(TAG, "No memory for live photo extractor:%p", extractor);
        return ESP_EXTRACTOR_ERR_NO_MEM;
    }
    esp_extractor_err_t ret = ESP_EXTRACTOR_ERR_WRONG_HEADER;
    do {
        if (data_cache_seek(extractor->cache, 0) != 0) {
            ret = ESP_EXTRACTOR_ERR_READ;
            break;
        }
        int rd = data_cache_read(extractor->cache, buf, probe);
        if (rd <= 0) {
            ret = ESP_EXTRACTOR_ERR_READ;
            break;
        }
        lp_reader_t reader = {
            .cache = extractor->cache,
            .buf = buf,
            .size = probe,
            .start = 0,
            .len = (uint32_t)rd,
        };
        // XMP gives the MP4 length counted from the file end
        uint32_t mp4_len = parse_offset_from_xmp(buf, (uint32_t)rd);
        if (mp4_len > 0) {
            if (mp4_len >= total) {
                ESP_LOGE(TAG, "Wrong MP4 length %d total size %d extractor:%p", (int)mp4_len, (int)total, extractor);
                break;
            }
            *mp4_offset = total - mp4_len;
            *jpeg_size = find_jpeg_end(&reader, *mp4_offset);
        } else {
            // Fallback returns an absolute file offset, no conversion needed
            *jpeg_size = find_jpeg_end(&reader, total);
            *mp4_offset = *jpeg_size ? find_mp4_by_ftyp(&reader, *jpeg_size, total) : 0;
        }
        if (*jpeg_size == 0) {
            ESP_LOGE(TAG, "Wrong JPEG image extractor:%p", extractor);
            break;
        }
        if (*mp4_offset == 0 || *mp4_offset >= total) {
            ESP_LOGE(TAG, "Wrong MP4 offset or total size is too small extractor:%p", extractor);
            break;
        }
        ret = ESP_EXTRACTOR_ERR_OK;
    } while (0);
    mem_pool_free(extractor->output_pool, buf);
    return ret;
}

static esp_extractor_err_t live_photo_open(extractor_t *extractor, extractor_ctrl_list_t *ctrls)
{
    uint32_t total = data_cache_get_file_size(extractor->cache);
    uint32_t mp4_offset = 0;
    uint32_t jpeg_size = 0;
    esp_extractor_err_t ret = live_photo_locate(extractor, total, &mp4_offset, &jpeg_size);
    if (ret != ESP_EXTRACTOR_ERR_OK) {
        return ret;
    }

    live_photo_extractor_t *inst = calloc(1, sizeof(live_photo_extractor_t));
    if (inst == NULL) {
        ESP_LOGE(TAG, "No memory for live photo extractor:%p", extractor);
        return ESP_EXTRACTOR_ERR_NO_MEM;
    }
    extractor->extractor_inst = inst;
    do {
        inst->mp4_offset = mp4_offset;
        inst->jpeg_size = jpeg_size;

        esp_extractor_config_t mp4_cfg = {
            .type = ESP_EXTRACTOR_TYPE_MP4,
            .extract_mask = extractor->extract_mask,
            .in_read_cb = lp_inner_read,
            .in_seek_cb = lp_inner_seek,
            .in_size_cb = lp_inner_size,
            .in_ctx = extractor,
            .out_pool_size = LIVE_PHOTO_MP4_POOL_SIZE,
            .out_align = 1,
        };
        ret = esp_extractor_open(&mp4_cfg, &inst->mp4_extractor);
        if (ret != ESP_EXTRACTOR_ERR_OK) {
            break;
        }
        // Inner extractor outputs the audio and video frames, so controls set before open must apply to it
        for (extractor_ctrl_list_t *ctrl = ctrls; ctrl; ctrl = ctrl->next) {
            esp_extractor_err_t ctrl_ret = esp_extractor_ctrl(inst->mp4_extractor, ctrl->ctrl_type, ctrl->ctrl,
                                                              ctrl->ctrl_size);
            if (ctrl_ret != ESP_EXTRACTOR_ERR_OK) {
                ESP_LOGW(TAG, "Fail to apply control %x to MP4 extractor ret:%d", (int)ctrl->ctrl_type, (int)ctrl_ret);
            }
        }
        // Reuse memory pool for MP4
        extractor_t *inner = (extractor_t *)inst->mp4_extractor;
        if (inner->output_pool) {
            mem_pool_destroy(inner->output_pool);
        }
        inner->output_pool = extractor->output_pool;

        data_cache_seek(extractor->cache, mp4_offset);
        ret = esp_extractor_parse_stream(inst->mp4_extractor);
        if (ret != ESP_EXTRACTOR_ERR_OK) {
            inner->output_pool = NULL;
            break;
        }
        // Cover is ready when parse returns, so the caller can take it with no extra file read
        ret = live_photo_load_cover(extractor);
        if (ret != ESP_EXTRACTOR_ERR_OK) {
            inner->output_pool = NULL;
            break;
        }
        return ESP_EXTRACTOR_ERR_OK;
    } while (0);
    live_photo_close(extractor);
    return ESP_EXTRACTOR_ERR_FAIL;
}

static esp_extractor_err_t live_photo_extra_ctrl(extractor_t *extractor, esp_extractor_ctrl_type_t ctrl_type,
                                                 void *ctrl, int ctrl_size)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    if (inst == NULL || inst->mp4_extractor == NULL) {
        return ESP_EXTRACTOR_ERR_INV_ARG;
    }
    // Forward to inner MP4 extractor which owns stream parsing and frame output
    return esp_extractor_ctrl(inst->mp4_extractor, ctrl_type, ctrl, ctrl_size);
}

static esp_extractor_err_t live_photo_get_stream_num(extractor_t *extractor, esp_extractor_stream_type_t stream_type,
                                                     uint16_t *stream_num)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    return esp_extractor_get_stream_num(inst->mp4_extractor, stream_type, stream_num);
}

static esp_extractor_err_t live_photo_get_stream_info(extractor_t *extractor, esp_extractor_stream_type_t stream_type,
                                                      uint16_t stream_idx, esp_extractor_stream_info_t *info)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    return esp_extractor_get_stream_info(inst->mp4_extractor, stream_type, stream_idx, info);
}

static esp_extractor_err_t live_photo_enable_stream(extractor_t *extractor, esp_extractor_stream_type_t stream_type,
                                                    uint16_t stream_idx, bool enable)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    return esp_extractor_enable_stream(inst->mp4_extractor, stream_type, stream_idx, enable);
}

static esp_extractor_err_t live_photo_read_frame(extractor_t *extractor, esp_extractor_frame_info_t *frame_info)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    // The cover holds pool memory only until the caller takes it. A media frame needs that memory, so release it here.
    live_photo_release_cover(extractor);
    return esp_extractor_read_frame(inst->mp4_extractor, frame_info);
}

static esp_extractor_err_t live_photo_seek(extractor_t *extractor, uint32_t time)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    return esp_extractor_seek(inst->mp4_extractor, time);
}

static esp_extractor_err_t live_photo_close(extractor_t *extractor)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    if (inst == NULL) {
        return ESP_EXTRACTOR_ERR_INV_ARG;
    }
    // Cover still owned here was never taken by the caller
    live_photo_release_cover(extractor);
    if (inst->mp4_extractor) {
        extractor_t *inner = (extractor_t *)inst->mp4_extractor;
        // Set pool to NULL avoid double free
        if (inner->output_pool == extractor->output_pool) {
            inner->output_pool = NULL;
        }
        esp_extractor_close(inst->mp4_extractor);
    }
    free(inst);
    extractor->extractor_inst = NULL;
    return ESP_EXTRACTOR_ERR_OK;
}

esp_extractor_err_t esp_live_photo_extractor_read_cover_frame(esp_extractor_handle_t extractor,
                                                              esp_extractor_frame_info_t *cover)
{
    if (extractor == NULL || cover == NULL) {
        ESP_LOGE(TAG, "Invalid argument extractor:%p cover:%p", extractor, cover);
        return ESP_EXTRACTOR_ERR_INV_ARG;
    }
    extractor_t *base = (extractor_t *)extractor;
    if (base->type != ESP_EXTRACTOR_TYPE_LIVE_PHOTO || base->extractor_inst == NULL) {
        ESP_LOGE(TAG, "Invalid extractor type or instance extractor:%p base:%p", extractor, base);
        return ESP_EXTRACTOR_ERR_INV_ARG;
    }
    live_photo_extractor_t *inst = (live_photo_extractor_t *)base->extractor_inst;
    if (inst->jpeg_size == 0) {
        ESP_LOGE(TAG, "Cover JPEG not found extractor:%p", extractor);
        return ESP_EXTRACTOR_ERR_NOT_FOUND;
    }
    // Parsed cover is already in the pool. Hand that buffer over, do not copy or read it again.
    if (inst->cover_cache == NULL) {
        esp_extractor_err_t load_ret = live_photo_load_cover(base);
        if (load_ret != ESP_EXTRACTOR_ERR_OK) {
            return load_ret;
        }
    }
    cover->frame_buffer = inst->cover_cache;
    cover->frame_size = inst->jpeg_size;
    inst->cover_cache = NULL;
    return ESP_EXTRACTOR_ERR_OK;
}

/**
 * @brief  Copy the cover JPEG into the output pool
 *
 * @note  Parse does this once. `esp_live_photo_extractor_read_cover_frame` then returns `cover_cache`
 *        with no second copy. A media-frame read or close frees it when the caller has not taken it.
 *        This runs again only when the caller asks for the cover after that release.
 */
static esp_extractor_err_t live_photo_load_cover(extractor_t *extractor)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    if (inst->cover_cache) {
        return ESP_EXTRACTOR_ERR_OK;
    }
    uint8_t *buf = extractor_malloc_output_pool(extractor, inst->jpeg_size, NULL);
    if (buf == NULL) {
        ESP_LOGE(TAG, "No pool memory for cover extractor:%p", extractor);
        return ESP_EXTRACTOR_ERR_NO_MEM;
    }
    // Keep the inner MP4 read position whatever the result is
    uint32_t pos = data_cache_get_position(extractor->cache);
    esp_extractor_err_t ret = ESP_EXTRACTOR_ERR_OK;
    if (data_cache_seek(extractor->cache, 0) != 0) {
        ESP_LOGE(TAG, "Fail to seek cache extractor:%p", extractor);
        ret = ESP_EXTRACTOR_ERR_READ;
    } else {
        uint32_t got = 0;
        while (got < inst->jpeg_size) {
            int rd = data_cache_read(extractor->cache, buf + got, inst->jpeg_size - got);
            if (rd <= 0) {
                break;
            }
            got += (uint32_t)rd;
        }
        if (got != inst->jpeg_size) {
            ESP_LOGE(TAG, "Fail to read cover %d/%d extractor:%p", (int)got, (int)inst->jpeg_size, extractor);
            ret = ESP_EXTRACTOR_ERR_READ;
        }
    }
    if (data_cache_seek(extractor->cache, pos) != 0) {
        ESP_LOGE(TAG, "Fail to restore cache position extractor:%p", extractor);
        if (ret == ESP_EXTRACTOR_ERR_OK) {
            ret = ESP_EXTRACTOR_ERR_READ;
        }
    }
    if (ret != ESP_EXTRACTOR_ERR_OK) {
        mem_pool_free(extractor->output_pool, buf);
        return ret;
    }
    inst->cover_cache = buf;
    return ESP_EXTRACTOR_ERR_OK;
}

static void live_photo_release_cover(extractor_t *extractor)
{
    live_photo_extractor_t *inst = (live_photo_extractor_t *)extractor->extractor_inst;
    if (inst == NULL || inst->cover_cache == NULL) {
        return;
    }
    mem_pool_free(extractor->output_pool, inst->cover_cache);
    inst->cover_cache = NULL;
}

esp_extractor_err_t esp_live_photo_extractor_register(void)
{
    static const extractor_reg_info_t s_reg = {
        .probe = live_photo_probe,
        .open = live_photo_open,
        .extra_ctrl = live_photo_extra_ctrl,
        .get_stream_num = live_photo_get_stream_num,
        .get_stream_info = live_photo_get_stream_info,
        .enable_stream = live_photo_enable_stream,
        .read_frame = live_photo_read_frame,
        .seek = live_photo_seek,
        .close = live_photo_close,
    };
    return esp_extractor_register(ESP_EXTRACTOR_TYPE_LIVE_PHOTO, &s_reg);
}

esp_extractor_err_t esp_live_photo_extractor_unregister(void)
{
    return esp_extractor_unregister(ESP_EXTRACTOR_TYPE_LIVE_PHOTO);
}
