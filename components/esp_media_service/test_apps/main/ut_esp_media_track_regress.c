/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/* Regression tests for the track manager read/abort protocol and the dummy services */

#include <string.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "unity.h"
#include "unity_test_utils.h"
#include "esp_fourcc.h"
#include "esp_media_service.h"
#include "esp_media_provider.h"
#include "esp_media_track.h"
#include "esp_media_dummy_service.h"
#include "esp_service.h"

#define REG_PAYLOAD_SIZE  32
#define REG_CACHE_SIZE    1024
#define REG_TASK_STACK    4096
#define REG_EVT_DONE      BIT0
#define REG_EVT_PEER      BIT1
#define REG_EVT_CACHE     BIT2
#define REG_SHORT_MS      200
#define REG_BLOCK_MS      2000
#define REG_WAIT_MS       5000

typedef struct {
    esp_media_track_mngr_t *mngr;
    esp_media_provider_t   *provider;
    EventGroupHandle_t      eg;
    volatile esp_err_t      ret;
    TaskHandle_t            task;
} reg_task_ctx_t;

typedef struct {
    int                     updated_count;
    esp_media_track_info_t  last_info;
} reg_event_ctx_t;

static esp_media_track_info_t reg_audio_info(uint16_t id, uint32_t sample_rate)
{
    esp_media_track_info_t info = {
        .id = id,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    info.info.audio.codec = ESP_FOURCC_PCM;
    info.info.audio.sample_rate = sample_rate;
    info.info.audio.bits_per_sample = 16;
    info.info.audio.channel = 1;
    return info;
}

static esp_media_track_info_t reg_video_info(uint16_t id)
{
    esp_media_track_info_t info = {
        .id = id,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
    };
    info.info.video.codec = ESP_FOURCC_H264;
    info.info.video.width = 320;
    info.info.video.height = 240;
    info.info.video.fps = 15;
    return info;
}

static void reg_add_internal_track(esp_media_track_mngr_t *mngr, const esp_media_track_info_t *info)
{
    esp_media_track_mngr_track_cfg_t track_cfg = {
        .info = *info,
        .cache_cfg = {
            .cache_type = ESP_MEDIA_TRACK_CACHE_INTERNAL,
            .track_cache = {
                .cache_size = REG_CACHE_SIZE,
            },
        },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_add_track(mngr, &track_cfg));
}

static void reg_create_mngr(bool global, esp_media_track_mngr_t **out_mngr, esp_media_provider_t *out_provider)
{
    esp_media_track_mngr_cfg_t cfg = {
        .max_track_num = 2,
        .use_global_cache = global,
        .global_cache = {
            .cache_size = REG_CACHE_SIZE,
        },
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_create(&cfg, out_mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_get_provider(*out_mngr, out_provider));
}

static void reg_write(esp_media_track_mngr_t *mngr, esp_media_track_type_t type, uint16_t id, uint32_t seed)
{
    uint8_t payload[REG_PAYLOAD_SIZE];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(seed + i);
    }
    esp_media_frame_t frame = {
        .type = type,
        .track_id = id,
        .data = payload,
        .size = sizeof(payload),
        .pts = seed,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_frame(mngr, &frame, 0));
}

static void reg_expect_frame(const esp_media_frame_t *frame, esp_media_track_type_t type, uint32_t seed)
{
    TEST_ASSERT_EQUAL(type, frame->type);
    TEST_ASSERT_EQUAL(seed, (uint32_t)frame->pts);
    TEST_ASSERT_EQUAL(REG_PAYLOAD_SIZE, frame->size);
    for (size_t i = 0; i < REG_PAYLOAD_SIZE; i++) {
        TEST_ASSERT_EQUAL_UINT8((uint8_t)(seed + i), ((uint8_t *)frame->data)[i]);
    }
}

static void reg_acquire_expect(esp_media_provider_t *provider, esp_media_track_type_t type, uint32_t seed)
{
    esp_media_frame_t frame = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(provider, &frame, 0));
    reg_expect_frame(&frame, type, seed);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(provider, &frame));
}

