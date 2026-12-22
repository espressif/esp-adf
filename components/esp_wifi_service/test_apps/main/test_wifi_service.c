/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "unity.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "esp_service.h"
#include "esp_wifi_service.h"
#include "esp_wifi_service_comm.h"
#include "esp_wifi_service_prov.h"
#include "esp_wifi_service_scan.h"
#include "esp_wifi_service_sel_blacklist.h"
#include "test_wifi_service_storage.h"

/* Direct connection coverage:
 * ESP_ERR_INVALID_ARG: invalid request; ESP_ERR_INVALID_STATE: overlap, PREPARING cancellation,
 * cancellation by re-evaluation, provisioning start or service stop, reeval or stop while the selector scan
 * callback is removed, a request from a running mode change's callback, an explicit station disconnect, a
 * later legacy request taking over one that is still connecting, SSID rewrite combined with re-evaluation or
 * provisioning start from STA_CONFIG, and a legacy wait ended by provisioning start or service stop after the
 * request failed.
 * ESP_ERR_WIFI_PASSWORD: WIFI_REASON_AUTH_FAIL while connecting, for the extended and the legacy call, including
 * after leaving a previous AP.
 * ESP_FAIL: unavailable SSID, a preparing disconnect whose save fails, an interrupted-switch save failure, a
 * refused disconnect before the first attempt, a leaving request whose first attempt fails, and a legacy single
 * attempt. Recoverable terminal failures resume automatic selection after DIRECT_CONNECT_RESULT; a password
 * rejection and an external disconnect do not, including after leaving a previous AP.
 * ESP_ERR_TIMEOUT: total deadline, deadline passed before submission, and legacy single attempt, also through a
 * GOT IP of the previous AP.
 * ESP_OK: asynchronous submission, configured AP recovery, and a busy driver that releases the station.
 * ESP_ERR_WIFI_CONN: a retry is still refused after one bounded recovery.
 * ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT: one event per submitted request, also after a stale GOT_IP,
 * cancellation by re-evaluation, an expired deadline and a deadline passed before submission.
 * GOT IP of another netif: neither completes a wait nor is published. A payload-less GOT IP cannot be posted:
 * the Wi-Fi default handler of IDF dereferences it before this component sees the event.
 * Station config handed to the driver: all-channel scan ranked by signal unless a subscriber sets otherwise.
 */
#define DIRECT_UT_MISSING_SSID    "adf-ut-unavailable-72d916f4"
#define DIRECT_UT_OTHER_SSID      "adf-ut-rejected-72d916f4"
#define DIRECT_UT_LONG_SSID       "adf-ut-long-ssid-0123456789abcde"
#define DIRECT_UT_REWRITE_SSID    "adf-ut-long-other-0123456789abcd"
#define DIRECT_UT_ATTEMPTS        3
#define DIRECT_UT_WAIT_SEC        45
#define DIRECT_UT_SHORT_SEC       1
#define DIRECT_UT_TOLERANCE_MS    500
#define DIRECT_UT_EVENT_CAPACITY  12
#define DIRECT_UT_TASK_STACK      8192
#define DIRECT_UT_TASK_PRIO       (tskIDLE_PRIORITY + 1)

/* Scale the stimulus, not the watchdogs that guard asynchronous operations. */
#if CONFIG_WIFI_SERVICE_TEST_FAST
#define DIRECT_UT_CHANNEL_MS        10
#define DIRECT_UT_RSSI_DBM          (-75)
#define DRAIN_UT_BOUND_MS           200
#define DRAIN_UT_AFTER_DEADLINE_MS  (DIRECT_UT_SHORT_SEC * 1000 + DRAIN_UT_BOUND_MS)
#define DRAIN_UT_RSSI_PERIOD_MS     600
#define LEGACY_UT_IDLE_WAIT_SEC     2
#define LEGACY_UT_TIMEOUT_SEC       2
#else
#define DRAIN_UT_BOUND_MS           1000  /* First default scan retry interval */
#define DRAIN_UT_AFTER_DEADLINE_MS  DRAIN_UT_BOUND_MS
#define DRAIN_UT_RSSI_PERIOD_MS     5000  /* Default RSSI check period */
#define LEGACY_UT_IDLE_WAIT_SEC     9
#define LEGACY_UT_TIMEOUT_SEC       10
#endif  /* CONFIG_WIFI_SERVICE_TEST_FAST */

_Static_assert(sizeof(DIRECT_UT_LONG_SSID) - 1 == ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN,
               "DIRECT_UT_LONG_SSID must fill the whole STA SSID field");
_Static_assert(sizeof(DIRECT_UT_REWRITE_SSID) - 1 == ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN,
               "DIRECT_UT_REWRITE_SSID must fill the whole STA SSID field");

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

TEST_CASE("tcp_fin_pending - station TCP states: only an unacknowledged FIN of the station netif counts",
          "[wifi_service][lifecycle]")
{
    struct netif sta = {0};
    struct tcp_pcb pcb = {0};
    IP_ADDR4(&sta.ip_addr, 192, 0, 2, 1);
    pcb.local_ip = sta.ip_addr;
    pcb.state = ESTABLISHED;
    TEST_ASSERT_FALSE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    tcp_set_flags(&pcb, TF_CLOSEPEND);
    TEST_ASSERT_TRUE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    tcp_clear_flags(&pcb, TF_CLOSEPEND);
    pcb.state = FIN_WAIT_1;
    TEST_ASSERT_TRUE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    pcb.state = FIN_WAIT_2;
    TEST_ASSERT_FALSE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    pcb.state = CLOSING;
    TEST_ASSERT_TRUE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    pcb.state = LAST_ACK;
    TEST_ASSERT_TRUE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    pcb.netif_idx = netif_get_index(&sta) + 1;
    TEST_ASSERT_FALSE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    pcb.netif_idx = NETIF_NO_INDEX;
    IP_ADDR4(&pcb.local_ip, 192, 0, 2, 2);
    TEST_ASSERT_FALSE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
#if LWIP_IPV6
    IP_ADDR6_HOST(&pcb.local_ip, 0x20010db8, 0, 0, 1);
    TEST_ASSERT_FALSE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
    sta.ip6_addr[0] = pcb.local_ip;
    sta.ip6_addr_state[0] = IP6_ADDR_PREFERRED;
    TEST_ASSERT_TRUE(esp_wifi_service_tcp_fin_pending(&sta, &pcb));
#endif  /* LWIP_IPV6 */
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

typedef esp_err_t (*prov_reenter_ut_op_t)(esp_wifi_service_t *service);

/**
 * @brief  Mode change requested from a PROV_STOPPED callback
 */
typedef struct {
    esp_wifi_service_t   *service;  /*!< Service under test */
    prov_reenter_ut_op_t  op;       /*!< Mode change the callback requests */
    unsigned              calls;    /*!< Requests made from the callback */
    esp_err_t             result;   /*!< Result of the last request */
} prov_reenter_ut_t;

static void prov_reenter_ut_on_stopped(const adf_event_t *event, void *ctx)
{
    prov_reenter_ut_t *reenter = ctx;
    reenter->calls++;
    reenter->result = reenter->op(reenter->service);
}

static void prov_reenter_ut_subscribe(esp_wifi_service_t *service, prov_reenter_ut_t *reenter)
{
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_WIFI_SERVICE_EVENT_PROV_STOPPED;
    info.handler = prov_reenter_ut_on_stopped;
    info.handler_ctx = reenter;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_subscribe((esp_service_t *)service, &info));
}

TEST_CASE("wifi service - start provisioning requested from PROV_STOPPED: "
          "rejected with ESP_ERR_INVALID_STATE and the agent stays stopped",
          "[wifi_service][prov][reentrant][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    fake_prov_agent_t agent;
    esp_wifi_service_t *service = NULL;
    create_service_with_fake_agent(&agent, manager, "wifi-service-prov-reentrant-start-ut", &service);
    prov_reenter_ut_t reenter = {
        .service = service,
        .op = esp_wifi_service_start_provisioning,
    };
    prov_reenter_ut_subscribe(service, &reenter);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    TEST_ASSERT_TRUE(agent.started);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));

    TEST_ASSERT_EQUAL_UINT32(1, reenter.calls);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, reenter.result);
    TEST_ASSERT_FALSE(agent.started);
    TEST_ASSERT_EQUAL_UINT32(1, agent.start_count);
    TEST_ASSERT_EQUAL_UINT32(1, agent.stop_count);
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_unsubscribe((esp_service_t *)service, NULL, ADF_EVENT_ANY_ID));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("wifi service - mode change from a callback with no mode change in progress: succeeds",
          "[wifi_service][prov][reentrant][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_profile_mgr(&ram, &storage, &manager);
    esp_wifi_service_profile_t profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
    };
    strlcpy(profile.ssid, DIRECT_UT_MISSING_SSID, sizeof(profile.ssid));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_add(manager, &profile));
    fake_prov_agent_t agent;
    esp_wifi_service_t *service = NULL;
    create_service_with_fake_agent(&agent, manager, "wifi-service-prov-reentrant-idle-ut", &service);
    prov_reenter_ut_t reenter = {
        .service = service,
        .op = esp_wifi_service_request_reeval,
    };
    prov_reenter_ut_subscribe(service, &reenter);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_dispatch_event((esp_wifi_service_prov_t)&agent,
                                                                   ESP_WIFI_SERVICE_PROV_EVT_STOPPED, NULL));

    TEST_ASSERT_EQUAL_UINT32(1, reenter.calls);
    TEST_ASSERT_EQUAL(ESP_OK, reenter.result);
    TEST_ASSERT_FALSE(agent.started);
    TEST_ASSERT_EQUAL_UINT32(0, agent.stop_count);
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_FALSE(running);

    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_unsubscribe((esp_service_t *)service, NULL, ADF_EVENT_ANY_ID));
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

/**
 * @brief  Direct request re-entered from a connection event subscriber
 */
typedef struct {
    const char        *ssid;    /*!< SSID re-requested on the event; NULL keeps the subscriber idle */
    SemaphoreHandle_t  gate;    /*!< Never given, so the nested request's profile save stalls on it; NULL for no stall */
    bool               called;  /*!< Subscriber made the nested request */
    esp_err_t          result;  /*!< Result of the nested request */
} direct_ut_reenter_t;

/**
 * @brief  Direct connection test resources owned by one test case
 */
typedef struct {
    wifi_service_test_storage_ctx_t  ram;                /*!< In-memory profile storage */
    esp_config_storage_t             storage;            /*!< Storage handle */
    esp_wifi_service_profile_mgr_t   manager;            /*!< Profile manager */
    esp_wifi_service_t              *service;            /*!< Service under test */
    QueueHandle_t                    events;             /*!< Ordered connection events */
    SemaphoreHandle_t                done;               /*!< Blocking request completion */
    esp_err_t                        result;             /*!< Blocking request result */
    unsigned                         results;            /*!< DIRECT_CONNECT_RESULT events received */
    esp_err_t                        first_report;       /*!< Result carried by the first DIRECT_CONNECT_RESULT */
    esp_err_t                        reported;           /*!< Result carried by the last DIRECT_CONNECT_RESULT */
    char                             reported_ssid[33];  /*!< SSID carried by the last DIRECT_CONNECT_RESULT */
    bool                             drop_once;          /*!< Subscriber disconnects the station at the first association */
    const char                      *rewrite_ssid;       /*!< STA config subscriber replaces the SSID; NULL keeps it */
    bool                             cancel_reeval;      /*!< STA config subscriber requests re-evaluation */
    bool                             cancel_prov;        /*!< STA config subscriber starts provisioning */
    esp_err_t                        cancel_result;      /*!< Result of the STA config cancel call */
    bool                             set_pmf;            /*!< STA config subscriber marks PMF capable */
    bool                             fast_scan;          /*!< STA config subscriber requests a fast scan */
    wifi_scan_method_t               cfg_scan;           /*!< Scan method of the last STA config handed out */
    wifi_sort_method_t               cfg_sort;           /*!< Sort method of the last STA config handed out */
    bool                             late_ip_once;       /*!< Subscriber posts a GOT IP event at the first STA config */
    direct_ut_reenter_t              reenter;            /*!< Hook for the nested request from DIRECT_CONNECT_RESULT */
    direct_ut_reenter_t              on_failed;          /*!< Hook for the nested request from SELECTOR_SWITCH_FAILED */
    fake_prov_agent_t                agent;              /*!< Fake provisioning agent attached when attach_agent is set */
    bool                             attach_agent;       /*!< Create the service with the fake provisioning agent */
    volatile unsigned                probe_failed;       /*!< SELECTOR_ACCESS_FAILED events received */
    volatile unsigned                tp_degraded;        /*!< SELECTOR_THROUGHPUT_DEGRADED events received */
    unsigned                         probe_at_cfg;       /*!< probe_failed when the last STA_CONFIG was dispatched */
    unsigned                         tp_at_cfg;          /*!< tp_degraded when the last STA_CONFIG was dispatched */
} direct_ut_t;

/**
 * @brief  One queued Wi-Fi service event and the direct-connect result it carried
 */
typedef struct {
    uint16_t   id;                      /*!< Event identifier */
    esp_err_t  result;                  /*!< Result of DIRECT_CONNECT_RESULT; unused for other events */
    char       ssid[MAX_SSID_LEN + 1];  /*!< SSID of DIRECT_CONNECT_RESULT; empty for other events */
} direct_ut_queued_event_t;

/**
 * @brief  Handles kept in static storage so tearDown() can clean up after Unity longjmp()
 */
typedef struct {
    esp_wifi_service_t             *service;  /*!< Wi-Fi service handle */
    QueueHandle_t                   events;   /*!< Event capture queue */
    esp_wifi_service_profile_mgr_t  manager;  /*!< Profile manager handle */
    esp_config_storage_t            storage;  /*!< Config storage handle */
} direct_ut_live_t;

static direct_ut_live_t s_direct_ut_live;  /*!< Owned handles left open when a case aborts before close */

static void direct_ut_adjust_sta_config(direct_ut_t *ut, const adf_event_t *event)
{
    if (event->payload_len < sizeof(esp_wifi_service_sta_config_event_t)) {
        return;
    }
    wifi_config_t *config = ((const esp_wifi_service_sta_config_event_t *)event->payload)->config;
    ut->probe_at_cfg = ut->probe_failed;
    ut->tp_at_cfg = ut->tp_degraded;
    ut->cfg_scan = config->sta.scan_method;
    ut->cfg_sort = config->sta.sort_method;
    if (ut->rewrite_ssid) {
        esp_wifi_service_copy_sta_field(config->sta.ssid, sizeof(config->sta.ssid), ut->rewrite_ssid);
    }
    if (ut->set_pmf) {
        config->sta.pmf_cfg.capable = true;
    }
    if (ut->fast_scan) {
        config->sta.scan_method = WIFI_FAST_SCAN;
    }
}

static esp_err_t deadline_ut_on_write(void *ctx);

/* The driver always names the netif that received the address */
static esp_err_t direct_ut_post_got_ip(esp_netif_t *netif)
{
    ip_event_got_ip_t got_ip = {0};
    got_ip.esp_netif = netif;
    return esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip, sizeof(got_ip), DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ);
}

static esp_err_t direct_ut_post_disconnect(const char *ssid, uint8_t reason)
{
    wifi_event_sta_disconnected_t disconnected = {0};
    disconnected.ssid_len = (uint8_t)strlen(ssid);
    memcpy(disconnected.ssid, ssid, disconnected.ssid_len);
    disconnected.reason = reason;
    return esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disconnected, sizeof(disconnected),
                          DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ);
}

static void direct_ut_event(const adf_event_t *event, void *ctx)
{
    direct_ut_t *ut = ctx;
    direct_ut_queued_event_t queued = {
        .id = event->event_id,
    };
    /* Recorded before any hook runs, so the events of a nested request follow the event that started it */
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT &&
        event->payload_len >= sizeof(esp_wifi_service_direct_connect_result_t)) {
        const esp_wifi_service_direct_connect_result_t *report = event->payload;
        if (ut->results == 0) {
            ut->first_report = report->result;
        }
        ut->reported = report->result;
        strlcpy(ut->reported_ssid, report->ssid, sizeof(ut->reported_ssid));
        queued.result = report->result;
        strlcpy(queued.ssid, report->ssid, sizeof(queued.ssid));
        ut->results++;
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED ||
        event->event_id == ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED ||
        event->event_id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG ||
        event->event_id == ESP_WIFI_SERVICE_EVENT_STA_GOT_IP ||
        event->event_id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT) {
        xQueueSend(ut->events, &queued, 0);
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_CONNECTED && ut->drop_once) {
        ut->drop_once = false;
        esp_wifi_disconnect();
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG) {
        direct_ut_adjust_sta_config(ut, event);
        if (ut->cancel_reeval) {
            ut->cancel_reeval = false;
            ut->cancel_result = esp_wifi_service_request_reeval(ut->service);
        } else if (ut->cancel_prov) {
            ut->cancel_prov = false;
            ut->cancel_result = esp_wifi_service_start_provisioning(ut->service);
        }
        if (ut->late_ip_once) {
            ut->late_ip_once = false;
            TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_got_ip(esp_netif_get_handle_from_ifkey(STA_NETIF_UT_IFKEY)));
        }
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT && ut->reenter.ssid) {
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = ut->reenter.ssid,
            .max_attempts = 1,
        };
        ut->reenter.ssid = NULL;
        ut->reenter.called = true;
        ut->reenter.result = esp_wifi_service_request_connect_ex(ut->service, &cfg);
    }
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED && ut->on_failed.ssid) {
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = ut->on_failed.ssid,
            .max_attempts = 1,
            .wait_sec = DIRECT_UT_SHORT_SEC,
        };
        ut->on_failed.ssid = NULL;
        ut->on_failed.called = true;
        ut->ram.on_primary_write = deadline_ut_on_write;
        ut->ram.on_primary_write_ctx = ut->on_failed.gate;
        ut->on_failed.result = esp_wifi_service_request_connect_ex(ut->service, &cfg);
        ut->ram.on_primary_write = NULL;
        ut->ram.on_primary_write_ctx = NULL;
    }
    ut->probe_failed += event->event_id == ESP_WIFI_SERVICE_EVENT_SELECTOR_ACCESS_FAILED;
    ut->tp_degraded += event->event_id == ESP_WIFI_SERVICE_EVENT_SELECTOR_THROUGHPUT_DEGRADED;
}

static void direct_ut_open_with_policy(direct_ut_t *ut, const esp_wifi_service_selector_cfg_t *policy)
{
    s_direct_ut_live = (direct_ut_live_t) {0};
    create_profile_mgr(&ut->ram, &ut->storage, &ut->manager);
    s_direct_ut_live.storage = ut->storage;
    s_direct_ut_live.manager = ut->manager;
    if (ut->attach_agent) {
        fake_prov_agent_init(&ut->agent);
    }
    esp_wifi_service_prov_t prov_list[] = {
        (esp_wifi_service_prov_t)&ut->agent,
    };
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-direct-ut",
        .profile_manager = ut->manager,
        .prov_list = ut->attach_agent ? prov_list : NULL,
        .prov_num = ut->attach_agent ? 1 : 0,
        .selector_policy = policy,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&cfg, &ut->service));
    s_direct_ut_live.service = ut->service;
    ut->events = xQueueCreate(DIRECT_UT_EVENT_CAPACITY, sizeof(direct_ut_queued_event_t));
    TEST_ASSERT_NOT_NULL(ut->events);
    s_direct_ut_live.events = ut->events;
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.handler = direct_ut_event;
    info.handler_ctx = ut;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_subscribe((esp_service_t *)ut->service, &info));
}

static void direct_ut_open_with_bound(direct_ut_t *ut, uint32_t bound_ms)
{
#if CONFIG_WIFI_SERVICE_TEST_FAST
    /* Only the missing-AP fixture uses these timings. Keep real STA config, scans and events. */
    const esp_wifi_service_selector_cfg_t policy = {
        .triggers_mask = ESP_WIFI_SERVICE_SELECTOR_TRIGGER_RSSI_LOW,
        .select_order = {
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_PROBE_TRUSTED,
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_QUALITY,
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_PRIORITY,
        },
        .rssi = {
            .threshold_dbm = DIRECT_UT_RSSI_DBM,
            .check_period_ms = DRAIN_UT_RSSI_PERIOD_MS,
        },
        .retry = {
            .scan_retry_ms = &bound_ms,
            .scan_retry_num = 1,
        },
    };
    direct_ut_open_with_policy(ut, &policy);
    wifi_scan_default_params_t scan = WIFI_SCAN_PARAMS_DEFAULT_CONFIG();
    scan.scan_time.active.max = DIRECT_UT_CHANNEL_MS;
    scan.scan_time.passive = DIRECT_UT_CHANNEL_MS;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_set_scan_parameters(&scan));
#else
    direct_ut_open_with_policy(ut, NULL);
