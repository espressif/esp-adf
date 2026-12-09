/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "dhcpserver/dhcpserver.h"
#include "esp_bt_hub.h"
#include "esp_bt_hub_classic.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "unity.h"
#include "unity_test_runner.h"

#include "esp_bt_pan.h"

#if CONFIG_BT_BLUEDROID_ENABLED && CONFIG_BT_CLASSIC_ENABLED && CONFIG_BT_PAN_ENABLED

#include "esp_gap_bt_api.h"
#include "lwip/dns.h"
#include "lwip/esp_pbuf_ref.h"
#include "lwip/tcpip.h"

#define PAN_COD_POLL_ATTEMPTS             100
#define PAN_COD_POLL_PERIOD_MS            20
#define PAN_BTC_PROBE_TIMEOUT_MS          2000
#define PAN_BTC_REJECT_DEINIT_TIMEOUT_MS  1000
#define PAN_FAULT_INIT_TIMEOUT_MS         3000
#define PAN_FAULT_HELD_WAIT_MS            2000
#define PAN_FAULT_DONE_WAIT_MS            5000
#define PAN_FAULT_DEINIT_TIMEOUT_MS       5000
#define PAN_FAULT_STALE_PROBE_MS          200
#define PAN_FAULT_TASK_STACK              8192
#define PAN_FAULT_TASK_PRIO               5
#define PAN_RETRY_DEINIT_TIMEOUT_MS       1000

#define PAN_ROUTE_EVENT_WAIT_MS  1000
#define PAN_ROUTE_INJECT_STACK   3072
#define PAN_ROUTE_INJECT_PRIO    5
#define PAN_ROUTE_LINK_HANDLE    1
#define PAN_ROUTE_PEER_SLOTS     4
#define PAN_ROUTE_DEFAULT_PANU   60
#define PAN_ROUTE_DEFAULT_HUB    30
#define PAN_ROUTE_HIGH           100
#define PAN_ROUTE_PROBE          120
#define PAN_ROUTE_LOW            10
#define PAN_ROUTE_CUSTOM_HIGH    70
#define PAN_ROUTE_CUSTOM_LOW     15
#define PAN_ROUTE_MID            50
#define PAN_ROUTE_AFTER_CLOSE    40

#define PAN_NAP_DNS_A         ESP_IP4TOADDR(192, 0, 2, 1)
#define PAN_NAP_DNS_B         ESP_IP4TOADDR(192, 0, 2, 2)
#define PAN_NAP_DNS_FALLBACK  ESP_IP4TOADDR(198, 51, 100, 1)

#define PAN_RX_HOLD_WAIT_MS    2000
#define PAN_RX_REF_ATTEMPTS    100
#define PAN_RX_DEINIT_STACK    8192
#define PAN_RX_DEINIT_PRIO     5
#define PAN_RX_ETHERTYPE       0x88B5
#define PAN_RX_DRAIN_PROBE_MS  (ESP_BT_PAN_RX_DRAIN_TIMEOUT_MS / 2)

/* Private netif entry point, asserted directly to prove a failed init left no netif behind. */
extern esp_netif_t *esp_bt_pan_netif_get(void);

/**
 * @brief  Observation context for one PAN lifecycle test
 */
typedef struct {
    int                 ready_count;              /*!< READY events received */
    int                 stopped_count;            /*!< STOPPED events received */
    int                 fault_count;              /*!< FAULT events received */
    esp_err_t           lifecycle_from_callback;  /*!< Result of deinit from the event callback */
    esp_bt_pan_state_t  ready_state;              /*!< State observed inside READY */
    esp_bt_pan_state_t  stopped_state;            /*!< State observed inside STOPPED */
} pan_test_context_t;

static void pan_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    (void)data;
    pan_test_context_t *ctx = (pan_test_context_t *)user_ctx;
    if (event == ESP_BT_PAN_EVENT_READY) {
        ctx->ready_count++;
        esp_bt_pan_get_state(&ctx->ready_state);
    } else if (event == ESP_BT_PAN_EVENT_STOPPED) {
        ctx->stopped_count++;
        esp_bt_pan_get_state(&ctx->stopped_state);
    } else if (event == ESP_BT_PAN_EVENT_FAULT) {
        ctx->fault_count++;
    }
}

static void lifecycle_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    (void)data;
    pan_test_context_t *ctx = (pan_test_context_t *)user_ctx;
    if (event == ESP_BT_PAN_EVENT_READY) {
        ctx->lifecycle_from_callback = esp_bt_pan_deinit();
    }
}

static void hub_start(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        TEST_ESP_OK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    TEST_ESP_OK(ret);
    esp_bt_hub_config_t config = ESP_BT_HUB_CONFIG_DEFAULT();
    TEST_ESP_OK(esp_bt_hub_init(&config));
    TEST_ESP_OK(esp_bt_hub_start());
}

static void hub_stop(void)
{
    TEST_ESP_OK(esp_bt_hub_stop());
    TEST_ESP_OK(esp_bt_hub_deinit());
}

static esp_bt_pan_config_t pan_config_make(pan_test_context_t *ctx, esp_bt_pan_netif_mode_t mode)
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    config.netif.mode = mode;
    config.event_cb = pan_event_cb;
    config.event_user_ctx = ctx;
    return config;
}

/* Test task only: a failed read aborts the case. Worker callbacks and tearDown call the API directly. */
static esp_bt_pan_state_t pan_state(void)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;

    TEST_ESP_OK(esp_bt_pan_get_state(&state));
    return state;
}

TEST_CASE("config - defaults: macro values and invalid netif mode are rejected", "[esp_bt_pan]")
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_NETIF_AUTO, config.netif.mode);
    TEST_ASSERT_EQUAL_UINT32(ESP_BT_PAN_INIT_TIMEOUT_MS, config.init_timeout_ms);
    TEST_ASSERT_EQUAL_UINT32(ESP_BT_PAN_DEINIT_TIMEOUT_MS, config.deinit_timeout_ms);
    config.netif.mode = (esp_bt_pan_netif_mode_t)0xFF;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_get_stats(NULL));
}

TEST_CASE("state - NULL output: INVALID_ARG is returned", "[esp_bt_pan]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_get_state(NULL));
}

TEST_CASE("config - GN custom IP with zero netmask is rejected", "[esp_bt_pan]")
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    config.netif.mode = ESP_BT_PAN_NETIF_GN;
    config.netif.ip_info.ip.addr = ESP_IP4TOADDR(192, 168, 77, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());

    /* AUTO resolves the single GN role to the same mode and must be rejected the same way. */
    config.netif.mode = ESP_BT_PAN_NETIF_AUTO;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());

    /* The PANU path ignores ip_info, so the same config must pass validation (no hub: INVALID_STATE). */
    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
}

TEST_CASE("lifecycle - init without hub: INVALID_STATE and UNINITIALIZED are preserved", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_deinit());
}

TEST_CASE("lifecycle - init before hub start: INVALID_STATE and UNINITIALIZED are preserved", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        TEST_ESP_OK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    TEST_ESP_OK(ret);
    esp_bt_hub_config_t hub_config = ESP_BT_HUB_CONFIG_DEFAULT();
    TEST_ESP_OK(esp_bt_hub_init(&hub_config));
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ESP_OK(esp_bt_hub_deinit());
}

TEST_CASE("lifecycle - init and deinit complete: states and callbacks are "
          "deterministic",
          "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, ctx.ready_state);
    TEST_ASSERT_EQUAL_INT(1, ctx.ready_count);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_DEINIT_SUBMITTED, ctx.stopped_state);
    hub_stop();
}

TEST_CASE("lifecycle - double init: second call is rejected", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
}

TEST_CASE("callback - lifecycle call on worker: deinit is rejected without deadlock", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    config.event_cb = lifecycle_event_cb;

    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ctx.lifecycle_from_callback);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
}

/**
 * @brief  Context for the task that holds a netif lease across deinit
 */
typedef struct {
    SemaphoreHandle_t  acquired;        /*!< Given after the lease is acquired */
    SemaphoreHandle_t  release;         /*!< Taken before the lease is released */
    SemaphoreHandle_t  done;            /*!< Given after the lease is released */
    esp_err_t          acquire_result;  /*!< Result of lease acquire */
    esp_err_t          get_result;      /*!< Result of lease get */
    esp_err_t          release_result;  /*!< Result of lease release */
} lease_task_context_t;

static void lease_holder_task(void *arg)
{
    lease_task_context_t *ctx = (lease_task_context_t *)arg;
    esp_bt_pan_netif_lease_t lease = {0};
    esp_netif_t *netif = NULL;
    ctx->acquire_result = esp_bt_pan_netif_lease_acquire(&lease);
    ctx->get_result = esp_bt_pan_netif_lease_get(&lease, &netif);
    if (ctx->get_result == ESP_OK && netif == NULL) {
        ctx->get_result = ESP_FAIL;
    }
    xSemaphoreGive(ctx->acquired);
    xSemaphoreTake(ctx->release, portMAX_DELAY);
    ctx->release_result = esp_bt_pan_netif_lease_release(&lease);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("netif - lease held on another task: concurrent deinit is rejected", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    lease_task_context_t lease_ctx = {
        .acquired = xSemaphoreCreateBinary(),
        .release = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
    };
    TEST_ASSERT_NOT_NULL(lease_ctx.acquired);
    TEST_ASSERT_NOT_NULL(lease_ctx.release);
    TEST_ASSERT_NOT_NULL(lease_ctx.done);
    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_PANU);

    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(lease_holder_task, "pan_lease_test", 3072, &lease_ctx, 5, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(lease_ctx.acquired, pdMS_TO_TICKS(1000)));
    TEST_ESP_OK(lease_ctx.acquire_result);
    TEST_ESP_OK(lease_ctx.get_result);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_deinit());
    xSemaphoreGive(lease_ctx.release);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(lease_ctx.done, pdMS_TO_TICKS(1000)));
    TEST_ESP_OK(lease_ctx.release_result);
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
    vSemaphoreDelete(lease_ctx.acquired);
    vSemaphoreDelete(lease_ctx.release);
    vSemaphoreDelete(lease_ctx.done);
}

TEST_CASE("netif - old lease copied across reinit: stale generation is rejected", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_PANU);
    TEST_ESP_OK(esp_bt_pan_init(&config));

    esp_bt_pan_netif_lease_t lease = {0};
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&lease));
    esp_bt_pan_netif_lease_t stale = lease;
    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&lease));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ESP_OK(esp_bt_pan_init(&config));
    esp_netif_t *netif = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_get(&stale, &netif));
    TEST_ASSERT_NULL(netif);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_release(&stale));
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("netif - lease NULL arguments: INVALID_ARG is returned and no slot is consumed", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_netif_lease_t lease = {0};
    esp_netif_t *netif = NULL;

    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_PANU);
    TEST_ESP_OK(esp_bt_pan_init(&config));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_netif_lease_acquire(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_netif_lease_get(NULL, &netif));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_netif_lease_get(&lease, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_netif_lease_release(NULL));
    TEST_ASSERT_NULL(netif);
    TEST_ASSERT_EQUAL_UINT32(0, lease.generation);
    TEST_ASSERT_EQUAL_UINT32(0, lease.token);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&lease));
    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&lease));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("netif - lease acquire before init or without a netif: INVALID_STATE is returned", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_netif_lease_t lease = {0};
    esp_netif_t *netif = NULL;

    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_acquire(&lease));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_get(&lease, &netif));
    TEST_ASSERT_NULL(netif);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_release(&lease));
    TEST_ASSERT_EQUAL_UINT32(0, lease.generation);
    TEST_ASSERT_EQUAL_UINT32(0, lease.token);

    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_NULL(esp_bt_pan_netif_get());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_acquire(&lease));
    TEST_ASSERT_EQUAL_UINT32(0, lease.generation);
    TEST_ASSERT_EQUAL_UINT32(0, lease.token);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("netif - lease slots: the fifth acquire returns NO_MEM and released slots are reusable",
          "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_netif_lease_t leases[ESP_BT_PAN_MAX_NETIF_LEASES] = {0};
    esp_bt_pan_netif_lease_t extra = {0};
    esp_netif_t *netif = NULL;

    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_PANU);
    TEST_ESP_OK(esp_bt_pan_init(&config));

    for (int i = 0; i < ESP_BT_PAN_MAX_NETIF_LEASES; i++) {
        TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&leases[i]));
        TEST_ASSERT_NOT_EQUAL(0, leases[i].token);
        TEST_ESP_OK(esp_bt_pan_netif_lease_get(&leases[i], &netif));
        TEST_ASSERT_EQUAL_PTR(esp_bt_pan_netif_get(), netif);
    }
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_bt_pan_netif_lease_acquire(&extra));
    TEST_ASSERT_EQUAL_UINT32(0, extra.generation);
    TEST_ASSERT_EQUAL_UINT32(0, extra.token);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());

    for (int i = 0; i < ESP_BT_PAN_MAX_NETIF_LEASES; i++) {
        TEST_ESP_OK(esp_bt_pan_netif_lease_release(&leases[i]));
        TEST_ASSERT_EQUAL_UINT32(0, leases[i].token);
    }
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_release(&leases[0]));
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&extra));
    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&extra));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("netif - lease forged or released twice: INVALID_STATE is returned and the output is NULL",
          "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_netif_lease_t lease = {0};
    esp_bt_pan_netif_lease_t forged = {0};
    esp_netif_t *netif = NULL;

    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_PANU);
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&lease));

    forged = lease;
    forged.token++;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_get(&forged, &netif));
    TEST_ASSERT_NULL(netif);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_release(&forged));
    TEST_ASSERT_EQUAL_UINT32(lease.token + 1, forged.token);
    TEST_ESP_OK(esp_bt_pan_netif_lease_get(&lease, &netif));
    TEST_ASSERT_EQUAL_PTR(esp_bt_pan_netif_get(), netif);

    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&lease));
    TEST_ASSERT_EQUAL_UINT32(0, lease.generation);
    TEST_ASSERT_EQUAL_UINT32(0, lease.token);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_release(&lease));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_pan_netif_lease_get(&lease, &netif));
    TEST_ASSERT_NULL(netif);

    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

static void pan_assert_netif_role_flags(esp_bt_pan_netif_mode_t mode, esp_pan_role_t role)
{
    pan_test_context_t ctx = {0};
    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();

    esp_bt_pan_config_t config = pan_config_make(&ctx, mode);
    config.pan_cfg.role = role;
    TEST_ESP_OK(esp_bt_pan_init(&config));

    esp_bt_pan_netif_lease_t lease = {0};
    esp_netif_t *netif = NULL;
    esp_netif_flags_t flags = 0;
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&lease));
    esp_err_t get_ret = esp_bt_pan_netif_lease_get(&lease, &netif);
    if (get_ret == ESP_OK && netif != NULL) {
        flags = esp_netif_get_flags(netif);
    }
    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&lease));
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();

    TEST_ESP_OK(get_ret);
    TEST_ASSERT_NOT_NULL(netif);

    const esp_netif_flags_t dhcp_mask = (esp_netif_flags_t)(ESP_NETIF_DHCP_CLIENT | ESP_NETIF_DHCP_SERVER);
    const esp_netif_flags_t dhcp_role = (mode == ESP_BT_PAN_NETIF_PANU) ? ESP_NETIF_DHCP_CLIENT : ESP_NETIF_DHCP_SERVER;
    const esp_netif_flags_t preserved_mask = (esp_netif_flags_t)(ESP_NETIF_FLAG_GARP | ESP_NETIF_FLAG_EVENT_IP_MODIFIED | ESP_NETIF_FLAG_IPV6_AUTOCONFIG_ENABLED);
    const esp_netif_flags_t preserved = (esp_netif_flags_t)(ESP_NETIF_DEFAULT_ARP_FLAGS | ESP_NETIF_FLAG_EVENT_IP_MODIFIED | ESP_NETIF_DEFAULT_IPV6_AUTOCONFIG_FLAGS);
    esp_netif_inherent_config_t inherited = ESP_NETIF_INHERENT_DEFAULT_ETH();
    const esp_netif_flags_t expected = (esp_netif_flags_t)((inherited.flags & ~dhcp_mask) | dhcp_role);

    TEST_ASSERT_EQUAL_UINT32((uint32_t)dhcp_role, (uint32_t)(flags & dhcp_mask));
    TEST_ASSERT_BITS(ESP_NETIF_FLAG_EVENT_IP_MODIFIED, ESP_NETIF_FLAG_EVENT_IP_MODIFIED, flags);
    TEST_ASSERT_EQUAL_UINT32((uint32_t)preserved, (uint32_t)(flags & preserved_mask));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)expected, (uint32_t)flags);
}

