/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_ARG    create - NULL out_service, destroy - NULL service,
 *                          apply_setup - NULL service, get_status - NULL argument
 *   ESP_ERR_INVALID_STATE  create - second instance, apply_setup - running service,
 *                          start - external host without a running hub,
 *                          start - hub already in FAULT
 *   ESP_FAIL               start - hub start fails, start - audio init fails,
 *                          stop - audio deinit fails, stop - client close and hub stop fail,
 *                          stop - hub deinit fails leaving FAULT
 *   ESP_ERR_TIMEOUT        flush - zero timeout on full queue, blocked subscriber on flush and stop
 *   ESP_OK                 every other case of groups 1 to 3
 */

#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_service_scheduler.h"
#include "esp_timer.h"

#include "esp_bt_service.h"
#include "esp_bt_service_ops.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG             "[esp_bt_service]"
#define UT_SCHED_CYCLES    8
#define UT_SCHED_LEAK_TOL  512

/**
 * @brief  Scheduler test context overriding task stack placement
 */
typedef struct {
    bool  is_ext;  /*!< Value applied to cfg->is_ext for esp_bt_service tasks */
    int   calls;   /*!< Number of matching scheduler queries observed */
} ut_sched_ctx_t;

static esp_err_t ut_sched_cb(const esp_service_thread_request_t *request, esp_service_thread_cfg_t *cfg, void *ctx)
{
    ut_sched_ctx_t *sched = ctx;

    if (ESP_SERVICE_SCHEDULER_SERVICE_NAME_IS(request, ESP_BT_SERVICE_NAME)) {
        cfg->is_ext = sched->is_ext;
        sched->calls++;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static void check_scheduler_task_reclaim(bool is_ext)
{
    ut_sched_ctx_t sched = {.is_ext = is_ext};

    TEST_ESP_OK(esp_service_scheduler_set_cb(ut_sched_cb, &sched));
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);

    /* Warm up once so first-start one-time allocations settle before taking the baseline. */
    ut_start();
    ut_stop();
    vTaskDelay(pdMS_TO_TICKS(50));

    size_t baseline_internal = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    size_t baseline_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    int calls_before = sched.calls;

    for (int i = 0; i < UT_SCHED_CYCLES; i++) {
        ut_start();
        ut_stop();
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(50));

    size_t after_internal = heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    size_t after_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

    ut_destroy();
    TEST_ESP_OK(esp_service_scheduler_set_cb(NULL, NULL));

    TEST_ASSERT_GREATER_OR_EQUAL_INT(UT_SCHED_CYCLES, sched.calls - calls_before);
    size_t leaked_internal = (baseline_internal > after_internal) ? (baseline_internal - after_internal) : 0;
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(UT_SCHED_LEAK_TOL, (uint32_t)leaked_internal);
    if (is_ext) {
        size_t leaked_spiram = (baseline_spiram > after_spiram) ? (baseline_spiram - after_spiram) : 0;
        TEST_ASSERT_LESS_OR_EQUAL_UINT32(UT_SCHED_LEAK_TOL, (uint32_t)leaked_spiram);
    }
}

void esp_bt_service_ut_force_link(void)
{
}

/* ── Group 1: create and destroy ─────────────────────────── */

TEST_CASE("create - default config: stack untouched and default name used", UT_TAG)
{
    const char *name = NULL;

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_expect_calls("");
    TEST_ESP_OK(esp_service_get_name(ESP_SERVICE_BASE(ut_service()), &name));
    TEST_ASSERT_EQUAL_STRING(ESP_BT_SERVICE_NAME, name);

    ut_destroy();
    ut_expect_calls("");
}

TEST_CASE("create - custom name: used as service name", UT_TAG)
{
    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
    esp_bt_service_t *service = NULL;
    const char *name = NULL;

    cfg.name = "my_bt";
    TEST_ESP_OK(esp_bt_service_create(&cfg, &service));
    TEST_ESP_OK(esp_service_get_name(ESP_SERVICE_BASE(service), &name));
    TEST_ASSERT_EQUAL_STRING("my_bt", name);
    TEST_ESP_OK(esp_bt_service_destroy(service));
}

TEST_CASE("create - second instance: rejected until the first is destroyed", UT_TAG)
{
    esp_bt_service_t *second = NULL;

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_create(NULL, &second));
    TEST_ASSERT_NULL(second);
    ut_destroy();

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("create - NULL out_service: returns ESP_ERR_INVALID_ARG and leaves no instance", UT_TAG)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_create(NULL, NULL));

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_destroy();
    ut_expect_calls("");
}