#endif  /* CONFIG_WIFI_SERVICE_TEST_FAST */
}

static void direct_ut_open(direct_ut_t *ut)
{
    direct_ut_open_with_bound(ut, DRAIN_UT_BOUND_MS);
}

static void direct_ut_release(direct_ut_live_t *live)
{
    if (live->service != NULL) {
        esp_service_event_unsubscribe((esp_service_t *)live->service, NULL, ADF_EVENT_ANY_ID);
        esp_wifi_service_destroy(live->service);
        live->service = NULL;
    }
    if (live->events != NULL) {
        vQueueDelete(live->events);
        live->events = NULL;
    }
    if (live->manager != NULL) {
        esp_wifi_service_profile_mgr_deinit(live->manager);
        live->manager = NULL;
    }
    if (live->storage != NULL) {
        esp_config_storage_deinit(live->storage);
        live->storage = NULL;
    }
}

void wifi_service_test_release_direct(void)
{
    direct_ut_release(&s_direct_ut_live);
}

static void direct_ut_close(direct_ut_t *ut)
{
    TEST_ASSERT_NOT_NULL(ut->service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_unsubscribe((esp_service_t *)ut->service, NULL, ADF_EVENT_ANY_ID));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(ut->service));
    ut->service = NULL;
    s_direct_ut_live.service = NULL;
    TEST_ASSERT_NOT_NULL(ut->events);
    vQueueDelete(ut->events);
    ut->events = NULL;
    s_direct_ut_live.events = NULL;
    esp_wifi_service_profile_mgr_deinit(ut->manager);
    ut->manager = NULL;
    s_direct_ut_live.manager = NULL;
    esp_config_storage_deinit(ut->storage);
    ut->storage = NULL;
    s_direct_ut_live.storage = NULL;
}

static bool direct_ut_take(direct_ut_t *ut, direct_ut_queued_event_t *item, TickType_t wait)
{
    if (xQueueReceive(ut->events, item, wait) != pdTRUE) {
        return false;
    }
    if (item->id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT) {
        ut->reported = item->result;
        strlcpy(ut->reported_ssid, item->ssid, sizeof(ut->reported_ssid));
    }
    return true;
}

static void direct_ut_expect(direct_ut_t *ut, uint16_t expected)
{
    direct_ut_queued_event_t item = {0};
    TEST_ASSERT_TRUE(direct_ut_take(ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    TEST_ASSERT_EQUAL_UINT16(expected, item.id);
}

/* A cancelled attempt may still report its disconnect before the result arrives */
static void direct_ut_expect_result(direct_ut_t *ut, esp_err_t expected)
{
    direct_ut_queued_event_t item = {0};
    do {
        TEST_ASSERT_TRUE(direct_ut_take(ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    } while (item.id != ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(expected, item.result);
}

static void direct_ut_expect_exhausted(direct_ut_t *ut, uint8_t attempts)
{
    direct_ut_queued_event_t item = {0};
    /* Late disconnects from a previous request can precede STA_CONFIG. */
    do {
        TEST_ASSERT_TRUE(direct_ut_take(ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    } while (item.id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_STA_CONFIG, item.id);
    unsigned disconnects = 0;
    while (direct_ut_take(ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ)) {
        if (item.id != ESP_WIFI_SERVICE_EVENT_DISCONNECTED) {
            break;
        }
        disconnects++;
    }
    /* Hosted may forward multiple events for one attempt. The driver wrapper checks the exact call count. */
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED, item.id);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(attempts, disconnects);
    direct_ut_expect(ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut->reported);
    TEST_ASSERT_EQUAL_STRING(DIRECT_UT_MISSING_SSID, ut->reported_ssid);
}

TEST_CASE("request_connect_ex - invalid request: no profile is stored", "[wifi_service][connect]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    esp_wifi_service_connect_cfg_t cfg = {.ssid = DIRECT_UT_MISSING_SSID};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(NULL, &cfg));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    cfg.max_attempts = 1;
    cfg.ssid = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    cfg.ssid = "";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    char oversized[ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN + 2];
    memset(oversized, 'x', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = '\0';
    cfg.ssid = oversized;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    cfg.ssid = DIRECT_UT_MISSING_SSID;
    cfg.password = oversized;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    cfg.password = NULL;
    cfg.prio = ESP_WIFI_SERVICE_PROFILE_PRIORITY_MAX + 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    uint8_t count = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_count(ut.manager, &count));
    TEST_ASSERT_EQUAL_UINT8(0, count);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - unavailable SSID: one or three attempts fail before the deadline",
          "[wifi_service][connect][timeout=100]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const uint8_t attempts[] = {1, DIRECT_UT_ATTEMPTS};
    for (size_t i = 0; i < sizeof(attempts) / sizeof(attempts[0]); ++i) {
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = DIRECT_UT_MISSING_SSID,
            .max_attempts = attempts[i],
            .wait_sec = DIRECT_UT_WAIT_SEC,
        };
        TickType_t start = xTaskGetTickCount();
        TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
        TEST_ASSERT_LESS_THAN_UINT32(DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ, xTaskGetTickCount() - start);
        direct_ut_expect_exhausted(&ut, cfg.max_attempts);
        TEST_ASSERT_EQUAL_UINT32(i + 1, ut.results);
    }
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - async retry: overlapping calls cannot change the profile",
          "[wifi_service][connect][timeout=60]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    char ssid[] = DIRECT_UT_MISSING_SSID;
    esp_wifi_service_connect_cfg_t cfg = {.ssid = ssid, .max_attempts = DIRECT_UT_ATTEMPTS};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    memset(ssid, 0, sizeof(ssid));
    char other[] = DIRECT_UT_OTHER_SSID;
    cfg.ssid = other;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_request_connect(ut.service, other, NULL, 0, 0));
    esp_wifi_service_profile_t saved = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_wifi_service_profile_mgr_get(ut.manager, other, &saved));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_MISSING_SSID, &saved));
    direct_ut_expect_exhausted(&ut, cfg.max_attempts);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - total deadline: cancelled attempt cannot consume the next request",
          "[wifi_service][connect][timeout=60]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = UINT8_MAX,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };
    TickType_t start = xTaskGetTickCount();
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TickType_t elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_INT_WITHIN(pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS), DIRECT_UT_SHORT_SEC * configTICK_RATE_HZ, elapsed);
    unsigned first_configs = 0;
    direct_ut_queued_event_t item = {0};
    do {
        TEST_ASSERT_TRUE(direct_ut_take(&ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
        first_configs += item.id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG;
    } while (item.id != ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, item.result);
    TEST_ASSERT_EQUAL_STRING(cfg.ssid, item.ssid);
    TEST_ASSERT_EQUAL_UINT32(1, first_configs);
    cfg.max_attempts = 1;
    cfg.wait_sec = DIRECT_UT_WAIT_SEC;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    /* Cancelling an unassociated station need not produce a disconnect. */
    direct_ut_expect_exhausted(&ut, cfg.max_attempts);
    TEST_ASSERT_EQUAL_UINT32(2, ut.results);
    direct_ut_close(&ut);
}

static void direct_ut_connect_task(void *arg)
{
    direct_ut_t *ut = arg;
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = UINT8_MAX,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    ut->result = esp_wifi_service_request_connect_ex(ut->service, &cfg);
    xSemaphoreGive(ut->done);
    vTaskDelete(NULL);
}

static esp_err_t direct_ut_stop_service(esp_wifi_service_t *service)
{
    return esp_service_stop((esp_service_t *)service);
}

/* The framework runs on_stop only from the RUNNING state, so a stop case starts the service first */
static void direct_ut_check_cancellation(esp_err_t (*cancel)(esp_wifi_service_t *), bool start_service)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    if (start_service) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_service_start((esp_service_t *)ut.service));
    }
    ut.done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(ut.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(direct_ut_connect_task, "connect_ut", DIRECT_UT_TASK_STACK, &ut,
                                          DIRECT_UT_TASK_PRIO, NULL));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    TEST_ASSERT_EQUAL(ESP_OK, cancel(ut.service));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ut.done, pdMS_TO_TICKS(QUEUE_UT_RECV_MS)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut.result);
    direct_ut_expect_result(&ut, ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    vSemaphoreDelete(ut.done);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - explicit re-evaluation: wakes a blocked caller",
          "[wifi_service][connect][reentrant][timeout=60]")
{
    direct_ut_check_cancellation(esp_wifi_service_request_reeval, false);
}

TEST_CASE("request_connect_ex - provisioning starts: cancels remaining attempts and wakes the caller",
          "[wifi_service][connect][reentrant][timeout=60]")
{
    direct_ut_check_cancellation(esp_wifi_service_start_provisioning, false);
}

TEST_CASE("request_connect_ex - service stops: cancels remaining attempts and wakes the caller",
          "[wifi_service][connect][reentrant][timeout=60]")
{
    direct_ut_check_cancellation(direct_ut_stop_service, true);
}

TEST_CASE("request_connect_ex - direct connect requested from DIRECT_CONNECT_RESULT during provisioning start: "
          "rejected and no profile is added",
          "[wifi_service][connect][prov][reentrant][timeout=30]")
{
    direct_ut_t ut = {
        .attach_agent = true,
    };
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t inflight = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &inflight));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);

    ut.reenter.ssid = DIRECT_UT_OTHER_SSID;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(ut.service));

    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(ut.service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_TRUE(ut.reenter.called);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut.reenter.result);
    esp_wifi_service_profile_t nested = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_OTHER_SSID, &nested));
    direct_ut_expect_result(&ut, ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - direct connect requested from SWITCH_FAILED: both connect results are reported",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    SemaphoreHandle_t gate = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(gate);
    direct_ut_t ut = {
        .on_failed = {
            .ssid = DIRECT_UT_OTHER_SSID,
            .gate = gate,
        },
    };
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t outer = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &outer));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    /* The nested request finishes inside the SWITCH_FAILED subscriber, so its outcome is reported first */
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect_result(&ut, ESP_ERR_TIMEOUT);
    direct_ut_expect_result(&ut, ESP_FAIL);
    const unsigned results = ut.results;
    const esp_err_t first_report = ut.first_report;
    const esp_err_t reported = ut.reported;
    const bool called = ut.on_failed.called;
    const esp_err_t nested_result = ut.on_failed.result;
    const uint32_t queued = uxQueueMessagesWaiting(ut.events);
    esp_wifi_service_profile_t nested = {0};
    esp_err_t stored = esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_OTHER_SSID, &nested);
    direct_ut_close(&ut);
    vSemaphoreDelete(gate);

    TEST_ASSERT_TRUE(called);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, nested_result);
    TEST_ASSERT_EQUAL(ESP_OK, stored);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, first_report);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_EQUAL_UINT32(2, results);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
}

TEST_CASE("request_connect_ex - GOT IP of another netif while connecting: not published, result reported once with "
          "ESP_FAIL",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    /* A real netif of another interface: the Wi-Fi default handler of IDF reads every posted address event */
    esp_netif_t *other_netif = esp_netif_create_default_wifi_ap();
    TEST_ASSERT_NOT_NULL(other_netif);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_got_ip(other_netif));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut.reported);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
    esp_netif_destroy_default_wifi(other_netif);
}

/* Legacy request blocked in its own task so that address events can be injected while it waits.
 * The test owns the descriptor: the task reads it again after the call returns. */
typedef struct {
    direct_ut_t *ut;        /*!< Fixture receiving the result */
    uint32_t     wait_sec;  /*!< Wait of the blocking call */
} legacy_ut_wait_t;

static void legacy_ut_wait_task(void *arg)
{
    legacy_ut_wait_t *wait = arg;
    char ssid[] = DIRECT_UT_MISSING_SSID;
    wait->ut->result = esp_wifi_service_request_connect(wait->ut->service, ssid, NULL, 0, wait->wait_sec);
    xSemaphoreGive(wait->ut->done);
    vTaskDelete(NULL);
}

static TickType_t legacy_ut_wait_start(legacy_ut_wait_t *wait)
{
    direct_ut_t *ut = wait->ut;
    ut->done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(ut->done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(legacy_ut_wait_task, "legacy_wait", DIRECT_UT_TASK_STACK, wait,
                                          DIRECT_UT_TASK_PRIO, NULL));
    direct_ut_expect(ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    return xTaskGetTickCount();
}

static void legacy_ut_wait_finish(legacy_ut_wait_t *wait, TickType_t start)
{
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(wait->ut->done, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    vSemaphoreDelete(wait->ut->done);
    wait->ut->done = NULL;
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(wait->wait_sec * configTICK_RATE_HZ - pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS),
                                        xTaskGetTickCount() - start);
}

TEST_CASE("request_connect - GOT IP of another netif after the request ended: the wait continues and no address is "
          "published",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    esp_netif_t *other_netif = esp_netif_create_default_wifi_ap();
    TEST_ASSERT_NOT_NULL(other_netif);
    legacy_ut_wait_t wait = {
        .ut = &ut,
        .wait_sec = LEGACY_UT_IDLE_WAIT_SEC,
    };
    TickType_t start = legacy_ut_wait_start(&wait);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_got_ip(other_netif));
    legacy_ut_wait_finish(&wait, start);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ut.result);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
    esp_netif_destroy_default_wifi(other_netif);
}

TEST_CASE("request_connect - GOT IP of the station after the request ended: the wait ends and the address is published",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    legacy_ut_wait_t wait = {
        .ut = &ut,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TickType_t start = legacy_ut_wait_start(&wait);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_got_ip(esp_netif_get_handle_from_ifkey(STA_NETIF_UT_IFKEY)));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_GOT_IP);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ut.done, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    TEST_ASSERT_LESS_THAN_UINT32(wait.wait_sec * configTICK_RATE_HZ - pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS),
                                 xTaskGetTickCount() - start);
    vSemaphoreDelete(ut.done);
    ut.done = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, ut.result);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - provisioning starts after the request ended: the wait ends with ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][prov][timeout=30]")
{
    direct_ut_t ut = {
        .attach_agent = true,
    };
    direct_ut_open(&ut);
    legacy_ut_wait_t wait = {
        .ut = &ut,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TickType_t start = legacy_ut_wait_start(&wait);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(ut.service));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ut.done, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    TEST_ASSERT_LESS_THAN_UINT32(wait.wait_sec * configTICK_RATE_HZ - pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS),
                                 xTaskGetTickCount() - start);
    vSemaphoreDelete(ut.done);
    ut.done = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut.result);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - service stops after the request ended: the wait ends with ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start((esp_service_t *)ut.service));
    legacy_ut_wait_t wait = {
        .ut = &ut,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TickType_t start = legacy_ut_wait_start(&wait);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop((esp_service_t *)ut.service));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ut.done, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    TEST_ASSERT_LESS_THAN_UINT32(wait.wait_sec * configTICK_RATE_HZ - pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS),
                                 xTaskGetTickCount() - start);
    vSemaphoreDelete(ut.done);
    ut.done = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut.result);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - authentication failure while connecting: no retry, result is ESP_ERR_WIFI_PASSWORD",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_AUTH_FAIL));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_ERR_WIFI_PASSWORD, ut.reported);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - authentication failure while connecting: the blocking call returns ESP_ERR_WIFI_PASSWORD "
          "at once",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    legacy_ut_wait_t wait = {
        .ut = &ut,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TickType_t start = legacy_ut_wait_start(&wait);
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_AUTH_FAIL));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_ERR_WIFI_PASSWORD);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(ut.done, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    TEST_ASSERT_LESS_THAN_UINT32(wait.wait_sec * configTICK_RATE_HZ - pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS),
                                 xTaskGetTickCount() - start);
    vSemaphoreDelete(ut.done);
    ut.done = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_WIFI_PASSWORD, ut.result);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - explicit disconnect while connecting: no retry, result is ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_ASSOC_LEAVE));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, ut.reported);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - re-evaluation cancels an async request: "
          "connect result is reported once with ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_reeval(ut.service));
    unsigned disconnects = 0;
    direct_ut_queued_event_t item = {0};
    do {
        TEST_ASSERT_TRUE(direct_ut_take(&ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
        disconnects += item.id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED;
    } while (item.id != ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, item.result);
    /* The driver reports the cancelled attempt before or after the result, on its own schedule */
    while (direct_ut_take(&ut, &item, pdMS_TO_TICKS(QUEUE_UT_RECV_MS))) {
        disconnects += item.id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED;
    }
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1, disconnects);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - deadline expires: connect result is reported once with ESP_ERR_TIMEOUT",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = UINT8_MAX,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };
    TickType_t start = xTaskGetTickCount();
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TickType_t elapsed = xTaskGetTickCount() - start;
    TEST_ASSERT_INT_WITHIN(pdMS_TO_TICKS(DIRECT_UT_TOLERANCE_MS), DIRECT_UT_SHORT_SEC * configTICK_RATE_HZ, elapsed);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect_result(&ut, ESP_ERR_TIMEOUT);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    direct_ut_close(&ut);
}

#define DEADLINE_UT_STALL_FACTOR  2  /* Profile save stall, in request deadlines */

/* Runs under the profile manager lock, so it must not call the profile manager or the service */
static esp_err_t deadline_ut_on_write(void *ctx)
{
    xSemaphoreTake((SemaphoreHandle_t)ctx, pdMS_TO_TICKS(DIRECT_UT_SHORT_SEC * DEADLINE_UT_STALL_FACTOR * 1000));
    return ESP_OK;
}

TEST_CASE("request_connect_ex - deadline passes before submission: no switch failure is emitted",
          "[wifi_service][connect][timeout=30]")
{
    SemaphoreHandle_t gate = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(gate);
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    ut.ram.on_primary_write = deadline_ut_on_write;
    ut.ram.on_primary_write_ctx = gate;
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    esp_wifi_service_profile_t saved = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_MISSING_SSID, &saved));
    TEST_ASSERT_EQUAL_STRING(DIRECT_UT_MISSING_SSID, saved.ssid);
    /* STA_CONFIG precedes the deadline check, so a disconnect seen before it is left over from an earlier case */
    direct_ut_queued_event_t item = {0};
    do {
        TEST_ASSERT_TRUE(direct_ut_take(&ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    } while (item.id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_STA_CONFIG, item.id);
    direct_ut_expect_result(&ut, ESP_ERR_TIMEOUT);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    vSemaphoreDelete(gate);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - unavailable SSID: legacy call waits for timeout",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    char ssid[] = DIRECT_UT_MISSING_SSID;
    const uint32_t wait_sec = LEGACY_UT_TIMEOUT_SEC;
    TickType_t start = xTaskGetTickCount();
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, wait_sec));
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(wait_sec * configTICK_RATE_HZ, xTaskGetTickCount() - start);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - GOT IP of the previous AP during preparation: legacy call keeps waiting until timeout",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.late_ip_once = true};
    direct_ut_open(&ut);
    char ssid[] = DIRECT_UT_MISSING_SSID;
    TickType_t start = xTaskGetTickCount();
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT,
                      esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, DIRECT_UT_SHORT_SEC));
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(DIRECT_UT_SHORT_SEC * configTICK_RATE_HZ, xTaskGetTickCount() - start);
    /* The address is still published; only the wait ignores it. The attempt ends on the driver's schedule */
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_GOT_IP);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - SSID rewritten by a STA config subscriber: request is rejected and retryable",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.rewrite_ssid = DIRECT_UT_REWRITE_SSID};
    direct_ut_open(&ut);
    esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    wifi_config_t applied = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_config(WIFI_IF_STA, &applied));
    TEST_ASSERT_NOT_EQUAL(0, memcmp(DIRECT_UT_REWRITE_SSID, applied.sta.ssid, ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN));
    esp_wifi_service_profile_t stored = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND,
                      esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_REWRITE_SSID, &stored));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));

    ut.rewrite_ssid = NULL;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - 32-byte SSID kept by a STA config subscriber: request is accepted",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.rewrite_ssid = DIRECT_UT_LONG_SSID};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_LONG_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - 32-byte SSID rewritten by a STA config subscriber: request is rejected",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.rewrite_ssid = DIRECT_UT_REWRITE_SSID};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_LONG_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));

    ut.rewrite_ssid = NULL;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - PMF-only change by a STA config subscriber: config reaches the driver",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.set_pmf = true};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    wifi_config_t applied = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_config(WIFI_IF_STA, &applied));
    TEST_ASSERT_TRUE(applied.sta.pmf_cfg.capable);
    uint8_t expected[sizeof(applied.sta.ssid)] = {0};
    memcpy(expected, cfg.ssid, strlen(cfg.ssid));
    TEST_ASSERT_EQUAL_MEMORY(expected, applied.sta.ssid, sizeof(expected));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - default station config: the driver ranks same-SSID APs by signal strength",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(WIFI_ALL_CHANNEL_SCAN, ut.cfg_scan);
    TEST_ASSERT_EQUAL(WIFI_CONNECT_AP_BY_SIGNAL, ut.cfg_sort);
    wifi_config_t applied = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_config(WIFI_IF_STA, &applied));
    TEST_ASSERT_EQUAL(WIFI_ALL_CHANNEL_SCAN, applied.sta.scan_method);
    TEST_ASSERT_EQUAL(WIFI_CONNECT_AP_BY_SIGNAL, applied.sta.sort_method);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - fast scan requested by a STA config subscriber: the driver receives the fast scan",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.fast_scan = true};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(WIFI_ALL_CHANNEL_SCAN, ut.cfg_scan);
    TEST_ASSERT_EQUAL(WIFI_CONNECT_AP_BY_SIGNAL, ut.cfg_sort);
    wifi_config_t applied = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_config(WIFI_IF_STA, &applied));
    TEST_ASSERT_EQUAL(WIFI_FAST_SCAN, applied.sta.scan_method);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect - SSID rewritten by a STA config subscriber: legacy call is rejected and retryable",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {.rewrite_ssid = DIRECT_UT_REWRITE_SSID};
    direct_ut_open(&ut);
    char ssid[] = DIRECT_UT_MISSING_SSID;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, 0));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));

    ut.rewrite_ssid = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, 0));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - SSID rewritten and re-evaluation from STA config: cancellation is returned",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {
        .rewrite_ssid = DIRECT_UT_REWRITE_SSID,
        .cancel_reeval = true,
    };
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(ESP_OK, ut.cancel_result);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, ut.results);
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - SSID rewritten and provisioning start from STA config: cancellation is returned",
          "[wifi_service][connect][prov][timeout=30]")
{
    direct_ut_t ut = {
        .rewrite_ssid = DIRECT_UT_REWRITE_SSID,
        .cancel_prov = true,
        .attach_agent = true,
    };
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    TEST_ASSERT_EQUAL(ESP_OK, ut.cancel_result);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    TEST_ASSERT_EQUAL_UINT32(0, ut.results);
    direct_ut_close(&ut);
}

