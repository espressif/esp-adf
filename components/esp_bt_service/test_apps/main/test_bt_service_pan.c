/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_ARG    connect - malformed address, pan api - NULL arguments
 *   ESP_ERR_INVALID_STATE  pan api - PAN not started
 *   ESP_FAIL               start - PAN init fails, stop - PAN deinit fails
 *   ESP_OK                 every other case of the group
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT

#include "esp_bt_service_pan.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG  "[esp_bt_service]"

static void select_pan(esp_pan_role_mask_t role, esp_bt_pan_netif_mode_t netif_mode)
{
    ut_setup()->pan.role = role;
    ut_setup()->pan.netif.mode = netif_mode;
    ut_apply();
}

static void emit_pan(esp_bt_pan_event_t event, esp_err_t status)
{
    esp_bt_pan_event_data_t data = {0};

    data.status = status;
    fake_bt_pan_emit(event, &data);
}

/* ── Group 5: PAN module ─────────────────────────────────── */

TEST_CASE("setup - default macro: initializes PAN defaults", UT_TAG)
{
    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();

    TEST_ASSERT_EQUAL(0, setup.pan.role);
    TEST_ASSERT_EQUAL(ESP_BT_PAN_NETIF_AUTO, setup.pan.netif.mode);
    TEST_ASSERT_TRUE(setup.connectable);
    TEST_ASSERT_TRUE(setup.discoverable);
}

TEST_CASE("start/stop - PAN role selected: PAN starts after audio and stops before it", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NAP);

    ut_start();
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING,
                    ESP_BT_SERVICE_MODULE_AUDIO | ESP_BT_SERVICE_MODULE_PAN);
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_ROLE_READY, fake->pan_state);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_NAP, fake->pan_cfg->pan_cfg.role);
    TEST_ASSERT_EQUAL(ESP_BT_PAN_NETIF_NAP, fake->pan_cfg->netif.mode);
    TEST_ASSERT_EQUAL(ESP_PAN_SEC_AUTHENTICATE | ESP_PAN_SEC_ENCRYPT, fake->pan_cfg->pan_cfg.nap_sec);
    TEST_ASSERT_NOT_NULL(fake->pan_cfg->event_cb);
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
    TEST_ESP_OK(esp_bt_service_pan_get_state(ut_service(), &state));
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_ROLE_READY, state);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",pan_deinit,audio_deinit,"
                    UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    TEST_ESP_OK(esp_bt_service_pan_get_state(ut_service(), &state));
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, state);
    ut_destroy();
}

TEST_CASE("start/stop - PAN role only: runs without audio", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, false);
    select_pan(ESP_PAN_ROLE_PANU, ESP_BT_PAN_NETIF_NONE);

    ut_start();
    ut_expect_calls("hub_init,hub_start,pan_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_PAN);
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_EQUAL(0, fake->adv_calls);

    ut_stop();
    ut_expect_calls("hub_init,hub_start,pan_init,client_open,scan_mode," UT_GAP_SUBSCRIBE ",pan_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_destroy();
}

TEST_CASE("start - no PAN role: PAN is left out", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);

    ut_start();
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_ROLE_READY;
    TEST_ESP_OK(esp_bt_service_pan_get_state(ut_service(), &state));
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, state);
    TEST_ASSERT_NULL(fake_bt_state()->pan_cfg);
    ut_stop();
    ut_destroy();
}

TEST_CASE("restart - PAN cleared to LE-only audio: PAN stays down and no Classic scan vote", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);

    ut_start();
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL(1, fake->scan_mode_calls);
    ut_expect_calls_contain("pan_init");
    ut_stop();

    fake->call_count = 0;
    select_pan(0, ESP_BT_PAN_NETIF_AUTO);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();

    esp_bt_service_status_t status = {0};
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_MODULE_AUDIO, status.modules_up);
    TEST_ASSERT_EQUAL(1, fake->scan_mode_calls);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    TEST_ASSERT_GREATER_THAN(0, fake->adv_calls);

    for (int i = 0; i < fake->call_count; i++) {
        TEST_ASSERT_NULL(strstr(fake->calls[i], "pan_init"));
        TEST_ASSERT_NULL(strstr(fake->calls[i], "scan_mode"));
    }
    ut_stop();
    ut_destroy();
}

