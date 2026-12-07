/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_ARG    discovery or visibility with a NULL service, discovery with a bad technology
 *                          mask or a too long timeout, stop with a bad mask, get_devices with a NULL
 *                          argument or zero capacity
 *   ESP_ERR_INVALID_STATE  discovery or visibility while stopped, the same technology twice, stop with
 *                          nothing running
 *   ESP_ERR_NOT_SUPPORTED  a technology the host cannot discover with
 *   ESP_FAIL               Classic inquiry start or stop fails, LE lease, scan start, scan stop or
 *                          release fails, or visibility update fails
 *   ESP_OK                 every other case of the group
 */

#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_timer.h"

#include "esp_bt_service.h"
#include "esp_bt_service_ops.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG                 "[esp_bt_service]"
#define ADDR_A                 "AA:BB:CC:DD:EE:FF"
#define ADDR_B                 "11:22:33:44:55:66"
#define ADDR_C                 "C0:FF:EE:00:00:01"
#define DISC_CONCURRENT_TASKS  2
#define DISC_TASK_STACK        (configMINIMAL_STACK_SIZE * 4)
#define DISC_SYNC_TIMEOUT_MS   4000
#define DISC_EVENT_QUEUE_LEN   24
#define DISC_STOP_MAX          4

/* ── Group 8: discovery and device table ──────────────────── */

static const uint8_t s_addr_a[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
static const uint8_t s_addr_b[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
static const uint8_t s_addr_c[6] = {0xC0, 0xFF, 0xEE, 0x00, 0x00, 0x01};

/* LE reports carry the address least significant byte first. */
static const uint8_t s_on_air_a[6] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA};
static const uint8_t s_on_air_b[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};

static void start_discovery(esp_bt_service_tech_t tech, uint32_t timeout_ms)
{
    esp_bt_service_discovery_params_t params = {
        .tech = tech,
        .timeout_ms = timeout_ms,
    };

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &params));
}

static void emit_classic(const uint8_t addr[6], const char *name, int8_t rssi, uint32_t cod)
{
    bt_service_inquiry_result_t result = {0};

    memcpy(result.addr, addr, 6);
    if (name != NULL) {
        strlcpy(result.name, name, sizeof(result.name));
    }
    if (rssi != INT8_MIN) {
        result.rssi = rssi;
        result.has_rssi = true;
    }
    if (cod != 0) {
        result.cod = cod;
        result.has_cod = true;
    }
    fake_bt_emit_classic_result(&result);
}

static void emit_le(const uint8_t addr_on_air[6], uint8_t addr_type, const char *complete_name, const char *short_name)
{
    uint8_t data[64] = {0};
    size_t len = 0;
    esp_bt_hub_le_adv_report_t report = {0};

    if (short_name != NULL) {
        size_t name_len = strlen(short_name);
        data[len++] = (uint8_t)(name_len + 1);
        data[len++] = 0x08;
        memcpy(&data[len], short_name, name_len);
        len += name_len;
    }
    if (complete_name != NULL) {
        size_t name_len = strlen(complete_name);
        data[len++] = (uint8_t)(name_len + 1);
        data[len++] = 0x09;
        memcpy(&data[len], complete_name, name_len);
        len += name_len;
    }
    memcpy(report.addr, addr_on_air, 6);
    report.addr_type = addr_type;
    report.rssi = -72;
    report.data = data;
    report.data_len = len;
    fake_bt_emit_le_report(&report);
}

static esp_bt_service_tech_t discovering(void)
{
    esp_bt_service_status_t status;

    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    return status.discovering;
}

static void expect_discovering(esp_bt_service_tech_t expected)
{
    for (int waited = 0; waited < 200 && discovering() != expected; waited++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(expected, discovering());
}

/* The whole table is too large for the stack of the test task. */
static esp_bt_service_device_info_t s_devices[ESP_BT_SERVICE_MAX_DEVICES];

static uint16_t get_devices(void)
{
    uint16_t count = 0;

    TEST_ESP_OK(esp_bt_service_get_devices(ut_service(), s_devices, ESP_BT_SERVICE_MAX_DEVICES, &count));
    return count;
}

static int device_index(uint16_t count, const char *addr)
{
    for (uint16_t i = 0; i < count; i++) {
        if (strcmp(s_devices[i].addr, addr) == 0) {
            return i;
        }
    }
    return -1;
}

static void emit_named(const char *addr, const char *name)
{
    uint8_t bytes[6] = {0};

    TEST_ASSERT_TRUE(bt_service_addr_from_str(addr, bytes));
    emit_classic(bytes, name, INT8_MIN, 0);
}

static void connect_profile(const char *addr, uint32_t role, esp_bt_audio_classic_profile_state_t state, uint32_t reason)
{
    esp_bt_audio_event_classic_profile_st_t st = {
        .role = role,
        .state = state,
        .reason = reason,
    };

    TEST_ASSERT_TRUE(bt_service_addr_from_str(addr, st.addr));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
}

TEST_CASE("discovery - Classic inquiry: a device is reported once per run and again when its name arrives", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    ut_expect_calls_contain("inquiry_start");
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL(8, fake->inquiry_len);
    expect_discovering(ESP_BT_SERVICE_TECH_CLASSIC);

    emit_classic(s_addr_a, "Phone", -50, 0x200404);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("Phone", ut_events()->found.name);
    TEST_ASSERT_EQUAL(-50, ut_events()->found.rssi);
    TEST_ASSERT_EQUAL(0x200404, ut_events()->found.cod);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->found.tech);

    /* A later report only refreshes the entry. */
    emit_classic(s_addr_a, "Phone Pro", -45, 0x200404);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, ut_events()->count);

    /* A device without a name is kept in the table but not announced. */
    emit_classic(s_addr_b, NULL, INT8_MIN, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, ut_events()->count);

    /* The name of a device often arrives in a later result. */
    emit_classic(s_addr_b, "Car Kit", INT8_MIN, 0);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL_STRING(ADDR_B, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("Car Kit", ut_events()->found.name);

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(2, count);
    int a = device_index(count, ADDR_A);
    int b = device_index(count, ADDR_B);
    TEST_ASSERT_GREATER_OR_EQUAL(0, a);
    TEST_ASSERT_GREATER_OR_EQUAL(0, b);
    TEST_ASSERT_EQUAL_STRING("Phone Pro", s_devices[a].name);
    TEST_ASSERT_EQUAL(-45, s_devices[a].rssi);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, s_devices[a].tech);
    TEST_ASSERT_FALSE(s_devices[a].connected);
    TEST_ASSERT_EQUAL_STRING("Car Kit", s_devices[b].name);
    TEST_ASSERT_EQUAL(INT8_MIN, s_devices[b].rssi);

    fake_bt_emit_classic_done();
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    ut_expect_calls_contain("inquiry_start,inquiry_stop");
    TEST_ASSERT_EQUAL(0, fake->leases);

    /* The next run announces the known devices again. */
    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    emit_classic(s_addr_a, NULL, INT8_MIN, 0);
    ut_wait_events(4);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("Phone Pro", ut_events()->found.name);

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - LE scan: the name comes from the advertisement and the address is reversed", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_LE, 200);
    ut_expect_calls_contain("le_acquire,le_scan_start");
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_TRUE(fake->le_scan_active);
    TEST_ASSERT_EQUAL(200, fake->scan_duration_ms);

    emit_le(s_on_air_a, 1, "Beacon Full", "Beacon");
    ut_wait_events(1);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("Beacon Full", ut_events()->found.name);
    TEST_ASSERT_EQUAL(1, ut_events()->found.addr_type);
    TEST_ASSERT_EQUAL(-72, ut_events()->found.rssi);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->found.tech);

    /* A device without a name is kept in the table but not announced. */
    emit_le(s_on_air_b, 0, NULL, NULL);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(1, ut_events()->count);

    /* A short name counts as the name of a device that sent no complete one. */
    emit_le(s_on_air_b, 0, NULL, "Beacon");
    ut_wait_events(2);
    TEST_ASSERT_EQUAL_STRING(ADDR_B, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("Beacon", ut_events()->found.name);

    /* The scan ends on its own when the time limit passes. */
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->le_scan_active);
    ut_expect_calls_contain("le_acquire,le_scan_start,le_scan_stop,le_release");
    TEST_ASSERT_EQUAL(0, fake->leases);

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_EQUAL(1, s_devices[device_index(count, ADDR_A)].addr_type);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, s_devices[0].tech);

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - idle service: reports of inquiries and scans on the host are ignored", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();

    emit_classic(s_addr_a, "Phone", -50, 0x200404);
    emit_le(s_on_air_a, 0, "Beacon", NULL);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(0, ut_events()->count);
    TEST_ASSERT_EQUAL(0, get_devices());

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - stop on request: the lease is released and the end is reported once", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));
    /* The inquiry length is rounded up to units of 1.28 s. */
    TEST_ASSERT_EQUAL(8, fake->inquiry_len);
    TEST_ASSERT_EQUAL(10000, fake->scan_duration_ms);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_FALSE(fake->le_scan_active);
    TEST_ASSERT_TRUE(fake->inquiry_active);
    ut_expect_calls_contain("le_acquire,le_scan_start,le_scan_stop,le_release");

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_EQUAL(0, fake->leases);

    /* The real host also reports the end of an inquiry that was cancelled. */
    fake_bt_emit_classic_done();
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(2, ut_events()->count);

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - parameters: NULL searches both technologies, a bad mask or a long timeout is rejected", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));
    expect_discovering(ESP_BT_SERVICE_TECH_ALL);
    ut_expect_calls_contain("inquiry_start");
    ut_expect_calls_contain("le_acquire,le_scan_start");
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_start_discovery(ut_service(), NULL));

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_ALL));
    ut_wait_events(2);
    expect_discovering(0);

    esp_bt_service_discovery_params_t bad = ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT();
    bad.tech = (esp_bt_service_tech_t)0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_start_discovery(ut_service(), &bad));
    bad.tech = (esp_bt_service_tech_t)4;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_start_discovery(ut_service(), &bad));
    bad.tech = ESP_BT_SERVICE_TECH_ALL;
    bad.timeout_ms = ESP_BT_SERVICE_DISCOVERY_MAX_MS + 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_start_discovery(ut_service(), &bad));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_start_discovery(NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_stop_discovery(NULL, ESP_BT_SERVICE_TECH_ALL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_stop_discovery(ut_service(), (esp_bt_service_tech_t)0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_stop_discovery(ut_service(), (esp_bt_service_tech_t)5));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_ALL));
    TEST_ASSERT_EQUAL(0, fake->leases);

    bad.timeout_ms = ESP_BT_SERVICE_DISCOVERY_MAX_MS;
    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &bad));
    TEST_ASSERT_EQUAL(48, fake->inquiry_len);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_DISCOVERY_MAX_MS, fake->scan_duration_ms);

    ut_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_start_discovery(ut_service(), NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_ALL));
    TEST_ASSERT_EQUAL(0, fake->leases);
    ut_destroy();
}

