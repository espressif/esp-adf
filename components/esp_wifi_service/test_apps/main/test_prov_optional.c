/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <string.h>

#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE || CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE || \
    CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif  /* HTTP, BLUFI or NETWORK provisioning agent */

#include "unity.h"

#include "esp_wifi_service.h"
#include "test_wifi_service_storage.h"

#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_wifi.h"
#include "esp_service_scheduler.h"
#include "esp_wifi_service_prov_http.h"
#include "esp_wifi_service_scheduler.h"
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
#define HTTP_UT_SERVER_PORT          80
#define HTTP_UT_SOFTAP_CHANNEL       1
#define HTTP_UT_SOFTAP_MAX_CONN      1
#define HTTP_UT_PROFILE_PRIORITY     7
#define HTTP_UT_TIMEOUT_MS           5000
#define HTTP_UT_NETIF_WAIT_MS        3000
#define HTTP_UT_NETIF_POLL_MS        20
#define HTTP_UT_HOST_LEN             16
#define HTTP_UT_AP_NETIF_IFKEY       "WIFI_AP_DEF"
#define HTTP_STATUS_OK               200
#define HTTP_STATUS_BAD_REQUEST      400
#define HTTP_STATUS_SERVER_ERROR     500

#define HTTP_UT_BODY_CAP             512
#define HTTP_UT_JSON_OVERHEAD        64
#define HTTP_UT_CREDENTIAL_BODY_CAP  \
    (ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN + HTTP_UT_JSON_OVERHEAD)

#define HTTP_UT_AGENT_NAME          "http-ut"
#define HTTP_UT_SOFTAP_SSID         "wifi-svc-http-ut"
#define HTTP_UT_SOFTAP_PASSWORD     "testpass"
#define HTTP_UT_SHORT_PASSWORD      "short"
#define HTTP_UT_PROFILE_PASSWORD    "http-ut-password"
#define HTTP_UT_SSID_A              "http-ut-a"
#define HTTP_UT_SSID_B              "http-ut-b"
#define HTTP_UT_SSID_C              "http-ut-c"
#define HTTP_UT_SSID_ENCODED        "ut ap+net/5g"
#define HTTP_UT_SSID_ENCODED_QUERY  "ssid=ut%20ap%2Bnet%2F5g"
#define HTTP_UT_JSON_CONTENT_TYPE   "application/json"
#define HTTP_UT_TEXT_CONTENT_TYPE   "text/plain"
#define HTTP_UT_RESULT_OK           "\"result\":\"ok\""
#define HTTP_UT_RESULT_FAILED       "\"result\":\"failed\""
#define HTTP_UT_PROFILES_PATH       "/prov/profiles"
#define HTTP_UT_ENABLED_PATH        "/prov/profiles/enabled"

#define HTTP_UT_SCHED_PRIO_URI       "/ut/sched_prio"
#define HTTP_UT_STOP_PATH            "/prov/stop"
#define HTTP_UT_STOP_WAIT_MS         5000
#define HTTP_UT_HTTPD_CORE_OVERRIDE  0

#define HTTP_UT_HTTPD_PRIO_OVERRIDE  (tskIDLE_PRIORITY + 4)
#define HTTP_UT_STOP_PRIO_OVERRIDE   (tskIDLE_PRIORITY + 2)
#define HTTP_UT_DNS_PRIO_OVERRIDE    6
#define HTTP_UT_HTTPD_PRIO_DEFAULT   (tskIDLE_PRIORITY + 5)
#define HTTP_UT_STOP_PRIO_DEFAULT    (tskIDLE_PRIORITY + 1)
#define HTTP_UT_DNS_PRIO_DEFAULT     5

static const char *TAG = "wifi_service_ut_http";

typedef struct {
    char   body[HTTP_UT_BODY_CAP];
    size_t len;
    int    status;
    bool   overflowed;
} http_ut_response_t;

typedef struct {
    wifi_service_test_storage_ctx_t  ram;
    esp_config_storage_t             storage;
    esp_wifi_service_profile_mgr_t   manager;
    esp_wifi_service_prov_t          http_prov;
    esp_wifi_service_t              *service;
    char                             host[HTTP_UT_HOST_LEN];
} http_ut_env_t;

static esp_wifi_service_prov_t create_http_agent_with_routes(esp_wifi_service_profile_mgr_t manager, const char *name,
                                                             const char *softap_password,
                                                             esp_wifi_service_prov_http_register_cb_t register_cb,
                                                             void *register_ctx)
{
    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_http_config_t http_cfg = {
        .name = name,
        .port = HTTP_UT_SERVER_PORT,
        .profile_manager = manager,
        .softap = {
            .ssid = HTTP_UT_SOFTAP_SSID,
            .password = softap_password,
            .channel = HTTP_UT_SOFTAP_CHANNEL,
            .max_connection = HTTP_UT_SOFTAP_MAX_CONN,
        },
        .register_cb = register_cb,
        .register_ctx = register_ctx,
        .default_priority = HTTP_UT_PROFILE_PRIORITY,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_http_create(&http_cfg, &prov));
    TEST_ASSERT_NOT_NULL(prov);
    return prov;
}

static esp_wifi_service_prov_t create_http_agent(esp_wifi_service_profile_mgr_t manager, const char *name,
                                                 const char *softap_password)
{
    return create_http_agent_with_routes(manager, name, softap_password, NULL, NULL);
}

