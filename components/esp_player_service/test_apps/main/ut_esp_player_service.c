/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_fourcc.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_media_track.h"
#include "esp_media_track_mngr.h"
#include "esp_playlist.h"
#include "unity.h"
#include "unity_test_utils_memory.h"

#include "esp_player_service.h"
#include "esp_player_service_playback.h"
#include "esp_player_service_setup.h"
#include "internal/esp_player_service_subclass.h"

#include "player_fake_wav.h"
#include "player_out.h"

#define UT_PLAYBACK_PLAYED_BIT    BIT0
#define UT_PLAYBACK_FINISHED_BIT  BIT1
#define UT_PLAYBACK_ERROR_BIT     BIT2

typedef struct {
    esp_media_service_t     service;
    esp_media_track_mngr_t *mngr;
    esp_media_provider_t    provider;
} mock_source_t;

typedef struct {
    uint8_t  *last_pcm;
    uint32_t  last_pcm_size;
    int       pcm_count;
    uint32_t  pcm_bytes_per_second;
} audio_ut_capture_ctx_t;

typedef struct {
    int  track_changed_count;
} playlist_event_ctx_t;

typedef struct {
    EventGroupHandle_t  events;
} playback_wait_ctx_t;

typedef struct {
    esp_player_service_t  *service;
    esp_media_stream_id_t  stream;
    SemaphoreHandle_t      finished;   /* Given from the event callback on FINISHED */
    SemaphoreHandle_t      done;       /* Given by the worker task after action returns */
    bool                   call_next;  /* true: esp_player_service_next, false: esp_player_service_stop */
    esp_err_t              stop_ret;
    volatile int           track_changed_count;
} ut_stop_race_ctx_t;

typedef struct {
    esp_player_service_t  *service;
    esp_media_stream_id_t  stream;
    SemaphoreHandle_t      entered;
    SemaphoreHandle_t      done;
    volatile bool          stop;
} ut_feed_teardown_ctx_t;

typedef struct {
    esp_player_service_t  *service;
    esp_media_stream_id_t  stream;
    SemaphoreHandle_t      entered;
    SemaphoreHandle_t      done;
    esp_err_t              ret;
} ut_single_write_ctx_t;

static esp_err_t mock_get_role(esp_service_t *service, esp_media_role_t *out_role);
static esp_err_t mock_get_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                   esp_media_provider_t *out_provider);

static const esp_media_service_ops_t s_mock_media_ops = {
    .get_role     = mock_get_role,
    .get_provider = mock_get_provider,
};

static const char *k_playlist_json =
    "{\"playlist_name\":\"ut\",\"items\":["
    "{\"name\":\"a\",\"url\":\"file:///a.mp3\"},"
    "{\"name\":\"b\",\"url\":\"file:///b.mp3\"},"
    "{\"name\":\"c\",\"url\":\"file:///c.mp3\"}"
    "]}";

static esp_media_track_info_t make_audio_track(uint16_t id)
{
    esp_media_track_info_t info = {
        .id = id,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    info.info.audio.codec = ESP_FOURCC_PCM;  /* "PCM " */
    info.info.audio.sample_rate = 16000;
    info.info.audio.bits_per_sample = 16;
    info.info.audio.channel = 1;
    return info;
}

static esp_media_track_info_t make_video_track(uint16_t id)
{
    esp_media_track_info_t info = {
        .id = id,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
    };
    info.info.video.codec = ESP_FOURCC_MJPG;  /* "MJPG" */
    info.info.video.width = 320;
    info.info.video.height = 240;
    info.info.video.fps = 15;
    return info;
}

static esp_err_t mock_get_role(esp_service_t *service, esp_media_role_t *out_role)
{
    (void)service;
    if (out_role == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_role = ESP_MEDIA_ROLE_SRC;
    return ESP_OK;
}

static esp_err_t mock_get_provider(esp_service_t *service, esp_media_stream_id_t stream,
                                   esp_media_provider_t *out_provider)
{
    mock_source_t *source = (mock_source_t *)service;
    if (stream != ESP_MEDIA_DEFAULT_STREAM || source->mngr == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_provider = source->provider;
    return ESP_OK;
}

static void init_source(mock_source_t *source, const esp_media_track_info_t *tracks, uint16_t track_num)
{
    memset(source, 0, sizeof(*source));
    esp_media_service_config_t cfg = ESP_MEDIA_SERVICE_CONFIG_DEFAULT();
    cfg.name = "player_ut_src";
    cfg.media_ops = &s_mock_media_ops;
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_init(&source->service, &cfg));

    esp_media_track_mngr_cfg_t mngr_cfg = {
        .max_track_num = track_num,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_create(&mngr_cfg, &source->mngr));
    for (uint16_t i = 0; i < track_num; i++) {
        esp_media_track_mngr_track_cfg_t track_cfg = {
            .info = tracks[i],
            .cache_cfg = {
                .cache_type = ESP_MEDIA_TRACK_CACHE_INTERNAL,
                .track_cache = {
                    .cache_size = 4096,
                    .addr_align = 4,
                },
            },
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_add_track(source->mngr, &track_cfg));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_get_provider(source->mngr, &source->provider));
}

static void deinit_source(mock_source_t *source)
{
    if (source->mngr != NULL) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(source->mngr));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_deinit(ESP_SERVICE_BASE(&source->service)));
}

static int audio_ut_writer(uint8_t *pcm_data, uint32_t pcm_size, void *ctx)
{
    audio_ut_capture_ctx_t *cap = (audio_ut_capture_ctx_t *)ctx;
    if (cap == NULL) {
        return -1;
    }
    cap->last_pcm = pcm_data;
    cap->last_pcm_size = pcm_size;
    cap->pcm_count++;
    if (cap->pcm_bytes_per_second > 0) {
        uint32_t duration_ms = (uint32_t)(((uint64_t)pcm_size * 1000U + cap->pcm_bytes_per_second - 1U) /
                                          cap->pcm_bytes_per_second);
        vTaskDelay(pdMS_TO_TICKS(duration_ms));
    }
    return 0;
}