TEST_CASE("destroy - NULL service: returns ESP_ERR_INVALID_ARG", UT_TAG)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_destroy(NULL));
}

/* ── Group 2: setup and status ───────────────────────────── */

TEST_CASE("apply_setup - NULL service: returns ESP_ERR_INVALID_ARG", UT_TAG)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_apply_setup(NULL, NULL));
}

TEST_CASE("apply_setup - running service: returns ESP_ERR_INVALID_STATE", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_apply_setup(ut_service(), NULL));

    ut_stop();
    ut_set_roles(0, 0, false, false);
    TEST_ESP_OK(esp_bt_service_apply_setup(ut_service(), NULL));
    esp_bt_service_status_t status;
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_TRUE(status.connectable);
    TEST_ASSERT_TRUE(status.discoverable);
    ut_destroy();
}

TEST_CASE("get_status - NULL argument: returns ESP_ERR_INVALID_ARG", UT_TAG)
{
    esp_bt_service_status_t status;

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_get_status(NULL, &status));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_get_status(ut_service(), NULL));
    ut_destroy();
}

/* ── Group 3: lifecycle and hub ownership ────────────────── */

TEST_CASE("start/stop - owned host with Classic audio: brings the stack up in order and reverses it", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);

    ut_start();
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_TRUE(fake->audio_inited);
    TEST_ASSERT_EQUAL(1, fake->clients);
    TEST_ASSERT_EQUAL(1, fake->scan_mode_calls);
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_TRUE(fake->discoverable);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, fake->audio_cfg->classic.roles);
    TEST_ASSERT_NOT_NULL(fake->audio_cfg->event_cb);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    TEST_ASSERT_FALSE(fake->audio_inited);
    TEST_ASSERT_EQUAL(0, fake->clients);
    ut_destroy();
}

TEST_CASE("start/stop - no module selected: only the hub and the hub client come up", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);

    ut_start();
    ut_expect_calls("hub_init,hub_start,client_open," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, 0);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,client_open," UT_GAP_SUBSCRIBE "," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - hub start fails: rolled back and reported", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_start_fail = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - hub left in FAULT: stopped on the way out", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_start_fail = true;
    fake_bt_state()->hub_start_fault = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_destroy();
    ut_expect_calls("hub_init,hub_start,hub_stop,hub_deinit");
}

TEST_CASE("start - hub init fails leaving FAULT: deinitialized on teardown and restartable", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_init_fail = true;
    fake_bt_state()->hub_init_fault = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_stop();
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);

    fake_bt_state()->hub_init_fail = false;
    fake_bt_state()->hub_init_fault = false;
    ut_start();
    ut_expect_calls("hub_init,hub_deinit,hub_init,hub_start,client_open," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, 0);

    ut_stop();
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - hub init fails leaving FAULT and deinit fails: retried by subsequent stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_init_fail = true;
    fake_bt_state()->hub_init_fault = true;
    fake_bt_state()->hub_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_FAULT, 0);

    ut_stop();
    ut_expect_calls("hub_init,hub_deinit,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - hub init fails cleanly without FAULT: hub deinit not called", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_init_fail = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_stop();
    ut_expect_calls("hub_init");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - hub already in FAULT: returns ESP_ERR_INVALID_STATE and leaves FAULT untouched", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_state = ESP_BT_HUB_STATE_FAULT;

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_FAULT, 0);

    ut_stop();
    ut_expect_calls("");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_FAULT, 0);
    ut_destroy();
}

TEST_CASE("start - audio init fails: rolled back and audio left down", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    fake_bt_state()->audio_init_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - audio rollback fails once: retried by the same teardown", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    fake_bt_state()->audio_init_fails = 1;
    fake_bt_state()->audio_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,audio_deinit,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - audio rollback keeps failing: finished by a later stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    fake_bt_state()->audio_init_fails = 1;
    fake_bt_state()->audio_deinit_fails = 2;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,audio_deinit,audio_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,audio_deinit,audio_deinit,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("stop - audio deinit fails: service kept alive for a retried stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();
    fake_bt_state()->audio_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);

    esp_bt_audio_event_classic_profile_st_t st = {
        .role = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK,
        .state = ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED, ut_events()->profile.state);

    ut_stop();
    ut_expect_calls_contain("audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit,audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("stop - client close and hub stop fail: retried without repeating earlier steps", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    fake_bt_state()->client_close_fails = 1;
    fake_bt_state()->hub_stop_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_RUNNING, 0);
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_FAULT, 0);

    ut_stop();
    ut_expect_calls_contain("audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,client_close,hub_stop,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("stop - hub deinit fails leaving FAULT: retried without calling hub_stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    fake_bt_state()->hub_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_FAULT, 0);
    TEST_ASSERT_EQUAL(FAKE_HUB_FAULT_DEINIT, fake_bt_state()->hub_fault_phase);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit,"
                    UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    TEST_ASSERT_EQUAL(FAKE_HUB_FAULT_NONE, fake_bt_state()->hub_fault_phase);
    ut_destroy();
}

