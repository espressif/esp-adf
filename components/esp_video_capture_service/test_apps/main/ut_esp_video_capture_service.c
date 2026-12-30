/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "unity.h"

#include "capture_fake_aud_src.h"
#include "capture_fake_vid_src.h"
#include "esp_capture_service_ops.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_muxer.h"
#include "esp_service.h"
#include "esp_video_capture_service.h"
#include "esp_video_capture_service_setup.h"

#define TEST_VIDEO_W     64
#define TEST_VIDEO_H     48
#define TEST_VIDEO_FPS   10
#define TEST_AUDIO_RATE  16000
#define TEST_AUDIO_BITS  16
#define TEST_AUDIO_CH    1
#define TEST_TIMEOUT_MS  1000

void esp_video_capture_service_ut_force_link(void)  { }

typedef struct {
    uint32_t          open_count;
    uint32_t          close_count;
    atomic_uint       audio_packets;
    atomic_uint       video_packets;
    uint32_t          bytes;
    esp_muxer_type_t  last_type;
} fake_muxer_stats_t;

typedef struct {
    esp_muxer_type_t  type;
} fake_muxer_t;

static fake_muxer_stats_t s_muxer_stats;

static esp_muxer_handle_t fake_muxer_open(esp_muxer_config_t *cfg, uint32_t size)
{
    (void)size;
    fake_muxer_t *muxer = calloc(1, sizeof(*muxer));
    TEST_ASSERT_NOT_NULL(muxer);
    muxer->type = cfg->muxer_type;
    s_muxer_stats.open_count++;
    s_muxer_stats.last_type = cfg->muxer_type;
    return muxer;
}

