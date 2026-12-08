/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <string.h>

#if CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE || CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE || CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */

#include "unity.h"

#include "esp_wifi_service.h"
#include "test_wifi_service_storage.h"

#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
#include "esp_wifi_service_prov_http.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE */

#if CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE
#include "esp_bt_hub.h"
#include "esp_bt_hub_le.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_gap.h"
#endif  /* CONFIG_BT_NIMBLE_ENABLED */
#include "esp_wifi_service_prov_blufi.h"
#endif  /* CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE */

#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE || CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE
static void create_profile_mgr(wifi_service_test_storage_ctx_t *ram,
                               esp_config_storage_t *storage,
                               esp_wifi_service_profile_mgr_t *manager)
{
    wifi_service_test_storage_reset(ram);
    TEST_ASSERT_EQUAL(ESP_OK, wifi_service_test_storage_open(ram, storage));
    const esp_wifi_service_profile_mgr_cfg_t cfg = {
        .max_profiles = 3,
        .storage = *storage,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_init(&cfg, manager));
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE || CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE */

#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
TEST_CASE("http provisioning - started and stopped by wifi service: running state follows each call",
          "[wifi_service][prov][http][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_prov_t http_prov = NULL;
    const esp_wifi_service_prov_http_config_t http_cfg = {
        .name = "http-smoke",
        .profile_manager = manager,
        .softap = {
            .ssid = "wifi-svc-test",
            .password = "testpass",
            .channel = 1,
            .max_connection = 1,
        },
        .default_priority = 7,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_http_create(&http_cfg, &http_prov));
    TEST_ASSERT_NOT_NULL(http_prov);

    esp_wifi_service_prov_t prov_list[] = {
        http_prov,
    };
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = "wifi-service-http-prov-ut",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));

    esp_wifi_service_prov_http_destroy(http_prov);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE */

#if CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE
#define BLUFI_UT_WAIT_MS      3000  /* Upper bound for stack operations that complete asynchronously */
#define BLUFI_UT_POLL_MS      20
#define BLUFI_UT_TABLE_SLOTS  16  /* Larger than any hub table, so a fill loop stops on ESP_ERR_NO_MEM */

static const uint8_t s_payload[] = {0x01, 0x02, 0x03};

static const char BLUFI_UT_LONG_DEVICE_NAME[] = "wifi-svc-ut-device-name-32-bytes";

/**
 * @brief  Resources shared by every BLUFI agent test
 */
typedef struct {
    wifi_service_test_storage_ctx_t  ram;      /*!< RAM-backed profile storage context */
    esp_config_storage_t             storage;  /*!< RAM-backed profile storage */
    esp_wifi_service_profile_mgr_t   manager;  /*!< Profile manager handed to the agent under test */
} blufi_ut_env_t;

#if CONFIG_BT_BLUEDROID_ENABLED
/**
 * @brief  Advertising completions seen through a second GAP subscription
 *
 *         Bluedroid cannot be queried for the advertising state, so the hub GAP fan-out is the probe.
 */
typedef struct {
    uint32_t  adv_start_ok;  /*!< Successful advertising starts */
    uint32_t  adv_stop_ok;   /*!< Successful advertising stops */
} blufi_ut_gap_t;

/* Written on the BTC task, read on the test task */
static volatile blufi_ut_gap_t s_gap;
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */

static void create_blufi_env(blufi_ut_env_t *env)
{
    memset(env, 0, sizeof(*env));
    create_profile_mgr(&env->ram, &env->storage, &env->manager);
}

static void destroy_blufi_env(blufi_ut_env_t *env)
{
    esp_wifi_service_profile_mgr_deinit(env->manager);
    esp_config_storage_deinit(env->storage);
}

static void start_blufi_hub(void)
{
    esp_bt_hub_config_t hub_cfg = ESP_BT_HUB_CONFIG_DEFAULT();

    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_init(&hub_cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_hub_prepare());
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_start());
}

static void stop_blufi_hub(void)
{
    /* Both calls only succeed once the agent released its hub client and leases */
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_stop());
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_hub_release());
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_deinit());
}