static void open_http_env_with_routes(http_ut_env_t *env, const char *service_name, const char *softap_password,
                                      esp_wifi_service_prov_http_register_cb_t register_cb, void *register_ctx)
{
    memset(env, 0, sizeof(*env));
    create_profile_mgr(&env->ram, &env->storage, &env->manager);
    env->http_prov = create_http_agent_with_routes(env->manager, HTTP_UT_AGENT_NAME, softap_password, register_cb,
                                                   register_ctx);
    esp_wifi_service_prov_t prov_list[] = {env->http_prov};
    const esp_wifi_service_config_t service_cfg = {
        .name = service_name,
        .profile_manager = env->manager,
        .prov_list = prov_list,
        .prov_num = sizeof(prov_list) / sizeof(prov_list[0]),
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &env->service));
}

static void open_http_env(http_ut_env_t *env, const char *service_name, const char *softap_password)
{
    open_http_env_with_routes(env, service_name, softap_password, NULL, NULL);
}

static void close_http_env(http_ut_env_t *env)
{
    /* Enabled profiles would make stop_provisioning start the selector, which these tests do not exercise */
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_clear_all(env->manager));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(env->service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(env->service));
    esp_wifi_service_prov_http_destroy(env->http_prov);
    esp_wifi_service_profile_mgr_deinit(env->manager);
    esp_config_storage_deinit(env->storage);
}

static void add_http_profile(esp_wifi_service_profile_mgr_t manager, const char *ssid)
{
    esp_wifi_service_profile_t profile = {
        .flags = ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED,
        .priority = HTTP_UT_PROFILE_PRIORITY,
    };
    strlcpy(profile.ssid, ssid, sizeof(profile.ssid));
    strlcpy(profile.password, HTTP_UT_PROFILE_PASSWORD, sizeof(profile.password));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_add(manager, &profile));
}

static void assert_profile_enabled(esp_wifi_service_profile_mgr_t manager, const char *ssid, bool enabled)
{
    esp_wifi_service_profile_t profile = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_get(manager, ssid, &profile));
    TEST_ASSERT_EQUAL_UINT8(enabled ? ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED : 0,
                            profile.flags & ESP_WIFI_SERVICE_PROFILE_FLAG_ENABLED);
}

static void assert_profile_missing(esp_wifi_service_profile_mgr_t manager, const char *ssid)
{
    esp_wifi_service_profile_t profile = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_wifi_service_profile_mgr_get(manager, ssid, &profile));
}

/* The SoftAP netif is brought up by the asynchronous AP-start event, after start_provisioning returns */
static void wait_ap_netif_up(http_ut_env_t *env)
{
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey(HTTP_UT_AP_NETIF_IFKEY);
    TEST_ASSERT_NOT_NULL(ap_netif);
    for (int waited = 0; waited < HTTP_UT_NETIF_WAIT_MS; waited += HTTP_UT_NETIF_POLL_MS) {
        if (esp_netif_is_netif_up(ap_netif)) {
            esp_netif_ip_info_t ip_info = {0};
            TEST_ASSERT_EQUAL(ESP_OK, esp_netif_get_ip_info(ap_netif, &ip_info));
            TEST_ASSERT_NOT_EQUAL_UINT32(0, ip_info.ip.addr);
            snprintf(env->host, sizeof(env->host), IPSTR, IP2STR(&ip_info.ip));
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(HTTP_UT_NETIF_POLL_MS));
    }
    TEST_FAIL_MESSAGE("SoftAP netif did not come up before the loopback request");
}

static esp_err_t http_ut_on_event(esp_http_client_event_t *evt)
{
    http_ut_response_t *response = evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_DATA || !response) {
        return ESP_OK;
    }
    if (response->len + (size_t)evt->data_len >= sizeof(response->body)) {
        response->overflowed = true;
        return ESP_OK;
    }
    memcpy(response->body + response->len, evt->data, (size_t)evt->data_len);
    response->len += (size_t)evt->data_len;
    response->body[response->len] = '\0';
    return ESP_OK;
}

static esp_err_t http_ut_request(http_ut_env_t *env, esp_http_client_method_t method, const char *path,
                                 const char *query, const char *content_type, const char *body,
                                 http_ut_response_t *response)
{
    memset(response, 0, sizeof(*response));
    esp_http_client_config_t cfg = {
        .host = env->host,
        .port = HTTP_UT_SERVER_PORT,
        .path = path,
        .query = query,
        .method = method,
        .timeout_ms = HTTP_UT_TIMEOUT_MS,
        .event_handler = http_ut_on_event,
        .user_data = response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "Loopback request failed: client init for %s", path);
        return ESP_FAIL;
    }
    if (content_type) {
        esp_http_client_set_header(client, "Content-Type", content_type);
    }
    if (body) {
        esp_http_client_set_post_field(client, body, (int)strlen(body));
    }
    esp_err_t ret = esp_http_client_perform(client);
    if (ret == ESP_OK && response->overflowed) {
        ESP_LOGE(TAG, "Loopback response exceeded %u bytes for %s", (unsigned)sizeof(response->body), path);
        ret = ESP_ERR_NO_MEM;
    } else if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Loopback request failed: %s, err=%s", path, esp_err_to_name(ret));
    }
    if (ret == ESP_OK) {
        response->status = esp_http_client_get_status_code(client);
    }
    esp_http_client_cleanup(client);
    return ret;
}

static void http_ut_get(http_ut_env_t *env, const char *path, http_ut_response_t *response)
{
    TEST_ASSERT_EQUAL(ESP_OK, http_ut_request(env, HTTP_METHOD_GET, path, NULL, NULL, NULL, response));
}