TEST_CASE("track held frame rejects second acquire without consuming", "[esp_media_service][media_track_io]")
{
    /* Per-track queue: a second acquire while holding used to consume the held frame. */
    esp_media_track_mngr_t *mngr = NULL;
    esp_media_provider_t provider = {0};
    reg_create_mngr(false, &mngr, &provider);
    esp_media_track_info_t audio = reg_audio_info(1, 16000);
    reg_add_internal_track(mngr, &audio);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 10);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 20);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 30);

    esp_media_frame_t held = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(&provider, &held, 0));
    esp_media_frame_t second = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_provider_acquire_frame(&provider, &second, 0));
    reg_expect_frame(&held, ESP_MEDIA_TRACK_TYPE_AUDIO, 10);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(&provider, &held));
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 20);
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 30);
    /* Balanced queue user count: abort must return instead of blocking in wakeup. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));

    /* Global cache: two consumers share one queue. */
    reg_create_mngr(true, &mngr, &provider);
    esp_media_track_info_t video = reg_video_info(2);
    reg_add_internal_track(mngr, &audio);
    reg_add_internal_track(mngr, &video);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 40);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_VIDEO, 2, 50);
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 60);

    memset(&held, 0, sizeof(held));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(&provider, &held, 0));
    memset(&second, 0, sizeof(second));
    second.type = ESP_MEDIA_TRACK_TYPE_VIDEO;
    second.track_id = 2;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_provider_acquire_frame(&provider, &second, 0));
    reg_expect_frame(&held, ESP_MEDIA_TRACK_TYPE_AUDIO, 40);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(&provider, &held));
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_VIDEO, 50);
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 60);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_write_abort(mngr));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));
}

static void reg_event_cb(esp_media_provider_event_t event, const esp_media_track_info_t *info, void *ctx)
{
    reg_event_ctx_t *evt = (reg_event_ctx_t *)ctx;
    if (event == ESP_MEDIA_PROVIDER_EVENT_TRACK_UPDATED && info != NULL) {
        evt->updated_count++;
        evt->last_info = *info;
    }
}