TEST_CASE("netif - PANU: DHCP client is exclusive and inherited flags stay set", "[esp_bt_pan]")
{
    pan_assert_netif_role_flags(ESP_BT_PAN_NETIF_PANU, ESP_PAN_ROLE_PANU);
}

TEST_CASE("netif - GN: DHCP server is exclusive and inherited flags stay set", "[esp_bt_pan]")
{
    pan_assert_netif_role_flags(ESP_BT_PAN_NETIF_GN, ESP_PAN_ROLE_GN);
}

TEST_CASE("netif - NAP: DHCP server is exclusive and inherited flags stay set", "[esp_bt_pan]")
{
    pan_assert_netif_role_flags(ESP_BT_PAN_NETIF_NAP, ESP_PAN_ROLE_NAP);
}

TEST_CASE("netif - GN custom IP defaults the gateway to the IP", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_GN);
    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    config.netif.ip_info.ip.addr = ESP_IP4TOADDR(192, 168, 77, 1);
    config.netif.ip_info.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);

    TEST_ESP_OK(esp_bt_pan_init(&config));
    esp_netif_ip_info_t info = {0};
    TEST_ESP_OK(esp_netif_get_ip_info(esp_bt_pan_netif_get(), &info));
    TEST_ASSERT_EQUAL_UINT32(ESP_IP4TOADDR(192, 168, 77, 1), info.ip.addr);
    TEST_ASSERT_EQUAL_UINT32(ESP_IP4TOADDR(192, 168, 77, 1), info.gw.addr);
    TEST_ASSERT_EQUAL_UINT32(ESP_IP4TOADDR(255, 255, 255, 0), info.netmask.addr);
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("roles - invalid connect roles and handle: arguments are rejected", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    esp_bd_addr_t bda = {0};

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_connect(NULL, ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_connect(bda, (esp_pan_role_t)0, ESP_PAN_ROLE_NAP));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_connect(bda, ESP_PAN_ROLE_GN, ESP_PAN_ROLE_PANU));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_pan_disconnect(ESP_PAN_INVALID_HANDLE));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    hub_stop();
}

/**
 * @brief  Arguments captured from the wrapped esp_pan_connect call
 */
typedef struct {
    int             call_count;  /*!< Number of intercepted calls */
    esp_bd_addr_t   remote_bda;  /*!< Remote address from the latest call */
    esp_pan_role_t  local_role;  /*!< Local role from the latest call */
    esp_pan_role_t  peer_role;   /*!< Peer role from the latest call */
} pan_connect_mock_t;

/**
 * @brief  One initiator and acceptor pair and whether the stack should be called
 */
typedef struct {
    esp_pan_role_t  local_role;  /*!< Local role registered for the attempt */
    esp_pan_role_t  peer_role;   /*!< Peer role passed to esp_bt_pan_connect() */
    int             submit;      /*!< Nonzero when the pair must reach the wrapper */
} pan_role_pair_case_t;

static pan_connect_mock_t s_pan_connect_mock;
static bool s_pan_connect_capture;
static volatile int s_gap_set_cod_failures;
static volatile int s_scan_mode_failures;
static bool s_gap_subscribed;
static esp_bt_hub_gap_sub_handle_t s_gap_sub;
static esp_pan_cb_t s_pan_registered_cb;
static volatile bool s_pan_hold_init;
static volatile bool s_pan_hold_deinit;
static volatile bool s_pan_rewrite_need_init;
static volatile int s_pan_deinit_failures;
static volatile int s_pan_deinit_calls;
static volatile int s_pan_init_held;
static volatile int s_pan_set_role_held;
static volatile int s_pan_need_init_rewrites;
static volatile bool s_pan_deinit_held;
static esp_pan_cb_param_t s_pan_held_deinit_param;
static SemaphoreHandle_t s_pan_init_held_sem;
static SemaphoreHandle_t s_pan_deinit_held_sem;
static volatile int s_dhcps_stop_calls;
static volatile int s_dhcps_start_calls;
static volatile int s_napt_enable_calls;
static volatile int s_napt_disable_calls;
static volatile int s_dhcps_start_failures;
static volatile int s_dhcps_option_failures;
static volatile bool s_dns_override_armed;
static volatile bool s_dns_override_v6;
static esp_netif_t *volatile s_dns_override_netif;
static volatile uint32_t s_dns_override_addr;
static volatile int s_netif_destroy_calls;
static SemaphoreHandle_t s_netif_wrap_done;
static volatile bool s_rx_hold_armed;
static struct pbuf *s_rx_held_pbuf;
static volatile int s_rx_pbuf_failures;
static volatile int s_rx_pbuf_allocs;
static SemaphoreHandle_t s_rx_held_done;
static SemaphoreHandle_t s_rx_destroy_done;
static SemaphoreHandle_t s_rx_deinit_done;
static volatile bool s_rx_deinit_pending;
static esp_err_t s_rx_deinit_result;
static volatile bool s_producer_block_armed;
static TaskHandle_t s_producer_block_task;
static SemaphoreHandle_t s_producer_block_release;
static volatile int s_producer_block_hits;
static volatile bool s_uplink_reg_fail_armed;
static esp_netif_t *volatile s_uplink_reg_uplink;
static volatile int s_uplink_reg_calls;
static volatile bool s_uplink_straggler_armed;
static volatile int s_uplink_straggler_hits;
static SemaphoreHandle_t s_uplink_straggler_hit;
static SemaphoreHandle_t s_uplink_straggler_release;
static TaskHandle_t s_uplink_straggler_event_task;
static SemaphoreHandle_t s_uplink_straggler_probe_done;

/* pan_control_message_t leads with its pan_message_type_t; these mirror its UPLINK values. */
#define PAN_UPLINK_MSG_TYPE_READY  6
#define PAN_UPLINK_MSG_TYPE_LOST   7

ESP_EVENT_DEFINE_BASE(s_pan_test_probe_event);
enum { PAN_TEST_PROBE_EVT_RUN };

esp_err_t __real_esp_pan_connect(esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role);
esp_err_t __real_esp_pan_deinit(void);
esp_err_t __real_esp_pan_register_callback(esp_pan_cb_t callback);
esp_err_t __real_esp_bt_gap_set_cod(esp_bt_cod_t cod, esp_bt_cod_mode_t mode);
esp_err_t __real_esp_bt_hub_classic_scan_mode_set(esp_bt_hub_client_handle_t client, bool connectable,
                                                  esp_bt_hub_discoverable_t discoverable);
esp_err_t __real_esp_netif_dhcps_stop(esp_netif_t *esp_netif);
esp_err_t __real_esp_netif_dhcps_start(esp_netif_t *esp_netif);
esp_err_t __real_esp_netif_dhcps_option(esp_netif_t *esp_netif, esp_netif_dhcp_option_mode_t opt_op,
                                        esp_netif_dhcp_option_id_t opt_id, void *opt_val, uint32_t opt_len);
esp_err_t __real_esp_netif_napt_enable(esp_netif_t *esp_netif);
esp_err_t __real_esp_netif_napt_disable(esp_netif_t *esp_netif);
esp_err_t __real_esp_netif_get_dns_info(esp_netif_t *esp_netif, esp_netif_dns_type_t type, esp_netif_dns_info_t *dns);
struct pbuf *__real_esp_pbuf_allocate(esp_netif_t *esp_netif, void *buffer, size_t len, void *l2_buff);
void __real_esp_netif_destroy(esp_netif_t *esp_netif);
esp_err_t __real_esp_event_handler_register(esp_event_base_t event_base, int32_t event_id,
                                            esp_event_handler_t event_handler, void *event_handler_arg);
BaseType_t __real_xQueueGenericSend(QueueHandle_t queue, const void *const item, TickType_t ticks,
                                    const BaseType_t copy_position);

static void pan_netif_wrap_note(void)
{
    if (s_netif_wrap_done != NULL) {
        xSemaphoreGive(s_netif_wrap_done);
    }
}

esp_err_t __wrap_esp_pan_connect(esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role)
{
    if (!s_pan_connect_capture) {
        return __real_esp_pan_connect(remote_bda, local_role, peer_role);
    }
    s_pan_connect_mock.call_count++;
    if (remote_bda != NULL) {
        for (size_t i = 0; i < sizeof(esp_bd_addr_t); i++) {
            s_pan_connect_mock.remote_bda[i] = remote_bda[i];
        }
    }
    s_pan_connect_mock.local_role = local_role;
    s_pan_connect_mock.peer_role = peer_role;
    return ESP_OK;
}

esp_err_t __wrap_esp_bt_gap_set_cod(esp_bt_cod_t cod, esp_bt_cod_mode_t mode)
{
    if (s_gap_set_cod_failures > 0) {
        s_gap_set_cod_failures--;
        return ESP_FAIL;
    }
    return __real_esp_bt_gap_set_cod(cod, mode);
}

esp_err_t __wrap_esp_bt_hub_classic_scan_mode_set(esp_bt_hub_client_handle_t client, bool connectable,
                                                  esp_bt_hub_discoverable_t discoverable)
{
    if (s_scan_mode_failures > 0) {
        s_scan_mode_failures--;
        return ESP_FAIL;
    }
    return __real_esp_bt_hub_classic_scan_mode_set(client, connectable, discoverable);
}

static void pan_stack_cb(esp_pan_cb_event_t event, esp_pan_cb_param_t *param)
{
    if (s_pan_hold_init && (event == ESP_PAN_INIT_EVT || event == ESP_PAN_SET_ROLE_EVT)) {
        if (event == ESP_PAN_INIT_EVT) {
            s_pan_init_held++;
            if (s_pan_init_held_sem != NULL) {
                xSemaphoreGive(s_pan_init_held_sem);
            }
        } else {
            s_pan_set_role_held++;
        }
        return;
    }
    if (event == ESP_PAN_DEINIT_EVT && s_pan_hold_deinit && param != NULL) {
        s_pan_held_deinit_param = *param;
        s_pan_deinit_held = true;
        if (s_pan_deinit_held_sem != NULL) {
            xSemaphoreGive(s_pan_deinit_held_sem);
        }
        return;
    }
    if (event == ESP_PAN_DEINIT_EVT && s_pan_rewrite_need_init && param != NULL) {
        param->deinit.status = ESP_PAN_NEED_INIT;
        s_pan_need_init_rewrites++;
    }
    if (s_pan_registered_cb != NULL) {
        s_pan_registered_cb(event, param);
    }
}

esp_err_t __wrap_esp_pan_deinit(void)
{
    s_pan_deinit_calls++;
    if (s_pan_deinit_failures > 0) {
        s_pan_deinit_failures--;
        return ESP_FAIL;
    }
    return __real_esp_pan_deinit();
}

esp_err_t __wrap_esp_pan_register_callback(esp_pan_cb_t callback)
{
    s_pan_registered_cb = callback;
    return __real_esp_pan_register_callback(pan_stack_cb);
}

esp_err_t __wrap_esp_netif_dhcps_stop(esp_netif_t *esp_netif)
{
    esp_err_t ret = __real_esp_netif_dhcps_stop(esp_netif);
    s_dhcps_stop_calls++;
    pan_netif_wrap_note();
    return ret;
}

esp_err_t __wrap_esp_netif_dhcps_start(esp_netif_t *esp_netif)
{
    if (s_dhcps_start_failures > 0) {
        s_dhcps_start_failures--;
        s_dhcps_start_calls++;
        pan_netif_wrap_note();
        return ESP_FAIL;
    }
    esp_err_t ret = __real_esp_netif_dhcps_start(esp_netif);
    s_dhcps_start_calls++;
    pan_netif_wrap_note();
    return ret;
}

esp_err_t __wrap_esp_netif_dhcps_option(esp_netif_t *esp_netif, esp_netif_dhcp_option_mode_t opt_op,
                                        esp_netif_dhcp_option_id_t opt_id, void *opt_val, uint32_t opt_len)
{
    /* Only the init-time DNS offer commit is failed; the GET used by pan_nap_offer() passes through. */
    if (s_dhcps_option_failures > 0 && opt_op == ESP_NETIF_OP_SET && opt_id == ESP_NETIF_DOMAIN_NAME_SERVER) {
        s_dhcps_option_failures--;
        return ESP_FAIL;
    }
    return __real_esp_netif_dhcps_option(esp_netif, opt_op, opt_id, opt_val, opt_len);
}

esp_err_t __wrap_esp_netif_napt_enable(esp_netif_t *esp_netif)
{
    esp_err_t ret = __real_esp_netif_napt_enable(esp_netif);
    s_napt_enable_calls++;
    pan_netif_wrap_note();
    return ret;
}

esp_err_t __wrap_esp_netif_napt_disable(esp_netif_t *esp_netif)
{
    esp_err_t ret = __real_esp_netif_napt_disable(esp_netif);
    s_napt_disable_calls++;
    pan_netif_wrap_note();
    return ret;
}

esp_err_t __wrap_esp_netif_get_dns_info(esp_netif_t *esp_netif, esp_netif_dns_type_t type, esp_netif_dns_info_t *dns)
{
    if (s_dns_override_armed && esp_netif == s_dns_override_netif && type == ESP_NETIF_DNS_MAIN) {
        if (dns == NULL) {
            return ESP_ERR_ESP_NETIF_INVALID_PARAMS;
        }
        *dns = (esp_netif_dns_info_t) {0};
        if (s_dns_override_v6) {
            /* First 4 bytes are nonzero, so a union misread would surface a bogus nonzero IPv4. */
            dns->ip.type = ESP_IPADDR_TYPE_V6;
            dns->ip.u_addr.ip6.addr[0] = 0x20010db8;
            dns->ip.u_addr.ip6.addr[3] = 1;
        } else {
            dns->ip.type = ESP_IPADDR_TYPE_V4;
            dns->ip.u_addr.ip4.addr = s_dns_override_addr;
        }
        return ESP_OK;
    }
    return __real_esp_netif_get_dns_info(esp_netif, type, dns);
}

struct pbuf *__wrap_esp_pbuf_allocate(esp_netif_t *esp_netif, void *buffer, size_t len, void *l2_buff)
{
    s_rx_pbuf_allocs++;
    if (s_rx_pbuf_failures > 0) {
        s_rx_pbuf_failures--;
        return NULL;
    }
    struct pbuf *pbuf = __real_esp_pbuf_allocate(esp_netif, buffer, len, l2_buff);

