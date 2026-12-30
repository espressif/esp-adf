/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_service.h"
#include "unity.h"
#if CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "media_lib_socket.h"
#endif  /* CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS */

#include "adf_lang.h"
#include "adf_lang_core.h"

// Check the same public contract for all bindings without erasing handle types.
#define CHECK_NULL(kind)  do {                                                     \
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_##kind##_create(NULL, NULL));  \
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_##kind##_destroy(NULL));       \
} while (0)

#define CHECK_IDENTITY(kind, handle)  do {                                      \
    TEST_ASSERT_NULL(adf_lang_##kind##_native(NULL));                           \
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_##kind##_get_instance_gen(NULL));      \
    uint32_t gen = adf_lang_##kind##_get_instance_gen(handle);                  \
    void *native = adf_lang_##kind##_native(handle);                            \
    TEST_ASSERT_NOT_EQUAL(0, gen);                                              \
    TEST_ASSERT_NOT_NULL(native);                                               \
    TEST_ASSERT_EQUAL_UINT32(gen, adf_lang_##kind##_get_instance_gen(handle));  \
    TEST_ASSERT_EQUAL_PTR(native, adf_lang_##kind##_native(handle));            \
} while (0)

TEST_CASE("bindings - null outputs and handles: return INVALID_ARG", "[adf_lang]")
{
    CHECK_NULL(player);
    CHECK_NULL(capture);
    CHECK_NULL(playlist);
    CHECK_NULL(rtsp);
    CHECK_NULL(rtmp);
    CHECK_NULL(sip);
    CHECK_NULL(wifi);
    CHECK_NULL(button);
    CHECK_NULL(ota);

    uint32_t u32 = 0;
    uint8_t u8 = 0;
    int count = 0;
    char buf[8];
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_play_url(NULL, 0, "file:///sdcard/a.mp3"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_get_position(NULL, 0, &u32));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_output_volume(NULL, 50));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_get_output_volume(NULL, &u8));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_record_start(NULL, "/sdcard/test.wav"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_playlist_get_count(NULL, &count));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_playlist_get_item(NULL, 0, buf, sizeof(buf), NULL, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_sip_send_dtmf(NULL, '1'));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_media_link(NULL, 0, NULL, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_board_open(NULL));
    TEST_ASSERT_NULL(adf_lang_player_node(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_wifi_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_wifi_stop(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_wifi_connect(NULL, "unused", NULL, 0));
}

TEST_CASE("bindings - invalid counts: return INVALID_ARG", "[adf_lang]")
{
    adf_lang_player_cfg_t pcfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    adf_lang_player_handle_t player = NULL;
    pcfg.stream_num = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_create(&pcfg, &player));
    pcfg.stream_num = ADF_LANG_PLAYER_MAX_STREAMS + 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_create(&pcfg, &player));
    TEST_ASSERT_NULL(player);

    adf_lang_capture_cfg_t ccfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
    adf_lang_capture_handle_t capture = NULL;
    ccfg.channels = 3;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_create(&ccfg, &capture));
    TEST_ASSERT_NULL(capture);
}

TEST_CASE("event inbox - invalid calls and valid event: reject bad args and preserve payload", "[adf_lang][event]")
{
    adf_lang_event_t out;
    TEST_ASSERT_FALSE(adf_lang_event_ready());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_event_poll(&out, 0));
    TEST_ESP_OK(adf_lang_event_init());
    TEST_ASSERT_TRUE(adf_lang_event_ready());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_event_init());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_event_post(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_event_poll(NULL, 0));
    adf_lang_event_t in = {
        .src = ADF_LANG_EVENT_SRC_PLAYER,
        .type = ADF_LANG_PLAYER_EVT_FINISHED,
        .stream = 1,
        .err = ESP_FAIL,
        .value = 1234,
        .handle = &in,
        .text = "hello",
    };
    TEST_ESP_OK(adf_lang_event_post(&in));
    TEST_ESP_OK(adf_lang_event_poll(&out, 10));
    TEST_ASSERT_EQUAL(in.src, out.src);
    TEST_ASSERT_EQUAL(in.type, out.type);
    TEST_ASSERT_EQUAL(in.stream, out.stream);
    TEST_ASSERT_EQUAL(in.err, out.err);
    TEST_ASSERT_EQUAL_UINT32(in.value, out.value);
    TEST_ASSERT_EQUAL_PTR(in.handle, out.handle);
    TEST_ASSERT_EQUAL_STRING(in.text, out.text);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_event_poll(&out, 0));
    TEST_ESP_OK(adf_lang_event_deinit());
    TEST_ASSERT_FALSE(adf_lang_event_ready());
}

