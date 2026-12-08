/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "unity.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "esp_fourcc.h"
#include "esp_media_dummy_service.h"
#include "esp_muxer_service.h"
#include "esp_muxer_service_ops.h"
#include "esp_service.h"
#include "esp_vfs.h"
#include "ts_muxer.h"

void esp_muxer_service_ut_force_link(void)  { }

TEST_CASE("muxer service create deinit is sink", "[esp_muxer_service]")
{
    esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&cfg, &muxer));

    esp_media_role_t role = ESP_MEDIA_ROLE_NONE;
    TEST_ESP_OK(esp_media_service_get_role(ESP_SERVICE_BASE(muxer), &role));
    TEST_ASSERT_EQUAL(ESP_MEDIA_ROLE_SINK, role);
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
}

TEST_CASE("muxer service start fails when no source is linked", "[esp_muxer_service]")
{
    esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&cfg, &muxer));

    TEST_ESP_OK(esp_muxer_service_set_storage_url(muxer, "/fake/default.ts"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(muxer)));

    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
}

TEST_CASE("muxer service setup and storage url require stopped state", "[esp_muxer_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    src_cfg.name = "muxer_dummy_src";
    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    ts_muxer_register();

    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = {
            .codec = ESP_FOURCC_AAC,
            .sample_rate = 16000,
            .bits_per_sample = 16,
            .channel = 1,
        },
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, ESP_MEDIA_DEFAULT_STREAM, &audio));

    esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&cfg, &muxer));

    TEST_ESP_OK(esp_muxer_service_set_storage_url(muxer, "/fake/default.ts"));
    /* Start needs a linked source; the source itself stays stopped so no file is written */
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(muxer)));

    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_muxer_service_setup(muxer, &setup));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_muxer_service_set_storage_url(muxer, "/fake/next.mp4"));

    const uint8_t *data = NULL;
    size_t size = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_muxer_service_acquire_streaming_data(muxer, &data, &size, 0));

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(muxer)));
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
    esp_muxer_unreg_all();
}

TEST_CASE("muxer service setup rejects MP4 with streaming", "[esp_muxer_service]")
{
    esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&cfg, &muxer));

    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.muxer_type = ESP_MUXER_TYPE_MP4;
    setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_muxer_service_setup(muxer, &setup));
    setup.mode = ESP_MUXER_SERVICE_MODE_BOTH;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_muxer_service_setup(muxer, &setup));
    setup.mode = ESP_MUXER_SERVICE_MODE_STORAGE_ONLY;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));

    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
}

TEST_CASE("muxer service storage url extension decides type over later setup", "[esp_muxer_service]")
{
    esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&cfg, &muxer));

    TEST_ESP_OK(esp_muxer_service_set_storage_url(muxer, "/fake/clip.mp4"));
    /* Default TS setup with streaming: the ".mp4" URL keeps the type MP4, which cannot stream */
    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.mode = ESP_MUXER_SERVICE_MODE_BOTH;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_muxer_service_setup(muxer, &setup));
    /* Streaming only ignores the storage URL */
    setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));

    /* NULL clears the URL, so the setup type applies again */
    TEST_ESP_OK(esp_muxer_service_set_storage_url(muxer, NULL));
    setup.mode = ESP_MUXER_SERVICE_MODE_BOTH;
    setup.storage_dir = "/fake/dir";
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));

    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
}

TEST_CASE("muxer service streams TS bytes from dummy source", "[esp_muxer_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    src_cfg.name = "muxer_dummy_src";
    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    ts_muxer_register();

    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = {
            .codec = ESP_FOURCC_AAC,
            .sample_rate = 16000,
            .bits_per_sample = 16,
            .channel = 1,
        },
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, ESP_MEDIA_DEFAULT_STREAM, &audio));

    esp_muxer_service_cfg_t muxer_cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    muxer_cfg.name = "muxer_sink";
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&muxer_cfg, &muxer));
    esp_muxer_service_setup_t muxer_setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    muxer_setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    muxer_setup.ram_cache_size = 256;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &muxer_setup));

    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));

    static uint8_t buffer[4096];
    size_t size = sizeof(buffer);
    TEST_ESP_OK(esp_muxer_service_read_streaming_data(muxer, buffer, &size, 2000));
    TEST_ASSERT_GREATER_THAN(0, size);

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(muxer)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
    esp_muxer_unreg_all();
}