    if (pbuf != NULL && s_rx_hold_armed && s_rx_held_pbuf == NULL) {
        pbuf_ref(pbuf);
        s_rx_held_pbuf = pbuf;
        if (s_rx_held_done != NULL) {
            xSemaphoreGive(s_rx_held_done);
        }
    }
    return pbuf;
}

void __wrap_esp_netif_destroy(esp_netif_t *esp_netif)
{
    __real_esp_netif_destroy(esp_netif);
    s_netif_destroy_calls++;
    if (s_rx_hold_armed && s_rx_destroy_done != NULL) {
        xSemaphoreGive(s_rx_destroy_done);
    }
}

esp_err_t __wrap_esp_event_handler_register(esp_event_base_t event_base, int32_t event_id,
                                            esp_event_handler_t event_handler, void *event_handler_arg)
{
    if (!s_uplink_reg_fail_armed || event_base != IP_EVENT) {
        return __real_esp_event_handler_register(event_base, event_id, event_handler, event_handler_arg);
    }
    s_uplink_reg_calls++;
    if (s_uplink_reg_calls > 1) {
        /* Fail only after the first uplink handler was armed and is pinned mid-callback. */
        xSemaphoreTake(s_uplink_straggler_hit, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS));
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = __real_esp_event_handler_register(event_base, event_id, event_handler, event_handler_arg);
    if (ret == ESP_OK && s_uplink_reg_uplink != NULL) {
        ip_event_got_ip_t event = {
            .esp_netif = s_uplink_reg_uplink,
        };
        esp_event_post(IP_EVENT, event_id, &event, sizeof(event), pdMS_TO_TICKS(1000));
    }
    return ret;
}

static void uplink_straggler_probe_handler(void *handler_arg, esp_event_base_t event_base,
                                           int32_t event_id, void *event_data)
{
    (void)handler_arg;
    (void)event_base;
    (void)event_id;
    (void)event_data;
    s_uplink_straggler_event_task = xTaskGetCurrentTaskHandle();
    xSemaphoreGive(s_uplink_straggler_probe_done);
}

BaseType_t __wrap_xQueueGenericSend(QueueHandle_t queue, const void *const item, TickType_t ticks,
                                    const BaseType_t copy_position)
{
    if (s_uplink_straggler_armed && item != NULL && xTaskGetCurrentTaskHandle() == s_uplink_straggler_event_task &&
        (*(const volatile int32_t *)item == PAN_UPLINK_MSG_TYPE_READY ||
         *(const volatile int32_t *)item == PAN_UPLINK_MSG_TYPE_LOST)) {
        /* Pins the event loop inside the uplink callback: in_flight stays 1 until released. */
        s_uplink_straggler_armed = false;
        s_uplink_straggler_hits++;
        xSemaphoreGive(s_uplink_straggler_hit);
        xSemaphoreTake(s_uplink_straggler_release, portMAX_DELAY);
    }
    if (s_producer_block_armed && xTaskGetCurrentTaskHandle() == s_producer_block_task) {
        /* Pins one enqueue producer between its producers_in_flight increment and its exit. */
        s_producer_block_armed = false;
        s_producer_block_hits++;
        xSemaphoreTake(s_producer_block_release, portMAX_DELAY);
    }
    return __real_xQueueGenericSend(queue, item, ticks, copy_position);
}

static void pan_rx_free_on_tcpip(void *ctx)
{
    pbuf_free((struct pbuf *)ctx);
}

static void pan_rx_release_held(void)
{
    struct pbuf *pbuf = s_rx_held_pbuf;

    s_rx_hold_armed = false;
    s_rx_held_pbuf = NULL;
    if (pbuf == NULL) {
        return;
    }
    TEST_ASSERT_EQUAL(ERR_OK, tcpip_callback_wait(pan_rx_free_on_tcpip, pbuf));
}

static void pan_rx_drain_sem(SemaphoreHandle_t sem)
{
    if (sem == NULL) {
        return;
    }
    while (xSemaphoreTake(sem, 0) == pdTRUE) {
    }
}

static void pan_rx_reset(void)
{
    pan_rx_release_held();
    if (s_rx_deinit_pending && s_rx_deinit_done != NULL) {
        xSemaphoreTake(s_rx_deinit_done, pdMS_TO_TICKS(ESP_BT_PAN_DEINIT_TIMEOUT_MS));
        s_rx_deinit_pending = false;
    }
    pan_rx_drain_sem(s_rx_held_done);
    pan_rx_drain_sem(s_rx_destroy_done);
}

static void pan_wrapper_reset(void)
{
    pan_rx_reset();
    s_pan_hold_init = false;
    s_pan_hold_deinit = false;
    s_pan_rewrite_need_init = false;
    s_pan_deinit_failures = 0;
    if (s_pan_deinit_held && s_pan_registered_cb != NULL) {
        esp_pan_cb_param_t param = s_pan_held_deinit_param;
        s_pan_deinit_held = false;
        s_pan_registered_cb(ESP_PAN_DEINIT_EVT, &param);
    }
    s_pan_deinit_held = false;
    s_pan_init_held = 0;
    s_pan_set_role_held = 0;
    s_pan_need_init_rewrites = 0;
    s_pan_deinit_calls = 0;
    pan_rx_drain_sem(s_pan_init_held_sem);
    pan_rx_drain_sem(s_pan_deinit_held_sem);
    s_pan_connect_capture = false;
    s_pan_registered_cb = NULL;
    s_gap_set_cod_failures = 0;
    s_scan_mode_failures = 0;
    s_rx_pbuf_failures = 0;
    s_rx_pbuf_allocs = 0;
    s_dns_override_armed = false;
    s_dns_override_v6 = false;
    s_dns_override_netif = NULL;
    s_dns_override_addr = 0;
    s_netif_destroy_calls = 0;
    s_dhcps_start_failures = 0;
    s_dhcps_option_failures = 0;
    s_producer_block_armed = false;
    s_producer_block_task = NULL;
    pan_rx_drain_sem(s_producer_block_release);
    s_uplink_reg_fail_armed = false;
    s_uplink_reg_uplink = NULL;
    s_uplink_reg_calls = 0;
    s_uplink_straggler_armed = false;
    s_uplink_straggler_hits = 0;
    s_uplink_straggler_event_task = NULL;
    pan_rx_drain_sem(s_uplink_straggler_hit);
    pan_rx_drain_sem(s_uplink_straggler_release);
    pan_rx_drain_sem(s_uplink_straggler_probe_done);
    if (s_gap_subscribed) {
        esp_bt_hub_gap_unsubscribe(s_gap_sub);
        s_gap_subscribed = false;
    }
}

static void pan_connect_mock_reset(void)
{
    s_pan_connect_mock.call_count = 0;
    s_pan_connect_mock.local_role = (esp_pan_role_t)0;
    s_pan_connect_mock.peer_role = (esp_pan_role_t)0;
    for (size_t i = 0; i < sizeof(esp_bd_addr_t); i++) {
        s_pan_connect_mock.remote_bda[i] = 0;
    }
}

TEST_CASE("roles - nine initiator and acceptor pairs: illegal pairs return "
          "INVALID_ARG and legal pairs call the stack once",
          "[esp_bt_pan]")
{
    static const pan_role_pair_case_t pairs[] = {
        {ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_PANU, 1},
        {ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_GN, 1},
        {ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP, 1},
        {ESP_PAN_ROLE_GN, ESP_PAN_ROLE_PANU, 1},
        {ESP_PAN_ROLE_GN, ESP_PAN_ROLE_GN, 0},
        {ESP_PAN_ROLE_GN, ESP_PAN_ROLE_NAP, 0},
        {ESP_PAN_ROLE_NAP, ESP_PAN_ROLE_PANU, 1},
        {ESP_PAN_ROLE_NAP, ESP_PAN_ROLE_GN, 0},
        {ESP_PAN_ROLE_NAP, ESP_PAN_ROLE_NAP, 0},
    };
    pan_test_context_t ctx = {0};
    esp_pan_role_t registered = (esp_pan_role_t)0;
    s_pan_connect_capture = true;
    hub_start();
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        if (i == 0 || pairs[i].local_role != registered) {
            if (i != 0) {
                TEST_ESP_OK(esp_bt_pan_deinit());
                TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
            }
            esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);
            config.pan_cfg.role = pairs[i].local_role;
            TEST_ESP_OK(esp_bt_pan_init(&config));
            TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
            registered = pairs[i].local_role;
        }
        esp_bd_addr_t remote_bda = {0x02, 0x11, 0x22, 0x33, 0x44, 0x10};
        remote_bda[5] = (uint8_t)(0x10 + i);
        pan_connect_mock_reset();
        esp_err_t ret = esp_bt_pan_connect(remote_bda, pairs[i].local_role, pairs[i].peer_role);
        if (pairs[i].submit) {
            TEST_ASSERT_EQUAL(ESP_OK, ret);
            TEST_ASSERT_EQUAL_INT(1, s_pan_connect_mock.call_count);
            TEST_ASSERT_EQUAL_UINT8_ARRAY(remote_bda, s_pan_connect_mock.remote_bda, sizeof(esp_bd_addr_t));
            TEST_ASSERT_EQUAL_INT((int)pairs[i].local_role, (int)s_pan_connect_mock.local_role);
            TEST_ASSERT_EQUAL_INT((int)pairs[i].peer_role, (int)s_pan_connect_mock.peer_role);
        } else {
            TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, ret);
            TEST_ASSERT_EQUAL_INT(0, s_pan_connect_mock.call_count);
        }
        TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    }
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    s_pan_connect_capture = false;
    hub_stop();
}

/**
 * @brief  Class of Device fields required after an asynchronous update
 */
typedef struct {
    uint32_t  service_bits;   /*!< Service-class bits that must all be set */
    uint32_t  service_clear;  /*!< Service-class bits that must all be clear */
    uint32_t  major;          /*!< Expected major device class */
    uint32_t  minor;          /*!< Expected minor device class */
} pan_cod_expect_t;

static bool pan_cod_wait(const pan_cod_expect_t *expect, esp_bt_cod_t *out)
{
    bool matched = false;

    *out = (esp_bt_cod_t) {0};
    for (int attempt = 0; attempt < PAN_COD_POLL_ATTEMPTS; attempt++) {
        esp_bt_cod_t cod = {0};

        if (esp_bt_gap_get_cod(&cod) == ESP_OK) {
            *out = cod;
            if ((cod.service & expect->service_bits) == expect->service_bits &&
                (cod.service & expect->service_clear) == 0 &&
                cod.major == expect->major && cod.minor == expect->minor) {
                matched = true;
                break;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(PAN_COD_POLL_PERIOD_MS));
    }
    return matched;
}

static void pan_route_shutdown(void);
static void pan_nap_test_reset(void);

void tearDown(void)
{
    esp_bt_hub_state_t hub_state = ESP_BT_HUB_STATE_STOPPED;
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;

    pan_wrapper_reset();
    pan_nap_test_reset();
    pan_route_shutdown();

    if (esp_bt_pan_get_state(&state) != ESP_OK || state != ESP_BT_PAN_STATE_UNINITIALIZED) {
        esp_bt_pan_deinit();
    }
    if (esp_bt_hub_state_get(&hub_state) != ESP_OK || hub_state == ESP_BT_HUB_STATE_STOPPED) {
        return;
    }
    if (hub_state == ESP_BT_HUB_STATE_RUNNING) {
        esp_bt_hub_stop();
    }
    esp_bt_hub_deinit();
}

TEST_CASE("class of device - PANU GN and NAP: Networking is added and other fields stay", "[esp_bt_pan]")
{
    const esp_pan_role_t roles[] = {
        ESP_PAN_ROLE_PANU,
        ESP_PAN_ROLE_GN,
        ESP_PAN_ROLE_NAP,
    };
    const uint32_t preserved_service = ESP_BT_COD_SRVC_RENDERING;
    const uint32_t major = ESP_BT_COD_MAJOR_DEV_PERIPHERAL;
    const uint32_t minor = ESP_BT_COD_MINOR_PERIPHERAL_KEYBOARD;
    const uint32_t service_field = ESP_BT_COD_SRVC_BIT_MASK >> ESP_BT_COD_SRVC_BIT_OFFSET;
    pan_cod_expect_t baseline = {
        .service_bits = preserved_service,
        .service_clear = ESP_BT_COD_SRVC_NETWORKING,
        .major = major,
        .minor = minor,
    };
    pan_cod_expect_t with_networking = {
        .service_bits = preserved_service | ESP_BT_COD_SRVC_NETWORKING,
        .service_clear = 0,
        .major = major,
        .minor = minor,
    };
    pan_cod_expect_t restored = {
        .service_bits = 0,
        .service_clear = service_field,
        .major = 0,
        .minor = 0,
    };
    esp_bt_cod_t cod = {0};
    esp_bt_cod_t observed = {0};

    hub_start();
    cod.major = major;
    cod.minor = minor;
    cod.service = preserved_service;
    TEST_ESP_OK(esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD));
    TEST_ASSERT_TRUE(pan_cod_wait(&baseline, &observed));
    TEST_ASSERT_EQUAL_UINT32(major, observed.major);
    TEST_ASSERT_EQUAL_UINT32(minor, observed.minor);
    TEST_ASSERT_EQUAL_HEX32(preserved_service, observed.service & preserved_service);
    TEST_ASSERT_EQUAL_HEX32(0, observed.service & ESP_BT_COD_SRVC_NETWORKING);

    for (size_t i = 0; i < sizeof(roles) / sizeof(roles[0]); i++) {
        pan_test_context_t ctx = {0};
        esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

        config.pan_cfg.role = roles[i];
        TEST_ESP_OK(esp_bt_pan_init(&config));
        TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
        TEST_ASSERT_TRUE(pan_cod_wait(&with_networking, &observed));
        TEST_ASSERT_EQUAL_UINT32(major, observed.major);
        TEST_ASSERT_EQUAL_UINT32(minor, observed.minor);
        TEST_ASSERT_EQUAL_HEX32(preserved_service, observed.service & preserved_service);
        TEST_ASSERT_EQUAL_HEX32(ESP_BT_COD_SRVC_NETWORKING, observed.service & ESP_BT_COD_SRVC_NETWORKING);
        TEST_ESP_OK(esp_bt_pan_deinit());
        TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
        TEST_ASSERT_TRUE(pan_cod_wait(&with_networking, &observed));
        TEST_ASSERT_EQUAL_HEX32(ESP_BT_COD_SRVC_NETWORKING, observed.service & ESP_BT_COD_SRVC_NETWORKING);
        TEST_ASSERT_EQUAL_HEX32(preserved_service, observed.service & preserved_service);
        TEST_ASSERT_EQUAL_UINT32(major, observed.major);
        TEST_ASSERT_EQUAL_UINT32(minor, observed.minor);
    }
    cod = (esp_bt_cod_t) {0};
    TEST_ESP_OK(esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD));
    TEST_ASSERT_TRUE(pan_cod_wait(&restored, &observed));
    TEST_ASSERT_EQUAL_HEX32(0, observed.service);
    TEST_ASSERT_EQUAL_UINT32(0, observed.major);
    TEST_ASSERT_EQUAL_UINT32(0, observed.minor);
    hub_stop();
}

/**
 * @brief  Observation from the BTC task during one page-timeout callback
 */
typedef struct {
    SemaphoreHandle_t  done;           /*!< Given when the page-timeout callback returns */
    TaskHandle_t       callback_task;  /*!< Task that ran the callback */
    esp_err_t          deinit_result;  /*!< Deinit result when the callback calls it */
    bool               call_deinit;    /*!< True to call deinit inside the callback */
    bool               saw_event;      /*!< True after the page-timeout event arrives */
} pan_btc_probe_t;