TEST_CASE("event - full queue drops with TIMEOUT and keeps the first events", "[adf_lang]")
{
    TEST_ESP_OK(adf_lang_event_init());
    adf_lang_event_t in = {.src = ADF_LANG_EVENT_SRC_BUTTON};
    for (int i = 0; i < CONFIG_ADF_LANG_EVENT_QUEUE_LEN; i++) {
        in.value = (uint32_t)i;
        TEST_ESP_OK(adf_lang_event_post(&in));
    }
    in.value = UINT32_MAX;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_event_post(&in));
    adf_lang_event_stats_t stats;
    TEST_ESP_OK(adf_lang_event_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(CONFIG_ADF_LANG_EVENT_QUEUE_LEN, stats.high_watermark);
    TEST_ASSERT_EQUAL_UINT32(1, stats.dropped_count);
    adf_lang_event_reset_stats();
    TEST_ESP_OK(adf_lang_event_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(0, stats.dropped_count);
    adf_lang_event_t out;
    for (int i = 0; i < CONFIG_ADF_LANG_EVENT_QUEUE_LEN; i++) {
        TEST_ESP_OK(adf_lang_event_poll(&out, 0));
        TEST_ASSERT_EQUAL_UINT32((uint32_t)i, out.value);
    }
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_event_poll(&out, 0));
}

static void count_callback(const adf_lang_event_t *event, void *ctx)
{
    uint32_t *calls = ctx;
    *calls += event->value;
}

TEST_CASE("events - callback replacement, progress coalescing and bounded dispatch", "[adf_lang][event]")
{
    enum { capacity = 16 };
    uint32_t owners[capacity + 1] = {0}, calls = 0;
    for (int i = 0; i < capacity; i++) {
        TEST_ESP_OK(adf_lang_event_set_callback(&owners[i], 1, count_callback, &owners[i]));
    }
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_event_set_callback(&owners[capacity], 1, count_callback, &calls));
    TEST_ESP_OK(adf_lang_event_set_callback(&owners[0], 1, NULL, NULL));
    // Updating an existing handle after a hole must leave that hole available.
    TEST_ESP_OK(adf_lang_event_set_callback(&owners[1], 2, count_callback, &calls));
    TEST_ESP_OK(adf_lang_event_set_callback(&owners[capacity], 1, count_callback, &owners[capacity]));
    adf_lang_event_t event = {.src = ADF_LANG_EVENT_SRC_OTA, .handle = &owners[1], .op_id = 1};
    // Both generations must be nonzero. Zero matches every generation.
    event.instance_gen = 1;
    event.value = 7;
    TEST_ESP_OK(adf_lang_event_post(&event));
    TEST_ESP_OK(adf_lang_event_dispatch(1, 0, NULL));
    TEST_ASSERT_EQUAL_UINT32(0, calls);
    TEST_ASSERT_EQUAL_UINT32(0, owners[1]);
    event.instance_gen = 2;
    for (int i = 1; i <= 5; i++) {
        event.value = i;
        TEST_ESP_OK(adf_lang_event_post_ex(&event, true));
    }
    event.op_id++;
    TEST_ESP_OK(adf_lang_event_post_ex(&event, true));
    event.handle = &owners[capacity];
    event.instance_gen = 1;
    TEST_ESP_OK(adf_lang_event_post_ex(&event, true));
    adf_lang_event_stats_t stats;
    TEST_ESP_OK(adf_lang_event_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(3, stats.queued);
    TEST_ASSERT_EQUAL_UINT32(4, stats.coalesced_count);
    uint32_t processed = 0;
    TEST_ESP_OK(adf_lang_event_dispatch(1, 0, &processed));
    TEST_ASSERT_EQUAL_UINT32(1, processed);
    TEST_ASSERT_EQUAL_UINT32(5, calls);
    adf_lang_event_purge_handle(&owners[1], 2);
    TEST_ESP_OK(adf_lang_event_dispatch(3, 0, &processed));
    TEST_ASSERT_EQUAL_UINT32(1, processed);
    TEST_ASSERT_EQUAL_UINT32(5, owners[capacity]);
}