static int audio_ut_push_link_pcm(esp_media_track_mngr_t *mngr, int frame_count, uint8_t seed,
                                  uint16_t track_id)
{
    uint8_t pcm[320] = {0};  /* 10 ms, 16-bit mono @ 16 kHz */
    int written = 0;
    for (int i = 0; i < frame_count; i++) {
        memset(pcm, (uint8_t)((seed + i) & 0xFF), sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = track_id,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 10,
        };
        if (esp_media_track_write_frame(mngr, &frame, 500) == ESP_OK) {
            written++;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return written;
}

static bool audio_ut_wait_pcm_above(const audio_ut_capture_ctx_t *cap, int threshold, int timeout_ms)
{
    for (int waited = 0; waited < timeout_ms; waited += 50) {
        if (cap->pcm_count > threshold) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return cap->pcm_count > threshold;
}

static void audio_ut_destroy_service(esp_player_service_t *service)
{
    if (service == NULL) {
        return;
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_destroy(service));
    vTaskDelay(pdMS_TO_TICKS(200));
}

static esp_err_t playlist_event_cb(const esp_player_service_event_msg_t *msg, void *ctx)
{
    playlist_event_ctx_t *ev = (playlist_event_ctx_t *)ctx;
    if (ev != NULL && msg != NULL && msg->type == ESP_PLAYER_SERVICE_EVENT_TRACK_CHANGED) {
        ev->track_changed_count++;
    }
    return ESP_OK;
}

static esp_err_t playback_event_cb(const esp_player_service_event_msg_t *msg, void *ctx)
{
    playback_wait_ctx_t *wait = (playback_wait_ctx_t *)ctx;
    if (wait == NULL || msg == NULL || wait->events == NULL) {
        return ESP_OK;
    }
    switch (msg->type) {
        case ESP_PLAYER_SERVICE_EVENT_PLAYED:
            xEventGroupSetBits(wait->events, UT_PLAYBACK_PLAYED_BIT);
            break;
        case ESP_PLAYER_SERVICE_EVENT_FINISHED:
            xEventGroupSetBits(wait->events, UT_PLAYBACK_FINISHED_BIT);
            break;
        case ESP_PLAYER_SERVICE_EVENT_ERROR:
            xEventGroupSetBits(wait->events, UT_PLAYBACK_ERROR_BIT);
            break;
        default:
            break;
    }
    return ESP_OK;
}

static EventBits_t audio_ut_wait_playback(playback_wait_ctx_t *wait, EventBits_t bits, int timeout_ms)
{
    return xEventGroupWaitBits(wait->events, bits, pdTRUE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
}

static void ut_assert_two_mixer_streams(esp_player_service_t *service,
                                        esp_media_stream_id_t stream0,
                                        esp_media_stream_id_t stream1)
{
    esp_player_service_stream_info_t info0 = {0};
    esp_player_service_stream_info_t info1 = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_stream_info(service, stream0, &info0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_stream_info(service, stream1, &info1));
    TEST_ASSERT_NOT_NULL(info0.mixer_stream);
    TEST_ASSERT_NOT_NULL(info1.mixer_stream);
    TEST_ASSERT_NOT_EQUAL(info0.mixer_stream, info1.mixer_stream);
}

static esp_err_t audio_ut_setup_custom(esp_player_service_t *service,
                                       const esp_player_service_pcm_fmt_t *sample_info,
                                       esp_player_service_write_cb_t writer,
                                       void *writer_ctx)
{
    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    if (sample_info != NULL) {
        setup_cfg.fixed_out_sample_info = *sample_info;
    }
    setup_cfg.out_writer = writer;
    setup_cfg.out_ctx = writer_ctx;
    return esp_player_service_apply_setup(service, &setup_cfg);
}

static esp_err_t ut_stop_race_event_cb(const esp_player_service_event_msg_t *msg, void *ctx)
{
    ut_stop_race_ctx_t *race = (ut_stop_race_ctx_t *)ctx;
    if (race == NULL || msg == NULL) {
        return ESP_OK;
    }
    if (msg->type == ESP_PLAYER_SERVICE_EVENT_FINISHED) {
        /* Hand off to an application task, as the callback contract asks. */
        xSemaphoreGive(race->finished);
    } else if (msg->type == ESP_PLAYER_SERVICE_EVENT_TRACK_CHANGED) {
        race->track_changed_count++;
    }
    return ESP_OK;
}

static void ut_stop_race_task(void *arg)
{
    ut_stop_race_ctx_t *race = (ut_stop_race_ctx_t *)arg;
    if (xSemaphoreTake(race->finished, pdMS_TO_TICKS(3000)) == pdTRUE) {
        if (race->call_next) {
            race->stop_ret = esp_player_service_next(race->service, race->stream);
        } else {
            race->stop_ret = esp_player_service_stop(race->service, race->stream);
        }
    } else {
        race->stop_ret = ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(race->done);
    vTaskDelete(NULL);
}

static void ut_feed_teardown_task(void *arg)
{
    ut_feed_teardown_ctx_t *ctx = (ut_feed_teardown_ctx_t *)arg;
    static uint8_t pcm[3840];
    bool notified = false;
    int64_t pts = 0;
    while (!ctx->stop) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = pts,
        };
        pts += 20;
        if (!notified) {
            notified = true;
            xSemaphoreGive(ctx->entered);
        }
        esp_err_t ret = esp_player_service_write_frame(ctx->service, ctx->stream, &frame);
        if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
            break;
        }
    }
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void ut_query_poll_task(void *arg)
{
    ut_feed_teardown_ctx_t *ctx = (ut_feed_teardown_ctx_t *)arg;
    xSemaphoreGive(ctx->entered);
    while (!ctx->stop) {
        esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
        uint64_t pos = 0;
        uint64_t dur = 0;
        const esp_extractor_id3_info_t *id3 = NULL;
        (void)esp_player_service_get_state(ctx->service, ctx->stream, &st);
        (void)esp_player_service_get_position(ctx->service, ctx->stream, &pos);
        (void)esp_player_service_get_duration(ctx->service, ctx->stream, &dur);
        (void)esp_player_service_get_id3_info(ctx->service, ctx->stream, &id3);
        taskYIELD();
    }
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void ut_single_write_task(void *arg)
{
    ut_single_write_ctx_t *ctx = (ut_single_write_ctx_t *)arg;
    static uint8_t pcm[3840];
    esp_media_frame_t frame = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
        .pts = 1000,
    };
    xSemaphoreGive(ctx->entered);
    ctx->ret = esp_player_service_write_frame(ctx->service, ctx->stream, &frame);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void ut_transport_churn_task(void *arg)
{
    ut_feed_teardown_ctx_t *ctx = (ut_feed_teardown_ctx_t *)arg;
    xSemaphoreGive(ctx->entered);
    while (!ctx->stop) {
        esp_player_service_info_t info = {0};
        (void)esp_player_service_set_url(ctx->service, ctx->stream,
                                         PLAYER_FAKE_WAV_STEREO_48K_URL);
        (void)esp_player_service_play(ctx->service, ctx->stream);
        (void)esp_player_service_set_volume(ctx->service, ctx->stream, 60);
        (void)esp_player_service_set_output_volume(ctx->service, 70);
        (void)esp_player_service_get_info(ctx->service, &info);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static bool ut_wait_stream_state(esp_player_service_t *service, esp_media_stream_id_t stream,
                                 esp_player_state_t target, int timeout_ms)
{
    esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
    for (int waited = 0; waited < timeout_ms; waited += 20) {
        if (esp_player_service_get_state(service, stream, &st) == ESP_OK && st == target) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return esp_player_service_get_state(service, stream, &st) == ESP_OK && st == target;
}

void esp_player_service_ut_force_link(void)  { }

TEST_CASE("player service get_role is invalid before setup", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_media_role_t role = ESP_MEDIA_ROLE_SRC;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_service_get_role(ESP_SERVICE_BASE(service), &role));

    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &setup_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_get_role(ESP_SERVICE_BASE(service), &role));
    TEST_ASSERT_EQUAL(ESP_MEDIA_ROLE_SINK, role);

    audio_ut_destroy_service(service);
}

TEST_CASE("esp_player_service creates and accepts audio tracks", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;

    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));
    TEST_ASSERT_NOT_NULL(service);

    /* Setup without codec/writer; render is deferred. */
    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    setup_cfg.fixed_out_sample_info = (esp_player_service_pcm_fmt_t) {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &setup_cfg));
    esp_player_service_info_t info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_info(service, &info));
    TEST_ASSERT_NULL(info.codec_dev);
    TEST_ASSERT_NULL(info.audio_render);
    TEST_ASSERT_NULL(info.video_render);
    esp_player_service_stream_info_t stream_info = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_player_service_get_stream_info(service, info.max_stream_num, &stream_info));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_stream_info(service, 0, &stream_info));
    TEST_ASSERT_NULL(stream_info.mixer_stream);

    esp_media_track_info_t audio = make_audio_track(1);
    esp_media_track_info_t video = make_video_track(2);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, ESP_MEDIA_DEFAULT_STREAM, &audio));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_player_service_set_track(service, (esp_media_stream_id_t)1, &video));

    uint64_t pos = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_player_service_get_position(service, ESP_MEDIA_DEFAULT_STREAM, &pos));

    audio_ut_destroy_service(service);
}

TEST_CASE("player service mix cfg validates gains and preempt policy", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &setup_cfg));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;

    /* Invalid gains. */
    esp_player_mix_cfg_t bad = {
        .active_gain = 0.0f,
        .duck_gain = 0.0f,
        .transition_ms = 100,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &bad));
    bad.active_gain = 0.4f;
    bad.duck_gain = 0.8f;  /* duck > active */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &bad));

    /* Valid COEXIST config on a not-yet-bound stream. */
    esp_player_mix_cfg_t ok = {
        .active_gain = 1.0f,
        .duck_gain = 0.4f,
        .transition_ms = 100,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, stream, &ok));

    /* Bind a feed source. feed+DROP is valid; feed+PAUSE must be rejected. */
    esp_media_track_info_t track = make_audio_track(1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    esp_player_mix_cfg_t drop_cfg = ok;
    drop_cfg.on_preempt = ESP_PLAYER_ON_PREEMPT_DROP;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, stream, &drop_cfg));

    esp_player_mix_cfg_t pause_cfg = ok;
    pause_cfg.on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &pause_cfg));

    /* Not preempted before any playback. */
    bool preempted = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, stream, &preempted));
    TEST_ASSERT_FALSE(preempted);

    audio_ut_destroy_service(service);
}

static _Thread_local bool s_fail_volume;
static _Thread_local uint8_t s_applied_volume;

__typeof__(player_out_slot_set_volume) __real_player_out_slot_set_volume;
__typeof__(player_out_slot_set_volume) __wrap_player_out_slot_set_volume;

