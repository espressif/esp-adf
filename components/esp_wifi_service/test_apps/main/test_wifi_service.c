/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "unity.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_service.h"
#include "esp_wifi_service.h"
#include "esp_wifi_service_comm.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_sel_blacklist.h"
#include "test_wifi_service_storage.h"

#define TEST_WIFI_SSID         CONFIG_WIFI_SERVICE_TEST_PRIMARY_SSID
#define TEST_WIFI_SECOND_SSID  CONFIG_WIFI_SERVICE_TEST_SECONDARY_SSID
#define TEST_WIFI_PASSWORD     CONFIG_WIFI_SERVICE_TEST_PRIMARY_PASSWORD
#define TEST_WIFI_SECOND_PASS  CONFIG_WIFI_SERVICE_TEST_SECONDARY_PASSWORD

#define FAKE_PROV_NAME           "fake-provisioning"
#define STA_NETIF_UT_IFKEY       "WIFI_STA_DEF"
#define QUEUE_UT_QUEUE_LEN       4
#define QUEUE_UT_RECV_MS         1000
#define QUEUE_UT_PRIORITY        6
#define BLACKLIST_UT_BSSID_LEN   6
#define BLACKLIST_UT_TABLE_SLOTS 16  /* Mirrors the private table size the blacklist header does not export */
#define BLACKLIST_UT_TASK_COUNT  2
#define BLACKLIST_UT_TASK_STACK  4096
#define BLACKLIST_UT_TASK_PRIO   (tskIDLE_PRIORITY + 1)
#define BLACKLIST_UT_ITERATIONS  2000
#define BLACKLIST_UT_BLOCK_BASE  60
#define BLACKLIST_UT_BLOCK_STEP  10
#define BLACKLIST_UT_WAIT_MS     5000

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

typedef struct {
    struct esp_wifi_service_prov_base  base;
    unsigned                           start_count;
    unsigned                           stop_count;
    bool                               started;
    bool                               fail_stop;
} fake_prov_agent_t;

static esp_err_t fake_prov_start(esp_wifi_service_prov_t prov)
{
    fake_prov_agent_t *agent = (fake_prov_agent_t *)prov;
    agent->start_count++;
    agent->started = true;
    return esp_wifi_service_prov_dispatch_event(prov, ESP_WIFI_SERVICE_PROV_EVT_STARTED, NULL);
}

static esp_err_t fake_prov_stop(esp_wifi_service_prov_t prov)
{
    fake_prov_agent_t *agent = (fake_prov_agent_t *)prov;
    agent->stop_count++;
    if (agent->fail_stop) {
        agent->fail_stop = false;
        return ESP_ERR_TIMEOUT;
    }
    agent->started = false;
    return esp_wifi_service_prov_dispatch_event(prov, ESP_WIFI_SERVICE_PROV_EVT_STOPPED, NULL);
}

static esp_err_t fake_prov_send(esp_wifi_service_prov_t prov, const uint8_t *data, uint32_t data_len)
{
    (void)prov;
    (void)data;
    (void)data_len;
    return ESP_ERR_NOT_SUPPORTED;
}

static const esp_wifi_service_prov_ops_t s_fake_prov_ops = {
    .start = fake_prov_start,
    .stop  = fake_prov_stop,
    .send  = fake_prov_send,
};

static void fake_prov_agent_init(fake_prov_agent_t *agent)
{
    *agent = (fake_prov_agent_t) {0};
    const esp_wifi_service_prov_config_t cfg = {
        .name = FAKE_PROV_NAME,
        .ops = &s_fake_prov_ops,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_init((esp_wifi_service_prov_t)agent, &cfg));
}

static void create_service_with_fake_agent(fake_prov_agent_t *agent, esp_wifi_service_profile_mgr_t manager,
                                           const char *name, esp_wifi_service_t **service)
{
    fake_prov_agent_init(agent);
    esp_wifi_service_prov_t prov_list[] = {
        (esp_wifi_service_prov_t)agent,
    };
    const esp_wifi_service_config_t cfg = {
        .name = name,
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, service));
}