TEST_CASE("track update A B A before consume delivers both updates", "[esp_media_service][media_track_io]")
{
    esp_media_track_mngr_t *mngr = NULL;
    esp_media_provider_t provider = {0};
    reg_create_mngr(false, &mngr, &provider);
    esp_media_track_info_t info_a = reg_audio_info(1, 16000);
    esp_media_track_info_t info_b = reg_audio_info(1, 48000);
    reg_add_internal_track(mngr, &info_a);
    reg_event_ctx_t evt = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_set_event_cb(&provider, reg_event_cb, &evt));

    /* Same as the added info: no update frame. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_update_track(mngr, 0, &info_a));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_update_track(mngr, 0, &info_b));
    /* Repeated B is a no-op, A again must still be queued. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_update_track(mngr, 0, &info_b));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_update_track(mngr, 0, &info_a));

    for (int i = 0; i < 2; i++) {
        esp_media_frame_t frame = {
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .track_id = 1,
        };
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_acquire_frame(&provider, &frame, 0));
        TEST_ASSERT_TRUE((frame.flags & ESP_MEDIA_FRAME_FLAG_TRACK_CHANGED) != 0);
        TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_release_frame(&provider, &frame));
    }
    esp_media_frame_t empty = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_media_provider_acquire_frame(&provider, &empty, 0));
    TEST_ASSERT_EQUAL(2, evt.updated_count);
    TEST_ASSERT_EQUAL(16000, evt.last_info.info.audio.sample_rate);
    esp_media_track_info_t now = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_get_track_info(&provider, 0, &now));
    TEST_ASSERT_EQUAL(16000, now.info.audio.sample_rate);

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_set_event_cb(&provider, NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));
}

static void reg_abort_task(void *arg)
{
    reg_task_ctx_t *ctx = (reg_task_ctx_t *)arg;
    ctx->ret = esp_media_provider_abort(ctx->provider);
    xEventGroupSetBits(ctx->eg, REG_EVT_DONE);
    vTaskSuspend(NULL);
}

TEST_CASE("provider abort from another task leaves acquired write frame to writer",
          "[esp_media_service][media_track_io]")
{
    esp_media_track_mngr_t *mngr = NULL;
    esp_media_provider_t provider = {0};
    reg_create_mngr(false, &mngr, &provider);
    esp_media_track_info_t audio = reg_audio_info(1, 16000);
    reg_add_internal_track(mngr, &audio);

    esp_media_frame_t wframe = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_acquire_frame(mngr, &wframe, REG_PAYLOAD_SIZE, 0));

    reg_task_ctx_t ctx = {
        .mngr = mngr,
        .provider = &provider,
        .eg = xEventGroupCreate(),
        .ret = ESP_FAIL,
    };
    TEST_ASSERT_NOT_NULL(ctx.eg);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_abort_task, "reg_abort", REG_TASK_STACK, &ctx,
                                          uxTaskPriorityGet(NULL), &ctx.task));
    /* The write lock belongs to this task: abort must wait for the writer, not release it. */
    EventBits_t bits = xEventGroupWaitBits(ctx.eg, REG_EVT_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_SHORT_MS));
    TEST_ASSERT_EQUAL(0, bits & REG_EVT_DONE);

    memset(wframe.data, 0x5a, REG_PAYLOAD_SIZE);
    wframe.size = REG_PAYLOAD_SIZE;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_track_write_frame(mngr, &wframe, 0));
    bits = xEventGroupWaitBits(ctx.eg, REG_EVT_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_WAIT_MS));
    TEST_ASSERT_EQUAL(REG_EVT_DONE, bits & REG_EVT_DONE);
    TEST_ASSERT_EQUAL(ESP_OK, ctx.ret);

    /* Flow resumes after clear. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_clear_abort(mngr));
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 70);
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 70);

    unity_utils_task_delete(ctx.task);
    vEventGroupDelete(ctx.eg);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));
}

static void reg_foreign_write_task(void *arg)
{
    reg_task_ctx_t *ctx = (reg_task_ctx_t *)arg;
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    ctx->ret = esp_media_track_write_frame(ctx->mngr, &frame, 0);
    xEventGroupSetBits(ctx->eg, REG_EVT_PEER);
    vTaskSuspend(NULL);
}

static void reg_cache_switch_task(void *arg)
{
    reg_task_ctx_t *ctx = (reg_task_ctx_t *)arg;
    ctx->ret = esp_media_track_mngr_set_global_cache(ctx->mngr, true, REG_CACHE_SIZE);
    xEventGroupSetBits(ctx->eg, REG_EVT_CACHE);
    vTaskSuspend(NULL);
}

TEST_CASE("in-progress abort keeps foreign write and cache switch from stealing the write lock",
          "[esp_media_service][media_track_io]")
{
    esp_media_track_mngr_t *mngr = NULL;
    esp_media_provider_t provider = {0};
    reg_create_mngr(false, &mngr, &provider);
    esp_media_track_info_t audio = reg_audio_info(1, 16000);
    reg_add_internal_track(mngr, &audio);

    esp_media_frame_t wframe = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_acquire_frame(mngr, &wframe, REG_PAYLOAD_SIZE, 0));

    EventGroupHandle_t eg = xEventGroupCreate();
    TEST_ASSERT_NOT_NULL(eg);
    reg_task_ctx_t abort_ctx = {
        .mngr = mngr,
        .provider = &provider,
        .eg = eg,
        .ret = ESP_FAIL,
    };
    reg_task_ctx_t write_ctx = {
        .mngr = mngr,
        .provider = &provider,
        .eg = eg,
        .ret = ESP_FAIL,
    };
    reg_task_ctx_t cache_ctx = {
        .mngr = mngr,
        .provider = &provider,
        .eg = eg,
        .ret = ESP_FAIL,
    };
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_abort_task, "reg_abort", REG_TASK_STACK, &abort_ctx,
                                          uxTaskPriorityGet(NULL), &abort_ctx.task));
    EventBits_t bits = xEventGroupWaitBits(eg, REG_EVT_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_SHORT_MS));
    TEST_ASSERT_EQUAL(0, bits & REG_EVT_DONE);

    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_foreign_write_task, "reg_write", REG_TASK_STACK, &write_ctx,
                                          uxTaskPriorityGet(NULL), &write_ctx.task));
    bits = xEventGroupWaitBits(eg, REG_EVT_PEER, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_WAIT_MS));
    TEST_ASSERT_EQUAL(REG_EVT_PEER, bits & REG_EVT_PEER);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, write_ctx.ret);
    bits = xEventGroupWaitBits(eg, REG_EVT_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_SHORT_MS));
    TEST_ASSERT_EQUAL(0, bits & REG_EVT_DONE);

    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_cache_switch_task, "reg_cache", REG_TASK_STACK, &cache_ctx,
                                          uxTaskPriorityGet(NULL), &cache_ctx.task));
    bits = xEventGroupWaitBits(eg, REG_EVT_CACHE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_SHORT_MS));
    TEST_ASSERT_EQUAL(0, bits & REG_EVT_CACHE);

    memset(wframe.data, 0x5a, REG_PAYLOAD_SIZE);
    wframe.size = REG_PAYLOAD_SIZE;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_track_write_frame(mngr, &wframe, 0));
    bits = xEventGroupWaitBits(eg, REG_EVT_DONE | REG_EVT_CACHE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_WAIT_MS));
    TEST_ASSERT_EQUAL(REG_EVT_DONE | REG_EVT_CACHE, bits & (REG_EVT_DONE | REG_EVT_CACHE));
    TEST_ASSERT_EQUAL(ESP_OK, abort_ctx.ret);
    TEST_ASSERT_EQUAL(ESP_OK, cache_ctx.ret);

    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 90);
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 90);

    unity_utils_task_delete(abort_ctx.task);
    unity_utils_task_delete(write_ctx.task);
    unity_utils_task_delete(cache_ctx.task);
    vEventGroupDelete(eg);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));
}

static void reg_blocked_reader_task(void *arg)
{
    reg_task_ctx_t *ctx = (reg_task_ctx_t *)arg;
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .track_id = 1,
    };
    ctx->ret = esp_media_provider_acquire_frame(ctx->provider, &frame, REG_BLOCK_MS);
    if (ctx->ret == ESP_OK) {
        esp_media_provider_release_frame(ctx->provider, &frame);
    }
    xEventGroupSetBits(ctx->eg, REG_EVT_DONE);
    vTaskSuspend(NULL);
}

TEST_CASE("set global cache with blocked reader wakes it before rebuilding", "[esp_media_service][media_track_io]")
{
    esp_media_track_mngr_t *mngr = NULL;
    esp_media_provider_t provider = {0};
    reg_create_mngr(false, &mngr, &provider);
    esp_media_track_info_t audio = reg_audio_info(1, 16000);
    reg_add_internal_track(mngr, &audio);

    reg_task_ctx_t ctx = {
        .mngr = mngr,
        .provider = &provider,
        .eg = xEventGroupCreate(),
        .ret = ESP_FAIL,
    };
    TEST_ASSERT_NOT_NULL(ctx.eg);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_blocked_reader_task, "reg_reader", REG_TASK_STACK, &ctx,
                                          uxTaskPriorityGet(NULL), &ctx.task));
    vTaskDelay(pdMS_TO_TICKS(REG_SHORT_MS / 2));

    /* The reader blocks in the per-track queue that this call destroys. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_set_global_cache(mngr, true, REG_CACHE_SIZE));
    EventBits_t bits = xEventGroupWaitBits(ctx.eg, REG_EVT_DONE, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(REG_BLOCK_MS / 2));
    TEST_ASSERT_EQUAL(REG_EVT_DONE, bits & REG_EVT_DONE);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ctx.ret);

    /* Rebuilt global queue is usable and abort is cleared. */
    reg_write(mngr, ESP_MEDIA_TRACK_TYPE_AUDIO, 1, 80);
    reg_acquire_expect(&provider, ESP_MEDIA_TRACK_TYPE_AUDIO, 80);

    unity_utils_task_delete(ctx.task);
    vEventGroupDelete(ctx.eg);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_track_mngr_destroy(mngr));
}