esp_err_t __wrap_player_out_slot_set_volume(player_out_handle_t handle, uint8_t idx,
                                            uint8_t volume, uint8_t channels)
{
    if (s_fail_volume) {
        s_fail_volume = false;
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t ret = __real_player_out_slot_set_volume(handle, idx, volume, channels);
    if (ret == ESP_OK) {
        s_applied_volume = volume;
    }
    return ret;
}

TEST_CASE("player service volume APIs for output and per-stream ALC", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    uint8_t vol = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_output_volume(service, &vol));
    TEST_ASSERT_EQUAL(60, vol);  /* DEFAULT_OUTPUT_VOLUME */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_output_volume(service, 101));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_output_volume(service, 80));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_output_volume(service, &vol));
    TEST_ASSERT_EQUAL(80, vol);

    esp_media_stream_id_t stream0 = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t stream1 = (esp_media_stream_id_t)1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_sync_mode(NULL, stream0, ESP_PLAYER_SYNC_MODE_AUDIO));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_sync_mode(service, 2, ESP_PLAYER_SYNC_MODE_AUDIO));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_sync_mode(service, stream0, ESP_PLAYER_SYNC_MODE_MAX));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_sync_mode(service, stream0, ESP_PLAYER_SYNC_MODE_NONE));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_sync_mode(service, stream1, ESP_PLAYER_SYNC_MODE_AUDIO));

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream0, &vol));
    TEST_ASSERT_EQUAL(100, vol);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_volume(service, stream0, 101));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream0, 50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream1, 25));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream0, &vol));
    TEST_ASSERT_EQUAL(50, vol);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream1, &vol));
    TEST_ASSERT_EQUAL(25, vol);

    /* Feed path: ALC is attached on first write; runtime volume change must succeed. */
    esp_player_service_pcm_fmt_t sample_info = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
    };
    audio_ut_capture_ctx_t writer = {0};
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &sample_info,
                                                    audio_ut_writer, &writer));

    esp_media_track_info_t track = make_audio_track(1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream0, &track));
    uint8_t pcm[320] = {0};
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 10,
        };
        esp_err_t wr = esp_player_service_write_frame(service, stream0, &frame);
        TEST_ASSERT_TRUE(wr == ESP_OK || wr == ESP_ERR_NOT_SUPPORTED);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream0, 0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream0, &vol));
    TEST_ASSERT_EQUAL(0, vol);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream0, 1));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream0, &vol));
    TEST_ASSERT_EQUAL(1, vol);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream0, 70));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream0, &vol));
    TEST_ASSERT_EQUAL(70, vol);

    for (int i = 0; i < 2; i++) {
        bool mute = i == 0;
        bool actual = mute;
        s_fail_volume = true;
        esp_err_t ret = esp_player_service_set_mute(service, stream0, mute);
        s_fail_volume = false;
        TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, ret);
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_mute(service, stream0, &actual));
        TEST_ASSERT_EQUAL(!mute, actual);
        TEST_ASSERT_EQUAL(mute ? 70 : 0, s_applied_volume);
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mute(service, stream0, mute));
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_mute(service, stream0, &actual));
        TEST_ASSERT_EQUAL(mute, actual);
        TEST_ASSERT_EQUAL(mute ? 0 : 70, s_applied_volume);
    }

    esp_player_service_stop(service, stream0);
    audio_ut_destroy_service(service);
}

TEST_CASE("esp_player_service setup can be called multiple times before start", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_setup_t first_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &first_cfg));

    uint8_t volume = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_output_volume(service, &volume));
    TEST_ASSERT_EQUAL(ESP_PLAYER_SERVICE_DEFAULT_OUTPUT_VOLUME, volume);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_output_volume(service, 80));
    esp_player_service_setup_t second_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &second_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_output_volume(service, &volume));
    TEST_ASSERT_EQUAL(80, volume);

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_player_service_apply_setup(service, &second_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    audio_ut_destroy_service(service);
}

TEST_CASE("esp_player_service links from media source provider", "[esp_player_service]")
{
    esp_media_track_info_t tracks[] = {
        make_audio_track(1),
        make_audio_track(2),
    };
    mock_source_t source;
    init_source(&source, tracks, 2);

    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    /* Role is only known after outputs are declared; link queries get_role. */
    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(sink, &setup_cfg));

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service), ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));

    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("esp_player_service - custom instance with 100 PCM writes", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;

    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    /* Setup applies fixed sample info so the output format matches the PCM
     * data, avoiding the need for conversion processors (pool is NULL). */
    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));

    /* Set a PCM track with sample info matching the fixed output. */
    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;  /* "PCM " */
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, ESP_MEDIA_DEFAULT_STREAM, &track));

    /* Write 100 PCM frames through the custom writer. */
    uint8_t pcm_data[3840] = {0};  /* 20ms of 16-bit stereo @ 48kHz */
    for (int i = 0; i < 100; i++) {
        /* Vary the data per frame. */
        memset(pcm_data, (uint8_t)(i & 0xFF), sizeof(pcm_data));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm_data,
            .size = sizeof(pcm_data),
            .pts = (int64_t)i * 20,  /* 20ms increments */
        };
        esp_err_t ret = esp_player_service_write_frame(service, ESP_MEDIA_DEFAULT_STREAM, &frame);
        TEST_ASSERT_TRUE(ret == ESP_OK || ret == ESP_ERR_NOT_SUPPORTED);

        /* Small delay for async render pipeline. */
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    /* Wait for async render to catch up. */
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Verify the custom writer received frames. */
    TEST_ASSERT_GREATER_THAN(0, cap.pcm_count);
    TEST_ASSERT_NOT_NULL(cap.last_pcm);

    audio_ut_destroy_service(service);
}

TEST_CASE("player service mixes two concurrent streams", "[esp_player_service]")
{
    /* Two streams each run their own esp_player and feed one
       mixer stream of the same render. This exercises the concurrent-mixing
       path: both streams must accept frames without interfering and tear down
       cleanly. Track sample info matches the fixed output so no conversion
       pool is needed. */
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;

    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));

    /* Stream 0 -> track 1, stream 1 -> track 2; both PCM at the output format. */
    esp_media_stream_id_t stream0 = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t stream1 = (esp_media_stream_id_t)1;
    for (uint16_t p = 0; p < 2; p++) {
        esp_media_track_info_t track = {
            .id = (uint16_t)(p + 1),
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        };
        track.info.audio.codec = ESP_FOURCC_PCM;
        track.info.audio.sample_rate = 48000;
        track.info.audio.bits_per_sample = 16;
        track.info.audio.channel = 2;
        esp_media_stream_id_t stream = (p == 0) ? stream0 : stream1;
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));
    }

    /* 20ms of 16-bit stereo @ 48kHz = 48000 * 0.02 * 2ch * 2byte = 3840 bytes. */
    static uint8_t pcm0[3840];
    static uint8_t pcm1[3840];
    for (int i = 0; i < 40; i++) {
        memset(pcm0, (uint8_t)(i & 0xFF), sizeof(pcm0));
        memset(pcm1, (uint8_t)((i * 3) & 0xFF), sizeof(pcm1));
        esp_media_frame_t f0 = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm0,
            .size = sizeof(pcm0),
            .pts = (int64_t)i * 20,
        };
        esp_media_frame_t f1 = {
            .track_id = 2,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm1,
            .size = sizeof(pcm1),
            .pts = (int64_t)i * 20,
        };
        esp_err_t r0 = esp_player_service_write_frame(service, stream0, &f0);
        esp_err_t r1 = esp_player_service_write_frame(service, stream1, &f1);
        TEST_ASSERT_TRUE(r0 == ESP_OK || r0 == ESP_ERR_NOT_SUPPORTED);
        TEST_ASSERT_TRUE(r1 == ESP_OK || r1 == ESP_ERR_NOT_SUPPORTED);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Both streams should have opened a render stream and mixed output reached the writer. */
    ut_assert_two_mixer_streams(service, stream0, stream1);
    TEST_ASSERT_GREATER_THAN(0, cap.pcm_count);

    audio_ut_destroy_service(service);
}