TEST_CASE("discovery - a start fails: what the call started is rolled back and no lease stays", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    fake_bt_t *fake = fake_bt_state();

    /* The Classic inquiry is up when the LE lease fails: it is stopped again. */
    fake->le_acquire_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_start_discovery(ut_service(), NULL));
    expect_discovering(0);
    TEST_ASSERT_EQUAL(0, fake->leases);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    ut_expect_calls_contain("inquiry_start,le_acquire,inquiry_stop");

    start_discovery(ESP_BT_SERVICE_TECH_LE, 0);
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    expect_discovering(0);

    /* A lease that stays held after the rollback is released by the next start. */
    fake->le_start_fails = 1;
    fake->le_release_fails = 2;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_start_discovery(ut_service(), NULL));
    expect_discovering(0);
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ASSERT_NOT_NULL(ut_service()->le_scan);
    TEST_ASSERT_NULL(ut_service()->classic_discovery);

    start_discovery(ESP_BT_SERVICE_TECH_LE, 0);
    expect_discovering(ESP_BT_SERVICE_TECH_LE);
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ASSERT_TRUE(fake->le_scan_active);
    ut_expect_calls_contain("le_release,le_acquire,le_scan_start");

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    expect_discovering(0);

    /* A failed LE scan stop is returned to the caller; the released lease ends the discovery. */
    fake->le_scan_stop_fails = 1;
    start_discovery(ESP_BT_SERVICE_TECH_LE, 0);
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    expect_discovering(0);
    TEST_ASSERT_EQUAL(0, fake->leases);
    ut_expect_calls_contain("le_scan_stop,le_release");

    fake->inquiry_start_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_start_discovery(ut_service(), NULL));
    expect_discovering(0);
    TEST_ASSERT_EQUAL(0, fake->leases);

    fake->le_supported = false;
    esp_bt_service_discovery_params_t le = {
        .tech = ESP_BT_SERVICE_TECH_LE,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_bt_service_start_discovery(ut_service(), &le));
    fake->classic_supported = false;
    esp_bt_service_discovery_params_t classic = {
        .tech = ESP_BT_SERVICE_TECH_CLASSIC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_bt_service_start_discovery(ut_service(), &classic));

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - Classic inquiry stop fails: the end carries the error and the next call releases the lease",
          UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    fake->inquiry_stop_fails = 1;
    fake_bt_emit_classic_done();
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ASSERT_NOT_NULL(ut_service()->classic_discovery);

    /* The next inquiry first releases the lease that is still held. */
    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    ut_expect_calls_contain("inquiry_stop,inquiry_start");
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ASSERT_TRUE(fake->inquiry_active);

    fake->inquiry_stop_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_service_stop(ESP_SERVICE_BASE(ut_service())));
    TEST_ASSERT_EQUAL(1, fake->leases);
    TEST_ASSERT_TRUE(fake->classic_gap_subscribed);

    /* The service stop is retried and releases the lease before the hub client closes. */
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake->leases);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_FALSE(fake->classic_gap_subscribed);
    TEST_ASSERT_FALSE(fake->le_gap_subscribed);
    ut_destroy();
}

TEST_CASE("discovery - both technologies at once: each one ends on its own", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    start_discovery(ESP_BT_SERVICE_TECH_ALL, 0);
    expect_discovering(ESP_BT_SERVICE_TECH_ALL);

    emit_classic(s_addr_a, "Phone", -50, 0x200404);
    emit_le(s_on_air_a, 0, "Beacon", NULL);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->found.tech);
    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_ALL, s_devices[0].tech);
    TEST_ASSERT_EQUAL_STRING("Beacon", s_devices[0].name);

    fake_bt_emit_classic_done();
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    expect_discovering(ESP_BT_SERVICE_TECH_LE);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_TRUE(fake->le_scan_active);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->stopped.tech);
    expect_discovering(0);
    TEST_ASSERT_EQUAL(0, fake->leases);

    ut_stop();
    ut_destroy();
}

TEST_CASE("visibility - changed at runtime: the Classic vote and the LE advertising follow and stay for the next start",
          UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    fake_bt_t *fake = fake_bt_state();

    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_TRUE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);

    TEST_ESP_OK(esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_FALSE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_FALSE(fake->adv_enabled);
    esp_bt_service_status_t status;
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_FALSE(status.connectable);
    TEST_ASSERT_FALSE(status.discoverable);

    TEST_ESP_OK(esp_bt_service_set_visibility(ut_service(), true, false));
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    TEST_ASSERT_EQUAL(3, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(3, fake->adv_calls);

    ut_stop();
    ut_start();
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_EQUAL(4, fake->scan_mode_calls);

    ut_stop();
    ut_destroy();
}

TEST_CASE("visibility - LE only: the Classic vote is skipped; a NULL or stopped service is rejected", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    fake_bt_t *fake = fake_bt_state();

    TEST_ASSERT_EQUAL(0, fake->scan_mode_calls);
    TEST_ESP_OK(esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_EQUAL(0, fake->scan_mode_calls);
    TEST_ASSERT_FALSE(fake->adv_enabled);
    TEST_ASSERT_EQUAL(2, fake->adv_calls);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_set_visibility(NULL, true, true));
    ut_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_set_visibility(ut_service(), true, true));
    ut_destroy();
}