TEST_CASE("destroy - hub deinit fails leaving FAULT on stop: retried without calling hub_stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    fake_bt_state()->hub_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_FAULT, 0);
    TEST_ASSERT_EQUAL(FAKE_HUB_FAULT_DEINIT, fake_bt_state()->hub_fault_phase);

    ut_destroy();
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit,"
                    UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit,hub_deinit");
    TEST_ASSERT_EQUAL(ESP_BT_HUB_STATE_STOPPED, fake_bt_state()->hub_state);
    TEST_ASSERT_EQUAL(FAKE_HUB_FAULT_NONE, fake_bt_state()->hub_fault_phase);
}

TEST_CASE("start - hub initialized by the application: started but not deinitialized", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    fake_bt_state()->hub_state = ESP_BT_HUB_STATE_INITIALIZED;

    ut_start();
    ut_expect_calls("hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);

    ut_stop();
    ut_expect_calls("hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop");
    TEST_ASSERT_EQUAL(ESP_BT_HUB_STATE_INITIALIZED, fake_bt_state()->hub_state);
    ut_destroy();
}

TEST_CASE("start - externally initialized hub fails start leaving FAULT: stopped without deinit", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    fake_bt_state()->hub_state = ESP_BT_HUB_STATE_INITIALIZED;
    fake_bt_state()->hub_start_fail = true;
    fake_bt_state()->hub_start_fault = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_start,hub_stop");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_INITIALIZED, 0);

    ut_stop();
    ut_expect_calls("hub_start,hub_stop");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_INITIALIZED, 0);
    ut_destroy();
}

TEST_CASE("start - hub already running: used as is", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    fake_bt_state()->hub_state = ESP_BT_HUB_STATE_RUNNING;

    ut_start();
    ut_expect_calls("audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);

    ut_stop();
    ut_expect_calls("audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit," UT_GAP_UNSUBSCRIBE "client_close");
    TEST_ASSERT_EQUAL(ESP_BT_HUB_STATE_RUNNING, fake_bt_state()->hub_state);
    ut_destroy();
}

TEST_CASE("start - external host: requires a running hub and never touches the hub lifecycle", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_EXTERNAL);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);

    ut_stop();
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);

    fake_bt_state()->hub_state = ESP_BT_HUB_STATE_RUNNING;
    ut_start();
    ut_expect_calls("audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);
    esp_bt_service_status_t status;
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_HOST_EXTERNAL, status.host_mode);

    ut_stop();
    ut_expect_calls("audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",audio_deinit," UT_GAP_UNSUBSCRIBE "client_close");
    TEST_ASSERT_EQUAL(ESP_BT_HUB_STATE_RUNNING, fake_bt_state()->hub_state);
    ut_destroy();
}

TEST_CASE("scheduler - internal stack tasks reclaim memory on stop", UT_TAG)
{
    check_scheduler_task_reclaim(false);
}

#if CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
TEST_CASE("scheduler - external stack tasks reclaim memory on stop", UT_TAG)
{
    check_scheduler_task_reclaim(true);
}
#endif  /* CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM */

/**
 * @brief  Synchronization state for holding the event task inside a subscriber callback
 */
typedef struct {
    SemaphoreHandle_t  entered1;   /*!< Signaled when delivery 1 pauses in the callback */
    SemaphoreHandle_t  release1;   /*!< Waited on by delivery 1 before continuing */
    SemaphoreHandle_t  entered2;   /*!< Signaled when delivery 3 pauses in the callback */
    SemaphoreHandle_t  release2;   /*!< Waited on by delivery 3 before continuing */
    _Atomic int        delivered;  /*!< Count of matching events observed by the subscriber */
} ut_flush_block_ctx_t;