static esp_muxer_err_t fake_muxer_add_video_stream(esp_muxer_handle_t muxer,
                                                   esp_muxer_video_stream_info_t *info, int *stream_index)
{
    (void)muxer;
    (void)info;
    *stream_index = 0;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t fake_muxer_add_audio_stream(esp_muxer_handle_t muxer,
                                                   esp_muxer_audio_stream_info_t *info, int *stream_index)
{
    (void)muxer;
    (void)info;
    *stream_index = 1;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t fake_muxer_set_writer(esp_muxer_handle_t muxer, esp_muxer_file_writer_t *writer)
{
    (void)muxer;
    (void)writer;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t fake_muxer_add_video_packet(esp_muxer_handle_t handle, int stream_index,
                                                   esp_muxer_video_packet_t *packet)
{
    (void)handle;
    (void)stream_index;
    s_muxer_stats.video_packets++;
    s_muxer_stats.bytes += packet->len;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t fake_muxer_add_audio_packet(esp_muxer_handle_t handle, int stream_index,
                                                   esp_muxer_audio_packet_t *packet)
{
    (void)handle;
    (void)stream_index;
    s_muxer_stats.audio_packets++;
    s_muxer_stats.bytes += packet->len;
    return ESP_MUXER_ERR_OK;
}

static esp_muxer_err_t fake_muxer_close(esp_muxer_handle_t handle)
{
    free(handle);
    s_muxer_stats.close_count++;
    return ESP_MUXER_ERR_OK;
}

static void register_fake_muxers(void)
{
    memset(&s_muxer_stats, 0, sizeof(s_muxer_stats));
    esp_muxer_reg_info_t reg = {
        .open = fake_muxer_open,
        .add_video_stream = fake_muxer_add_video_stream,
        .add_audio_stream = fake_muxer_add_audio_stream,
        .set_writer = fake_muxer_set_writer,
        .add_video_packet = fake_muxer_add_video_packet,
        .add_audio_packet = fake_muxer_add_audio_packet,
        .close = fake_muxer_close,
    };
    esp_muxer_unreg(ESP_MUXER_TYPE_MP4);
    TEST_ASSERT_EQUAL(ESP_MUXER_ERR_OK, esp_muxer_reg(ESP_MUXER_TYPE_MP4, &reg));
}

static void unregister_fake_muxers(void)
{
    esp_muxer_unreg(ESP_MUXER_TYPE_MP4);
}

static esp_capture_service_t *create_capture(uint16_t max_stream_num)
{
    esp_capture_service_t *capture = NULL;
    esp_video_capture_service_cfg_t cfg = {
        .service_name = "video-rec-ut",
        .max_stream_num = max_stream_num,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_create(&cfg, &capture));
    return capture;
}

static esp_capture_audio_src_if_t *new_fake_audio_src(void)
{
    esp_capture_audio_src_if_t *audio = esp_capture_new_audio_fake_src();
    TEST_ASSERT_NOT_NULL(audio);
    return audio;
}

static esp_capture_video_src_if_t *new_fake_video_src(void)
{
    esp_capture_video_src_if_t *video = esp_capture_new_video_fake_src(3);
    TEST_ASSERT_NOT_NULL(video);
    return video;
}

static void destroy_capture_and_srcs(esp_capture_service_t *capture,
                                     esp_capture_audio_src_if_t *audio,
                                     esp_capture_video_src_if_t *video)
{
    if (capture != NULL) {
        esp_service_stop(ESP_SERVICE_BASE(capture));
        esp_capture_service_destroy(capture);
    }
    free(audio);
    free(video);
    vTaskDelay(pdMS_TO_TICKS(100));
}

static esp_video_capture_service_setup_t make_setup_cfg(esp_capture_video_src_if_t *video_src,
                                                        esp_capture_audio_src_if_t *audio_src,
                                                        uint16_t stream_num)
{
    esp_video_capture_service_setup_t cfg = {
        .video_src = video_src,
        .audio_src = audio_src,
        .stream_num = stream_num,
    };
    for (uint16_t i = 0; i < stream_num; i++) {
        cfg.streams[i] = (esp_video_capture_service_stream_cfg_t) {
            .enabled = true,
            .video_info = {
                .codec = ESP_CAPTURE_FMT_ID_RGB565,
                .width = TEST_VIDEO_W,
                .height = TEST_VIDEO_H,
                .fps = TEST_VIDEO_FPS,
            },
            .muxer_info = {
                .muxer_type = ESP_CAPTURE_SERVICE_MUXER_NONE,
            },
        };
        if (audio_src != NULL) {
            cfg.streams[i].audio_info = (esp_media_audio_info_t) {
                .codec = ESP_CAPTURE_FMT_ID_PCM,
                .sample_rate = TEST_AUDIO_RATE,
                .bits_per_sample = TEST_AUDIO_BITS,
                .channel = TEST_AUDIO_CH,
            };
        }
    }
    return cfg;
}

static void acquire_frame(const esp_media_provider_t *provider, esp_media_track_type_t type)
{
    esp_media_frame_t frame = {
        .type = type,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(provider, &frame, TEST_TIMEOUT_MS));
    TEST_ASSERT_EQUAL(type, frame.type);
    TEST_ASSERT_NOT_NULL(frame.data);
    TEST_ASSERT_GREATER_THAN(0, frame.size);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(provider, &frame));
}

static void drain_streams(esp_capture_service_t *capture, uint16_t stream_num)
{
    for (esp_media_stream_id_t stream = 0; stream < stream_num; stream++) {
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        };
        while (esp_capture_service_acquire_frame(capture, stream, &frame, 0) == ESP_OK) {
            esp_capture_service_release_frame(capture, stream, &frame);
        }
        frame.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
        while (esp_capture_service_acquire_frame(capture, stream, &frame, 0) == ESP_OK) {
            esp_capture_service_release_frame(capture, stream, &frame);
        }
    }
    vTaskDelay(pdMS_TO_TICKS(20));
}

/* The fake source fills its last buffer with 0xff, so a white pixel only proves the overlay when the
   bottom-right pixel, which lies outside the top-left overlay region, is not white as well. */
static bool frame_is_fully_lit(const esp_media_frame_t *frame)
{
    const uint16_t *pixels = (const uint16_t *)frame->data;
    uint32_t pixel_num = frame->size / sizeof(uint16_t);
    return pixel_num > 0 && pixels[pixel_num - 1] == 0xffff;
}

static bool frame_has_white_pixel(const esp_media_frame_t *frame)
{
    if (frame_is_fully_lit(frame)) {
        return false;
    }
    const uint16_t *pixels = (const uint16_t *)frame->data;
    uint32_t pixel_num = frame->size / sizeof(uint16_t);
    for (uint32_t i = 0; i < pixel_num; i++) {
        if (pixels[i] == 0xffff) {
            return true;
        }
    }
    return false;
}

TEST_CASE("video rec service create validates board discovery path", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_create(NULL, &capture));
    TEST_ASSERT_NOT_NULL(capture);
    esp_capture_service_destroy(capture);
}

TEST_CASE("video rec service create bounds max_stream_num", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = NULL;
    esp_video_capture_service_cfg_t cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM + 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_video_capture_service_create(&cfg, &capture));
    TEST_ASSERT_NULL(capture);

    /* Default max_stream_num is 1: a dual-stream apply is rejected up front with a clear error */
    cfg.max_stream_num = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_create(&cfg, &capture));
    TEST_ASSERT_NOT_NULL(capture);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 2);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_video_capture_service_apply_setup(capture, &setup_cfg));
    setup_cfg.stream_num = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));
    destroy_capture_and_srcs(capture, NULL, video);
}