TEST_CASE("visibility - failed update rolls back host and retains prior setup", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    fake_bt_t *fake = fake_bt_state();

    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_TRUE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    TEST_ASSERT_EQUAL(1, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(1, fake->adv_calls);

    /* 1) Forward host scan_mode failure: LE advertising is not called, prior visibility stays. */
    fake->scan_mode_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_EQUAL(2, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(1, fake->adv_calls);
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_TRUE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    esp_bt_service_status_t status;
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_TRUE(status.connectable);
    TEST_ASSERT_TRUE(status.discoverable);

    /* 2) Forward host scan_mode succeeds, LE advertising fails: host scan_mode rolls back to (true, true). */
    fake->adv_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_EQUAL(4, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(3, fake->adv_calls);
    TEST_ASSERT_TRUE(fake->connectable);
    TEST_ASSERT_TRUE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    ut_expect_calls_contain("scan_mode,le_adv,le_adv,scan_mode");
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_TRUE(status.connectable);
    TEST_ASSERT_TRUE(status.discoverable);

    /* 3) LE forward fails and host rollback fails: returns original ESP_FAIL, setup retains (true, true). */
    fake->adv_fails = 1;
    fake->scan_mode_fail_after = 1;
    fake->scan_mode_fails = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_EQUAL(6, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(5, fake->adv_calls);
    TEST_ASSERT_FALSE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_TRUE(status.connectable);
    TEST_ASSERT_TRUE(status.discoverable);

    ut_stop();
    ut_destroy();
}

TEST_CASE("peer events - a profile link publishes PEER_CONNECTED once and PEER_DISCONNECTED once", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, 0, true, true);
    ut_start();
    ut_subscribe();

    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->peer.tech);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ut_events()->peer.roles);

    /* The peer is already connected: its second profile does not report it again. */
    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(3);

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_TRUE(s_devices[0].connected);

    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED, 13);
    ut_wait_events(4);
    /* HFP is gone but A2DP is still up, so the peer stays connected and no event follows. */
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(4, ut_events()->count);
    count = get_devices();
    TEST_ASSERT_TRUE(s_devices[0].connected);

    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED, 13);
    ut_wait_events(6);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ut_events()->peer.roles);
    TEST_ASSERT_EQUAL(13, ut_events()->peer.reason);
    count = get_devices();
    TEST_ASSERT_FALSE(s_devices[0].connected);

    /* A restarted service starts with an empty table. */
    ut_stop();
    ut_start();
    esp_bt_service_status_t status;
    TEST_ESP_OK(esp_bt_service_get_status(ut_service(), &status));
    TEST_ASSERT_EQUAL(0, status.devices);

    ut_stop();
    ut_destroy();
}

TEST_CASE("peer events - an LE peer is connected from the ACL event and gone after the disconnect", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_audio_event_le_peer_st_t st = {
        .state = ESP_BT_AUDIO_LE_PEER_STATE_ACL_CONNECTED,
        .addr = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA},
        .conn_handle = 3,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG, &st);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->peer.tech);
    TEST_ASSERT_EQUAL(0, ut_events()->peer.roles);

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_TRUE(s_devices[0].connected);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, s_devices[0].tech);

    st.state = ESP_BT_AUDIO_LE_PEER_STATE_DISCONNECTED;
    st.reason = 5;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG, &st);
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(5, ut_events()->peer.reason);
    count = get_devices();
    TEST_ASSERT_FALSE(s_devices[0].connected);

    ut_stop();
    ut_destroy();
}

/**
 * @brief  Counters for PEER_CONNECTED and PEER_DISCONNECTED events
 */
typedef struct {
    _Atomic int  connected_count;     /*!< Total PEER_CONNECTED events observed */
    _Atomic int  disconnected_count;  /*!< Total PEER_DISCONNECTED events observed */
} ut_dual_peer_ctx_t;

static void dual_peer_cb(const adf_event_t *event, void *ctx)
{
    ut_dual_peer_ctx_t *peer_ctx = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_PEER_CONNECTED) {
        atomic_fetch_add(&peer_ctx->connected_count, 1);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED) {
        atomic_fetch_add(&peer_ctx->disconnected_count, 1);
    }
}

static void emit_le_peer(const uint8_t addr_on_air[6], esp_bt_audio_le_peer_state_t state, int32_t reason)
{
    esp_bt_audio_event_le_peer_st_t st = {
        .state = state,
        .conn_handle = 3,
        .reason = reason,
    };

    memcpy(st.addr, addr_on_air, sizeof(st.addr));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG, &st);
}

TEST_CASE("peer events - dual-mode same address stays connected until both Classic and LE disconnect", UT_TAG)
{
    ut_dual_peer_ctx_t peer_ctx = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_subscribe();

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_PEER_CONNECTED;
    info.handler = dual_peer_cb;
    info.handler_ctx = &peer_ctx;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    info.event_id = ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));

    /* Order 1: Classic connected -> LE connected -> LE disconnected -> Classic disconnected. */
    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&peer_ctx.disconnected_count));
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->peer.tech);

    emit_le_peer(s_on_air_a, ESP_BT_AUDIO_LE_PEER_STATE_ACL_CONNECTED, 0);
    ut_wait_events(3);
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(3, ut_events()->count);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&peer_ctx.disconnected_count));

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_TRUE(s_devices[0].connected);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_ALL, s_devices[0].tech);

    emit_le_peer(s_on_air_a, ESP_BT_AUDIO_LE_PEER_STATE_DISCONNECTED, 5);
    ut_wait_events(4);
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(4, ut_events()->count);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&peer_ctx.disconnected_count));

    count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_TRUE(s_devices[0].connected);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_ALL, s_devices[0].tech);

    connect_profile(ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED, 13);
    ut_wait_events(6);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.disconnected_count));
    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->peer.tech);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ut_events()->peer.roles);
    TEST_ASSERT_EQUAL(13, ut_events()->peer.reason);

    count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_FALSE(s_devices[0].connected);

    /* Order 2: LE connected -> Classic connected -> Classic disconnected -> LE disconnected. */
    emit_le_peer(s_on_air_b, ESP_BT_AUDIO_LE_PEER_STATE_ACL_CONNECTED, 0);
    ut_wait_events(8);
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.disconnected_count));
    TEST_ASSERT_EQUAL_STRING(ADDR_B, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->peer.tech);

    connect_profile(ADDR_B, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(9);
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(9, ut_events()->count);
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.disconnected_count));

    count = get_devices();
    TEST_ASSERT_EQUAL(2, count);
    int b = device_index(count, ADDR_B);
    TEST_ASSERT_GREATER_OR_EQUAL(0, b);
    TEST_ASSERT_TRUE(s_devices[b].connected);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_ALL, s_devices[b].tech);

    connect_profile(ADDR_B, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED, 13);
    ut_wait_events(10);
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(10, ut_events()->count);
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&peer_ctx.disconnected_count));

    count = get_devices();
    b = device_index(count, ADDR_B);
    TEST_ASSERT_GREATER_OR_EQUAL(0, b);
    TEST_ASSERT_TRUE(s_devices[b].connected);

    emit_le_peer(s_on_air_b, ESP_BT_AUDIO_LE_PEER_STATE_DISCONNECTED, 5);
    ut_wait_events(12);
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&peer_ctx.connected_count));
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&peer_ctx.disconnected_count));
    TEST_ASSERT_EQUAL_STRING(ADDR_B, ut_events()->peer.addr);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->peer.tech);
    TEST_ASSERT_EQUAL(0, ut_events()->peer.roles);
    TEST_ASSERT_EQUAL(5, ut_events()->peer.reason);

    count = get_devices();
    b = device_index(count, ADDR_B);
    TEST_ASSERT_GREATER_OR_EQUAL(0, b);
    TEST_ASSERT_FALSE(s_devices[b].connected);

    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_PEER_CONNECTED));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED));
    ut_stop();
    ut_destroy();
}