/**
 * @brief  Context for running bt_service_event_flush() from a helper task
 */
typedef struct {
    esp_bt_service_t   *service;     /*!< Service under test */
    uint32_t            timeout_ms;  /*!< Flush timeout in milliseconds */
    esp_err_t           ret;         /*!< Return code captured from bt_service_event_flush() */
    SemaphoreHandle_t   done;        /*!< Signaled just before the helper task deletes itself */
} ut_flush_task_ctx_t;

static void ut_flush_block_cb(const adf_event_t *event, void *ctx)
{
    ut_flush_block_ctx_t *block = ctx;

    if (event->event_id != ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD) {
        return;
    }
    int count = atomic_fetch_add(&block->delivered, 1) + 1;
    if (count == 1 && block->entered1 != NULL && block->release1 != NULL) {
        xSemaphoreGive(block->entered1);
        xSemaphoreTake(block->release1, portMAX_DELAY);
    } else if (count == 3 && block->entered2 != NULL && block->release2 != NULL) {
        xSemaphoreGive(block->entered2);
        xSemaphoreTake(block->release2, portMAX_DELAY);
    }
}

static void ut_flush_task(void *arg)
{
    ut_flush_task_ctx_t *ctx = arg;

    ctx->ret = bt_service_event_flush(ctx->service, ctx->timeout_ms);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void ut_flush_cleanup(ut_flush_block_ctx_t *block, bool subscribed)
{
    if (block->release1 != NULL) {
        xSemaphoreGive(block->release1);
    }
    if (block->release2 != NULL) {
        xSemaphoreGive(block->release2);
    }
    if (subscribed) {
        TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                                  ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD));
    }
    ut_stop();
    ut_destroy();
    if (block->entered1 != NULL) {
        vSemaphoreDelete(block->entered1);
    }
    if (block->release1 != NULL) {
        vSemaphoreDelete(block->release1);
    }
    if (block->entered2 != NULL) {
        vSemaphoreDelete(block->entered2);
    }
    if (block->release2 != NULL) {
        vSemaphoreDelete(block->release2);
    }
}

TEST_CASE("flush - full queue with zero timeout: returns ESP_ERR_TIMEOUT immediately", UT_TAG)
{
    ut_flush_block_ctx_t block = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    block.entered1 = xSemaphoreCreateBinary();
    block.release1 = xSemaphoreCreateBinary();
    if (block.entered1 == NULL || block.release1 == NULL) {
        ut_flush_cleanup(&block, false);
        TEST_FAIL_MESSAGE("Failed to create test semaphores");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = ut_flush_block_cb;
    info.handler_ctx = &block;
    esp_err_t sub_ret = esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info);
    if (sub_ret != ESP_OK) {
        ut_flush_cleanup(&block, false);
        TEST_ESP_OK(sub_ret);
    }

    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(block.entered1, pdMS_TO_TICKS(4000)) != pdTRUE) {
        ut_flush_cleanup(&block, true);
        TEST_FAIL_MESSAGE("Timed out waiting for subscriber callback");
    }

    for (int i = 0; i < 32; i++) {
        fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    }

    int64_t started_us = esp_timer_get_time();
    esp_err_t ret = bt_service_event_flush(ut_service(), 0);
    int64_t elapsed_ms = (esp_timer_get_time() - started_us) / 1000;

    ut_flush_cleanup(&block, true);

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ret);
    TEST_ASSERT_LESS_THAN_INT32(50, (int32_t)elapsed_ms);
}

TEST_CASE("flush - blocked subscriber and full queue: flush and stop time out cleanly", UT_TAG)
{
    ut_flush_block_ctx_t block = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    block.entered1 = xSemaphoreCreateBinary();
    block.release1 = xSemaphoreCreateBinary();
    if (block.entered1 == NULL || block.release1 == NULL) {
        ut_flush_cleanup(&block, false);
        TEST_FAIL_MESSAGE("Failed to create test semaphores");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = ut_flush_block_cb;
    info.handler_ctx = &block;
    esp_err_t sub_ret = esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info);
    if (sub_ret != ESP_OK) {
        ut_flush_cleanup(&block, false);
        TEST_ESP_OK(sub_ret);
    }

    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(block.entered1, pdMS_TO_TICKS(4000)) != pdTRUE) {
        ut_flush_cleanup(&block, true);
        TEST_FAIL_MESSAGE("Timed out waiting for subscriber callback");
    }

    for (int i = 0; i < 32; i++) {
        fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    }

    int64_t flush_start = esp_timer_get_time();
    esp_err_t flush_ret = bt_service_event_flush(ut_service(), 120);
    int64_t flush_ms = (esp_timer_get_time() - flush_start) / 1000;

    int64_t stop_start = esp_timer_get_time();
    esp_err_t stop_ret = esp_service_stop(ESP_SERVICE_BASE(ut_service()));
    int64_t stop_ms = (esp_timer_get_time() - stop_start) / 1000;

    ut_flush_cleanup(&block, true);

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, flush_ret);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(100, (int32_t)flush_ms);
    TEST_ASSERT_LESS_THAN_INT32(1000, (int32_t)flush_ms);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, stop_ret);
    TEST_ASSERT_GREATER_OR_EQUAL_INT32(1800, (int32_t)stop_ms);
    TEST_ASSERT_LESS_THAN_INT32(4000, (int32_t)stop_ms);
}