TEST_CASE("start - PAN init fails in FAULT: deinit runs at once and the start is rolled back", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    fake_bt_state()->pan_init_fails = 1;
    fake_bt_state()->pan_init_fault = true;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,pan_deinit,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_stop();
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,pan_deinit,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - PAN init fails without resources: no deinit", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    fake_bt_state()->pan_init_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("start - PAN FAULT rollback fails once: retried by the same teardown", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    fake_bt_state()->pan_init_fails = 1;
    fake_bt_state()->pan_init_fault = true;
    fake_bt_state()->pan_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_start(ESP_SERVICE_BASE(ut_service())));
    ut_expect_calls("hub_init,hub_start,audio_init,pan_init,pan_deinit,pan_deinit,audio_deinit,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("stop - PAN deinit fails: service kept alive for a retried stop", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    fake_bt_state()->pan_deinit_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    ut_expect_state(ESP_SERVICE_STATE_ERROR, ESP_BT_HUB_STATE_RUNNING,
                    ESP_BT_SERVICE_MODULE_AUDIO | ESP_BT_SERVICE_MODULE_PAN);

    ut_stop();
    ut_expect_calls_contain("pan_deinit,pan_deinit,audio_deinit," UT_GAP_UNSUBSCRIBE "client_close,hub_stop,hub_deinit");
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);
    ut_destroy();
}

TEST_CASE("event - PAN state: ready, stopped and fault are published", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    ut_subscribe();

    emit_pan(ESP_BT_PAN_EVENT_READY, ESP_OK);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_ROLE_READY, ut_events()->pan_state.state);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->pan_state.reason);

    emit_pan(ESP_BT_PAN_EVENT_FAULT, ESP_FAIL);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_FAULT, ut_events()->pan_state.state);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut_events()->pan_state.reason);

    emit_pan(ESP_BT_PAN_EVENT_STOPPED, ESP_OK);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, ut_events()->pan_state.state);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - PAN link: opened, closed and rejected carry address and roles", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    ut_subscribe();

    esp_bt_pan_event_data_t data = {
        .handle = 7,
        .local_role = ESP_PAN_ROLE_NAP,
        .peer_role = ESP_PAN_ROLE_PANU,
        .remote_bda = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
    };
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPENED, &data);
    ut_wait_events(1);
    TEST_ASSERT_TRUE(ut_events()->pan_link.opened);
    TEST_ASSERT_FALSE(ut_events()->pan_link.rejected);
    TEST_ASSERT_EQUAL(7, ut_events()->pan_link.handle);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_NAP, ut_events()->pan_link.local_role);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_PANU, ut_events()->pan_link.peer_role);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", ut_events()->pan_link.addr);

    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_CLOSED, &data);
    ut_wait_events(2);
    TEST_ASSERT_FALSE(ut_events()->pan_link.opened);
    TEST_ASSERT_FALSE(ut_events()->pan_link.rejected);
    TEST_ASSERT_EQUAL(7, ut_events()->pan_link.handle);

    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_REJECTED, &data);
    ut_wait_events(3);
    TEST_ASSERT_FALSE(ut_events()->pan_link.opened);
    TEST_ASSERT_TRUE(ut_events()->pan_link.rejected);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - PAN link: open failed and nonzero-status open report opened false", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_PANU, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    ut_subscribe();

    esp_bt_pan_event_data_t data = {
        .status = ESP_ERR_INVALID_STATE,
        .handle = 7,
        .local_role = ESP_PAN_ROLE_PANU,
        .peer_role = ESP_PAN_ROLE_NAP,
        .remote_bda = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
    };
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPEN_FAILED, &data);
    ut_wait_events(1);
    TEST_ASSERT_FALSE(ut_events()->pan_link.opened);
    TEST_ASSERT_FALSE(ut_events()->pan_link.rejected);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut_events()->pan_link.status);
    TEST_ASSERT_EQUAL(7, ut_events()->pan_link.handle);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_PANU, ut_events()->pan_link.local_role);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_NAP, ut_events()->pan_link.peer_role);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", ut_events()->pan_link.addr);

    data.status = ESP_FAIL;
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPENED, &data);
    ut_wait_events(2);
    TEST_ASSERT_FALSE(ut_events()->pan_link.opened);
    TEST_ASSERT_FALSE(ut_events()->pan_link.rejected);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut_events()->pan_link.status);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - congestion and dropped packets: published", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    ut_subscribe();

    esp_bt_pan_event_data_t data = {
        .handle = 5,
        .congested = true,
        .dropped_rx_packets = 42,
    };
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_CONGESTION, &data);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(5, ut_events()->pan_congestion.handle);
    TEST_ASSERT_TRUE(ut_events()->pan_congestion.congested);

    fake_bt_pan_emit(ESP_BT_PAN_EVENT_RX_DROPPED, &data);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(42, ut_events()->pan_rx_dropped.dropped_rx_packets);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - PAN stopped by a requested stop: not published", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();
    ut_subscribe();

    ut_stop();
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(0, ut_events()->count);
    ut_destroy();
}