TEST_CASE("player service link feeds frames from provider to render", "[esp_player_service]")
{
    /* Source provides a single PCM track; the sink's provider bridge task should
       pull frames and feed them through esp_player into the custom writer. */
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info,
                                                    audio_ut_writer, &cap));

    /* Link source -> sink; the provider bridge task is armed on service start. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink),
                                                     ESP_MEDIA_DEFAULT_STREAM));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(sink)));

    /* Push PCM frames into the track manager for the bridge task to consume. */
    uint8_t pcm_data[320] = {0};  /* 10ms of 16-bit mono @ 16kHz */
    for (int i = 0; i < 40; i++) {
        memset(pcm_data, (uint8_t)(i & 0xFF), sizeof(pcm_data));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm_data,
            .size = sizeof(pcm_data),
            .pts = (int64_t)i * 10,
        };
        esp_media_track_write_frame(source.mngr, &frame, 100);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(300));

    /* Frames should have flowed through the provider bridge to the writer. */
    TEST_ASSERT_GREATER_THAN(0, cap.pcm_count);

    /* Tear down: abort the source so the bridge task stops, then stop & destroy. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source.mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(sink)));
    vTaskDelay(pdMS_TO_TICKS(200));
    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("player service takes a new track set after the source aborts", "[esp_player_service]")
{
    /* A source that ends one session and opens another leaves esp_player active.
       The next declaration must still be taken, or it would keep the old track. */
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink),
                                                     ESP_MEDIA_DEFAULT_STREAM));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(sink)));

    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source.mngr, 10, 0x11, 1));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, 0, 1000));

    /* End the first session the way a source announces it. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source.mngr));
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_media_track_info_t next = make_audio_track(2);
    next.info.audio.sample_rate = 8000;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(sink, ESP_MEDIA_DEFAULT_STREAM, &next));

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(sink)));
    vTaskDelay(pdMS_TO_TICKS(200));
    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("player service two linked sources on separate streams", "[esp_player_service]")
{
    esp_media_track_info_t track0 = make_audio_track(1);
    esp_media_track_info_t track1 = make_audio_track(2);
    mock_source_t source0;
    mock_source_t source1;
    init_source(&source0, &track0, 1);
    init_source(&source1, &track1, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info,
                                                    audio_ut_writer, &cap));

    esp_media_stream_id_t sink_stream0 = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t sink_stream1 = (esp_media_stream_id_t)1;
    esp_service_t *sink_base = ESP_SERVICE_BASE(sink);

    /* Phase 1: only stream0 linked before start. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source0.service),
                                                     ESP_MEDIA_DEFAULT_STREAM, sink_base, sink_stream0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(sink_base));

    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source0.mngr, 40, 0x10, 1));
    vTaskDelay(pdMS_TO_TICKS(300));
    int pcm_after_stream0 = cap.pcm_count;
    TEST_ASSERT_GREATER_THAN(0, pcm_after_stream0);

    /* Phase 2: link stream1 while sink is already running (late link). */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source1.service),
                                                     ESP_MEDIA_DEFAULT_STREAM, sink_base, sink_stream1));
    vTaskDelay(pdMS_TO_TICKS(200));
    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source1.mngr, 40, 0x30, 2));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, pcm_after_stream0, 3000));

    ut_assert_two_mixer_streams(sink, sink_stream0, sink_stream1);

    /* Phase 3: stop stream0 only via unlink; stream1 keeps playing. */
    int pcm_before_unlink = cap.pcm_count;
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_unlink(ESP_SERVICE_BASE(&source0.service),
                                                       ESP_MEDIA_DEFAULT_STREAM, sink_base, sink_stream0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source0.mngr));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source1.mngr, 40, 0x40, 2));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, pcm_before_unlink, 3000));

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source1.mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_unlink(ESP_SERVICE_BASE(&source1.service),
                                                       ESP_MEDIA_DEFAULT_STREAM, sink_base, sink_stream1));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(sink_base));
    vTaskDelay(pdMS_TO_TICKS(200));
    audio_ut_destroy_service(sink);
    deinit_source(&source0);
    deinit_source(&source1);
}

TEST_CASE("player service playlist binding and error semantics", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;

    /* No playlist attached: navigation and repeat-mode must report INVALID_STATE. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_next(service, stream));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_prev(service, stream));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_play_index(service, stream, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_player_service_set_repeat_mode(service, stream, ESP_PLAYLIST_REPEAT_ALL));

    /* Invalid stream is rejected. */
    esp_media_stream_id_t bad_stream = (esp_media_stream_id_t)99;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_playlist(service, bad_stream, NULL));

    /* Build an in-RAM playlist and attach it. */
    esp_playlist_handle_t pl = NULL;
    esp_playlist_cfg_t pl_cfg = {.playlist_name = "ut"};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_new(&pl_cfg, &pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_import_ram(pl, k_playlist_json, 0));
    int count = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_get_count(pl, &count));
    TEST_ASSERT_EQUAL(3, count);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, pl));

    /* Repeat mode applies once a playlist is bound. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_repeat_mode(service, stream, ESP_PLAYLIST_REPEAT_ALL));

    /* Detaching clears the binding; navigation again reports INVALID_STATE. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_next(service, stream));

    audio_ut_destroy_service(service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_del(pl));
}

TEST_CASE("player service playlist navigation drives playback", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    playlist_event_ctx_t ev = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(service, playlist_event_cb, &ev));

    esp_playlist_handle_t pl = NULL;
    esp_playlist_cfg_t pl_cfg = {.playlist_name = "ut"};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_new(&pl_cfg, &pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_import_ram(pl, k_playlist_json, 0));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_repeat_mode(service, stream, ESP_PLAYLIST_REPEAT_ALL));

    /* play_index selects an item and starts playback via the URL path. The
       source open/decode happens asynchronously, so the call returns ESP_OK and
       emits TRACK_CHANGED synchronously. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play_index(service, stream, 0));
    TEST_ASSERT_EQUAL(1, ev.track_changed_count);

    /* Current playlist index should track the selection. */
    esp_playlist_info_t info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_curr(pl, &info));
    TEST_ASSERT_EQUAL(0, info.index);

    vTaskDelay(pdMS_TO_TICKS(100));

    esp_player_service_stop(service, stream);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, NULL));

    audio_ut_destroy_service(service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_del(pl));
}

/* ------------------------------------------------------------------------- */
/* Item 2: linked-source abort / teardown                                    */
/* ------------------------------------------------------------------------- */

TEST_CASE("player service link sink-stop-first wakes bridge task", "[esp_player_service]")
{
    /* Source-stop-first is already covered elsewhere (write_abort then stop).
       Here the sink stops first WITHOUT a prior write_abort: service stop must
       abort the provider, wake the blocked acquire, and join the bridge task
       so esp_service_stop returns ESP_OK. */
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info,
                                                    audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink),
                                                     ESP_MEDIA_DEFAULT_STREAM));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(sink)));

    /* Push a few frames so the bridge task is actively blocked on acquire. */
    uint8_t pcm[320] = {0};
    for (int i = 0; i < 5; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 10,
        };
        esp_media_track_write_frame(source.mngr, &frame, 100);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* Sink stops first; must join the bridge task. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(sink)));

    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("player service destroy without unlink is safe", "[esp_player_service]")
{
    /* Linking registers a provider event handler (ctx == slot) on the source.
       Destroying the sink without unlink must clear that callback, or
       a later source event would call into freed slot memory (use-after-free).
       After destroy, write_abort on the still-alive source must be safe. */
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info,
                                                    audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink),
                                                     ESP_MEDIA_DEFAULT_STREAM));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(sink)));
    vTaskDelay(pdMS_TO_TICKS(20));

    /* Destroy without unlink/stop-by-caller: on_deinit must clear the source
       event callback. */
    audio_ut_destroy_service(sink);

    /* Would be a use-after-free into the freed slot if the callback was not
       cleared. Must complete without crashing. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source.mngr));
    deinit_source(&source);
}

/* ------------------------------------------------------------------------- */
/* Item 3: feed path stop then re-feed                                        */
/* ------------------------------------------------------------------------- */