static void http_ut_post(http_ut_env_t *env, const char *path, const char *content_type, const char *body,
                         http_ut_response_t *response)
{
    TEST_ASSERT_EQUAL(ESP_OK, http_ut_request(env, HTTP_METHOD_POST, path, NULL, content_type, body, response));
}

static void http_ut_delete(http_ut_env_t *env, const char *query, http_ut_response_t *response)
{
    TEST_ASSERT_EQUAL(ESP_OK, http_ut_request(env, HTTP_METHOD_DELETE, HTTP_UT_PROFILES_PATH, query, NULL, NULL,
                                              response));
}

static const cJSON *json_item(const cJSON *object, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    TEST_ASSERT_NOT_NULL(item);
    return item;
}

static cJSON *get_profile_list(http_ut_env_t *env)
{
    http_ut_response_t response;
    http_ut_get(env, HTTP_UT_PROFILES_PATH, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    cJSON *list = cJSON_Parse(response.body);
    TEST_ASSERT_NOT_NULL(list);
    return list;
}

static void assert_profile_list(const cJSON *list, const char *const *ssids, size_t count)
{
    TEST_ASSERT_EQUAL((int)count, json_item(list, "count")->valueint);
    const cJSON *profiles = json_item(list, "profiles");
    TEST_ASSERT_TRUE(cJSON_IsArray(profiles));
    TEST_ASSERT_EQUAL((int)count, cJSON_GetArraySize(profiles));
    for (size_t i = 0; i < count; ++i) {
        const cJSON *item = cJSON_GetArrayItem(profiles, (int)i);
        TEST_ASSERT_NOT_NULL(item);
        TEST_ASSERT_EQUAL((int)i, json_item(item, "index")->valueint);
        TEST_ASSERT_EQUAL_STRING(ssids[i], json_item(item, "ssid")->valuestring);
    }
}

typedef enum {
    HTTP_UT_THREAD_NONE = -1,
    HTTP_UT_THREAD_HTTPD = 0,
    HTTP_UT_THREAD_SOFTAP_DNS,
    HTTP_UT_THREAD_HTTP_STOP,
    HTTP_UT_THREAD_COUNT,
} http_ut_thread_t;

typedef struct {
    volatile uint32_t     queries[HTTP_UT_THREAD_COUNT];
    volatile UBaseType_t  httpd_priority;
    volatile BaseType_t   httpd_core;
} http_ut_sched_ctx_t;

static http_ut_thread_t http_ut_sched_thread_of(const esp_service_thread_request_t *request)
{
    if (!ESP_SERVICE_SCHEDULER_SERVICE_NAME_IS(request, HTTP_UT_AGENT_NAME)) {
        return HTTP_UT_THREAD_NONE;
    }
    if (ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, ESP_WIFI_SERVICE_SCHED_TASK_HTTPD)) {
        return HTTP_UT_THREAD_HTTPD;
    }
    if (ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, ESP_WIFI_SERVICE_SCHED_TASK_SOFTAP_DNS)) {
        return HTTP_UT_THREAD_SOFTAP_DNS;
    }
    if (ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, ESP_WIFI_SERVICE_SCHED_TASK_HTTP_STOP)) {
        return HTTP_UT_THREAD_HTTP_STOP;
    }
    return HTTP_UT_THREAD_NONE;
}

static esp_err_t http_ut_sched_override_cb(const esp_service_thread_request_t *request,
                                           esp_service_thread_cfg_t *cfg, void *ctx)
{
    http_ut_sched_ctx_t *sched = ctx;
    http_ut_thread_t thread = http_ut_sched_thread_of(request);

    if (thread == HTTP_UT_THREAD_NONE) {
        return ESP_ERR_NOT_FOUND;
    }
    sched->queries[thread]++;
    if (thread == HTTP_UT_THREAD_HTTPD) {
        cfg->priority = HTTP_UT_HTTPD_PRIO_OVERRIDE;
        cfg->core_id = HTTP_UT_HTTPD_CORE_OVERRIDE;
    } else if (thread == HTTP_UT_THREAD_SOFTAP_DNS) {
        cfg->priority = HTTP_UT_DNS_PRIO_OVERRIDE;
    } else {
        cfg->priority = HTTP_UT_STOP_PRIO_OVERRIDE;
    }
    return ESP_OK;
}