static void pan_btc_gap_cb(uint32_t event, void *param, void *user_ctx)
{
    pan_btc_probe_t *ctx = (pan_btc_probe_t *)user_ctx;

    (void)param;
    if (ctx == NULL || event != (uint32_t)ESP_BT_GAP_GET_PAGE_TO_EVT) {
        return;
    }
    ctx->callback_task = xTaskGetCurrentTaskHandle();
    ctx->saw_event = true;
    if (ctx->call_deinit) {
        ctx->deinit_result = esp_bt_pan_deinit();
    }
    xSemaphoreGive(ctx->done);
}

static void pan_btc_probe_open(pan_btc_probe_t *ctx, bool call_deinit)
{
    *ctx = (pan_btc_probe_t) {
        .done = xSemaphoreCreateBinary(),
        .deinit_result = ESP_FAIL,
        .call_deinit = call_deinit,
    };
    TEST_ASSERT_NOT_NULL(ctx->done);
    TEST_ESP_OK(esp_bt_hub_gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_CLASSIC, pan_btc_gap_cb, ctx, &s_gap_sub));
    s_gap_subscribed = true;
}

static void pan_btc_probe_wait(const pan_btc_probe_t *ctx)
{
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ctx->done, pdMS_TO_TICKS(PAN_BTC_PROBE_TIMEOUT_MS)));
    TEST_ASSERT_TRUE(ctx->saw_event);
    TEST_ASSERT_NOT_NULL(ctx->callback_task);
    TEST_ASSERT_NOT_EQUAL(xTaskGetCurrentTaskHandle(), ctx->callback_task);
}

static void pan_btc_probe_close(pan_btc_probe_t *ctx)
{
    if (s_gap_subscribed) {
        TEST_ESP_OK(esp_bt_hub_gap_unsubscribe(s_gap_sub));
        s_gap_subscribed = false;
    }
    vSemaphoreDelete(ctx->done);
    ctx->done = NULL;
}

TEST_CASE("callback - GAP call on BTC while role ready: deinit is rejected", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    pan_btc_probe_t probe = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    config.deinit_timeout_ms = PAN_BTC_REJECT_DEINIT_TIMEOUT_MS;
    hub_start();
    pan_btc_probe_open(&probe, true);
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_gap_get_page_timeout());
    pan_btc_probe_wait(&probe);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, probe.deinit_result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_btc_probe_close(&probe);
    hub_stop();
}

TEST_CASE("lifecycle - stale BTC handle after role fault: deinit recovers to UNINITIALIZED", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    pan_btc_probe_t probe = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    hub_start();
    pan_btc_probe_open(&probe, true);
    s_gap_set_cod_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(0, s_gap_set_cod_failures);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ESP_OK(esp_bt_gap_get_page_timeout());
    pan_btc_probe_wait(&probe);
    TEST_ASSERT_EQUAL(ESP_OK, probe.deinit_result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    s_gap_set_cod_failures = 0;
    pan_btc_probe_close(&probe);
    hub_stop();
}

TEST_CASE("lifecycle - GN scan-mode failure: FAULT is raised and deinit recovers to UNINITIALIZED", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    hub_start();
    s_scan_mode_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(0, s_scan_mode_failures);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(0, ctx.ready_count);
    TEST_ASSERT_EQUAL_INT(1, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
}

TEST_CASE("lifecycle - PANU scan-mode failure armed: submission is skipped and READY is reached", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    hub_start();
    s_scan_mode_failures = 1;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.ready_count);
    TEST_ASSERT_EQUAL_INT(0, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(1, s_scan_mode_failures);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    s_scan_mode_failures = 0;
    hub_stop();
}

/**
 * @brief  Init call executed on a helper task
 */
typedef struct {
    esp_bt_pan_config_t  config;  /*!< Init configuration */
    esp_err_t            result;  /*!< Init result */
    SemaphoreHandle_t    done;    /*!< Given when init returns */
} pan_init_job_t;

/**
 * @brief  Stack callback executed on a helper task
 */
typedef struct {
    esp_pan_cb_event_t  event;  /*!< Callback event */
    esp_pan_cb_param_t  param;  /*!< Callback parameter */
    SemaphoreHandle_t   done;   /*!< Given when the callback returns */
} pan_callback_job_t;

/**
 * @brief  Deinit call executed on a helper task
 */
typedef struct {
    esp_err_t          result;  /*!< Deinit result */
    SemaphoreHandle_t  done;    /*!< Given when deinit returns */
} pan_deinit_job_t;

static void pan_fault_sems_create(void)
{
    if (s_pan_init_held_sem == NULL) {
        s_pan_init_held_sem = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_pan_init_held_sem);
    }
    if (s_pan_deinit_held_sem == NULL) {
        s_pan_deinit_held_sem = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_pan_deinit_held_sem);
    }
}

static void pan_init_job_task(void *arg)
{
    pan_init_job_t *job = (pan_init_job_t *)arg;

    job->result = esp_bt_pan_init(&job->config);
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static pan_callback_job_t s_pan_callback_job;
static TaskHandle_t s_pan_callback_job_task;

/* A one-shot task that runs an injected stack callback leaves its handle behind in the component
 * as the BTC-context identity; once that task is deleted, a newer task reusing its memory is
 * mistaken for that context. Keep the injector long-lived so its handle is never stale. */
static void pan_callback_job_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_pan_registered_cb(s_pan_callback_job.event, &s_pan_callback_job.param);
        xSemaphoreGive(s_pan_callback_job.done);
    }
}

static void pan_callback_job_submit(esp_pan_cb_event_t event, esp_pan_cb_param_t *param)
{
    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    if (s_pan_callback_job_task == NULL) {
        s_pan_callback_job.done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_pan_callback_job.done);
        TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_callback_job_task, "pan_cb_job", PAN_FAULT_TASK_STACK,
                                              NULL, PAN_FAULT_TASK_PRIO, &s_pan_callback_job_task));
    }
    s_pan_callback_job.event = event;
    s_pan_callback_job.param = *param;
    pan_rx_drain_sem(s_pan_callback_job.done);
    xTaskNotifyGive(s_pan_callback_job_task);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_callback_job.done, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
}

static void pan_deinit_job_task(void *arg)
{
    pan_deinit_job_t *job = (pan_deinit_job_t *)arg;

    job->result = esp_bt_pan_deinit();
    xSemaphoreGive(job->done);
    vTaskDelete(NULL);
}

static void pan_fault_release_holds(void)
{
    s_pan_hold_init = false;
    s_pan_hold_deinit = false;
    s_pan_rewrite_need_init = false;
    s_pan_deinit_failures = 0;
}

static void pan_forward_held_deinit(void)
{
    esp_pan_cb_param_t param;
    bool held;

    s_pan_hold_deinit = false;
    held = s_pan_deinit_held;
    param = s_pan_held_deinit_param;
    s_pan_deinit_held = false;
    if (held && s_pan_registered_cb != NULL) {
        s_pan_registered_cb(ESP_PAN_DEINIT_EVT, &param);
    }
}

static void pan_fault_timeout_init(pan_test_context_t *ctx)
{
    pan_init_job_t job = {0};
    int held;

    pan_fault_sems_create();
    pan_rx_drain_sem(s_pan_init_held_sem);
    s_pan_hold_init = true;
    s_pan_hold_deinit = false;
    s_pan_rewrite_need_init = false;
    s_pan_deinit_failures = 0;
    s_pan_init_held = 0;
    s_pan_set_role_held = 0;
    s_pan_deinit_calls = 0;
    s_pan_need_init_rewrites = 0;
    job.config = pan_config_make(ctx, ESP_BT_PAN_NETIF_NONE);
    job.config.init_timeout_ms = PAN_FAULT_INIT_TIMEOUT_MS;
    job.config.deinit_timeout_ms = PAN_FAULT_DEINIT_TIMEOUT_MS;
    job.result = ESP_FAIL;
    job.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(job.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_init_job_task, "pan_init_job", PAN_FAULT_TASK_STACK, &job,
                                          PAN_FAULT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_init_held_sem, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
    held = s_pan_init_held;
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, held);
    TEST_ASSERT_EQUAL_INT(0, ctx->ready_count);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_INIT_SUBMITTED, pan_state());
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(job.done, pdMS_TO_TICKS(PAN_FAULT_DONE_WAIT_MS)));
    vSemaphoreDelete(job.done);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, job.result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(0, ctx->ready_count);
    TEST_ASSERT_EQUAL_INT(0, s_pan_deinit_calls);
}

static void pan_deliver_callback(esp_pan_cb_event_t event, esp_pan_status_t status, esp_pan_role_mask_t role)
{
    esp_pan_cb_param_t param = {0};

    if (event == ESP_PAN_INIT_EVT) {
        param.init.status = status;
    } else if (event == ESP_PAN_SET_ROLE_EVT) {
        param.set_role.status = status;
        param.set_role.role = role;
    } else {
        param.deinit.status = status;
    }
    pan_callback_job_submit(event, &param);
}

static void pan_fault_reinit(pan_test_context_t *ctx)
{
    esp_bt_pan_config_t config;

    pan_fault_release_holds();
    ctx->ready_count = 0;
    ctx->stopped_count = 0;
    ctx->fault_count = 0;
    config = pan_config_make(ctx, ESP_BT_PAN_NETIF_NONE);
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx->ready_count);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx->stopped_count);
}

TEST_CASE("lifecycle - init timeout then explicit deinit: UNINITIALIZED and reinit succeed", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    int held;

    hub_start();
    pan_fault_timeout_init(&ctx);
    held = s_pan_init_held;
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, held);
    TEST_ASSERT_EQUAL_INT(0, ctx.ready_count);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_DEINIT_SUBMITTED, ctx.stopped_state);
    pan_fault_reinit(&ctx);
    hub_stop();
}

TEST_CASE("lifecycle - late init after timeout: FAULT stays and one deinit releases", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};

    hub_start();
    pan_fault_timeout_init(&ctx);
    pan_deliver_callback(ESP_PAN_INIT_EVT, ESP_PAN_SUCCESS, ESP_PAN_ROLE_PANU);
    pan_deliver_callback(ESP_PAN_SET_ROLE_EVT, ESP_PAN_SUCCESS, ESP_PAN_ROLE_PANU);
    pan_deliver_callback(ESP_PAN_INIT_EVT, ESP_PAN_FAILURE, ESP_PAN_ROLE_PANU);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(0, ctx.ready_count);
    TEST_ASSERT_EQUAL_INT(0, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(0, s_pan_deinit_calls);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(0, ctx.ready_count);
    TEST_ASSERT_EQUAL_INT(0, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_fault_reinit(&ctx);
    hub_stop();
}

TEST_CASE("lifecycle - deinit reports NEED_INIT: timeout recovery reaches UNINITIALIZED", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};

    hub_start();
    pan_fault_timeout_init(&ctx);
    s_pan_rewrite_need_init = true;
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(1, s_pan_need_init_rewrites);
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    s_pan_rewrite_need_init = false;
    pan_fault_reinit(&ctx);
    hub_stop();
}

TEST_CASE("lifecycle - stale init during deinit: completion waits for DEINIT", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    pan_deinit_job_t job = {
        .result = ESP_FAIL,
        .done = NULL,
    };

    hub_start();
    pan_fault_timeout_init(&ctx);
    pan_fault_sems_create();
    pan_rx_drain_sem(s_pan_deinit_held_sem);
    s_pan_deinit_held = false;
    s_pan_hold_deinit = true;
    job.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(job.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_deinit_job_task, "pan_deinit_job", PAN_FAULT_TASK_STACK, &job,
                                          PAN_FAULT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_deinit_held_sem, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_DEINIT_SUBMITTED, pan_state());
    pan_deliver_callback(ESP_PAN_INIT_EVT, ESP_PAN_SUCCESS, ESP_PAN_ROLE_PANU);
    pan_deliver_callback(ESP_PAN_SET_ROLE_EVT, ESP_PAN_SUCCESS, ESP_PAN_ROLE_PANU);
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(job.done, pdMS_TO_TICKS(PAN_FAULT_STALE_PROBE_MS)));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_DEINIT_SUBMITTED, pan_state());
    TEST_ASSERT_EQUAL_INT(0, ctx.ready_count);
    pan_forward_held_deinit();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(job.done, pdMS_TO_TICKS(PAN_FAULT_DEINIT_TIMEOUT_MS)));
    vSemaphoreDelete(job.done);
    TEST_ASSERT_EQUAL(ESP_OK, job.result);
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_fault_reinit(&ctx);
    hub_stop();
}

TEST_CASE("lifecycle - deinit submit failure: FAULT stays retryable", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};

    hub_start();
    pan_fault_timeout_init(&ctx);
    s_pan_deinit_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(0, s_pan_deinit_failures);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(2, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_fault_reinit(&ctx);
    hub_stop();
}

/**
 * @brief  Events observed while post-STOPPED stragglers are injected
 */
typedef struct {
    int  inject_closes;      /*!< CLOSE stragglers injected inside the STOPPED callback */
    int  inject_data_count;  /*!< DATA_IND stragglers injected inside the STOPPED callback */
    int  ready;              /*!< READY events received */
    int  stopped;            /*!< STOPPED events received */
    int  closed;             /*!< LINK_CLOSED events received after STOPPED */
    int  rx_dropped;         /*!< RX_DROPPED events received after STOPPED */
    int  fault;              /*!< FAULT events received after STOPPED */
} pan_straggler_ctx_t;

static pan_straggler_ctx_t s_pan_straggler;

static void pan_straggler_param_fill(esp_pan_cb_param_t *param, esp_pan_cb_event_t event)
{
    static uint8_t payload[16];
    static const uint8_t dst[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    static const uint8_t src[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9A};

    *param = (esp_pan_cb_param_t) {0};
    if (event == ESP_PAN_CLOSE_EVT) {
        param->close.handle = PAN_ROUTE_LINK_HANDLE;
        return;
    }
    param->data_ind.handle = PAN_ROUTE_LINK_HANDLE;
    param->data_ind.protocol = PAN_RX_ETHERTYPE;
    param->data_ind.len = sizeof(payload);
    param->data_ind.data = payload;
    for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
        param->data_ind.dst[i] = dst[i];
        param->data_ind.src[i] = src[i];
    }
}

/* Runs on the PAN worker inside the STOPPED callback; must not assert or block. */
static void pan_straggler_inject(esp_pan_cb_event_t event)
{
    esp_pan_cb_param_t param;

    pan_straggler_param_fill(&param, event);
    if (s_pan_registered_cb != NULL) {
        s_pan_registered_cb(event, &param);
    }
}

/* Runs on the long-lived injector task so the stale callback-task handle is not the test task,
 * which would make the next esp_bt_pan_init() look like a lifecycle call from a BTC callback. */
static void pan_straggler_inject_after_teardown(esp_pan_cb_event_t event)
{
    esp_pan_cb_param_t param;

    pan_straggler_param_fill(&param, event);
    pan_callback_job_submit(event, &param);
}