TEST_CASE("player service feed path can re-feed after stop", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    uint8_t pcm[3840];  /* 20ms stereo @ 48k */
    for (int i = 0; i < 20; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        esp_err_t ret = esp_player_service_write_frame(service, stream, &frame);
        TEST_ASSERT_TRUE(ret == ESP_OK || ret == ESP_ERR_NOT_SUPPORTED);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    int count_after_first = cap.pcm_count;
    TEST_ASSERT_GREATER_THAN(0, count_after_first);

    /* Stop the stream; re-feed without set_track keeps the configured track,
       but must still reject a URL-only PAUSE preempt policy set while stopped. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, stream));
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_player_mix_cfg_t pause_mix = {
        .active_gain = 1.0f,
        .duck_gain = 0.5f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, stream, &pause_mix));
    esp_media_frame_t probe_frame = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
        .pts = 0,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_write_frame(service, stream, &probe_frame));

    esp_player_mix_cfg_t drop_mix = pause_mix;
    drop_mix.on_preempt = ESP_PLAYER_ON_PREEMPT_DROP;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, stream, &drop_mix));

    /* Re-feed: write_audio_frame must reopen a fresh fill:// player. */
    for (int i = 0; i < 20; i++) {
        memset(pcm, (uint8_t)(i + 100), sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_GREATER_THAN(count_after_first, cap.pcm_count);

    audio_ut_destroy_service(service);
}

/* ------------------------------------------------------------------------- */
/* Item 4: URL path wiring and state guards (no filesystem available)         */
/* ------------------------------------------------------------------------- */

TEST_CASE("player service url path state guards and event wiring", "[esp_player_service]")
{
    /* The test app mounts no filesystem, so real file decoding is out of scope.
       This verifies URL-path plumbing: argument/state guards, that set_url +
       play reach the player, and that the event bridge resolves the stream to
       a terminal state (ERROR for a nonexistent file) without crashing. */
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;

    /* Argument and state guards. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_url(service, stream, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_url(NULL, stream, "file:///x.mp3"));
    /* No source set yet: play must report INVALID_STATE. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_play(service, stream));

    /* Well-formed but nonexistent file: set_url stores it, play starts the
       stream. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream, "file:///nonexistent.mp3"));
    esp_player_state_t state = ESP_PLAYER_STATE_IDLE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &state));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_IDLE, state);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, stream));

    /* Poll until the stream leaves active states. esp_player may auto-recover
       from ERROR back to IDLE, so treat any non-PREPARING/non-PLAYING state as
       settled for a missing file. */
    bool settled = false;
    for (int i = 0; i < 200 && !settled; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &state));
        settled = (state != ESP_PLAYER_STATE_PREPARING && state != ESP_PLAYER_STATE_PLAYING);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_TRUE(settled);

    /* Position/duration queries must not crash regardless of outcome. */
    uint64_t pos = 0;
    (void)esp_player_service_get_position(service, stream, &pos);

    audio_ut_destroy_service(service);
}

TEST_CASE("player service ID3 API binding and error semantics", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    const esp_extractor_id3_info_t *id3 = (const esp_extractor_id3_info_t *)0x1;

    /* No player yet: preference is stored; get must report INVALID_STATE. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_enable_id3_parse(service, stream, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_get_id3_info(service, stream, &id3));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_get_id3_info(service, stream, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_player_service_enable_id3_parse(service, (esp_media_stream_id_t)99, true));

    esp_player_service_pcm_fmt_t sample_info = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &sample_info,
                                                    audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream, "file:///tmp/ut_missing.mp3"));

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_enable_id3_parse(service, stream, false));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_enable_id3_parse(service, stream, true));

    id3 = NULL;
    esp_err_t ret = esp_player_service_get_id3_info(service, stream, &id3);
    TEST_ASSERT_NOT_EQUAL(ESP_OK, ret);
    TEST_ASSERT_TRUE(ret == ESP_ERR_NOT_SUPPORTED || ret == ESP_FAIL || ret == ESP_ERR_INVALID_STATE);

    audio_ut_destroy_service(service);
}

TEST_CASE("player service mix cfg rejects DROP on URL source", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {.sample_rate = 48000, .bits_per_sample = 16, .channel = 2};
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));
    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;

    /* Bind a URL source. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream, "file:///nonexistent.mp3"));

    esp_player_mix_cfg_t base = {
        .active_gain = 1.0f,
        .duck_gain = 0.4f,
        .transition_ms = 100,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
    };

    /* DROP on a URL source is rejected; PAUSE is accepted. */
    esp_player_mix_cfg_t drop_cfg = base;
    drop_cfg.on_preempt = ESP_PLAYER_ON_PREEMPT_DROP;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &drop_cfg));

    esp_player_mix_cfg_t pause_cfg = base;
    pause_cfg.on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, stream, &pause_cfg));

    /* Linking a source onto a PAUSE-configured slot must fail cleanly without
       marking the slot linked. */
    mock_source_t source;
    esp_media_track_info_t track = make_audio_track(1);
    init_source(&source, &track, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                             ESP_MEDIA_DEFAULT_STREAM,
                                             ESP_SERVICE_BASE(service), stream));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream, "file:///nonexistent.mp3"));
    deinit_source(&source);

    audio_ut_destroy_service(service);
}

/* ------------------------------------------------------------------------- */
/* Item 5: playlist auto-advance on end-of-source                             */
/* ------------------------------------------------------------------------- */

TEST_CASE("player service auto-advances playlist on finish", "[esp_player_service]")
{
    /* Drive the feed path to EOS so the player emits FINISHED. With a playlist
       attached, player_event_bridge raises auto_advance_pending and wakes the
       ps_defer task, which calls esp_playlist_next + restart_with_url and emits
       TRACK_CHANGED. The next item's URL need not be decodable: TRACK_CHANGED
       is emitted once the URL stream is (re)started, and an undecodable item
       ends in ERROR, which does not advance again. */
    audio_ut_capture_ctx_t cap = {0};
    playlist_event_ctx_t ev = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info,
                                                    audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(service, playlist_event_cb, &ev));

    esp_playlist_handle_t pl = NULL;
    esp_playlist_cfg_t pl_cfg = {.playlist_name = "ut"};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_new(&pl_cfg, &pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_import_ram(pl, k_playlist_json, 0));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_repeat_mode(service, stream, ESP_PLAYLIST_REPEAT_ALL));

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    /* Feed a few frames; the last one carries EOS to drive the player to
       FINISHED. */
    uint8_t pcm[3840];
    for (int i = 0; i < 5; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
            .flags = (i == 4) ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* Wait for FINISHED -> deferred auto-advance -> TRACK_CHANGED. */
    bool advanced = false;
    for (int i = 0; i < 200 && !advanced; i++) {
        advanced = (ev.track_changed_count > 0);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_TRUE(advanced);
    /* Let any second (wrong) advance show up before checking. */
    vTaskDelay(pdMS_TO_TICKS(300));
    TEST_ASSERT_EQUAL(1, ev.track_changed_count);

    /* One FINISHED moves the playlist exactly one item. */
    esp_playlist_info_t info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_curr(pl, &info));
    TEST_ASSERT_EQUAL(1, info.index);

    esp_player_service_stop(service, stream);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(service, stream, NULL));
    audio_ut_destroy_service(service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_del(pl));
}

/* ------------------------------------------------------------------------- */
/* Transport vs. deferred auto-advance                                        */
/* ------------------------------------------------------------------------- */

TEST_CASE("player service stop after FINISHED cancels playlist auto-advance", "[esp_player_service]")
{
    /* The application reacts to FINISHED by stopping the stream from its own
       (high priority) task. That stop lands between the FINISHED callback and
       the ps_defer auto-advance; once it returns ESP_OK the stream must stay
       stopped and the playlist must not move. Previously the defer task still
       ran set_url + play on the next item after the stop. */
    /* Static: the helper task and callbacks may outlive a failed assertion. */
    static ut_stop_race_ctx_t race;
    memset(&race, 0, sizeof(race));
    race.stream = ESP_MEDIA_DEFAULT_STREAM;
    race.stop_ret = ESP_FAIL;
    race.finished = xSemaphoreCreateBinary();
    race.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(race.finished);
    TEST_ASSERT_NOT_NULL(race.done);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &race.service));
    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(race.service, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(race.service, ut_stop_race_event_cb, &race));

    esp_playlist_handle_t pl = NULL;
    esp_playlist_cfg_t pl_cfg = {.playlist_name = "ut"};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_new(&pl_cfg, &pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_import_ram(pl, k_playlist_json, 0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(race.service, race.stream, pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_repeat_mode(race.service, race.stream,
                                                                 ESP_PLAYLIST_REPEAT_ALL));

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(race.service, race.stream, &track));

    /* Above the defer task, so the stop is issued before the advance runs. */
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_stop_race_task, "ut_stop_race", 4096, &race,
                                          configMAX_PRIORITIES - 2, NULL));

    uint8_t pcm[3840];
    for (int i = 0; i < 5; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
            .flags = (i == 4) ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(race.service, race.stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(race.done, pdMS_TO_TICKS(5000)));
    TEST_ASSERT_EQUAL(ESP_OK, race.stop_ret);

    /* Give a (wrong) deferred advance time to restart the stream. */
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(race.service, race.stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);
    TEST_ASSERT_EQUAL(0, race.track_changed_count);
    esp_playlist_info_t info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_curr(pl, &info));
    TEST_ASSERT_EQUAL(0, info.index);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(race.service, race.stream, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(race.service, NULL, NULL));
    audio_ut_destroy_service(race.service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_del(pl));
    vSemaphoreDelete(race.finished);
    vSemaphoreDelete(race.done);
}

