/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "unity.h"
#include "unity_test_utils.h"

#include "esp_fourcc.h"
#include "esp_llm_adapter_utils.h"
#include "esp_llm_mock.h"
#include "esp_media_provider.h"

#include "fake_llm_harness.h"

static atomic_int s_callback_frames;
static esp_media_frame_t s_last_downlink;
static atomic_int s_error_events;
static atomic_int s_raw_events;
static atomic_int s_raw_misaligned;
static atomic_int s_raw_value;

static bool cfg_has_enabled_stream(const esp_llm_service_cfg_t *cfg)
{
    for (int i = 0; i < ESP_LLM_MEDIA_STREAM_COUNT; i++) {
        if (cfg->streams[i].enabled) {
            return true;
        }
    }
    return false;
}

static esp_err_t create_fake_service(const esp_llm_adapter_desc_t *desc,
                                     esp_llm_service_cfg_t *cfg,
                                     fake_llm_adapter_ctl_t *ctl,
                                     esp_llm_service_t **out)
{
    const esp_llm_capability_t media_caps =
        (esp_llm_capability_t)(ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_VIDEO_INPUT |
                               ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_VIDEO_OUTPUT);
    if (desc != NULL && cfg != NULL && !cfg_has_enabled_stream(cfg) &&
        (desc->capabilities & media_caps) != 0) {
        fake_llm_cfg_enable_streams(cfg, FAKE_LLM_ALL_STREAMS);
    }
    return esp_llm_service_create(desc, ctl, sizeof(*ctl), cfg, out);
}

static void destroy_llm(esp_llm_service_t **llm)
{
    if (llm != NULL && *llm != NULL) {
        TEST_ESP_OK(esp_llm_service_destroy(llm));
        TEST_ASSERT_NULL(*llm);
    }
}

static esp_err_t downlink_cb(void *ctx, const esp_media_frame_t *frame)
{
    (void)ctx;
    if (frame != NULL) {
        s_last_downlink = *frame;
        if (frame->size > 0) {
            atomic_fetch_add(&s_callback_frames, 1);
        }
    }
    return ESP_OK;
}

static esp_err_t downlink_fail_cb(void *ctx, const esp_media_frame_t *frame)
{
    (void)ctx;
    (void)frame;
    return ESP_FAIL;
}

static void count_error_event(const adf_event_t *event, void *ctx)
{
    (void)ctx;
    if (event != NULL && event->event_id == ESP_LLM_EVENT_ERROR) {
        atomic_fetch_add(&s_error_events, 1);
    }
}

static void check_raw_event(const adf_event_t *event, void *ctx)
{
    (void)ctx;
    if (event == NULL || event->event_id != ESP_LLM_EVENT_BACKEND_RAW || event->payload == NULL) {
        return;
    }
    const esp_llm_event_t *llm_event = (const esp_llm_event_t *)event->payload;
    if (llm_event->payload == NULL || llm_event->payload_len != sizeof(int)) {
        return;
    }
    if (((uintptr_t)llm_event->payload & (_Alignof(int) - 1)) != 0) {
        atomic_fetch_add(&s_raw_misaligned, 1);
    } else {
        atomic_store(&s_raw_value, *(const int *)llm_event->payload);
    }
    atomic_fetch_add(&s_raw_events, 1);
}

TEST_CASE("adapter destroy failure keeps handle for retry", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.destroy_fail_remaining = 1;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_llm_service_destroy(&llm));
    TEST_ASSERT_NOT_NULL(llm);
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.destroy_count));

    TEST_ESP_OK(esp_llm_service_destroy(&llm));
    TEST_ASSERT_NULL(llm);
    TEST_ASSERT_EQUAL(2, atomic_load(&ctl.destroy_count));
}

TEST_CASE("destroy stops a running or errored service", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_llm_service_destroy(&llm));
    TEST_ASSERT_NULL(llm);
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.stop_count));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.destroy_count));

    fake_llm_adapter_ctl_init(&ctl);
    ctl.fail_start = true;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.stop_count));
    TEST_ESP_OK(esp_llm_service_destroy(&llm));
    TEST_ASSERT_NULL(llm);
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.stop_count));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.destroy_count));
}