#define PREPARING_DISC_UT_MARK      "preparing-disc-ut"
#define PREPARING_DISC_UT_MARK_LEN  (sizeof(PREPARING_DISC_UT_MARK) - 1)
#define PREPARING_DISC_UT_DISC_BIT  BIT0
#define PREPARING_DISC_UT_SCAN_BIT  BIT1

/**
 * @brief  Disconnect injected while a direct connect is still preparing
 */
typedef struct {
    EventGroupHandle_t            events;     /*!< Disconnect and scan synchronization */
    esp_event_handler_instance_t  disc_inst;  /*!< STA_DISCONNECTED handler after the selector */
    esp_event_handler_instance_t  scan_inst;  /*!< SCAN_DONE handler after scan init */
} preparing_disc_ut_t;

static void preparing_disc_ut_on_wifi(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    preparing_disc_ut_t *ut = arg;
    if (ut == NULL || ut->events == NULL || base != WIFI_EVENT) {
        return;
    }
    if (id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disc = event_data;
        if (disc == NULL || disc->ssid_len != (uint8_t)PREPARING_DISC_UT_MARK_LEN ||
            memcmp(disc->ssid, PREPARING_DISC_UT_MARK, PREPARING_DISC_UT_MARK_LEN) != 0) {
            return;
        }
        xEventGroupSetBits(ut->events, PREPARING_DISC_UT_DISC_BIT);
        return;
    }
    /* Same event loop: a scan counts only after the marked disconnect has been dispatched. */
    if (id == WIFI_EVENT_SCAN_DONE && (xEventGroupGetBits(ut->events) & PREPARING_DISC_UT_DISC_BIT) != 0) {
        xEventGroupSetBits(ut->events, PREPARING_DISC_UT_SCAN_BIT);
    }
}

static esp_err_t preparing_disc_ut_on_write(void *ctx)
{
    preparing_disc_ut_t *ut = ctx;
    wifi_event_sta_disconnected_t disc = {0};
    disc.ssid_len = (uint8_t)PREPARING_DISC_UT_MARK_LEN;
    memcpy(disc.ssid, PREPARING_DISC_UT_MARK, PREPARING_DISC_UT_MARK_LEN);
    const TickType_t wait = DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ;
    esp_err_t err = esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &disc, sizeof(disc), wait);
    if (err != ESP_OK) {
        return err;
    }
    EventBits_t got = xEventGroupWaitBits(ut->events, PREPARING_DISC_UT_DISC_BIT, pdFALSE, pdTRUE, wait);
    if ((got & PREPARING_DISC_UT_DISC_BIT) == 0) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_FAIL;
}

TEST_CASE("request_connect_ex - save fails after a preparing disconnect: selection scans again",
          "[wifi_service][connect][timeout=150]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t first = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = 1,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_wifi_service_request_connect_ex(ut.service, &first));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
    direct_ut_expect_result(&ut, ESP_FAIL);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));

    preparing_disc_ut_t prep = {0};
    prep.events = xEventGroupCreate();
    esp_err_t disc_reg = ESP_ERR_INVALID_STATE;
    esp_err_t scan_reg = ESP_ERR_INVALID_STATE;
    if (prep.events != NULL) {
        disc_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                       preparing_disc_ut_on_wifi, &prep, &prep.disc_inst);
        if (disc_reg == ESP_OK) {
            scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                                           preparing_disc_ut_on_wifi, &prep, &prep.scan_inst);
        }
    }
    esp_err_t saved = ESP_FAIL;
    EventBits_t bits = 0;
    esp_err_t absent = ESP_FAIL;
    if (disc_reg == ESP_OK && scan_reg == ESP_OK) {
        ut.ram.on_primary_write = preparing_disc_ut_on_write;
        ut.ram.on_primary_write_ctx = &prep;
        const esp_wifi_service_connect_cfg_t second = {
            .ssid = DIRECT_UT_OTHER_SSID,
            .max_attempts = 1,
            .wait_sec = DIRECT_UT_WAIT_SEC,
        };
        saved = esp_wifi_service_request_connect_ex(ut.service, &second);
        bits = xEventGroupWaitBits(prep.events, PREPARING_DISC_UT_SCAN_BIT, pdFALSE, pdTRUE,
                                   DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ);
        esp_wifi_service_profile_t rejected = {0};
        absent = esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_OTHER_SSID, &rejected);
    }
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    esp_err_t unreg_disc = ESP_OK;
    esp_err_t unreg_scan = ESP_OK;
    if (disc_reg == ESP_OK) {
        unreg_disc = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, prep.disc_inst);
    }
    if (scan_reg == ESP_OK) {
        unreg_scan = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, prep.scan_inst);
    }
    if (prep.events != NULL) {
        vEventGroupDelete(prep.events);
        prep.events = NULL;
    }
    direct_ut_close(&ut);
    TEST_ASSERT_EQUAL(ESP_OK, disc_reg);
    TEST_ASSERT_EQUAL(ESP_OK, scan_reg);
    TEST_ASSERT_EQUAL(ESP_OK, unreg_disc);
    TEST_ASSERT_EQUAL(ESP_OK, unreg_scan);
    TEST_ASSERT_EQUAL(ESP_FAIL, saved);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, absent);
    TEST_ASSERT_EQUAL_UINT32(PREPARING_DISC_UT_DISC_BIT | PREPARING_DISC_UT_SCAN_BIT,
                             bits & (PREPARING_DISC_UT_DISC_BIT | PREPARING_DISC_UT_SCAN_BIT));
}

#if CONFIG_WIFI_SERVICE_TEST_WITH_SSID
TEST_CASE("request_connect_ex - explicit disconnect during the first association: the request ends and the next SSID "
          "still connects",
          "[wifi_service][connect][ssid][wifi][timeout=120]")
{
    direct_ut_t ut = {.drop_once = true};
    direct_ut_open(&ut);
    esp_wifi_service_connect_cfg_t cfg = {
        .ssid = TEST_WIFI_SSID,
        .password = TEST_WIFI_PASSWORD,
        .max_attempts = DIRECT_UT_ATTEMPTS,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    cfg.ssid = TEST_WIFI_SECOND_SSID;
    cfg.password = TEST_WIFI_SECOND_PASS;
    cfg.max_attempts = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    wifi_ap_record_t ap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_sta_get_ap_info(&ap));
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SECOND_SSID, (const char *)ap.ssid);
    direct_ut_expect_result(&ut, ESP_OK);
    TEST_ASSERT_EQUAL_UINT32(2, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

TEST_CASE("request_connect_ex - explicit disconnect during an asynchronous association: reported once with "
          "ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][ssid][wifi][timeout=120]")
{
    direct_ut_t ut = {.drop_once = true};
    direct_ut_open(&ut);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = TEST_WIFI_SSID,
        .password = TEST_WIFI_PASSWORD,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &cfg));
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    direct_ut_expect_result(&ut, ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut.events));
    direct_ut_close(&ut);
}

#define RESUME_UT_SCAN_BIT            BIT0
#define RESUME_UT_SCAN_WAIT_MS        8000
#define RESUME_UT_CONNECT_ATTEMPTS    1
#define RESUME_UT_EVENT_MAX           8
#define RESUME_UT_MONITOR_URL         "http://192.0.2.1/"  /* TEST-NET-1: the checks need no Internet access */
#define RESUME_UT_MONITOR_TIMEOUT_MS  1000
#define RESUME_UT_MONITOR_KBPS        1
#define RESUME_UT_MONITOR_BYTES       1024
#define RESUME_UT_MONITOR_DEGRADED    1
#define RESUME_UT_MONITOR_WAIT_MS     20000  /* A restarted monitor's first check took about half that on target */
#define RESUME_UT_MONITOR_POLL_MS     100

/* No trigger is enabled, so a failed monitor check never starts a selection scan of its own */
static const esp_wifi_service_selector_cfg_t s_resume_ut_policy = {
    .probe = {
        .url        = RESUME_UT_MONITOR_URL,
        .timeout_ms = RESUME_UT_MONITOR_TIMEOUT_MS,
    },
    .throughput = {
        .url                             = RESUME_UT_MONITOR_URL,
        .min_kbps                        = RESUME_UT_MONITOR_KBPS,
        .max_bytes                       = RESUME_UT_MONITOR_BYTES,
        .timeout_ms                      = RESUME_UT_MONITOR_TIMEOUT_MS,
        .throughput_degraded_consecutive = RESUME_UT_MONITOR_DEGRADED,
    },
};

/**
 * @brief  Completion signal of the selection scan that follows a failed direct request
 */
typedef struct {
    EventGroupHandle_t            events;  /*!< SCAN_DONE bit */
    esp_event_handler_instance_t  inst;    /*!< SCAN_DONE handler registered after the join */
} resume_ut_scan_t;

static void resume_ut_on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    resume_ut_scan_t *scan = arg;
    if (scan == NULL || scan->events == NULL || base != WIFI_EVENT || id != WIFI_EVENT_SCAN_DONE) {
        return;
    }
    xEventGroupSetBits(scan->events, RESUME_UT_SCAN_BIT);
}

static unsigned resume_ut_collect_events(direct_ut_t *ut, uint16_t *events, unsigned max)
{
    unsigned count = 0;
    direct_ut_queued_event_t item = {0};
    while (count < max && direct_ut_take(ut, &item, pdMS_TO_TICKS(QUEUE_UT_RECV_MS))) {
        events[count] = item.id;
        count++;
    }
    return count;
}

static bool resume_ut_wait_monitor_events(direct_ut_t *ut)
{
    const TickType_t limit = pdMS_TO_TICKS(RESUME_UT_MONITOR_WAIT_MS);
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        bool reported = true;
#if CONFIG_WIFI_SERVICE_SELECTOR_PROBE_ENABLE
        reported = reported && ut->probe_failed > ut->probe_at_cfg;
#endif  /* CONFIG_WIFI_SERVICE_SELECTOR_PROBE_ENABLE */
#if CONFIG_WIFI_SERVICE_SELECTOR_THROUGHPUT_ENABLE
        reported = reported && ut->tp_degraded > ut->tp_at_cfg;
#endif  /* CONFIG_WIFI_SERVICE_SELECTOR_THROUGHPUT_ENABLE */
        if (reported || xTaskGetTickCount() - start >= limit) {
            return reported;
        }
        vTaskDelay(pdMS_TO_TICKS(RESUME_UT_MONITOR_POLL_MS));
    }
}

static void resume_ut_join_ap(direct_ut_t *ut)
{
    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect(ut->service, ssid, password, 0, DIRECT_UT_WAIT_SEC));
    const TickType_t wait = DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ;
    direct_ut_queued_event_t item = {0};
    unsigned configs = 0;
    unsigned got_ip = 0;
    bool reported = false;
    esp_err_t connect_result = ESP_FAIL;
    /* Two handlers publish GOT_IP and the result; their order follows the registration order */
    do {
        TEST_ASSERT_TRUE(direct_ut_take(ut, &item, wait));
        configs += item.id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG;
        got_ip += item.id == ESP_WIFI_SERVICE_EVENT_STA_GOT_IP;
        if (item.id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT) {
            reported = true;
            connect_result = item.result;
        }
    } while (!reported || !got_ip);
    wifi_ap_record_t ap = {0};
    const bool associated = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    TEST_ASSERT_EQUAL_UINT32(1, configs);
    TEST_ASSERT_EQUAL(ESP_OK, connect_result);
    TEST_ASSERT_EQUAL_UINT32(0, uxQueueMessagesWaiting(ut->events));
    TEST_ASSERT_TRUE(associated);
    TEST_ASSERT_EQUAL_STRING(TEST_WIFI_SSID, (const char *)ap.ssid);
}

/**
 * @brief  Outcome of a direct request rejected while the station stays associated
 */
typedef struct {
    esp_err_t    scan_reg;                     /*!< Result of registering the SCAN_DONE handler */
    esp_err_t    result;                       /*!< Result of the direct request */
    EventBits_t  scan_bits;                    /*!< SCAN_DONE event group bits after the request */
    bool         associated;                   /*!< Station still associated afterwards */
    bool         monitors_reported;            /*!< Every compiled monitor reported an event since the request's STA_CONFIG */
    unsigned     results;                      /*!< DIRECT_CONNECT_RESULT events received; the rejected request adds none */
    unsigned     event_count;                  /*!< Public events collected after the request */
    uint16_t     events[RESUME_UT_EVENT_MAX];  /*!< Public events in arrival order */
} resume_ut_rejected_t;

static void resume_ut_run_rejected(resume_ut_rejected_t *out)
{
    direct_ut_t ut = {0};
    direct_ut_open_with_policy(&ut, &s_resume_ut_policy);
    resume_ut_scan_t scan = {
        .events = xEventGroupCreate(),
    };
    esp_err_t scan_unreg = ESP_OK;
    if (scan.events != NULL) {
        resume_ut_join_ap(&ut);
        out->scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                                            resume_ut_on_scan_done, &scan, &scan.inst);
        xEventGroupClearBits(scan.events, RESUME_UT_SCAN_BIT);
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = DIRECT_UT_MISSING_SSID,
            .max_attempts = RESUME_UT_CONNECT_ATTEMPTS,
            .wait_sec = DIRECT_UT_WAIT_SEC,
        };
        ut.rewrite_ssid = DIRECT_UT_REWRITE_SSID;
        out->result = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        out->scan_bits = xEventGroupWaitBits(scan.events, RESUME_UT_SCAN_BIT, pdTRUE, pdTRUE,
                                             pdMS_TO_TICKS(RESUME_UT_SCAN_WAIT_MS));
        out->monitors_reported = resume_ut_wait_monitor_events(&ut);
        wifi_ap_record_t ap = {0};
        out->associated = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        out->results = ut.results;
        out->event_count = resume_ut_collect_events(&ut, out->events, RESUME_UT_EVENT_MAX);
    }
    if (out->scan_reg == ESP_OK) {
        scan_unreg = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, scan.inst);
    }
    direct_ut_close(&ut);
    if (scan.events != NULL) {
        vEventGroupDelete(scan.events);
    }
    TEST_ASSERT_NOT_NULL(scan.events);
    TEST_ASSERT_EQUAL(ESP_OK, scan_unreg);
}

TEST_CASE("request_connect_ex - rejected while associated: health monitors and selection resume",
          "[wifi_service][connect][ssid][wifi][timeout=120]")
{
    resume_ut_rejected_t out = {
        .scan_reg = ESP_ERR_INVALID_STATE,
        .result = ESP_ERR_NO_MEM,
    };
    resume_ut_run_rejected(&out);
    TEST_ASSERT_EQUAL(ESP_OK, out.scan_reg);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, out.result);
    TEST_ASSERT_EQUAL_UINT32(1, out.event_count);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_STA_CONFIG, out.events[0]);
    TEST_ASSERT_EQUAL_UINT32(1, out.results);
    TEST_ASSERT_TRUE(out.associated);
    TEST_ASSERT_TRUE((out.scan_bits & RESUME_UT_SCAN_BIT) != 0);
#if CONFIG_WIFI_SERVICE_SELECTOR_PROBE_ENABLE || CONFIG_WIFI_SERVICE_SELECTOR_THROUGHPUT_ENABLE
    /* The request stops the monitors before it dispatches STA_CONFIG, so only the restarted ones report */
    TEST_ASSERT_TRUE(out.monitors_reported);
#endif  /* CONFIG_WIFI_SERVICE_SELECTOR_PROBE_ENABLE || CONFIG_WIFI_SERVICE_SELECTOR_THROUGHPUT_ENABLE */
}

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

#define INTERRUPT_UT_WAIT_MS       (DIRECT_UT_WAIT_SEC * 1000)
#define INTERRUPT_UT_LOW_PRIORITY  0
#define INTERRUPT_UT_ATTEMPTS      1
#define INTERRUPT_UT_SWITCH_BIT    BIT0
#define INTERRUPT_UT_ENTER_BIT     BIT1
#define INTERRUPT_UT_SCAN_BIT      BIT2
#define INTERRUPT_UT_REEVAL_BIT    BIT3
#define INTERRUPT_UT_STEP(err, expr)  do {  \
    if ((err) == ESP_OK) {                  \
        (err) = (expr);                     \
    }                                       \
} while (0)

static const uint8_t s_interrupt_ut_zero_bssid[ESP_WIFI_SERVICE_SELECTOR_BSSID_LEN];
static const esp_wifi_service_selector_cfg_t s_interrupt_ut_policy = {
    .select_order = {
        ESP_WIFI_SERVICE_SELECTOR_CRITERION_PRIORITY,
        ESP_WIFI_SERVICE_SELECTOR_CRITERION_QUALITY,
        ESP_WIFI_SERVICE_SELECTOR_CRITERION_PROBE_TRUSTED,
    },
};

/**
 * @brief  State for one interrupted automatic switch
 */
typedef struct {
    wifi_service_test_storage_ctx_t  ram;             /*!< Profile storage */
    esp_config_storage_t             storage;         /*!< Storage handle */
    esp_wifi_service_profile_mgr_t   manager;         /*!< Profile manager */
    esp_wifi_service_t              *service;         /*!< Service under test */
    EventGroupHandle_t               events;          /*!< Switch, scan, and reeval sync */
    esp_event_handler_instance_t     scan_inst;       /*!< SCAN_DONE handler registered after create */
    bool                             hold_direct;     /*!< First real switch waits for the direct connect */
    bool                             switch_armed;    /*!< This scan already emitted a real switch */
    bool                             resumed;         /*!< A later scan selected an AP */
    bool                             cancel;          /*!< Hook starts reeval instead of failing the save */
    bool                             first_settled;   /*!< Early return finished before the hook continued */
    bool                             enter_wait_ok;   /*!< Switch callback received the direct-connect enter */
    bool                             cleanup_wake;    /*!< ENTER_BIT from cleanup is not a direct-connect enter */
    bool                             reeval_running;  /*!< Reeval task still owns the service */
    esp_err_t                        reeval_result;   /*!< Explicit reeval result */
} interrupt_ut_t;

static bool interrupt_ut_wait(interrupt_ut_t *ut, EventBits_t bit)
{
    EventBits_t got = xEventGroupWaitBits(ut->events, bit, pdTRUE, pdTRUE, pdMS_TO_TICKS(INTERRUPT_UT_WAIT_MS));
    return (got & bit) != 0;
}

static void interrupt_ut_on_scan(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    interrupt_ut_t *ut = arg;
    if (ut == NULL || base != WIFI_EVENT || id != WIFI_EVENT_SCAN_DONE || event_data == NULL || !ut->switch_armed) {
        return;
    }
    /* Startup scan_cancel_all never sets switch_armed, so it cannot consume this bit. */
    ut->switch_armed = false;
    xEventGroupSetBits(ut->events, INTERRUPT_UT_SCAN_BIT);
}