TEST_CASE("muxer service skips an unsupported track and still muxes the rest", "[esp_muxer_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    src_cfg.name = "muxer_dummy_src";
    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    ts_muxer_register();

    /* RGB16 has no muxer stream. The dummy source can still publish it, ahead of AAC. */
    esp_media_track_info_t video = {
        .id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .info.video = {
            .codec = ESP_FOURCC_RGB16,
            .width = 16,
            .height = 16,
            .fps = 10,
        },
    };
    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = {
            .codec = ESP_FOURCC_AAC,
            .sample_rate = 16000,
            .bits_per_sample = 16,
            .channel = 1,
        },
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, ESP_MEDIA_DEFAULT_STREAM, &video));
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, ESP_MEDIA_DEFAULT_STREAM, &audio));

    esp_muxer_service_cfg_t muxer_cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    muxer_cfg.name = "muxer_sink";
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&muxer_cfg, &muxer));
    esp_muxer_service_setup_t muxer_setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    muxer_setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    muxer_setup.ram_cache_size = 256;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &muxer_setup));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));

    static uint8_t mixed_buffer[4096];
    size_t size = sizeof(mixed_buffer);
    TEST_ESP_OK(esp_muxer_service_read_streaming_data(muxer, mixed_buffer, &size, 2000));
    TEST_ASSERT_GREATER_THAN(0, size);

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(muxer)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
    esp_muxer_unreg_all();
}

TEST_CASE("muxer service start fails when every track is unsupported", "[esp_muxer_service]")
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    src_cfg.name = "muxer_dummy_src";
    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &src));
    ts_muxer_register();

    esp_media_track_info_t video = {
        .id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .info.video = {
            .codec = ESP_FOURCC_RGB16,
            .width = 16,
            .height = 16,
            .fps = 10,
        },
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(src, ESP_MEDIA_DEFAULT_STREAM, &video));

    esp_muxer_service_cfg_t muxer_cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    muxer_cfg.name = "muxer_sink";
    esp_muxer_service_t *muxer = NULL;
    TEST_ESP_OK(esp_muxer_service_create(&muxer_cfg, &muxer));
    esp_muxer_service_setup_t muxer_setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    muxer_setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    muxer_setup.ram_cache_size = 256;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &muxer_setup));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));

    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_service_start(ESP_SERVICE_BASE(muxer)));
    /* A failed on_start leaves the service in ERROR. Stop returns it to INITIALIZED so unlink can clear the provider. */
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(muxer)));

    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(muxer)));
    free(muxer);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
    esp_muxer_unreg_all();
}

#define MUXER_UT_STOP_TIMEOUT_MS     3000
#define MUXER_UT_SMALL_STREAM_CACHE  2048
#define MUXER_UT_FILL_WAIT_MS        1500

typedef struct {
    esp_media_dummy_service_t *src;
    esp_muxer_service_t       *muxer;
} muxer_ut_pair_t;

typedef struct {
    esp_service_t     *service;
    SemaphoreHandle_t  done;
    esp_err_t          ret;
} muxer_ut_stop_ctx_t;

static void muxer_ut_pair_create(muxer_ut_pair_t *pair, uint32_t streaming_cache_size)
{
    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    src_cfg.name = "muxer_dummy_src";
    TEST_ESP_OK(esp_media_dummy_service_create(&src_cfg, &pair->src));
    ts_muxer_register();

    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = {
            .codec = ESP_FOURCC_AAC,
            .sample_rate = 16000,
            .bits_per_sample = 16,
            .channel = 1,
        },
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(pair->src, ESP_MEDIA_DEFAULT_STREAM, &audio));

    esp_muxer_service_cfg_t muxer_cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    muxer_cfg.name = "muxer_sink";
    TEST_ESP_OK(esp_muxer_service_create(&muxer_cfg, &pair->muxer));
    esp_muxer_service_setup_t muxer_setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    muxer_setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    muxer_setup.ram_cache_size = 256;
    muxer_setup.streaming_cache_size = streaming_cache_size;
    TEST_ESP_OK(esp_muxer_service_setup(pair->muxer, &muxer_setup));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(pair->src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(pair->muxer), ESP_MEDIA_DEFAULT_STREAM));
}