TEST_CASE("uplink stop timeout closes send gate and retains resources", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    fake_hang_src_t *src = NULL;
    TEST_ESP_OK(fake_hang_src_create(&src));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(fake_hang_src_wait_entered(src, 1000));

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.stop_count));
    TEST_ASSERT_NOT_NULL(llm);
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.send_frame_count));

    fake_hang_src_set_hang(src, false);
    fake_hang_src_release(src);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.send_frame_count));

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_GREATER_OR_EQUAL(1, atomic_load(&ctl.stop_count));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    destroy_llm(&llm);
    fake_hang_src_destroy(src);
}

TEST_CASE("adapter start can write early downlink", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.emit_downlink_on_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_media_dummy_service_t *sink = NULL;
    TEST_ESP_OK(fake_dummy_sink_create(&sink));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                       ESP_SERVICE_BASE(sink), 0));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.downlink_from_start));

    vTaskDelay(pdMS_TO_TICKS(50));
    esp_media_dummy_stream_stats_t stats = {0};
    TEST_ESP_OK(esp_media_dummy_service_get_stats(sink, 0, &stats));
    TEST_ASSERT_GREATER_THAN(0, stats.audio_frame_count);

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                         ESP_SERVICE_BASE(sink), 0));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(sink));
}

TEST_CASE("start failure enters ERROR and stop recovers", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.fail_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(llm)));
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    TEST_ESP_OK(esp_service_get_state(ESP_SERVICE_BASE(llm), &state));
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_ERROR, state);
    /* Adapter start failed: the start rollback must not call adapter stop */
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.start_count));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.stop_count));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.start_count));

    /* Stop from ERROR runs on_stop, which stops the adapter exactly once */
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_get_state(ESP_SERVICE_BASE(llm), &state));
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_INITIALIZED, state);
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.stop_count));
    /* A second stop on an INITIALIZED service is a no-op */
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.stop_count));
    destroy_llm(&llm);
}

TEST_CASE("repeat start stop with dummy stream", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_media_dummy_service_t *src = NULL;
    esp_media_dummy_service_t *sink = NULL;
    TEST_ESP_OK(fake_dummy_src_create(&src));
    TEST_ESP_OK(fake_dummy_sink_create(&sink));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                       ESP_SERVICE_BASE(sink), 0));

    for (int round = 0; round < 2; round++) {
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
        TEST_ASSERT_TRUE(fake_wait_atomic_ge(&ctl.send_frame_count, 1, 1000));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    }

    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                         ESP_SERVICE_BASE(sink), 0));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
    TEST_ESP_OK(esp_media_dummy_service_destroy(sink));
}

TEST_CASE("uplink resumes after provider abort across stop start", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    /* The fake source models esp_capture_service: while "aborted" (capture
       stopped) acquire_frame returns ESP_ERR_INVALID_STATE immediately. */
    fake_hang_src_t *src = NULL;
    TEST_ESP_OK(fake_hang_src_create(&src));
    fake_hang_src_set_hang(src, false);
    src->frame_interval_ms = 10;

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    atomic_store(&s_error_events, 0);
    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.event_id = ESP_LLM_EVENT_ERROR;
    sub.handler = count_error_event;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(llm), &sub));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));

    for (int round = 0; round < 2; round++) {
        /* Documented start order: LLM before capture. From round 1 on the
           provider is still aborted from the previous capture stop. */
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
        vTaskDelay(pdMS_TO_TICKS(300));
        fake_hang_src_set_aborted(src, false);
        int before = atomic_load(&ctl.send_frame_count);
        TEST_ASSERT_TRUE(fake_wait_atomic_ge(&ctl.send_frame_count, before + 3, 2000));

        /* Documented stop order: capture before LLM */
        fake_hang_src_set_aborted(src, true);
        vTaskDelay(pdMS_TO_TICKS(300));
        TEST_ASSERT_EQUAL(0, atomic_load(&s_error_events));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    }
    TEST_ASSERT_EQUAL(0, atomic_load(&s_error_events));

    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(llm), NULL, ESP_LLM_EVENT_ERROR);
    destroy_llm(&llm);
    fake_hang_src_destroy(src);
}