/* Fills the table with `count` Classic devices named Dev-00, Dev-01, ... at 02:00:00:00:00:xx. */
static void emit_named_devices(size_t count, char names[][ESP_BT_SERVICE_ADDR_LEN])
{
    for (size_t i = 0; i < count; i++) {
        uint8_t addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, (uint8_t)i};
        char name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];

        snprintf(name, sizeof(name), "Dev-%02d", (int)i);
        bt_service_addr_to_str(names[i], addr, false);
        emit_classic(addr, name, INT8_MIN, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

TEST_CASE("device table - a full table drops the oldest device without a name first and keeps a connected peer", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    char names[ESP_BT_SERVICE_MAX_DEVICES][ESP_BT_SERVICE_ADDR_LEN];
    emit_named_devices(ESP_BT_SERVICE_MAX_DEVICES, names);
    ut_wait_events(ESP_BT_SERVICE_MAX_DEVICES);

    /* Every entry is named and idle: the oldest one makes room for the new device. */
    emit_classic(s_addr_c, NULL, INT8_MIN, 0);
    vTaskDelay(pdMS_TO_TICKS(50));
    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_MAX_DEVICES, count);
    TEST_ASSERT_EQUAL(-1, device_index(count, names[0]));
    TEST_ASSERT_EQUAL_STRING("", s_devices[device_index(count, ADDR_C)].name);

    connect_profile(names[1], ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(ESP_BT_SERVICE_MAX_DEVICES + 2);

    /* A device without a name is dropped before an older one with a name. */
    static const uint8_t s_extra[2][6] = {
        {0x03, 0x00, 0x00, 0x00, 0x00, 0x01},
        {0x03, 0x00, 0x00, 0x00, 0x00, 0x02},
    };
    char extra[2][ESP_BT_SERVICE_ADDR_LEN];
    for (size_t i = 0; i < 2; i++) {
        bt_service_addr_to_str(extra[i], s_extra[i], false);
        emit_classic(s_extra[i], NULL, INT8_MIN, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    count = get_devices();
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_MAX_DEVICES, count);
    int kept = device_index(count, names[1]);
    TEST_ASSERT_GREATER_OR_EQUAL(0, kept);
    TEST_ASSERT_TRUE(s_devices[kept].connected);
    TEST_ASSERT_GREATER_OR_EQUAL(0, device_index(count, names[2]));
    TEST_ASSERT_EQUAL(-1, device_index(count, ADDR_C));
    TEST_ASSERT_EQUAL(-1, device_index(count, extra[0]));
    TEST_ASSERT_GREATER_OR_EQUAL(0, device_index(count, extra[1]));
    /* The most recently seen device comes first. */
    TEST_ASSERT_EQUAL_STRING(extra[1], s_devices[0].addr);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_get_devices(ut_service(), s_devices, ESP_BT_SERVICE_MAX_DEVICES, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_get_devices(ut_service(), NULL, 1, &count));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_get_devices(ut_service(), s_devices, 0, &count));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_get_devices(NULL, s_devices, 1, &count));
    TEST_ESP_OK(esp_bt_service_get_devices(ut_service(), s_devices, 2, &count));
    TEST_ASSERT_EQUAL(2, count);
    TEST_ASSERT_EQUAL_STRING(extra[1], s_devices[0].addr);
    TEST_ASSERT_EQUAL_STRING(names[1], s_devices[1].addr);

    /* The next run announces the known devices again. */
    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    expect_discovering(0);
    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    emit_named(names[5], "Dev-05");
    ut_wait_events(ESP_BT_SERVICE_MAX_DEVICES + 4);
    TEST_ASSERT_EQUAL_STRING("Dev-05", ut_events()->found.name);

    ut_stop();
    ut_destroy();
}

TEST_CASE("device table - a connected peer is never dropped, even when it is the oldest entry", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 0);
    char names[ESP_BT_SERVICE_MAX_DEVICES - 1][ESP_BT_SERVICE_ADDR_LEN];
    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES - 1; i++) {
        uint8_t addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, (uint8_t)i};
        bt_service_addr_to_str(names[i], addr, false);
        emit_classic(addr, NULL, INT8_MIN, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    /* Only this one is announced: it is the only device with a name. */
    emit_named("04:00:00:00:00:01", "Car Kit");
    ut_wait_events(1);
    connect_profile("04:00:00:00:00:01", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, 0);
    ut_wait_events(3);

    /* Seen again, the other devices become younger than the connected peer. */
    for (size_t i = 0; i < ESP_BT_SERVICE_MAX_DEVICES - 1; i++) {
        uint8_t addr[6] = {0x02, 0x00, 0x00, 0x00, 0x00, (uint8_t)i};
        emit_classic(addr, NULL, INT8_MIN, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    for (size_t i = 0; i < 3; i++) {
        uint8_t addr[6] = {0x05, 0x00, 0x00, 0x00, 0x00, (uint8_t)(i + 1)};
        emit_classic(addr, NULL, INT8_MIN, 0);
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_MAX_DEVICES, count);
    int kept = device_index(count, "04:00:00:00:00:01");
    TEST_ASSERT_GREATER_OR_EQUAL(0, kept);
    TEST_ASSERT_TRUE(s_devices[kept].connected);
    TEST_ASSERT_EQUAL_STRING("Car Kit", s_devices[kept].name);
    /* The three devices seen longest ago made room. */
    TEST_ASSERT_EQUAL(-1, device_index(count, names[0]));
    TEST_ASSERT_EQUAL(-1, device_index(count, names[1]));
    TEST_ASSERT_EQUAL(-1, device_index(count, names[2]));
    TEST_ASSERT_GREATER_OR_EQUAL(0, device_index(count, names[3]));

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - teardown races with short LE timer: stop and destroy stay clean across cycles", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_destroy();

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_stop();
    ut_destroy();

    for (int cycle = 0; cycle < 20; cycle++) {
        uint32_t timeout_ms = (uint32_t)((cycle % 3) + 1);

        ut_create(ESP_BT_SERVICE_HOST_OWNED);
        ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
        ut_start();
        start_discovery(ESP_BT_SERVICE_TECH_LE, timeout_ms);
        ut_stop();
        TEST_ASSERT_EQUAL(0, fake_bt_state()->leases);
        TEST_ASSERT_FALSE(fake_bt_state()->le_scan_active);
        TEST_ASSERT_EQUAL(0, fake_bt_state()->clients);
        ut_destroy();
    }
}

TEST_CASE("discovery - early Classic completion disarms timer so next run does not end early", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 1280);
    TEST_ASSERT_TRUE(esp_timer_is_active(ut_service()->classic_timer));

    fake_bt_emit_classic_done();
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(esp_timer_is_active(ut_service()->classic_timer));

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 2560);
    vTaskDelay(pdMS_TO_TICKS(1450));
    TEST_ASSERT_TRUE(bt_service_discovering(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_EQUAL(1, ut_events()->count);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    ut_wait_events(2);
    expect_discovering(0);
    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - pre-armed timer returns ESP_ERR_INVALID_STATE and rolls back cleanly", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    fake_bt_t *fake = fake_bt_state();

    esp_bt_service_discovery_params_t classic = {
        .tech = ESP_BT_SERVICE_TECH_CLASSIC,
        .timeout_ms = 1280,
    };
    TEST_ESP_OK(esp_timer_start_once(ut_service()->classic_timer, 5000000));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_start_discovery(ut_service(), &classic));
    TEST_ASSERT_EQUAL(0, discovering());
    TEST_ASSERT_NULL(ut_service()->classic_discovery);
    TEST_ASSERT_NULL(ut_service()->le_scan);
    TEST_ASSERT_EQUAL(0, fake->leases);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    if (esp_timer_is_active(ut_service()->classic_timer)) {
        TEST_ESP_OK(esp_timer_stop(ut_service()->classic_timer));
    }

    esp_bt_service_discovery_params_t le = {
        .tech = ESP_BT_SERVICE_TECH_LE,
        .timeout_ms = 1000,
    };
    TEST_ESP_OK(esp_timer_start_once(ut_service()->le_timer, 5000000));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_start_discovery(ut_service(), &le));
    TEST_ASSERT_EQUAL(0, discovering());
    TEST_ASSERT_NULL(ut_service()->classic_discovery);
    TEST_ASSERT_NULL(ut_service()->le_scan);
    TEST_ASSERT_EQUAL(0, fake->leases);
    TEST_ASSERT_FALSE(fake->le_scan_active);
    if (esp_timer_is_active(ut_service()->le_timer)) {
        TEST_ESP_OK(esp_timer_stop(ut_service()->le_timer));
    }

    ut_stop();
    ut_destroy();
}

/**
 * @brief  Context for testing stale DONE signals across consecutive discovery runs
 */
typedef struct {
    SemaphoreHandle_t  entered;        /*!< Signaled when the event task pauses in the subscriber */
    SemaphoreHandle_t  release;        /*!< Waited on before the subscriber returns */
    _Atomic int        stopped_count;  /*!< Total DISCOVERY_STOPPED events observed */
    bool               restarted;      /*!< True once run 2 has been started from DISCOVERY_STOPPED */
    esp_err_t          restart_ret;    /*!< Return value from starting run 2 */
} ut_stale_done_ctx_t;

static void stale_done_cb(const adf_event_t *event, void *ctx)
{
    ut_stale_done_ctx_t *state = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD) {
        xSemaphoreGive(state->entered);
        xSemaphoreTake(state->release, portMAX_DELAY);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED) {
        atomic_fetch_add(&state->stopped_count, 1);
        if (!state->restarted) {
            esp_bt_service_discovery_params_t params = {
                .tech = ESP_BT_SERVICE_TECH_CLASSIC,
                .timeout_ms = 5000,
            };
            state->restarted = true;
            state->restart_ret = esp_bt_service_start_discovery(ut_service(), &params);
        }
    }
}