TEST_CASE("esp_wifi_service_copy_sta_field - 32-byte SSID and 64-byte PSK: copied intact and zero-filled",
          "[wifi_service][sta_config]")
{
    wifi_config_t sta = {0};
    char full_ssid[sizeof(sta.sta.ssid) + 1] = {0};
    char full_password[sizeof(sta.sta.password) + 1] = {0};
    memset(full_ssid, 's', sizeof(sta.sta.ssid));
    memset(full_password, 'p', sizeof(sta.sta.password));

    esp_wifi_service_copy_sta_field(sta.sta.ssid, sizeof(sta.sta.ssid), full_ssid);
    esp_wifi_service_copy_sta_field(sta.sta.password, sizeof(sta.sta.password), full_password);
    TEST_ASSERT_EQUAL_MEMORY(full_ssid, sta.sta.ssid, sizeof(sta.sta.ssid));
    TEST_ASSERT_EQUAL_MEMORY(full_password, sta.sta.password, sizeof(sta.sta.password));
    TEST_ASSERT_EQUAL_UINT8('s', sta.sta.ssid[sizeof(sta.sta.ssid) - 1]);
    TEST_ASSERT_EQUAL_UINT8('p', sta.sta.password[sizeof(sta.sta.password) - 1]);

    uint8_t field[sizeof(sta.sta.password)] = {0};
    uint8_t expected[sizeof(field)] = {0};
    memcpy(expected, "short", strlen("short"));
    esp_wifi_service_copy_sta_field(field, sizeof(field), "short");
    TEST_ASSERT_EQUAL_MEMORY(expected, field, sizeof(field));

    esp_wifi_service_copy_sta_field(field, sizeof(field), NULL);
    TEST_ASSERT_EACH_EQUAL_UINT8(0, field, sizeof(field));
}

TEST_CASE("wifi service create and query APIs - NULL handle or incomplete config: reject with ESP_ERR_INVALID_ARG",
          "[wifi_service][lifecycle]")
{
    esp_wifi_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(NULL, &service));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(&(esp_wifi_service_config_t) {0}, NULL));

    esp_wifi_service_config_t cfg = {
        .profile_manager = NULL,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(&cfg, &service));

    cfg.profile_manager = (esp_wifi_service_profile_mgr_t)0x1;
    cfg.prov_num = 1;
    cfg.prov_list = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NULL(service);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_destroy(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_get_profile_manager(NULL, &cfg.profile_manager));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_is_provisioning_running(NULL, &(bool) {false}));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_reeval(NULL));
}