TEST_CASE("text-only adapter does not require stream info", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_llm_service_send_text(llm, "hello"));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("create rejects enabled stream without adapter capability", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    fake_llm_cfg_enable_streams(&cfg, 1U << ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    esp_llm_service_t *llm = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_NULL(llm);
}

TEST_CASE("get_stream_info returns create-time formats", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    fake_llm_cfg_enable_streams(&cfg, FAKE_LLM_ALL_STREAMS & ~(1U << ESP_LLM_MEDIA_STREAM_VIDEO_DN));
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_media_track_info_t info = {0};
    TEST_ESP_OK(esp_llm_service_get_stream_info(llm, ESP_LLM_MEDIA_STREAM_AUDIO_UP, &info));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, info.type);
    TEST_ASSERT_EQUAL(ESP_FOURCC_PCM, info.info.audio.codec);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND,
                      esp_llm_service_get_stream_info(llm, ESP_LLM_MEDIA_STREAM_VIDEO_DN, &info));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_llm_service_get_stream_info(NULL, ESP_LLM_MEDIA_STREAM_AUDIO_UP, &info));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_llm_service_get_stream_info(llm, ESP_LLM_MEDIA_STREAM_AUDIO_UP, NULL));
    destroy_llm(&llm);
}

TEST_CASE("create rejects downlink callback without output capability", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.downlink_cb = downlink_cb;
    esp_llm_service_t *llm = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_NULL(llm);
}

TEST_CASE("callback and player downlink routes", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.emit_downlink_on_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    atomic_store(&s_callback_frames, 0);
    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.downlink_cb = downlink_cb;

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_GREATER_THAN(0, atomic_load(&s_callback_frames));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);

    esp_media_dummy_service_t *sink = NULL;
    TEST_ESP_OK(fake_dummy_sink_create(&sink));
    cfg.downlink_cb = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                       ESP_SERVICE_BASE(sink), 0));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_media_dummy_stream_stats_t stats = {0};
    TEST_ESP_OK(esp_media_dummy_service_get_stats(sink, 0, &stats));
    TEST_ASSERT_GREATER_THAN(0, stats.audio_frame_count);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                         ESP_SERVICE_BASE(sink), 0));
    destroy_llm(&llm);

    atomic_store(&s_callback_frames, 0);
    cfg.downlink_cb = downlink_cb;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                       ESP_SERVICE_BASE(sink), 0));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    vTaskDelay(pdMS_TO_TICKS(50));
    memset(&stats, 0, sizeof(stats));
    TEST_ESP_OK(esp_media_dummy_service_get_stats(sink, 0, &stats));
    TEST_ASSERT_GREATER_THAN(0, atomic_load(&s_callback_frames));
    TEST_ASSERT_GREATER_THAN(0, stats.audio_frame_count);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                         ESP_SERVICE_BASE(sink), 0));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(sink));
}