TEST_CASE("video-only capture streams RGB frames without a board ADC", "[esp_video_capture_service]")
{
    esp_video_capture_service_cfg_t cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
    cfg.video_only = true;
    cfg.audio_dev_name = "missing_adc";
    esp_capture_service_t *capture = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_create(&cfg, &capture));
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup = make_setup_cfg(video, NULL, 1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup));
    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, 0, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    acquire_frame(&provider, ESP_MEDIA_TRACK_TYPE_VIDEO);
    destroy_capture_and_srcs(capture, NULL, video);
}

TEST_CASE("video rec setup streams dual streams", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(2);
    esp_capture_audio_src_if_t *audio = new_fake_audio_src();
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, audio, 2);
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t first = {0};
    esp_media_provider_t second = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &first));
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, 1, &second));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    acquire_frame(&first, ESP_MEDIA_TRACK_TYPE_VIDEO);
    acquire_frame(&first, ESP_MEDIA_TRACK_TYPE_AUDIO);
    acquire_frame(&second, ESP_MEDIA_TRACK_TYPE_VIDEO);
    acquire_frame(&second, ESP_MEDIA_TRACK_TYPE_AUDIO);
    destroy_capture_and_srcs(capture, audio, video);
}

TEST_CASE("video rec setup supports disabled stream", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(2);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 2);
    setup_cfg.streams[1].enabled = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t provider = {0};
    esp_media_provider_t disabled = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, 1, &disabled));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    acquire_frame(&provider, ESP_MEDIA_TRACK_TYPE_VIDEO);

    int disabled_frames = 0;
    for (int i = 0; i < 10; i++) {
        esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
        while (esp_media_provider_acquire_frame(&disabled, &frame, 0) == ESP_OK) {
            disabled_frames++;
            esp_media_provider_release_frame(&disabled, &frame);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    TEST_ASSERT_EQUAL(0, disabled_frames);
    destroy_capture_and_srcs(capture, NULL, video);
}

TEST_CASE("video rec setup honors audio fixed sample rate", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_audio_src_if_t *audio = new_fake_audio_src();
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, audio, 1);
    setup_cfg.fixed_src_sample_rate = TEST_AUDIO_RATE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    acquire_frame(&provider, ESP_MEDIA_TRACK_TYPE_VIDEO);
    acquire_frame(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO);
    destroy_capture_and_srcs(capture, audio, video);
}