#if CONFIG_ESP_MEDIA_DUMMY_SERVICE_SRC_SUPPORT && CONFIG_ESP_MEDIA_DUMMY_SERVICE_SINK_SUPPORT
TEST_CASE("dummy sink rejects unlink while running", "[esp_media_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    esp_media_dummy_service_cfg_t sink_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    sink_cfg.role = ESP_MEDIA_ROLE_SINK;
    sink_cfg.max_stream_num = 1;
    esp_media_dummy_service_t *src = NULL;
    esp_media_dummy_service_t *sink = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    TEST_ESP_OK(esp_media_dummy_service_create(&sink_cfg, &sink));
    esp_media_track_info_t audio = reg_audio_info(0, 16000);
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, 0, &audio));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(sink), 0));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    vTaskDelay(pdMS_TO_TICKS(REG_SHORT_MS / 2));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(sink), 0));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(sink), 0));

    TEST_ESP_OK(esp_media_dummy_service_destroy(sink));
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
}
#endif  /* CONFIG_ESP_MEDIA_DUMMY_SERVICE_SRC_SUPPORT && CONFIG_ESP_MEDIA_DUMMY_SERVICE_SINK_SUPPORT */

#if CONFIG_ESP_MEDIA_DUMMY_SERVICE_SRC_SUPPORT
static void reg_encoded_read_task(void *arg)
{
    reg_task_ctx_t *ctx = (reg_task_ctx_t *)arg;
    static uint8_t buffer[4096];
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = buffer,
        .size = sizeof(buffer),
    };
    ctx->ret = esp_media_provider_read_frame(ctx->provider, &frame, REG_SHORT_MS);
    xEventGroupSetBits(ctx->eg, REG_EVT_DONE);
    vTaskSuspend(NULL);
}