static void interrupt_ut_on_service(const adf_event_t *event, void *ctx)
{
    interrupt_ut_t *ut = ctx;
    const esp_wifi_service_selector_switch_t *sw = event->payload;
    if (event->event_id != ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCHING || sw == NULL ||
        event->payload_len < sizeof(*sw) ||
        memcmp(sw->from_bssid, s_interrupt_ut_zero_bssid, sizeof(s_interrupt_ut_zero_bssid)) == 0 ||
        memcmp(sw->to_bssid, s_interrupt_ut_zero_bssid, sizeof(s_interrupt_ut_zero_bssid)) == 0) {
        return;
    }
    ut->switch_armed = true;
    if (!ut->hold_direct) {
        ut->resumed = true;
        return;
    }
    /* Unity performs the direct connect. This callback only waits until that save has entered. */
    ut->hold_direct = false;
    xEventGroupSetBits(ut->events, INTERRUPT_UT_SWITCH_BIT);
    ut->enter_wait_ok = interrupt_ut_wait(ut, INTERRUPT_UT_ENTER_BIT) && !ut->cleanup_wake;
}

static void interrupt_ut_reeval_task(void *arg)
{
    interrupt_ut_t *ut = arg;
    ut->reeval_result = esp_wifi_service_request_reeval(ut->service);
    xEventGroupSetBits(ut->events, INTERRUPT_UT_REEVAL_BIT);
    vTaskDelete(NULL);
}

static esp_err_t interrupt_ut_on_write(void *ctx)
{
    interrupt_ut_t *ut = ctx;
    xEventGroupSetBits(ut->events, INTERRUPT_UT_ENTER_BIT);
    /* The event loop leaves the switch callback, then the later SCAN_DONE handler sets this bit. */
    if (!interrupt_ut_wait(ut, INTERRUPT_UT_SCAN_BIT)) {
        return ESP_FAIL;
    }
    ut->first_settled = true;
    UBaseType_t priority = uxTaskPriorityGet(NULL) + 1;
    if (!ut->cancel || priority >= configMAX_PRIORITIES) {
        return ESP_FAIL;
    }
    /* Same core and higher priority, so create returns only after reeval blocks on the service mode lock. */
    ut->reeval_running = xTaskCreatePinnedToCore(interrupt_ut_reeval_task, "int_reeval_ut", DIRECT_UT_TASK_STACK, ut,
                                                 priority, NULL, xPortGetCoreID())
                         == pdPASS;
    return ut->reeval_running ? ESP_OK : ESP_FAIL;
}

static esp_err_t interrupt_ut_cleanup(interrupt_ut_t *ut)
{
    ut->cleanup_wake = true;
    if (ut->events != NULL) {
        xEventGroupSetBits(ut->events, INTERRUPT_UT_ENTER_BIT);
    }
    ut->ram.on_primary_write = NULL;
    esp_err_t err = ESP_OK;
    if (ut->scan_inst != NULL) {
        /* The loop task holds its mutex while this callback runs, so unregister returns after it leaves. */
        err = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, ut->scan_inst);
        ut->scan_inst = NULL;
    }
    if (ut->reeval_running) {
        xEventGroupWaitBits(ut->events, INTERRUPT_UT_REEVAL_BIT, pdTRUE, pdTRUE, portMAX_DELAY);
    }
    if (ut->service != NULL) {
        esp_err_t unsub = esp_service_event_unsubscribe((esp_service_t *)ut->service, NULL, ADF_EVENT_ANY_ID);
        esp_err_t destroyed = esp_wifi_service_destroy(ut->service);
        err = err != ESP_OK ? err : (unsub != ESP_OK ? unsub : destroyed);
    }
    if (ut->manager != NULL) {
        esp_wifi_service_profile_mgr_deinit(ut->manager);
    }
    if (ut->storage != NULL) {
        esp_config_storage_deinit(ut->storage);
    }
    if (ut->events != NULL) {
        vEventGroupDelete(ut->events);
    }
    return err;
}

static void interrupt_ut_run(bool cancel)
{
    interrupt_ut_t ut = {
        .hold_direct = true,
        .cancel = cancel,
        .reeval_result = ESP_FAIL,
    };
    create_profile_mgr(&ut.ram, &ut.storage, &ut.manager);
    ut.events = xEventGroupCreate();
    const esp_wifi_service_config_t cfg = {
        .name = "wifi-interrupt-ut",
        .profile_manager = ut.manager,
        .selector_policy = &s_interrupt_ut_policy,
    };
    esp_err_t setup = ut.events == NULL ? ESP_ERR_NO_MEM : esp_wifi_service_create(&cfg, &ut.service);
    /* Scan init already registered SCAN_DONE. This later handler runs after that callback returns. */
    INTERRUPT_UT_STEP(setup, (esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                                                  interrupt_ut_on_scan, &ut, &ut.scan_inst)));
    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.handler = interrupt_ut_on_service;
    sub.handler_ctx = &ut;
    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    esp_wifi_service_profile_t better = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = ESP_WIFI_SERVICE_PROFILE_PRIORITY_MAX,
    };
    strlcpy(better.ssid, TEST_WIFI_SECOND_SSID, sizeof(better.ssid));
    strlcpy(better.password, TEST_WIFI_SECOND_PASS, sizeof(better.password));
    INTERRUPT_UT_STEP(setup, (esp_service_event_subscribe((esp_service_t *)ut.service, &sub)));
    INTERRUPT_UT_STEP(setup, (esp_wifi_service_request_connect(ut.service, ssid, password, INTERRUPT_UT_LOW_PRIORITY,
                                                               DIRECT_UT_WAIT_SEC)));
    INTERRUPT_UT_STEP(setup, (esp_wifi_service_profile_mgr_add(ut.manager, &better)));
    bool switched = false;
    if (setup == ESP_OK) {
        setup = esp_wifi_service_request_reeval(ut.service);
        switched = setup == ESP_OK && interrupt_ut_wait(&ut, INTERRUPT_UT_SWITCH_BIT);
    }
    esp_err_t connected = ESP_FAIL;
    if (switched) {
        ut.ram.on_primary_write = interrupt_ut_on_write;
        ut.ram.on_primary_write_ctx = &ut;
        const esp_wifi_service_connect_cfg_t connect_cfg = {
            .ssid = DIRECT_UT_OTHER_SSID,
            .prio = INTERRUPT_UT_LOW_PRIORITY,
            .max_attempts = INTERRUPT_UT_ATTEMPTS,
        };
        connected = esp_wifi_service_request_connect_ex(ut.service, &connect_cfg);
    }
    bool reeval_done = !cancel;
    if (ut.reeval_running) {
        reeval_done = interrupt_ut_wait(&ut, INTERRUPT_UT_REEVAL_BIT);
        ut.reeval_running = !reeval_done;
    }
    bool second = ut.first_settled && interrupt_ut_wait(&ut, INTERRUPT_UT_SCAN_BIT);
    esp_wifi_service_profile_t saved = {0};
    esp_err_t rejected = esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_OTHER_SSID, &saved);
    esp_err_t cleanup = interrupt_ut_cleanup(&ut);
    TEST_ASSERT_EQUAL(ESP_OK, setup);
    TEST_ASSERT_TRUE(ut.enter_wait_ok);
    TEST_ASSERT_TRUE(switched && ut.first_settled && ut.resumed && second);
    TEST_ASSERT_EQUAL(cancel ? ESP_ERR_INVALID_STATE : ESP_FAIL, connected);
    TEST_ASSERT_EQUAL(cancel ? ESP_OK : ESP_ERR_NOT_FOUND, rejected);
    if (cancel) {
        TEST_ASSERT_TRUE(reeval_done);
        TEST_ASSERT_EQUAL(ESP_OK, ut.reeval_result);
    }
    TEST_ASSERT_EQUAL(ESP_OK, cleanup);
}

TEST_CASE("request_connect - save fails after an interrupted switch: selection continues",
          "[wifi_service][connect][ssid][wifi][timeout=300]")
{
    interrupt_ut_run(false);
}

TEST_CASE("request_reeval - explicit cancel after an interrupted switch: selection continues",
          "[wifi_service][connect][ssid][wifi][reentrant][timeout=300]")
{
    interrupt_ut_run(true);
}

#endif  /* CONFIG_WIFI_SERVICE_TEST_WITH_SSID */

#if CONFIG_FREERTOS_THREAD_LOCAL_STORAGE_POINTERS > 1

/* Index 0 is pthread and lwIP TLS. This test binds the next slot on its own task. */
#define SCAN_WRAP_TLS_INDEX         1
#define SCAN_WRAP_COOKIE            0x53434E57u
#define SCAN_WRAP_CONNECT_ATTEMPTS  1
#define SCAN_WRAP_WAIT_SEC          0

_Static_assert(SCAN_WRAP_TLS_INDEX > 0, "scan wrap TLS must not use pthread slot 0");
_Static_assert(SCAN_WRAP_TLS_INDEX < CONFIG_FREERTOS_THREAD_LOCAL_STORAGE_POINTERS,
               "scan wrap TLS index exceeds configured user slots");

/**
 * @brief  Scan-cleanup interleaving state bound to the calling test task
 */
typedef struct {
    uint32_t                    cookie;                  /*!< Recognizes this context in TLS */
    esp_wifi_service_t         *service;                 /*!< Service under test */
    esp_wifi_service_scan_cb_t  scan_cb;                 /*!< Callback captured from scan_request */
    void                       *scan_cb_ctx;             /*!< Context captured with scan_cb */
    uint32_t                    request_count;           /*!< Times scan_request was entered */
    uint32_t                    requests_during_remove;  /*!< Requests entered before remove_cb returned */
    esp_err_t                   inject_result;           /*!< Result of the call made from remove_cb */
    bool                        inject_reeval;           /*!< Re-enter reeval on the next remove */
    bool                        inject_stop;             /*!< Stop selection on the next remove */
    bool                        in_remove;               /*!< True while the injected call is running */
} scan_wrap_ctx_t;

static scan_wrap_ctx_t *scan_wrap_current(void)
{
    void *slot = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (!slot) {
        return NULL;
    }
    scan_wrap_ctx_t *wrap = slot;
    if (wrap->cookie != SCAN_WRAP_COOKIE) {
        return NULL;
    }
    return wrap;
}

static void scan_wrap_bind(scan_wrap_ctx_t *wrap)
{
    vTaskSetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX, wrap);
}

extern esp_err_t __real_esp_wifi_service_scan_request(esp_wifi_service_scan_handle_t handle,
                                                      const wifi_scan_config_t *scan_config,
                                                      esp_wifi_service_scan_cb_t cb, void *cb_ctx);

extern void __real_esp_wifi_service_scan_remove_cb(esp_wifi_service_scan_handle_t handle,
                                                   esp_wifi_service_scan_cb_t cb);

static bool drain_wrap_on_scan_request(esp_wifi_service_scan_cb_t cb, void *cb_ctx);

esp_err_t __wrap_esp_wifi_service_scan_request(esp_wifi_service_scan_handle_t handle,
                                               const wifi_scan_config_t *scan_config,
                                               esp_wifi_service_scan_cb_t cb, void *cb_ctx)
{
    scan_wrap_ctx_t *wrap = scan_wrap_current();
    if (!wrap) {
        if (drain_wrap_on_scan_request(cb, cb_ctx)) {
            return ESP_OK;
        }
        return __real_esp_wifi_service_scan_request(handle, scan_config, cb, cb_ctx);
    }
    wrap->request_count++;
    if (wrap->in_remove) {
        wrap->requests_during_remove++;
    }
    wrap->scan_cb = cb;
    wrap->scan_cb_ctx = cb_ctx;
    return ESP_OK;
}

void __wrap_esp_wifi_service_scan_remove_cb(esp_wifi_service_scan_handle_t handle, esp_wifi_service_scan_cb_t cb)
{
    scan_wrap_ctx_t *wrap = scan_wrap_current();
    if (!wrap) {
        __real_esp_wifi_service_scan_remove_cb(handle, cb);
        return;
    }
    const bool inject_reeval = wrap->inject_reeval;
    const bool inject_stop = wrap->inject_stop;
    wrap->inject_reeval = false;
    wrap->inject_stop = false;
    if (inject_reeval || inject_stop) {
        wrap->in_remove = true;
        if (inject_reeval) {
            wrap->inject_result = esp_wifi_service_request_reeval(wrap->service);
        } else {
            wrap->inject_result = esp_wifi_service_start_provisioning(wrap->service);
        }
        wrap->in_remove = false;
    }
    __real_esp_wifi_service_scan_remove_cb(handle, cb);
}

static bool direct_ut_queued_event(direct_ut_t *ut, uint16_t id)
{
    direct_ut_queued_event_t item = {0};
    bool saw = false;
    while (direct_ut_take(ut, &item, 0)) {
        if (item.id == id) {
            saw = true;
        }
    }
    return saw;
}

static void scan_wrap_run(bool stop_during_cleanup)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);

    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    scan_wrap_ctx_t wrap = {
        .cookie = SCAN_WRAP_COOKIE,
        .service = ut.service,
        .inject_reeval = !stop_during_cleanup,
        .inject_stop = stop_during_cleanup,
    };
    scan_wrap_bind(&wrap);

    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = SCAN_WRAP_CONNECT_ATTEMPTS,
        .wait_sec = SCAN_WRAP_WAIT_SEC,
    };
    esp_err_t connect = esp_wifi_service_request_connect_ex(ut.service, &cfg);
    const uint32_t during_remove = wrap.requests_during_remove;
    const uint32_t after_connect = wrap.request_count;
    esp_wifi_service_scan_cb_t scan_cb = wrap.scan_cb;
    void *scan_cb_ctx = wrap.scan_cb_ctx;
    uint32_t after_callback = after_connect;
    esp_err_t second = ESP_OK;
    uint32_t after_second = after_connect;
    if (!stop_during_cleanup && scan_cb) {
        scan_cb(ESP_FAIL, 0, NULL, scan_cb_ctx);
        after_callback = wrap.request_count;
        second = esp_wifi_service_request_reeval(ut.service);
        after_second = wrap.request_count;
    }
    const esp_err_t inject_result = wrap.inject_result;
    const bool saw_sta_config = direct_ut_queued_event(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);

    scan_wrap_bind(NULL);
    direct_ut_close(&ut);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, connect);
    TEST_ASSERT_EQUAL(ESP_OK, inject_result);
    TEST_ASSERT_EQUAL_UINT32(0, during_remove);
    TEST_ASSERT_FALSE(saw_sta_config);
    if (stop_during_cleanup) {
        TEST_ASSERT_EQUAL_UINT32(0, after_connect);
        TEST_ASSERT_NULL(scan_cb);
        return;
    }
    TEST_ASSERT_NOT_NULL(scan_cb);
    TEST_ASSERT_EQUAL_UINT32(1, after_connect);
    TEST_ASSERT_EQUAL_UINT32(1, after_callback);
    TEST_ASSERT_EQUAL(ESP_OK, second);
    TEST_ASSERT_EQUAL_UINT32(2, after_second);
}

TEST_CASE("request_connect_ex - reeval during scan cleanup: scan starts after removal and again later",
          "[wifi_service][connect]")
{
    scan_wrap_run(false);
}

/* start_provisioning stops the selector. It does not start the selector again. */
TEST_CASE("request_connect_ex - stop during scan cleanup: no selection scan starts",
          "[wifi_service][connect]")
{
    scan_wrap_run(true);
}

TEST_CASE("request_connect_ex - SSID rewritten by a STA config subscriber: selection scans again after the rejection",
          "[wifi_service][connect]")
{
    direct_ut_t ut = {.rewrite_ssid = DIRECT_UT_REWRITE_SSID};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    scan_wrap_ctx_t wrap = {
        .cookie = SCAN_WRAP_COOKIE,
        .service = ut.service,
    };
    scan_wrap_bind(&wrap);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = SCAN_WRAP_CONNECT_ATTEMPTS,
        .wait_sec = SCAN_WRAP_WAIT_SEC,
    };
    esp_err_t rejected = esp_wifi_service_request_connect_ex(ut.service, &cfg);
    const uint32_t scans = wrap.request_count;
    scan_wrap_bind(NULL);
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
    const uint32_t queued = uxQueueMessagesWaiting(ut.events);
    direct_ut_close(&ut);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rejected);
    TEST_ASSERT_EQUAL_UINT32(1, scans);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
}

TEST_CASE("request_connect_ex - deadline passes before submission: selection scans again",
          "[wifi_service][connect][timeout=30]")
{
    SemaphoreHandle_t gate = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(gate);
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    ut.ram.on_primary_write = deadline_ut_on_write;
    ut.ram.on_primary_write_ctx = gate;
    scan_wrap_ctx_t wrap = {
        .cookie = SCAN_WRAP_COOKIE,
        .service = ut.service,
    };
    scan_wrap_bind(&wrap);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = SCAN_WRAP_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };
    esp_err_t expired = esp_wifi_service_request_connect_ex(ut.service, &cfg);
    const uint32_t scans = wrap.request_count;
    /* STA_CONFIG precedes the deadline check, so a disconnect seen before it is left over from an earlier case */
    direct_ut_queued_event_t item = {0};
    do {
        TEST_ASSERT_TRUE(direct_ut_take(&ut, &item, DIRECT_UT_WAIT_SEC * configTICK_RATE_HZ));
    } while (item.id == ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
    const uint16_t first = item.id;
    direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
    const esp_err_t reported = ut.reported;
    const uint32_t results = ut.results;
    const uint32_t queued = uxQueueMessagesWaiting(ut.events);
    scan_wrap_bind(NULL);
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    direct_ut_close(&ut);
    vSemaphoreDelete(gate);

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, expired);
    TEST_ASSERT_EQUAL_UINT32(1, scans);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_STA_CONFIG, first);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, reported);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
}

#define DRAIN_WRAP_COOKIE          0x4452414Eu
#define DRAIN_WRAP_TIMER_TASK      "esp_timer"  /* Runs the check timer that fires the drain bound */
#define DRAIN_WRAP_EVENT_TASK      "sys_evt"    /* Runs the Wi-Fi event handlers that launch a parked request */
#define DRAIN_UT_SCAN_WAIT_MS      8000
#define DRAIN_UT_SUBMIT_WAIT_MS    8000
#define DRAIN_UT_CONNECT_ATTEMPTS  1

/**
 * @brief  Driver-call suppression bound to the tasks that issue driver calls for a direct request
 */
typedef struct {
    uint32_t                    cookie;                  /*!< Recognizes this context in TLS */
    uint32_t                    connects;                /*!< Suppressed esp_wifi_connect() calls */
    esp_err_t                   connect_result;          /*!< Answer given to esp_wifi_connect(); ESP_OK keeps idle */
    esp_err_t                   disconnect_result;       /*!< Answer given to esp_wifi_disconnect() */
    SemaphoreHandle_t           connect_called;          /*!< Given after each suppressed esp_wifi_connect() */
    SemaphoreHandle_t           disconnect_called;       /*!< Given after each suppressed esp_wifi_disconnect() */
    uint32_t                    connects_at_disconnect;  /*!< connects when the last esp_wifi_disconnect() ran */
    bool                        ap_connected;            /*!< Answer ESP_OK from esp_wifi_sta_get_ap_info() */
    wifi_ap_record_t            ap_record;               /*!< AP record copied when ap_connected is true */
    bool                        intercept_scan;          /*!< Capture scan requests instead of running the driver */
    uint32_t                    scans;                   /*!< Intercepted scan requests */
    esp_wifi_service_scan_cb_t  scan_cb;                 /*!< Callback captured from the last scan request */
    void                       *scan_cb_ctx;             /*!< Context captured with scan_cb */
    SemaphoreHandle_t           scan_called;             /*!< Given after each intercepted scan request */
} drain_wrap_ctx_t;

/* Shares the scan-wrap slot; the cookie keeps the two contexts apart. */
static drain_wrap_ctx_t *drain_wrap_current(void)
{
    void *slot = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (!slot) {
        return NULL;
    }
    drain_wrap_ctx_t *wrap = slot;
    if (wrap->cookie != DRAIN_WRAP_COOKIE) {
        return NULL;
    }
    return wrap;
}

static bool drain_wrap_on_scan_request(esp_wifi_service_scan_cb_t cb, void *cb_ctx)
{
    drain_wrap_ctx_t *wrap = drain_wrap_current();
    if (!wrap || !wrap->intercept_scan) {
        return false;
    }
    wrap->scans++;
    wrap->scan_cb = cb;
    wrap->scan_cb_ctx = cb_ctx;
    if (wrap->scan_called != NULL) {
        xSemaphoreGive(wrap->scan_called);
    }
    return true;
}

static void drain_wrap_bind(void *wrap, TaskHandle_t task)
{
    vTaskSetThreadLocalStoragePointer(task, SCAN_WRAP_TLS_INDEX, wrap);
}

/**
 * @brief  Selector tasks outside the test task that issue Wi-Fi driver calls
 */