TEST_CASE("video rec setup supports manual record trigger", "[esp_video_capture_service]")
{
    register_fake_muxers();
    esp_capture_service_t *capture = create_capture(2);
    esp_capture_audio_src_if_t *audio = new_fake_audio_src();
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, audio, 2);
    setup_cfg.streams[0].muxer_info = (esp_capture_service_muxer_cfg_t) {
        .muxer_type = ESP_MUXER_TYPE_MP4,
        .storage_dir = "/fake",
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_start_record(capture, ESP_MEDIA_DEFAULT_STREAM));
    // Both sinks share the source buffers. An unread sink can stall the recording stream.
    TickType_t start = xTaskGetTickCount();
    while ((!s_muxer_stats.video_packets || !s_muxer_stats.audio_packets) &&
           xTaskGetTickCount() - start < pdMS_TO_TICKS(TEST_TIMEOUT_MS)) {
        drain_streams(capture, setup_cfg.stream_num);
    }
    esp_err_t ret = esp_capture_service_stop_record(capture, ESP_MEDIA_DEFAULT_STREAM);
    destroy_capture_and_srcs(capture, audio, video);
    unregister_fake_muxers();
    TEST_ASSERT_EQUAL(ESP_OK, ret);
    TEST_ASSERT_GREATER_THAN(0, s_muxer_stats.open_count);
    TEST_ASSERT_EQUAL(ESP_MUXER_TYPE_MP4, s_muxer_stats.last_type);
    TEST_ASSERT_GREATER_THAN(0, s_muxer_stats.video_packets);
    TEST_ASSERT_GREATER_THAN(0, s_muxer_stats.audio_packets);
    TEST_ASSERT_GREATER_THAN(0, s_muxer_stats.bytes);
}

TEST_CASE("video rec setup supports one shot wrapper", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_one_shot(capture, ESP_MEDIA_DEFAULT_STREAM));
    acquire_frame(&provider, ESP_MEDIA_TRACK_TYPE_VIDEO);
    destroy_capture_and_srcs(capture, NULL, video);
}

TEST_CASE("video rec setup supports text overlay", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 1);
    setup_cfg.overlay = (esp_video_capture_service_overlay_cfg_t) {
        .enabled = true,
        .show_camera_type = true,
        .show_datetime = true,
        .camera_type = "Espressif",
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, true));
    bool found_overlay = false;
    for (uint8_t i = 0; i < 5 && !found_overlay; i++) {
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(&provider, &frame, TEST_TIMEOUT_MS));
        TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, frame.type);
        TEST_ASSERT_NOT_NULL(frame.data);
        found_overlay = frame_has_white_pixel(&frame);
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(&provider, &frame));
    }
    TEST_ASSERT_TRUE(found_overlay);
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, false));
    destroy_capture_and_srcs(capture, NULL, video);
}

static bool provider_shows_overlay(const esp_media_provider_t *provider, uint8_t rounds)
{
    bool found_overlay = false;
    for (uint8_t i = 0; i < rounds; i++) {
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(provider, &frame, TEST_TIMEOUT_MS));
        TEST_ASSERT_NOT_NULL(frame.data);
        found_overlay = found_overlay || frame_has_white_pixel(&frame);
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(provider, &frame));
    }
    return found_overlay;
}

TEST_CASE("video rec rejected apply keeps attached overlay", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 1);
    setup_cfg.overlay = (esp_video_capture_service_overlay_cfg_t) {
        .enabled = true,
        .show_camera_type = true,
        .show_datetime = true,
        .camera_type = "Espressif",
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));

    /* Apply while running is rejected; the overlay still attached to the running sink must survive */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_video_capture_service_apply_setup(capture, &setup_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, true));
    TEST_ASSERT_TRUE(provider_shows_overlay(&provider, 10));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, false));

    /* Stopped, but more streams than max_stream_num: rejected before teardown, old capture stays configured */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(capture)));
    esp_video_capture_service_setup_t bad_cfg = make_setup_cfg(video, NULL, 2);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_video_capture_service_apply_setup(capture, &bad_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, true));
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    TEST_ASSERT_TRUE(provider_shows_overlay(&provider, 10));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, false));
    destroy_capture_and_srcs(capture, NULL, video);
}