TEST_CASE("dummy encoded read_frame returns after source stop", "[esp_media_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    esp_media_track_info_t audio = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio.codec = ESP_FOURCC_AAC,
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, 0, &audio));
    esp_media_provider_t provider = {0};
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(src), 0, &provider));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    vTaskDelay(pdMS_TO_TICKS(REG_SHORT_MS / 2));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));

    /* After stop the inner provider is aborted: the read must end, not spin. */
    reg_task_ctx_t ctx = {
        .provider = &provider,
        .eg = xEventGroupCreate(),
        .ret = ESP_OK,
    };
    TEST_ASSERT_NOT_NULL(ctx.eg);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(reg_encoded_read_task, "reg_enc_read", REG_TASK_STACK, &ctx,
                                          uxTaskPriorityGet(NULL), &ctx.task));
    EventBits_t bits = xEventGroupWaitBits(ctx.eg, REG_EVT_DONE, pdFALSE, pdTRUE, pdMS_TO_TICKS(REG_WAIT_MS));
    TEST_ASSERT_EQUAL(REG_EVT_DONE, bits & REG_EVT_DONE);
    TEST_ASSERT_NOT_EQUAL(ESP_OK, ctx.ret);

    unity_utils_task_delete(ctx.task);
    vEventGroupDelete(ctx.eg);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
}
#endif  /* CONFIG_ESP_MEDIA_DUMMY_SERVICE_SRC_SUPPORT */