#if CONFIG_BT_BLUEDROID_ENABLED
static void blufi_ut_gap_cb(uint32_t event, void *param, void *user_ctx)
{
    esp_ble_gap_cb_param_t *gap = param;

    if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT && gap->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
        s_gap.adv_start_ok++;
    } else if (event == ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT && gap->adv_stop_cmpl.status == ESP_BT_STATUS_SUCCESS) {
        s_gap.adv_stop_ok++;
    }
}
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */

static esp_bt_hub_gap_sub_handle_t observe_gap(void)
{
#if CONFIG_BT_BLUEDROID_ENABLED
    esp_bt_hub_gap_sub_handle_t observer = NULL;

    s_gap = (blufi_ut_gap_t) {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_BLE, blufi_ut_gap_cb, NULL, &observer));
    return observer;
#else
    return NULL;
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */
}

static void release_gap_observer(esp_bt_hub_gap_sub_handle_t observer)
{
#if CONFIG_BT_BLUEDROID_ENABLED
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_gap_unsubscribe(observer));
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */
}

static bool wait_blufi_adv(bool active)
{
#if CONFIG_BT_NIMBLE_ENABLED
    for (int waited = 0; waited < BLUFI_UT_WAIT_MS; waited += BLUFI_UT_POLL_MS) {
        if ((ble_gap_adv_active() != 0) == active) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(BLUFI_UT_POLL_MS));
    }
    return false;
#else
    for (int waited = 0; waited < BLUFI_UT_WAIT_MS; waited += BLUFI_UT_POLL_MS) {
        if (active ? s_gap.adv_start_ok > 0 : s_gap.adv_stop_ok >= s_gap.adv_start_ok) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(BLUFI_UT_POLL_MS));
    }
    return false;
#endif  /* CONFIG_BT_NIMBLE_ENABLED */
}

static bool blufi_adv_is_inactive(void)
{
#if CONFIG_BT_NIMBLE_ENABLED
    return ble_gap_adv_active() == 0;
#else
    return s_gap.adv_start_ok == 0;
#endif  /* CONFIG_BT_NIMBLE_ENABLED */
}

static void assert_send_rejected(esp_wifi_service_prov_t prov)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_send(prov, s_payload, sizeof(s_payload)));
}

static esp_wifi_service_prov_t create_blufi_agent_named(esp_wifi_service_profile_mgr_t manager, const char *device_name)
{
    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_blufi_config_t blufi_cfg = {
        .name = "blufi-smoke",
        .device_name = device_name,
        .default_priority = 7,
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_create(&blufi_cfg, &prov));
    TEST_ASSERT_NOT_NULL(prov);
    return prov;
}

static esp_wifi_service_prov_t create_blufi_agent(esp_wifi_service_profile_mgr_t manager)
{
    return create_blufi_agent_named(manager, "wifi-svc-test");
}

static esp_wifi_service_t *create_blufi_service(esp_wifi_service_profile_mgr_t manager,
                                                esp_wifi_service_prov_t blufi_prov, const char *name)
{
    esp_wifi_service_prov_t prov_list[] = {
        blufi_prov,
    };
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = name,
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));
    return service;
}

TEST_CASE("blufi provisioning - hub not initialized: prepare and start return INVALID_STATE",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_blufi_hub_prepare());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_blufi_hub_release());

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-unprepared-ut");
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_start_provisioning(service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning destroy - NULL handle: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][blufi][timeout=30]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_blufi_destroy(NULL));
}