TEST_CASE("flush - late ack from timed-out flush: subsequent flush waits for its own marker", UT_TAG)
{
    ut_flush_block_ctx_t block = {0};
    ut_flush_task_ctx_t fb = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    block.entered1 = xSemaphoreCreateBinary();
    block.release1 = xSemaphoreCreateBinary();
    block.entered2 = xSemaphoreCreateBinary();
    block.release2 = xSemaphoreCreateBinary();
    fb.done = xSemaphoreCreateBinary();
    if (block.entered1 == NULL || block.release1 == NULL || block.entered2 == NULL || block.release2 == NULL
        || fb.done == NULL) {
        ut_flush_cleanup(&block, false);
        if (fb.done != NULL) {
            vSemaphoreDelete(fb.done);
        }
        TEST_FAIL_MESSAGE("Failed to create test semaphores");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = ut_flush_block_cb;
    info.handler_ctx = &block;
    esp_err_t sub_ret = esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info);
    if (sub_ret != ESP_OK) {
        ut_flush_cleanup(&block, false);
        vSemaphoreDelete(fb.done);
        TEST_ESP_OK(sub_ret);
    }

    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(block.entered1, pdMS_TO_TICKS(4000)) != pdTRUE) {
        ut_flush_cleanup(&block, true);
        vSemaphoreDelete(fb.done);
        TEST_FAIL_MESSAGE("Timed out waiting for delivery 1");
    }

    esp_err_t flush_a_ret = bt_service_event_flush(ut_service(), 50);

    for (int i = 0; i < 4; i++) {
        fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    }

    fb.service = ut_service();
    fb.timeout_ms = 4000;
    fb.ret = ESP_FAIL;
    if (xTaskCreate(ut_flush_task, "ut_flush_b", 4096, &fb, 5, NULL) != pdPASS) {
        ut_flush_cleanup(&block, true);
        vSemaphoreDelete(fb.done);
        TEST_FAIL_MESSAGE("Failed to create helper flush task");
    }

    bool flush_b_queued = false;
    for (int waited = 0; waited < 1000; waited += 10) {
        if (uxQueueMessagesWaiting(ut_service()->queue) == 6) {
            flush_b_queued = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!flush_b_queued) {
        xSemaphoreGive(block.release1);
        xSemaphoreGive(block.release2);
        xSemaphoreTake(fb.done, pdMS_TO_TICKS(4000));
        ut_flush_cleanup(&block, true);
        vSemaphoreDelete(fb.done);
        TEST_FAIL_MESSAGE("Timed out waiting for Flush B to enter the event queue");
    }
    vTaskDelay(pdMS_TO_TICKS(10));

    xSemaphoreGive(block.release1);
    if (xSemaphoreTake(block.entered2, pdMS_TO_TICKS(4000)) != pdTRUE) {
        xSemaphoreGive(block.release2);
        xSemaphoreTake(fb.done, pdMS_TO_TICKS(4000));
        ut_flush_cleanup(&block, true);
        vSemaphoreDelete(fb.done);
        TEST_FAIL_MESSAGE("Timed out waiting for delivery 3");
    }

    BaseType_t early_done = xSemaphoreTake(fb.done, pdMS_TO_TICKS(50));
    int delivered_while_blocked = atomic_load(&block.delivered);

    xSemaphoreGive(block.release2);
    BaseType_t final_done = xSemaphoreTake(fb.done, pdMS_TO_TICKS(4000));
    int delivered_after_flush = atomic_load(&block.delivered);

    ut_flush_cleanup(&block, true);
    vSemaphoreDelete(fb.done);

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, flush_a_ret);
    TEST_ASSERT_EQUAL(pdFALSE, early_done);
    TEST_ASSERT_EQUAL_INT(3, delivered_while_blocked);
    TEST_ASSERT_EQUAL(pdTRUE, final_done);
    TEST_ESP_OK(fb.ret);
    TEST_ASSERT_EQUAL_INT(5, delivered_after_flush);
}