TEST_CASE("player service set_url while playing switches input", "[esp_player_service]")
{
    /* A new URL on a running stream stops the current input first instead of
       failing with ESP_ERR_NOT_SUPPORTED from esp_player. */
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));
    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    /* No EOS: the fill:// session keeps the player active. */
    uint8_t pcm[3840] = {0};
    for (int i = 0; i < 3; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &st));
    TEST_ASSERT_TRUE(st == ESP_PLAYER_STATE_PREPARING || st == ESP_PLAYER_STATE_PLAYING ||
                     st == ESP_PLAYER_STATE_PAUSED);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream, "file:///nonexistent.mp3"));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &st));
    TEST_ASSERT_FALSE(st == ESP_PLAYER_STATE_PREPARING || st == ESP_PLAYER_STATE_PLAYING ||
                      st == ESP_PLAYER_STATE_PAUSED);

    esp_player_service_stop(service, stream);
    vTaskDelay(pdMS_TO_TICKS(50));
    audio_ut_destroy_service(service);
}

TEST_CASE("player service next after FINISHED advances playlist only once", "[esp_player_service]")
{
    /* When an application task reacts to FINISHED by calling esp_player_service_next(),
       that manual navigation must supersede the pending ps_defer auto-advance so the
       playlist moves by 1 item instead of 2. */
    static ut_stop_race_ctx_t race;
    memset(&race, 0, sizeof(race));
    race.stream = ESP_MEDIA_DEFAULT_STREAM;
    race.call_next = true;
    race.stop_ret = ESP_FAIL;
    race.finished = xSemaphoreCreateBinary();
    race.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(race.finished);
    TEST_ASSERT_NOT_NULL(race.done);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &race.service));
    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(race.service, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(race.service, ut_stop_race_event_cb, &race));

    esp_playlist_handle_t pl = NULL;
    esp_playlist_cfg_t pl_cfg = {.playlist_name = "ut"};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_new(&pl_cfg, &pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_import_ram(pl, k_playlist_json, 0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(race.service, race.stream, pl));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_repeat_mode(race.service, race.stream,
                                                                 ESP_PLAYLIST_REPEAT_ALL));

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(race.service, race.stream, &track));

    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_stop_race_task, "ut_next_race", 4096, &race,
                                          configMAX_PRIORITIES - 2, NULL));

    uint8_t pcm[3840];
    for (int i = 0; i < 5; i++) {
        memset(pcm, (uint8_t)i, sizeof(pcm));
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
            .flags = (i == 4) ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(race.service, race.stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(race.done, pdMS_TO_TICKS(5000)));
    TEST_ASSERT_EQUAL(ESP_OK, race.stop_ret);

    /* Wait for ps_defer to run and confirm no second advance occurs. */
    vTaskDelay(pdMS_TO_TICKS(300));
    TEST_ASSERT_EQUAL(1, race.track_changed_count);
    esp_playlist_info_t info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_curr(pl, &info));
    TEST_ASSERT_EQUAL(1, info.index);

    esp_player_service_stop(race.service, race.stream);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_playlist(race.service, race.stream, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(race.service, NULL, NULL));
    audio_ut_destroy_service(race.service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_playlist_del(pl));
    vSemaphoreDelete(race.finished);
    vSemaphoreDelete(race.done);
}

TEST_CASE("player service linked stream start-stop-start cycle and transport guards", "[esp_player_service]")
{
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info, audio_ut_writer, &cap));
    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_service_t *sink_base = ESP_SERVICE_BASE(sink);

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM, sink_base, stream));

    /* A linked stream is owned by the provider bridge; set_url and play must be rejected. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_player_service_set_url(sink, stream, "file:///nonexistent.mp3"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_play(sink, stream));

    /* Cycle 1: start -> push frames -> stop sink service. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(sink_base));
    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source.mngr, 15, 0x20, 1));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, 0, 1500));

    /* Transport stop on a linked stream keeps it linked. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(sink, stream));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_player_service_set_url(sink, stream, "file:///nonexistent.mp3"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_player_service_play(sink, stream));

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(sink_base));

    /* Starting and stopping again while the linked provider is still aborted must not deadlock. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(sink_base));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(sink_base));

    /* Cycle 2: unlink old source, relink a fresh source, and verify frames flow again. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_unlink(ESP_SERVICE_BASE(&source.service),
                                                       ESP_MEDIA_DEFAULT_STREAM, sink_base, stream));
    deinit_source(&source);
    init_source(&source, &track, 1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM, sink_base, stream));
    int before_second = cap.pcm_count;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(sink_base));
    TEST_ASSERT_GREATER_THAN(0, audio_ut_push_link_pcm(source.mngr, 15, 0x40, 1));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, before_second, 1500));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(sink_base));

    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("player service EXCLUSIVE preemption preserves user pause and resume intent", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {
        .pcm_bytes_per_second = 48000U * 2U * sizeof(int16_t),
    };
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    esp_media_stream_id_t bg_stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t fg_stream = (esp_media_stream_id_t)1;

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, bg_stream,
                                                         PLAYER_FAKE_WAV_STEREO_48K_URL));
    esp_player_mix_cfg_t bg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 0.4f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, bg_stream, &bg_cfg));

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, fg_stream, &track));
    esp_player_mix_cfg_t fg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 1.0f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_URGENT,
        .preempt_mode = ESP_PLAYER_PREEMPT_EXCLUSIVE,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, fg_stream, &fg_cfg));

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, bg_stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PLAYING, 2000));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, 0, 2000));

    static uint8_t pcm[3840];
    esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PLAYING, st);

    /* Start EXCLUSIVE fg_stream; bg_stream must be preempt-paused. */
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, fg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    bool preempted = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PAUSED, st);

    /* User calls pause() while bg_stream is preempt-paused; when fg_stream stops,
       bg_stream must remain PAUSED instead of auto-resuming. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_pause(service, bg_stream));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, fg_stream));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_FALSE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PAUSED, st);

    /* Start EXCLUSIVE fg_stream again while bg_stream is already user-paused. */
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, fg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);

    /* User calls resume() while fg_stream still holds EXCLUSIVE floor: bg_stream
       must stay PAUSED until fg_stream stops, then auto-resume to PLAYING. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_resume(service, bg_stream));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PAUSED, st);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, fg_stream));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_FALSE(preempted);
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PLAYING, 2000));

    /* Stop + play immediately after EXCLUSIVE preempt-pause (before defer task
       clears off-floor state) must clear preempt_paused so a later pause()
       actually pauses the running stream instead of short-circuiting. */
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, fg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PAUSED, st);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, bg_stream));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, bg_stream,
                                                         PLAYER_FAKE_WAV_STEREO_48K_URL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, bg_stream));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, fg_stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PLAYING, 2000));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PLAYING, st);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_pause(service, bg_stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PAUSED, 1000));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_resume(service, bg_stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PLAYING, 1000));

    esp_player_service_stop(service, bg_stream);
    vTaskDelay(pdMS_TO_TICKS(50));
    audio_ut_destroy_service(service);
}

TEST_CASE("player service validates speed and mix configuration bounds", "[esp_player_service]")
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_setup_t setup_cfg = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_apply_setup(service, &setup_cfg));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, NAN));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, INFINITY));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, 0.0f));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, -1.0f));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, 4.01f));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_speed(service, stream, 32.0f));

    esp_player_mix_cfg_t mix = {
        .active_gain = NAN,
        .duck_gain = 0.5f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &mix));
    mix.active_gain = INFINITY;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &mix));
    mix.active_gain = 1.0f;
    mix.duck_gain = NAN;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &mix));
    mix.duck_gain = 0.5f;
    mix.priority = (esp_player_priority_t)99;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, stream, &mix));

    audio_ut_destroy_service(service);
}