TEST_CASE("blufi provisioning - started and stopped with hub: advertising follows the running state",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_blufi_hub_prepare());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_blufi_hub_release());
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-prov-ut");
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(wait_blufi_adv(true));
    assert_send_rejected(blufi_prov);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    TEST_ASSERT_TRUE(wait_blufi_adv(false));
    assert_send_rejected(blufi_prov);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    release_gap_observer(observer);
    stop_blufi_hub();
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning - wifi service destroyed while running: advertising stops",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-running-ut");
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(wait_blufi_adv(true));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_TRUE(wait_blufi_adv(false));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    release_gap_observer(observer);
    stop_blufi_hub();
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning - second agent started while one is active: ESP_ERR_INVALID_STATE is returned",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-mutex-ut");
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    TEST_ASSERT_TRUE(wait_blufi_adv(true));

    esp_wifi_service_prov_t second_prov = create_blufi_agent(env.manager);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_start(second_prov));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(wait_blufi_adv(true));
    assert_send_rejected(second_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(second_prov));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_TRUE(wait_blufi_adv(false));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    release_gap_observer(observer);
    stop_blufi_hub();
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning - advertising lease held: start rolls back with ESP_ERR_INVALID_STATE",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_client_handle_t holder = NULL;
    esp_bt_hub_le_adv_handle_t holder_adv = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_client_open("blufi-ut-holder", &holder));
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_le_external_adv_acquire(holder, &holder_adv));
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-lease-ut");
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_start_provisioning(service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_TRUE(blufi_adv_is_inactive());
    release_gap_observer(observer);

    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_le_external_adv_release(holder_adv));
    TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_client_close(holder));
    /* Hub deinit succeeds only if the failed start released its own client and subscription */
    stop_blufi_hub();
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning - hub client table full: start rolls back with ESP_ERR_NO_MEM",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_client_handle_t clients[BLUFI_UT_TABLE_SLOTS] = {0};
    size_t count = 0;
    for (; count < BLUFI_UT_TABLE_SLOTS; count++) {
        esp_err_t err = esp_bt_hub_client_open("blufi-ut-fill", &clients[count]);
        if (err == ESP_ERR_NO_MEM) {
            break;
        }
        TEST_ASSERT_EQUAL(ESP_OK, err);
    }
    TEST_ASSERT_LESS_THAN(BLUFI_UT_TABLE_SLOTS, count);

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-clients-ut");
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_wifi_service_start_provisioning(service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));

    for (size_t i = 0; i < count; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_client_close(clients[i]));
    }
    stop_blufi_hub();
    destroy_blufi_env(&env);
}

TEST_CASE("blufi provisioning - device name of 32 bytes: start rolls back with ESP_ERR_INVALID_ARG",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent_named(env.manager, BLUFI_UT_LONG_DEVICE_NAME);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-name-ut");
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_start_provisioning(service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_TRUE(blufi_adv_is_inactive());
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    release_gap_observer(observer);
    /* Hub deinit succeeds only if the failed start released its hub client */
    stop_blufi_hub();
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    destroy_blufi_env(&env);
}

#if CONFIG_BT_BLUEDROID_ENABLED
TEST_CASE("blufi provisioning - hub GAP table full: start rolls back with ESP_ERR_NO_MEM",
          "[wifi_service][prov][blufi][timeout=30]")
{
    blufi_ut_env_t env;
    create_blufi_env(&env);
    start_blufi_hub();
    esp_bt_hub_gap_sub_handle_t observer = observe_gap();
    esp_bt_hub_gap_sub_handle_t subs[BLUFI_UT_TABLE_SLOTS] = {0};
    size_t count = 0;
    for (; count < BLUFI_UT_TABLE_SLOTS; count++) {
        esp_err_t err = esp_bt_hub_gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_BLE, blufi_ut_gap_cb, NULL, &subs[count]);
        if (err == ESP_ERR_NO_MEM) {
            break;
        }
        TEST_ASSERT_EQUAL(ESP_OK, err);
    }
    TEST_ASSERT_LESS_THAN(BLUFI_UT_TABLE_SLOTS, count);

    esp_wifi_service_prov_t blufi_prov = create_blufi_agent(env.manager);
    esp_wifi_service_t *service = create_blufi_service(env.manager, blufi_prov, "wifi-service-blufi-subs-ut");
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_wifi_service_start_provisioning(service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    assert_send_rejected(blufi_prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_TRUE(blufi_adv_is_inactive());

    for (size_t i = 0; i < count; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_bt_hub_gap_unsubscribe(subs[i]));
    }
    release_gap_observer(observer);
    /* Hub deinit succeeds only if the failed start released its own client */
    stop_blufi_hub();
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_blufi_destroy(blufi_prov));
    destroy_blufi_env(&env);
}
#endif  /* CONFIG_BT_BLUEDROID_ENABLED */
#endif  /* CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE */

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE
#include "esp_wifi_service_prov_network.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "network_provisioning/manager.h"