TEST_CASE("wifi service create - no provisioning agents: service is initialized and idle",
          "[wifi_service][lifecycle][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NOT_NULL(service);

    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_get_state((const esp_service_t *)service, &state));
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_INITIALIZED, state);

    esp_wifi_service_profile_mgr_t got_manager = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_get_profile_manager(service, &got_manager));
    TEST_ASSERT_EQUAL_PTR(manager, got_manager);

    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_wifi_service_request_reeval(service));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service - default STA netif already exists: create fails with ESP_ERR_INVALID_STATE",
          "[wifi_service][lifecycle][timeout=30]")
{
    esp_err_t netif_ret = esp_netif_init();
    TEST_ASSERT_TRUE(netif_ret == ESP_OK || netif_ret == ESP_ERR_INVALID_STATE);
    esp_err_t loop_ret = esp_event_loop_create_default();
    TEST_ASSERT_TRUE(loop_ret == ESP_OK || loop_ret == ESP_ERR_INVALID_STATE);
    esp_netif_t *foreign_netif = esp_netif_create_default_wifi_sta();
    TEST_ASSERT_NOT_NULL(foreign_netif);
    TEST_ASSERT_EQUAL_PTR(foreign_netif, esp_netif_get_handle_from_ifkey(STA_NETIF_UT_IFKEY));

    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-duplicate-sta-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NULL(service);

    esp_netif_destroy_default_wifi(foreign_netif);
    TEST_ASSERT_NULL(esp_netif_get_handle_from_ifkey(STA_NETIF_UT_IFKEY));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));
    esp_wifi_service_t *second = NULL;
    const esp_wifi_service_config_t second_cfg = {
        .name = "wifi-service-duplicate-sta-2-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_create(&second_cfg, &second));
    TEST_ASSERT_NULL(second);
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_get_state((const esp_service_t *)service, &state));
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_INITIALIZED, state);
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_NULL(esp_netif_get_handle_from_ifkey(STA_NETIF_UT_IFKEY));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service create - valid selector retry policy: accepts the policy",
          "[wifi_service][selector][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    const uint32_t scan_retry_ms[] = {250, 1000, 5000};
    const esp_wifi_service_selector_cfg_t selector_cfg = {
        .retry = {
            .scan_retry_ms = scan_retry_ms,
            .scan_retry_num = (uint8_t)(sizeof(scan_retry_ms) / sizeof(scan_retry_ms[0])),
            .max_connect_retry = 3,
        },
    };
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-retry-policy-ut",
        .profile_manager = manager,
        .selector_policy = &selector_cfg,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NOT_NULL(service);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service create - invalid selector retry policy: rejects with ESP_ERR_INVALID_ARG",
          "[wifi_service][selector][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_t *service = NULL;
    esp_wifi_service_selector_cfg_t selector_cfg = {
        .retry = {
            .scan_retry_num = 1,
        },
    };
    esp_wifi_service_config_t cfg = {
        .name = "wifi-service-retry-policy-invalid-ut",
        .profile_manager = manager,
        .selector_policy = &selector_cfg,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NULL(service);

    const uint32_t zero_retry_ms[] = {1000, 0};
    selector_cfg.retry.scan_retry_ms = zero_retry_ms;
    selector_cfg.retry.scan_retry_num = (uint8_t)(sizeof(zero_retry_ms) / sizeof(zero_retry_ms[0]));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NULL(service);

    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service create and destroy - provisioning agent attached: callback binding follows the service",
          "[wifi_service][prov][lifecycle][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    fake_prov_agent_t agent;
    fake_prov_agent_init(&agent);
    esp_wifi_service_prov_t prov_list[] = {
        (esp_wifi_service_prov_t)&agent,
    };

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-prov-lifecycle-ut",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_NOT_NULL(agent.base.event_cb);
    TEST_ASSERT_NOT_NULL(agent.base.event_ctx);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_NULL(agent.base.event_cb);
    TEST_ASSERT_NULL(agent.base.event_ctx);

    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service destroy - provisioning agent stop fails once: destroy returns the agent error, then succeeds",
          "[wifi_service][prov][lifecycle][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    fake_prov_agent_t agent;
    fake_prov_agent_init(&agent);
    esp_wifi_service_prov_t prov_list[] = {(esp_wifi_service_prov_t)&agent};
    esp_wifi_service_config_t cfg = {
        .name = "wifi-service-destroy-retry-ut",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    esp_wifi_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    agent.fail_stop = true;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_destroy(service));
    esp_service_state_t state;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_get_state((esp_service_t *)service, &state));
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_STOPPING, state);
    TEST_ASSERT_TRUE(agent.started);
    TEST_ASSERT_NOT_NULL(agent.base.event_cb);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(2, agent.stop_count);
    TEST_ASSERT_FALSE(agent.started);
    TEST_ASSERT_NULL(agent.base.event_cb);
    TEST_ASSERT_NULL(agent.base.event_ctx);
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service - stop provisioning with a failing agent: returns the agent stop error",
          "[wifi_service][prov][lifecycle][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    fake_prov_agent_t agent;
    esp_wifi_service_t *service = NULL;
    create_service_with_fake_agent(&agent, manager, "wifi-service-stop-error-ut", &service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));

    agent.fail_stop = true;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_stop_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(agent.started);
    TEST_ASSERT_EQUAL_UINT(1, agent.stop_count);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    TEST_ASSERT_FALSE(agent.started);
    TEST_ASSERT_EQUAL_UINT(2, agent.stop_count);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service - queue-mode subscriber: provisioning payload stays stable",
          "[wifi_service][prov][events][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    fake_prov_agent_t agent;
    esp_wifi_service_t *service = NULL;
    create_service_with_fake_agent(&agent, manager, "wifi-service-queue-ut", &service);

    QueueHandle_t inbox = xQueueCreate(QUEUE_UT_QUEUE_LEN, sizeof(adf_event_delivery_t));
    TEST_ASSERT_NOT_NULL(inbox);
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED;
    info.target_queue = inbox;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_subscribe((esp_service_t *)service, &info));

    char ssid[] = "queue-mode-ssid";
    char password[] = "queue-mode-password";
    esp_wifi_service_prov_event_t event = {
        .name = FAKE_PROV_NAME,
        .data.credential = {
            .ssid = ssid,
            .password = password,
            .priority = QUEUE_UT_PRIORITY,
        },
    };
    esp_err_t ret = esp_wifi_service_prov_dispatch_event((esp_wifi_service_prov_t)&agent,
                                                         ESP_WIFI_SERVICE_PROV_EVT_CREDENTIAL_RECEIVED, &event);
    TEST_ASSERT_EQUAL(ESP_OK, ret);
    memset(ssid, 'x', sizeof(ssid));
    memset(password, 'x', sizeof(password));
    memset(&event, 0, sizeof(event));

    adf_event_delivery_t delivery = {0};
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(inbox, &delivery, pdMS_TO_TICKS(QUEUE_UT_RECV_MS)));
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED, delivery.event.event_id);
    TEST_ASSERT_EQUAL_UINT16(sizeof(esp_wifi_service_prov_event_t), delivery.event.payload_len);
    TEST_ASSERT_EQUAL_STRING("wifi-service-queue-ut", delivery.event.domain);
    const esp_wifi_service_prov_event_t *received = delivery.event.payload;
    TEST_ASSERT_NOT_NULL(received);
    TEST_ASSERT_EQUAL_STRING(FAKE_PROV_NAME, received->name);
    TEST_ASSERT_EQUAL_STRING("queue-mode-ssid", received->data.credential.ssid);
    TEST_ASSERT_EQUAL_STRING("queue-mode-password", received->data.credential.password);
    TEST_ASSERT_EQUAL_UINT8(QUEUE_UT_PRIORITY, received->data.credential.priority);

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_delivery_done((esp_service_t *)service, &delivery));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_unsubscribe((esp_service_t *)service, NULL,
                                                            ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED));
    vQueueDelete(inbox);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

