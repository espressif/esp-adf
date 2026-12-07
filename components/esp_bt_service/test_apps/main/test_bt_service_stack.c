/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_STATE  start - external host that is not running
 *   ESP_OK                 every other case of the group, on the real stack
 */

#include <inttypes.h>
#include <stdio.h>

#include "sdkconfig.h"

#include "esp_bt_hub.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#if ESP_BT_HUB_CLASSIC_SUPPORTED

#include "esp_bt_hub_classic.h"
#include "unity.h"

#include "esp_bt_service.h"
#include "esp_bt_service_ops.h"
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#include "fake_bt_backend.h"

#define UT_TAG  "[esp_bt_service]"

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void print_step(const char *label, const char *step, int64_t since)
{
    printf("Footprint %-10s %-8s ms=%" PRId64 " internal=%" PRIu32 " spiram=%" PRIu32 "\n", label, step, now_ms() - since,
           (uint32_t)heap_caps_get_free_size(MALLOC_CAP_8BIT), (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* ── Group 6: real stack ─────────────────────────────────── */

/* These cases drive the real stack, so the fake backends installed by setUp() are dropped. */
static void use_real_stack(void)
{
    fake_bt_uninstall();
}

static esp_bt_service_t *create_on_stack(esp_bt_service_host_mode_t mode)
{
    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
    esp_bt_service_t *service = NULL;

    use_real_stack();
    cfg.host_mode = mode;
    TEST_ESP_OK(esp_bt_service_create(&cfg, &service));
#if CONFIG_BT_A2DP_ENABLE
    setup.audio.classic.roles |= ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK;
#endif  /* CONFIG_BT_A2DP_ENABLE */
#if CONFIG_BT_AVRCP_ENABLED
    setup.audio.classic.roles |= ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG;
#endif  /* CONFIG_BT_AVRCP_ENABLED */
#if CONFIG_BT_HFP_CLIENT_ENABLE
    setup.audio.classic.roles |= ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF;
#endif  /* CONFIG_BT_HFP_CLIENT_ENABLE */
    TEST_ESP_OK(esp_bt_service_apply_setup(service, &setup));
    return service;
}

static void expect_status(esp_bt_service_t *service, esp_service_state_t state, esp_bt_hub_state_t host_state,
                          uint32_t modules_up)
{
    esp_bt_service_status_t status;

    TEST_ESP_OK(esp_bt_service_get_status(service, &status));
    TEST_ASSERT_EQUAL(state, status.state);
    TEST_ASSERT_EQUAL(host_state, status.host_state);
    TEST_ASSERT_EQUAL(modules_up, status.modules_up);
}

TEST_CASE("stack: owned host is brought up and down on every start and stop", UT_TAG)
{
    for (int round = 0; round < 2; round++) {
        int64_t since = now_ms();
        print_step("audio", "before", since);
        esp_bt_service_t *service = create_on_stack(ESP_BT_SERVICE_HOST_OWNED);
        print_step("audio", "create", since);

        expect_status(service, ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
        since = now_ms();
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(service)));
        print_step("audio", "start", since);
        expect_status(service, ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);

        since = now_ms();
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(service)));
        print_step("audio", "stop", since);
        expect_status(service, ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
        since = now_ms();
        TEST_ESP_OK(esp_bt_service_destroy(service));
        print_step("audio", "destroy", since);
    }
}

TEST_CASE("stack: destroying a running service tears the stack down", UT_TAG)
{
    esp_bt_service_t *service = create_on_stack(ESP_BT_SERVICE_HOST_OWNED);

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ESP_OK(esp_bt_service_destroy(service));

    esp_bt_hub_state_t state = ESP_BT_HUB_STATE_RUNNING;
    TEST_ESP_OK(esp_bt_hub_state_get(&state));
    TEST_ASSERT_EQUAL(ESP_BT_HUB_STATE_STOPPED, state);
}

TEST_CASE("stack: external host is required running and left running", UT_TAG)
{
    esp_bt_service_t *service = create_on_stack(ESP_BT_SERVICE_HOST_EXTERNAL);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(service)));

    esp_bt_hub_config_t hub_cfg = ESP_BT_HUB_CONFIG_DEFAULT();
    TEST_ESP_OK(esp_bt_hub_init(&hub_cfg));
    TEST_ESP_OK(esp_bt_hub_start());

    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(service)));
    expect_status(service, ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(service)));
    expect_status(service, ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_RUNNING, 0);

    TEST_ESP_OK(esp_bt_service_destroy(service));
    TEST_ESP_OK(esp_bt_hub_stop());
    TEST_ESP_OK(esp_bt_hub_deinit());
}

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
TEST_CASE("stack: audio and PAN come up together and go down cleanly", UT_TAG)
{
    for (int round = 0; round < 2; round++) {
        int64_t since = now_ms();
        print_step("audio+PAN", "before", since);
        esp_bt_service_t *service = create_on_stack(ESP_BT_SERVICE_HOST_OWNED);
        esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();

        setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK;
        setup.pan.role = ESP_PAN_ROLE_NAP;
        setup.pan.netif.mode = ESP_BT_PAN_NETIF_NONE;
        TEST_ESP_OK(esp_bt_service_apply_setup(service, &setup));
        print_step("audio+PAN", "create", since);

        esp_bt_pan_state_t pan_state = ESP_BT_PAN_STATE_UNINITIALIZED;
        TEST_ESP_OK(esp_bt_service_pan_get_state(service, &pan_state));
        TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state);

        since = now_ms();
        TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(service)));
        print_step("audio+PAN", "start", since);
        expect_status(service, ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING,
                      ESP_BT_SERVICE_MODULE_AUDIO | ESP_BT_SERVICE_MODULE_PAN);
        TEST_ESP_OK(esp_bt_service_pan_get_state(service, &pan_state));
        TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_ROLE_READY, pan_state);

        since = now_ms();
        TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(service)));
        print_step("audio+PAN", "stop", since);
        expect_status(service, ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
        TEST_ESP_OK(esp_bt_service_pan_get_state(service, &pan_state));
        TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state);
        since = now_ms();
        TEST_ESP_OK(esp_bt_service_destroy(service));
        print_step("audio+PAN", "destroy", since);
    }
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#endif  /* ESP_BT_HUB_CLASSIC_SUPPORTED */