static esp_err_t http_ut_sched_no_entry_cb(const esp_service_thread_request_t *request,
                                           esp_service_thread_cfg_t *cfg, void *ctx)
{
    http_ut_sched_ctx_t *sched = ctx;
    http_ut_thread_t thread = http_ut_sched_thread_of(request);

    if (thread != HTTP_UT_THREAD_NONE) {
        sched->queries[thread]++;
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t http_ut_sched_prio_get(httpd_req_t *req)
{
    http_ut_sched_ctx_t *sched = (http_ut_sched_ctx_t *)req->user_ctx;
    sched->httpd_priority = uxTaskPriorityGet(NULL);
    sched->httpd_core = xPortGetCoreID();
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t http_ut_register_sched_probe(void *httpd_handle, void *user_ctx)
{
    const httpd_uri_t route = {
        .uri = HTTP_UT_SCHED_PRIO_URI,
        .method = HTTP_GET,
        .handler = http_ut_sched_prio_get,
        .user_ctx = user_ctx,
    };
    return httpd_register_uri_handler((httpd_handle_t)httpd_handle, &route);
}

static void wait_provisioning_stopped(http_ut_env_t *env)
{
    for (int waited = 0; waited < HTTP_UT_STOP_WAIT_MS; waited += HTTP_UT_NETIF_POLL_MS) {
        bool running = true;
        TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(env->service, &running));
        if (!running) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(HTTP_UT_NETIF_POLL_MS));
    }
    TEST_FAIL_MESSAGE("Deferred HTTP stop did not stop provisioning before the timeout");
}

static void check_http_thread_priorities(http_ut_env_t *env, http_ut_sched_ctx_t *sched, UBaseType_t httpd_priority,
                                         UBaseType_t dns_priority, UBaseType_t stop_priority)
{
    TaskHandle_t dns_task = xTaskGetHandle(ESP_WIFI_SERVICE_SCHED_TASK_SOFTAP_DNS);
    TEST_ASSERT_NOT_NULL(dns_task);
    TEST_ASSERT_EQUAL(dns_priority, uxTaskPriorityGet(dns_task));

    http_ut_response_t response;
    http_ut_get(env, HTTP_UT_SCHED_PRIO_URI, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    TEST_ASSERT_EQUAL(httpd_priority, sched->httpd_priority);

    http_ut_post(env, HTTP_UT_STOP_PATH, NULL, NULL, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    TEST_ASSERT_NOT_NULL(strstr(response.body, HTTP_UT_RESULT_OK));
    /* The stop task deletes itself 500 ms after the request (HTTP_STOP_TASK_DELAY_MS), so look it up at once */
    TaskHandle_t stop_task = xTaskGetHandle(ESP_WIFI_SERVICE_SCHED_TASK_HTTP_STOP);
    TEST_ASSERT_NOT_NULL(stop_task);
    TEST_ASSERT_EQUAL(stop_priority, uxTaskPriorityGet(stop_task));
    wait_provisioning_stopped(env);
    TEST_ASSERT_GREATER_THAN(0, sched->queries[HTTP_UT_THREAD_HTTPD]);
    TEST_ASSERT_GREATER_THAN(0, sched->queries[HTTP_UT_THREAD_SOFTAP_DNS]);
    TEST_ASSERT_GREATER_THAN(0, sched->queries[HTTP_UT_THREAD_HTTP_STOP]);
}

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

TEST_CASE("http provisioning - POST /prov/profiles/enabled: toggles the profile by SSID",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-toggle-ut", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    add_http_profile(env.manager, HTTP_UT_SSID_A);
    add_http_profile(env.manager, HTTP_UT_SSID_B);
    wait_ap_netif_up(&env);
    http_ut_response_t response;

    http_ut_post(&env, HTTP_UT_ENABLED_PATH, HTTP_UT_JSON_CONTENT_TYPE,
                 "{\"ssid\":\"" HTTP_UT_SSID_A "\",\"enabled\":false}", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    TEST_ASSERT_NOT_NULL(strstr(response.body, HTTP_UT_RESULT_OK));
    assert_profile_enabled(env.manager, HTTP_UT_SSID_A, false);
    assert_profile_enabled(env.manager, HTTP_UT_SSID_B, true);

    http_ut_post(&env, HTTP_UT_ENABLED_PATH, HTTP_UT_JSON_CONTENT_TYPE,
                 "{\"ssid\":\"" HTTP_UT_SSID_A "\",\"enabled\":true}", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    assert_profile_enabled(env.manager, HTTP_UT_SSID_A, true);
    assert_profile_enabled(env.manager, HTTP_UT_SSID_B, true);

    http_ut_post(&env, HTTP_UT_ENABLED_PATH, HTTP_UT_JSON_CONTENT_TYPE,
                 "{\"ssid\":\"http-ut-missing\",\"enabled\":false}", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_SERVER_ERROR, response.status);
    TEST_ASSERT_NOT_NULL(strstr(response.body, HTTP_UT_RESULT_FAILED));
    assert_profile_enabled(env.manager, HTTP_UT_SSID_A, true);
    assert_profile_enabled(env.manager, HTTP_UT_SSID_B, true);

    close_http_env(&env);
}

TEST_CASE("http provisioning - DELETE /prov/profiles by index or encoded SSID: profile removed, bad indexes rejected",
          "[wifi_service][prov][http][timeout=90]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-delete-ut", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    add_http_profile(env.manager, HTTP_UT_SSID_A);
    add_http_profile(env.manager, HTTP_UT_SSID_B);
    add_http_profile(env.manager, HTTP_UT_SSID_C);
    wait_ap_netif_up(&env);

    const char *const three[] = {HTTP_UT_SSID_A, HTTP_UT_SSID_B, HTTP_UT_SSID_C};
    const char *const two[] = {HTTP_UT_SSID_A, HTTP_UT_SSID_C};
    const size_t three_count = sizeof(three) / sizeof(three[0]);
    const size_t two_count = sizeof(two) / sizeof(two[0]);
    cJSON *list = get_profile_list(&env);
    assert_profile_list(list, three, three_count);
    cJSON_Delete(list);

    http_ut_response_t response;
    http_ut_delete(&env, "index=1", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    TEST_ASSERT_NOT_NULL(strstr(response.body, HTTP_UT_RESULT_OK));
    assert_profile_missing(env.manager, HTTP_UT_SSID_B);
    list = get_profile_list(&env);
    assert_profile_list(list, two, two_count);
    cJSON_Delete(list);

    http_ut_delete(&env, "index=99", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    http_ut_delete(&env, "index=abc", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    http_ut_delete(&env, "index=-1", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    list = get_profile_list(&env);
    assert_profile_list(list, two, two_count);
    cJSON_Delete(list);

    add_http_profile(env.manager, HTTP_UT_SSID_ENCODED);
    http_ut_delete(&env, HTTP_UT_SSID_ENCODED_QUERY, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_OK, response.status);
    assert_profile_missing(env.manager, HTTP_UT_SSID_ENCODED);
    http_ut_delete(&env, "ssid=ab%2", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    http_ut_delete(&env, "ssid=http-ut-missing", &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    list = get_profile_list(&env);
    assert_profile_list(list, two, two_count);
    cJSON_Delete(list);

    close_http_env(&env);
}

TEST_CASE("http provisioning - POST /prov/profiles with an over-long SSID or password: answers 400",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-overlong-ut", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    wait_ap_netif_up(&env);

    char overlong_ssid[ESP_WIFI_SERVICE_PROFILE_SSID_MAX_LEN + 2] = {0};
    char overlong_password[ESP_WIFI_SERVICE_PROFILE_PASS_MAX_LEN + 2] = {0};
    memset(overlong_ssid, 's', sizeof(overlong_ssid) - 1);
    memset(overlong_password, 'p', sizeof(overlong_password) - 1);
    char body[HTTP_UT_CREDENTIAL_BODY_CAP] = {0};
    http_ut_response_t response;

    snprintf(body, sizeof(body), "{\"ssid\":\"%s\",\"password\":\"%s\"}", overlong_ssid, HTTP_UT_PROFILE_PASSWORD);
    http_ut_post(&env, HTTP_UT_PROFILES_PATH, HTTP_UT_JSON_CONTENT_TYPE, body, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);

    snprintf(body, sizeof(body), "{\"ssid\":\"%s\",\"password\":\"%s\"}", HTTP_UT_SSID_A, overlong_password);
    http_ut_post(&env, HTTP_UT_PROFILES_PATH, HTTP_UT_JSON_CONTENT_TYPE, body, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);

    uint8_t count = 1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_profile_mgr_count(env.manager, &count));
    TEST_ASSERT_EQUAL_UINT8(0, count);
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(env.service, &running));
    TEST_ASSERT_TRUE(running);

    close_http_env(&env);
}

TEST_CASE("http provisioning - POST /prov/profiles/enabled without JSON content type: answers 400",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-content-type-ut", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    add_http_profile(env.manager, HTTP_UT_SSID_A);
    wait_ap_netif_up(&env);

    const char *body = "{\"ssid\":\"" HTTP_UT_SSID_A "\",\"enabled\":false}";
    http_ut_response_t response;
    http_ut_post(&env, HTTP_UT_ENABLED_PATH, HTTP_UT_TEXT_CONTENT_TYPE, body, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    http_ut_post(&env, HTTP_UT_ENABLED_PATH, NULL, body, &response);
    TEST_ASSERT_EQUAL(HTTP_STATUS_BAD_REQUEST, response.status);
    assert_profile_enabled(env.manager, HTTP_UT_SSID_A, true);

    close_http_env(&env);
}

TEST_CASE("http provisioning - invalid SoftAP password: start fails with ESP_ERR_INVALID_ARG",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-bad-password-ut", HTTP_UT_SHORT_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_start_provisioning(env.service));
    bool running = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(env.service, &running));
    TEST_ASSERT_FALSE(running);
    TEST_ASSERT_NULL(esp_netif_get_handle_from_ifkey(HTTP_UT_AP_NETIF_IFKEY));
    wifi_mode_t mode = WIFI_MODE_MAX;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_mode(&mode));
    TEST_ASSERT_EQUAL(WIFI_MODE_STA, mode);

    close_http_env(&env);
}

TEST_CASE("http provisioning - empty SoftAP password: AP is open", "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-open-ap-ut", "");
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));

    wifi_config_t ap_cfg = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_get_config(WIFI_IF_AP, &ap_cfg));
    TEST_ASSERT_EQUAL(WIFI_AUTH_OPEN, ap_cfg.ap.authmode);
    TEST_ASSERT_EQUAL_UINT8(0, ap_cfg.ap.password[0]);
    TEST_ASSERT_EQUAL_UINT8(strlen(HTTP_UT_SOFTAP_SSID), ap_cfg.ap.ssid_len);
    TEST_ASSERT_EQUAL_MEMORY(HTTP_UT_SOFTAP_SSID, ap_cfg.ap.ssid, strlen(HTTP_UT_SOFTAP_SSID));
    TEST_ASSERT_EQUAL_UINT8(HTTP_UT_SOFTAP_CHANNEL, ap_cfg.ap.channel);
    TEST_ASSERT_NOT_NULL(esp_netif_get_handle_from_ifkey(HTTP_UT_AP_NETIF_IFKEY));

    close_http_env(&env);
}

TEST_CASE("http provisioning - second HTTP agent while the SoftAP is up: start fails with ESP_ERR_INVALID_STATE",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_env_t env;
    open_http_env(&env, "wifi-service-http-second-ut", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));

    esp_wifi_service_prov_t second_prov = create_http_agent(env.manager, "http-ut-second", HTTP_UT_SOFTAP_PASSWORD);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_wifi_service_prov_start(second_prov));
    bool running = false;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(env.service, &running));
    TEST_ASSERT_TRUE(running);
    TEST_ASSERT_NOT_NULL(esp_netif_get_handle_from_ifkey(HTTP_UT_AP_NETIF_IFKEY));
    esp_wifi_service_prov_http_destroy(second_prov);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(env.service));
    TEST_ASSERT_NULL(esp_netif_get_handle_from_ifkey(HTTP_UT_AP_NETIF_IFKEY));
    close_http_env(&env);
}