static void count_service_event(const adf_event_t *event, void *ctx)
{
    (void)event;
    (*(unsigned *)ctx)++;
}

TEST_CASE("subscription - detach purges stale notifications and preserves a peer on the same service",
          "[adf_lang][event]")
{
    TEST_ESP_OK(adf_lang_core_acquire(0));
    esp_service_t service = {0};
    esp_service_config_t cfg = ESP_SERVICE_CONFIG_DEFAULT();
    cfg.name = "lang_teardown";
    TEST_ESP_OK(esp_service_init(&service, &cfg, NULL));
    unsigned peer_calls = 0, owner_calls = 0;
    adf_event_sub_token_t peer, owner;
    TEST_ESP_OK(adf_lang_core_subscribe_ex(&service, count_service_event, &peer_calls, &peer));
    for (unsigned i = 0; i < 4; i++) {
        uint32_t gen = adf_lang_instance_next_gen();
        uint32_t calls = 0;
        TEST_ESP_OK(adf_lang_core_subscribe_ex(&service, count_service_event, &owner_calls, &owner));
        TEST_ESP_OK(adf_lang_event_set_callback(&owner_calls, gen, count_callback, &calls));
        TEST_ESP_OK(esp_service_publish_event(&service, 1, NULL, 0, NULL, NULL));
        adf_lang_event_t event = {.handle = &owner_calls, .instance_gen = gen, .value = 1};
        TEST_ESP_OK(adf_lang_event_post(&event));
        TEST_ESP_OK(adf_lang_core_teardown_subscription(&service, &owner, &owner_calls, gen));
        TEST_ASSERT_EQUAL(ADF_EVENT_SUB_TOKEN_INVALID, owner);
        TEST_ESP_OK(esp_service_publish_event(&service, 1, NULL, 0, NULL, NULL));
        TEST_ASSERT_EQUAL_UINT32(i + 1, owner_calls);
        TEST_ASSERT_EQUAL_UINT32(2 * (i + 1), peer_calls);
        TEST_ESP_OK(adf_lang_event_post(&event));
        uint32_t processed;
        TEST_ESP_OK(adf_lang_event_dispatch(2, 0, &processed));
        TEST_ASSERT_EQUAL_UINT32(1, processed);
        TEST_ASSERT_EQUAL_UINT32(0, calls);
    }
    TEST_ESP_OK(adf_lang_core_unsubscribe(&service, peer));
    TEST_ESP_OK(esp_service_deinit(&service));
    adf_lang_core_release(0);
}

TEST_CASE("operation progress - generation and intermediate byte counts survive until terminal completion",
          "[adf_lang]")
{
    TEST_ESP_OK(adf_lang_event_ensure_init());
    uint32_t owner = adf_lang_instance_next_gen();
    adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
    TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_CAPTURE, &owner, owner, "progress", &op));
    TEST_ASSERT_EQUAL_UINT32(owner, adf_lang_op_get_gen(op));
    TEST_ESP_OK(adf_lang_op_update(op, ADF_LANG_OP_STATE_FINALIZING, 1234, 250));
    adf_lang_op_result_t result = {0};
    TEST_ESP_OK(adf_lang_op_get_result(op, &result));
    TEST_ASSERT_EQUAL(ADF_LANG_OP_STATE_FINALIZING, result.state);
    TEST_ASSERT_EQUAL_UINT32(1234, result.bytes);
    TEST_ASSERT_EQUAL_UINT32(250, result.duration_ms);
    TEST_ASSERT_FALSE(adf_lang_op_state_is_terminal(result.state));
    TEST_ESP_OK(adf_lang_op_complete(op, ADF_LANG_OP_STATE_COMPLETED, ESP_OK, 2345, 500, NULL));
    TEST_ESP_OK(adf_lang_op_complete(op, ADF_LANG_OP_STATE_FAILED, ESP_FAIL, 0, 0, "late"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_op_update(op, ADF_LANG_OP_STATE_FINALIZING, 0, 0));
    TEST_ESP_OK(adf_lang_op_wait(op, 0, &result));
    TEST_ASSERT_EQUAL(ADF_LANG_OP_STATE_COMPLETED, result.state);
    TEST_ASSERT_EQUAL_UINT32(2345, result.bytes);
    TEST_ESP_OK(adf_lang_op_release(op));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, adf_lang_op_get_result(op, &result));
}