static void pan_straggler_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    (void)data;
    pan_straggler_ctx_t *ctx = (pan_straggler_ctx_t *)user_ctx;
    if (event == ESP_BT_PAN_EVENT_READY) {
        ctx->ready++;
    } else if (event == ESP_BT_PAN_EVENT_STOPPED) {
        ctx->stopped++;
        /* Stragglers ride the BTC-to-worker window that is still open at STOPPED time. */
        for (int i = 0; i < ctx->inject_closes; i++) {
            pan_straggler_inject(ESP_PAN_CLOSE_EVT);
        }
        for (int i = 0; i < ctx->inject_data_count; i++) {
            pan_straggler_inject(ESP_PAN_DATA_IND_EVT);
        }
    } else if (event == ESP_BT_PAN_EVENT_LINK_CLOSED) {
        ctx->closed++;
    } else if (event == ESP_BT_PAN_EVENT_RX_DROPPED) {
        ctx->rx_dropped++;
    } else if (event == ESP_BT_PAN_EVENT_FAULT) {
        ctx->fault++;
    }
}

static void pan_straggler_begin(int inject_closes, int inject_data_count)
{
    s_pan_straggler = (pan_straggler_ctx_t) {0};
    s_pan_straggler.inject_closes = inject_closes;
    s_pan_straggler.inject_data_count = inject_data_count;
}

static void pan_straggler_generation(void)
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    config.netif.mode = ESP_BT_PAN_NETIF_NONE;
    config.event_cb = pan_straggler_event_cb;
    config.event_user_ctx = &s_pan_straggler;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
}

TEST_CASE("lifecycle - straggler close and data after STOPPED: no event is delivered and reinit stays clean",
          "[esp_bt_pan]")
{
    hub_start();
    pan_straggler_begin(1, 1);
    pan_straggler_generation();
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.ready);
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.closed);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.fault);

    /* A straggler arriving after the runtime was destroyed must be dropped the same way. */
    pan_straggler_inject_after_teardown(ESP_PAN_CLOSE_EVT);
    pan_straggler_inject_after_teardown(ESP_PAN_DATA_IND_EVT);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.closed);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);

    /* Reinit must not inherit the stragglers: exactly one more READY and STOPPED. */
    pan_straggler_generation();
    TEST_ASSERT_EQUAL_INT(2, s_pan_straggler.ready);
    TEST_ASSERT_EQUAL_INT(2, s_pan_straggler.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.closed);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.fault);
    hub_stop();
}

TEST_CASE("lifecycle - control queue overflow straggler after STOPPED: no FAULT is raised", "[esp_bt_pan]")
{
    hub_start();
    pan_straggler_begin(ESP_BT_PAN_EVENT_QUEUE_SIZE + 1, 0);
    pan_straggler_generation();
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.ready);
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.closed);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.fault);
    hub_stop();
}

TEST_CASE("lifecycle - GN fault STOPPED window: queued stragglers stay silent and deinit recovers to UNINITIALIZED",
          "[esp_bt_pan]")
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    config.netif.mode = ESP_BT_PAN_NETIF_NONE;
    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    config.event_cb = pan_straggler_event_cb;
    config.event_user_ctx = &s_pan_straggler;
    hub_start();
    /* Poison the still-running fault window: one control-queue overflow CLOSE past capacity and
     * enough DATA_IND past the RX pool to arm the drop notification, all inside the STOPPED
     * callback that the faulty init reports before its deferred deinit. */
    pan_straggler_begin(ESP_BT_PAN_EVENT_QUEUE_SIZE + 1, ESP_BT_PAN_RX_POOL_SIZE + 1);
    s_scan_mode_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(0, s_scan_mode_failures);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.fault);
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_straggler.rx_dropped);
    TEST_ASSERT_EQUAL_INT(1, s_pan_straggler.fault);
    s_scan_mode_failures = 0;
    hub_stop();
}

/**
 * @brief  Events observed while a ROLE_READY control-queue overflow is injected
 */
typedef struct {
    SemaphoreHandle_t   done;           /*!< Given for LINK_OPENED, FAULT, and LINK_CLOSED */
    int                 ready;          /*!< READY events received */
    int                 stopped;        /*!< STOPPED events received */
    int                 fault;          /*!< FAULT events received */
    int                 opened;         /*!< LINK_OPENED events received */
    int                 closed;         /*!< LINK_CLOSED events received */
    esp_bt_pan_state_t  stopped_state;  /*!< State observed inside STOPPED */
} pan_overflow_ctx_t;

static pan_overflow_ctx_t s_pan_overflow;

/* Runs on the PAN worker inside an application callback; must not assert or block. */
static void pan_overflow_flood(void)
{
    esp_pan_cb_param_t param = {0};

    param.cong.handle = PAN_ROUTE_LINK_HANDLE;
    param.cong.cong = true;
    for (int i = 0; i < ESP_BT_PAN_EVENT_QUEUE_SIZE + 1; i++) {
        if (s_pan_registered_cb != NULL) {
            s_pan_registered_cb(ESP_PAN_CONG_EVT, &param);
        }
    }
}

static void pan_overflow_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    pan_overflow_ctx_t *ctx = (pan_overflow_ctx_t *)user_ctx;

    (void)data;
    if (event == ESP_BT_PAN_EVENT_READY) {
        ctx->ready++;
    } else if (event == ESP_BT_PAN_EVENT_STOPPED) {
        ctx->stopped++;
        esp_bt_pan_get_state(&ctx->stopped_state);
    } else if (event == ESP_BT_PAN_EVENT_LINK_OPENED) {
        /* The worker is busy inside this callback, so the flood fills the queue before it can drain. */
        ctx->opened++;
        pan_overflow_flood();
        xSemaphoreGive(ctx->done);
    } else if (event == ESP_BT_PAN_EVENT_FAULT) {
        /* The CLOSE must pass in the FAULT window; the following flood re-arms the overflow gate. */
        ctx->fault++;
        esp_pan_cb_param_t param = {0};
        param.close.handle = PAN_ROUTE_LINK_HANDLE;
        if (s_pan_registered_cb != NULL) {
            s_pan_registered_cb(ESP_PAN_CLOSE_EVT, &param);
        }
        pan_overflow_flood();
        xSemaphoreGive(ctx->done);
    } else if (event == ESP_BT_PAN_EVENT_LINK_CLOSED) {
        ctx->closed++;
        xSemaphoreGive(ctx->done);
    }
}

TEST_CASE("runtime - ROLE_READY control overflow with held lease: one FAULT, CLOSE delivered, "
          "deinit recovers to UNINITIALIZED",
          "[esp_bt_pan]")
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    esp_bt_pan_netif_lease_t lease = {0};
    esp_pan_cb_param_t open = {0};
    static const uint8_t peer_bda[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9A};

    s_pan_overflow = (pan_overflow_ctx_t) {
        .done = xSemaphoreCreateCounting(10, 0),
    };
    TEST_ASSERT_NOT_NULL(s_pan_overflow.done);
    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    config.netif.mode = ESP_BT_PAN_NETIF_GN;
    config.event_cb = pan_overflow_event_cb;
    config.event_user_ctx = &s_pan_overflow;
    s_pan_deinit_calls = 0;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.ready);
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&lease));

    open.open.status = ESP_PAN_SUCCESS;
    open.open.handle = PAN_ROUTE_LINK_HANDLE;
    open.open.local_role = ESP_PAN_ROLE_GN;
    open.open.peer_role = ESP_PAN_ROLE_PANU;
    for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
        open.open.remote_bda[i] = peer_bda[i];
    }
    pan_callback_job_submit(ESP_PAN_OPEN_EVT, &open);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_overflow.done, pdMS_TO_TICKS(PAN_FAULT_DONE_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.opened);

    /* The overflow is observed after the flood drains: one runtime FAULT and no scheduled cleanup. */
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_overflow.done, pdMS_TO_TICKS(PAN_FAULT_DONE_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.fault);
    TEST_ASSERT_EQUAL_INT(0, s_pan_overflow.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());

    /* The second flood rides the FAULT callback: no repeat FAULT, and the held link's CLOSE passes. */
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_overflow.done, pdMS_TO_TICKS(PAN_FAULT_DONE_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.closed);
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.fault);
    TEST_ASSERT_EQUAL_INT(0, s_pan_overflow.stopped);
    TEST_ASSERT_EQUAL_INT(0, s_pan_deinit_calls);

    TEST_ESP_OK(esp_bt_pan_netif_lease_release(&lease));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    TEST_ASSERT_EQUAL_INT(1, s_pan_overflow.stopped);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_DEINIT_SUBMITTED, s_pan_overflow.stopped_state);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());

    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
    vSemaphoreDelete(s_pan_overflow.done);
}

/**
 * @brief  Link events observed while route priority is under test
 */
typedef struct {
    SemaphoreHandle_t  done;              /*!< Given when an open, close, or RX-drop event arrives */
    int                opened;            /*!< LINK_OPENED events received */
    int                open_failed;       /*!< LINK_OPEN_FAILED events received */
    int                closed;            /*!< LINK_CLOSED events received */
    int                rx_dropped;        /*!< RX_DROPPED events received */
    int                fault;             /*!< FAULT events received */
    uint16_t           handle;            /*!< Handle from the latest open event */
    esp_err_t          open_status;       /*!< Status from the latest open event */
    esp_pan_role_t     local_role;        /*!< Local role from the latest open event */
    esp_pan_role_t     peer_role;         /*!< Peer role from the latest open event */
    esp_bd_addr_t      remote_bda;        /*!< Peer address from the latest open event */
    uint16_t           close_handle;      /*!< Handle from the latest close event */
    esp_pan_role_t     close_local_role;  /*!< Local role from the latest close event */
    esp_pan_role_t     close_peer_role;   /*!< Peer role from the latest close event */
    esp_bd_addr_t      close_remote_bda;  /*!< Peer address from the latest close event */
    uint32_t           drop_total;        /*!< Dropped RX count from the latest RX-drop event */
} pan_route_wait_t;

static esp_netif_t *s_route_peers[PAN_ROUTE_PEER_SLOTS];
static esp_bt_pan_netif_lease_t s_route_lease;
static pan_route_wait_t s_route_wait;
static esp_pan_cb_param_t s_route_invoke_param;
static esp_pan_cb_event_t s_route_invoke_event;
static SemaphoreHandle_t s_route_invoke_done;
static int s_route_driver_handle;
static bool s_route_lease_held;
static bool s_route_stack_ready;

static esp_err_t pan_route_transmit(void *handle, void *buffer, size_t length)
{
    return ESP_OK;
}

static void pan_route_peer_track(esp_netif_t *netif)
{
    for (int i = 0; i < PAN_ROUTE_PEER_SLOTS; i++) {
        if (s_route_peers[i] == NULL) {
            s_route_peers[i] = netif;
            return;
        }
    }
    TEST_FAIL_MESSAGE("PAN route peer table is full");
}

static void pan_route_peers_destroy(void)
{
    for (int i = 0; i < PAN_ROUTE_PEER_SLOTS; i++) {
        if (s_route_peers[i] != NULL) {
            esp_netif_destroy(s_route_peers[i]);
            s_route_peers[i] = NULL;
        }
    }
}

/* esp_netif_set_dns_info() writes the lwip global DNS servers, and a fresh uplink netif reads them
 * back through esp_netif_get_dns_info(). Clear them while the TCP/IP stack is still up so one
 * test's uplink DNS is not offered as another test's uplink DNS. */
static void pan_dns_clear_on_tcpip(void *ctx)
{
    (void)ctx;
    dns_setserver(ESP_NETIF_DNS_MAIN, NULL);
    dns_setserver(ESP_NETIF_DNS_BACKUP, NULL);
}

static void pan_route_wait_reset(void)
{
    SemaphoreHandle_t done = s_route_wait.done;

    s_route_wait = (pan_route_wait_t) {
        .done = done,
        .open_status = ESP_FAIL,
    };
    while (done != NULL && xSemaphoreTake(done, 0) == pdTRUE) {
    }
}

static void pan_route_shutdown(void)
{
    esp_bt_pan_state_t state = ESP_BT_PAN_STATE_UNINITIALIZED;

    if (s_route_lease_held) {
        esp_bt_pan_netif_lease_release(&s_route_lease);
        s_route_lease_held = false;
    }
    if (esp_bt_pan_get_state(&state) != ESP_OK || state != ESP_BT_PAN_STATE_UNINITIALIZED) {
        esp_bt_pan_deinit();
    }
    pan_route_peers_destroy();
    if (s_route_wait.done != NULL) {
        vSemaphoreDelete(s_route_wait.done);
        s_route_wait.done = NULL;
    }
    /* s_route_invoke_done stays: the injector task is long-lived and keeps using it. */
    pan_route_wait_reset();
    if (s_route_stack_ready) {
        (void)tcpip_callback_wait(pan_dns_clear_on_tcpip, NULL);
        esp_event_loop_delete_default();
        esp_netif_deinit();
        s_route_stack_ready = false;
    }
}

static void pan_route_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    pan_route_wait_t *wait = (pan_route_wait_t *)user_ctx;

    if (wait == NULL || data == NULL || wait->done == NULL) {
        return;
    }
    if (event == ESP_BT_PAN_EVENT_LINK_OPENED) {
        wait->opened++;
        wait->handle = data->handle;
        wait->open_status = data->status;
        wait->local_role = data->local_role;
        wait->peer_role = data->peer_role;
        for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
            wait->remote_bda[i] = data->remote_bda[i];
        }
        xSemaphoreGive(wait->done);
    } else if (event == ESP_BT_PAN_EVENT_LINK_OPEN_FAILED) {
        wait->open_failed++;
        wait->handle = data->handle;
        wait->open_status = data->status;
        wait->local_role = data->local_role;
        wait->peer_role = data->peer_role;
        for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
            wait->remote_bda[i] = data->remote_bda[i];
        }
        xSemaphoreGive(wait->done);
    } else if (event == ESP_BT_PAN_EVENT_LINK_CLOSED) {
        wait->closed++;
        wait->close_handle = data->handle;
        wait->close_local_role = data->local_role;
        wait->close_peer_role = data->peer_role;
        for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
            wait->close_remote_bda[i] = data->remote_bda[i];
        }
        xSemaphoreGive(wait->done);
    } else if (event == ESP_BT_PAN_EVENT_RX_DROPPED) {
        wait->rx_dropped++;
        wait->drop_total = data->dropped_rx_packets;
        xSemaphoreGive(wait->done);
    } else if (event == ESP_BT_PAN_EVENT_FAULT) {
        wait->fault++;
    }
}

static TaskHandle_t s_route_invoke_task_handle;

/* Long-lived for the same reason as pan_callback_job_task: a deleted injector task's handle must
 * not linger in the component as a stale BTC-context identity. */
static void pan_route_invoke_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_pan_registered_cb(s_route_invoke_event, &s_route_invoke_param);
        xSemaphoreGive(s_route_invoke_done);
    }
}

static void pan_route_invoke_run(void)
{
    if (s_route_invoke_done == NULL) {
        s_route_invoke_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_route_invoke_done);
    }
    if (s_route_invoke_task_handle == NULL) {
        TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_route_invoke_task, "pan_route_inj", PAN_ROUTE_INJECT_STACK,
                                              NULL, PAN_ROUTE_INJECT_PRIO, &s_route_invoke_task_handle));
    }
    pan_rx_drain_sem(s_route_invoke_done);
    xTaskNotifyGive(s_route_invoke_task_handle);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_route_invoke_done, pdMS_TO_TICKS(PAN_ROUTE_EVENT_WAIT_MS)));
}