TEST_CASE("http provisioning - scheduler override: httpd, SoftAP DNS and stop task use the supplied settings",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_sched_ctx_t sched = {0};
    http_ut_env_t env;
    open_http_env_with_routes(&env, "wifi-service-http-sched-override-ut", HTTP_UT_SOFTAP_PASSWORD,
                              http_ut_register_sched_probe, &sched);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_scheduler_set_cb(http_ut_sched_override_cb, &sched));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    wait_ap_netif_up(&env);

    check_http_thread_priorities(&env, &sched, HTTP_UT_HTTPD_PRIO_OVERRIDE, HTTP_UT_DNS_PRIO_OVERRIDE,
                                 HTTP_UT_STOP_PRIO_OVERRIDE);
    TEST_ASSERT_EQUAL(HTTP_UT_HTTPD_CORE_OVERRIDE, sched.httpd_core);
    close_http_env(&env);
}

TEST_CASE("http provisioning - scheduler without entry: thread settings keep their defaults",
          "[wifi_service][prov][http][timeout=60]")
{
    http_ut_sched_ctx_t sched = {0};
    http_ut_env_t env;
    open_http_env_with_routes(&env, "wifi-service-http-sched-default-ut", HTTP_UT_SOFTAP_PASSWORD,
                              http_ut_register_sched_probe, &sched);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_scheduler_set_cb(http_ut_sched_no_entry_cb, &sched));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(env.service));
    wait_ap_netif_up(&env);

    check_http_thread_priorities(&env, &sched, HTTP_UT_HTTPD_PRIO_DEFAULT, HTTP_UT_DNS_PRIO_DEFAULT,
                                 HTTP_UT_STOP_PRIO_DEFAULT);
    close_http_env(&env);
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
#include "esp_idf_version.h"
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

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE
#include <stdlib.h>