TEST_CASE("player service concurrent write_frame during esp_service_stop is safe", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    static uint8_t warm_pcm[3840];
    for (int i = 0; i < 10; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = warm_pcm,
            .size = sizeof(warm_pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    /* Pause so the fill queue saturates and the writer task blocks inside submit_frame. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_pause(service, stream));

    ut_feed_teardown_ctx_t feed_ctx = {
        .service = service,
        .stream = stream,
        .entered = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .stop = false,
    };
    TEST_ASSERT_NOT_NULL(feed_ctx.entered);
    TEST_ASSERT_NOT_NULL(feed_ctx.done);

    ut_feed_teardown_ctx_t query_ctx = {
        .service = service,
        .stream = stream,
        .entered = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .stop = false,
    };
    TEST_ASSERT_NOT_NULL(query_ctx.entered);
    TEST_ASSERT_NOT_NULL(query_ctx.done);

    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_feed_teardown_task, "ut_feed_td", 4096,
                                          &feed_ctx, uxTaskPriorityGet(NULL), NULL));
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_query_poll_task, "ut_qry_td", 4096,
                                          &query_ctx, uxTaskPriorityGet(NULL), NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(feed_ctx.entered, pdMS_TO_TICKS(1000)));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(query_ctx.entered, pdMS_TO_TICKS(1000)));
    vTaskDelay(pdMS_TO_TICKS(80));

    /* Stop runtime while feeder and lock-free queries are in flight; must not UAF. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    feed_ctx.stop = true;
    query_ctx.stop = true;
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(feed_ctx.done, pdMS_TO_TICKS(2000)));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(query_ctx.done, pdMS_TO_TICKS(2000)));

    vSemaphoreDelete(query_ctx.entered);
    vSemaphoreDelete(query_ctx.done);
    vSemaphoreDelete(feed_ctx.entered);
    vSemaphoreDelete(feed_ctx.done);
    audio_ut_destroy_service(service);
}

TEST_CASE("player service volume works on playing mono URL and 1ch-to-2ch switch", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream,
                                                         PLAYER_FAKE_WAV_MONO_16K_URL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream, ESP_PLAYER_STATE_PLAYING, 2000));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, 0, 2000));

    /* Setting volume on a playing 1-channel URL must succeed without rolling back. */
    uint8_t vol = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream, 50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream, &vol));
    TEST_ASSERT_EQUAL(50, vol);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream, 0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_volume(service, stream, &vol));
    TEST_ASSERT_EQUAL(0, vol);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, stream));

    /* Switch the same slot from 1ch feed to 2ch stereo URL and mute: sample_info
       from the 1ch feed must not leave channel 1 unmuted. */
    esp_media_track_info_t mono_track = make_audio_track(1);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &mono_track));
    static uint8_t mono_pcm[640];
    memset(mono_pcm, 0x20, sizeof(mono_pcm));
    for (int i = 0; i < 4; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = mono_pcm,
            .size = sizeof(mono_pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, stream));

    int prev_pcm = cap.pcm_count;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream,
                                                         PLAYER_FAKE_WAV_STEREO_16K_URL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream, ESP_PLAYER_STATE_PLAYING, 2000));
    TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, prev_pcm, 2000));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_volume(service, stream, 0));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, stream));
    audio_ut_destroy_service(service);
}

TEST_CASE("player service EXCLUSIVE preemption flushes ON_PREEMPT_DROP stream", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    esp_media_stream_id_t bg_stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t fg_stream = (esp_media_stream_id_t)1;

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, bg_stream, &track));
    esp_player_mix_cfg_t bg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 0.4f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, bg_stream, &bg_cfg));

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, fg_stream, &track));
    esp_player_mix_cfg_t fg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 1.0f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_URGENT,
        .preempt_mode = ESP_PLAYER_PREEMPT_EXCLUSIVE,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, fg_stream, &fg_cfg));

    static uint8_t pcm[3840];
    for (int i = 0; i < 12; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    esp_player_state_t st = ESP_PLAYER_STATE_IDLE;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PLAYING, st);

    /* Rejected set_mix_cfg while mixer is running must not corrupt active mix state. */
    esp_player_mix_cfg_t bad_cfg = bg_cfg;
    bad_cfg.on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_set_mix_cfg(service, bg_stream, &bad_cfg));

    /* Start EXCLUSIVE fg_stream: DROP bg_stream must immediately stop and stay
       preempted even as new frames are pushed (dropped without restarting). */
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, fg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    bool preempted = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);

    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)(20 + i) * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &frame));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);

    /* An EOS tail frame arriving while bg_stream is preempt-dropped must also
       be discarded instead of restarting the stopped player. */
    esp_media_frame_t eos_frame = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
        .pts = 500,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &eos_frame));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);

    /* Video frames (normal and EOS) on the A/V write path must likewise be
       discarded while preempt-dropped instead of rebuilding the stopped player. */
    int dummy_video_render = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_video_render(service, &dummy_video_render));
    esp_media_track_info_t vtrack = make_video_track(2);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, bg_stream, &vtrack));
    uint8_t dummy_jpeg[64] = {0xFF, 0xD8, 0xFF, 0xD9};
    esp_media_frame_t vframe = {
        .track_id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = dummy_jpeg,
        .size = sizeof(dummy_jpeg),
        .pts = 520,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &vframe));
    vframe.flags = ESP_MEDIA_FRAME_FLAG_EOS;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &vframe));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);

    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_video_render(service, NULL));

    /* Stop EXCLUSIVE fg_stream: bg_stream leaves preempted and restarts on next write. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_stop(service, fg_stream));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_FALSE(preempted);

    for (int i = 0; i < 8; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)(30 + i) * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_PLAYING, st);

    esp_player_service_stop(service, bg_stream);
    audio_ut_destroy_service(service);
}

TEST_CASE("player service concurrent transport and apply_setup during stop is safe", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {0};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));

    esp_media_stream_id_t stream1 = (esp_media_stream_id_t)1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_url(service, stream1,
                                                         PLAYER_FAKE_WAV_STEREO_48K_URL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_play(service, stream1));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream1, ESP_PLAYER_STATE_PLAYING, 2000));

    ut_feed_teardown_ctx_t churn = {
        .service = service,
        .stream = ESP_MEDIA_DEFAULT_STREAM,
        .entered = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .stop = false,
    };
    TEST_ASSERT_NOT_NULL(churn.entered);
    TEST_ASSERT_NOT_NULL(churn.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_transport_churn_task, "ut_url_td", 6144,
                                          &churn, uxTaskPriorityGet(NULL), NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(churn.entered, pdMS_TO_TICKS(1000)));
    vTaskDelay(pdMS_TO_TICKS(40));

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    churn.stop = true;
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(churn.done, pdMS_TO_TICKS(3000)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));

    esp_player_service_stream_info_t sinfo = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_stream_info(service, ESP_MEDIA_DEFAULT_STREAM, &sinfo));
    TEST_ASSERT_NULL(sinfo.player);
    TEST_ASSERT_NULL(sinfo.mixer_stream);

    vSemaphoreDelete(churn.entered);
    vSemaphoreDelete(churn.done);
    audio_ut_destroy_service(service);
}

/* Consume one FINISHED at a time. The next round may already be playing. */
static void assert_round_finished(esp_player_service_t *service, playback_wait_ctx_t *wait,
                                  esp_player_state_t expected_state)
{
    EventBits_t got = audio_ut_wait_playback(wait, UT_PLAYBACK_FINISHED_BIT | UT_PLAYBACK_ERROR_BIT, 5000);
    TEST_ASSERT_EQUAL(0, got & UT_PLAYBACK_ERROR_BIT);
    TEST_ASSERT_NOT_EQUAL(0, got & UT_PLAYBACK_FINISHED_BIT);
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, ESP_MEDIA_DEFAULT_STREAM, expected_state, 1000));
}

TEST_CASE("player service linked provider empty EOS triggers FINISHED across rounds", "[esp_player_service]")
{
    esp_media_track_info_t track = make_audio_track(1);
    mock_source_t source;
    init_source(&source, &track, 1);

    audio_ut_capture_ctx_t cap = {.pcm_bytes_per_second = 48000 * 2 * sizeof(int16_t)};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    esp_player_service_t *sink = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &sink));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(sink, &fixed_info, audio_ut_writer, &cap));

    playback_wait_ctx_t wait = {
        .events = xEventGroupCreate(),
    };
    TEST_ASSERT_NOT_NULL(wait.events);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(sink, playback_event_cb, &wait));

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(&source.service),
                                                     ESP_MEDIA_DEFAULT_STREAM,
                                                     ESP_SERVICE_BASE(sink),
                                                     ESP_MEDIA_DEFAULT_STREAM));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(sink)));

    for (int round = 0; round < 2; round++) {
        int prev_pcm = cap.pcm_count;
        TEST_ASSERT_EQUAL(5, audio_ut_push_link_pcm(source.mngr, 5, (uint8_t)(0x10 + round * 0x20), 1));
        TEST_ASSERT_TRUE(audio_ut_wait_pcm_above(&cap, prev_pcm, 2000));
        if (round == 1) {
            assert_round_finished(sink, &wait, ESP_PLAYER_STATE_PLAYING);
        }

        esp_media_frame_t empty_eos = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = NULL,
            .size = 0,
            .pts = 100,
            .flags = ESP_MEDIA_FRAME_FLAG_EOS,
        };
        /* A duplicate EOS must not stall the BLOCK reader before the next utterance. */
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_frame(source.mngr, &empty_eos, 500));
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_frame(source.mngr, &empty_eos, 500));
    }
    assert_round_finished(sink, &wait, ESP_PLAYER_STATE_FINISHED);

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(source.mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(sink, NULL, NULL));
    vEventGroupDelete(wait.events);
    audio_ut_destroy_service(sink);
    deinit_source(&source);
}

