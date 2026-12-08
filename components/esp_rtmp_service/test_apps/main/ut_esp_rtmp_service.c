/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "unity.h"

#include <stdbool.h>

#include "esp_fourcc.h"
#include "esp_rtmp_scheduler.h"
#include "esp_media_dummy_service.h"
#include "esp_rtmp_service.h"
#include "esp_rtmp_service_ops.h"
#include "esp_service.h"
#include "esp_service_scheduler.h"
#include "esp_timer.h"

#define RTMP_SERVER_URL  "rtmp://127.0.0.1:1935/live"
#define RTMP_STREAM_URL  "rtmp://127.0.0.1:1935/live/stream0"
#define TEST_RUN_MS      1500

#define NO_TRACK_PROBE_MS       500
#define NO_TRACK_PROBE_MIN_RUN  50
#define NO_TRACK_STOP_MAX_MS    500

static volatile uint32_t s_probe_count;
static volatile bool s_probe_stop;
static volatile bool s_probe_exited;

void esp_rtmp_service_ut_force_link(void)  { }

static esp_err_t test_scheduler_cb(const esp_service_thread_request_t *request,
                                   esp_service_thread_cfg_t *cfg,
                                   void *ctx)
{
    (void)ctx;
    if (request == NULL || cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    cfg->stack_size = 8192;
    cfg->priority = 8;
    cfg->core_id = 0;
    return ESP_OK;
}

static void rtmp_service_delete(esp_rtmp_service_t *service)
{
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(service)));
    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(service)));
    free(service);
}

TEST_CASE("rtmp create deinit by role", "[esp_rtmp_service]")
{
    esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SERVER);
    esp_rtmp_service_t *server = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &server));
    esp_rtmp_service_setup_t server_setup = ESP_RTMP_SERVICE_SERVER_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(server, &server_setup));
    rtmp_service_delete(server);

    cfg.role = ESP_RTMP_SERVICE_ROLE_SINK;
    esp_rtmp_service_t *sink = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &sink));
    esp_rtmp_service_setup_t sink_setup = ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(sink, &sink_setup));
    rtmp_service_delete(sink);

    cfg.role = ESP_RTMP_SERVICE_ROLE_SRC;
    esp_rtmp_service_t *src = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &src));
    esp_rtmp_service_setup_t src_setup = ESP_RTMP_SERVICE_SRC_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(src, &src_setup));
    rtmp_service_delete(src);
}

TEST_CASE("rtmp set_url rejects malformed stream url", "[esp_rtmp_service]")
{
    esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SINK);
    esp_rtmp_service_t *sink = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &sink));
    esp_rtmp_service_setup_t sink_setup = ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(sink, &sink_setup));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "http://127.0.0.1/live/s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp:///live/s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:1935"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:1935/live"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:1935/live/"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:1935//s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://:1935/live/s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:/live/s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:abc/live/s"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_set_url(sink, "rtmp://127.0.0.1:70000/live/s"));
    TEST_ESP_OK(esp_rtmp_service_set_url(sink, RTMP_STREAM_URL));
    rtmp_service_delete(sink);
}

TEST_CASE("rtmp sink start without link fails", "[esp_rtmp_service]")
{
    esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SINK);
    esp_rtmp_service_t *sink = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &sink));
    TEST_ESP_OK(esp_rtmp_service_set_url(sink, RTMP_STREAM_URL));
    /* No provider is linked, start must not report RUNNING without a push thread */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    rtmp_service_delete(sink);
}

esp_err_t rtmp_server_query(esp_rtmp_service_t *service);

TEST_CASE("rtmp loopback dummy_src to sink to src to dummy_sink", "[esp_rtmp_service]")
{
    TEST_ESP_OK(esp_service_scheduler_set_cb(test_scheduler_cb, NULL));

    esp_rtmp_service_cfg_t server_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SERVER);
    server_cfg.name = "rtmp_server";
    esp_rtmp_service_t *server = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&server_cfg, &server));
    esp_rtmp_service_setup_t server_setup = ESP_RTMP_SERVICE_SERVER_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(server, &server_setup));
    TEST_ESP_OK(esp_rtmp_service_set_url(server, RTMP_SERVER_URL));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(server)));
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_media_dummy_service_cfg_t dummy_src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    dummy_src_cfg.role = ESP_MEDIA_ROLE_SRC;
    dummy_src_cfg.max_stream_num = 1;
    dummy_src_cfg.name = "dummy_src";
    esp_media_dummy_service_t *dummy_src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&dummy_src_cfg, &dummy_src));

    esp_rtmp_service_cfg_t sink_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SINK);
    sink_cfg.name = "rtmp_sink";
    esp_rtmp_service_t *sink = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&sink_cfg, &sink));
    esp_rtmp_service_setup_t sink_setup = ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(sink, &sink_setup));
    TEST_ESP_OK(esp_rtmp_service_set_url(sink, RTMP_STREAM_URL));

    esp_rtmp_service_cfg_t src_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SRC);
    src_cfg.name = "rtmp_src";
    esp_rtmp_service_t *src = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&src_cfg, &src));
    esp_rtmp_service_setup_t src_setup = ESP_RTMP_SERVICE_SRC_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(src, &src_setup));
    TEST_ESP_OK(esp_rtmp_service_set_url(src, RTMP_STREAM_URL));

    esp_media_dummy_service_cfg_t dummy_sink_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    dummy_sink_cfg.role = ESP_MEDIA_ROLE_SINK;
    dummy_sink_cfg.max_stream_num = 1;
    dummy_sink_cfg.name = "dummy_sink";
    esp_media_dummy_service_t *dummy_sink = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&dummy_sink_cfg, &dummy_sink));

    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(dummy_src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(dummy_sink), ESP_MEDIA_DEFAULT_STREAM));

    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio.codec = ESP_FOURCC_AAC,
    };
    esp_media_track_info_t video = {
        .id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .info.video.codec = ESP_FOURCC_MJPG,
    };
    TEST_ESP_OK(esp_media_dummy_service_add_track(dummy_src, ESP_MEDIA_DEFAULT_STREAM, &audio));
    TEST_ESP_OK(esp_media_dummy_service_add_track(dummy_src, ESP_MEDIA_DEFAULT_STREAM, &video));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(dummy_sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(dummy_src)));
    vTaskDelay(pdMS_TO_TICKS(300));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    printf("go %d.....\n", __LINE__);
    int timeout = 5000;
    while (timeout > 0) {
        printf("\n\n");
        rtmp_server_query(server);
        vTaskDelay(pdMS_TO_TICKS(1000));
        timeout -= 1000;
    }

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(dummy_sink)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(dummy_src)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(server)));

    esp_media_dummy_stream_stats_t stats = {0};
    TEST_ESP_OK(esp_media_dummy_service_get_stats(dummy_sink, ESP_MEDIA_DEFAULT_STREAM, &stats));
    TEST_ASSERT_GREATER_THAN(0, stats.audio_frame_count);
    TEST_ASSERT_GREATER_THAN(0, stats.video_frame_count);

    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(dummy_src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(dummy_sink), ESP_MEDIA_DEFAULT_STREAM));

    rtmp_service_delete(src);
    rtmp_service_delete(sink);
    rtmp_service_delete(server);
    TEST_ESP_OK(esp_media_dummy_service_destroy(dummy_src));
    TEST_ESP_OK(esp_media_dummy_service_destroy(dummy_sink));
    esp_service_scheduler_set_cb(NULL, NULL);
}