TEST_CASE("video rec invalid overlay setup is rejected before reconfigure", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 1);
    setup_cfg.overlay = (esp_video_capture_service_overlay_cfg_t) {
        .enabled = true,
        .show_camera_type = true,
        .show_datetime = true,
        .camera_type = "Espressif",
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));

    /* Overlay requested but its only video stream is disabled: must fail before the capture is rebuilt */
    esp_video_capture_service_setup_t bad_cfg = setup_cfg;
    bad_cfg.streams[0].enabled = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_video_capture_service_apply_setup(capture, &bad_cfg));

    /* The previous configuration, including its overlay, is still in place */
    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, true));
    TEST_ASSERT_TRUE(provider_shows_overlay(&provider, 10));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, false));
    destroy_capture_and_srcs(capture, NULL, video);
}

static int first_white_row(const esp_media_frame_t *frame)
{
    const uint16_t *pixels = (const uint16_t *)frame->data;
    uint32_t pixel_num = frame->size / sizeof(uint16_t);
    for (uint32_t i = 0; i < pixel_num; i++) {
        if (pixels[i] == 0xffff) {
            return (int)(i / TEST_VIDEO_W);
        }
    }
    return -1;
}

static int fresh_frame_first_white_row(esp_capture_service_t *capture, const esp_media_provider_t *provider)
{
    drain_streams(capture, 1);
    for (uint8_t i = 0; i < 6; i++) {
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(provider, &frame, TEST_TIMEOUT_MS));
        TEST_ASSERT_NOT_NULL(frame.data);
        bool fully_lit = frame_is_fully_lit(&frame);
        int row = first_white_row(&frame);
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(provider, &frame));
        /* Skip the all-white fake source buffer; its row 0 says nothing about the overlay */
        if (!fully_lit) {
            return row;
        }
    }
    TEST_FAIL_MESSAGE("No fake source frame without full white fill");
    return -1;
}

TEST_CASE("video rec overlay redraw keeps camera type after caller buffer is gone", "[esp_video_capture_service]")
{
    esp_capture_service_t *capture = create_capture(1);
    esp_capture_video_src_if_t *video = new_fake_video_src();
    /* Caller-owned buffer, like the cJSON string used by the MCP apply_setup tool */
    char *camera_type = strdup("WWWWWWWW");
    TEST_ASSERT_NOT_NULL(camera_type);
    esp_video_capture_service_setup_t setup_cfg = make_setup_cfg(video, NULL, 1);
    setup_cfg.overlay = (esp_video_capture_service_overlay_cfg_t) {
        .enabled = true,
        .show_camera_type = true,
        .show_datetime = true,
        .camera_type = camera_type,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_apply_setup(capture, &setup_cfg));
    /* Invalidate the caller string once apply returned (kept allocated so the old code reads "" deterministically) */
    memset(camera_type, 0, strlen(camera_type));

    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_capture_service_get_provider(capture, ESP_MEDIA_DEFAULT_STREAM, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(capture)));
    int camera_row = fresh_frame_first_white_row(capture, &provider);
    TEST_ASSERT_GREATER_OR_EQUAL(0, camera_row);

    /* Let the redraw task repaint at least twice; the camera type line must still be drawn on top */
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, true));
    vTaskDelay(pdMS_TO_TICKS(2000));
    TEST_ASSERT_EQUAL(camera_row, fresh_frame_first_white_row(capture, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_overlay_enable_redraw(capture, false));
    destroy_capture_and_srcs(capture, NULL, video);
    free(camera_type);
}