static void create_network_env(wifi_service_test_storage_ctx_t *ram,
                               esp_config_storage_t *storage,
                               esp_wifi_service_profile_mgr_t *manager)
{
    wifi_service_test_storage_reset(ram);
    TEST_ASSERT_EQUAL(ESP_OK, wifi_service_test_storage_open(ram, storage));
    const esp_wifi_service_profile_mgr_cfg_t cfg = {
        .max_profiles = 3,
        .storage = *storage,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_init(&cfg, manager));
}

static void wait_network_self_stopped(esp_wifi_service_t *service)
{
    bool running = true;
    for (int i = 0; i < 50 && running; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
        TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    }
    TEST_ASSERT_FALSE(running);
}

TEST_CASE("network provisioning - NULL config: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(NULL, NULL));
}

TEST_CASE("network provisioning - NULL profile manager: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(&cfg, &prov));
}

#if !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0
TEST_CASE("network provisioning - security 0 not compiled: ESP_ERR_NOT_SUPPORTED is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_0,
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NULL(prov);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_0 */

#if !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1
TEST_CASE("network provisioning - security 1 not compiled: ESP_ERR_NOT_SUPPORTED is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_1,
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NULL(prov);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* !CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_1 */

TEST_CASE("network provisioning - out-of-range security: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = (esp_wifi_service_prov_network_security_t)3,
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NULL(prov);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - out-of-range scheme: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = (esp_wifi_service_prov_network_scheme_t)3,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NULL(prov);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning destroy - NULL handle: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_destroy(NULL));
}

TEST_CASE("network provisioning - started and stopped by wifi service: running state follows each call",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t network_prov = NULL;
    const esp_wifi_service_prov_network_config_t network_cfg = {
        .name = "network-smoke",
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .default_priority = 7,
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&network_cfg, &network_prov));
    TEST_ASSERT_NOT_NULL(network_prov);

    esp_wifi_service_prov_t prov_list[] = {network_prov};
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = "wifi-service-network-ut",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(network_prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning destroy - while running: ESP_ERR_INVALID_STATE is returned",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t network_prov = NULL;
    const esp_wifi_service_prov_network_config_t network_cfg = {
        .name = "network-running",
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&network_cfg, &network_prov));
    esp_wifi_service_prov_t prov_list[] = {network_prov};
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = "wifi-service-network-running",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_network_destroy(network_prov));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(network_prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - restarts after the manager stopped itself: running state follows each call",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t network_prov = NULL;
    const esp_wifi_service_prov_network_config_t network_cfg = {
        .name = "network-restart",
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&network_cfg, &network_prov));
    esp_wifi_service_prov_t prov_list[] = {network_prov};
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = "wifi-service-network-restart",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);

    network_prov_mgr_stop_provisioning();
    wait_network_self_stopped(service);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(network_prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning destroy - agent stopped by the manager: resources are released",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t network_prov = NULL;
    const esp_wifi_service_prov_network_config_t network_cfg = {
        .name = "network-selfstop",
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&network_cfg, &network_prov));
    esp_wifi_service_prov_t prov_list[] = {network_prov};
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = "wifi-service-network-selfstop",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));

    network_prov_mgr_stop_provisioning();
    wait_network_self_stopped(service);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(network_prov));
    TEST_ASSERT_NULL(esp_netif_get_handle_from_ifkey("WIFI_AP_DEF"));

    ip_event_got_ip_t got_ip = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip, sizeof(got_ip), 0));
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_wifi_service_prov_t second_prov = NULL;
    const esp_wifi_service_prov_network_config_t second_cfg = network_cfg;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&second_cfg, &second_prov));
    esp_wifi_service_prov_t second_list[] = {second_prov};
    const esp_wifi_service_config_t second_service_cfg = {
        .name = "wifi-service-network-selfstop-2",
        .profile_manager = manager,
        .prov_list = second_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&second_service_cfg, &service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(second_prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */
