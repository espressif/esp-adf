/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#define RTMP_SRC_DROP_LOG_INTERVAL  (64)

/* Normalise length-prefixed input to the decoder's Annex B format. Validate
 * the entire buffer before allocating, including the last partial length. */
#define H264_IDR         (1U << 5)
#define H264_PARAMETERS  ((1U << 7) | (1U << 8))
#define H264_SLICES      0x3eU
#define H264_MAX_CONFIG  4096

/**
 * @brief  Borrowed pointers to the latest SPS and PPS NAL units without start codes
 */
typedef struct {
    const uint8_t *nal[2];  /*!< SPS and PPS payload pointers */
    size_t         len[2];  /*!< SPS and PPS payload byte lengths */
} h264_config_t;

static bool avcc_lengths(const uint8_t *data, size_t size, uint8_t *out)
{
    size_t pos = 0;
    while (size - pos >= 5) {
        uint32_t n = ((uint32_t)data[pos] << 24) | ((uint32_t)data[pos + 1] << 16) |
                     ((uint32_t)data[pos + 2] << 8) | data[pos + 3];
        if (!n || n > size - pos - 4) {
            return false;
        }
        if (out) {
            memcpy(out + pos, "\0\0\0\1", 4);
            memcpy(out + pos + 4, data + pos + 4, n);
        }
        pos += 4 + n;
    }
    return pos == size && pos != 0;
}

static uint32_t scan_nals(const uint8_t *data, size_t size, h264_config_t *sets)
{
    uint32_t types = 0;
    size_t start = size;
    for (size_t i = 0; i <= size; ++i) {
        if (i < size && (size - i < 4 || data[i] || data[i + 1] || data[i + 2] != 1)) {
            continue;
        }
        if (start < i) {
            size_t end = i;
            if (i < size && !data[i - 1]) {
                --end;
            }
            unsigned type = data[start] & 31;
            types |= 1U << type;
            if (type == 7 || type == 8) {
                sets->nal[type - 7] = data + start;
                sets->len[type - 7] = end - start;
            }
        }
        start = i + 3;
        i += 2;
    }
    return types;
}

static void clear_video_config(rtmp_src_state_t *src)
{
    free(src->video_config);
    src->video_config = NULL;
    src->video_config_len = 0;
}

static size_t copy_sets(uint8_t *out, const h264_config_t *sets, unsigned skip)
{
    size_t pos = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (sets->len[i] && !(skip & (1U << (7 + i)))) {
            if (out) {
                memcpy(out + pos, "\0\0\0\1", 4);
                memcpy(out + pos + 4, sets->nal[i], sets->len[i]);
            }
            pos += 4 + sets->len[i];
        }
    }
    return pos;
}

// Return 1 for a picture, 0 for a buffered header, -1 on error.
// Only the callback owns the temporary converted or joined picture.
static int prepare_h264(rtmp_src_state_t *src, esp_media_frame_t *frame, uint8_t **joined)
{
    if (avcc_lengths(frame->data, frame->size, NULL)) {
        *joined = malloc(frame->size);
        if (!*joined) {
            return -1;
        }
        avcc_lengths(frame->data, frame->size, *joined);
        frame->data = *joined;
    }
    h264_config_t sets = {0};
    if (src->video_config) {
        scan_nals(src->video_config, src->video_config_len, &sets);
    }
    uint32_t types = scan_nals(frame->data, frame->size, &sets);
    if ((types & H264_PARAMETERS) && !(types & H264_SLICES)) {
        src->video_wait_key = true;
        size_t n = copy_sets(NULL, &sets, 0);
        uint8_t *config = n && n <= H264_MAX_CONFIG ? malloc(n) : NULL;
        if (!config) {
            clear_video_config(src);
            return -1;
        }
        copy_sets(config, &sets, 0);
        clear_video_config(src);
        src->video_config = config;
        src->video_config_len = n;
        return 0;
    }
    if (!src->trust_key_frame && (types & H264_IDR)) {
        frame->flags |= ESP_MEDIA_FRAME_FLAG_KEY;
    }
    if (src->video_config && (frame->flags & ESP_MEDIA_FRAME_FLAG_KEY)) {
        size_t n = copy_sets(NULL, &sets, types);
        if (n) {
            uint8_t *out = frame->size <= SIZE_MAX - n ? malloc(n + frame->size) : NULL;
            if (!out) {
                return -1;
            }
            copy_sets(out, &sets, types);
            memcpy(out + n, frame->data, frame->size);
            free(*joined);
            *joined = frame->data = out;
            frame->size += n;
        }
    }
    return 1;
}