#include "esp_heap_caps.h"

#include "network_provisioning/scheme_ble.h"
#if CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_gatt.h"
#include "host/ble_uuid.h"
#endif  /* CONFIG_BT_NIMBLE_ENABLED */

#define BLE_UT_GATT_POLL_COUNT  30
#define BLE_UT_GATT_POLL_MS     100
#define BLE_UT_HEAP_CYCLES      4
#define BLE_UT_HEAP_SAMPLES     5
#define BLE_UT_HEAP_SAMPLE_MS   20

static const uint8_t s_ble_custom_uuid[ESP_WIFI_SERVICE_PROV_NETWORK_BLE_UUID_LEN] = {
    0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
    0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
};
static const uint8_t s_ble_mfg_data[]       = {0xe5, 0x02, 'N', 'o', 'v', 'a', 0x00, 0x01, 0x01, 0x01, 0x01, 0x00};
/* The scheme keeps the last data set for the whole run, so each of these is set by one case only */
static const uint8_t s_ble_mfg_data_kept[]  = {0xe5, 0x02, 'K', 'e', 'p', 't', 0x00};
static const uint8_t s_ble_mfg_data_first[] = {0xe5, 0x02, 'F', 'i', 'r', 's', 't', 0x00};
static const uint8_t s_ble_mfg_data_retry[] = {0xe5, 0x02, 'R', 'e', 't', 'r', 'y', 0x00};

static volatile bool s_fail_mfg_malloc;
static volatile bool s_fail_set_service_uuid;
static volatile bool s_fail_set_mfg_data;
static TaskHandle_t s_fail_mfg_malloc_task;
static volatile unsigned s_set_mfg_data_calls;

void *__real_malloc(size_t size);
esp_err_t __real_network_prov_scheme_ble_set_service_uuid(uint8_t *uuid128);
esp_err_t __real_network_prov_scheme_ble_set_mfg_data(uint8_t *mfg_data, ssize_t mfg_data_len);

void *__wrap_malloc(size_t size)
{
    if (s_fail_mfg_malloc && size == sizeof(s_ble_mfg_data)
        && xTaskGetCurrentTaskHandle() == s_fail_mfg_malloc_task) {
        s_fail_mfg_malloc = false;
        return NULL;
    }
    return __real_malloc(size);
}

esp_err_t __wrap_network_prov_scheme_ble_set_service_uuid(uint8_t *uuid128)
{
    if (s_fail_set_service_uuid) {
        s_fail_set_service_uuid = false;
        return ESP_ERR_INVALID_ARG;
    }
    return __real_network_prov_scheme_ble_set_service_uuid(uuid128);
}

esp_err_t __wrap_network_prov_scheme_ble_set_mfg_data(uint8_t *mfg_data, ssize_t mfg_data_len)
{
    s_set_mfg_data_calls++;
    if (s_fail_set_mfg_data) {
        s_fail_set_mfg_data = false;
        return ESP_ERR_NO_MEM;
    }
    return __real_network_prov_scheme_ble_set_mfg_data(mfg_data, mfg_data_len);
}

/* Peak of a few samples: other tasks hold short-lived allocations that a single snapshot may catch */
static size_t network_free_heap(void)
{
    size_t peak = 0;
    for (int i = 0; i < BLE_UT_HEAP_SAMPLES; ++i) {
        size_t free_heap = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        if (free_heap > peak) {
            peak = free_heap;
        }
        vTaskDelay(pdMS_TO_TICKS(BLE_UT_HEAP_SAMPLE_MS));
    }
    return peak;
}