TEST_CASE("connect - address string: parsed and passed on with the roles", UT_TAG)
{
    const esp_bd_addr_t expected = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_PANU, ESP_BT_PAN_NETIF_NONE);
    ut_start();

    TEST_ESP_OK(esp_bt_service_pan_connect(ut_service(), "AA:BB:CC:DD:EE:FF", ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL_MEMORY(expected, fake->last_bda, sizeof(expected));
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_PANU, fake->last_local_role);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_NAP, fake->last_peer_role);

    TEST_ESP_OK(esp_bt_service_pan_disconnect(ut_service(), 7));
    TEST_ASSERT_EQUAL(7, fake->last_handle);
    ut_expect_calls_contain("pan_connect,pan_disconnect");
    ut_stop();
    ut_destroy();
}

TEST_CASE("connect - malformed address: returns ESP_ERR_INVALID_ARG", UT_TAG)
{
    static const char *const bad[] = {
        "AA:BB:CC:DD:EE",
        "AA:BB:CC:DD:EE:FF:00",
        "GG:BB:CC:DD:EE:FF",
        "AA:BB:CC:DD:EE:FF ",
        "",
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_PANU, ESP_BT_PAN_NETIF_NONE);
    ut_start();

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                          esp_bt_service_pan_connect(ut_service(), bad[i], ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    }
    TEST_ESP_OK(esp_bt_service_pan_connect(ut_service(), "aa:bb:cc:dd:ee:ff", ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL(0xAA, fake->last_bda[0]);
    TEST_ASSERT_EQUAL(0xFF, fake->last_bda[5]);
    ut_stop();
    ut_destroy();
}

TEST_CASE("pan api - NULL arguments: return ESP_ERR_INVALID_ARG", UT_TAG)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_FAULT;
    esp_bt_pan_stats_t stats = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_connect(NULL, "AA:BB:CC:DD:EE:FF", ESP_PAN_ROLE_PANU,
                                                                      ESP_PAN_ROLE_NAP));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_pan_connect(ut_service(), NULL, ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_disconnect(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_get_state(NULL, &state));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_get_state(ut_service(), NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_get_stats(NULL, &stats));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_pan_get_stats(ut_service(), NULL));
    ut_expect_calls("");
    ut_destroy();
}

TEST_CASE("pan api - PAN not started: connect and disconnect return ESP_ERR_INVALID_STATE", UT_TAG)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_ROLE_READY;
    esp_bt_pan_stats_t stats = {.dropped_rx_packets = 1};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      esp_bt_service_pan_connect(ut_service(), "AA:BB:CC:DD:EE:FF", ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_pan_disconnect(ut_service(), 1));
    TEST_ESP_OK(esp_bt_service_pan_get_state(ut_service(), &state));
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_UNINITIALIZED, state);
    TEST_ESP_OK(esp_bt_service_pan_get_stats(ut_service(), &stats));
    TEST_ASSERT_EQUAL(0, stats.dropped_rx_packets);
    ut_expect_calls("");
    ut_destroy();
}

TEST_CASE("get_state and get_stats - reflect the PAN module", UT_TAG)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;
    esp_bt_pan_stats_t stats = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, 0, true, true);
    select_pan(ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_NONE);
    ut_start();

    fake_bt_state()->stats = (esp_bt_pan_stats_t) {.dropped_rx_packets = 3, .dropped_control_events = 4, .rejected_links = 5};
    TEST_ESP_OK(esp_bt_service_pan_get_stats(ut_service(), &stats));
    TEST_ASSERT_EQUAL(3, stats.dropped_rx_packets);
    TEST_ASSERT_EQUAL(4, stats.dropped_control_events);
    TEST_ASSERT_EQUAL(5, stats.rejected_links);

    fake_bt_state()->pan_state = ESP_BT_PAN_STATE_FAULT;
    TEST_ESP_OK(esp_bt_service_pan_get_state(ut_service(), &state));
    TEST_ASSERT_EQUAL(ESP_BT_PAN_STATE_FAULT, state);
    ut_stop();
    ut_destroy();
}

#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
