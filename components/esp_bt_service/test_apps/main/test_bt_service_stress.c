/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_OK  every case of the group; stress repeats the paths of groups 3 and 5
 */

#include <inttypes.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_timer.h"

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG          "[esp_bt_service]"
#define UT_CYCLES       20
#define UT_EVENT_COUNT  200

/* ── Group 7: stress ─────────────────────────────────────── */

static void select_modules(void)
{
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    ut_setup()->pan.role = ESP_PAN_ROLE_NAP;
    ut_setup()->pan.netif.mode = ESP_BT_PAN_NETIF_NONE;
    ut_apply();
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
}

TEST_CASE("stress - 20 create, start, stop and destroy cycles: every cycle is clean", UT_TAG)
{
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    const char *expected = "hub_init,hub_start,audio_init,pan_init,client_open,scan_mode," UT_GAP_SUBSCRIBE
                           ",pan_deinit,audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit";
    const uint32_t running = ESP_BT_SERVICE_MODULE_AUDIO | ESP_BT_SERVICE_MODULE_PAN;
#else
    const char *expected = "hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE
                           ",audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit";
    const uint32_t running = ESP_BT_SERVICE_MODULE_AUDIO;
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

    for (int round = 0; round < UT_CYCLES; round++) {
        fake_bt_reset();
        ut_create(ESP_BT_SERVICE_HOST_OWNED);
        select_modules();

        ut_start();
        ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, running);
        ut_stop();
        ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
        ut_expect_calls(expected);
        ut_destroy();
    }
    TEST_ASSERT_EQUAL(0, fake_bt_state()->clients);
}

TEST_CASE("stress - 200 module events one after another: every one is delivered", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    select_modules();
    ut_start();
    ut_subscribe();

    int64_t started = esp_timer_get_time();
    for (int i = 0; i < UT_EVENT_COUNT; i++) {
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
        if (i % 2 == 1) {
            esp_bt_pan_event_data_t data = {.handle = (uint16_t)i};
            fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPENED, &data);
        } else
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
        {
            esp_bt_audio_event_classic_profile_st_t st = {
                .role = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK,
                .state = ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED,
                .reason = (uint32_t)i,
            };
            fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
        }
        ut_wait_events(i + 1);
    }
    int64_t round_trip_us = (esp_timer_get_time() - started) / UT_EVENT_COUNT;

    TEST_ASSERT_EQUAL(UT_EVENT_COUNT, ut_events()->count);
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    TEST_ASSERT_EQUAL(UT_EVENT_COUNT - 2, ut_events()->profile.reason);
    TEST_ASSERT_EQUAL(UT_EVENT_COUNT - 1, ut_events()->pan_link.handle);
#else
    TEST_ASSERT_EQUAL(UT_EVENT_COUNT - 1, ut_events()->profile.reason);
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
    printf("Event round trip: %" PRId64 " us over %d events\n", round_trip_us, UT_EVENT_COUNT);

    ut_stop();
    ut_destroy();
}