TEST_CASE("discovery - stale DONE signal from an earlier run does not terminate a new run", UT_TAG)
{
    ut_stale_done_ctx_t ctx = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    ctx.entered = xSemaphoreCreateBinary();
    ctx.release = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(ctx.entered);
    TEST_ASSERT_NOT_NULL(ctx.release);

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = stale_done_cb;
    info.handler_ctx = &ctx;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    info.event_id = ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(ctx.entered, pdMS_TO_TICKS(4000)) != pdTRUE) {
        xSemaphoreGive(ctx.release);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(ctx.entered);
        vSemaphoreDelete(ctx.release);
        TEST_FAIL_MESSAGE("Timed out waiting for subscriber callback");
    }

    fake_bt_emit_classic_done();
    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    xSemaphoreGive(ctx.release);

    TEST_ESP_OK(bt_service_event_flush(ut_service(), 4000));
    TEST_ASSERT_TRUE(ctx.restarted);
    TEST_ESP_OK(ctx.restart_ret);
    TEST_ASSERT_EQUAL(1, atomic_load(&ctx.stopped_count));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake_bt_state()->inquiry_active);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), 4000));
    TEST_ASSERT_EQUAL(2, atomic_load(&ctx.stopped_count));
    expect_discovering(0);

    start_discovery(ESP_BT_SERVICE_TECH_LE, 5000);
    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), 4000));
    TEST_ASSERT_EQUAL(3, atomic_load(&ctx.stopped_count));
    uint32_t stale_le_gen = atomic_load(&ut_service()->le_disc_gen);

    start_discovery(ESP_BT_SERVICE_TECH_LE, 5000);
    TEST_ASSERT_TRUE(bt_service_post(ut_service(), BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_LE_DONE, &stale_le_gen,
                                     sizeof(stale_le_gen)));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), 4000));
    TEST_ASSERT_EQUAL(3, atomic_load(&ctx.stopped_count));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, discovering());
    TEST_ASSERT_TRUE(fake_bt_state()->le_scan_active);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), 4000));
    TEST_ASSERT_EQUAL(4, atomic_load(&ctx.stopped_count));
    expect_discovering(0);

    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED));
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(ctx.entered);
    vSemaphoreDelete(ctx.release);
}

/**
 * @brief  Barrier for concurrent start_discovery tasks
 */
typedef struct {
    SemaphoreHandle_t                  arrive;   /*!< Tasks arrived */
    SemaphoreHandle_t                  go;       /*!< Release barrier */
    SemaphoreHandle_t                  done;     /*!< Tasks finished */
    esp_bt_service_t                  *service;  /*!< Service handle */
    esp_bt_service_discovery_params_t  params;   /*!< Discovery params */
} ut_disc_barrier_t;

/**
 * @brief  Per-task outcome of concurrent start_discovery
 */
typedef struct {
    ut_disc_barrier_t  *barrier;  /*!< Sync barrier */
    esp_err_t           ret;      /*!< Call result */
} ut_disc_task_ctx_t;