TEST_CASE("operations - only the oldest terminal slot can be reclaimed and cancellation is scoped", "[adf_lang][op]")
{
    adf_lang_op_id_t ids[CONFIG_ADF_LANG_OP_TABLE_LEN];
    uint32_t gen = adf_lang_instance_next_gen();
    for (int i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
        TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &ids[i], gen, NULL, &ids[i]));
    }
    adf_lang_op_id_t extra;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &ids[0], gen, NULL, &extra));
    TEST_ESP_OK(adf_lang_op_complete(ids[1], ADF_LANG_OP_STATE_COMPLETED, ESP_OK, 2, 0, NULL));
    TEST_ESP_OK(adf_lang_op_complete(ids[0], ADF_LANG_OP_STATE_COMPLETED, ESP_OK, 1, 0, NULL));
    TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &ids[0], gen, NULL, &extra));
    adf_lang_op_result_t result;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, adf_lang_op_get_result(ids[0], &result));
    TEST_ESP_OK(adf_lang_op_get_result(ids[1], &result));
    TEST_ASSERT_EQUAL_UINT32(2, result.bytes);
    adf_lang_op_cancel_by_owner(NULL, 0, true);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_op_wait(extra, 0, &result));
    adf_lang_op_cancel_by_owner(&ids[0], gen + 1, false);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_op_wait(extra, 0, &result));
    adf_lang_op_cancel_by_owner(&ids[0], gen, false);
    TEST_ESP_OK(adf_lang_op_wait(extra, 0, &result));
    TEST_ASSERT_EQUAL(ADF_LANG_OP_STATE_CANCELLED, result.state);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_op_wait(ids[2], 0, &result));
    TEST_ESP_OK(adf_lang_op_release(extra));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, adf_lang_op_get_result(extra, &result));
    adf_lang_op_reset_all();
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_op_retained_count());
}

typedef struct {
    adf_lang_op_id_t      op;
    SemaphoreHandle_t     done;
    esp_err_t             status;
    adf_lang_op_result_t  result;
} waiter_t;

static void wait_for_shutdown(void *arg)
{
    waiter_t *waiter = arg;
    if (waiter->op == ADF_LANG_OP_INVALID) {
        adf_lang_event_t event;
        waiter->status = adf_lang_event_poll(&event, 5000);
    } else {
        waiter->status = adf_lang_op_wait(waiter->op, 5000, &waiter->result);
    }
    xSemaphoreGive(waiter->done);
    vTaskDelete(NULL);
}