typedef struct {
    TaskHandle_t  timer;           /*!< Runs the check timer that fires the drain bound */
    TaskHandle_t  event;           /*!< Runs the Wi-Fi event handlers that launch a parked request */
    void         *timer_previous;  /*!< Timer task slot value before the test bound it */
    void         *event_previous;  /*!< Event task slot value before the test bound it */
} drain_wrap_tasks_t;

static void drain_wrap_tasks_find(drain_wrap_tasks_t *tasks)
{
    tasks->timer = xTaskGetHandle(DRAIN_WRAP_TIMER_TASK);
    tasks->event = xTaskGetHandle(DRAIN_WRAP_EVENT_TASK);
    if (tasks->timer) {
        tasks->timer_previous = pvTaskGetThreadLocalStoragePointer(tasks->timer, SCAN_WRAP_TLS_INDEX);
    }
    if (tasks->event) {
        tasks->event_previous = pvTaskGetThreadLocalStoragePointer(tasks->event, SCAN_WRAP_TLS_INDEX);
    }
}

static void drain_wrap_tasks_bind(const drain_wrap_tasks_t *tasks, drain_wrap_ctx_t *wrap)
{
    if (tasks->timer) {
        drain_wrap_bind(wrap, tasks->timer);
    }
    if (tasks->event) {
        drain_wrap_bind(wrap, tasks->event);
    }
}

static void drain_wrap_tasks_restore(const drain_wrap_tasks_t *tasks)
{
    if (tasks->timer) {
        drain_wrap_bind(tasks->timer_previous, tasks->timer);
    }
    if (tasks->event) {
        drain_wrap_bind(tasks->event_previous, tasks->event);
    }
}

extern esp_err_t __real_esp_wifi_connect(void);

extern esp_err_t __real_esp_wifi_disconnect(void);

extern esp_err_t __real_esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info);

esp_err_t __wrap_esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info)
{
    drain_wrap_ctx_t *wrap = drain_wrap_current();
    if (!wrap) {
        return __real_esp_wifi_sta_get_ap_info(ap_info);
    }
    if (!wrap->ap_connected) {
        return ESP_ERR_WIFI_NOT_CONNECT;
    }
    if (ap_info) {
        *ap_info = wrap->ap_record;
    }
    return ESP_OK;
}

esp_err_t __wrap_esp_wifi_connect(void)
{
    drain_wrap_ctx_t *wrap = drain_wrap_current();
    if (!wrap) {
        return __real_esp_wifi_connect();
    }
    wrap->connects++;
    xSemaphoreGive(wrap->connect_called);
    return wrap->connect_result;
}

esp_err_t __wrap_esp_wifi_disconnect(void)
{
    drain_wrap_ctx_t *wrap = drain_wrap_current();
    if (!wrap) {
        return __real_esp_wifi_disconnect();
    }
    wrap->connects_at_disconnect = wrap->connects;
    xSemaphoreGive(wrap->disconnect_called);
    return wrap->disconnect_result;
}

/* SWITCH_FAILED precedes the terminal result. Wait for publication, not a quiet second. */
static unsigned drain_ut_count_failures(direct_ut_t *ut, unsigned expected_results)
{
    direct_ut_queued_event_t item = {0};
    unsigned count = 0;
    unsigned results = 0;
    while (direct_ut_take(ut, &item, results < expected_results ? pdMS_TO_TICKS(QUEUE_UT_RECV_MS) : 0)) {
        count += item.id == ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED;
        results += item.id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT;
    }
    return results == expected_results ? count : UINT32_MAX;
}

/**
 * @brief  Completion signal of the selection scan that follows the drain bound
 */
typedef struct {
    SemaphoreHandle_t             done;  /*!< Given when a scan completes */
    esp_event_handler_instance_t  inst;  /*!< SCAN_DONE handler registered after the fixture */
} drain_ut_scan_t;

static void drain_ut_on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    drain_ut_scan_t *scan = arg;
    if (scan == NULL || scan->done == NULL || base != WIFI_EVENT || id != WIFI_EVENT_SCAN_DONE) {
        return;
    }
    xSemaphoreGive(scan->done);
}

/* A transient reason: the request under test is connecting, and an explicit leave would end it */
static esp_err_t drain_ut_post_disconnect(void)
{
    return direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_BEACON_TIMEOUT);
}

/**
 * @brief  Direct request submitted from a second task once the drain bound already expired
 */
typedef struct {
    direct_ut_t      *ut;    /*!< Fixture receiving the result */
    drain_wrap_ctx_t *wrap;  /*!< Suppression context bound on the submitting task */
} drain_ut_request_t;

static void drain_ut_connect_task(void *arg)
{
    drain_ut_request_t *request = arg;
    drain_wrap_bind(request->wrap, NULL);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    request->ut->result = esp_wifi_service_request_connect_ex(request->ut->service, &cfg);
    drain_wrap_bind(NULL, NULL);
    xSemaphoreGive(request->ut->done);
    vTaskDelete(NULL);
}

typedef enum {
    DRAIN_UT_RESUME_ONLY = 0,
    DRAIN_UT_LATE_EVENT,          /*!< Driver still busy at the bound: the next request's own failure must count */
    DRAIN_UT_DRIVER_IDLE,         /*!< Driver idle at the bound: the next disconnect must count */
    DRAIN_UT_PARKED_REQUEST,      /*!< Request parked by the blocking drain: the bound ends it and resumes selection */
    DRAIN_UT_PARKED_DRIVER_IDLE,  /*!< Parked request, driver idle at the bound: the bound launches it */
} drain_ut_scenario_t;

/**
 * @brief  Outcome of the direct request that follows a cancelled one
 */
typedef struct {
    bool       started;           /*!< Second task created */
    bool       bound_fired;       /*!< Drain bound asked the driver from the timer task */
    bool       parked;            /*!< Request had not reached the driver when the bound fired */
    bool       reached;           /*!< Request reached the driver through the wrapped connect */
    bool       finished;          /*!< Waiter released by the request's own disconnect or bound expiry */
    bool       recovery_scan;     /*!< Bound expiry resumed selection when ending a leaving request */
    bool       late_handled;      /*!< Event loop finished processing the late disconnect */
    bool       late_swallowed;    /*!< Late disconnect did not trigger a connect */
    bool       followup_started;  /*!< Third task created after the late disconnect was swallowed */
    bool       followup_reached;  /*!< Third request reached the driver immediately */
    bool       followup_done;     /*!< Third request completed normally */
    esp_err_t  ended_report;      /*!< DIRECT_CONNECT_RESULT carried when the leaving request ended */
    unsigned   ended_results;     /*!< DIRECT_CONNECT_RESULT count when the leaving request ended */
    esp_err_t  first_post;        /*!< Result of posting the first disconnect event */
    esp_err_t  second_post;       /*!< Result of posting the second disconnect event */
    esp_err_t  result;            /*!< Result returned to the second task */
    esp_err_t  followup_result;   /*!< Result returned to the third task */
    unsigned   failures;          /*!< SWITCH_FAILED events queued meanwhile */
} drain_ut_late_t;

static void drain_ut_on_disconnect(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    SemaphoreHandle_t done = arg;
    if (done == NULL || base != WIFI_EVENT || id != WIFI_EVENT_STA_DISCONNECTED) {
        return;
    }
    xSemaphoreGive(done);
}

static bool drain_ut_start(drain_ut_request_t *request)
{
    direct_ut_t *ut = request->ut;
    ut->done = xSemaphoreCreateBinary();
    if (ut->done == NULL) {
        return false;
    }
    /* The first request left a token in each signal; only the new request's driver calls may report */
    xSemaphoreTake(request->wrap->connect_called, 0);
    xSemaphoreTake(request->wrap->disconnect_called, 0);
    return xTaskCreate(drain_ut_connect_task, "drain_ut", DIRECT_UT_TASK_STACK, request, DIRECT_UT_TASK_PRIO,
                       NULL)
           == pdPASS;
}

static void drain_ut_run_late(drain_ut_request_t *request, drain_ut_late_t *late)
{
    direct_ut_t *ut = request->ut;
    late->started = drain_ut_start(request);
    if (!late->started) {
        return;
    }
    late->reached = xSemaphoreTake(request->wrap->connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
    if (late->reached) {
        late->first_post = drain_ut_post_disconnect();
        late->finished = xSemaphoreTake(ut->done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        late->result = ut->result;
    }
    late->failures = drain_ut_count_failures(ut, 2);
}

static void drain_ut_run_parked(drain_ut_request_t *request, drain_ut_late_t *late, bool expect_ended)
{
    direct_ut_t *ut = request->ut;
    if (expect_ended && request->wrap->scan_called != NULL) {
        xSemaphoreTake(request->wrap->scan_called, 0);
    }
    if (expect_ended) {
        request->wrap->ap_record = (wifi_ap_record_t) {
            .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
            .ssid = "current-ap",
            .rssi = -50,
            .primary = 1,
        };
        request->wrap->ap_connected = true;
    }
    late->started = drain_ut_start(request);
    if (!late->started) {
        return;
    }
    /* The bound is answered from the timer task; the drain is late once that call has returned */
    late->bound_fired =
        xSemaphoreTake(request->wrap->disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
    if (expect_ended) {
        late->finished = xSemaphoreTake(ut->done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        late->result = ut->result;
        late->parked = xSemaphoreTake(request->wrap->connect_called, 0) != pdTRUE;
        late->failures = drain_ut_count_failures(ut, 2);
        late->ended_results = ut->results;
        late->ended_report = ut->reported;
        late->recovery_scan = request->wrap->scan_called != NULL && xSemaphoreTake(request->wrap->scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        SemaphoreHandle_t disc_done = xSemaphoreCreateBinary();
        esp_event_handler_instance_t disc_inst = NULL;
        esp_err_t disc_reg = disc_done != NULL
                                 ? esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                                       drain_ut_on_disconnect, disc_done, &disc_inst)
                                 : ESP_ERR_NO_MEM;
        if (disc_reg == ESP_OK) {
            late->first_post = drain_ut_post_disconnect();
            late->late_handled = xSemaphoreTake(disc_done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, disc_inst);
        }
        if (disc_done != NULL) {
            vSemaphoreDelete(disc_done);
        }
        late->late_swallowed = late->late_handled && xSemaphoreTake(request->wrap->connect_called, 0) != pdTRUE;
        if (late->late_swallowed) {
            /* The swallowed disconnect left the station idle, so the next request connects */
            request->wrap->ap_connected = false;
            vSemaphoreDelete(ut->done);
            ut->done = NULL;
            late->followup_started = drain_ut_start(request);
            if (late->followup_started) {
                late->followup_reached =
                    xSemaphoreTake(request->wrap->connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                if (late->followup_reached) {
                    late->second_post = drain_ut_post_disconnect();
                    late->followup_done = xSemaphoreTake(ut->done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                    late->followup_result = ut->result;
                }
            }
        }
        return;
    }
    late->reached = xSemaphoreTake(request->wrap->connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
    if (late->reached) {
        /* An idle driver lets the bound launch the attempt right after its own disconnect call */
        late->parked = request->wrap->connects_at_disconnect < request->wrap->connects;
        late->first_post = drain_ut_post_disconnect();
        late->finished = xSemaphoreTake(ut->done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        late->result = ut->result;
    }
    late->failures = drain_ut_count_failures(ut, 2);
}

static void drain_ut_run(drain_ut_scenario_t scenario)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .intercept_scan = scenario == DRAIN_UT_PARKED_REQUEST,
        .scan_called = xSemaphoreCreateBinary(),
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    drain_ut_scan_t scan = {
        .done = xSemaphoreCreateBinary(),
    };
    drain_ut_request_t request = {
        .ut = &ut,
        .wrap = &wrap,
    };
    const esp_wifi_service_connect_cfg_t first = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };
    esp_err_t cancelled = ESP_ERR_NO_MEM;
    esp_err_t scan_reg = ESP_ERR_INVALID_STATE;
    esp_err_t reeval = ESP_ERR_INVALID_STATE;
    esp_err_t scan_unreg = ESP_OK;
    bool scan_done = false;
    TickType_t scan_elapsed = 0;
    uint32_t first_connects = 0;
    unsigned failures = 0;
    drain_ut_late_t late = {0};
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL &&
        scan.done != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        cancelled = esp_wifi_service_request_connect_ex(ut.service, &first);
        first_connects = wrap.connects;
        if (scenario == DRAIN_UT_DRIVER_IDLE || scenario == DRAIN_UT_PARKED_DRIVER_IDLE) {
            wrap.disconnect_result = ESP_ERR_WIFI_NOT_CONNECT;
        }
        if (scenario == DRAIN_UT_PARKED_REQUEST || scenario == DRAIN_UT_PARKED_DRIVER_IDLE) {
            drain_ut_run_parked(&request, &late, scenario == DRAIN_UT_PARKED_REQUEST);
        } else {
            scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, drain_ut_on_scan_done,
                                                           &scan, &scan.inst);
            const TickType_t resumed_at = xTaskGetTickCount();
            reeval = esp_wifi_service_request_reeval(ut.service);
            scan_done = xSemaphoreTake(scan.done, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
            scan_elapsed = xTaskGetTickCount() - resumed_at;
            if (scenario == DRAIN_UT_RESUME_ONLY || !scan_done) {
                failures = drain_ut_count_failures(&ut, 1);
            } else {
                drain_ut_run_late(&request, &late);
            }
        }
    }

    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    if (scan_reg == ESP_OK) {
        scan_unreg = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, scan.inst);
    }
    if ((late.started && !late.finished) || (late.followup_started && !late.followup_done)) {
        /* Stopping the selector cancels the request; the waiter must be gone before the fixture follows */
        esp_wifi_service_start_provisioning(ut.service);
        xSemaphoreTake(ut.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS));
    }
    direct_ut_close(&ut);
    if (ut.done != NULL) {
        vSemaphoreDelete(ut.done);
    }
    if (scan.done != NULL) {
        vSemaphoreDelete(scan.done);
    }
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_NOT_NULL(scan.done);
    TEST_ASSERT_NOT_NULL(tasks.timer);
    TEST_ASSERT_NOT_NULL(tasks.event);
    TEST_ASSERT_NULL(tasks.timer_previous);
    TEST_ASSERT_NULL(tasks.event_previous);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, cancelled);
    TEST_ASSERT_EQUAL_UINT32(DRAIN_UT_CONNECT_ATTEMPTS, first_connects);
    if (scenario == DRAIN_UT_PARKED_REQUEST || scenario == DRAIN_UT_PARKED_DRIVER_IDLE) {
        TEST_ASSERT_TRUE(late.bound_fired);
        TEST_ASSERT_TRUE(late.parked);
    } else {
        TEST_ASSERT_EQUAL(ESP_OK, scan_reg);
        TEST_ASSERT_EQUAL(ESP_OK, reeval);
        TEST_ASSERT_TRUE(scan_done);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), scan_elapsed);
        TEST_ASSERT_EQUAL(ESP_OK, scan_unreg);
    }
    if (scenario == DRAIN_UT_RESUME_ONLY) {
        TEST_ASSERT_EQUAL_UINT32(0, failures);
        TEST_ASSERT_EQUAL_UINT32(1, ut.results);
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ut.reported);
        return;
    }
    if (scenario == DRAIN_UT_PARKED_REQUEST) {
        TEST_ASSERT_TRUE(late.started);
        TEST_ASSERT_TRUE(late.finished);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, late.result);
        TEST_ASSERT_EQUAL_UINT32(1, late.failures);
        TEST_ASSERT_EQUAL_UINT32(2, late.ended_results);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, late.ended_report);
        TEST_ASSERT_TRUE(late.recovery_scan);
        TEST_ASSERT_EQUAL(ESP_OK, late.first_post);
        TEST_ASSERT_TRUE(late.late_handled);
        TEST_ASSERT_TRUE(late.late_swallowed);
        TEST_ASSERT_TRUE(late.followup_started);
        TEST_ASSERT_TRUE(late.followup_reached);
        TEST_ASSERT_EQUAL(ESP_OK, late.second_post);
        TEST_ASSERT_TRUE(late.followup_done);
        TEST_ASSERT_EQUAL(ESP_FAIL, late.followup_result);
        TEST_ASSERT_EQUAL_UINT32(3, ut.results);
        TEST_ASSERT_EQUAL(ESP_FAIL, ut.reported);
        return;
    }
    TEST_ASSERT_TRUE(late.started);
    TEST_ASSERT_EQUAL(ESP_OK, late.first_post);
    TEST_ASSERT_TRUE(late.reached);
    TEST_ASSERT_TRUE(late.finished);
    TEST_ASSERT_EQUAL(ESP_FAIL, late.result);
    TEST_ASSERT_EQUAL_UINT32(1, late.failures);
    TEST_ASSERT_EQUAL_UINT32(2, ut.results);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut.reported);
}

TEST_CASE("direct connect - cancel without a disconnect event: selection resumes after the drain bound",
          "[wifi_service][connect][timeout=30]")
{
    drain_ut_run(DRAIN_UT_RESUME_ONLY);
}

TEST_CASE("direct connect - late disconnect after the drain bound: counts as the next request's failure",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    drain_ut_run(DRAIN_UT_LATE_EVENT);
}

TEST_CASE("direct connect - driver idle at the drain bound: the next disconnect is not swallowed",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    drain_ut_run(DRAIN_UT_DRIVER_IDLE);
}

TEST_CASE("direct connect - parked request after the drain bound while associated: ends with INVALID_STATE, "
          "swallows late disconnect, and resumes selection",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    drain_ut_run(DRAIN_UT_PARKED_REQUEST);
}

TEST_CASE("direct connect - parked request, driver idle at the drain bound: the bound launches the attempt",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    drain_ut_run(DRAIN_UT_PARKED_DRIVER_IDLE);
}

TEST_CASE("direct connect - pending switch taken over without disconnect event: connects target after drain bound",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
        .ap_connected = true,
        .ap_record = {
            .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
            .ssid = "current-ap",
            .rssi = -70,
            .primary = 1,
        },
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);

    esp_wifi_service_profile_t candidate_profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = 1,
    };
    strlcpy(candidate_profile.ssid, DIRECT_UT_OTHER_SSID, sizeof(candidate_profile.ssid));
    wifi_ap_record_t candidate_ap = {
        .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02},
        .rssi = -40,
        .primary = 6,
        .authmode = WIFI_AUTH_OPEN,
    };
    strlcpy((char *)candidate_ap.ssid, DIRECT_UT_OTHER_SSID, sizeof(candidate_ap.ssid));

    esp_err_t added = ESP_FAIL;
    esp_err_t reeval = ESP_FAIL;
    bool scan_captured = false;
    bool switch_disconnected = false;
    uint32_t connects_before_takeover = 0;
    esp_err_t submitted = ESP_FAIL;
    bool connected_immediately = false;
    bool connected_after_bound = false;
    bool bound_disconnected = false;
    TickType_t connect_elapsed = 0;
    esp_err_t post_err = ESP_FAIL;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;

    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        added = esp_wifi_service_profile_mgr_add(ut.manager, &candidate_profile);
        reeval = esp_wifi_service_request_reeval(ut.service);
        scan_captured = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        if (added == ESP_OK && reeval == ESP_OK && scan_captured && wrap.scan_cb != NULL) {
            wrap.scan_cb(ESP_OK, 1, &candidate_ap, wrap.scan_cb_ctx);
            switch_disconnected = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
            connects_before_takeover = wrap.connects;
            wrap.disconnect_result = ESP_ERR_WIFI_NOT_CONNECT;
            wrap.ap_connected = false;
            const esp_wifi_service_connect_cfg_t target = {
                .ssid = DIRECT_UT_MISSING_SSID,
                .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
                .wait_sec = 0,
            };
            const TickType_t submitted_at = xTaskGetTickCount();
            submitted = esp_wifi_service_request_connect_ex(ut.service, &target);
            connected_immediately = xSemaphoreTake(wrap.connect_called, 0) == pdTRUE;
            connected_after_bound =
                xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
            connect_elapsed = xTaskGetTickCount() - submitted_at;
            bound_disconnected = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
            if (connected_after_bound) {
                post_err = direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_BEACON_TIMEOUT);
                direct_ut_expect_result(&ut, ESP_FAIL);
                results = ut.results;
                reported = ut.reported;
            }
        }
    }

    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, added);
    TEST_ASSERT_EQUAL(ESP_OK, reeval);
    TEST_ASSERT_TRUE(scan_captured);
    TEST_ASSERT_TRUE(switch_disconnected);
    TEST_ASSERT_EQUAL_UINT32(0, connects_before_takeover);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_FALSE(connected_immediately);
    TEST_ASSERT_TRUE(connected_after_bound);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), connect_elapsed);
    TEST_ASSERT_TRUE(bound_disconnected);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.connects);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_EQUAL_STRING(DIRECT_UT_MISSING_SSID, ut.reported_ssid);
}