static uint32_t blacklist_block_seconds(size_t slot)
{
    return (uint32_t)(BLACKLIST_UT_BLOCK_BASE + slot * BLACKLIST_UT_BLOCK_STEP);
}

TEST_CASE("wifi selector blacklist - NULL handle, NULL BSSID or zero duration: rejects with ESP_ERR_INVALID_ARG",
          "[wifi_service][selector][blacklist]")
{
    const uint8_t bssid[BLACKLIST_UT_BSSID_LEN] = {0x02, 0, 0, 0, 0, 0x01};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, wifi_sel_blacklist_init(NULL));
    TEST_ASSERT_FALSE(wifi_sel_blacklisted(NULL, bssid));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, wifi_sel_blacklist_add(NULL, bssid, blacklist_block_seconds(0)));
    wifi_sel_blacklist_deinit(NULL);

    wifi_sel_blacklist_handle_t blacklist = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_init(&blacklist));
    TEST_ASSERT_NOT_NULL(blacklist);
    TEST_ASSERT_FALSE(wifi_sel_blacklisted(blacklist, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, wifi_sel_blacklist_add(blacklist, NULL, blacklist_block_seconds(0)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, wifi_sel_blacklist_add(blacklist, bssid, 0));
    TEST_ASSERT_FALSE(wifi_sel_blacklisted(blacklist, bssid));
    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, bssid, blacklist_block_seconds(0)));
    TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssid));
    wifi_sel_blacklist_deinit(blacklist);
}

TEST_CASE("wifi selector blacklist - table full: evicts the entry that expires first",
          "[wifi_service][selector][blacklist]")
{
    uint8_t bssids[BLACKLIST_UT_TABLE_SLOTS + 1][BLACKLIST_UT_BSSID_LEN] = {0};
    for (size_t i = 0; i < sizeof(bssids) / sizeof(bssids[0]); ++i) {
        bssids[i][BLACKLIST_UT_BSSID_LEN - 1] = (uint8_t)(i + 1);
    }
    const size_t filled = BLACKLIST_UT_TABLE_SLOTS;
    const size_t newcomer = BLACKLIST_UT_TABLE_SLOTS;
    const uint32_t longest_block = blacklist_block_seconds(newcomer + 1);

    wifi_sel_blacklist_handle_t blacklist = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_init(&blacklist));
    for (size_t i = 0; i < filled; ++i) {
        TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, bssids[i], blacklist_block_seconds(i)));
        TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[i]));
    }

    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, bssids[newcomer], longest_block));
    TEST_ASSERT_FALSE(wifi_sel_blacklisted(blacklist, bssids[0]));
    TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[newcomer]));
    for (size_t i = 1; i < filled; ++i) {
        TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[i]));
    }

    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, bssids[1], blacklist_block_seconds(0)));
    TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[1]));
    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, bssids[0], longest_block));
    TEST_ASSERT_FALSE(wifi_sel_blacklisted(blacklist, bssids[1]));
    TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[0]));
    TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[newcomer]));
    for (size_t i = 2; i < filled; ++i) {
        TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, bssids[i]));
    }

    wifi_sel_blacklist_deinit(blacklist);
}