/* A leak lowers the free heap every cycle; a background task may allocate once inside the window */
static void assert_network_heap_not_dropping(const size_t *after)
{
    int drops = 0;
    for (int k = 1; k < BLE_UT_HEAP_CYCLES; ++k) {
        if (after[k] < after[k - 1]) {
            drops++;
        }
    }
    TEST_ASSERT_LESS_OR_EQUAL(1, drops);
}

static esp_wifi_service_prov_t create_network_ble_agent(esp_wifi_service_profile_mgr_t manager,
                                                        const uint8_t *service_uuid,
                                                        const uint8_t *mfg_data,
                                                        size_t mfg_data_len)
{
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .ble = {.service_uuid = service_uuid, .mfg_data = mfg_data, .mfg_data_len = mfg_data_len},
        .profile_manager = manager,
    };
    esp_wifi_service_prov_t prov = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NOT_NULL(prov);
    return prov;
}

static esp_wifi_service_t *create_network_service(const char *name,
                                                  esp_wifi_service_profile_mgr_t manager,
                                                  esp_wifi_service_prov_t prov)
{
    esp_wifi_service_prov_t prov_list[] = {prov};
    esp_wifi_service_t *service = NULL;
    const esp_wifi_service_config_t service_cfg = {
        .name = name,
        .profile_manager = manager,
        .prov_list = prov_list,
        .prov_num = 1,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_create(&service_cfg, &service));
    TEST_ASSERT_NOT_NULL(service);
    return service;
}

static void assert_network_provisioning_running(esp_wifi_service_t *service, bool expected)
{
    bool running = !expected;
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_is_provisioning_running(service, &running));
    TEST_ASSERT_EQUAL(expected, running);
}

static void assert_network_ble_agent_balanced(esp_wifi_service_profile_mgr_t manager,
                                              const uint8_t *service_uuid,
                                              const uint8_t *mfg_data,
                                              size_t mfg_data_len)
{
    size_t after[BLE_UT_HEAP_CYCLES] = {0};
    for (int k = 0; k < BLE_UT_HEAP_CYCLES; ++k) {
        size_t heap_before = network_free_heap();
        esp_wifi_service_prov_t prov = create_network_ble_agent(manager, service_uuid, mfg_data, mfg_data_len);
        TEST_ASSERT_LESS_THAN(heap_before, network_free_heap());
        TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
        after[k] = network_free_heap();
    }
    assert_network_heap_not_dropping(after);
}

static void arm_mfg_malloc_failure(void)
{
    s_fail_mfg_malloc_task = xTaskGetCurrentTaskHandle();
    s_fail_mfg_malloc = true;
}

TEST_CASE("network provisioning - invalid BLE mfg_data: ESP_ERR_INVALID_ARG is returned",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    static const uint8_t mfg[] = {0xe5, 0x02};
    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t zero_len_cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .ble = {.mfg_data = mfg, .mfg_data_len = 0},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(&zero_len_cfg, &prov));
    TEST_ASSERT_NULL(prov);

    const esp_wifi_service_prov_network_config_t null_data_cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .ble = {.mfg_data = NULL, .mfg_data_len = 4},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_wifi_service_prov_network_create(&null_data_cfg, &prov));
    TEST_ASSERT_NULL(prov);

    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - BLE options in every combination: create and destroy leave the heap unchanged",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    assert_network_ble_agent_balanced(manager, s_ble_custom_uuid, s_ble_mfg_data, sizeof(s_ble_mfg_data));
    assert_network_ble_agent_balanced(manager, s_ble_custom_uuid, NULL, 0);
    assert_network_ble_agent_balanced(manager, NULL, s_ble_mfg_data, sizeof(s_ble_mfg_data));
    assert_network_ble_agent_balanced(manager, NULL, NULL, 0);

    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

#if CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP
TEST_CASE("network provisioning - SoftAP scheme with mfg_data and a zero length: create and destroy succeed",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .ble = {.mfg_data = s_ble_mfg_data, .mfg_data_len = 0},
        .profile_manager = manager,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_create(&cfg, &prov));
    TEST_ASSERT_NOT_NULL(prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_SOFTAP */

TEST_CASE("network provisioning - BLE mfg_data allocation fails: ESP_ERR_NO_MEM is returned and the heap is unchanged",
          "[wifi_service][prov][network][timeout=30]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    size_t after[BLE_UT_HEAP_CYCLES] = {0};
    esp_wifi_service_prov_t prov = NULL;
    const esp_wifi_service_prov_network_config_t cfg = {
        .scheme = ESP_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE,
        .security = ESP_WIFI_SERVICE_PROV_NETWORK_SEC_2,
        .sec2 = {.sec2_username = "wifiprov", .sec2_password = "abcd1234"},
        .ble = {.service_uuid = s_ble_custom_uuid, .mfg_data = s_ble_mfg_data, .mfg_data_len = sizeof(s_ble_mfg_data)},
        .profile_manager = manager,
    };
    for (int k = 0; k < BLE_UT_HEAP_CYCLES; ++k) {
        arm_mfg_malloc_failure();
        esp_err_t err = esp_wifi_service_prov_network_create(&cfg, &prov);
        bool injected = !s_fail_mfg_malloc;
        s_fail_mfg_malloc = false;
        TEST_ASSERT_TRUE(injected);
        TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, err);
        TEST_ASSERT_NULL(prov);
        after[k] = network_free_heap();
    }
    assert_network_heap_not_dropping(after);

    prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data, sizeof(s_ble_mfg_data));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