TEST_CASE("shutdown - wake blocked poller and all four operation waiters before recycling slots", "[adf_lang][op]")
{
    TEST_ESP_OK(adf_lang_event_init());
    adf_lang_op_id_t op;
    TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &op, adf_lang_instance_next_gen(), NULL, &op));
    SemaphoreHandle_t done = xSemaphoreCreateCounting(5, 0);
    TEST_ASSERT_NOT_NULL(done);
    static waiter_t waiters[5];
    int started = 0;
    // A higher priority task on the runner's core enters its wait before the runner resumes.
    for (; started < 5; started++) {
        waiters[started] = (waiter_t) {.op = started == 4 ? ADF_LANG_OP_INVALID : op, .done = done};
        if (xTaskCreatePinnedToCore(wait_for_shutdown, "adf_wait", 4096, &waiters[started],
                                    uxTaskPriorityGet(NULL) + 1, NULL, xPortGetCoreID()) != pdPASS) {
            break;
        }
    }
    adf_lang_op_result_t result;
    esp_err_t overflow = adf_lang_op_wait(op, 10, &result);
    esp_err_t shutdown = adf_lang_event_deinit();
    for (int i = 0; i < started; i++) {
        TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(done, pdMS_TO_TICKS(6000)));
    }
    vSemaphoreDelete(done);
    TEST_ASSERT_EQUAL_INT(5, started);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, overflow);
    TEST_ESP_OK(shutdown);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, waiters[4].status);
    for (int i = 0; i < 4; i++) {
        TEST_ESP_OK(waiters[i].status);
        TEST_ASSERT_EQUAL(ADF_LANG_OP_STATE_CANCELLED, waiters[i].result.state);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, waiters[i].result.err);
    }
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_op_retained_count());
}

typedef struct cleanup_probe {
    adf_lang_cleanup_entry_t  entry;
    struct cleanup_probe     *enqueue;
    esp_err_t                 nested;
    int                       calls;
} cleanup_probe_t;

static esp_err_t retry_cleanup(void *arg)
{
    cleanup_probe_t *probe = arg;
    if (++probe->calls == 1 && probe->enqueue) {
        probe->nested = adf_lang_core_reap_cleanup();
        adf_lang_core_defer_cleanup(&probe->enqueue->entry, probe->enqueue, retry_cleanup);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

TEST_CASE("cleanup - a failed owner does not block peers or lose newly queued work", "[adf_lang][fault]")
{
    cleanup_probe_t later = {0}, peer = {0}, failing = {.enqueue = &later};
    adf_lang_core_defer_cleanup(&peer.entry, &peer, retry_cleanup);
    adf_lang_core_defer_cleanup(&failing.entry, &failing, retry_cleanup);
    adf_lang_core_defer_cleanup(&failing.entry, &failing, retry_cleanup);
    esp_err_t first = adf_lang_core_reap_cleanup();
    unsigned pending = adf_lang_core_pending_cleanup_count();
    int deferred = later.calls;
    TEST_ESP_OK(adf_lang_core_reap_cleanup());
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, first);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, failing.nested);
    TEST_ASSERT_EQUAL_UINT32(2, pending);
    TEST_ASSERT_EQUAL_INT(0, deferred);
    TEST_ASSERT_EQUAL_INT(1, later.calls);
    TEST_ASSERT_EQUAL_INT(1, peer.calls);
    TEST_ASSERT_EQUAL_INT(2, failing.calls);
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
}

TEST_CASE("button - keep the event inbox alive until the publisher closes", "[adf_lang][button]")
{
    adf_lang_button_handle_t button = NULL;
    TEST_ESP_OK(adf_lang_button_create(NULL, &button));
    CHECK_IDENTITY(button, button);
    TEST_ASSERT_TRUE(adf_lang_event_ready());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_event_deinit());
    TEST_ESP_OK(adf_lang_button_start(button));
    TEST_ESP_OK(adf_lang_button_stop(button));
    TEST_ESP_OK(adf_lang_button_destroy(button));
}

TEST_CASE("OTA - creation does not require an update slot", "[adf_lang][ota]")
{
    TEST_ASSERT_FALSE(adf_lang_ota_has_update_slot());  // The Unity partition table only has a factory app.
    adf_lang_ota_handle_t ota = NULL;
    TEST_ESP_OK(adf_lang_ota_create(NULL, &ota));
    CHECK_IDENTITY(ota, ota);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_ota_start(ota));
    adf_lang_ota_progress_t progress;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_ota_get_progress(ota, NULL));
    TEST_ESP_OK(adf_lang_ota_get_progress(ota, &progress));
    TEST_ASSERT_FALSE(progress.done || progress.ready);
    TEST_ASSERT_EQUAL_INT(-1, progress.percent);
    TEST_ESP_OK(adf_lang_ota_stop(ota));
    TEST_ESP_OK(adf_lang_ota_set_url(ota, "http://192.0.2.1/app.bin", NULL));