static void muxer_ut_pair_destroy(muxer_ut_pair_t *pair)
{
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(pair->src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(pair->muxer), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(pair->muxer)));
    free(pair->muxer);
    TEST_ESP_OK(esp_media_dummy_service_destroy(pair->src));
    esp_muxer_unreg_all();
}

static void muxer_ut_stop_task(void *arg)
{
    muxer_ut_stop_ctx_t *ctx = (muxer_ut_stop_ctx_t *)arg;
    ctx->ret = esp_service_stop(ctx->service);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

/* Stop from a helper task so a deadlocked stop fails the test instead of hanging the runner */
static esp_err_t muxer_ut_stop_within(esp_service_t *service, uint32_t timeout_ms)
{
    /* Static: a stuck helper task may still reference it after a timeout */
    static muxer_ut_stop_ctx_t ctx;
    ctx.service = service;
    ctx.ret = ESP_FAIL;
    ctx.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(ctx.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(muxer_ut_stop_task, "ut_stop", 4096, &ctx, 5, NULL));
    if (xSemaphoreTake(ctx.done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    vSemaphoreDelete(ctx.done);
    ctx.done = NULL;
    /* Let the idle task reclaim the helper task before the leak check */
    vTaskDelay(pdMS_TO_TICKS(20));
    return ctx.ret;
}

TEST_CASE("muxer service stop returns when streaming queue is full and muxer stops first", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    /* Small queue and no reader: the worker blocks in the streaming write while holding a frame */
    muxer_ut_pair_create(&pair, MUXER_UT_SMALL_STREAM_CACHE);
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    vTaskDelay(pdMS_TO_TICKS(MUXER_UT_FILL_WAIT_MS));

    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

TEST_CASE("muxer service stop returns when streaming queue is full and source stops first", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, MUXER_UT_SMALL_STREAM_CACHE);
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    vTaskDelay(pdMS_TO_TICKS(MUXER_UT_FILL_WAIT_MS));

    /* Source abort waits for the frame held by the blocked muxer worker */
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

#define MUXER_UT_WORKER_CORE    0  /* Default muxer worker core */
#define MUXER_UT_PROBE_TIME_MS  300

static volatile bool     s_probe_stop;
static volatile bool     s_probe_running;
static volatile uint32_t s_probe_count;

static void muxer_ut_probe_task(void *arg)
{
    (void)arg;
    s_probe_running = true;
    while (!s_probe_stop) {
        s_probe_count++;
        vTaskDelay(1);
    }
    s_probe_running = false;
    vTaskDelete(NULL);
}

TEST_CASE("muxer service worker yields CPU while provider stays aborted", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);

    /* Muxer stop aborts the provider; it stays aborted until the source starts */
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));

    /* Every acquire now fails at once; a low-priority task on the worker core must still run */
    s_probe_stop = false;
    s_probe_count = 0;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreatePinnedToCore(muxer_ut_probe_task, "ut_probe", 2048, NULL,
                                                      tskIDLE_PRIORITY + 1, NULL, MUXER_UT_WORKER_CORE));
    vTaskDelay(pdMS_TO_TICKS(MUXER_UT_PROBE_TIME_MS));
    uint32_t probe_count = s_probe_count;
    s_probe_stop = true;
    while (s_probe_running) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    TEST_ASSERT_GREATER_THAN(0, probe_count);

    /* Starting the source clears the abort; the idle worker must pick up frames again */
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    static uint8_t buffer[4096];
    size_t size = sizeof(buffer);
    TEST_ESP_OK(esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 2000));
    TEST_ASSERT_GREATER_THAN(0, size);

    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