static void pan_route_inject(esp_pan_cb_event_t event, uint16_t handle)
{
    static const uint8_t peer_bda[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9A};

    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    s_route_invoke_param = (esp_pan_cb_param_t) {0};
    s_route_invoke_event = event;
    if (event == ESP_PAN_OPEN_EVT) {
        s_route_invoke_param.open.status = ESP_PAN_SUCCESS;
        s_route_invoke_param.open.handle = handle;
        s_route_invoke_param.open.local_role = ESP_PAN_ROLE_PANU;
        s_route_invoke_param.open.peer_role = ESP_PAN_ROLE_NAP;
        for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
            s_route_invoke_param.open.remote_bda[i] = peer_bda[i];
        }
    } else {
        s_route_invoke_param.close.handle = handle;
    }
    pan_route_invoke_run();
}

static void pan_route_inject_open_status(uint16_t handle, esp_pan_status_t status,
                                         esp_pan_role_t local_role, esp_pan_role_t peer_role,
                                         const esp_bd_addr_t peer_bda)
{
    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    s_route_invoke_param = (esp_pan_cb_param_t) {0};
    s_route_invoke_event = ESP_PAN_OPEN_EVT;
    s_route_invoke_param.open.status = status;
    s_route_invoke_param.open.handle = handle;
    s_route_invoke_param.open.local_role = local_role;
    s_route_invoke_param.open.peer_role = peer_role;
    for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
        s_route_invoke_param.open.remote_bda[i] = peer_bda[i];
    }
    pan_route_invoke_run();
}

static void pan_route_wait_event(void)
{
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_route_wait.done, pdMS_TO_TICKS(PAN_ROUTE_EVENT_WAIT_MS)));
}

static void pan_route_assert_default(esp_netif_t *expected)
{
    TEST_ASSERT_EQUAL_PTR(expected, esp_netif_get_default_netif());
}

static void pan_route_assert_unaddressed(esp_netif_t *netif)
{
    esp_netif_ip_info_t ip = {0};

    TEST_ESP_OK(esp_netif_get_ip_info(netif, &ip));
    TEST_ASSERT_EQUAL_UINT32(0, ip.ip.addr);
}

static void pan_route_assign_address(esp_netif_t *netif)
{
    const esp_netif_ip_info_t ip = {
        .ip.addr = ESP_IP4TOADDR(192, 168, 44, 2),
        .netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0),
        .gw.addr = ESP_IP4TOADDR(192, 168, 44, 1),
    };
    esp_netif_ip_info_t got = {0};

    TEST_ESP_OK(esp_netif_dhcpc_stop(netif));
    TEST_ESP_OK(esp_netif_set_ip_info(netif, &ip));
    TEST_ESP_OK(esp_netif_get_ip_info(netif, &got));
    TEST_ASSERT_EQUAL_UINT32(ip.ip.addr, got.ip.addr);
    TEST_ASSERT_EQUAL_UINT32(ip.netmask.addr, got.netmask.addr);
    TEST_ASSERT_EQUAL_UINT32(ip.gw.addr, got.gw.addr);
}

static esp_netif_t *pan_route_peer_start(const char *key, int route_prio)
{
    esp_netif_ip_info_t ip = {
        .ip.addr = ESP_IP4TOADDR(10, 0, 0, route_prio),
        .netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0),
        .gw.addr = ESP_IP4TOADDR(10, 0, 0, route_prio),
    };
    esp_netif_inherent_config_t base = {
        .flags = (esp_netif_flags_t)ESP_NETIF_FLAG_AUTOUP,
        .ip_info = &ip,
        .if_key = key,
        .if_desc = key,
        .route_prio = route_prio,
    };
    esp_netif_driver_ifconfig_t driver = {
        .handle = &s_route_driver_handle,
        .transmit = pan_route_transmit,
    };
    esp_netif_config_t cfg = {
        .base = &base,
        .driver = &driver,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    esp_netif_t *netif = esp_netif_new(&cfg);

    TEST_ASSERT_NOT_NULL(netif);
    pan_route_peer_track(netif);
    esp_netif_action_start(netif, NULL, 0, NULL);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(netif));
    TEST_ASSERT_EQUAL_INT(route_prio, esp_netif_get_route_prio(netif));
    return netif;
}

static void pan_route_peer_stop(esp_netif_t *netif)
{
    esp_netif_action_stop(netif, NULL, 0, NULL);
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(netif));
}

static esp_netif_t *pan_route_pan_init_roles(esp_pan_role_mask_t roles, esp_bt_pan_netif_mode_t mode, int route_prio)
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    esp_netif_t *pan = NULL;

    pan_route_wait_reset();
    config.pan_cfg.role = roles;
    config.netif.mode = mode;
    config.netif.route_prio = route_prio;
    config.event_cb = pan_route_event_cb;
    config.event_user_ctx = &s_route_wait;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    s_route_lease = (esp_bt_pan_netif_lease_t) {0};
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&s_route_lease));
    s_route_lease_held = true;
    TEST_ESP_OK(esp_bt_pan_netif_lease_get(&s_route_lease, &pan));
    TEST_ASSERT_NOT_NULL(pan);
    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    return pan;
}

static esp_netif_t *pan_route_pan_init(int route_prio)
{
    return pan_route_pan_init_roles(ESP_PAN_ROLE_PANU, ESP_BT_PAN_NETIF_PANU, route_prio);
}

static void pan_route_open(void)
{
    pan_route_inject(ESP_PAN_OPEN_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.opened);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.closed);
    TEST_ASSERT_EQUAL(ESP_OK, s_route_wait.open_status);
    TEST_ASSERT_EQUAL_UINT16(PAN_ROUTE_LINK_HANDLE, s_route_wait.handle);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
}

static void pan_route_close(void)
{
    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
}

static void pan_route_pan_down(void)
{
    if (s_route_lease_held) {
        TEST_ESP_OK(esp_bt_pan_netif_lease_release(&s_route_lease));
        s_route_lease_held = false;
    }
    if (pan_state() != ESP_BT_PAN_STATE_UNINITIALIZED) {
        TEST_ESP_OK(esp_bt_pan_deinit());
    }
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
}

static void pan_route_prepare(void)
{
    TEST_ESP_OK(esp_netif_init());
    s_route_stack_ready = true;
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    s_route_wait = (pan_route_wait_t) {0};
    s_route_wait.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_route_wait.done);
}

TEST_CASE("netif - PANU open: higher route priority stays default and no override remains",
          "[esp_bt_pan]")
{
    pan_route_prepare();
    esp_netif_t *high = pan_route_peer_start("pan_route_high", PAN_ROUTE_HIGH);
    pan_route_assert_default(high);

    esp_netif_t *pan = pan_route_pan_init(0);
    TEST_ASSERT_EQUAL_INT(PAN_ROUTE_DEFAULT_PANU, esp_netif_get_route_prio(pan));
    pan_route_assert_default(high);
    pan_route_open();
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));
    pan_route_assert_unaddressed(pan);
    pan_route_assert_default(high);

    esp_netif_t *probe = pan_route_peer_start("pan_route_probe", PAN_ROUTE_PROBE);
    pan_route_assert_default(probe);
    pan_route_peer_stop(probe);
    pan_route_assert_default(high);

    pan_route_assign_address(pan);
    pan_route_assert_default(high);
    pan_route_close();
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));
    pan_route_assert_default(high);

    pan_route_peer_stop(high);
    esp_netif_t *low = pan_route_peer_start("pan_route_low", PAN_ROUTE_LOW);
    pan_route_assert_default(low);
    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - PANU address: custom route priority selects after IP and close restores it",
          "[esp_bt_pan]")
{
    pan_route_prepare();
    esp_netif_t *low = pan_route_peer_start("pan_route_low", PAN_ROUTE_LOW);
    pan_route_assert_default(low);

    esp_netif_t *pan = pan_route_pan_init(PAN_ROUTE_CUSTOM_HIGH);
    TEST_ASSERT_EQUAL_INT(PAN_ROUTE_CUSTOM_HIGH, esp_netif_get_route_prio(pan));
    pan_route_open();
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));
    pan_route_assert_unaddressed(pan);
    pan_route_assert_default(low);

    pan_route_assign_address(pan);
    pan_route_assert_default(pan);
    pan_route_close();
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));
    pan_route_assert_default(low);

    esp_netif_t *probe = pan_route_peer_start("pan_route_probe", PAN_ROUTE_AFTER_CLOSE);
    pan_route_assert_default(probe);
    pan_route_peer_stop(probe);
    pan_route_assert_default(low);
    pan_route_pan_down();

    esp_netif_t *mid = pan_route_peer_start("pan_route_mid", PAN_ROUTE_MID);
    pan_route_assert_default(mid);
    pan = pan_route_pan_init(PAN_ROUTE_CUSTOM_LOW);
    TEST_ASSERT_EQUAL_INT(PAN_ROUTE_CUSTOM_LOW, esp_netif_get_route_prio(pan));
    pan_route_open();
    pan_route_assert_unaddressed(pan);
    pan_route_assert_default(mid);
    pan_route_assign_address(pan);
    pan_route_assert_default(mid);
    pan_route_close();
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));
    pan_route_assert_default(mid);

    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - GN route priority: the hub default stays below Ethernet", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};

    TEST_ESP_OK(esp_netif_init());
    TEST_ESP_OK(esp_event_loop_create_default());
    hub_start();
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_GN);
    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(PAN_ROUTE_DEFAULT_HUB, esp_netif_get_route_prio(esp_bt_pan_netif_get()));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    hub_stop();
    TEST_ESP_OK(esp_event_loop_delete_default());
    esp_netif_deinit();
}

TEST_CASE("link - open failure: reports LINK_OPEN_FAILED with status and peer details", "[esp_bt_pan]")
{
    static const esp_bd_addr_t peer_bda = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9B};

    pan_route_prepare();
    esp_netif_t *pan = pan_route_pan_init(0);
    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_BUSY,
                                 ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP, peer_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.open_failed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.opened);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    TEST_ASSERT_NOT_EQUAL(ESP_OK, s_route_wait.open_status);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, s_route_wait.open_status);
    TEST_ASSERT_EQUAL_UINT16(PAN_ROUTE_LINK_HANDLE, s_route_wait.handle);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.peer_role);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(peer_bda, s_route_wait.remote_bda, sizeof(esp_bd_addr_t));
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());

    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("link - open then handle-only close: LINK_CLOSED reports active roles and peer address", "[esp_bt_pan]")
{
    static const esp_bd_addr_t peer_bda = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9C};

    pan_route_prepare();
    esp_netif_t *pan = pan_route_pan_init(0);
    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_SUCCESS,
                                 ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_GN, peer_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.opened);
    TEST_ASSERT_EQUAL(ESP_OK, s_route_wait.open_status);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));

    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    TEST_ASSERT_EQUAL_UINT16(PAN_ROUTE_LINK_HANDLE, s_route_wait.close_handle);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.close_local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_GN, s_route_wait.close_peer_role);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(peer_bda, s_route_wait.close_remote_bda, sizeof(esp_bd_addr_t));
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());

    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("link - same-handle role renegotiation then close: LINK_CLOSED reports updated roles", "[esp_bt_pan]")
{
    static const esp_bd_addr_t peer_bda = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9D};
    esp_bt_pan_stats_t stats = {0};

    pan_route_prepare();
    esp_netif_t *pan = pan_route_pan_init_roles(ESP_PAN_ROLE_PANU | ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_PANU, 0);
    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_SUCCESS,
                                 ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP, peer_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.opened);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.peer_role);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));

    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_SUCCESS,
                                 ESP_PAN_ROLE_NAP, ESP_PAN_ROLE_PANU, peer_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(2, s_route_wait.opened);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.peer_role);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));
    TEST_ESP_OK(esp_bt_pan_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(0, stats.rejected_links);

    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    TEST_ASSERT_EQUAL_UINT16(PAN_ROUTE_LINK_HANDLE, s_route_wait.close_handle);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.close_local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.close_peer_role);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(peer_bda, s_route_wait.close_remote_bda, sizeof(esp_bd_addr_t));
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));

    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("link - failed same-handle role renegotiation then close: LINK_CLOSED preserves active roles", "[esp_bt_pan]")
{
    static const esp_bd_addr_t active_bda = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9E};
    static const esp_bd_addr_t failed_bda = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9F};

    pan_route_prepare();
    esp_netif_t *pan = pan_route_pan_init_roles(ESP_PAN_ROLE_PANU | ESP_PAN_ROLE_NAP, ESP_BT_PAN_NETIF_PANU, 0);
    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_SUCCESS,
                                 ESP_PAN_ROLE_PANU, ESP_PAN_ROLE_NAP, active_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.opened);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));

    pan_route_inject_open_status(PAN_ROUTE_LINK_HANDLE, ESP_PAN_BUSY,
                                 ESP_PAN_ROLE_NAP, ESP_PAN_ROLE_PANU, failed_bda);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.open_failed);
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.opened);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.closed);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, s_route_wait.open_status);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.peer_role);
    TEST_ASSERT_TRUE(esp_netif_is_netif_up(pan));

    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    TEST_ASSERT_EQUAL_UINT16(PAN_ROUTE_LINK_HANDLE, s_route_wait.close_handle);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_PANU, s_route_wait.close_local_role);
    TEST_ASSERT_EQUAL_INT(ESP_PAN_ROLE_NAP, s_route_wait.close_peer_role);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(active_bda, s_route_wait.close_remote_bda, sizeof(esp_bd_addr_t));
    TEST_ASSERT_FALSE(esp_netif_is_netif_up(pan));

    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

static SemaphoreHandle_t s_nap_ip_seen;
static bool s_nap_ip_handler;

static void pan_nap_ip_seen(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_base;
    (void)event_id;
    (void)event_data;
    if (s_nap_ip_seen != NULL) {
        xSemaphoreGive(s_nap_ip_seen);
    }
}

static void pan_nap_test_reset(void)
{
    if (s_nap_ip_handler && s_route_stack_ready) {
        esp_event_handler_unregister(IP_EVENT, ESP_EVENT_ANY_ID, pan_nap_ip_seen);
    }
    s_nap_ip_handler = false;
    if (s_nap_ip_seen != NULL) {
        vSemaphoreDelete(s_nap_ip_seen);
        s_nap_ip_seen = NULL;
    }
}

static void pan_nap_reset_counts(void)
{
    s_dhcps_stop_calls = 0;
    s_dhcps_start_calls = 0;
    s_napt_enable_calls = 0;
    s_napt_disable_calls = 0;
    if (s_netif_wrap_done != NULL) {
        while (xSemaphoreTake(s_netif_wrap_done, 0) == pdTRUE) {
        }
    }
}

static void pan_nap_prepare(void)
{
    pan_route_prepare();
    if (s_netif_wrap_done == NULL) {
        s_netif_wrap_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_netif_wrap_done);
    }
    s_nap_ip_seen = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_nap_ip_seen);
    s_dns_override_armed = false;
    s_dhcps_start_failures = 0;
    pan_nap_reset_counts();
}

static void pan_nap_expect(int stop, int start, int enable, int disable)
{
    TickType_t begin = xTaskGetTickCount();

    while (s_dhcps_stop_calls < stop || s_dhcps_start_calls < start || s_napt_enable_calls < enable ||
           s_napt_disable_calls < disable) {
        if ((xTaskGetTickCount() - begin) > pdMS_TO_TICKS(2000)) {
            TEST_FAIL_MESSAGE("Timed out waiting for NAP DHCP or NAPT calls");
        }
        xSemaphoreTake(s_netif_wrap_done, pdMS_TO_TICKS(20));
    }
    TEST_ASSERT_EQUAL_INT(stop, s_dhcps_stop_calls);
    TEST_ASSERT_EQUAL_INT(start, s_dhcps_start_calls);
    TEST_ASSERT_EQUAL_INT(enable, s_napt_enable_calls);
    TEST_ASSERT_EQUAL_INT(disable, s_napt_disable_calls);
}