#if !CONFIG_OTA_ENABLE_ROLLBACK
    bool pending = true;
    TEST_ESP_OK(adf_lang_ota_is_pending(&pending));
    TEST_ASSERT_FALSE(pending);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_ota_confirm());
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_ota_rollback());
#endif  /* !CONFIG_OTA_ENABLE_ROLLBACK */
    TEST_ESP_OK(adf_lang_ota_destroy(ota));
}

TEST_CASE("Wi-Fi - recreate after abandoning a session", "[adf_lang][wifi]")
{
    adf_lang_wifi_handle_t wifi = NULL;
    esp_err_t ret = adf_lang_wifi_create(NULL, &wifi);
#if !CONFIG_SOC_WIFI_SUPPORTED
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        return;
    }
#endif  /* !CONFIG_SOC_WIFI_SUPPORTED */
    TEST_ESP_OK(ret);
    CHECK_IDENTITY(wifi, wifi);
    adf_lang_wifi_info_t info;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_wifi_get_info(NULL, &info));
    TEST_ESP_OK(adf_lang_wifi_get_info(wifi, &info));
    TEST_ASSERT_EQUAL_STRING("", info.ap_ssid);
    TEST_ASSERT_EQUAL_STRING("", info.ap_ip);
    TEST_ESP_OK(adf_lang_wifi_destroy_abandoned(wifi));
    TEST_ESP_OK(adf_lang_wifi_create(NULL, &wifi));
    TEST_ESP_OK(adf_lang_wifi_destroy(wifi));
}

TEST_CASE("protocols - unconfigured sessions and roles: reject unconfigured start and accept URLs", "[adf_lang]")
{
    adf_lang_rtsp_cfg_t rcfg = ADF_LANG_RTSP_CFG_DEFAULT();
    adf_lang_rtsp_handle_t rtsp = NULL;
    rcfg.role = (adf_lang_rtsp_role_t)3;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_rtsp_create(&rcfg, &rtsp));
    for (int role = ADF_LANG_RTSP_ROLE_SERVER; role <= ADF_LANG_RTSP_ROLE_SINK; role++) {
        rcfg.role = (adf_lang_rtsp_role_t)role;
        TEST_ESP_OK(adf_lang_rtsp_create(&rcfg, &rtsp));
        if (role == ADF_LANG_RTSP_ROLE_SRC) {
            CHECK_IDENTITY(rtsp, rtsp);
            TEST_ASSERT_NOT_NULL(adf_lang_rtsp_node(rtsp));
            TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_rtsp_start(rtsp));
            TEST_ESP_OK(adf_lang_rtsp_stop(rtsp));
        }
        TEST_ESP_OK(adf_lang_rtsp_set_url(rtsp, "rtsp://192.0.2.1/live"));
        TEST_ESP_OK(adf_lang_rtsp_destroy(rtsp));
    }
    adf_lang_rtmp_cfg_t mcfg = ADF_LANG_RTMP_CFG_DEFAULT();
    adf_lang_rtmp_handle_t rtmp = NULL;
    for (int role = ADF_LANG_RTMP_ROLE_SERVER; role <= ADF_LANG_RTMP_ROLE_SINK; role++) {
        mcfg.role = (adf_lang_rtmp_role_t)role;
        TEST_ESP_OK(adf_lang_rtmp_create(&mcfg, &rtmp));
        if (role == ADF_LANG_RTMP_ROLE_SINK) {
            CHECK_IDENTITY(rtmp, rtmp);
            TEST_ASSERT_NOT_NULL(adf_lang_rtmp_node(rtmp));
            TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_rtmp_start(rtmp));
            TEST_ESP_OK(adf_lang_rtmp_stop(rtmp));
        }
        TEST_ESP_OK(adf_lang_rtmp_set_url(rtmp, "rtmp://192.0.2.1/live/test"));
        TEST_ESP_OK(adf_lang_rtmp_destroy(rtmp));
    }
    adf_lang_sip_handle_t sip = NULL;
    TEST_ESP_OK(adf_lang_sip_create(NULL, &sip));
    CHECK_IDENTITY(sip, sip);
    TEST_ASSERT_NOT_NULL(adf_lang_sip_node(sip));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_sip_start(sip));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_sip_call(sip, "1002"));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_sip_answer(sip));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_sip_hangup(sip));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, adf_lang_sip_send_message(sip, "no session"));
    TEST_ESP_OK(adf_lang_sip_stop(sip));
    TEST_ESP_OK(adf_lang_sip_set_uri(sip, "udp://1001:secret@192.0.2.1:5060"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_sip_send_dtmf(sip, 'x'));
    TEST_ESP_OK(adf_lang_sip_destroy(sip));
}