TEST_CASE("effective capabilities follow adapter stream info", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_llm_capability_t caps = (esp_llm_capability_t)0;
    TEST_ESP_OK(esp_llm_service_get_capabilities(llm, &caps));
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_AUDIO_INPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_VIDEO_INPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_AUDIO_OUTPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_VIDEO_OUTPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_TEXT_INPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_VISION);

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    uint8_t pcm[8] = {0};
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
    };
    TEST_ESP_OK(esp_llm_service_send_frame(llm, &frame));
    TEST_ESP_OK(esp_llm_service_send_text(llm, "hello"));
    frame.type = ESP_MEDIA_TRACK_TYPE_VIDEO;
    frame.user_data = (void *)"vision prompt";
    TEST_ESP_OK(esp_llm_service_send_frame(llm, &frame));
    TEST_ASSERT_EQUAL(2, atomic_load(&ctl.send_frame_count));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("mock adapter create start stop destroy", "[esp_llm_service]")
{
    esp_llm_mock_cfg_t mock_cfg = ESP_LLM_MOCK_CFG_DEFAULT();
    mock_cfg.emit_start_events = false;

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(esp_llm_mock_create(&mock_cfg, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_llm_service_send_text(llm, "ping"));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("wakeup cancel requires WakeNet", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_service_set_wakeup_cancel_response(llm, true));
    destroy_llm(&llm);
}

TEST_CASE("downlink cache size rejects running service", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_llm_service_set_downlink_cache_size(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, 8 * 1024));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_llm_service_set_downlink_cache_size(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, 16 * 1024));
    esp_media_provider_t provider = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                                     ESP_LLM_MEDIA_STREAM_AUDIO_DN, &provider));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("downlink cache size can be configured at create", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.emit_downlink_on_start = true;
    ctl.emit_video_on_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.disable_shared_downlink_cache = true;
    cfg.audio_downlink_cache_size = 8 * 1024;
    cfg.video_downlink_cache_size = 16 * 1024;
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_media_provider_t audio_prov = {0};
    esp_media_provider_t video_prov = {0};
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_AUDIO_DN, &audio_prov));
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_VIDEO_DN, &video_prov));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));

    esp_media_frame_t aframe = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&audio_prov, &aframe, 100));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, aframe.type);
    TEST_ASSERT_GREATER_THAN(0, aframe.size);
    TEST_ESP_OK(esp_media_provider_release_frame(&audio_prov, &aframe));

    esp_media_frame_t vframe = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&video_prov, &vframe, 100));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, vframe.type);
    TEST_ASSERT_GREATER_THAN(0, vframe.size);
    TEST_ESP_OK(esp_media_provider_release_frame(&video_prov, &vframe));

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("downlink callback error does not fail linked player", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.emit_downlink_on_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_media_dummy_service_t *sink = NULL;
    TEST_ESP_OK(fake_dummy_sink_create(&sink));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.downlink_cb = downlink_fail_cb;
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                       ESP_SERVICE_BASE(sink), 0));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(sink)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                         ESP_SERVICE_BASE(sink), 0));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(sink));
}

TEST_CASE("shared downlink provider is exported on AUDIO_DN", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_media_provider_t provider = {0};
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_AUDIO_DN, &provider));
    TEST_ASSERT_NOT_NULL(provider.ops);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                                     ESP_LLM_MEDIA_STREAM_VIDEO_DN, &provider));
    destroy_llm(&llm);
}