static uint32_t pan_nap_dns(esp_netif_t *netif)
{
    esp_netif_dns_info_t dns = {0};

    TEST_ESP_OK(esp_netif_get_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns));
    return dns.ip.u_addr.ip4.addr;
}

static uint8_t pan_nap_offer(esp_netif_t *netif)
{
    dhcps_offer_t offer = 0;

    TEST_ESP_OK(esp_netif_dhcps_option(netif, ESP_NETIF_OP_GET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer)));
    return offer;
}

static void pan_nap_assert_started(esp_netif_t *pan, uint32_t dns)
{
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;

    TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
    TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_STARTED, (int)status);
    TEST_ASSERT_EQUAL_UINT32(dns, pan_nap_dns(pan));
    TEST_ASSERT_EQUAL_UINT8(1, pan_nap_offer(pan));
}

static void pan_nap_assert_stopped(esp_netif_t *pan, uint32_t dns)
{
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;
    dhcps_offer_t offer = 0;

    TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
    TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_STOPPED, (int)status);
    TEST_ASSERT_EQUAL_UINT32(dns, pan_nap_dns(pan));
    TEST_ASSERT_EQUAL(ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED,
                      esp_netif_dhcps_option(pan, ESP_NETIF_OP_GET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer,
                                             sizeof(offer)));
}

static void pan_nap_hide_uplink_dns(esp_netif_t *uplink)
{
    s_dns_override_netif = uplink;
    s_dns_override_addr = 0;
    s_dns_override_v6 = false;
    s_dns_override_armed = true;
}

static void pan_nap_set_uplink_dns_v6(esp_netif_t *uplink)
{
    s_dns_override_netif = uplink;
    s_dns_override_addr = 0;
    s_dns_override_v6 = true;
    s_dns_override_armed = true;
}

static void pan_nap_set_uplink_dns(esp_netif_t *uplink, uint32_t addr)
{
    esp_netif_dns_info_t dns = {
        .ip.type = ESP_IPADDR_TYPE_V4,
        .ip.u_addr.ip4.addr = addr,
    };

    s_dns_override_armed = false;
    TEST_ESP_OK(esp_netif_set_dns_info(uplink, ESP_NETIF_DNS_MAIN, &dns));
    TEST_ASSERT_EQUAL_UINT32(addr, pan_nap_dns(uplink));
}

static void pan_nap_post(esp_netif_t *netif, int32_t event_id)
{
    ip_event_got_ip_t event = {
        .esp_netif = netif,
        .ip_changed = true,
    };

    while (xSemaphoreTake(s_nap_ip_seen, 0) == pdTRUE) {
    }
    TEST_ESP_OK(esp_event_post(IP_EVENT, event_id, &event, sizeof(event), pdMS_TO_TICKS(1000)));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_nap_ip_seen, pdMS_TO_TICKS(1000)));
}

static esp_netif_t *pan_nap_init(esp_netif_t *uplink, uint32_t fallback)
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    esp_netif_t *pan = NULL;

    pan_route_wait_reset();
    config.pan_cfg.role = ESP_PAN_ROLE_NAP;
    config.netif.mode = ESP_BT_PAN_NETIF_NAP;
    config.netif.uplink_netif = uplink;
    config.netif.fallback_dns.addr = fallback;
    config.event_cb = pan_route_event_cb;
    config.event_user_ctx = &s_route_wait;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    s_route_lease = (esp_bt_pan_netif_lease_t) {0};
    TEST_ESP_OK(esp_bt_pan_netif_lease_acquire(&s_route_lease));
    s_route_lease_held = true;
    TEST_ESP_OK(esp_bt_pan_netif_lease_get(&s_route_lease, &pan));
    TEST_ASSERT_NOT_NULL(pan);
    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    TEST_ESP_OK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, pan_nap_ip_seen, NULL));
    s_nap_ip_handler = true;
    return pan;
}

static void pan_nap_open(void)
{
    int opened = s_route_wait.opened;

    pan_route_inject(ESP_PAN_OPEN_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(opened + 1, s_route_wait.opened);
    TEST_ASSERT_EQUAL(ESP_OK, s_route_wait.open_status);
}

static void pan_nap_close(void)
{
    int closed = s_route_wait.closed;

    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_route_wait_event();
    TEST_ASSERT_EQUAL_INT(closed + 1, s_route_wait.closed);
}

static void pan_nap_finish(void)
{
    pan_route_pan_down();
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - NAP uplink: lost IP keeps DHCP DNS and unchanged DNS skips restart", "[esp_bt_pan]")
{
    pan_nap_prepare();
    esp_netif_t *uplink = pan_route_peer_start("pan_nap_uplink", PAN_ROUTE_LOW);
    esp_netif_t *other = pan_route_peer_start("pan_nap_other", PAN_ROUTE_MID);
    pan_nap_hide_uplink_dns(uplink);
    esp_netif_t *pan = pan_nap_init(uplink, 0);
    pan_nap_reset_counts();

    pan_nap_open();
    pan_nap_expect(0, 1, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(0, pan_nap_dns(pan));
    TEST_ASSERT_EQUAL_UINT8(1, pan_nap_offer(pan));
    {
        esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;
        TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
        TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_STARTED, (int)status);
    }

    pan_nap_set_uplink_dns(uplink, PAN_NAP_DNS_A);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_post(uplink, IP_EVENT_STA_LOST_IP);
    pan_nap_expect(0, 1, 1, 1);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 2, 1);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_hide_uplink_dns(uplink);
    pan_nap_post(uplink, IP_EVENT_STA_LOST_IP);
    pan_nap_expect(0, 1, 2, 2);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 3, 2);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_set_uplink_dns(uplink, PAN_NAP_DNS_B);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 4, 2);
    pan_nap_assert_started(pan, PAN_NAP_DNS_B);

    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 5, 2);
    pan_nap_assert_started(pan, PAN_NAP_DNS_B);

    pan_nap_post(other, IP_EVENT_STA_LOST_IP);
    pan_nap_post(other, IP_EVENT_ETH_GOT_IP);
    pan_nap_expect(0, 1, 5, 2);
    pan_nap_assert_started(pan, PAN_NAP_DNS_B);

    /* A changed DNS is written in place instead of restarting the DHCP server, so an injected
     * start failure can no longer strand the server stopped mid-change. */
    pan_nap_set_uplink_dns(uplink, PAN_NAP_DNS_A);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 6, 2);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_close();
    pan_nap_expect(1, 1, 6, 3);
    pan_nap_assert_stopped(pan, PAN_NAP_DNS_A);

    pan_nap_open();
    pan_nap_expect(1, 2, 7, 3);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    if (s_route_lease_held) {
        TEST_ESP_OK(esp_bt_pan_netif_lease_release(&s_route_lease));
        s_route_lease_held = false;
    }
    TEST_ESP_OK(esp_bt_pan_deinit());
    pan_nap_expect(2, 2, 7, 4);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());

    pan_nap_finish();
}

TEST_CASE("netif - NAP DNS: missing uplink uses fallback and ignores a down link", "[esp_bt_pan]")
{
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;

    pan_nap_prepare();
    esp_netif_t *uplink = pan_route_peer_start("pan_nap_fallback", PAN_ROUTE_LOW);
    pan_nap_hide_uplink_dns(uplink);
    esp_netif_t *pan = pan_nap_init(uplink, PAN_NAP_DNS_FALLBACK);
    pan_nap_reset_counts();

    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 0, 0, 0);
    TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
    TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_INIT, (int)status);
    TEST_ASSERT_EQUAL_UINT32(0, pan_nap_dns(pan));

    pan_nap_open();
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_set_uplink_dns(uplink, PAN_NAP_DNS_A);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 2, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_hide_uplink_dns(uplink);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 3, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_finish();
}

TEST_CASE("netif - NAP DNS: IPv6 uplink DNS falls back instead of being offered as IPv4", "[esp_bt_pan]")
{
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;

    pan_nap_prepare();
    esp_netif_t *uplink = pan_route_peer_start("pan_nap_v6_dns", PAN_ROUTE_LOW);
    pan_nap_set_uplink_dns_v6(uplink);
    esp_netif_t *pan = pan_nap_init(uplink, PAN_NAP_DNS_FALLBACK);
    pan_nap_reset_counts();

    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 0, 0, 0);
    TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
    TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_INIT, (int)status);
    TEST_ASSERT_EQUAL_UINT32(0, pan_nap_dns(pan));

    pan_nap_open();
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_set_uplink_dns(uplink, PAN_NAP_DNS_A);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 2, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_A);

    pan_nap_set_uplink_dns_v6(uplink);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 3, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_finish();
}

TEST_CASE("netif - NAP NULL uplink without fallback: DHCP starts and forwarding stays disabled",
          "[esp_bt_pan]")
{
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;

    pan_nap_prepare();
    esp_netif_t *pan = pan_nap_init(NULL, 0);
    pan_nap_reset_counts();

    pan_nap_open();
    pan_nap_expect(0, 1, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(0, pan_nap_dns(pan));
    TEST_ASSERT_EQUAL_UINT8(1, pan_nap_offer(pan));
    TEST_ESP_OK(esp_netif_dhcps_get_status(pan, &status));
    TEST_ASSERT_EQUAL_INT((int)ESP_NETIF_DHCP_STARTED, (int)status);

    pan_nap_close();
    pan_nap_expect(1, 1, 0, 0);
    pan_nap_assert_stopped(pan, 0);

    pan_nap_finish();
}

TEST_CASE("netif - NAP NULL uplink with fallback: fallback DNS is offered and forwarding is enabled once",
          "[esp_bt_pan]")
{
    pan_nap_prepare();
    esp_netif_t *pan = pan_nap_init(NULL, PAN_NAP_DNS_FALLBACK);
    pan_nap_reset_counts();

    pan_nap_open();
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_close();
    pan_nap_expect(1, 1, 1, 1);
    pan_nap_assert_stopped(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_finish();
}

TEST_CASE("netif - NAP init: failed DNS offer commit fails init and a retry succeeds", "[esp_bt_pan]")
{
    pan_nap_prepare();
    esp_netif_t *uplink = pan_route_peer_start("pan_nap_offer_fail", PAN_ROUTE_LOW);
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    pan_route_wait_reset();
    config.pan_cfg.role = ESP_PAN_ROLE_NAP;
    config.netif.mode = ESP_BT_PAN_NETIF_NAP;
    config.netif.uplink_netif = uplink;
    config.netif.fallback_dns.addr = PAN_NAP_DNS_FALLBACK;
    config.event_cb = pan_route_event_cb;
    config.event_user_ctx = &s_route_wait;
    s_dhcps_option_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_NULL(esp_bt_pan_netif_get());
    TEST_ASSERT_EQUAL_INT(0, s_dhcps_option_failures);

    esp_netif_t *pan = pan_nap_init(uplink, PAN_NAP_DNS_FALLBACK);
    TEST_ASSERT_EQUAL_PTR(pan, esp_bt_pan_netif_get());
    TEST_ASSERT_EQUAL_UINT8(1, pan_nap_offer(pan));

    pan_nap_open();
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_assert_started(pan, PAN_NAP_DNS_FALLBACK);

    pan_nap_close();
    pan_nap_expect(1, 1, 1, 1);
    pan_nap_assert_stopped(pan, PAN_NAP_DNS_FALLBACK);

    if (s_route_lease_held) {
        TEST_ESP_OK(esp_bt_pan_netif_lease_release(&s_route_lease));
        s_route_lease_held = false;
    }
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_NULL(esp_bt_pan_netif_get());

    pan_nap_finish();
}

static void pan_rx_deinit_task(void *arg)
{
    (void)arg;
    s_rx_deinit_result = esp_bt_pan_deinit();
    xSemaphoreGive(s_rx_deinit_done);
    vTaskDelete(NULL);
}

static bool pan_rx_stack_dropped(void)
{
    struct pbuf *pbuf = s_rx_held_pbuf;

    _Static_assert(sizeof(s_rx_held_pbuf->ref) == 1, "pbuf ref must be one byte");
    if (pbuf == NULL) {
        return false;
    }
    return *(volatile uint8_t *)&pbuf->ref == 1;
}

static void pan_rx_inject_frame(void)
{
    static uint8_t payload[16];
    static const uint8_t dst[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    static const uint8_t src[ESP_BD_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x9A};

    TEST_ASSERT_NOT_NULL(s_pan_registered_cb);
    s_route_invoke_param = (esp_pan_cb_param_t) {0};
    s_route_invoke_event = ESP_PAN_DATA_IND_EVT;
    s_route_invoke_param.data_ind.handle = PAN_ROUTE_LINK_HANDLE;
    s_route_invoke_param.data_ind.protocol = PAN_RX_ETHERTYPE;
    s_route_invoke_param.data_ind.len = sizeof(payload);
    s_route_invoke_param.data_ind.data = payload;
    for (size_t i = 0; i < ESP_BD_ADDR_LEN; i++) {
        s_route_invoke_param.data_ind.dst[i] = dst[i];
        s_route_invoke_param.data_ind.src[i] = src[i];
    }
    pan_route_invoke_run();
}

static void pan_rx_start(void)
{
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    pan_route_wait_reset();
    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    config.netif.mode = ESP_BT_PAN_NETIF_PANU;
    config.event_cb = pan_route_event_cb;
    config.event_user_ctx = &s_route_wait;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    pan_route_open();
}

static void pan_rx_accept(void)
{
    esp_bt_pan_stats_t stats = {0};
    bool stack_dropped = false;

    if (s_rx_held_done == NULL) {
        s_rx_held_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_rx_held_done);
    }
    if (s_rx_destroy_done == NULL) {
        s_rx_destroy_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_rx_destroy_done);
    }
    TEST_ASSERT_NULL(s_rx_held_pbuf);
    pan_rx_drain_sem(s_rx_held_done);
    pan_rx_drain_sem(s_rx_destroy_done);
    s_rx_hold_armed = true;
    pan_rx_inject_frame();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_rx_held_done, pdMS_TO_TICKS(PAN_RX_HOLD_WAIT_MS)));
    TEST_ASSERT_NOT_NULL(s_rx_held_pbuf);
    for (int attempt = 0; attempt < PAN_RX_REF_ATTEMPTS && !stack_dropped; attempt++) {
        if (pan_rx_stack_dropped()) {
            stack_dropped = true;
            break;
        }
        vTaskDelay(1);
    }
    TEST_ASSERT_TRUE(stack_dropped);
    TEST_ESP_OK(esp_bt_pan_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(0, stats.dropped_rx_packets);
}

static void pan_rx_begin_deinit(void)
{
    if (s_rx_deinit_done == NULL) {
        s_rx_deinit_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_rx_deinit_done);
    }
    pan_rx_drain_sem(s_rx_deinit_done);
    s_rx_deinit_pending = true;
    if (xTaskCreate(pan_rx_deinit_task, "pan_rx_deinit", PAN_RX_DEINIT_STACK, NULL, PAN_RX_DEINIT_PRIO,
                    NULL) != pdPASS) {
        s_rx_deinit_pending = false;
        TEST_FAIL_MESSAGE("RX deinit task was not created");
    }
}

static void pan_rx_finish_deinit(void)
{
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_rx_deinit_done, pdMS_TO_TICKS(ESP_BT_PAN_DEINIT_TIMEOUT_MS)));
    s_rx_deinit_pending = false;
}