static void disc_concurrent_start_task(void *arg)
{
    ut_disc_task_ctx_t *ctx = (ut_disc_task_ctx_t *)arg;
    ut_disc_barrier_t *barrier = ctx->barrier;

    xSemaphoreGive(barrier->arrive);
    if (xSemaphoreTake(barrier->go, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) == pdTRUE) {
        ctx->ret = esp_bt_service_start_discovery(barrier->service, &barrier->params);
    } else {
        ctx->ret = ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(barrier->done);
    vTaskDelete(NULL);
}

static void run_concurrent_start_round(ut_disc_barrier_t *barrier, ut_disc_task_ctx_t ctx[DISC_CONCURRENT_TASKS])
{
    int created = 0;

    for (int i = 0; i < DISC_CONCURRENT_TASKS; i++) {
        ctx[i].barrier = barrier;
        ctx[i].ret = ESP_ERR_NOT_FINISHED;
        if (xTaskCreate(disc_concurrent_start_task, "ut_disc_start", DISC_TASK_STACK,
                        &ctx[i], tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
            break;
        }
        created++;
    }

    bool arrived = true;
    for (int i = 0; i < created; i++) {
        if (xSemaphoreTake(barrier->arrive, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
            arrived = false;
            break;
        }
    }
    for (int i = 0; i < created; i++) {
        xSemaphoreGive(barrier->go);
    }
    bool finished = true;
    for (int i = 0; i < created; i++) {
        if (xSemaphoreTake(barrier->done, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
            finished = false;
            break;
        }
    }

    if (created != DISC_CONCURRENT_TASKS || !arrived || !finished) {
        vSemaphoreDelete(barrier->arrive);
        vSemaphoreDelete(barrier->go);
        vSemaphoreDelete(barrier->done);
        ut_stop();
        ut_destroy();
        TEST_FAIL_MESSAGE("Concurrent discovery tasks failed to synchronize");
    }
}

TEST_CASE("discovery - concurrent start from two tasks: serialized without rollback", UT_TAG)
{
    ut_disc_barrier_t barrier = {0};

    barrier.arrive = xSemaphoreCreateCounting(DISC_CONCURRENT_TASKS, 0);
    barrier.go = xSemaphoreCreateCounting(DISC_CONCURRENT_TASKS, 0);
    barrier.done = xSemaphoreCreateCounting(DISC_CONCURRENT_TASKS, 0);
    if (barrier.arrive == NULL || barrier.go == NULL || barrier.done == NULL) {
        if (barrier.arrive != NULL) {
            vSemaphoreDelete(barrier.arrive);
        }
        if (barrier.go != NULL) {
            vSemaphoreDelete(barrier.go);
        }
        if (barrier.done != NULL) {
            vSemaphoreDelete(barrier.done);
        }
        TEST_FAIL_MESSAGE("Failed to create barrier semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    fake_bt_t *fake = fake_bt_state();
    barrier.service = ut_service();
    barrier.params.tech = ESP_BT_SERVICE_TECH_CLASSIC;
    barrier.params.timeout_ms = 5000;

    ut_disc_task_ctx_t ctx[DISC_CONCURRENT_TASKS] = {0};
    run_concurrent_start_round(&barrier, ctx);

    int ok_count = 0;
    int busy_count = 0;
    for (int i = 0; i < DISC_CONCURRENT_TASKS; i++) {
        if (ctx[i].ret == ESP_OK) {
            ok_count++;
        } else if (ctx[i].ret == ESP_ERR_INVALID_STATE) {
            busy_count++;
        }
    }
    TEST_ASSERT_EQUAL_INT(1, ok_count);
    TEST_ASSERT_EQUAL_INT(1, busy_count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_EQUAL_INT(1, fake->leases);
    TEST_ASSERT_TRUE(fake->inquiry_active);
    ut_expect_calls_contain("inquiry_start");

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    expect_discovering(0);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);
    TEST_ASSERT_FALSE(fake->inquiry_active);

    fake->inquiry_start_fails = 1;
    run_concurrent_start_round(&barrier, ctx);

    ok_count = 0;
    int fail_count = 0;
    for (int i = 0; i < DISC_CONCURRENT_TASKS; i++) {
        if (ctx[i].ret == ESP_OK) {
            ok_count++;
        } else if (ctx[i].ret == ESP_FAIL) {
            fail_count++;
        }
    }
    TEST_ASSERT_EQUAL_INT(1, ok_count);
    TEST_ASSERT_EQUAL_INT(1, fail_count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_EQUAL_INT(1, fake->leases);
    TEST_ASSERT_TRUE(fake->inquiry_active);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    expect_discovering(0);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);
    TEST_ASSERT_FALSE(fake->inquiry_active);

    ut_stop();
    ut_destroy();
    vSemaphoreDelete(barrier.arrive);
    vSemaphoreDelete(barrier.go);
    vSemaphoreDelete(barrier.done);
}

/**
 * @brief  Context for testing start_discovery serialization against end_discovery
 */
typedef struct {
    SemaphoreHandle_t  started;  /*!< Signaled right before esp_bt_service_start_discovery() */
    SemaphoreHandle_t  done;     /*!< Signaled after esp_bt_service_start_discovery() returns */
    esp_bt_service_t  *service;  /*!< Service handle */
    esp_err_t          ret;      /*!< Return value from esp_bt_service_start_discovery() */
} ut_end_race_ctx_t;

static void disc_end_race_start_task(void *arg)
{
    ut_end_race_ctx_t *ctx = (ut_end_race_ctx_t *)arg;
    esp_bt_service_discovery_params_t params = {
        .tech = ESP_BT_SERVICE_TECH_CLASSIC,
        .timeout_ms = 5000,
    };

    xSemaphoreGive(ctx->started);
    ctx->ret = esp_bt_service_start_discovery(ctx->service, &params);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("discovery - start_discovery while end_discovery stops lease: serialized until teardown completes", UT_TAG)
{
    SemaphoreHandle_t stop_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t stop_allow = xSemaphoreCreateBinary();
    ut_end_race_ctx_t race = {0};

    race.started = xSemaphoreCreateBinary();
    race.done = xSemaphoreCreateBinary();
    if (stop_entered == NULL || stop_allow == NULL || race.started == NULL || race.done == NULL) {
        if (stop_entered != NULL) {
            vSemaphoreDelete(stop_entered);
        }
        if (stop_allow != NULL) {
            vSemaphoreDelete(stop_allow);
        }
        if (race.started != NULL) {
            vSemaphoreDelete(race.started);
        }
        if (race.done != NULL) {
            vSemaphoreDelete(race.done);
        }
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    fake_bt_t *fake = fake_bt_state();
    race.service = ut_service();
    race.ret = ESP_ERR_NOT_FINISHED;

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);

    fake->classic_disc_stop_entered = stop_entered;
    fake->classic_disc_stop_allow = stop_allow;
    fake_bt_emit_classic_done();

    if (xSemaphoreTake(stop_entered, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
        fake->classic_disc_stop_entered = NULL;
        fake->classic_disc_stop_allow = NULL;
        xSemaphoreGive(stop_allow);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(stop_entered);
        vSemaphoreDelete(stop_allow);
        vSemaphoreDelete(race.started);
        vSemaphoreDelete(race.done);
        TEST_FAIL_MESSAGE("Timed out waiting for fake_classic_discovery_stop() entry");
    }

    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(disc_end_race_start_task, "ut_disc_race", DISC_TASK_STACK,
                                          &race, tskIDLE_PRIORITY + 1, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(race.started, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(race.done, pdMS_TO_TICKS(50)));
    TEST_ASSERT_EQUAL_INT(0, ut_events()->count);

    fake->classic_disc_stop_entered = NULL;
    fake->classic_disc_stop_allow = NULL;
    xSemaphoreGive(stop_allow);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(race.done, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)));
    TEST_ESP_OK(race.ret);

    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);
    TEST_ASSERT_NOT_NULL(ut_service()->classic_discovery);
    TEST_ASSERT_TRUE(esp_timer_is_active(ut_service()->classic_timer));

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);
    TEST_ASSERT_NULL(ut_service()->classic_discovery);

    ut_stop();
    ut_destroy();
    vSemaphoreDelete(stop_entered);
    vSemaphoreDelete(stop_allow);
    vSemaphoreDelete(race.started);
    vSemaphoreDelete(race.done);
}

TEST_CASE("discovery - LE Audio advertising fields: PACS, BASS, TMAP, Broadcast ID and Broadcast Name are parsed",
          UT_TAG)
{
    static const uint8_t s_adv[] = {
        /* Complete 16-bit UUIDs: PACS (0x1850), BASS (0x184F) */
        5, 0x03, 0x50, 0x18, 0x4F, 0x18,
        /* Service Data UUID16: TMAS (0x1855), role = 0x0008 (UMR) */
        5, 0x16, 0x55, 0x18, 0x08, 0x00,
        /* Service Data UUID16: Broadcast Audio Announcement (0x1852), ID = 0x123456 */
        6, 0x16, 0x52, 0x18, 0x56, 0x34, 0x12,
        /* Broadcast Name: "Auracast-1" */
        11, 0x30, 'A', 'u', 'r', 'a', 'c', 'a', 's', 't', '-', '1',
    };
    esp_bt_hub_le_adv_report_t report = {
        .addr = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA},
        .addr_type = 1,
        .rssi = -58,
        .data = (uint8_t *)s_adv,
        .data_len = sizeof(s_adv),
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_LE, 500);
    fake_bt_emit_le_report(&report);
    /* A device with Broadcast Name is announced even without Complete/Short Local Name. */
    ut_wait_events(1);

    TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->found.addr);
    TEST_ASSERT_EQUAL_STRING("", ut_events()->found.name);
    TEST_ASSERT_TRUE(ut_events()->found.le_audio.is_le_audio);
    TEST_ASSERT_TRUE(ut_events()->found.le_audio.pacs_included);
    TEST_ASSERT_TRUE(ut_events()->found.le_audio.bass_included);
    TEST_ASSERT_EQUAL_HEX16(0x0008, ut_events()->found.le_audio.tmap_role);
    TEST_ASSERT_EQUAL_HEX32(0x123456U, ut_events()->found.le_audio.broadcast_id);
    TEST_ASSERT_EQUAL_STRING("Auracast-1", ut_events()->found.le_audio.broadcast_name);

    uint16_t count = get_devices();
    TEST_ASSERT_EQUAL(1, count);
    TEST_ASSERT_TRUE(s_devices[0].le_audio.is_le_audio);
    TEST_ASSERT_EQUAL_STRING("Auracast-1", s_devices[0].le_audio.broadcast_name);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    ut_wait_events(2);
    ut_stop();
    ut_destroy();
}

/**
 * @brief  Context for rapid stop-to-start discovery regression tests
 */
typedef struct {
    SemaphoreHandle_t      stop_done;      /*!< Signaled after stop_discovery task finishes */
    esp_bt_service_t      *service;        /*!< Service handle */
    esp_bt_service_tech_t  restart_tech;   /*!< Technology restarted on DISCOVERY_STOPPED */
    esp_err_t              stop_ret;       /*!< Return value from esp_bt_service_stop_discovery() */
    esp_err_t              restart_ret;    /*!< Return value from starting run B */
    _Atomic int            stopped_count;  /*!< Total DISCOVERY_STOPPED events observed */
    bool                   restarted;      /*!< True once run B has been started */
} ut_rapid_restart_ctx_t;

static void rapid_restart_stop_task(void *arg)
{
    ut_rapid_restart_ctx_t *ctx = (ut_rapid_restart_ctx_t *)arg;

    ctx->stop_ret = esp_bt_service_stop_discovery(ctx->service, ESP_BT_SERVICE_TECH_CLASSIC);
    xSemaphoreGive(ctx->stop_done);
    vTaskDelete(NULL);
}

static void rapid_restart_cb(const adf_event_t *event, void *ctx)
{
    ut_rapid_restart_ctx_t *state = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED) {
        atomic_fetch_add(&state->stopped_count, 1);
        if (!state->restarted) {
            esp_bt_service_discovery_params_t params = {
                .tech = state->restart_tech,
                .timeout_ms = 5000,
            };
            state->restarted = true;
            state->restart_ret = esp_bt_service_start_discovery(state->service, &params);
        }
    }
}

TEST_CASE("discovery - rapid stop and start with quiesced timer and late DONE: new run stays active", UT_TAG)
{
    SemaphoreHandle_t stop_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t stop_allow = xSemaphoreCreateBinary();
    ut_rapid_restart_ctx_t ctx = {0};

    ctx.stop_done = xSemaphoreCreateBinary();
    if (stop_entered == NULL || stop_allow == NULL || ctx.stop_done == NULL) {
        if (stop_entered != NULL) {
            vSemaphoreDelete(stop_entered);
        }
        if (stop_allow != NULL) {
            vSemaphoreDelete(stop_allow);
        }
        if (ctx.stop_done != NULL) {
            vSemaphoreDelete(ctx.stop_done);
        }
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    fake_bt_t *fake = fake_bt_state();
    ctx.service = ut_service();
    ctx.restart_tech = ESP_BT_SERVICE_TECH_CLASSIC;
    ctx.stop_ret = ESP_ERR_NOT_FINISHED;
    ctx.restart_ret = ESP_ERR_NOT_FINISHED;

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED;
    info.handler = rapid_restart_cb;
    info.handler_ctx = &ctx;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));

    /* Classic: stop_discovery quiesces classic_timer before releasing lease; run B survives queued run-A DONEs. */
    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 1280);
    uint32_t classic_gen_a = atomic_load(&ut_service()->classic_disc_gen);
    TEST_ASSERT_TRUE(esp_timer_is_active(ut_service()->classic_timer));

    fake->classic_disc_stop_entered = stop_entered;
    fake->classic_disc_stop_allow = stop_allow;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(rapid_restart_stop_task, "ut_disc_stop", DISC_TASK_STACK,
                                          &ctx, tskIDLE_PRIORITY + 1, NULL));
    if (xSemaphoreTake(stop_entered, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
        fake->classic_disc_stop_entered = NULL;
        fake->classic_disc_stop_allow = NULL;
        xSemaphoreGive(stop_allow);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(stop_entered);
        vSemaphoreDelete(stop_allow);
        vSemaphoreDelete(ctx.stop_done);
        TEST_FAIL_MESSAGE("Timed out waiting for fake_classic_discovery_stop() entry");
    }

    /* Timer must already be inactive while stop_classic_lease() runs; a concurrent GAP DONE carries gen A. */
    TEST_ASSERT_FALSE(esp_timer_is_active(ut_service()->classic_timer));
    fake_bt_emit_classic_done();

    fake->classic_disc_stop_entered = NULL;
    fake->classic_disc_stop_allow = NULL;
    xSemaphoreGive(stop_allow);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx.stop_done, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)));
    TEST_ESP_OK(ctx.stop_ret);

    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_TRUE(ctx.restarted);
    TEST_ESP_OK(ctx.restart_ret);
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&ctx.stopped_count));
    uint32_t classic_gen_b = atomic_load(&ut_service()->classic_disc_gen);
    TEST_ASSERT_NOT_EQUAL(classic_gen_a, classic_gen_b);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);
    TEST_ASSERT_NOT_NULL(ut_service()->classic_discovery);
    TEST_ASSERT_TRUE(esp_timer_is_active(ut_service()->classic_timer));

    TEST_ASSERT_TRUE(bt_service_post(ut_service(), BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_CLASSIC_DONE,
                                     &classic_gen_a, sizeof(classic_gen_a)));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&ctx.stopped_count));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);
    TEST_ASSERT_NOT_NULL(ut_service()->classic_discovery);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(2, atomic_load(&ctx.stopped_count));
    expect_discovering(0);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);

    /* LE: rapid stop->start across short timer cycles quiesces le_timer and preserves run B against late DONE. */
    for (int cycle = 0; cycle < 10; cycle++) {
        uint32_t timeout_ms = (uint32_t)((cycle % 3) + 1);
        int base_stopped = atomic_load(&ctx.stopped_count);

        ctx.restarted = false;
        ctx.restart_tech = ESP_BT_SERVICE_TECH_LE;
        ctx.restart_ret = ESP_ERR_NOT_FINISHED;

        start_discovery(ESP_BT_SERVICE_TECH_LE, timeout_ms);
        uint32_t le_gen_a = atomic_load(&ut_service()->le_disc_gen);
        vTaskDelay(pdMS_TO_TICKS(timeout_ms));

        esp_err_t stop_ret = esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE);
        if (stop_ret != ESP_OK) {
            TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, stop_ret);
        }

        TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
        TEST_ASSERT_TRUE(ctx.restarted);
        TEST_ESP_OK(ctx.restart_ret);
        TEST_ASSERT_EQUAL_INT(base_stopped + 1, atomic_load(&ctx.stopped_count));
        uint32_t le_gen_b = atomic_load(&ut_service()->le_disc_gen);
        TEST_ASSERT_NOT_EQUAL(le_gen_a, le_gen_b);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, discovering());
        TEST_ASSERT_TRUE(fake->le_scan_active);
        TEST_ASSERT_EQUAL_INT(1, fake->leases);
        TEST_ASSERT_NOT_NULL(ut_service()->le_scan);

        TEST_ASSERT_TRUE(bt_service_post(ut_service(), BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_LE_DONE,
                                         &le_gen_a, sizeof(le_gen_a)));
        TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
        TEST_ASSERT_EQUAL_INT(base_stopped + 1, atomic_load(&ctx.stopped_count));
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, discovering());
        TEST_ASSERT_TRUE(fake->le_scan_active);
        TEST_ASSERT_EQUAL_INT(1, fake->leases);
        TEST_ASSERT_NOT_NULL(ut_service()->le_scan);

        TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
        TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
        TEST_ASSERT_EQUAL_INT(base_stopped + 2, atomic_load(&ctx.stopped_count));
        expect_discovering(0);
        TEST_ASSERT_EQUAL_INT(0, fake->leases);
    }

    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED));
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(stop_entered);
    vSemaphoreDelete(stop_allow);
    vSemaphoreDelete(ctx.stop_done);
}