#if CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS
TEST_CASE("runtime adapters - protocol binding installs a working Media Lib UDP socket adapter", "[adf_lang]")
{
    TEST_ESP_OK(esp_netif_init());
    adf_lang_rtsp_handle_t rtsp = NULL;
    TEST_ESP_OK(adf_lang_rtsp_create(NULL, &rtsp));
    int fd = media_lib_socket_open(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    TEST_ASSERT_GREATER_OR_EQUAL(0, fd);
    struct sockaddr_in address = {.sin_family = AF_INET};
    int bound = media_lib_socket_bind(fd, (struct sockaddr *)&address, sizeof(address));
    int closed = media_lib_socket_close(fd);
    TEST_ESP_OK(adf_lang_rtsp_destroy(rtsp));
    TEST_ASSERT_EQUAL_INT(0, bound);
    TEST_ASSERT_EQUAL_INT(0, closed);
}
#endif  /* CONFIG_ADF_LANG_INIT_MEDIA_ADAPTERS */

TEST_CASE("codecs - two players share codecs and release in either order", "[adf_lang]")
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    for (int order = 0; order < 2; order++) {
        adf_lang_player_handle_t  player = NULL, second = NULL;
        TEST_ESP_OK(adf_lang_player_create(&cfg, &player));
        CHECK_IDENTITY(player, player);
        TEST_ESP_OK(adf_lang_player_create(&cfg, &second));
        TEST_ASSERT_NOT_EQUAL(adf_lang_player_get_instance_gen(player), adf_lang_player_get_instance_gen(second));
        TEST_ESP_OK(adf_lang_player_destroy(order ? second : player));
        TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
        TEST_ESP_OK(adf_lang_player_destroy(order ? player : second));
    }
}

TEST_CASE("capture guards - audio recorder rejects camera operations and abandoned idle owners release devices",
          "[adf_lang]")
{
    adf_lang_recorder_cfg_t cfg = ADF_LANG_RECORDER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    adf_lang_recorder_handle_t rec = NULL;
    const float invalid[] = {NAN, INFINITY, -INFINITY, -0.5f, 61};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        cfg.mic_gain_db = invalid[i];
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_create(&cfg, &rec));
        TEST_ASSERT_NULL(rec);
    }
    cfg.mic_gain_db = -1;
    TEST_ESP_OK(adf_lang_capture_create(&cfg, &rec));
    CHECK_IDENTITY(capture, rec);
    TEST_ESP_OK(adf_lang_capture_set_gain(rec, 30.0f));
    TEST_ESP_OK(adf_lang_capture_enable_stream(rec, 0, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_one_shot(rec, cfg.stream_num));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_one_shot(rec, cfg.stream_num));
    uint16_t width = 0, height = 0;
    uint8_t fps = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_get_camera_format(rec, &width, &height, &fps));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_set_overlay_redraw(rec, true));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_set_overlay_redraw(rec, true));
    uint8_t data[16];
    size_t bytes = 0;
    uint32_t pts = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_read_video(rec, data, sizeof(data), &bytes, &pts, 0));
    TEST_ESP_OK(adf_lang_capture_destroy_abandoned(rec));
    TEST_ESP_OK(adf_lang_capture_create(&cfg, &rec));
    TEST_ESP_OK(adf_lang_capture_destroy(rec));
}