TEST_CASE("player service feed empty EOS guards and multi-round FINISHED", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {.pcm_bytes_per_second = 48000 * 2 * sizeof(int16_t)};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    playback_wait_ctx_t wait = {
        .events = xEventGroupCreate(),
    };
    TEST_ASSERT_NOT_NULL(wait.events);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(service, playback_event_cb, &wait));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &track));

    /* Invalid empty frames and NULL payload must be rejected. */
    uint8_t dummy = 0;
    esp_media_frame_t bad_no_eos = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 0,
        .pts = 0,
        .flags = 0,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_write_frame(service, stream, &bad_no_eos));

    bad_no_eos.data = &dummy;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_write_frame(service, stream, &bad_no_eos));

    esp_media_frame_t bad_null_payload = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 16,
        .pts = 0,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_player_service_write_frame(service, stream, &bad_null_payload));

    /* Empty EOS on IDLE must be a no-op without starting the player. */
    esp_media_frame_t empty_eos = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 0,
        .pts = 0,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &empty_eos));
    EventBits_t got = audio_ut_wait_playback(&wait,
                                             UT_PLAYBACK_PLAYED_BIT | UT_PLAYBACK_FINISHED_BIT | UT_PLAYBACK_ERROR_BIT,
                                             100);
    TEST_ASSERT_EQUAL(0, got);
    esp_player_state_t st = ESP_PLAYER_STATE_ERROR;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_IDLE, st);
    TEST_ASSERT_EQUAL(0, cap.pcm_count);

    /* Queue the next utterance while the previous PCM is still draining. */
    static uint8_t pcm[3840];
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < 4; i++) {
            memset(pcm, (uint8_t)(i + round * 10), sizeof(pcm));
            esp_media_frame_t frame = {
                .track_id = 1,
                .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
                .data = pcm,
                .size = sizeof(pcm),
                .pts = (int64_t)i * 20,
            };
            TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
        }

        if (round == 1) {
            assert_round_finished(service, &wait, ESP_PLAYER_STATE_PLAYING);
        }
        empty_eos.pts = 80;
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &empty_eos));
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &empty_eos));
    }
    assert_round_finished(service, &wait, ESP_PLAYER_STATE_FINISHED);

    /* Duplicate empty EOS while FINISHED must also be a no-op. */
    xEventGroupClearBits(wait.events, UT_PLAYBACK_PLAYED_BIT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &empty_eos));
    got = audio_ut_wait_playback(&wait,
                                 UT_PLAYBACK_PLAYED_BIT | UT_PLAYBACK_FINISHED_BIT | UT_PLAYBACK_ERROR_BIT,
                                 100);
    TEST_ASSERT_EQUAL(0, got);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_FINISHED, st);

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_event_cb(service, NULL, NULL));
    vEventGroupDelete(wait.events);
    audio_ut_destroy_service(service);
}

#if CONFIG_ESP_PLAYER_ENABLE_VIDEO
TEST_CASE("player service A/V feed clears stale EOS on invalidated session", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {.pcm_bytes_per_second = 48000 * 2 * sizeof(int16_t)};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    int dummy_video_render = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_video_render(service, &dummy_video_render));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));

    esp_media_stream_id_t stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_track_info_t atrack = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    atrack.info.audio.codec = ESP_FOURCC_PCM;
    atrack.info.audio.sample_rate = 48000;
    atrack.info.audio.bits_per_sample = 16;
    atrack.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &atrack));

    static uint8_t pcm[3840];
    for (int i = 0; i < 4; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &frame));
    }
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream, ESP_PLAYER_STATE_PLAYING, 1000));

    esp_media_frame_t empty_eos = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 0,
        .pts = 80,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &empty_eos));
    /* Pause while EOS is pending so the old session cannot finish draining on its own. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_pause(service, stream));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream, ESP_PLAYER_STATE_PAUSED, 1000));

    /* Adding a late video track invalidates the running feed session; the next
       data write must clear stale feed_eos_mask and rebuild instead of timing out. */
    esp_media_track_info_t vtrack = make_video_track(2);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, stream, &vtrack));

    esp_media_frame_t next_aframe = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
        .pts = 100,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &next_aframe));

    uint8_t dummy_jpeg[64] = {0xFF, 0xD8, 0xFF, 0xD9};
    esp_media_frame_t next_vframe = {
        .track_id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = dummy_jpeg,
        .size = sizeof(dummy_jpeg),
        .pts = 100,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, stream, &next_vframe));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, stream, ESP_PLAYER_STATE_PLAYING, 1000));

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    audio_ut_destroy_service(service);
}
#endif  /* CONFIG_ESP_PLAYER_ENABLE_VIDEO */

TEST_CASE("player service EXCLUSIVE DROP preempt during drain does not restart victim", "[esp_player_service]")
{
    audio_ut_capture_ctx_t cap = {.pcm_bytes_per_second = 48000 * 2 * sizeof(int16_t)};
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    esp_player_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_create(&cfg, &service));

    esp_player_service_pcm_fmt_t fixed_info = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, audio_ut_setup_custom(service, &fixed_info, audio_ut_writer, &cap));

    esp_media_stream_id_t bg_stream = ESP_MEDIA_DEFAULT_STREAM;
    esp_media_stream_id_t fg_stream = (esp_media_stream_id_t)1;
    esp_player_mix_cfg_t bg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 0.5f,
        .transition_ms = 20,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    esp_player_mix_cfg_t fg_cfg = {
        .active_gain = 1.0f,
        .duck_gain = 0.5f,
        .transition_ms = 20,
        .priority = ESP_PLAYER_PRIO_NOTIFY,
        .preempt_mode = ESP_PLAYER_PREEMPT_EXCLUSIVE,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, bg_stream, &bg_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_mix_cfg(service, fg_stream, &fg_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));

    esp_media_track_info_t track = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    track.info.audio.codec = ESP_FOURCC_PCM;
    track.info.audio.sample_rate = 48000;
    track.info.audio.bits_per_sample = 16;
    track.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, bg_stream, &track));
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_set_track(service, fg_stream, &track));

    static uint8_t pcm[3840];
    for (int i = 0; i < 20; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &frame));
    }
    esp_media_frame_t empty_eos = {
        .track_id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = NULL,
        .size = 0,
        .pts = 400,
        .flags = ESP_MEDIA_FRAME_FLAG_EOS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, bg_stream, &empty_eos));
    TEST_ASSERT_TRUE(ut_wait_stream_state(service, bg_stream, ESP_PLAYER_STATE_PLAYING, 1000));

    ut_single_write_ctx_t wctx = {
        .service = service,
        .stream = bg_stream,
        .entered = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .ret = ESP_FAIL,
    };
    TEST_ASSERT_NOT_NULL(wctx.entered);
    TEST_ASSERT_NOT_NULL(wctx.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(ut_single_write_task, "ut_drain_wr", 6144,
                                          &wctx, uxTaskPriorityGet(NULL), NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(wctx.entered, pdMS_TO_TICKS(1000)));
    vTaskDelay(pdMS_TO_TICKS(40));

    /* Preempt bg_stream with EXCLUSIVE fg_stream while ut_single_write_task is
       polling inside wait_feed_drain_locked(). */
    for (int i = 0; i < 5; i++) {
        esp_media_frame_t frame = {
            .track_id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = pcm,
            .size = sizeof(pcm),
            .pts = (int64_t)i * 20,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_write_frame(service, fg_stream, &frame));
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(wctx.done, pdMS_TO_TICKS(2000)));
    TEST_ASSERT_EQUAL(ESP_OK, wctx.ret);
    vTaskDelay(pdMS_TO_TICKS(80));

    bool preempted = false;
    esp_player_state_t st = ESP_PLAYER_STATE_ERROR;
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_preempt_state(service, bg_stream, &preempted));
    TEST_ASSERT_TRUE(preempted);
    TEST_ASSERT_EQUAL(ESP_OK, esp_player_service_get_state(service, bg_stream, &st));
    TEST_ASSERT_EQUAL(ESP_PLAYER_STATE_STOPPED, st);

    vSemaphoreDelete(wctx.entered);
    vSemaphoreDelete(wctx.done);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    audio_ut_destroy_service(service);
}