/**
 * @brief  Context for stalling the event task while testing foreign DONE events
 */
typedef struct {
    SemaphoreHandle_t  entered;        /*!< Signaled when the event task pauses in the subscriber */
    SemaphoreHandle_t  release;        /*!< Waited on before the subscriber returns */
    _Atomic int        stopped_count;  /*!< Total DISCOVERY_STOPPED events observed */
} ut_foreign_done_ctx_t;

static void foreign_done_cb(const adf_event_t *event, void *ctx)
{
    ut_foreign_done_ctx_t *state = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD) {
        xSemaphoreGive(state->entered);
        xSemaphoreTake(state->release, portMAX_DELAY);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED) {
        atomic_fetch_add(&state->stopped_count, 1);
    }
}

TEST_CASE("discovery - foreign idle Classic DONE before start: new run stays active", UT_TAG)
{
    ut_foreign_done_ctx_t ctx = {0};

    ctx.entered = xSemaphoreCreateBinary();
    ctx.release = xSemaphoreCreateBinary();
    if (ctx.entered == NULL || ctx.release == NULL) {
        if (ctx.entered != NULL) {
            vSemaphoreDelete(ctx.entered);
        }
        if (ctx.release != NULL) {
            vSemaphoreDelete(ctx.release);
        }
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = foreign_done_cb;
    info.handler_ctx = &ctx;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    info.event_id = ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));

    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(ctx.entered, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
        xSemaphoreGive(ctx.release);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(ctx.entered);
        vSemaphoreDelete(ctx.release);
        TEST_FAIL_MESSAGE("Timed out waiting for subscriber callback");
    }

    /* Emit a foreign Classic inquiry end event while discovery is idle, then start a run. */
    fake_bt_emit_classic_done();
    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    xSemaphoreGive(ctx.release);

    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL_INT(0, atomic_load(&ctx.stopped_count));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(1, atomic_load(&ctx.stopped_count));
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);

    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED));
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(ctx.entered);
    vSemaphoreDelete(ctx.release);
}

TEST_CASE("discovery - zero generation Classic DONE while active: active run stays untouched", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);

    uint32_t zero = 0;
    TEST_ASSERT_TRUE(bt_service_post(ut_service(), BT_SERVICE_MSG_CORE, BT_SERVICE_CORE_CLASSIC_DONE,
                                     &zero, sizeof(zero)));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));

    TEST_ASSERT_EQUAL_INT(0, ut_events()->count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
    TEST_ASSERT_TRUE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(1, fake->leases);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(1, ut_events()->count);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);

    ut_stop();
    ut_destroy();
}