typedef struct {
    SemaphoreHandle_t              start;
    SemaphoreHandle_t              done;
    uint8_t                        bssids[BLACKLIST_UT_TABLE_SLOTS][BLACKLIST_UT_BSSID_LEN];
} blacklist_ut_shared_t;

typedef struct {
    blacklist_ut_shared_t         *shared;
    wifi_sel_blacklist_handle_t    blacklist;
    bool                           refresh;
    volatile uint32_t              failures;
    volatile uint32_t              completed;
} blacklist_ut_task_ctx_t;

static void blacklist_ut_task(void *arg)
{
    blacklist_ut_task_ctx_t *ctx = arg;
    const uint32_t slots = BLACKLIST_UT_TABLE_SLOTS;
    xSemaphoreTake(ctx->shared->start, portMAX_DELAY);
    for (uint32_t i = 0; i < BLACKLIST_UT_ITERATIONS; ++i) {
        const uint32_t slot = i % slots;
        const uint8_t *bssid = ctx->shared->bssids[slot];
        if (ctx->refresh) {
            if (wifi_sel_blacklist_add(ctx->blacklist, bssid, blacklist_block_seconds(slot)) != ESP_OK) {
                ctx->failures++;
            }
        } else if (!wifi_sel_blacklisted(ctx->blacklist, bssid)) {
            ctx->failures++;
        }
    }
    ctx->completed = BLACKLIST_UT_ITERATIONS;
    xSemaphoreGive(ctx->shared->done);
    vTaskDelete(NULL);
}

TEST_CASE("wifi selector blacklist - concurrent refresh and lookup: no corruption",
          "[wifi_service][selector][blacklist][reentrant][timeout=30]")
{
    blacklist_ut_shared_t shared = {0};
    shared.start = xSemaphoreCreateCounting(BLACKLIST_UT_TASK_COUNT, 0);
    shared.done = xSemaphoreCreateCounting(BLACKLIST_UT_TASK_COUNT, 0);
    TEST_ASSERT_NOT_NULL(shared.start);
    TEST_ASSERT_NOT_NULL(shared.done);

    wifi_sel_blacklist_handle_t blacklist = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_init(&blacklist));
    for (size_t i = 0; i < BLACKLIST_UT_TABLE_SLOTS; ++i) {
        shared.bssids[i][BLACKLIST_UT_BSSID_LEN - 1] = (uint8_t)(i + 1);
        TEST_ASSERT_EQUAL(ESP_OK, wifi_sel_blacklist_add(blacklist, shared.bssids[i], blacklist_block_seconds(i)));
    }

    blacklist_ut_task_ctx_t refresher = {
        .shared = &shared,
        .blacklist = blacklist,
        .refresh = true,
    };
    blacklist_ut_task_ctx_t looker = {
        .shared = &shared,
        .blacklist = blacklist,
    };
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(blacklist_ut_task, "bl_ut_refresh", BLACKLIST_UT_TASK_STACK, &refresher,
                                          BLACKLIST_UT_TASK_PRIO, NULL));
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(blacklist_ut_task, "bl_ut_lookup", BLACKLIST_UT_TASK_STACK, &looker,
                                          BLACKLIST_UT_TASK_PRIO, NULL));
    for (int i = 0; i < BLACKLIST_UT_TASK_COUNT; ++i) {
        xSemaphoreGive(shared.start);
    }
    for (int i = 0; i < BLACKLIST_UT_TASK_COUNT; ++i) {
        TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(shared.done, pdMS_TO_TICKS(BLACKLIST_UT_WAIT_MS)));
    }
    TEST_ASSERT_EQUAL_UINT32(BLACKLIST_UT_ITERATIONS, refresher.completed);
    TEST_ASSERT_EQUAL_UINT32(BLACKLIST_UT_ITERATIONS, looker.completed);
    TEST_ASSERT_EQUAL_UINT32(0, refresher.failures);
    TEST_ASSERT_EQUAL_UINT32(0, looker.failures);
    for (size_t i = 0; i < BLACKLIST_UT_TABLE_SLOTS; ++i) {
        TEST_ASSERT_TRUE(wifi_sel_blacklisted(blacklist, shared.bssids[i]));
    }

    vSemaphoreDelete(shared.start);
    vSemaphoreDelete(shared.done);
    wifi_sel_blacklist_deinit(blacklist);
}