TEST_CASE("split downlink providers export AUDIO_DN and VIDEO_DN separately", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.disable_shared_downlink_cache = true;
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_media_provider_t audio_provider = {0};
    esp_media_provider_t video_provider = {0};
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_AUDIO_DN, &audio_provider));
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_VIDEO_DN, &video_provider));
    TEST_ASSERT_NOT_NULL(audio_provider.ops);
    TEST_ASSERT_NOT_NULL(video_provider.ops);
    TEST_ASSERT_NOT_EQUAL(audio_provider.ctx, video_provider.ctx);

    uint16_t audio_tracks = 0;
    uint16_t video_tracks = 0;
    TEST_ESP_OK(esp_media_provider_get_track_num(&audio_provider, &audio_tracks));
    TEST_ESP_OK(esp_media_provider_get_track_num(&video_provider, &video_tracks));
    TEST_ASSERT_EQUAL(1, audio_tracks);
    TEST_ASSERT_EQUAL(1, video_tracks);

    esp_media_track_info_t audio_info = {0};
    esp_media_track_info_t video_info = {0};
    TEST_ESP_OK(esp_media_provider_get_track_info(&audio_provider, 0, &audio_info));
    TEST_ESP_OK(esp_media_provider_get_track_info(&video_provider, 0, &video_info));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, audio_info.type);
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, video_info.type);

    ctl.emit_downlink_on_start = true;
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    esp_media_frame_t got = {0};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&audio_provider, &got, 100));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, got.type);
    TEST_ASSERT_GREATER_THAN(0, got.size);
    TEST_ESP_OK(esp_media_provider_release_frame(&audio_provider, &got));

    memset(&got, 0, sizeof(got));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_media_provider_acquire_frame(&video_provider, &got, 0));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));

    ctl.emit_downlink_on_start = false;
    ctl.emit_video_on_start = true;
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    memset(&got, 0, sizeof(got));
    TEST_ESP_OK(esp_media_provider_acquire_frame(&video_provider, &got, 100));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, got.type);
    TEST_ASSERT_GREATER_THAN(0, got.size);
    TEST_ESP_OK(esp_media_provider_release_frame(&video_provider, &got));

    memset(&got, 0, sizeof(got));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_media_provider_acquire_frame(&audio_provider, &got, 0));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("relinked player can poll downlink before LLM restart", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    const struct {
        bool                    split;
        esp_llm_media_stream_t  stream;
        esp_media_track_type_t  type;
    } cases[] = {
        {false, ESP_LLM_MEDIA_STREAM_AUDIO_DN, ESP_MEDIA_TRACK_TYPE_AUDIO},
        {false, ESP_LLM_MEDIA_STREAM_AUDIO_DN, ESP_MEDIA_TRACK_TYPE_VIDEO},
        {true,  ESP_LLM_MEDIA_STREAM_AUDIO_DN, ESP_MEDIA_TRACK_TYPE_AUDIO},
        {true,  ESP_LLM_MEDIA_STREAM_VIDEO_DN, ESP_MEDIA_TRACK_TYPE_VIDEO},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
        cfg.disable_shared_downlink_cache = cases[i].split;
        esp_llm_service_t *llm = NULL;
        TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
        esp_media_provider_t provider = {0};
        TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm), cases[i].stream, &provider));
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
        TEST_ESP_OK(esp_media_provider_abort(&provider));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));

        /* An aborted provider terminates the player reader. An empty one lets it wait. */
        esp_media_frame_t frame = {.type = cases[i].type};
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_media_provider_acquire_frame(&provider, &frame, 0));
        TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm), cases[i].stream, &provider));
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_media_provider_acquire_frame(&provider, &frame, 0));

        ctl.emit_downlink_on_start = cases[i].type == ESP_MEDIA_TRACK_TYPE_AUDIO;
        ctl.emit_video_on_start = cases[i].type == ESP_MEDIA_TRACK_TYPE_VIDEO;
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
        TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &frame, 100));
        TEST_ASSERT_EQUAL(cases[i].type, frame.type);
        TEST_ESP_OK(esp_media_provider_release_frame(&provider, &frame));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
        destroy_llm(&llm);
        ctl.emit_downlink_on_start = false;
        ctl.emit_video_on_start = false;
    }
}

TEST_CASE("video downlink keeps its track index across cache rebuilds", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    const struct {
        bool                    split;
        bool                    audio;
        esp_llm_media_stream_t  exported;
        uint16_t                video_index;
    } cases[] = {
        {false, true,  ESP_LLM_MEDIA_STREAM_AUDIO_DN, 1},
        {false, false, ESP_LLM_MEDIA_STREAM_VIDEO_DN, 0},
        {true,  true,  ESP_LLM_MEDIA_STREAM_VIDEO_DN, 0},
        {true,  false, ESP_LLM_MEDIA_STREAM_VIDEO_DN, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
        cfg.disable_shared_downlink_cache = cases[i].split;
        fake_llm_cfg_enable_streams(&cfg, 1U << ESP_LLM_MEDIA_STREAM_VIDEO_DN);
        if (cases[i].audio) {
            fake_llm_cfg_enable_streams(&cfg, 1U << ESP_LLM_MEDIA_STREAM_AUDIO_DN);
        }
        ctl.emit_video_on_start = true;
        esp_llm_service_t *llm = NULL;
        TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
        TEST_ESP_OK(esp_llm_service_set_downlink_cache_size(llm, ESP_MEDIA_TRACK_TYPE_VIDEO, 8192));
        esp_media_provider_t provider = {0};
        TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm), cases[i].exported, &provider));
        esp_media_track_info_t info = {0};
        TEST_ESP_OK(esp_media_provider_get_track_info(&provider, cases[i].video_index, &info));
        TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, info.type);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                          esp_llm_service_set_downlink_cache_size(llm, ESP_MEDIA_TRACK_TYPE_VIDEO, 4096));
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
        esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
        TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &frame, 100));
        TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, frame.type);
        TEST_ASSERT_GREATER_THAN(0, frame.size);
        TEST_ESP_OK(esp_media_provider_release_frame(&provider, &frame));
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
        destroy_llm(&llm);
    }
}