TEST_CASE("addr_from_str - boundary lengths, invalid syntax, and valid addresses: parsed safely", UT_TAG)
{
    uint8_t addr[6] = {0};

    TEST_ASSERT_FALSE(bt_service_addr_from_str(NULL, addr));
    TEST_ASSERT_FALSE(bt_service_addr_from_str("AA:BB:CC:DD:EE:FF", NULL));
    TEST_ASSERT_FALSE(bt_service_addr_from_str(NULL, NULL));

    static const char *const invalid_short[] = {
        "",
        "A",
        "AA",
        "AA:",
        "AA:BB:",
        "AA:BB:CC:",
        "AA:BB:CC:DD:",
        "AA:BB:CC:DD:EE:",
        "AA:BB:CC:DD:EE:F",
    };
    for (size_t i = 0; i < sizeof(invalid_short) / sizeof(invalid_short[0]); i++) {
        size_t len = strlen(invalid_short[i]);
        char *buf = malloc(len + 1);
        TEST_ASSERT_NOT_NULL(buf);
        memcpy(buf, invalid_short[i], len + 1);
        bool ok = bt_service_addr_from_str(buf, addr);
        free(buf);
        TEST_ASSERT_FALSE(ok);
    }

    static const char *const invalid_overlong_and_syntax[] = {
        "AA:BB:CC:DD:EE:FF0",
        "AA:BB:CC:DD:EE:FF:00",
        "AA-BB:CC:DD:EE:FF",
        "AA:BB-CC:DD:EE:FF",
        "AA:BB:CC-DD:EE:FF",
        "AA:BB:CC:DD-EE:FF",
        "AA:BB:CC:DD:EE-FF",
        "GA:BB:CC:DD:EE:FF",
        "AA:BG:CC:DD:EE:FF",
        "/0:BB:CC:DD:EE:FF",
        "@A:BB:CC:DD:EE:FF",
        "AA:BB:CC:DD:EE:FZ",
    };
    for (size_t i = 0; i < sizeof(invalid_overlong_and_syntax) / sizeof(invalid_overlong_and_syntax[0]); i++) {
        size_t len = strlen(invalid_overlong_and_syntax[i]);
        char *buf = malloc(len + 1);
        TEST_ASSERT_NOT_NULL(buf);
        memcpy(buf, invalid_overlong_and_syntax[i], len + 1);
        bool ok = bt_service_addr_from_str(buf, addr);
        free(buf);
        TEST_ASSERT_FALSE(ok);
    }

    static const uint8_t expected_aabb[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    static const char *const valid_upper = "AA:BB:CC:DD:EE:FF";
    char *upper_buf = malloc(ESP_BT_SERVICE_ADDR_LEN);
    TEST_ASSERT_NOT_NULL(upper_buf);
    memcpy(upper_buf, valid_upper, ESP_BT_SERVICE_ADDR_LEN);
    memset(addr, 0, sizeof(addr));
    bool upper_ok = bt_service_addr_from_str(upper_buf, addr);
    free(upper_buf);
    TEST_ASSERT_TRUE(upper_ok);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_aabb, addr, sizeof(addr));

    static const char *const valid_lower = "aa:bb:cc:dd:ee:ff";
    char *lower_buf = malloc(ESP_BT_SERVICE_ADDR_LEN);
    TEST_ASSERT_NOT_NULL(lower_buf);
    memcpy(lower_buf, valid_lower, ESP_BT_SERVICE_ADDR_LEN);
    memset(addr, 0, sizeof(addr));
    bool lower_ok = bt_service_addr_from_str(lower_buf, addr);
    free(lower_buf);
    TEST_ASSERT_TRUE(lower_ok);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_aabb, addr, sizeof(addr));

    static const uint8_t expected_mixed[6] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAF};
    memset(addr, 0, sizeof(addr));
    TEST_ASSERT_TRUE(bt_service_addr_from_str("01:23:45:67:89:aF", addr));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected_mixed, addr, sizeof(addr));
}