TEST_CASE("muxer service keeps muxing after source abort and restart", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));

    static uint8_t buffer[4096];
    size_t size = sizeof(buffer);
    TEST_ESP_OK(esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 2000));
    TEST_ASSERT_GREATER_THAN(0, size);

    /* Source stop raises TRACKS_ABORT; the worker leaves and stop must still finish */
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    size = sizeof(buffer);
    while (esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 0) == ESP_OK) {
        size = sizeof(buffer);
    }
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));

    /* A new muxer start is required after the source abort */
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    size = sizeof(buffer);
    TEST_ESP_OK(esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 2000));
    TEST_ASSERT_GREATER_THAN(0, size);

    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

TEST_CASE("muxer service keeps streaming block when read buffer is too small", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    vTaskDelay(pdMS_TO_TICKS(500));
    /* Freeze the queue: no new muxed output arrives once the source is stopped */
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    vTaskDelay(pdMS_TO_TICKS(100));

    static uint8_t buffer[4096];
    uint32_t checked = 0;
    while (true) {
        size_t size = 1;
        esp_err_t ret = esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 0);
        if (ret == ESP_OK) {
            continue;
        }
        if (ret != ESP_ERR_INVALID_SIZE) {
            /* Queue drained */
            break;
        }
        size_t need = size;
        TEST_ASSERT_LESS_OR_EQUAL(sizeof(buffer), need);
        /* The rejected block must still be queued, also when it was the last one */
        size = sizeof(buffer);
        TEST_ESP_OK(esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 0));
        TEST_ASSERT_EQUAL(need, size);
        checked++;
    }
    TEST_ASSERT_GREATER_THAN(0, checked);

    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

TEST_CASE("muxer service release without acquire keeps streaming block", "[esp_muxer_service]")
{
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair.src)));
    vTaskDelay(pdMS_TO_TICKS(500));
    /* Freeze the queue: no new muxed output arrives once the source is stopped */
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.src), MUXER_UT_STOP_TIMEOUT_MS));
    vTaskDelay(pdMS_TO_TICKS(100));

    const uint8_t *data = NULL;
    size_t size = 0;
    TEST_ESP_OK(esp_muxer_service_acquire_streaming_data(pair.muxer, &data, &size, 0));
    /* A second acquire while a block is held is rejected instead of handing out the same block twice */
    const uint8_t *other = NULL;
    size_t other_size = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_muxer_service_acquire_streaming_data(pair.muxer, &other, &other_size, 0));
    TEST_ESP_OK(esp_muxer_service_release_streaming_data(pair.muxer));

    /* Leave the next block queued without holding it, then issue an unmatched release */
    static uint8_t buffer[1];
    size_t need = sizeof(buffer);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, esp_muxer_service_read_streaming_data(pair.muxer, buffer, &need, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_muxer_service_release_streaming_data(pair.muxer));
    /* The queued block must not have been consumed by the unmatched release */
    TEST_ESP_OK(esp_muxer_service_acquire_streaming_data(pair.muxer, &data, &size, 0));
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_EQUAL(need, size);
    TEST_ESP_OK(esp_muxer_service_release_streaming_data(pair.muxer));

    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair.muxer), MUXER_UT_STOP_TIMEOUT_MS));
    muxer_ut_pair_destroy(&pair);
}

/* RAM-backed VFS at "/fake": the muxer writes files with stdio, so storage output can be checked without an SD card */
#define MUXER_UT_VFS_BASE       "/fake"
#define MUXER_UT_VFS_FILES      4
#define MUXER_UT_VFS_PATH_LEN   32
#define MUXER_UT_TS_SYNC_BYTE   0x47
#define MUXER_UT_RECORD_MS      600
#define MUXER_UT_SLICE_MS       300
#define MUXER_UT_SLICE_RECORD_MS  1500

typedef struct {
    char     path[MUXER_UT_VFS_PATH_LEN];
    bool     used;
    bool     is_open;
    uint8_t  first_byte;
    size_t   size;
    size_t   pos;
    uint32_t open_count;
} muxer_ut_vfs_file_t;

static muxer_ut_vfs_file_t s_vfs_files[MUXER_UT_VFS_FILES];