static void drain_ut_run_timeout_recovery(bool post_disconnect, esp_err_t disconnect_result)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = disconnect_result,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t first = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };

    esp_err_t cancelled = ESP_ERR_NO_MEM;
    esp_err_t post_err = ESP_OK;
    bool scan_started = false;
    bool bound_fired = false;
    TickType_t scan_elapsed = 0;
    const bool driver_idle = disconnect_result != ESP_OK;

    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        cancelled = esp_wifi_service_request_connect_ex(ut.service, &first);
        /* Drop the token emitted by cancel's own esp_wifi_disconnect() so we observe whether the bound fires */
        xSemaphoreTake(wrap.disconnect_called, 0);
        const TickType_t cancelled_at = xTaskGetTickCount();
        if (post_disconnect) {
            post_err = drain_ut_post_disconnect();
        }
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        scan_elapsed = xTaskGetTickCount() - cancelled_at;
        bound_fired = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
    }

    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, cancelled);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
    if (post_disconnect || driver_idle) {
        TEST_ASSERT_FALSE(bound_fired);
    } else {
        TEST_ASSERT_TRUE(bound_fired);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), scan_elapsed);
    }
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ut.reported);
}

TEST_CASE("direct connect - timeout cancel with disconnect event: resumes selection without explicit reeval",
          "[wifi_service][connect][timeout=30]")
{
    drain_ut_run_timeout_recovery(true, ESP_OK);
}

TEST_CASE("direct connect - timeout cancel without disconnect event: resumes selection at drain bound without "
          "explicit reeval",
          "[wifi_service][connect][timeout=30]")
{
    drain_ut_run_timeout_recovery(false, ESP_OK);
}

TEST_CASE("direct connect - timeout cancel with driver idle: resumes selection without explicit reeval",
          "[wifi_service][connect][timeout=30]")
{
    drain_ut_run_timeout_recovery(false, ESP_ERR_WIFI_NOT_CONNECT);
}

TEST_CASE("direct connect - explicit reeval pending at drain bound while associated: starts scan instead of RSSI "
          "monitor",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    /* The request must time out while the original disconnect is still pending. */
    direct_ut_open_with_bound(&ut, DRAIN_UT_AFTER_DEADLINE_MS);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
        .ap_connected = true,
        .ap_record = {
            .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
            .ssid = "current-ap",
            .rssi = -50,
            .primary = 1,
        },
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t first = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };

    esp_err_t cancelled = ESP_ERR_NO_MEM;
    esp_err_t reeval = ESP_FAIL;
    bool scan_started = false;
    bool bound_fired = false;
    TickType_t scan_elapsed = 0;

    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        cancelled = esp_wifi_service_request_connect_ex(ut.service, &first);
        xSemaphoreTake(wrap.disconnect_called, 0);
        xSemaphoreTake(wrap.scan_called, 0);
        const TickType_t resumed_at = xTaskGetTickCount();
        reeval = esp_wifi_service_request_reeval(ut.service);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        scan_elapsed = xTaskGetTickCount() - resumed_at;
        bound_fired = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
    }

    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, cancelled);
    TEST_ASSERT_EQUAL(ESP_OK, reeval);
    TEST_ASSERT_TRUE(bound_fired);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_AFTER_DEADLINE_MS), scan_elapsed);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ut.reported);
}

typedef enum {
    PREP_ROLLBACK_CONNECT = 0,  /*!< Unconnected scan selects a candidate and hits connect_candidate() */
    PREP_ROLLBACK_SWITCH_DISC,  /*!< Switch disconnect enters handle_disconnected() and connect_candidate() */
    PREP_ROLLBACK_EMPTY_SCAN,   /*!< Empty scan enters schedule_reeval_scan_retry() during preparation */
    PREP_ROLLBACK_SCAN_ERROR,   /*!< Scan error completes while the direct request is preparing */
    PREP_ROLLBACK_STAY,         /*!< Connected STAY scan completes while the direct request is preparing */
} prep_rollback_mode_t;

/**
 * @brief  Synchronization state for preparing-state rollback recovery tests
 */
typedef struct {
    direct_ut_t          *ut;              /*!< Fixture under test */
    drain_wrap_ctx_t     *wrap;            /*!< Scan interceptor used to finish a scan during PREPARING */
    SemaphoreHandle_t     start;           /*!< Releases the direct-connect task from the target window */
    SemaphoreHandle_t     entered;         /*!< Given inside on_primary_write while direct state is PREPARING */
    SemaphoreHandle_t     go;              /*!< Releases on_primary_write to return ESP_FAIL */
    SemaphoreHandle_t     done;            /*!< Given when the direct-connect task exits */
    SemaphoreHandle_t     after_disc;      /*!< Given after the selector handles STA_DISCONNECTED */
    wifi_ap_record_t      stay_ap;         /*!< Connected AP reported by a STAY scan during PREPARING */
    bool                  armed;           /*!< True while the next STA_CONFIG event should trigger rollback */
    bool                  sta_cfg_hit;     /*!< True once the armed STA_CONFIG callback ran */
    bool                  entered_ok;      /*!< True when on_primary_write ran before returning from STA_CONFIG */
    prep_rollback_mode_t  mode;            /*!< Scan outcome to inject during the profile write */
    bool                  bind_wrap;       /*!< Bind the wrap context on the connect task during its lifetime */
    esp_err_t             connect_result;  /*!< Result returned by esp_wifi_service_request_connect_ex() */
} prep_rollback_ctx_t;

static esp_err_t prep_rollback_on_write(void *arg)
{
    prep_rollback_ctx_t *ctx = arg;
    xSemaphoreGive(ctx->entered);
    /* Both STAY ranking and the failed scan's next-check policy read profiles. Run them on
     * the task holding the recursive profile lock, before the write rolls back. */
    if (ctx->mode == PREP_ROLLBACK_STAY || ctx->mode == PREP_ROLLBACK_SCAN_ERROR) {
        if (!ctx->wrap || !ctx->wrap->scan_cb) {
            return ESP_ERR_INVALID_STATE;
        }
        if (ctx->mode == PREP_ROLLBACK_STAY) {
            ctx->wrap->scan_cb(ESP_OK, 1, &ctx->stay_ap, ctx->wrap->scan_cb_ctx);
        } else {
            ctx->wrap->scan_cb(ESP_FAIL, 0, NULL, ctx->wrap->scan_cb_ctx);
        }
    }
    return xSemaphoreTake(ctx->go, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE ? ESP_FAIL : ESP_ERR_TIMEOUT;
}

/* request_reeval starts the selector, whose own start scan leaves that same request pending */
static void prep_rollback_drain_pending_scan(drain_wrap_ctx_t *wrap, bool connected, const wifi_ap_record_t *stay_ap)
{
    if (connected) {
        wrap->scan_cb(ESP_OK, 1, stay_ap, wrap->scan_cb_ctx);
    } else {
        wrap->scan_cb(ESP_FAIL, 0, NULL, wrap->scan_cb_ctx);
    }
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(wrap->scan_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)));
}

static void prep_rollback_connect_task(void *arg)
{
    prep_rollback_ctx_t *ctx = arg;
    if (ctx->bind_wrap) {
        drain_wrap_bind(ctx->wrap, NULL);
    }
    if (xSemaphoreTake(ctx->start, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE) {
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = DIRECT_UT_MISSING_SSID,
            .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
            .wait_sec = 0,
        };
        ctx->connect_result = esp_wifi_service_request_connect_ex(ctx->ut->service, &cfg);
    }
    if (ctx->bind_wrap) {
        drain_wrap_bind(NULL, NULL);
    }
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void prep_rollback_on_service(const adf_event_t *event, void *arg)
{
    prep_rollback_ctx_t *ctx = arg;
    if (!ctx->armed || event->event_id != ESP_WIFI_SERVICE_EVENT_STA_CONFIG) {
        return;
    }
    ctx->armed = false;
    ctx->sta_cfg_hit = true;
    xSemaphoreGive(ctx->start);
    ctx->entered_ok = xSemaphoreTake(ctx->entered, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
}

static void prep_rollback_on_disconnect(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    prep_rollback_ctx_t *ctx = arg;
    if (ctx->after_disc == NULL || base != WIFI_EVENT || id != WIFI_EVENT_STA_DISCONNECTED) {
        return;
    }
    xSemaphoreGive(ctx->after_disc);
}

static void prep_rollback_ut_run(prep_rollback_mode_t mode)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
        .ap_connected = mode == PREP_ROLLBACK_SWITCH_DISC || mode == PREP_ROLLBACK_STAY,
        .ap_record = {
            .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
            .ssid = "current-ap",
            .rssi = mode == PREP_ROLLBACK_STAY ? -80 : -70,
            .primary = 1,
        },
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);

    esp_wifi_service_profile_t candidate_profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = 1,
    };
    strlcpy(candidate_profile.ssid, DIRECT_UT_OTHER_SSID, sizeof(candidate_profile.ssid));
    wifi_ap_record_t candidate_ap = {
        .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x02},
        .rssi = -40,
        .primary = 6,
        .authmode = WIFI_AUTH_OPEN,
    };
    strlcpy((char *)candidate_ap.ssid, DIRECT_UT_OTHER_SSID, sizeof(candidate_ap.ssid));
    esp_wifi_service_profile_t current_profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = 1,
    };
    strlcpy(current_profile.ssid, (const char *)wrap.ap_record.ssid, sizeof(current_profile.ssid));
    wifi_ap_record_t stay_ap = wrap.ap_record;
    stay_ap.authmode = WIFI_AUTH_OPEN;
    const bool preparing_scan = mode == PREP_ROLLBACK_EMPTY_SCAN || mode == PREP_ROLLBACK_SCAN_ERROR || mode == PREP_ROLLBACK_STAY;

    prep_rollback_ctx_t ctx = {
        .ut = &ut,
        .wrap = &wrap,
        .start = xSemaphoreCreateBinary(),
        .entered = xSemaphoreCreateBinary(),
        .go = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .after_disc = mode == PREP_ROLLBACK_SWITCH_DISC ? xSemaphoreCreateBinary() : NULL,
        .stay_ap = stay_ap,
        .mode = mode,
        .bind_wrap = preparing_scan,
        .connect_result = ESP_ERR_NO_MEM,
    };

    const bool ready = wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL && ctx.start != NULL && ctx.entered != NULL && ctx.go != NULL && ctx.done != NULL && (mode != PREP_ROLLBACK_SWITCH_DISC || ctx.after_disc != NULL);
    esp_err_t sub_err = ESP_ERR_INVALID_STATE;
    esp_err_t disc_reg = ESP_OK;
    esp_err_t added = ESP_FAIL;
    esp_err_t reeval = ESP_FAIL;
    esp_err_t post_err = ESP_OK;
    bool task_started = false;
    bool first_scan = false;
    bool switch_disconnected = false;
    bool disc_handled = mode != PREP_ROLLBACK_SWITCH_DISC;
    bool task_done = false;
    bool resumed_scan = false;
    TickType_t resumed_elapsed = 0;
    esp_event_handler_instance_t disc_inst = NULL;

    if (ready) {
        adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
        sub.handler = prep_rollback_on_service;
        sub.handler_ctx = &ctx;
        sub_err = esp_service_event_subscribe((esp_service_t *)ut.service, &sub);
        if (mode == PREP_ROLLBACK_SWITCH_DISC) {
            disc_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                           prep_rollback_on_disconnect, &ctx, &disc_inst);
        }
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        added = esp_wifi_service_profile_mgr_add(ut.manager, &candidate_profile);
        if (added == ESP_OK && mode == PREP_ROLLBACK_STAY) {
            added = esp_wifi_service_profile_mgr_add(ut.manager, &current_profile);
        }
        reeval = esp_wifi_service_request_reeval(ut.service);
        first_scan = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        if (first_scan && preparing_scan && wrap.scan_cb != NULL) {
            prep_rollback_drain_pending_scan(&wrap, mode == PREP_ROLLBACK_STAY, &stay_ap);
        }
        task_started = xTaskCreate(prep_rollback_connect_task, "prep_rb_ut", DIRECT_UT_TASK_STACK, &ctx,
                                   DIRECT_UT_TASK_PRIO, NULL)
                       == pdPASS;
        if (sub_err == ESP_OK && disc_reg == ESP_OK && added == ESP_OK && reeval == ESP_OK && first_scan &&
            task_started && wrap.scan_cb != NULL) {
            ut.ram.on_primary_write = prep_rollback_on_write;
            ut.ram.on_primary_write_ctx = &ctx;
            if (mode == PREP_ROLLBACK_CONNECT) {
                ctx.armed = true;
                wrap.scan_cb(ESP_OK, 1, &candidate_ap, wrap.scan_cb_ctx);
                xSemaphoreGive(ctx.go);
            } else if (mode == PREP_ROLLBACK_SWITCH_DISC) {
                wrap.scan_cb(ESP_OK, 1, &candidate_ap, wrap.scan_cb_ctx);
                switch_disconnected = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
                wrap.ap_connected = false;
                ctx.armed = true;
                post_err = direct_ut_post_disconnect(DIRECT_UT_OTHER_SSID, WIFI_REASON_ASSOC_LEAVE);
                disc_handled = xSemaphoreTake(ctx.after_disc, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                xSemaphoreGive(ctx.go);
            } else {
                const TickType_t resume_wait = pdMS_TO_TICKS(mode == PREP_ROLLBACK_STAY ? DRAIN_UT_SCAN_WAIT_MS
                                                                                        : DRAIN_UT_SUBMIT_WAIT_MS);
                xSemaphoreGive(ctx.start);
                ctx.entered_ok = xSemaphoreTake(ctx.entered, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                if (ctx.entered_ok && mode == PREP_ROLLBACK_EMPTY_SCAN) {
                    wrap.scan_cb(ESP_OK, 0, NULL, wrap.scan_cb_ctx);
                }
                const TickType_t released_at = xTaskGetTickCount();
                xSemaphoreGive(ctx.go);
                task_done = xSemaphoreTake(ctx.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                resumed_scan = xSemaphoreTake(wrap.scan_called, resume_wait) == pdTRUE;
                resumed_elapsed = xTaskGetTickCount() - released_at;
            }
            if (!preparing_scan) {
                task_done = xSemaphoreTake(ctx.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
                resumed_scan = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            }
        }
    }

    if (task_started && !task_done) {
        xSemaphoreGive(ctx.start);
        xSemaphoreGive(ctx.go);
        xSemaphoreTake(ctx.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS));
    }
    if (disc_inst != NULL) {
        esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, disc_inst);
    }
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (ctx.after_disc != NULL) {
        vSemaphoreDelete(ctx.after_disc);
    }
    if (ctx.done != NULL) {
        vSemaphoreDelete(ctx.done);
    }
    if (ctx.go != NULL) {
        vSemaphoreDelete(ctx.go);
    }
    if (ctx.entered != NULL) {
        vSemaphoreDelete(ctx.entered);
    }
    if (ctx.start != NULL) {
        vSemaphoreDelete(ctx.start);
    }
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_TRUE(ready);
    TEST_ASSERT_EQUAL(ESP_OK, sub_err);
    TEST_ASSERT_EQUAL(ESP_OK, disc_reg);
    TEST_ASSERT_EQUAL(ESP_OK, added);
    TEST_ASSERT_EQUAL(ESP_OK, reeval);
    TEST_ASSERT_TRUE(first_scan);
    TEST_ASSERT_TRUE(task_started);
    TEST_ASSERT_TRUE(ctx.entered_ok);
    if (!preparing_scan) {
        TEST_ASSERT_TRUE(ctx.sta_cfg_hit);
    }
    if (mode == PREP_ROLLBACK_SWITCH_DISC) {
        TEST_ASSERT_TRUE(switch_disconnected);
        TEST_ASSERT_EQUAL(ESP_OK, post_err);
        TEST_ASSERT_TRUE(disc_handled);
    }
    TEST_ASSERT_TRUE(task_done);
    TEST_ASSERT_EQUAL(ESP_FAIL, ctx.connect_result);
    TEST_ASSERT_TRUE(resumed_scan);
    TEST_ASSERT_EQUAL_UINT32(preparing_scan ? 3 : 2, wrap.scans);
    TEST_ASSERT_EQUAL_UINT32(0, wrap.connects);
    if (mode == PREP_ROLLBACK_EMPTY_SCAN) {
        TEST_ASSERT_LESS_THAN_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), resumed_elapsed);
    }
    if (mode == PREP_ROLLBACK_SCAN_ERROR) {
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), resumed_elapsed);
    }
    if (mode == PREP_ROLLBACK_STAY) {
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_RSSI_PERIOD_MS), resumed_elapsed);
    }
}

TEST_CASE("request_connect_ex - save fails during connect candidate STA_CONFIG: selection scans again",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    prep_rollback_ut_run(PREP_ROLLBACK_CONNECT);
}

TEST_CASE("request_connect_ex - save fails during switch disconnect STA_CONFIG: selection scans again",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    prep_rollback_ut_run(PREP_ROLLBACK_SWITCH_DISC);
}

TEST_CASE("request_connect_ex - save fails during empty scan retry scheduling: selection scans immediately",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    prep_rollback_ut_run(PREP_ROLLBACK_EMPTY_SCAN);
}

TEST_CASE("request_connect_ex - save fails after scan error during preparation: selection retries scan",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    prep_rollback_ut_run(PREP_ROLLBACK_SCAN_ERROR);
}

TEST_CASE("request_connect_ex - save fails after STAY during preparation: RSSI check resumes",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    prep_rollback_ut_run(PREP_ROLLBACK_STAY);
}

TEST_CASE("request_connect_ex - connect refused at submission: result is reported and selection resumes",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_result = ESP_FAIL,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
    };
    drain_ut_scan_t scan = {
        .done = xSemaphoreCreateBinary(),
    };
    esp_err_t scan_reg = ESP_ERR_INVALID_STATE;
    esp_err_t scan_unreg = ESP_OK;
    esp_err_t refused = ESP_ERR_NO_MEM;
    bool scan_done = false;
    bool connect_refused = false;
    uint32_t connects = 0;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    uint32_t queued = 0;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && scan.done != NULL) {
        scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, drain_ut_on_scan_done,
                                                       &scan, &scan.inst);
        /* Only this task is refused the connect, so the driver stays idle and the resumed scan can start */
        drain_wrap_bind(&wrap, NULL);
        xSemaphoreTake(scan.done, 0);
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = DIRECT_UT_MISSING_SSID,
            .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
            .wait_sec = DIRECT_UT_WAIT_SEC,
        };
        refused = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        drain_wrap_bind(NULL, NULL);
        connect_refused = xSemaphoreTake(wrap.connect_called, 0) == pdTRUE;
        connects = wrap.connects;
        scan_done = xSemaphoreTake(scan.done, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
        results = ut.results;
        reported = ut.reported;
        queued = uxQueueMessagesWaiting(ut.events);
    }
    if (scan_reg == ESP_OK) {
        scan_unreg = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, scan.inst);
    }
    direct_ut_close(&ut);
    if (scan.done != NULL) {
        vSemaphoreDelete(scan.done);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(scan.done);
    TEST_ASSERT_EQUAL(ESP_OK, scan_reg);
    TEST_ASSERT_EQUAL(ESP_OK, scan_unreg);
    TEST_ASSERT_EQUAL(ESP_FAIL, refused);
    TEST_ASSERT_TRUE(connect_refused);
    TEST_ASSERT_EQUAL_UINT32(DRAIN_UT_CONNECT_ATTEMPTS, connects);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
    TEST_ASSERT_TRUE(scan_done);
}

TEST_CASE("request_connect_ex - driver busy at the first attempt: the owned association is ended and not counted "
          "as an attempt",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    /* A hosted remote answers ESP_ERR_WIFI_CONN while it is still associating on its own */
    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_result = ESP_ERR_WIFI_CONN,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    bool busy = false;
    bool ended = false;
    unsigned results = 0;
    uint32_t queued = 0;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        busy = xSemaphoreTake(wrap.connect_called, 0) == pdTRUE;
        ended = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
        /* The driver is idle from here on; the event task launches every attempt through the wrapped connect */
        wrap.connect_result = ESP_OK;
        drain_wrap_bind(NULL, NULL);
        TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_ASSOC_LEAVE));
        for (uint8_t attempt = 1; attempt <= DIRECT_UT_ATTEMPTS; ++attempt) {
            TEST_ASSERT_EQUAL(ESP_OK, direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, WIFI_REASON_BEACON_TIMEOUT));
        }
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        /* Every posted disconnect is forwarded to the subscriber as well */
        for (uint8_t posted = 0; posted <= DIRECT_UT_ATTEMPTS; ++posted) {
            direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
        }
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
        direct_ut_expect_result(&ut, ESP_FAIL);
        results = ut.results;
        queued = uxQueueMessagesWaiting(ut.events);
    }
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(busy);
    TEST_ASSERT_TRUE(ended);
    TEST_ASSERT_EQUAL_UINT32(DIRECT_UT_ATTEMPTS + 1, wrap.connects);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
}