TEST_CASE("uplink gate persists across stop start and manual send", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(fake_dummy_src_create(&src));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    vTaskDelay(pdMS_TO_TICKS(150));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.send_frame_count));

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    vTaskDelay(pdMS_TO_TICKS(150));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.send_frame_count));

    TEST_ESP_OK(esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, true));
    TEST_ASSERT_TRUE(fake_wait_atomic_ge(&ctl.send_frame_count, 1, 1000));

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(src)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));

    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false));
    uint8_t pcm[8] = {0};
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = pcm,
        .size = sizeof(pcm),
    };
    int before = atomic_load(&ctl.send_frame_count);
    TEST_ESP_OK(esp_llm_service_send_frame(llm, &frame));
    TEST_ASSERT_EQUAL(before, atomic_load(&ctl.send_frame_count));
    TEST_ESP_OK(esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, true));
    TEST_ESP_OK(esp_llm_service_send_frame(llm, &frame));
    TEST_ASSERT_EQUAL(before + 1, atomic_load(&ctl.send_frame_count));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("VISION send_frame works without VIDEO_UP", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    fake_llm_cfg_enable_streams(&cfg, FAKE_LLM_ALL_STREAMS & ~(1U << ESP_LLM_MEDIA_STREAM_VIDEO_UP));
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_llm_capability_t caps = (esp_llm_capability_t)0;
    TEST_ESP_OK(esp_llm_service_get_capabilities(llm, &caps));
    TEST_ASSERT_EQUAL(0, caps & ESP_LLM_CAP_VIDEO_INPUT);
    TEST_ASSERT_NOT_EQUAL(0, caps & ESP_LLM_CAP_VISION);

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    uint8_t jpeg[8] = {0};
    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = jpeg,
        .size = sizeof(jpeg),
    };
    TEST_ESP_OK(esp_llm_service_send_frame(llm, &frame));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.send_frame_count));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("video callback downlink and timestamp fill", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    ctl.emit_video_on_start = true;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    atomic_store(&s_callback_frames, 0);
    memset(&s_last_downlink, 0, sizeof(s_last_downlink));
    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.downlink_cb = downlink_cb;

    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_GREATER_THAN(0, atomic_load(&s_callback_frames));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_VIDEO, s_last_downlink.type);
    TEST_ASSERT_EQUAL((int)s_last_downlink.pts, (int)s_last_downlink.dts);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);

    ctl.emit_video_on_start = false;
    ctl.emit_downlink_on_start = true;
    ctl.use_custom_timestamps = true;
    ctl.emit_pts = 40;
    ctl.emit_dts = ESP_LLM_PTS_ABSENT;
    cfg.downlink_cb = downlink_cb;
    atomic_store(&s_callback_frames, 0);
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(40, (int)s_last_downlink.pts);
    TEST_ASSERT_EQUAL(40, (int)s_last_downlink.dts);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);

    ctl.emit_dts = 20;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(40, (int)s_last_downlink.pts);
    TEST_ASSERT_EQUAL(20, (int)s_last_downlink.dts);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);

    ctl.emit_pts = ESP_LLM_PTS_ABSENT;
    ctl.emit_dts = ESP_LLM_PTS_ABSENT;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("late uplink link is rejected while running", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_media_dummy_service_t *src = NULL;
    TEST_ESP_OK(fake_dummy_src_create(&src));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                             ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    destroy_llm(&llm);
    TEST_ESP_OK(esp_media_dummy_service_destroy(src));
}