static muxer_ut_vfs_file_t *muxer_ut_vfs_fd(int fd)
{
    if (fd < 0 || fd >= MUXER_UT_VFS_FILES || !s_vfs_files[fd].is_open) {
        errno = EBADF;
        return NULL;
    }
    return &s_vfs_files[fd];
}

static int muxer_ut_vfs_open(const char *path, int flags, int mode)
{
    (void)mode;
    int free_slot = -1;
    for (int i = 0; i < MUXER_UT_VFS_FILES; i++) {
        if (s_vfs_files[i].used && strcmp(s_vfs_files[i].path, path) == 0) {
            free_slot = i;
            break;
        }
        if (!s_vfs_files[i].used && free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0 || strlen(path) >= MUXER_UT_VFS_PATH_LEN) {
        errno = ENOSPC;
        return -1;
    }
    muxer_ut_vfs_file_t *file = &s_vfs_files[free_slot];
    if (file->is_open) {
        errno = EBUSY;
        return -1;
    }
    if (!file->used || (flags & O_TRUNC)) {
        file->size = 0;
    }
    strcpy(file->path, path);
    file->used = true;
    file->is_open = true;
    file->pos = 0;
    file->open_count++;
    return free_slot;
}

static ssize_t muxer_ut_vfs_write(int fd, const void *data, size_t size)
{
    muxer_ut_vfs_file_t *file = muxer_ut_vfs_fd(fd);
    if (file == NULL) {
        return -1;
    }
    if (file->pos == 0 && size > 0) {
        file->first_byte = ((const uint8_t *)data)[0];
    }
    file->pos += size;
    if (file->pos > file->size) {
        file->size = file->pos;
    }
    return (ssize_t)size;
}

static ssize_t muxer_ut_vfs_read(int fd, void *dst, size_t size)
{
    (void)dst;
    (void)size;
    return muxer_ut_vfs_fd(fd) == NULL ? -1 : 0;
}

static off_t muxer_ut_vfs_lseek(int fd, off_t offset, int whence)
{
    muxer_ut_vfs_file_t *file = muxer_ut_vfs_fd(fd);
    if (file == NULL) {
        return -1;
    }
    off_t base = whence == SEEK_SET ? 0 : (whence == SEEK_CUR ? (off_t)file->pos : (off_t)file->size);
    if (base + offset < 0) {
        errno = EINVAL;
        return -1;
    }
    file->pos = (size_t)(base + offset);
    return (off_t)file->pos;
}

static int muxer_ut_vfs_fstat(int fd, struct stat *st)
{
    muxer_ut_vfs_file_t *file = muxer_ut_vfs_fd(fd);
    if (file == NULL) {
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFREG;
    st->st_size = (off_t)file->size;
    return 0;
}

static int muxer_ut_vfs_close(int fd)
{
    muxer_ut_vfs_file_t *file = muxer_ut_vfs_fd(fd);
    if (file == NULL) {
        return -1;
    }
    file->is_open = false;
    return 0;
}

static void muxer_ut_vfs_mount(void)
{
    memset(s_vfs_files, 0, sizeof(s_vfs_files));
    static const esp_vfs_t vfs = {
        .flags = ESP_VFS_FLAG_DEFAULT,
        .write = muxer_ut_vfs_write,
        .lseek = muxer_ut_vfs_lseek,
        .read = muxer_ut_vfs_read,
        .open = muxer_ut_vfs_open,
        .close = muxer_ut_vfs_close,
        .fstat = muxer_ut_vfs_fstat,
    };
    TEST_ESP_OK(esp_vfs_register(MUXER_UT_VFS_BASE, &vfs, NULL));
}

static void muxer_ut_vfs_unmount(void)
{
    TEST_ESP_OK(esp_vfs_unregister(MUXER_UT_VFS_BASE));
}

/* path is relative to MUXER_UT_VFS_BASE, e.g. "/muxed_0.ts" */
static const muxer_ut_vfs_file_t *muxer_ut_vfs_find(const char *path)
{
    for (int i = 0; i < MUXER_UT_VFS_FILES; i++) {
        if (s_vfs_files[i].used && strcmp(s_vfs_files[i].path, path) == 0) {
            return &s_vfs_files[i];
        }
    }
    return NULL;
}

static void muxer_ut_assert_ts_file(const char *path, uint32_t min_open_count)
{
    const muxer_ut_vfs_file_t *file = muxer_ut_vfs_find(path);
    TEST_ASSERT_NOT_NULL_MESSAGE(file, path);
    TEST_ASSERT_FALSE_MESSAGE(file->is_open, path);
    TEST_ASSERT_GREATER_THAN_MESSAGE(0, file->size, path);
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(MUXER_UT_TS_SYNC_BYTE, file->first_byte, path);
    TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(min_open_count, file->open_count, path);
}

static void muxer_ut_storage_setup(esp_muxer_service_t *muxer, const char *dir, uint32_t slice_duration)
{
    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.mode = ESP_MUXER_SERVICE_MODE_STORAGE_ONLY;
    setup.storage_dir = dir;
    setup.slice_duration = slice_duration;
    setup.ram_cache_size = 256;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));
}