static void direct_ut_busy_retry(bool stays_busy)
{
    const unsigned calls_before_busy_failure = 3;  /* One accepted call and two refusals */
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    TEST_ASSERT_NOT_NULL(tasks.event);
    TEST_ASSERT_NOT_NULL(tasks.timer);
    TEST_ASSERT_NULL(pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX));
    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    bool recovering = false;
    bool completed = false;
    unsigned configs = 0;
    unsigned failures = 0;
    direct_ut_queued_event_t item = {0};
    if (wrap.connect_called && wrap.disconnect_called) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        drain_wrap_bind(NULL, NULL);
        wrap.connect_result = ESP_ERR_WIFI_CONN;
        if (submitted == ESP_OK && drain_ut_post_disconnect() == ESP_OK) {
            recovering = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        }
        /* With no leave event the drain timer must retry once and then terminate. */
        if (recovering && !stays_busy) {
            wrap.connect_result = ESP_OK;
            esp_err_t posted = direct_ut_post_disconnect(cfg.ssid, WIFI_REASON_ASSOC_LEAVE);
            for (unsigned i = 1; posted == ESP_OK && i < cfg.max_attempts; ++i) {
                posted = drain_ut_post_disconnect();
            }
            recovering = posted == ESP_OK;
        }
        while (direct_ut_take(&ut, &item, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS))) {
            configs += item.id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG;
            failures += item.id == ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED;
            if (item.id == ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT) {
                completed = true;
                break;
            }
        }
        drain_wrap_tasks_restore(&tasks);
    }
    direct_ut_close(&ut);
    if (wrap.connect_called) {
        vSemaphoreDelete(wrap.connect_called);
    }
    if (wrap.disconnect_called) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(recovering);
    TEST_ASSERT_TRUE(completed);
    TEST_ASSERT_EQUAL_UINT32(1, configs);
    TEST_ASSERT_EQUAL_UINT32(1, failures);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
    TEST_ASSERT_EQUAL_STRING(cfg.ssid, item.ssid);
    TEST_ASSERT_EQUAL(stays_busy ? ESP_ERR_WIFI_CONN : ESP_FAIL, item.result);
    TEST_ASSERT_EQUAL_UINT32(stays_busy ? calls_before_busy_failure : cfg.max_attempts + 1U, wrap.connects);
}

TEST_CASE("request_connect_ex - driver busy on retry: the refused call does not consume an attempt",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_busy_retry(false);
}

TEST_CASE("request_connect_ex - driver still busy at drain bound: the async request reports WIFI_CONN once",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_busy_retry(true);
}

TEST_CASE("request_connect - a second legacy request takes over the first: the replaced one reports "
          "ESP_ERR_INVALID_STATE",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
    };
    char first_ssid[] = DIRECT_UT_MISSING_SSID;
    char second_ssid[] = DIRECT_UT_OTHER_SSID;
    esp_err_t first = ESP_ERR_NO_MEM;
    esp_err_t second = ESP_ERR_NO_MEM;
    bool first_suppressed = false;
    unsigned results = 0;
    esp_err_t first_report = ESP_OK;
    esp_err_t reported = ESP_OK;
    uint32_t queued = 0;
    esp_wifi_service_profile_t second_profile = {0};
    esp_err_t second_stored = ESP_FAIL;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL) {
        /* The driver refuses a second connect while it is still connecting, so the first attempt is kept from it */
        drain_wrap_bind(&wrap, NULL);
        first = esp_wifi_service_request_connect(ut.service, first_ssid, NULL, 0, 0);
        drain_wrap_bind(NULL, NULL);
        first_suppressed = xSemaphoreTake(wrap.connect_called, 0) == pdTRUE;
        second = esp_wifi_service_request_connect(ut.service, second_ssid, NULL, 0, 0);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        /* The replaced request is reported from inside the second call, before its own STA_CONFIG */
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT);
        results = ut.results;
        first_report = ut.first_report;
        reported = ut.reported;
        queued = uxQueueMessagesWaiting(ut.events);
        second_stored = esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_OTHER_SSID, &second_profile);
    }
    direct_ut_close(&ut);
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_EQUAL(ESP_OK, first);
    TEST_ASSERT_TRUE(first_suppressed);
    TEST_ASSERT_EQUAL(ESP_OK, second);
    TEST_ASSERT_EQUAL(ESP_OK, second_stored);
    TEST_ASSERT_EQUAL_UINT32(2, results);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, first_report);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_EQUAL_UINT32(0, queued);
}

static esp_err_t takeover_ut_fail_write(void *ctx)
{
    return ESP_FAIL;
}

static void takeover_ut_run_prepare_fail(bool post_disconnect)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    char first_ssid[] = DIRECT_UT_MISSING_SSID;
    char second_ssid[] = DIRECT_UT_OTHER_SSID;
    esp_err_t first = ESP_ERR_NO_MEM;
    esp_err_t second = ESP_ERR_NO_MEM;
    esp_err_t post_err = ESP_OK;
    bool first_suppressed = false;
    bool disconnect_called = false;
    bool scan_started = false;
    bool bound_fired = false;
    TickType_t scan_elapsed = 0;
    unsigned results = 0;
    esp_err_t first_report = ESP_OK;

    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        first = esp_wifi_service_request_connect(ut.service, first_ssid, NULL, 0, 0);
        first_suppressed = xSemaphoreTake(wrap.connect_called, 0) == pdTRUE;
        xSemaphoreTake(wrap.disconnect_called, 0);
        xSemaphoreTake(wrap.scan_called, 0);
        ut.ram.on_primary_write = takeover_ut_fail_write;
        second = esp_wifi_service_request_connect(ut.service, second_ssid, NULL, 0, 0);
        ut.ram.on_primary_write = NULL;
        disconnect_called = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
        results = ut.results;
        first_report = ut.first_report;
        const TickType_t failed_at = xTaskGetTickCount();
        if (post_disconnect) {
            post_err = drain_ut_post_disconnect();
        }
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        scan_elapsed = xTaskGetTickCount() - failed_at;
        bound_fired = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
        results = ut.results;
    }

    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, first);
    TEST_ASSERT_TRUE(first_suppressed);
    TEST_ASSERT_EQUAL(ESP_FAIL, second);
    TEST_ASSERT_TRUE(disconnect_called);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, first_report);
    if (post_disconnect) {
        TEST_ASSERT_FALSE(bound_fired);
    } else {
        TEST_ASSERT_TRUE(bound_fired);
        TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_BOUND_MS), scan_elapsed);
    }
}

TEST_CASE("request_connect - takeover while connecting then prepare fails: disconnect arrives and selection scans",
          "[wifi_service][connect][timeout=30]")
{
    takeover_ut_run_prepare_fail(true);
}

TEST_CASE("request_connect - takeover while connecting then prepare fails without disconnect: drain bound "
          "resumes scan",
          "[wifi_service][connect][timeout=30]")
{
    takeover_ut_run_prepare_fail(false);
}

#if CONFIG_WIFI_SERVICE_TEST_WITH_SSID
TEST_CASE("request_connect_ex - disconnect refused before submission: selection scans again while associated",
          "[wifi_service][connect][ssid][wifi][timeout=120]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_FAIL,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
    };
    resume_ut_scan_t scan = {
        .events = xEventGroupCreate(),
    };
    esp_err_t scan_reg = ESP_ERR_INVALID_STATE;
    esp_err_t scan_unreg = ESP_OK;
    esp_err_t refused = ESP_ERR_NO_MEM;
    EventBits_t scan_bits = 0;
    bool disconnect_refused = false;
    bool associated = false;
    uint32_t connects = 0;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    uint16_t events[RESUME_UT_EVENT_MAX] = {0};
    unsigned event_count = 0;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && scan.events != NULL) {
        resume_ut_join_ap(&ut);
        scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, resume_ut_on_scan_done,
                                                       &scan, &scan.inst);
        /* Only this task refuses the disconnect, so the station keeps its AP and no attempt is made */
        drain_wrap_bind(&wrap, NULL);
        xEventGroupClearBits(scan.events, RESUME_UT_SCAN_BIT);
        const esp_wifi_service_connect_cfg_t cfg = {
            .ssid = DIRECT_UT_MISSING_SSID,
            .max_attempts = RESUME_UT_CONNECT_ATTEMPTS,
            .wait_sec = DIRECT_UT_WAIT_SEC,
        };
        refused = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        drain_wrap_bind(NULL, NULL);
        disconnect_refused = xSemaphoreTake(wrap.disconnect_called, 0) == pdTRUE;
        connects = wrap.connects;
        scan_bits = xEventGroupWaitBits(scan.events, RESUME_UT_SCAN_BIT, pdTRUE, pdTRUE,
                                        pdMS_TO_TICKS(RESUME_UT_SCAN_WAIT_MS));
        wifi_ap_record_t ap = {0};
        associated = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        results = ut.results;
        reported = ut.reported;
        event_count = resume_ut_collect_events(&ut, events, RESUME_UT_EVENT_MAX);
    }
    if (scan_reg == ESP_OK) {
        scan_unreg = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, scan.inst);
    }
    direct_ut_close(&ut);
    if (scan.events != NULL) {
        vEventGroupDelete(scan.events);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(scan.events);
    TEST_ASSERT_EQUAL(ESP_OK, scan_reg);
    TEST_ASSERT_EQUAL(ESP_OK, scan_unreg);
    TEST_ASSERT_EQUAL(ESP_FAIL, refused);
    TEST_ASSERT_TRUE(disconnect_refused);
    TEST_ASSERT_EQUAL_UINT32(0, connects);
    TEST_ASSERT_EQUAL_UINT32(3, event_count);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_STA_CONFIG, events[0]);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED, events[1]);
    TEST_ASSERT_EQUAL_UINT16(ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT, events[2]);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_EQUAL_UINT32(2, results);
    TEST_ASSERT_TRUE(associated);
    TEST_ASSERT_TRUE((scan_bits & RESUME_UT_SCAN_BIT) != 0);
}
#endif  /* CONFIG_WIFI_SERVICE_TEST_WITH_SSID */

#define RESUME_FAIL_UT_QUIET_MS  (2 * DRAIN_UT_BOUND_MS)  /* Observe two retry intervals */

static void resume_fail_ut_fill_ap(drain_wrap_ctx_t *wrap)
{
    wrap->ap_connected = true;
    wrap->ap_record.rssi = -70;
    wrap->ap_record.primary = 1;
    wrap->ap_record.bssid[0] = 0x02;
    wrap->ap_record.bssid[5] = 0x01;
    strlcpy((char *)wrap->ap_record.ssid, "current-ap", sizeof(wrap->ap_record.ssid));
}

TEST_CASE("request_connect_ex - first attempt fails after leaving: result is reported before selection scans",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_result = ESP_FAIL,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    resume_fail_ut_fill_ap(&wrap);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    esp_err_t post_err = ESP_FAIL;
    bool left = false;
    bool attempted = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        wrap.ap_connected = false;
        post_err = drain_ut_post_disconnect();
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
        direct_ut_expect_result(&ut, ESP_FAIL);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(left);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
}

TEST_CASE("request_connect_ex - blocking first attempt fails after leaving: caller gets the error and selection scans",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_result = ESP_FAIL,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    resume_fail_ut_fill_ap(&wrap);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    drain_ut_request_t request = {
        .ut = &ut,
        .wrap = &wrap,
    };
    bool started = false;
    bool left = false;
    bool attempted = false;
    bool finished = false;
    bool scan_started = false;
    esp_err_t post_err = ESP_FAIL;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_tasks_bind(&tasks, &wrap);
        started = drain_ut_start(&request);
        if (started) {
            left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            wrap.ap_connected = false;
            post_err = drain_ut_post_disconnect();
            attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            finished = xSemaphoreTake(ut.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        }
    }
    drain_wrap_tasks_restore(&tasks);
    if (started && !finished) {
        esp_wifi_service_start_provisioning(ut.service);
        xSemaphoreTake(ut.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS));
    }
    direct_ut_close(&ut);
    if (ut.done != NULL) {
        vSemaphoreDelete(ut.done);
    }
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(left);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_TRUE(finished);
    TEST_ASSERT_EQUAL(ESP_FAIL, ut.result);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
    TEST_ASSERT_EQUAL_UINT32(1, ut.results);
}

TEST_CASE("request_connect_ex - leaving attempt fails at drain bound: selection scans again",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_result = ESP_FAIL,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    resume_fail_ut_fill_ap(&wrap);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    bool left = false;
    bool bound_idle = false;
    bool attempted = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        wrap.disconnect_result = ESP_ERR_WIFI_NOT_CONNECT;
        wrap.ap_connected = false;
        bound_idle = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_SELECTOR_SWITCH_FAILED);
        direct_ut_expect_result(&ut, ESP_FAIL);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(left);
    TEST_ASSERT_TRUE(bound_idle);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
}

/**
 * @brief  Direct request paused in PREPARING so a one-shot check timer can fire while associated
 */
typedef struct {
    drain_wrap_ctx_t  *wrap;     /*!< Driver and scan interceptor bound on the connect task */
    direct_ut_t       *ut;       /*!< Fixture receiving the request result */
    SemaphoreHandle_t  entered;  /*!< Given while the request waits inside the profile save */
    SemaphoreHandle_t  go;       /*!< Given to let the paused save fail */
    SemaphoreHandle_t  done;     /*!< Given when the connect task exits */
    esp_err_t          result;   /*!< Result returned by request_connect_ex() */
} reeval_prep_ut_t;

static esp_err_t reeval_prep_ut_on_write(void *arg)
{
    reeval_prep_ut_t *ctx = arg;
    xSemaphoreGive(ctx->entered);
    xSemaphoreTake(ctx->go, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS));
    return ESP_FAIL;
}

static void reeval_prep_ut_connect_task(void *arg)
{
    reeval_prep_ut_t *ctx = arg;
    drain_wrap_bind(ctx->wrap, NULL);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_OTHER_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = 0,
    };
    ctx->result = esp_wifi_service_request_connect_ex(ctx->ut->service, &cfg);
    drain_wrap_bind(NULL, NULL);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("request_connect_ex - REEVAL_SCAN fires while preparing and associated: RSSI check resumes after rollback",
          "[wifi_service][connect][reentrant][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open_with_bound(&ut, DRAIN_UT_AFTER_DEADLINE_MS);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
        .ap_connected = true,
        .ap_record = {
            .bssid = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
            .ssid = "current-ap",
            .rssi = -50,
            .primary = 1,
        },
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);

    esp_wifi_service_profile_t current_profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = 1,
    };
    strlcpy(current_profile.ssid, (const char *)wrap.ap_record.ssid, sizeof(current_profile.ssid));
    wifi_ap_record_t stay_ap = wrap.ap_record;
    stay_ap.authmode = WIFI_AUTH_OPEN;

    reeval_prep_ut_t ctx = {
        .wrap = &wrap,
        .ut = &ut,
        .entered = xSemaphoreCreateBinary(),
        .go = xSemaphoreCreateBinary(),
        .done = xSemaphoreCreateBinary(),
        .result = ESP_ERR_NO_MEM,
    };
    const bool ready = wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL && ctx.entered != NULL && ctx.go != NULL && ctx.done != NULL;
    const esp_wifi_service_connect_cfg_t first = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_SHORT_SEC,
    };

    esp_err_t added = ESP_FAIL;
    esp_err_t reeval = ESP_FAIL;
    bool first_scan = false;
    esp_err_t cancelled = ESP_ERR_NO_MEM;
    bool task_started = false;
    bool entered = false;
    bool bound_fired = false;
    bool task_done = false;
    bool rssi_scan = false;
    TickType_t rssi_elapsed = 0;

    if (ready) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        added = esp_wifi_service_profile_mgr_add(ut.manager, &current_profile);
        reeval = esp_wifi_service_request_reeval(ut.service);
        first_scan = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        if (first_scan && wrap.scan_cb != NULL) {
            wrap.scan_cb(ESP_OK, 1, &stay_ap, wrap.scan_cb_ctx);
        }
        cancelled = esp_wifi_service_request_connect_ex(ut.service, &first);
        xSemaphoreTake(wrap.disconnect_called, 0);
        xSemaphoreTake(wrap.scan_called, 0);
        ut.ram.on_primary_write = reeval_prep_ut_on_write;
        ut.ram.on_primary_write_ctx = &ctx;
        task_started = xTaskCreate(reeval_prep_ut_connect_task, "reeval_prep_ut", DIRECT_UT_TASK_STACK, &ctx,
                                   DIRECT_UT_TASK_PRIO, NULL)
                       == pdPASS;
        entered = task_started && xSemaphoreTake(ctx.entered, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        if (entered) {
            bound_fired = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
            wrap.ap_record.rssi = -80;
            const TickType_t released_at = xTaskGetTickCount();
            xSemaphoreGive(ctx.go);
            task_done = xSemaphoreTake(ctx.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
            rssi_scan = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
            rssi_elapsed = xTaskGetTickCount() - released_at;
        }
    }

    if (task_started && !task_done) {
        xSemaphoreGive(ctx.go);
        xSemaphoreTake(ctx.done, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS));
    }
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (ctx.done != NULL) {
        vSemaphoreDelete(ctx.done);
    }
    if (ctx.go != NULL) {
        vSemaphoreDelete(ctx.go);
    }
    if (ctx.entered != NULL) {
        vSemaphoreDelete(ctx.entered);
    }
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_TRUE(ready);
    TEST_ASSERT_EQUAL(ESP_OK, added);
    TEST_ASSERT_EQUAL(ESP_OK, reeval);
    TEST_ASSERT_TRUE(first_scan);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, cancelled);
    TEST_ASSERT_TRUE(task_started);
    TEST_ASSERT_TRUE(entered);
    TEST_ASSERT_TRUE(bound_fired);
    TEST_ASSERT_TRUE(task_done);
    TEST_ASSERT_EQUAL(ESP_FAIL, ctx.result);
    TEST_ASSERT_TRUE(rssi_scan);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(pdMS_TO_TICKS(DRAIN_UT_RSSI_PERIOD_MS), rssi_elapsed);
}

TEST_CASE("request_connect_ex - cancel after drain bound launches connecting: selection scans again",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    resume_fail_ut_fill_ap(&wrap);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    bool left = false;
    bool bound_idle = false;
    bool attempted = false;
    esp_err_t cancelled = ESP_FAIL;
    bool cancel_left = false;
    bool cancel_bound = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        wrap.disconnect_result = ESP_ERR_WIFI_NOT_CONNECT;
        wrap.ap_connected = false;
        bound_idle = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        /* The launched attempt is connecting, so cancelling it owes a disconnect event */
        if (attempted) {
            wrap.disconnect_result = ESP_OK;
        }
        xSemaphoreTake(wrap.scan_called, 0);
        const uint32_t scans_before_cancel = wrap.scans;
        cancelled = attempted ? esp_wifi_service_request_reeval(ut.service) : ESP_FAIL;
        cancel_left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        cancel_bound = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect_result(&ut, ESP_ERR_INVALID_STATE);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        scan_started = scan_started && wrap.scans > scans_before_cancel;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(left);
    TEST_ASSERT_TRUE(bound_idle);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL(ESP_OK, cancelled);
    TEST_ASSERT_TRUE(cancel_left);
    TEST_ASSERT_TRUE(cancel_bound);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, reported);
    TEST_ASSERT_TRUE(scan_started);
}

TEST_CASE("request_connect - single attempt ends with ESP_FAIL: result is reported before selection scans",
          "[wifi_service][connect][timeout=30]")
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    char ssid[] = DIRECT_UT_MISSING_SSID;
    esp_err_t submitted = ESP_ERR_NO_MEM;
    esp_err_t post_err = ESP_FAIL;
    bool attempted = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, 0);
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        post_err = drain_ut_post_disconnect();
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_STA_CONFIG);
        direct_ut_expect(&ut, ESP_WIFI_SERVICE_EVENT_DISCONNECTED);
        direct_ut_expect_result(&ut, ESP_FAIL);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(DRAIN_UT_SCAN_WAIT_MS)) == pdTRUE;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(ESP_FAIL, reported);
    TEST_ASSERT_TRUE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(1, wrap.scans);
}

static void resume_fail_ut_expect_no_scan(uint8_t reason, esp_err_t expected)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DIRECT_UT_ATTEMPTS,
    };
    esp_err_t submitted = ESP_ERR_NO_MEM;
    esp_err_t post_err = ESP_FAIL;
    bool attempted = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = esp_wifi_service_request_connect_ex(ut.service, &cfg);
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        post_err = direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, reason);
        direct_ut_expect_result(&ut, expected);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(RESUME_FAIL_UT_QUIET_MS)) == pdTRUE;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(expected, reported);
    TEST_ASSERT_FALSE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(0, wrap.scans);
}