TEST_CASE("netif - late RX release during drain: deinit reaches UNINITIALIZED", "[esp_bt_pan]")
{
    pan_route_prepare();
    pan_rx_start();
    pan_rx_accept();
    pan_rx_begin_deinit();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_rx_destroy_done, pdMS_TO_TICKS(PAN_RX_HOLD_WAIT_MS)));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(s_rx_deinit_done, pdMS_TO_TICKS(PAN_RX_DRAIN_PROBE_MS)));
    pan_rx_release_held();
    pan_rx_finish_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, s_rx_deinit_result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - RX straggler during deinit drain: slots are reclaimed and deinit succeeds", "[esp_bt_pan]")
{
    pan_route_prepare();
    pan_rx_start();
    pan_rx_accept();
    pan_rx_begin_deinit();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_rx_destroy_done, pdMS_TO_TICKS(PAN_RX_HOLD_WAIT_MS)));
    /* The destroy signal means the worker passed the one-shot drain and is parked in the slot wait
     * with the held pbuf still owning a slot, so the straggler DATA_IND below lands in the queue
     * while its only consumer is stuck in that wait loop. */
    pan_rx_inject_frame();
    pan_rx_release_held();
    pan_rx_finish_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, s_rx_deinit_result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - RX drain timeout then late release: retry deinit reaches UNINITIALIZED", "[esp_bt_pan]")
{
    pan_route_prepare();
    pan_rx_start();
    pan_rx_accept();
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    pan_rx_release_held();
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("netif - RX release before deinit: deinit and reinit stay safe", "[esp_bt_pan]")
{
    pan_route_prepare();
    pan_rx_start();
    pan_rx_accept();
    pan_rx_release_held();
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());

    pan_rx_start();
    pan_rx_accept();
    pan_rx_release_held();
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_route_shutdown();
    hub_stop();
}

static bool pan_rx_pbuf_allocs_reach(int target, int attempts)
{
    for (int attempt = 0; attempt < attempts && s_rx_pbuf_allocs < target; attempt++) {
        vTaskDelay(1);
    }
    return s_rx_pbuf_allocs >= target;
}

TEST_CASE("netif - RX stack failure: one drop is reported and the pool stays usable", "[esp_bt_pan]")
{
    esp_bt_pan_stats_t stats = {0};

    pan_route_prepare();
    pan_rx_start();
    TEST_ESP_OK(esp_bt_pan_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(0, stats.dropped_rx_packets);

    /* Fail the only pbuf allocation of the frame so ethernetif_input releases it through the
     * driver callback and esp_netif_receive reports ESP_ERR_NO_MEM. */
    int allocs = s_rx_pbuf_allocs;
    s_rx_pbuf_failures = 1;
    pan_rx_inject_frame();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_route_wait.done, pdMS_TO_TICKS(PAN_ROUTE_EVENT_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.rx_dropped);
    TEST_ASSERT_EQUAL_UINT32(1, s_route_wait.drop_total);
    TEST_ASSERT_EQUAL_INT(allocs + 1, s_rx_pbuf_allocs);
    TEST_ASSERT_EQUAL_INT(0, s_rx_pbuf_failures);
    TEST_ESP_OK(esp_bt_pan_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(1, stats.dropped_rx_packets);

    /* Every pool slot must still deliver: fill the whole pool at once and watch all frames
     * reach the stack without a second drop or event. */
    allocs = s_rx_pbuf_allocs;
    for (int i = 0; i < ESP_BT_PAN_RX_POOL_SIZE; i++) {
        pan_rx_inject_frame();
    }
    TEST_ASSERT_TRUE(pan_rx_pbuf_allocs_reach(allocs + ESP_BT_PAN_RX_POOL_SIZE, PAN_RX_REF_ATTEMPTS));
    TEST_ESP_OK(esp_bt_pan_get_stats(&stats));
    TEST_ASSERT_EQUAL_UINT32(1, stats.dropped_rx_packets);
    TEST_ASSERT_EQUAL_INT(1, s_route_wait.rx_dropped);

    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("lifecycle - deinit timeout then retry: cleanup runs once on the worker", "[esp_bt_pan]")
{
    pan_deinit_job_t first = {
        .result = ESP_FAIL,
        .done = NULL,
    };
    pan_deinit_job_t retry = {
        .result = ESP_FAIL,
        .done = NULL,
    };
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    pan_route_prepare();
    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    config.netif.mode = ESP_BT_PAN_NETIF_PANU;
    config.event_cb = pan_route_event_cb;
    config.event_user_ctx = &s_route_wait;
    config.deinit_timeout_ms = PAN_RETRY_DEINIT_TIMEOUT_MS;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_NOT_NULL(esp_bt_pan_netif_get());

    pan_fault_sems_create();
    pan_rx_drain_sem(s_pan_deinit_held_sem);
    s_pan_deinit_held = false;
    s_pan_hold_deinit = true;
    s_pan_deinit_calls = 0;
    s_netif_destroy_calls = 0;
    first.done = xSemaphoreCreateBinary();
    retry.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(first.done);
    TEST_ASSERT_NOT_NULL(retry.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_deinit_job_task, "pan_retry_first", PAN_FAULT_TASK_STACK, &first,
                                          PAN_FAULT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_deinit_held_sem, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
    TEST_ASSERT_EQUAL_INT(1, s_pan_deinit_calls);
    /* The first attempt times out while the DEINIT result is still held in the stack callback. */
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(first.done, pdMS_TO_TICKS(PAN_FAULT_DONE_WAIT_MS)));
    vSemaphoreDelete(first.done);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, first.result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(0, s_netif_destroy_calls);

    /* The retry must wait for the worker's cleanup pass instead of racing it. */
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_deinit_job_task, "pan_retry_second", PAN_FAULT_TASK_STACK, &retry,
                                          PAN_FAULT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(retry.done, pdMS_TO_TICKS(PAN_FAULT_STALE_PROBE_MS)));
    pan_forward_held_deinit();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(retry.done, pdMS_TO_TICKS(PAN_FAULT_DEINIT_TIMEOUT_MS)));
    vSemaphoreDelete(retry.done);
    TEST_ASSERT_EQUAL(ESP_OK, retry.result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_netif_destroy_calls);

    /* A reinit proves the netif and runtime were released exactly once. */
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_NOT_NULL(esp_bt_pan_netif_get());
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(2, s_netif_destroy_calls);
    s_pan_hold_deinit = false;
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("lifecycle - straggler close during worker cleanup: dropped and deinit completes", "[esp_bt_pan]")
{
    pan_deinit_job_t job = {
        .result = ESP_FAIL,
        .done = NULL,
    };

    pan_route_prepare();
    pan_rx_start();
    pan_rx_accept();
    pan_fault_sems_create();
    pan_rx_drain_sem(s_pan_deinit_held_sem);
    s_pan_deinit_held = false;
    s_pan_hold_deinit = true;
    s_netif_destroy_calls = 0;
    job.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(job.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_deinit_job_task, "pan_close_cleanup", PAN_FAULT_TASK_STACK, &job,
                                          PAN_FAULT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_pan_deinit_held_sem, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
    pan_forward_held_deinit();
    /* The destroy signal means the netif is gone and the worker is parked in the RX-slot drain
     * inside its cleanup pass, so the straggler close below lands mid-cleanup. */
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_rx_destroy_done, pdMS_TO_TICKS(PAN_RX_HOLD_WAIT_MS)));
    pan_route_inject(ESP_PAN_CLOSE_EVT, PAN_ROUTE_LINK_HANDLE);
    pan_rx_release_held();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(job.done, pdMS_TO_TICKS(ESP_BT_PAN_DEINIT_TIMEOUT_MS)));
    vSemaphoreDelete(job.done);
    TEST_ASSERT_EQUAL(ESP_OK, job.result);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_netif_destroy_calls);
    /* The mid-cleanup straggler must be dropped silently instead of reaching the freed netif. */
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.closed);
    TEST_ASSERT_EQUAL_INT(0, s_route_wait.fault);
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("lifecycle - fault recovery deinit: STOPPED is reported exactly once", "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = pan_config_make(&ctx, ESP_BT_PAN_NETIF_NONE);

    config.pan_cfg.role = ESP_PAN_ROLE_GN;
    hub_start();
    s_scan_mode_failures = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(0, s_scan_mode_failures);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    /* The retry takes the worker-owned local cleanup path and must neither re-run cleanup
     * nor deliver a second STOPPED. */
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    s_scan_mode_failures = 0;
    hub_stop();
}

/* Runs the stack callback for one CLOSE event and parks inside the enqueue window. */
static void pan_producer_block_task(void *arg)
{
    SemaphoreHandle_t done = (SemaphoreHandle_t)arg;
    esp_pan_cb_param_t param = {0};

    param.close.handle = PAN_ROUTE_LINK_HANDLE;
    s_producer_block_task = xTaskGetCurrentTaskHandle();
    s_pan_registered_cb(ESP_PAN_CLOSE_EVT, &param);
    s_producer_block_task = NULL;
    xSemaphoreGive(done);
    vTaskDelete(NULL);
}

TEST_CASE("lifecycle - producer drain timeout: teardown is deferred and a retry completes it",
          "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    int attempts = 0;

    TEST_ASSERT_NOT_NULL(done);
    if (s_producer_block_release == NULL) {
        s_producer_block_release = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_producer_block_release);
    }
    pan_route_prepare();
    config.pan_cfg.role = ESP_PAN_ROLE_PANU;
    config.netif.mode = ESP_BT_PAN_NETIF_PANU;
    config.event_cb = pan_event_cb;
    config.event_user_ctx = &ctx;
    config.deinit_timeout_ms = PAN_RETRY_DEINIT_TIMEOUT_MS;
    TEST_ESP_OK(esp_bt_pan_init(&config));
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_ROLE_READY, pan_state());
    TEST_ASSERT_NOT_NULL(esp_bt_pan_netif_get());

    s_netif_destroy_calls = 0;
    s_producer_block_hits = 0;
    s_producer_block_armed = true;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(pan_producer_block_task, "pan_blk_inj", PAN_ROUTE_INJECT_STACK, done,
                                          PAN_ROUTE_INJECT_PRIO, NULL));
    while (s_producer_block_hits == 0 && attempts++ < 100) {
        vTaskDelay(1);
    }
    TEST_ASSERT_EQUAL_INT(1, s_producer_block_hits);

    /* The worker's cleanup pass already destroyed the netif; the deferred part is the runtime
     * teardown, which must stay alive for the retry instead of freeing under the producer. */
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_netif_destroy_calls);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    TEST_ASSERT_EQUAL_INT(0, ctx.fault_count);

    /* The released producer sends into the preserved queue, then one retry finishes the teardown. */
    xSemaphoreGive(s_producer_block_release);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(done, pdMS_TO_TICKS(PAN_ROUTE_EVENT_WAIT_MS)));
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_EQUAL_INT(1, s_netif_destroy_calls);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);
    vSemaphoreDelete(done);
    pan_route_shutdown();
    hub_stop();
}

TEST_CASE("lifecycle - uplink straggler during init-failure cleanup: netif kept and stale event dropped",
          "[esp_bt_pan]")
{
    pan_test_context_t ctx = {0};
    esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();

    pan_nap_prepare();
    esp_netif_t *uplink = pan_route_peer_start("pan_nap_straggler", PAN_ROUTE_LOW);
    pan_route_wait_reset();
    config.pan_cfg.role = ESP_PAN_ROLE_NAP;
    config.netif.mode = ESP_BT_PAN_NETIF_NAP;
    config.netif.uplink_netif = uplink;
    config.netif.fallback_dns.addr = PAN_NAP_DNS_FALLBACK;
    config.event_cb = pan_event_cb;
    config.event_user_ctx = &ctx;

    if (s_uplink_straggler_hit == NULL) {
        s_uplink_straggler_hit = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_uplink_straggler_hit);
    }
    if (s_uplink_straggler_release == NULL) {
        s_uplink_straggler_release = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_uplink_straggler_release);
    }
    pan_rx_drain_sem(s_uplink_straggler_hit);
    pan_rx_drain_sem(s_uplink_straggler_release);
    s_netif_destroy_calls = 0;
    s_uplink_reg_calls = 0;
    s_uplink_straggler_hits = 0;
    s_uplink_reg_uplink = uplink;
    if (s_uplink_straggler_probe_done == NULL) {
        s_uplink_straggler_probe_done = xSemaphoreCreateBinary();
        TEST_ASSERT_NOT_NULL(s_uplink_straggler_probe_done);
    }
    pan_rx_drain_sem(s_uplink_straggler_probe_done);
    s_uplink_straggler_event_task = NULL;
    TEST_ESP_OK(esp_event_handler_register(s_pan_test_probe_event, PAN_TEST_PROBE_EVT_RUN,
                                           uplink_straggler_probe_handler, NULL));
    TEST_ESP_OK(esp_event_post(s_pan_test_probe_event, PAN_TEST_PROBE_EVT_RUN, NULL, 0, portMAX_DELAY));
    TEST_ASSERT_TRUE(xSemaphoreTake(s_uplink_straggler_probe_done, pdMS_TO_TICKS(PAN_FAULT_HELD_WAIT_MS)));
    TEST_ESP_OK(esp_event_handler_unregister(s_pan_test_probe_event, PAN_TEST_PROBE_EVT_RUN,
                                             uplink_straggler_probe_handler));
    TEST_ASSERT_NOT_NULL(s_uplink_straggler_event_task);
    s_uplink_straggler_armed = true;
    s_uplink_reg_fail_armed = true;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_bt_pan_init(&config));
    s_uplink_reg_fail_armed = false;
    TEST_ASSERT_EQUAL_INT(1, s_uplink_straggler_hits);
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_FAULT, pan_state());
    TEST_ASSERT_EQUAL_INT(1, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(0, ctx.stopped_count);
    /* The in-flight uplink callback holds the netif instead of freeing it under the straggler. */
    TEST_ASSERT_NOT_NULL(esp_bt_pan_netif_get());
    TEST_ASSERT_EQUAL_INT(0, s_netif_destroy_calls);

    xSemaphoreGive(s_uplink_straggler_release);
    TEST_ESP_OK(esp_bt_pan_deinit());
    TEST_ASSERT_EQUAL_INT(ESP_BT_PAN_STATE_UNINITIALIZED, pan_state());
    TEST_ASSERT_NULL(esp_bt_pan_netif_get());
    TEST_ASSERT_EQUAL_INT(1, s_netif_destroy_calls);
    TEST_ASSERT_EQUAL_INT(1, ctx.fault_count);
    TEST_ASSERT_EQUAL_INT(1, ctx.stopped_count);

    /* A fresh generation sees exactly its own uplink events: the stale READY never leaked. */
    esp_netif_t *pan = pan_nap_init(uplink, PAN_NAP_DNS_FALLBACK);
    TEST_ASSERT_EQUAL_PTR(pan, esp_bt_pan_netif_get());
    pan_nap_reset_counts();
    pan_nap_open();
    pan_nap_expect(0, 1, 1, 0);
    pan_nap_post(uplink, IP_EVENT_STA_GOT_IP);
    pan_nap_expect(0, 1, 2, 0);
    pan_nap_close();
    pan_nap_expect(1, 1, 2, 1);
    pan_route_pan_down();
    TEST_ASSERT_EQUAL_INT(2, s_netif_destroy_calls);
    pan_route_shutdown();
    hub_stop();
}

#endif  /* CONFIG_BT_BLUEDROID_ENABLED && CONFIG_BT_CLASSIC_ENABLED && CONFIG_BT_PAN_ENABLED */

void app_main(void)
{
    unity_run_menu();
}