static void muxer_ut_record(muxer_ut_pair_t *pair, uint32_t duration_ms)
{
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair->muxer)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(pair->src)));
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair->src), MUXER_UT_STOP_TIMEOUT_MS));
    /* Muxer stop closes the file, which flushes the stdio cache */
    TEST_ESP_OK(muxer_ut_stop_within(ESP_SERVICE_BASE(pair->muxer), MUXER_UT_STOP_TIMEOUT_MS));
}

TEST_CASE("muxer service writes TS file to storage dir", "[esp_muxer_service]")
{
    muxer_ut_vfs_mount();
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    muxer_ut_storage_setup(pair.muxer, MUXER_UT_VFS_BASE, 0);

    muxer_ut_record(&pair, MUXER_UT_RECORD_MS);
    muxer_ut_assert_ts_file("/muxed_0.ts", 1);
    /* Streaming is off in storage-only mode */
    static uint8_t buffer[16];
    size_t size = sizeof(buffer);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_muxer_service_read_streaming_data(pair.muxer, buffer, &size, 0));

    muxer_ut_pair_destroy(&pair);
    muxer_ut_vfs_unmount();
}

TEST_CASE("muxer service records twice with the same instance and directory", "[esp_muxer_service]")
{
    muxer_ut_vfs_mount();
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    muxer_ut_storage_setup(pair.muxer, MUXER_UT_VFS_BASE, 0);

    muxer_ut_record(&pair, MUXER_UT_RECORD_MS);
    muxer_ut_assert_ts_file("/muxed_0.ts", 1);
    uint32_t first_opens = muxer_ut_vfs_find("/muxed_0.ts")->open_count;

    /* The second run must open and write a file again; the naming of repeated runs is not checked here */
    muxer_ut_record(&pair, MUXER_UT_RECORD_MS);
    uint32_t total_opens = 0;
    for (int i = 0; i < MUXER_UT_VFS_FILES; i++) {
        if (s_vfs_files[i].used) {
            total_opens += s_vfs_files[i].open_count;
            muxer_ut_assert_ts_file(s_vfs_files[i].path, 1);
        }
    }
    TEST_ASSERT_GREATER_THAN(first_opens, total_opens);

    muxer_ut_pair_destroy(&pair);
    muxer_ut_vfs_unmount();
}

TEST_CASE("muxer service slices storage url into numbered files", "[esp_muxer_service]")
{
    muxer_ut_vfs_mount();
    muxer_ut_pair_t pair = {0};
    muxer_ut_pair_create(&pair, 0);
    muxer_ut_storage_setup(pair.muxer, NULL, MUXER_UT_SLICE_MS);
    TEST_ESP_OK(esp_muxer_service_set_storage_url(pair.muxer, MUXER_UT_VFS_BASE "/clip.ts"));

    muxer_ut_record(&pair, MUXER_UT_SLICE_RECORD_MS);
    /* Slice 0 keeps the URL as-is; later slices insert _<index> before the extension */
    muxer_ut_assert_ts_file("/clip.ts", 1);
    muxer_ut_assert_ts_file("/clip_1.ts", 1);

    muxer_ut_pair_destroy(&pair);
    muxer_ut_vfs_unmount();
}