#if CONFIG_BT_NIMBLE_ENABLED
/* The network_provisioning default GATT service UUID in little-endian byte order */
static const uint8_t s_ble_default_uuid[ESP_WIFI_SERVICE_PROV_NETWORK_BLE_UUID_LEN] = {
    0x07, 0xed, 0x9b, 0x2d, 0x0f, 0x06, 0x7c, 0x87,
    0x9b, 0x43, 0x43, 0x6b, 0x4d, 0x24, 0x75, 0x17,
};

static bool ble_gatt_service_registered(const uint8_t *uuid_bytes)
{
    ble_uuid128_t uuid = {.u.type = BLE_UUID_TYPE_128};
    memcpy(uuid.value, uuid_bytes, sizeof(uuid.value));
    return ble_gatts_find_svc(&uuid.u, NULL) == 0;
}

static void wait_ble_gatt_service_registered(const uint8_t *uuid_bytes)
{
    for (int i = 0; i < BLE_UT_GATT_POLL_COUNT && !ble_gatt_service_registered(uuid_bytes); ++i) {
        vTaskDelay(pdMS_TO_TICKS(BLE_UT_GATT_POLL_MS));
    }
    TEST_ASSERT_TRUE(ble_gatt_service_registered(uuid_bytes));
}

TEST_CASE("network provisioning - BLE scheme GATT service: follows the configured service_uuid",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, NULL, NULL, 0);
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-default-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    wait_ble_gatt_service_registered(s_ble_default_uuid);
    TEST_ASSERT_FALSE(ble_gatt_service_registered(s_ble_custom_uuid));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));

    prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data, sizeof(s_ble_mfg_data));
    service = create_network_service("wifi-service-network-ble-uuid-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    wait_ble_gatt_service_registered(s_ble_custom_uuid);
    TEST_ASSERT_FALSE(ble_gatt_service_registered(s_ble_default_uuid));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));

    prov = create_network_ble_agent(manager, NULL, NULL, 0);
    service = create_network_service("wifi-service-network-ble-default-again-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    wait_ble_gatt_service_registered(s_ble_default_uuid);
    TEST_ASSERT_FALSE(ble_gatt_service_registered(s_ble_custom_uuid));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));

    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_BT_NIMBLE_ENABLED */

TEST_CASE("network provisioning - BLE scheme with custom service_uuid and mfg_data: starts and stops",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data,
                                                            sizeof(s_ble_mfg_data));
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - BLE mfg_data unchanged across starts: the scheme setter runs once",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    s_set_mfg_data_calls = 0;
    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data_kept,
                                                            sizeof(s_ble_mfg_data_kept));
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-mfg-kept-ut", manager, prov);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    TEST_ASSERT_EQUAL(1, s_set_mfg_data_calls);
#else
    TEST_ASSERT_EQUAL(2, s_set_mfg_data_calls);
#endif  /* ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0) */

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - BLE mfg_data changed by a second agent: the scheme setter runs again",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    s_set_mfg_data_calls = 0;
    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data_first,
                                                            sizeof(s_ble_mfg_data_first));
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-mfg-first-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));

    prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data, sizeof(s_ble_mfg_data));
    service = create_network_service("wifi-service-network-ble-mfg-second-ut", manager, prov);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(2, s_set_mfg_data_calls);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - BLE service_uuid setter fails at start: ESP_ERR_INVALID_ARG and a retry succeeds",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data,
                                                            sizeof(s_ble_mfg_data));
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-uuid-fail-ut", manager, prov);
    s_fail_set_service_uuid = true;
    esp_err_t err = esp_wifi_service_start_provisioning(service);
    bool injected = !s_fail_set_service_uuid;
    s_fail_set_service_uuid = false;
    TEST_ASSERT_TRUE(injected);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, err);
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}

TEST_CASE("network provisioning - BLE mfg_data setter fails at start: ESP_ERR_NO_MEM and a retry succeeds",
          "[wifi_service][prov][network][timeout=60]")
{
    wifi_service_test_storage_ctx_t ram;
    esp_config_storage_t storage = NULL;
    esp_wifi_service_profile_mgr_t manager = NULL;
    create_network_env(&ram, &storage, &manager);

    esp_wifi_service_prov_t prov = create_network_ble_agent(manager, s_ble_custom_uuid, s_ble_mfg_data_retry,
                                                            sizeof(s_ble_mfg_data_retry));
    esp_wifi_service_t *service = create_network_service("wifi-service-network-ble-mfg-fail-ut", manager, prov);
    s_fail_set_mfg_data = true;
    esp_err_t err = esp_wifi_service_start_provisioning(service);
    bool injected = !s_fail_set_mfg_data;
    s_fail_set_mfg_data = false;
    TEST_ASSERT_TRUE(injected);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, err);
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_start_provisioning(service));
    assert_network_provisioning_running(service, true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_stop_provisioning(service));
    assert_network_provisioning_running(service, false);

    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_destroy(service));
    TEST_ASSERT_EQUAL(ESP_OK, esp_wifi_service_prov_network_destroy(prov));
    esp_wifi_service_profile_mgr_deinit(manager);
    esp_config_storage_deinit(storage);
}
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_SCHEME_BLE */
#endif  /* CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE */

void wifi_service_test_release_direct(void);

void tearDown(void)
{
    wifi_service_test_release_direct();
#if CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE
    esp_service_scheduler_set_cb(NULL, NULL);
#endif  /* CONFIG_WIFI_SERVICE_PROV_HTTP_ENABLE */
}