static void low_prio_probe_task(void *arg)
{
    (void)arg;
    while (!s_probe_stop) {
        s_probe_count++;
        vTaskDelay(1);
    }
    s_probe_exited = true;
    vTaskDelete(NULL);
}

TEST_CASE("rtmp sink push task yields while provider has no track", "[esp_rtmp_service]")
{
    /* Push thread runs at priority 8 on core 0; the probe below runs at a lower
     * priority on the same core and can only make progress if the push thread
     * blocks while the linked provider has no track. */
    TEST_ESP_OK(esp_service_scheduler_set_cb(test_scheduler_cb, NULL));

    esp_rtmp_service_cfg_t server_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SERVER);
    server_cfg.name = "rtmp_server";
    esp_rtmp_service_t *server = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&server_cfg, &server));
    esp_rtmp_service_setup_t server_setup = ESP_RTMP_SERVICE_SERVER_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(server, &server_setup));
    TEST_ESP_OK(esp_rtmp_service_set_url(server, RTMP_SERVER_URL));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(server)));
    vTaskDelay(pdMS_TO_TICKS(200));

    /* Source without any track and not started, as in "start sinks before sources" */
    esp_media_dummy_service_cfg_t dummy_src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    dummy_src_cfg.role = ESP_MEDIA_ROLE_SRC;
    dummy_src_cfg.max_stream_num = 1;
    dummy_src_cfg.name = "dummy_src";
    esp_media_dummy_service_t *dummy_src = NULL;
    TEST_ESP_OK(esp_media_dummy_service_create(&dummy_src_cfg, &dummy_src));

    esp_rtmp_service_cfg_t sink_cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SINK);
    sink_cfg.name = "rtmp_sink";
    esp_rtmp_service_t *sink = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&sink_cfg, &sink));
    esp_rtmp_service_setup_t sink_setup = ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
    TEST_ESP_OK(esp_rtmp_service_setup(sink, &sink_setup));
    TEST_ESP_OK(esp_rtmp_service_set_url(sink, RTMP_STREAM_URL));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(dummy_src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));

    s_probe_count = 0;
    s_probe_stop = false;
    s_probe_exited = false;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreatePinnedToCore(low_prio_probe_task, "rtmp_probe", 2048, NULL,
                                                      tskIDLE_PRIORITY + 2, NULL, 0));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    uint32_t start_count = s_probe_count;
    vTaskDelay(pdMS_TO_TICKS(NO_TRACK_PROBE_MS));
    uint32_t run_count = s_probe_count - start_count;
    printf("Probe ran %u times in %d ms with no track\n", (unsigned)run_count, NO_TRACK_PROBE_MS);
    TEST_ASSERT_GREATER_THAN(NO_TRACK_PROBE_MIN_RUN, run_count);
    /* The provider must not be cleared while the push thread is running */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_media_service_unlink(ESP_SERVICE_BASE(dummy_src), ESP_MEDIA_DEFAULT_STREAM,
                                               ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));

    int64_t stop_start_us = esp_timer_get_time();
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    int64_t stop_ms = (esp_timer_get_time() - stop_start_us) / 1000;
    TEST_ASSERT_LESS_THAN(NO_TRACK_STOP_MAX_MS, (int)stop_ms);

    s_probe_stop = true;
    while (!s_probe_exited) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(server)));

    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(dummy_src), ESP_MEDIA_DEFAULT_STREAM,
                                         ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));
    rtmp_service_delete(sink);
    rtmp_service_delete(server);
    TEST_ESP_OK(esp_media_dummy_service_destroy(dummy_src));
    esp_service_scheduler_set_cb(NULL, NULL);
    /* Let IDLE reclaim the probe task before the leak check */
    vTaskDelay(pdMS_TO_TICKS(20));
}
