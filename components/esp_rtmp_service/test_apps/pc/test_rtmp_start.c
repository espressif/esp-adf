/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGW(...)
#define ESP_LOGD(...)
typedef int esp_err_t;
enum {
    ESP_OK,
    ESP_ERR_INVALID_STATE,
    ESP_MEDIA_CODEC_H264,
    ESP_MEDIA_CODEC_MJPEG,
    RTMP_STREAM_TYPE_VIDEO,
    RTMP_STREAM_TYPE_AUDIO,
    RTMP_TRACK_AUDIO_ID,
    RTMP_TRACK_VIDEO_ID,
    ESP_MEDIA_TRACK_TYPE_AUDIO,
    ESP_MEDIA_TRACK_TYPE_VIDEO
};
#define ESP_MEDIA_FRAME_FLAG_KEY  2
typedef struct {
    int       track_id, type, flags;
    void     *data;
    size_t    size;
    uint32_t  pts, dts;
} esp_media_frame_t;
typedef struct {
    int  stream_type;
    struct {
        void     *data;
        size_t    size;
        uint32_t  pts;
        bool      key_frame;
    } audio_data, video_data;
} rtmp_src_stream_data_t;
typedef struct {
    void        *mngr;
    atomic_bool  stopping;
    uint8_t     *video_config;
    size_t       video_config_len;
    unsigned     video_codec, drop_count;
    bool         video_wait_key, trust_key_frame;
} rtmp_src_state_t;
typedef struct {
    rtmp_src_state_t  src;
} esp_rtmp_service_t;

static uint8_t config[]  = {0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x0b, 0, 0, 0, 1, 0x68, 1};
static uint8_t picture[] = {0, 0, 0, 1, 0x65, 0x80};
static uint8_t full[sizeof(config) + sizeof(picture)];
static uint8_t delta[] = {0, 0, 1, 0x41, 1};
static unsigned writes;
static int write_result;
static int esp_media_track_write_frame(void *mngr, esp_media_frame_t *f, int timeout)
{
    assert(mngr && !timeout && f->pts == 46025 && f->dts == f->pts);
    assert(f->flags & ESP_MEDIA_FRAME_FLAG_KEY);
    assert(f->size == sizeof(full) && !memcmp(f->data, full, sizeof(full)));
    writes++;
    return write_result;
}
#include "rtmp_src_frames.h"
static esp_rtmp_service_t service;
static int video(void *data, size_t n, bool key)
{
    rtmp_src_stream_data_t d = {
        .stream_type = RTMP_STREAM_TYPE_VIDEO,
        .video_data = {.data = data, .size = n, .pts = data == config ? 0 : 46025, .key_frame = key},
    };
    return src_data_cb(&d, &service);
}

int main(void)
{
    memcpy(full, config, sizeof(config));
    memcpy(full + sizeof(config), picture, sizeof(picture));
    rtmp_src_state_t *s = &service.src;
    s->mngr = &service;
    s->video_codec = ESP_MEDIA_CODEC_H264;
    assert(!video(config, sizeof(config), false));
    atomic_store(&s->stopping, true);
    assert(!video(picture, sizeof(picture), false));
    assert(writes == 0 && s->video_config && !s->drop_count);
    atomic_store(&s->stopping, false);
    assert(!video(delta, sizeof(delta), false));
    assert(writes == 0 && s->video_wait_key && s->video_config);
    assert(!video(full, sizeof(full), false));  // IDR already carries SPS and PPS
    assert(writes == 1 && !s->video_wait_key && !s->video_config);
    assert(!video(config, sizeof(config), true));   // flags cannot turn metadata into a picture
    assert(!video(config, sizeof(config), false));  // replace without leaking
    write_result = ESP_ERR_INVALID_STATE;
    assert(!video(picture, sizeof(picture), false));
    assert(writes == 2 && s->video_wait_key && s->video_config);
    write_result = ESP_OK;
    assert(!video(picture, sizeof(picture), false));  // retry must retain the header
    assert(writes == 3 && !s->video_wait_key && !s->video_config);
    s->trust_key_frame = true;
    assert(!video(config, sizeof(config), false));
    assert(!video(picture, sizeof(picture), false));
    assert(writes == 3);
    assert(!video(picture, sizeof(picture), true));
    assert(writes == 4 && !s->video_config);
    uint8_t avcc[] = {0, 0, 0, 2, 0x65, 0x80};
    s->trust_key_frame = false;
    assert(!video(config, 8, false));
    assert(!video(config + 8, sizeof(config) - 8, true));
    assert(writes == 4);
    assert(!video(picture, sizeof(picture), false));
    assert(writes == 5);
    uint8_t header[] = {0, 0, 0, 4, 0x67, 0x42, 0xc0, 0x0b, 0, 0, 0, 2, 0x68, 1};
    assert(!video(header, sizeof(header), false));
    assert(!video(avcc, sizeof(avcc), false));
    assert(writes == 6 && !s->video_config);
    uint8_t bad[] = {0xff, 0xff, 0xff, 0xff, 0x67, 1};
    assert(!avcc_lengths(bad, sizeof(bad), NULL));
    uint8_t huge[4097] = {0, 0, 0, 1, 0x67};
    assert(video(huge, sizeof(huge), false) == -1 && !s->video_config);
    assert(!video(config, sizeof(config), false));
    clear_video_config(s);  // stop before first IDR
    clear_video_config(s);
}