TEST_CASE("discovery - rapid Classic stop and immediate restart keeps new run active across cycles", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
    for (int cycle = 0; cycle < 3; cycle++) {
        int events_before = ut_events()->count;

        TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
        TEST_ASSERT_EQUAL(0, discovering());
        TEST_ASSERT_FALSE(bt_service_discovering(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
        start_discovery(ESP_BT_SERVICE_TECH_CLASSIC, 10000);
        TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));

        TEST_ASSERT_EQUAL_INT(events_before + 1, ut_events()->count);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
        TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
        TEST_ASSERT_TRUE(bt_service_discovering(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
        TEST_ASSERT_TRUE(fake->inquiry_active);
        TEST_ASSERT_EQUAL_INT(1, fake->leases);

        emit_classic(s_addr_a, "Phone", -50, 0x200404);
        ut_wait_events(events_before + 2);
        TEST_ASSERT_EQUAL_STRING(ADDR_A, ut_events()->found.addr);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->found.tech);
    }

    int events_before = ut_events()->count;
    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ASSERT_EQUAL_INT(events_before + 1, ut_events()->count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(ESP_OK, ut_events()->stopped.reason);
    expect_discovering(0);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    TEST_ASSERT_EQUAL_INT(0, fake->leases);

    ut_stop();
    ut_destroy();
}

/**
 * @brief  Blocks the event task and records discovery results in order
 */
typedef struct {
    SemaphoreHandle_t      entered;                                      /*!< Signaled when the event task pauses */
    SemaphoreHandle_t      release;                                      /*!< Released before the subscriber returns */
    _Atomic int            stopped;                                      /*!< DISCOVERY_STOPPED events observed */
    _Atomic int            found;                                        /*!< DEVICE_FOUND events observed */
    esp_bt_service_tech_t  stop_tech[DISC_STOP_MAX];                     /*!< Technology of each stop, in order */
    esp_err_t              stop_reason[DISC_STOP_MAX];                   /*!< Reason of each stop, in order */
    char                   found_name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];  /*!< Name of the last device found */
} ut_disc_gate_ctx_t;

static void disc_gate_cb(const adf_event_t *event, void *ctx)
{
    ut_disc_gate_ctx_t *state = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD) {
        xSemaphoreGive(state->entered);
        xSemaphoreTake(state->release, portMAX_DELAY);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED) {
        const esp_bt_service_discovery_stopped_payload_t *payload = event->payload;
        int index = atomic_fetch_add(&state->stopped, 1);
        if (index >= 0 && index < DISC_STOP_MAX) {
            state->stop_tech[index] = payload->tech;
            state->stop_reason[index] = payload->reason;
        }
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_DEVICE_FOUND) {
        const esp_bt_service_device_found_payload_t *payload = event->payload;
        atomic_fetch_add(&state->found, 1);
        strlcpy(state->found_name, payload->name, sizeof(state->found_name));
    }
}

static void disc_gate_subscribe(ut_disc_gate_ctx_t *ctx, bool devices)
{
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.handler = disc_gate_cb;
    info.handler_ctx = ctx;
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    info.event_id = ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    if (devices) {
        info.event_id = ESP_BT_SERVICE_EVENT_DEVICE_FOUND;
        TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));
    }
}

static bool disc_gate_enter(ut_disc_gate_ctx_t *ctx)
{
    esp_bt_audio_event_media_ctrl_t media_cmd = {.cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(ctx->entered, pdMS_TO_TICKS(DISC_SYNC_TIMEOUT_MS)) != pdTRUE) {
        xSemaphoreGive(ctx->release);
        return false;
    }
    return true;
}

static void disc_gate_fail(ut_disc_gate_ctx_t *ctx, const char *message)
{
    xSemaphoreGive(ctx->release);
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(ctx->entered);
    vSemaphoreDelete(ctx->release);
    TEST_FAIL_MESSAGE(message);
}

static int fill_le_queue(void)
{
    int posted = 0;

    for (int i = 0; i < DISC_EVENT_QUEUE_LEN; i++) {
        UBaseType_t before = uxQueueMessagesWaiting(ut_service()->queue);
        emit_le(s_on_air_a, 0, "Queued", NULL);
        if (uxQueueMessagesWaiting(ut_service()->queue) == before) {
            break;
        }
        posted++;
    }
    return posted;
}

TEST_CASE("discovery - blocked event task: old report does not suppress the restarted run", UT_TAG)
{
    ut_disc_gate_ctx_t ctx = {0};
    const char *names[] = {"NewOne", "NewTwo"};

    ctx.entered = xSemaphoreCreateBinary();
    ctx.release = xSemaphoreCreateBinary();
    if (ctx.entered == NULL || ctx.release == NULL) {
        if (ctx.entered != NULL) {
            vSemaphoreDelete(ctx.entered);
        }
        if (ctx.release != NULL) {
            vSemaphoreDelete(ctx.release);
        }
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    disc_gate_subscribe(&ctx, true);

    for (int batch = 0; batch < 2; batch++) {
        int stopped_before = atomic_load(&ctx.stopped);
        int found_before = atomic_load(&ctx.found);
        esp_bt_service_discovery_params_t params = {
            .tech = ESP_BT_SERVICE_TECH_CLASSIC,
            .timeout_ms = 10000,
        };

        if (batch == 0) {
            TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &params));
        }
        if (!disc_gate_enter(&ctx)) {
            disc_gate_fail(&ctx, "Timed out waiting for subscriber callback");
        }
        emit_classic(s_addr_a, "OldReport", -40, 0);
        esp_err_t stop_ret = esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC);
        esp_bt_service_tech_t disc = discovering();
        esp_err_t start_ret = esp_bt_service_start_discovery(ut_service(), &params);
        emit_classic(s_addr_a, names[batch], -30, 0);
        xSemaphoreGive(ctx.release);
        TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));

        TEST_ESP_OK(stop_ret);
        TEST_ESP_OK(start_ret);
        TEST_ASSERT_EQUAL(0, disc);
        TEST_ASSERT_EQUAL_INT(stopped_before + 1, atomic_load(&ctx.stopped));
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ctx.stop_tech[stopped_before]);
        TEST_ASSERT_EQUAL(ESP_OK, ctx.stop_reason[stopped_before]);
        TEST_ASSERT_EQUAL_INT(found_before + 1, atomic_load(&ctx.found));
        TEST_ASSERT_EQUAL_STRING(names[batch], ctx.found_name);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, discovering());
        TEST_ASSERT_TRUE(fake_bt_state()->inquiry_active);
    }

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_CLASSIC));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    expect_discovering(0);
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DEVICE_FOUND));
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(ctx.entered);
    vSemaphoreDelete(ctx.release);
}

TEST_CASE("discovery - event queue full: each stop keeps its own reason and the new run stays active", UT_TAG)
{
    ut_disc_gate_ctx_t ctx = {0};
    esp_err_t stop_ret[3] = {0};
    esp_bt_service_tech_t disc_after[3] = {0};
    const esp_err_t expect_reason[3] = {ESP_OK, ESP_FAIL, ESP_OK};

    ctx.entered = xSemaphoreCreateBinary();
    ctx.release = xSemaphoreCreateBinary();
    if (ctx.entered == NULL || ctx.release == NULL) {
        if (ctx.entered != NULL) {
            vSemaphoreDelete(ctx.entered);
        }
        if (ctx.release != NULL) {
            vSemaphoreDelete(ctx.release);
        }
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    disc_gate_subscribe(&ctx, false);
    start_discovery(ESP_BT_SERVICE_TECH_LE, 10000);
    if (!disc_gate_enter(&ctx)) {
        disc_gate_fail(&ctx, "Timed out waiting for subscriber callback");
    }

    int posted = fill_le_queue();
    for (int i = 0; i < 3; i++) {
        esp_bt_service_discovery_params_t params = {
            .tech = ESP_BT_SERVICE_TECH_LE,
            .timeout_ms = 10000,
        };
        if (i == 1) {
            fake_bt_state()->le_scan_stop_fails = 1;
        }
        stop_ret[i] = esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE);
        disc_after[i] = discovering();
        esp_err_t start_ret = esp_bt_service_start_discovery(ut_service(), &params);
        if (start_ret != ESP_OK) {
            xSemaphoreGive(ctx.release);
            ut_stop();
            ut_destroy();
            vSemaphoreDelete(ctx.entered);
            vSemaphoreDelete(ctx.release);
            TEST_ESP_OK(start_ret);
        }
    }
    xSemaphoreGive(ctx.release);
    esp_err_t flush_ret = bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS);
    int stopped = atomic_load(&ctx.stopped);
    esp_bt_service_tech_t stop_tech[3] = {0};
    esp_err_t event_reason[3] = {0};
    for (int i = 0; i < 3; i++) {
        stop_tech[i] = ctx.stop_tech[i];
        event_reason[i] = ctx.stop_reason[i];
    }
    esp_bt_service_tech_t running = discovering();
    fake_bt_t *fake = fake_bt_state();
    bool scan_active = fake->le_scan_active;
    int leases = fake->leases;

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), DISC_SYNC_TIMEOUT_MS));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED));
    ut_stop();
    ut_destroy();
    vSemaphoreDelete(ctx.entered);
    vSemaphoreDelete(ctx.release);

    TEST_ASSERT_EQUAL_INT(DISC_EVENT_QUEUE_LEN, posted);
    TEST_ESP_OK(flush_ret);
    TEST_ASSERT_EQUAL_INT(3, stopped);
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQUAL(expect_reason[i], stop_ret[i]);
        TEST_ASSERT_EQUAL(0, disc_after[i]);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, stop_tech[i]);
        TEST_ASSERT_EQUAL(expect_reason[i], event_reason[i]);
    }
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, running);
    TEST_ASSERT_TRUE(scan_active);
    TEST_ASSERT_EQUAL_INT(1, leases);
}