TEST_CASE("request_connect_ex - password rejection while connecting: selection does not scan",
          "[wifi_service][connect][timeout=30]")
{
    resume_fail_ut_expect_no_scan(WIFI_REASON_AUTH_FAIL, ESP_ERR_WIFI_PASSWORD);
}

TEST_CASE("request_connect_ex - external disconnect while connecting: selection does not scan",
          "[wifi_service][connect][timeout=30]")
{
    resume_fail_ut_expect_no_scan(WIFI_REASON_ASSOC_LEAVE, ESP_ERR_INVALID_STATE);
}

static void resume_fail_ut_expect_no_scan_after_leave(bool legacy, uint8_t reason, esp_err_t expected)
{
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    void *occupied = pvTaskGetThreadLocalStoragePointer(NULL, SCAN_WRAP_TLS_INDEX);
    if (occupied) {
        direct_ut_close(&ut);
    }
    TEST_ASSERT_NULL(occupied);

    drain_wrap_ctx_t wrap = {
        .cookie = DRAIN_WRAP_COOKIE,
        .disconnect_result = ESP_OK,
        .connect_called = xSemaphoreCreateBinary(),
        .disconnect_called = xSemaphoreCreateBinary(),
        .scan_called = xSemaphoreCreateBinary(),
        .intercept_scan = true,
    };
    resume_fail_ut_fill_ap(&wrap);
    drain_wrap_tasks_t tasks = {0};
    drain_wrap_tasks_find(&tasks);
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = DRAIN_UT_CONNECT_ATTEMPTS,
    };
    char ssid[] = DIRECT_UT_MISSING_SSID;
    esp_err_t submitted = ESP_ERR_NO_MEM;
    esp_err_t leave_err = ESP_FAIL;
    esp_err_t post_err = ESP_FAIL;
    bool left = false;
    bool attempted = false;
    bool scan_started = false;
    unsigned results = 0;
    esp_err_t reported = ESP_OK;
    if (wrap.connect_called != NULL && wrap.disconnect_called != NULL && wrap.scan_called != NULL) {
        drain_wrap_bind(&wrap, NULL);
        drain_wrap_tasks_bind(&tasks, &wrap);
        submitted = legacy ? esp_wifi_service_request_connect(ut.service, ssid, NULL, 0, 0)
                           : esp_wifi_service_request_connect_ex(ut.service, &cfg);
        left = xSemaphoreTake(wrap.disconnect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        wrap.ap_connected = false;
        leave_err = direct_ut_post_disconnect((const char *)wrap.ap_record.ssid, WIFI_REASON_BEACON_TIMEOUT);
        attempted = xSemaphoreTake(wrap.connect_called, pdMS_TO_TICKS(DRAIN_UT_SUBMIT_WAIT_MS)) == pdTRUE;
        post_err = attempted ? direct_ut_post_disconnect(DIRECT_UT_MISSING_SSID, reason) : ESP_FAIL;
        direct_ut_expect_result(&ut, expected);
        scan_started = xSemaphoreTake(wrap.scan_called, pdMS_TO_TICKS(RESUME_FAIL_UT_QUIET_MS)) == pdTRUE;
        results = ut.results;
        reported = ut.reported;
    }
    drain_wrap_bind(NULL, NULL);
    drain_wrap_tasks_restore(&tasks);
    direct_ut_close(&ut);
    if (wrap.scan_called != NULL) {
        vSemaphoreDelete(wrap.scan_called);
    }
    if (wrap.disconnect_called != NULL) {
        vSemaphoreDelete(wrap.disconnect_called);
    }
    if (wrap.connect_called != NULL) {
        vSemaphoreDelete(wrap.connect_called);
    }

    TEST_ASSERT_NOT_NULL(wrap.connect_called);
    TEST_ASSERT_NOT_NULL(wrap.disconnect_called);
    TEST_ASSERT_NOT_NULL(wrap.scan_called);
    TEST_ASSERT_EQUAL(ESP_OK, submitted);
    TEST_ASSERT_TRUE(left);
    TEST_ASSERT_EQUAL(ESP_OK, leave_err);
    TEST_ASSERT_TRUE(attempted);
    TEST_ASSERT_EQUAL(ESP_OK, post_err);
    TEST_ASSERT_EQUAL_UINT32(1, results);
    TEST_ASSERT_EQUAL(expected, reported);
    TEST_ASSERT_FALSE(scan_started);
    TEST_ASSERT_EQUAL_UINT32(0, wrap.scans);
}

TEST_CASE("request_connect_ex - password rejection after leaving: selection does not scan",
          "[wifi_service][connect][timeout=30]")
{
    resume_fail_ut_expect_no_scan_after_leave(false, WIFI_REASON_AUTH_FAIL, ESP_ERR_WIFI_PASSWORD);
}

TEST_CASE("request_connect_ex - external disconnect after leaving: selection does not scan",
          "[wifi_service][connect][timeout=30]")
{
    resume_fail_ut_expect_no_scan_after_leave(false, WIFI_REASON_ASSOC_LEAVE, ESP_ERR_INVALID_STATE);
}

TEST_CASE("request_connect - password rejection after leaving: selection does not scan",
          "[wifi_service][connect][timeout=30]")
{
    resume_fail_ut_expect_no_scan_after_leave(true, WIFI_REASON_AUTH_FAIL, ESP_ERR_WIFI_PASSWORD);
}

#endif  /* CONFIG_FREERTOS_THREAD_LOCAL_STORAGE_POINTERS > 1 */

#define PREPARE_UT_CONNECT_ATTEMPTS  1
#define PREPARE_UT_OP_WAIT_MS        (DIRECT_UT_WAIT_SEC * 1000)
#define PREPARE_UT_REQUEST_WAIT_MS   ((DIRECT_UT_WAIT_SEC + PREPARE_UT_WAIT_SLACK_SEC) * 1000)
#define PREPARE_UT_SCAN_QUIET_MS     2000  /* Quiet window after the operation; a stale restart scans here */
#define PREPARE_UT_RELEASE_WAIT_MS   2000  /* A cancelled request returns at once; teardown frees the rest */
#define PREPARE_UT_WAIT_SLACK_SEC    5     /* Slack on top of the request's own wait_sec deadline */

/**
 * @brief  Pause of one direct request inside its profile save
 */
typedef struct {
    SemaphoreHandle_t  entered;    /*!< Given while the request waits inside the profile save */
    SemaphoreHandle_t  go;         /*!< Given to let the paused request continue */
    SemaphoreHandle_t  op_done;    /*!< Given when the concurrent service operation returned */
    esp_err_t          op_result;  /*!< Result of the concurrent service operation */
} prepare_ut_pause_t;

/**
 * @brief  Concurrent service operation started while a direct request is paused
 */
typedef struct {
    prepare_ut_pause_t *pause;         /*!< Pause shared with the request */
    esp_wifi_service_t *service;       /*!< Service under test */
    bool                stop_service;  /*!< Stop the service instead of starting provisioning */
} prepare_ut_op_t;

/**
 * @brief  Completion signal of the selection scans that follow the concurrent operation
 */
typedef struct {
    SemaphoreHandle_t             done;  /*!< Given for every SCAN_DONE event */
    esp_event_handler_instance_t  inst;  /*!< SCAN_DONE handler registered after the fixture */
} prepare_ut_scan_t;

/**
 * @brief  Outcome of a direct request that a concurrent service operation meets during its save
 */
typedef struct {
    bool                 ready;             /*!< Semaphores and the scan handler exist */
    bool                 started;           /*!< Service start for the stop scenario succeeded */
    bool                 connect_started;   /*!< Direct request task created */
    bool                 entered;           /*!< Direct request paused inside the profile save */
    bool                 op_started;        /*!< Operation task created */
    bool                 op_finished;       /*!< Operation returned */
    bool                 request_finished;  /*!< Direct request returned */
    bool                 scan_after_op;     /*!< SCAN_DONE reported after the operation returned */
    bool                 running;           /*!< Provisioning reported running afterwards */
    bool                 agent_started;     /*!< Fake agent started afterwards */
    unsigned             start_count;       /*!< Fake agent start calls */
    unsigned             stop_count;        /*!< Fake agent stop calls */
    esp_err_t            op_result;         /*!< Result of the service operation */
    esp_err_t            result;            /*!< Result returned to the direct request */
    esp_err_t            running_query;     /*!< Result of the provisioning state query */
    esp_err_t            state_query;       /*!< Result of the service state query */
    esp_err_t            stored;            /*!< Result of reading the saved profile */
    esp_service_state_t  state;             /*!< Service state afterwards */
} prepare_ut_outcome_t;

static esp_err_t prepare_ut_on_write(void *ctx)
{
    prepare_ut_pause_t *pause = ctx;
    /* Runs under the profile manager lock, so it must not call the profile manager or the service */
    xSemaphoreGive(pause->entered);
    return xSemaphoreTake(pause->go, pdMS_TO_TICKS(PREPARE_UT_OP_WAIT_MS)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

static void prepare_ut_on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    prepare_ut_scan_t *scan = arg;
    if (scan == NULL || scan->done == NULL || base != WIFI_EVENT || id != WIFI_EVENT_SCAN_DONE) {
        return;
    }
    xSemaphoreGive(scan->done);
}

static void prepare_ut_connect_task(void *arg)
{
    direct_ut_t *ut = arg;
    const esp_wifi_service_connect_cfg_t cfg = {
        .ssid = DIRECT_UT_MISSING_SSID,
        .max_attempts = PREPARE_UT_CONNECT_ATTEMPTS,
        .wait_sec = DIRECT_UT_WAIT_SEC,
    };
    ut->result = esp_wifi_service_request_connect_ex(ut->service, &cfg);
    xSemaphoreGive(ut->done);
    vTaskDelete(NULL);
}

static void prepare_ut_op_task(void *arg)
{
    prepare_ut_op_t *op = arg;
    if (op->stop_service) {
        op->pause->op_result = esp_service_stop((esp_service_t *)op->service);
    } else {
        op->pause->op_result = esp_wifi_service_start_provisioning(op->service);
    }
    xSemaphoreGive(op->pause->op_done);
    vTaskDelete(NULL);
}

static void prepare_ut_run(bool stop_service, prepare_ut_outcome_t *out)
{
    direct_ut_t ut = {
        .attach_agent = true,
    };
    direct_ut_open(&ut);
    prepare_ut_pause_t pause = {
        .entered = xSemaphoreCreateBinary(),
        .go = xSemaphoreCreateBinary(),
        .op_done = xSemaphoreCreateBinary(),
    };
    prepare_ut_scan_t scan = {
        .done = xSemaphoreCreateBinary(),
    };
    prepare_ut_op_t op = {
        .pause = &pause,
        .service = ut.service,
        .stop_service = stop_service,
    };
    ut.done = xSemaphoreCreateBinary();
    out->ready = ut.done != NULL && pause.entered != NULL && pause.go != NULL && pause.op_done != NULL && scan.done != NULL;
    esp_err_t scan_reg = ESP_ERR_INVALID_STATE;
    if (out->ready) {
        scan_reg = esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, prepare_ut_on_scan_done,
                                                       &scan, &scan.inst);
        out->ready = scan_reg == ESP_OK;
    }
    if (out->ready && stop_service) {
        /* Stop from the initialized state is a no-op that never reaches the selector stop */
        out->started = esp_service_start((esp_service_t *)ut.service) == ESP_OK;
        out->ready = out->started;
    }
    if (out->ready) {
        ut.ram.on_primary_write = prepare_ut_on_write;
        ut.ram.on_primary_write_ctx = &pause;
        out->connect_started = xTaskCreate(prepare_ut_connect_task, "prep_connect_ut", DIRECT_UT_TASK_STACK, &ut,
                                           DIRECT_UT_TASK_PRIO, NULL)
                               == pdPASS;
        out->entered = out->connect_started && xSemaphoreTake(pause.entered, pdMS_TO_TICKS(PREPARE_UT_OP_WAIT_MS)) == pdTRUE;
        if (out->entered) {
            out->op_started = xTaskCreate(prepare_ut_op_task, "prep_op_ut", DIRECT_UT_TASK_STACK, &op,
                                          DIRECT_UT_TASK_PRIO, NULL) == pdPASS;
            xSemaphoreGive(pause.go);
            out->op_finished = out->op_started && xSemaphoreTake(pause.op_done, pdMS_TO_TICKS(PREPARE_UT_OP_WAIT_MS)) == pdTRUE;
        }
        out->request_finished = out->connect_started && xSemaphoreTake(ut.done, pdMS_TO_TICKS(PREPARE_UT_REQUEST_WAIT_MS)) == pdTRUE;
        out->result = ut.result;
        if (out->op_finished && out->request_finished) {
            /* Drop a scan event that predates the operation result */
            xSemaphoreTake(scan.done, 0);
            out->scan_after_op = xSemaphoreTake(scan.done, pdMS_TO_TICKS(PREPARE_UT_SCAN_QUIET_MS)) == pdTRUE;
        }
    }
    ut.ram.on_primary_write = NULL;
    ut.ram.on_primary_write_ctx = NULL;
    if (out->connect_started && !out->request_finished) {
        /* Release the request, and a save still waiting for go, before their semaphores go away */
        esp_wifi_service_start_provisioning(ut.service);
        xSemaphoreGive(pause.go);
        xSemaphoreTake(ut.done, pdMS_TO_TICKS(PREPARE_UT_RELEASE_WAIT_MS));
    }
    if (!out->op_started || out->op_finished) {
        out->running_query = esp_wifi_service_is_provisioning_running(ut.service, &out->running);
        out->state_query = esp_service_get_state((const esp_service_t *)ut.service, &out->state);
        esp_wifi_service_profile_t saved = {0};
        out->stored = esp_wifi_service_profile_mgr_get(ut.manager, DIRECT_UT_MISSING_SSID, &saved);
        out->agent_started = ut.agent.started;
        out->start_count = ut.agent.start_count;
        out->stop_count = ut.agent.stop_count;
        out->op_result = pause.op_result;
        /* The stale request may or may not have emitted STA_CONFIG first, so the order is not asserted */
        direct_ut_queued_event_t item = {0};
        while (direct_ut_take(&ut, &item, 0)) {
        }
        direct_ut_close(&ut);
    }
    esp_err_t scan_unreg = ESP_OK;
    if (scan_reg == ESP_OK) {
        scan_unreg = esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, scan.inst);
    }
    if (ut.done != NULL) {
        vSemaphoreDelete(ut.done);
    }
    if (scan.done != NULL) {
        vSemaphoreDelete(scan.done);
    }
    if (pause.op_done != NULL) {
        vSemaphoreDelete(pause.op_done);
    }
    if (pause.go != NULL) {
        vSemaphoreDelete(pause.go);
    }
    if (pause.entered != NULL) {
        vSemaphoreDelete(pause.entered);
    }
    TEST_ASSERT_TRUE(out->ready);
    TEST_ASSERT_TRUE(out->connect_started);
    TEST_ASSERT_TRUE(out->entered);
    TEST_ASSERT_TRUE(out->op_started);
    TEST_ASSERT_TRUE(out->op_finished);
    TEST_ASSERT_TRUE(out->request_finished);
    TEST_ASSERT_EQUAL(ESP_OK, out->op_result);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, out->result);
    TEST_ASSERT_FALSE(out->scan_after_op);
    TEST_ASSERT_EQUAL(ESP_OK, out->running_query);
    TEST_ASSERT_EQUAL(ESP_OK, out->state_query);
    TEST_ASSERT_EQUAL(ESP_OK, out->stored);
    TEST_ASSERT_EQUAL(ESP_OK, scan_unreg);
}

TEST_CASE("request_connect_ex - provisioning starts during profile save: "
          "keeps provisioning running and the selector stopped",
          "[wifi_service][connect][reentrant][timeout=180]")
{
    prepare_ut_outcome_t out = {0};
    prepare_ut_run(false, &out);
    TEST_ASSERT_TRUE(out.running);
    TEST_ASSERT_TRUE(out.agent_started);
    TEST_ASSERT_EQUAL_UINT32(1, out.start_count);
    TEST_ASSERT_EQUAL_UINT32(0, out.stop_count);
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_INITIALIZED, out.state);
}

TEST_CASE("request_connect_ex - service stops during profile save: the selector stays stopped",
          "[wifi_service][connect][reentrant][timeout=180]")
{
    prepare_ut_outcome_t out = {0};
    prepare_ut_run(true, &out);
    TEST_ASSERT_TRUE(out.started);
    TEST_ASSERT_FALSE(out.running);
    TEST_ASSERT_FALSE(out.agent_started);
    TEST_ASSERT_EQUAL_UINT32(1, out.start_count);
    TEST_ASSERT_EQUAL_UINT32(1, out.stop_count);
    TEST_ASSERT_EQUAL(ESP_SERVICE_STATE_INITIALIZED, out.state);
}

#if CONFIG_WIFI_SERVICE_TEST_WITH_SSID
#define FIN_UT_CONNECT_WAIT_SEC  45
#define FIN_UT_CONNECT_ATTEMPTS  3
/* More than the receive window the sink is started with, so the FIN waits behind the last bytes */
#define FIN_UT_PAYLOAD_BYTES     (32 * 1024)
/* The FIN bound is one retransmission interval plus one coarse tick; the rest covers the teardown itself */
#define FIN_UT_DESTROY_MAX_MS    6000

static esp_err_t fin_ut_sink_address(const char *sink, struct sockaddr_in *address)
{
    char host[16] = {0};
    unsigned port = 0;
    if (sscanf(sink, "%15[^:]:%u", host, &port) != 2 || port == 0 || port > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_ip4_addr_t ip = {0};
    const esp_err_t err = esp_netif_str_to_ip4(host, &ip);
    if (err != ESP_OK) {
        return err;
    }
    address->sin_family = AF_INET;
    address->sin_port = htons((uint16_t)port);
    address->sin_addr.s_addr = ip.addr;
    ESP_LOGI("fin_ut", "sink %s:%u", inet_ntoa(address->sin_addr), port);
    return ESP_OK;
}

TEST_CASE("destroy - TCP socket closed right before the call: the FIN is sent and the call stays bounded",
          "[wifi_service][lifecycle][ssid][wifi][timeout=120]")
{
    const char *sink = CONFIG_WIFI_SERVICE_TEST_TCP_SINK;
    if (sink[0] == '\0') {
        TEST_IGNORE_MESSAGE("set WIFI_SERVICE_TEST_TCP_SINK to the host that runs tcp_sink.py");
    }
    struct sockaddr_in peer = {0};
    TEST_ASSERT_EQUAL(ESP_OK, fin_ut_sink_address(sink, &peer));
    direct_ut_t ut = {0};
    direct_ut_open(&ut);
    char ssid[] = TEST_WIFI_SSID;
    char password[] = TEST_WIFI_PASSWORD;
    /* The association does not succeed at once every time, so the request gets its normal retries */
    const esp_wifi_service_connect_cfg_t request = {
        .ssid = ssid,
        .password = password,
        .max_attempts = FIN_UT_CONNECT_ATTEMPTS,
        .wait_sec = FIN_UT_CONNECT_WAIT_SEC,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_request_connect_ex(ut.service, &request));
    const int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, sock);
    const int connected = connect(sock, (struct sockaddr *)&peer, sizeof(peer));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, connected, strerror(errno));
    /* The Unity task cannot spare this much stack */
    uint8_t *payload = heap_caps_malloc(FIN_UT_PAYLOAD_BYTES, MALLOC_CAP_8BIT);
    TEST_ASSERT_NOT_NULL(payload);
    memset(payload, 0xA5, FIN_UT_PAYLOAD_BYTES);
    const int sent = send(sock, payload, FIN_UT_PAYLOAD_BYTES, MSG_DONTWAIT);
    heap_caps_free(payload);
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(0, sent, strerror(errno));
    ESP_LOGI("fin_ut", "%d bytes queued before close; the sink must read exactly these and then EOF", sent);
    /* The subscriber is detached first, so that destroy follows close without any other step in between */
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_unsubscribe((esp_service_t *)ut.service, NULL, ADF_EVENT_ANY_ID));
    TEST_ASSERT_EQUAL_INT(0, close(sock));
    const int64_t start = esp_timer_get_time();
    const esp_err_t destroyed = esp_wifi_service_destroy(ut.service);
    const int32_t elapsed_ms = (int32_t)((esp_timer_get_time() - start) / 1000);
    ESP_LOGI("fin_ut", "destroy after close took %" PRId32 " ms; the sink must report EOF", elapsed_ms);
    vQueueDelete(ut.events);
    esp_wifi_service_profile_mgr_deinit(ut.manager);
    esp_config_storage_deinit(ut.storage);

    TEST_ASSERT_EQUAL(ESP_OK, destroyed);
    TEST_ASSERT_LESS_OR_EQUAL_INT32(FIN_UT_DESTROY_MAX_MS, elapsed_ms);
}
#endif  /* CONFIG_WIFI_SERVICE_TEST_WITH_SSID */