static int src_data_cb(rtmp_src_stream_data_t *stream_data, void *ctx)
{
    esp_rtmp_service_t *service = (esp_rtmp_service_t *)ctx;
    if (service == NULL || service->src.mngr == NULL || stream_data == NULL) {
        return -1;
    }
    if (atomic_load(&service->src.stopping)) {
        return 0;
    }

    esp_media_frame_t frame = {0};
    if (stream_data->stream_type == RTMP_STREAM_TYPE_AUDIO) {
        frame.track_id = RTMP_TRACK_AUDIO_ID;
        frame.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
        frame.data = stream_data->audio_data.data;
        frame.size = stream_data->audio_data.size;
        frame.pts = stream_data->audio_data.pts;
        frame.dts = frame.pts;
    } else if (stream_data->stream_type == RTMP_STREAM_TYPE_VIDEO) {
        frame.track_id = RTMP_TRACK_VIDEO_ID;
        frame.type = ESP_MEDIA_TRACK_TYPE_VIDEO;
        frame.data = stream_data->video_data.data;
        frame.size = stream_data->video_data.size;
        frame.pts = stream_data->video_data.pts;
        frame.dts = frame.pts;
        frame.flags = stream_data->video_data.key_frame ? ESP_MEDIA_FRAME_FLAG_KEY : 0;
    } else {
        return -1;
    }

    /* EOS / empty payload from lib during teardown — ignore. */
    if (frame.size == 0 || frame.data == NULL) {
        return 0;
    }

    bool is_video = frame.type == ESP_MEDIA_TRACK_TYPE_VIDEO;
    uint8_t *joined = NULL;
    if (is_video && service->src.video_codec == ESP_MEDIA_CODEC_H264) {
        int result = prepare_h264(&service->src, &frame, &joined);
        if (result <= 0) {
            free(joined);
            return result;
        }
    } else if (is_video && !service->src.trust_key_frame && service->src.video_codec == ESP_MEDIA_CODEC_MJPEG) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_KEY;
    }
    if (is_video && service->src.video_wait_key) {
        /* A previous video frame was dropped: delivering dependent frames would
         * corrupt decoding until the next key frame, so resync on it */
        if ((frame.flags & ESP_MEDIA_FRAME_FLAG_KEY) == 0) {
            service->src.drop_count++;
            free(joined);
            return 0;
        }
        service->src.video_wait_key = false;
    }

    if (atomic_load(&service->src.stopping)) {
        free(joined);
        return 0;
    }
    esp_err_t wret = esp_media_track_write_frame(service->src.mngr, &frame, 0);
    free(joined);
    if (wret == ESP_OK && is_video && service->src.video_config) {
        clear_video_config(&service->src);
    }
    if (wret != ESP_OK) {
        service->src.drop_count++;
        if (is_video) {
            service->src.video_wait_key = true;
        }
        if (wret != ESP_ERR_INVALID_STATE && (service->src.drop_count % RTMP_SRC_DROP_LOG_INTERVAL) == 1) {
            ESP_LOGW(TAG, "Drop frame type:%d size:%u ret:%s, total dropped:%u",
                     (int)frame.type, (unsigned)frame.size, esp_err_to_name(wret),
                     (unsigned)service->src.drop_count);
        } else {
            ESP_LOGD(TAG, "Drop frame type:%d size:%u ret:%s",
                     (int)frame.type, (unsigned)frame.size, esp_err_to_name(wret));
        }
    }
    return 0;
}