TEST_CASE("cache size rejects exported downlink provider", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    esp_media_provider_t provider = {0};
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(llm),
                                               ESP_LLM_MEDIA_STREAM_AUDIO_DN, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_llm_service_set_downlink_cache_size(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, 8 * 1024));
    destroy_llm(&llm);
}

TEST_CASE("adapter utils validate stream bounds and opus packet duration", "[esp_llm_service]")
{
    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    cfg.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].enabled = true;
    cfg.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.type = ESP_MEDIA_TRACK_TYPE_AUDIO;

    TEST_ASSERT_NULL(esp_llm_stream_info(NULL, ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ASSERT_NULL(esp_llm_stream_info(&cfg, ESP_LLM_MEDIA_STREAM_COUNT));
    TEST_ASSERT_NULL(esp_llm_stream_info(&cfg, (esp_llm_media_stream_t)-1));
    TEST_ASSERT_EQUAL_PTR(&cfg.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info,
                          esp_llm_stream_info(&cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ASSERT_NULL(esp_llm_stream_info(&cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP));

    TEST_ASSERT_EQUAL_UINT32(0, esp_llm_opus_packet_duration_us(NULL, 1));
    uint8_t pkt_silk_20ms_1f[1] = {(uint8_t)((1U << 3) | 0U)};
    TEST_ASSERT_EQUAL_UINT32(20000U, esp_llm_opus_packet_duration_us(pkt_silk_20ms_1f, sizeof(pkt_silk_20ms_1f)));
    uint8_t pkt_hybrid_10ms_2f[1] = {(uint8_t)((12U << 3) | 1U)};
    TEST_ASSERT_EQUAL_UINT32(20000U, esp_llm_opus_packet_duration_us(pkt_hybrid_10ms_2f, sizeof(pkt_hybrid_10ms_2f)));
    uint8_t pkt_celt_20ms_2f[1] = {(uint8_t)((19U << 3) | 2U)};
    TEST_ASSERT_EQUAL_UINT32(40000U, esp_llm_opus_packet_duration_us(pkt_celt_20ms_2f, sizeof(pkt_celt_20ms_2f)));
    uint8_t pkt_code3_valid[2] = {(uint8_t)((1U << 3) | 3U), 3U};
    TEST_ASSERT_EQUAL_UINT32(60000U, esp_llm_opus_packet_duration_us(pkt_code3_valid, sizeof(pkt_code3_valid)));
    /* Code 3 truncated, zero-frame, or exceeding RFC 6716 120 ms max must return 0. */
    uint8_t pkt_code3_short[1] = {(uint8_t)((1U << 3) | 3U)};
    TEST_ASSERT_EQUAL_UINT32(0, esp_llm_opus_packet_duration_us(pkt_code3_short, sizeof(pkt_code3_short)));
    uint8_t pkt_code3_zero[2] = {(uint8_t)((1U << 3) | 3U), 0U};
    TEST_ASSERT_EQUAL_UINT32(0, esp_llm_opus_packet_duration_us(pkt_code3_zero, sizeof(pkt_code3_zero)));
    uint8_t pkt_code3_over_max[2] = {(uint8_t)((3U << 3) | 3U), 3U};  /* 3 * 60 ms = 180 ms */
    TEST_ASSERT_EQUAL_UINT32(0, esp_llm_opus_packet_duration_us(pkt_code3_over_max, sizeof(pkt_code3_over_max)));
}

TEST_CASE("create rejects callback when output stream is disabled", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    fake_llm_cfg_enable_streams(&cfg, FAKE_LLM_ALL_STREAMS &
                                ~((1U << ESP_LLM_MEDIA_STREAM_AUDIO_DN) |
                                  (1U << ESP_LLM_MEDIA_STREAM_VIDEO_DN)));
    cfg.downlink_cb = downlink_cb;
    esp_llm_service_t *llm = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ASSERT_NULL(llm);
}

TEST_CASE("empty text and custom data are invalid", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_service_send_text(llm, ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_service_send_custom_data(llm, ""));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    destroy_llm(&llm);
}

TEST_CASE("raw event payload is aligned after odd-length name", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    /* 14 chars + NUL: payload would follow the name at an odd offset if not padded */
    ctl.raw_event_name = "SPEECH_STARTED";
    ctl.raw_event_value = 0x12345678;
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));

    atomic_store(&s_raw_events, 0);
    atomic_store(&s_raw_misaligned, 0);
    atomic_store(&s_raw_value, 0);
    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.event_id = ESP_LLM_EVENT_BACKEND_RAW;
    sub.handler = check_raw_event;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(llm), &sub));

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_TRUE(fake_wait_atomic_ge(&s_raw_events, 1, 1000));
    TEST_ASSERT_EQUAL(0, atomic_load(&s_raw_misaligned));
    TEST_ASSERT_EQUAL_HEX32(0x12345678, atomic_load(&s_raw_value));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));

    (void)esp_service_event_unsubscribe(ESP_SERVICE_BASE(llm), NULL, ESP_LLM_EVENT_BACKEND_RAW);
    destroy_llm(&llm);
}