#if CONFIG_WIFI_SERVICE_TEST_WITH_SSID
TEST_CASE("wifi service request connect - configured SSID: stores the enabled profile",
          "[wifi_service][connect][ssid][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-connect-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));

    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(service, ssid, password, 5, 0));

    esp_wifi_service_profile_t saved = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(manager, TEST_WIFI_SSID, &saved));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SSID, saved.ssid);
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_PASSWORD, saved.password);
    TEST_ASSERT_TRUE((saved.flags & ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED) != 0);
    TEST_ASSERT_EQUAL_UINT8(5, saved.priority);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service request connect - provisioning running: stops provisioning before connecting",
          "[wifi_service][connect][prov][ssid][timeout=45]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    fake_prov_agent_t agent;
    fake_prov_agent_init(&agent);
    esp_wifi_service_prov_t prov_list[] = {
        (esp_wifi_service_prov_t)&agent,
    };

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-prov-connect-ut",
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(agent.started);
    TEST_ASSERT_EQUAL_UINT(1, agent.start_count);

    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(service, ssid, password, 5, 0));

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);
    TEST_ASSERT_FALSE(agent.started);
    TEST_ASSERT_EQUAL_UINT(1, agent.stop_count);

    esp_wifi_service_profile_t saved = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(manager, TEST_WIFI_SSID, &saved));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_PASSWORD, saved.password);
    TEST_ASSERT_TRUE((saved.flags & ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED) != 0);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service request connect - configured AP in range: joins the AP and gets an IP address",
          "[wifi_service][connect][ssid][wifi][timeout=90]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-real-connect-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));

    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(service, ssid, password, 5, 45));

    wifi_ap_record_t ap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_sta_get_ap_info(&ap));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SSID, (const char *)ap.ssid);

    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    TEST_ASSERT_NOT_NULL(sta_netif);
    esp_netif_ip_info_t ip_info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_netif_get_ip_info(sta_netif, &ip_info));
    TEST_ASSERT_NOT_EQUAL_UINT32(0, ip_info.ip.addr);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service request connect - second configured AP: switches and keeps both profiles",
          "[wifi_service][connect][ssid][wifi][timeout=150]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);

    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-service-switch-connect-ut",
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &service));

    char first_ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(service, first_ssid, password, 5, 45));

    wifi_ap_record_t ap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_sta_get_ap_info(&ap));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SSID, (const char *)ap.ssid);

    char second_ssid[] = TEST_WIFI_SECOND_SSID;
    char second_password[] = TEST_WIFI_SECOND_PASS;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(service, second_ssid, second_password, 10, 60));

    memset(&ap, 0, sizeof(ap));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_sta_get_ap_info(&ap));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SECOND_SSID, (const char *)ap.ssid);

    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    TEST_ASSERT_NOT_NULL(sta_netif);
    esp_netif_ip_info_t ip_info = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_netif_get_ip_info(sta_netif, &ip_info));
    TEST_ASSERT_NOT_EQUAL_UINT32(0, ip_info.ip.addr);

    esp_wifi_service_profile_t saved = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(manager, TEST_WIFI_SECOND_SSID, &saved));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SECOND_PASS, saved.password);
    TEST_ASSERT_EQUAL_UINT8(10, saved.priority);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_WIFI_SERVICE_TEST_WITH_SSID */