#if CONFIG_ESP_LLM_SERVICE_TEST_HOOKS
TEST_CASE("start uplink failure rolls back adapter when consume is idle", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    fake_hang_src_t *src = NULL;
    TEST_ESP_OK(fake_hang_src_create(&src));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));

    esp_llm_media_test_fail_uplink_start_call(1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.start_count));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.stop_count));
    esp_llm_media_test_fail_uplink_start_call(0);

    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    destroy_llm(&llm);
    fake_hang_src_destroy(src);
}

TEST_CASE("start uplink partial failure keeps adapter while consume runs", "[esp_llm_service]")
{
    fake_llm_adapter_ctl_t ctl;
    fake_llm_adapter_ctl_init(&ctl);
    esp_llm_adapter_desc_t desc;
    fake_llm_adapter_desc_init(&desc, FAKE_LLM_DEFAULT_CAPS);

    fake_hang_src_t *audio_src = NULL;
    fake_hang_src_t *video_src = NULL;
    TEST_ESP_OK(fake_hang_src_create(&audio_src));
    TEST_ESP_OK(fake_hang_src_create_video(&video_src));

    esp_llm_service_cfg_t cfg = ESP_LLM_SERVICE_CFG_DEFAULT();
    esp_llm_service_t *llm = NULL;
    TEST_ESP_OK(create_fake_service(&desc, &cfg, &ctl, &llm));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(audio_src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_media_service_link(ESP_SERVICE_BASE(video_src), 0, ESP_SERVICE_BASE(llm),
                                       ESP_LLM_MEDIA_STREAM_VIDEO_UP));

    esp_llm_media_test_fail_uplink_start_call(2);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_service_start(ESP_SERVICE_BASE(llm)));
    TEST_ESP_OK(fake_hang_src_wait_entered(audio_src, 0));
    TEST_ASSERT_EQUAL(1, atomic_load(&ctl.start_count));
    TEST_ASSERT_EQUAL(0, atomic_load(&ctl.stop_count));
    esp_llm_media_test_fail_uplink_start_call(0);

    fake_hang_src_set_hang(audio_src, false);
    fake_hang_src_release(audio_src);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(llm)));
    TEST_ASSERT_GREATER_OR_EQUAL(1, atomic_load(&ctl.stop_count));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(audio_src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    TEST_ESP_OK(esp_media_service_unlink(ESP_SERVICE_BASE(video_src), 0, ESP_SERVICE_BASE(llm),
                                         ESP_LLM_MEDIA_STREAM_VIDEO_UP));
    destroy_llm(&llm);
    fake_hang_src_destroy(audio_src);
    fake_hang_src_destroy(video_src);
}
#endif
