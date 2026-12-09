/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_ARG    a NULL service, tool or result, an empty result buffer, arguments that are not
 *                          a JSON object, and every argument that is missing, of the wrong type or out of
 *                          range
 *   ESP_ERR_INVALID_STATE  a tool call while the service is stopped
 *   ESP_ERR_NOT_SUPPORTED  a tool that is not built in or does not exist
 *   ESP_ERR_NO_MEM         a result that does not fit into the buffer
 *   ESP_OK                 every other case of the group
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "cJSON.h"
#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_mcp.h"
#include "esp_bt_service_ops.h"
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
#include "esp_service_manager.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE

#define UT_TAG                    "[esp_bt_service] [mcp]"
#define ADDR_A                    "AA:BB:CC:DD:EE:FF"
#define RESULT_SIZE               4096
#define SCHEMA_CONCURRENT_TASKS   4
#define SCHEMA_CONCURRENT_CYCLES  4
#define SCHEMA_TASK_STACK         (configMINIMAL_STACK_SIZE * 4)
#define SCHEMA_SYNC_TIMEOUT_MS    4000

/**
 * @brief  Two-semaphore barrier shared by concurrent schema-get tasks
 */
typedef struct {
    SemaphoreHandle_t   arrive;   /*!< Each task signals arrival before calling schema_get */
    SemaphoreHandle_t   go;       /*!< Coordinator releases all tasks at once */
    SemaphoreHandle_t   done;     /*!< Each task signals completion before self-deleting */
    esp_bt_service_t   *service;  /*!< Fresh service under test */
} mcp_schema_barrier_t;

/**
 * @brief  Per-task outcome from a concurrent esp_bt_service_mcp_schema_get() call
 */
typedef struct {
    mcp_schema_barrier_t  *barrier;  /*!< Shared synchronization barrier and service handle */
    esp_err_t              ret;      /*!< Return code from esp_bt_service_mcp_schema_get */
    const char            *schema;   /*!< Schema pointer returned to this task */
} mcp_schema_task_ctx_t;

static void mcp_schema_concurrent_task(void *arg)
{
    mcp_schema_task_ctx_t *ctx = (mcp_schema_task_ctx_t *)arg;
    mcp_schema_barrier_t *barrier = ctx->barrier;

    xSemaphoreGive(barrier->arrive);
    if (xSemaphoreTake(barrier->go, pdMS_TO_TICKS(SCHEMA_SYNC_TIMEOUT_MS)) == pdTRUE) {
        ctx->ret = esp_bt_service_mcp_schema_get(barrier->service, &ctx->schema);
    } else {
        ctx->ret = ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(barrier->done);
    vTaskDelete(NULL);
}

/* ── Group 10: MCP tools ──────────────────────────────────── */

static const uint8_t s_addr_a[6]   = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
static const uint8_t s_on_air_a[6] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA};

static esp_err_t invoke(const char *name, const char *args, char *result, size_t size)
{
    esp_service_tool_t tool = {
        .name = (char *)name,
    };

    return esp_bt_service_tool_invoke(ESP_SERVICE_BASE(ut_service()), &tool, args, result, size);
}

/* Invokes a tool and parses the JSON object it wrote; the test fails when the call does not succeed. */
static cJSON *invoke_json(const char *name, const char *args)
{
    static char result[RESULT_SIZE];

    TEST_ESP_OK(invoke(name, args, result, sizeof(result)));
    cJSON *json = cJSON_Parse(result);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_TRUE(cJSON_IsObject(json));
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "ok")));
    return json;
}

static void assert_outcome_error(const char *result, const char *operation, esp_err_t error)
{
    cJSON *json = cJSON_Parse(result);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_TRUE(cJSON_IsObject(json));
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(json, "operation");
    TEST_ASSERT_TRUE(cJSON_IsString(op));
    TEST_ASSERT_EQUAL_STRING(operation, op->valuestring);
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(json, "ok");
    TEST_ASSERT_TRUE(cJSON_IsBool(ok));
    TEST_ASSERT_TRUE(cJSON_IsFalse(ok));
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(json, "error");
    TEST_ASSERT_TRUE(cJSON_IsNumber(err));
    TEST_ASSERT_EQUAL(error, err->valueint);
    const cJSON *err_name = cJSON_GetObjectItemCaseSensitive(json, "error_name");
    TEST_ASSERT_TRUE(cJSON_IsString(err_name));
    TEST_ASSERT_EQUAL_STRING(esp_err_to_name(error), err_name->valuestring);
    cJSON_Delete(json);
}

static void assert_event_bool(const cJSON *event, const char *event_name, const char *field_name, bool expected)
{
    TEST_ASSERT_NOT_NULL(event);
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(event, "event");
    TEST_ASSERT_TRUE(cJSON_IsString(name));
    TEST_ASSERT_EQUAL_STRING(event_name, name->valuestring);
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(event, field_name);
    TEST_ASSERT_NOT_NULL(field);
    TEST_ASSERT_TRUE(cJSON_IsBool(field));
    if (expected) {
        TEST_ASSERT_TRUE(cJSON_IsTrue(field));
    } else {
        TEST_ASSERT_TRUE(cJSON_IsFalse(field));
    }
}

static bool has_tool(const cJSON *tools, const char *name)
{
    const cJSON *tool = NULL;

    cJSON_ArrayForEach(tool, tools)
    {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(tool, "name");
        if (cJSON_IsString(item) && strcmp(item->valuestring, name) == 0) {
            const cJSON *schema = cJSON_GetObjectItemCaseSensitive(tool, "inputSchema");
            return cJSON_IsString(cJSON_GetObjectItemCaseSensitive(tool, "description")) &&
                   cJSON_IsObject(schema) &&
                   cJSON_IsString(cJSON_GetObjectItemCaseSensitive(schema, "type"));
        }
    }
    return false;
}

static bool is_valid_utf8(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;

    if (p == NULL) {
        return false;
    }
    while (*p != '\0') {
        unsigned char c0 = p[0];
        if (c0 < 0x80) {
            p += 1;
        } else if (c0 >= 0xC2 && c0 <= 0xDF) {
            if (p[1] < 0x80 || p[1] > 0xBF) {
                return false;
            }
            p += 2;
        } else if (c0 >= 0xE0 && c0 <= 0xEF) {
            if (c0 == 0xE0) {
                if (p[1] < 0xA0 || p[1] > 0xBF) {
                    return false;
                }
            } else if (c0 == 0xED) {
                if (p[1] < 0x80 || p[1] > 0x9F) {
                    return false;
                }
            } else if (p[1] < 0x80 || p[1] > 0xBF) {
                return false;
            }
            if (p[2] < 0x80 || p[2] > 0xBF) {
                return false;
            }
            p += 3;
        } else if (c0 >= 0xF0 && c0 <= 0xF4) {
            if (c0 == 0xF0) {
                if (p[1] < 0x90 || p[1] > 0xBF) {
                    return false;
                }
            } else if (c0 == 0xF4) {
                if (p[1] < 0x80 || p[1] > 0x8F) {
                    return false;
                }
            } else if (p[1] < 0x80 || p[1] > 0xBF) {
                return false;
            }
            if (p[2] < 0x80 || p[2] > 0xBF || p[3] < 0x80 || p[3] > 0xBF) {
                return false;
            }
            p += 4;
        } else {
            return false;
        }
    }
    return true;
}

static cJSON *invoke_utf8_json(const char *name, const char *args)
{
    static char result[RESULT_SIZE];

    TEST_ESP_OK(invoke(name, args, result, sizeof(result)));
    TEST_ASSERT_TRUE(is_valid_utf8(result));
    cJSON *json = cJSON_Parse(result);
    TEST_ASSERT_NOT_NULL(json);
    TEST_ASSERT_TRUE(cJSON_IsObject(json));
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "ok")));
    return json;
}

static const cJSON *find_device_by_addr(const cJSON *devices, const char *addr)
{
    const cJSON *dev = NULL;

    cJSON_ArrayForEach(dev, devices)
    {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(dev, "addr");
        if (cJSON_IsString(item) && strcmp(item->valuestring, addr) == 0) {
            return dev;
        }
    }
    return NULL;
}

static void start_classic(void)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, 0, true, true);
    ut_start();
}

TEST_CASE("mcp schema - lists every tool of this build once, with a description and a schema", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);

    const char *schema = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_mcp_schema_get(NULL, &schema));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_mcp_schema_get(ut_service(), NULL));
    TEST_ESP_OK(esp_bt_service_mcp_schema_get(ut_service(), &schema));
    TEST_ASSERT_NOT_NULL(schema);
    /* The descriptions are built once per service. */
    const char *again = NULL;
    TEST_ESP_OK(esp_bt_service_mcp_schema_get(ut_service(), &again));
    TEST_ASSERT_EQUAL_PTR(schema, again);

    cJSON *tools = cJSON_Parse(schema);
    TEST_ASSERT_NOT_NULL(tools);
    TEST_ASSERT_TRUE(cJSON_IsArray(tools));
    static const char *const always[] = {
        "esp_bt_service_get_status",
        "esp_bt_service_start",
        "esp_bt_service_stop",
        "esp_bt_service_get_devices",
        "esp_bt_service_start_discovery",
        "esp_bt_service_stop_discovery",
        "esp_bt_service_set_visibility",
        "esp_bt_service_get_events",
        "esp_bt_service_audio_connect",
        "esp_bt_service_audio_disconnect",
        "esp_bt_service_audio_playback",
        "esp_bt_service_audio_request_metadata",
        "esp_bt_service_audio_set_volume",
        "esp_bt_service_audio_step_volume",
        "esp_bt_service_audio_answer_call",
        "esp_bt_service_audio_reject_call",
    };
    int expected = 0;
    for (size_t i = 0; i < sizeof(always) / sizeof(always[0]); i++) {
        TEST_ASSERT_TRUE(has_tool(tools, always[i]));
        expected++;
    }
    bool dial = has_tool(tools, "esp_bt_service_audio_dial");
    bool pan = has_tool(tools, "esp_bt_service_pan_get_status");
#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
    TEST_ASSERT_TRUE(dial);
    expected++;
#else
    TEST_ASSERT_FALSE(dial);
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    TEST_ASSERT_TRUE(pan);
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_pan_connect"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_pan_disconnect"));
    expected += 3;
#else
    TEST_ASSERT_FALSE(pan);
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_unicast_start"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_unicast_stop"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_broadcast_source_start"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_broadcast_source_stop"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_broadcast_sync"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_le_broadcast_sync_stop"));
    TEST_ASSERT_TRUE(has_tool(tools, "esp_bt_service_audio_mic_mute"));
    expected += 7;
#else
    TEST_ASSERT_FALSE(has_tool(tools, "esp_bt_service_audio_le_unicast_start"));
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */
    TEST_ASSERT_EQUAL(expected, cJSON_GetArraySize(tools));
    TEST_ASSERT_FALSE(has_tool(tools, "esp_bt_service_fetch_phonebook"));

    const cJSON *tool = NULL;
    const cJSON *vol_tool = NULL;
    cJSON_ArrayForEach(tool, tools)
    {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(tool, "name");
        if (cJSON_IsString(name) && strcmp(name->valuestring, "esp_bt_service_audio_set_volume") == 0) {
            vol_tool = tool;
            break;
        }
    }
    TEST_ASSERT_NOT_NULL(vol_tool);
    const cJSON *vol_schema = cJSON_GetObjectItemCaseSensitive(vol_tool, "inputSchema");
    const cJSON *vol_props = cJSON_GetObjectItemCaseSensitive(vol_schema, "properties");
    const cJSON *vol_prop = cJSON_GetObjectItemCaseSensitive(vol_props, "volume");
    const cJSON *vol_min = cJSON_GetObjectItemCaseSensitive(vol_prop, "minimum");
    const cJSON *vol_max = cJSON_GetObjectItemCaseSensitive(vol_prop, "maximum");
    TEST_ASSERT_TRUE(cJSON_IsNumber(vol_min));
    TEST_ASSERT_TRUE(cJSON_IsNumber(vol_max));
    TEST_ASSERT_EQUAL(0, vol_min->valueint);
    TEST_ASSERT_EQUAL(100, vol_max->valueint);

    cJSON_Delete(tools);

    ut_destroy();
}

TEST_CASE("mcp schema - concurrent get on fresh service: all tasks get identical valid schema", UT_TAG)
{
    mcp_schema_barrier_t barrier = {0};

    barrier.arrive = xSemaphoreCreateCounting(SCHEMA_CONCURRENT_TASKS, 0);
    barrier.go = xSemaphoreCreateCounting(SCHEMA_CONCURRENT_TASKS, 0);
    barrier.done = xSemaphoreCreateCounting(SCHEMA_CONCURRENT_TASKS, 0);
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

    for (int cycle = 0; cycle < SCHEMA_CONCURRENT_CYCLES; cycle++) {
        mcp_schema_task_ctx_t ctx[SCHEMA_CONCURRENT_TASKS] = {0};
        int created = 0;

        ut_create(ESP_BT_SERVICE_HOST_OWNED);
        barrier.service = ut_service();

        for (int i = 0; i < SCHEMA_CONCURRENT_TASKS; i++) {
            ctx[i].barrier = &barrier;
            ctx[i].ret = ESP_FAIL;
            if (xTaskCreate(mcp_schema_concurrent_task, "ut_mcp_schema", SCHEMA_TASK_STACK,
                            &ctx[i], tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
                break;
            }
            created++;
        }

        bool arrived = true;
        for (int i = 0; i < created; i++) {
            if (xSemaphoreTake(barrier.arrive, pdMS_TO_TICKS(SCHEMA_SYNC_TIMEOUT_MS)) != pdTRUE) {
                arrived = false;
                break;
            }
        }
        for (int i = 0; i < created; i++) {
            xSemaphoreGive(barrier.go);
        }
        bool finished = true;
        for (int i = 0; i < created; i++) {
            if (xSemaphoreTake(barrier.done, pdMS_TO_TICKS(SCHEMA_SYNC_TIMEOUT_MS)) != pdTRUE) {
                finished = false;
                break;
            }
        }

        if (created != SCHEMA_CONCURRENT_TASKS || !arrived || !finished) {
            ut_destroy();
            vSemaphoreDelete(barrier.arrive);
            vSemaphoreDelete(barrier.go);
            vSemaphoreDelete(barrier.done);
            TEST_FAIL_MESSAGE("Concurrent schema tasks failed to synchronize");
        }

        for (int i = 0; i < SCHEMA_CONCURRENT_TASKS; i++) {
            TEST_ASSERT_EQUAL(ESP_OK, ctx[i].ret);
            TEST_ASSERT_NOT_NULL(ctx[i].schema);
            TEST_ASSERT_EQUAL_PTR(ctx[0].schema, ctx[i].schema);
        }

        cJSON *tools = cJSON_Parse(ctx[0].schema);
        TEST_ASSERT_NOT_NULL(tools);
        TEST_ASSERT_TRUE(cJSON_IsArray(tools));
        TEST_ASSERT_GREATER_OR_EQUAL(16, cJSON_GetArraySize(tools));
        cJSON_Delete(tools);

        ut_destroy();
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    vSemaphoreDelete(barrier.arrive);
    vSemaphoreDelete(barrier.go);
    vSemaphoreDelete(barrier.done);
}

TEST_CASE("mcp registration - the manager accepts the descriptions and lists the tools", UT_TAG)
{
    start_classic();

    const char *schema = NULL;
    TEST_ESP_OK(esp_bt_service_mcp_schema_get(ut_service(), &schema));
    esp_service_manager_config_t cfg = ESP_SERVICE_MANAGER_CONFIG_DEFAULT();
    esp_service_manager_t *mgr = NULL;
    TEST_ESP_OK(esp_service_manager_create(&cfg, &mgr));
    esp_service_registration_t reg = {
        .service = ESP_SERVICE_BASE(ut_service()),
        .category = "bluetooth",
        .flags = ESP_SERVICE_REG_FLAG_SKIP_BATCH_START | ESP_SERVICE_REG_FLAG_SKIP_BATCH_STOP,
        .tool_desc = schema,
        .tool_invoke = esp_bt_service_tool_invoke,
    };
    TEST_ESP_OK(esp_service_manager_register(mgr, &reg));

    esp_service_tool_t *tools = NULL;
    uint16_t count = 0;
    TEST_ESP_OK(esp_service_manager_clone_tools(mgr, &tools, &count));
    TEST_ASSERT_GREATER_OR_EQUAL(16, count);
    esp_service_manager_free_cloned_tools(tools, count);

    char result[256] = {0};
    TEST_ESP_OK(esp_service_manager_invoke_tool(mgr, "esp_bt_service_get_status", "{}", result, sizeof(result)));
    TEST_ASSERT_NOT_NULL(strstr(result, "\"ok\":true"));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_service_manager_invoke_tool(mgr, "esp_bt_service_nope", "{}", result,
                                                                         sizeof(result)));

    TEST_ESP_OK(esp_service_manager_unregister(mgr, ESP_SERVICE_BASE(ut_service())));
    TEST_ESP_OK(esp_service_manager_destroy(mgr));
    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp invoke - rejects what is not a call of this service", UT_TAG)
{
    start_classic();
    esp_service_tool_t tool = {.name = "esp_bt_service_get_status"};
    char result[160] = {0};

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_tool_invoke(NULL, &tool, "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_tool_invoke(ESP_SERVICE_BASE(ut_service()), NULL, "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_tool_invoke(ESP_SERVICE_BASE(ut_service()), &tool, "{}", NULL, 4));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_tool_invoke(ESP_SERVICE_BASE(ut_service()), &tool, "{}", result, 0));
    esp_service_tool_t nameless = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_tool_invoke(ESP_SERVICE_BASE(ut_service()), &nameless, "{}", result, sizeof(result)));

    memset(result, 'X', sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, invoke("esp_bt_service_fetch_phonebook", "{}", result, sizeof(result)));
    assert_outcome_error(result, "esp_bt_service_fetch_phonebook", ESP_ERR_NOT_SUPPORTED);

    memset(result, 'X', sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, invoke("esp_bt_service_nope", "{}", result, sizeof(result)));
    assert_outcome_error(result, "esp_bt_service_nope", ESP_ERR_NOT_SUPPORTED);

#if !CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
    memset(result, 'X', sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, invoke("esp_bt_service_audio_dial", "{}", result, sizeof(result)));
    assert_outcome_error(result, "esp_bt_service_audio_dial", ESP_ERR_NOT_SUPPORTED);
#endif  /* !CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */

    memset(result, 'X', sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_get_status", "not json", result, sizeof(result)));
    assert_outcome_error(result, "esp_bt_service_get_status", ESP_ERR_INVALID_ARG);

    memset(result, 'X', sizeof(result) - 1);
    result[sizeof(result) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_get_status", "[1,2]", result, sizeof(result)));
    assert_outcome_error(result, "esp_bt_service_get_status", ESP_ERR_INVALID_ARG);

    char tiny[8];
    memset(tiny, 'X', sizeof(tiny) - 1);
    tiny[sizeof(tiny) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, invoke("esp_bt_service_nope", "{}", tiny, sizeof(tiny)));
    TEST_ASSERT_EQUAL('\0', tiny[0]);

    memset(tiny, 'X', sizeof(tiny) - 1);
    tiny[sizeof(tiny) - 1] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_get_status", "not json", tiny, sizeof(tiny)));
    TEST_ASSERT_EQUAL('\0', tiny[0]);

    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE);

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp get_status - reports the state of a stopped and of a running service", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, false);

    cJSON *json = invoke_json("esp_bt_service_get_status", NULL);
    TEST_ASSERT_EQUAL_STRING("INITIALIZED", cJSON_GetObjectItemCaseSensitive(json, "state")->valuestring);
    TEST_ASSERT_EQUAL_STRING("owned", cJSON_GetObjectItemCaseSensitive(json, "host_mode")->valuestring);
    TEST_ASSERT_EQUAL_STRING("stopped", cJSON_GetObjectItemCaseSensitive(json, "host_state")->valuestring);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "modules")));
    cJSON_Delete(json);

    ut_start();
    json = invoke_json("esp_bt_service_get_status", "{}");
    TEST_ASSERT_EQUAL_STRING("RUNNING", cJSON_GetObjectItemCaseSensitive(json, "state")->valuestring);
    TEST_ASSERT_EQUAL_STRING("running", cJSON_GetObjectItemCaseSensitive(json, "host_state")->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "connectable")));
    TEST_ASSERT_FALSE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "discoverable")));
    cJSON *modules = cJSON_GetObjectItemCaseSensitive(json, "modules");
    /* Only the audio module has a role in this setup. */
    TEST_ASSERT_EQUAL(1, cJSON_GetArraySize(modules));
    TEST_ASSERT_EQUAL_STRING("audio", cJSON_GetArrayItem(modules, 0)->valuestring);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "discovering")));
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp start and stop - drive the service and report the outcome", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);

    cJSON *json = invoke_json("esp_bt_service_start", NULL);
    TEST_ASSERT_EQUAL_STRING("esp_bt_service_start", cJSON_GetObjectItemCaseSensitive(json, "operation")->valuestring);
    ut_expect_state(ESP_SERVICE_STATE_RUNNING, ESP_BT_HUB_STATE_RUNNING, ESP_BT_SERVICE_MODULE_AUDIO);
    cJSON_Delete(json);

    json = invoke_json("esp_bt_service_stop", NULL);
    TEST_ASSERT_EQUAL_STRING("esp_bt_service_stop", cJSON_GetObjectItemCaseSensitive(json, "operation")->valuestring);
    cJSON_Delete(json);
    ut_expect_state(ESP_SERVICE_STATE_INITIALIZED, ESP_BT_HUB_STATE_STOPPED, 0);

    /* A call the service refuses returns that error and names it. */
    char result[256] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, invoke("esp_bt_service_start_discovery", "{}", result, sizeof(result)));
    TEST_ASSERT_NOT_NULL(strstr(result, "\"ok\":false"));
    TEST_ASSERT_NOT_NULL(strstr(result, "ESP_ERR_INVALID_STATE"));

    ut_destroy();
}

TEST_CASE("mcp start_discovery - the arguments select the technology and the time", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    cJSON *json = invoke_json("esp_bt_service_start_discovery", "{\"tech\":\"le\",\"timeout_ms\":300}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(300, fake->scan_duration_ms);
    TEST_ASSERT_FALSE(fake->inquiry_active);
    json = invoke_json("esp_bt_service_get_status", NULL);
    cJSON *discovering = cJSON_GetObjectItemCaseSensitive(json, "discovering");
    TEST_ASSERT_EQUAL(1, cJSON_GetArraySize(discovering));
    TEST_ASSERT_EQUAL_STRING("le", cJSON_GetArrayItem(discovering, 0)->valuestring);
    cJSON_Delete(json);

    json = invoke_json("esp_bt_service_stop_discovery", "{\"tech\":\"le\"}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(0, fake->leases);

    /* Without arguments both technologies run for the default time. */
    json = invoke_json("esp_bt_service_start_discovery", NULL);
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(10000, fake->scan_duration_ms);
    TEST_ASSERT_EQUAL(8, fake->inquiry_len);
    json = invoke_json("esp_bt_service_stop_discovery", NULL);
    cJSON_Delete(json);

    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_start_discovery", "{\"tech\":\"wifi\"}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_start_discovery", "{\"tech\":1}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_start_discovery", "{\"timeout_ms\":61441}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_start_discovery", "{\"timeout_ms\":-1}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_start_discovery", "{\"timeout_ms\":1.5}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_start_discovery", "{\"timeout_ms\":\"100\"}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_stop_discovery", "{\"tech\":\"wifi\"}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, invoke("esp_bt_service_stop_discovery", NULL, result, sizeof(result)));

    ut_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, invoke("esp_bt_service_start_discovery", NULL, result, sizeof(result)));
    ut_destroy();
}

TEST_CASE("mcp set_visibility - a value that is left out keeps its current state", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    cJSON *json = invoke_json("esp_bt_service_set_visibility", "{\"discoverable\":false}");
    cJSON_Delete(json);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_TRUE(fake->connectable);

    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_set_visibility", "{\"connectable\":\"yes\"}", result,
                                                  sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_set_visibility", "{\"discoverable\":1}", result,
                                                  sizeof(result)));

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp get_devices - lists the device table and says so when the buffer is too small", UT_TAG)
{
    start_classic();

    bt_service_inquiry_result_t first = {0};
    memcpy(first.addr, s_addr_a, 6);
    strlcpy(first.name, "Phone", sizeof(first.name));
    first.rssi = -50;
    first.has_rssi = true;
    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));
    fake_bt_emit_classic_result(&first);
    vTaskDelay(pdMS_TO_TICKS(20));
    bt_service_inquiry_result_t second = {0};
    second.addr[0] = 0x11;
    fake_bt_emit_classic_result(&second);
    vTaskDelay(pdMS_TO_TICKS(50));

    cJSON *json = invoke_json("esp_bt_service_get_devices", NULL);
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    TEST_ASSERT_EQUAL(2, cJSON_GetArraySize(devices));
    cJSON *dev = cJSON_GetArrayItem(devices, 0);
    TEST_ASSERT_EQUAL_STRING("11:00:00:00:00:00", cJSON_GetObjectItemCaseSensitive(dev, "addr")->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(dev, "rssi")));
    TEST_ASSERT_EQUAL_STRING("classic", cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(dev, "tech"), 0)->valuestring);
    TEST_ASSERT_FALSE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dev, "connected")));
    dev = cJSON_GetArrayItem(devices, 1);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, cJSON_GetObjectItemCaseSensitive(dev, "addr")->valuestring);
    TEST_ASSERT_EQUAL_STRING("Phone", cJSON_GetObjectItemCaseSensitive(dev, "name")->valuestring);
    TEST_ASSERT_EQUAL(-50, cJSON_GetObjectItemCaseSensitive(dev, "rssi")->valueint);
    TEST_ASSERT_FALSE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "truncated")));
    cJSON_Delete(json);

    /* The list stops at what fits and says that it is not complete. */
    char small[200] = {0};
    TEST_ESP_OK(invoke("esp_bt_service_get_devices", "{}", small, sizeof(small)));
    json = cJSON_Parse(small);
    TEST_ASSERT_NOT_NULL(json);
    devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    TEST_ASSERT_EQUAL(1, cJSON_GetArraySize(devices));
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "truncated")));
    cJSON_Delete(json);
    char tiny[16] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, invoke("esp_bt_service_get_devices", "{}", tiny, sizeof(tiny)));

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp get_events - returns what was raised since the last call and keeps the newest", UT_TAG)
{
    start_classic();
    ut_subscribe();

    cJSON *json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));
    bt_service_inquiry_result_t found = {0};
    memcpy(found.addr, s_addr_a, 6);
    strlcpy(found.name, "Phone", sizeof(found.name));
    found.rssi = -50;
    found.has_rssi = true;
    fake_bt_emit_classic_result(&found);
    esp_bt_audio_event_classic_profile_st_t st = {
        .role = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK,
        .state = ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED,
        .addr = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
    esp_bt_audio_event_call_state_t call = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .idx = 1,
        .dir = ESP_BT_AUDIO_CALL_DIR_INCOMING,
        .state = ESP_BT_AUDIO_CALL_STATE_INCOMING,
        .uri = "tel:+8613800138000",
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CALL_STATE_CHG, &call);
    uint16_t count = 3;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_COUNT, &count);
    ut_wait_events(5);

    json = invoke_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(4, cJSON_GetArraySize(events));
    cJSON *event = cJSON_GetArrayItem(events, 0);
    TEST_ASSERT_EQUAL_STRING("DEVICE_FOUND", cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING(ADDR_A, cJSON_GetObjectItemCaseSensitive(event, "addr")->valuestring);
    TEST_ASSERT_EQUAL_STRING("Phone", cJSON_GetObjectItemCaseSensitive(event, "name")->valuestring);
    TEST_ASSERT_EQUAL(-50, cJSON_GetObjectItemCaseSensitive(event, "rssi")->valueint);
    event = cJSON_GetArrayItem(events, 1);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PROFILE_STATE", cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING("connected", cJSON_GetObjectItemCaseSensitive(event, "state")->valuestring);
    TEST_ASSERT_EQUAL_STRING("a2dp_snk", cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(event, "profiles"), 0)->valuestring);
    event = cJSON_GetArrayItem(events, 2);
    TEST_ASSERT_EQUAL_STRING("PEER_CONNECTED", cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
    event = cJSON_GetArrayItem(events, 3);
    TEST_ASSERT_EQUAL_STRING("AUDIO_CALL_STATE", cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
    /* A called number is personal data: only its last digits are reported. */
    TEST_ASSERT_EQUAL_STRING("****8000", cJSON_GetObjectItemCaseSensitive(event, "uri")->valuestring);
    TEST_ASSERT_EQUAL(0, cJSON_GetObjectItemCaseSensitive(json, "remaining")->valueint);
    cJSON_Delete(json);

    /* The journal is emptied by the call, and a full one drops its oldest events. */
    json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);
    for (int i = 0; i < 20; i++) {
        st.state = (i % 2 == 0) ? ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED
                                : ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED;
        fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
    }
    vTaskDelay(pdMS_TO_TICKS(200));
    json = invoke_json("esp_bt_service_get_events", NULL);
    events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(16, cJSON_GetArraySize(events));
    /* The last link also reported the peer, so it is the newest entry. */
    cJSON *last = cJSON_GetArrayItem(events, 15);
    TEST_ASSERT_EQUAL_STRING("PEER_CONNECTED", cJSON_GetObjectItemCaseSensitive(last, "event")->valuestring);
    cJSON *profile = cJSON_GetArrayItem(events, 14);
    TEST_ASSERT_EQUAL_STRING("connected", cJSON_GetObjectItemCaseSensitive(profile, "state")->valuestring);
    TEST_ASSERT_EQUAL(0, cJSON_GetObjectItemCaseSensitive(json, "remaining")->valueint);
    cJSON_Delete(json);

    /* A buffer that cannot hold every event leaves the rest for the next call. */
    esp_bt_audio_event_vol_absolute_t volume = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .vol = 96,
    };
    for (int i = 0; i < 4; i++) {
        fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE, &volume);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    char small[256] = {0};
    TEST_ESP_OK(invoke("esp_bt_service_get_events", "{}", small, sizeof(small)));
    json = cJSON_Parse(small);
    TEST_ASSERT_NOT_NULL(json);
    events = cJSON_GetObjectItemCaseSensitive(json, "events");
    int listed = cJSON_GetArraySize(events);
    TEST_ASSERT_GREATER_THAN(0, listed);
    TEST_ASSERT_LESS_THAN(4, listed);
    event = cJSON_GetArrayItem(events, 0);
    TEST_ASSERT_EQUAL_STRING("AUDIO_VOLUME", cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
    TEST_ASSERT_EQUAL(96, cJSON_GetObjectItemCaseSensitive(event, "volume")->valueint);
    TEST_ASSERT_EQUAL(4 - listed, cJSON_GetObjectItemCaseSensitive(json, "remaining")->valueint);
    cJSON_Delete(json);
    json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(4 - listed, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp get_events - serializes boolean event fields as JSON booleans", UT_TAG)
{
    start_classic();
    ut_subscribe();

    cJSON *json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);

    esp_bt_audio_event_vol_absolute_t vol_unmuted = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .mute = false,
        .vol = 50,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE, &vol_unmuted);

    esp_bt_audio_event_vol_absolute_t vol_muted = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .mute = true,
        .vol = 0,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE, &vol_muted);

    esp_bt_audio_event_vol_relative_t step_up = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .up_down = true,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_RELATIVE, &step_up);

    esp_bt_audio_event_vol_relative_t step_down = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .up_down = false,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_RELATIVE, &step_down);

    esp_bt_audio_event_tel_status_chg_t tel_roam_on = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .type = ESP_BT_AUDIO_TEL_STATUS_ROAMING,
        .data.roaming.active = true,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel_roam_on);

    esp_bt_audio_event_tel_status_chg_t tel_roam_off = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .type = ESP_BT_AUDIO_TEL_STATUS_ROAMING,
        .data.roaming.active = false,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel_roam_off);

    ut_wait_events(6);
    vTaskDelay(pdMS_TO_TICKS(20));

    json = invoke_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(6, cJSON_GetArraySize(events));
    assert_event_bool(cJSON_GetArrayItem(events, 0), "AUDIO_VOLUME", "mute", false);
    assert_event_bool(cJSON_GetArrayItem(events, 1), "AUDIO_VOLUME", "mute", true);
    assert_event_bool(cJSON_GetArrayItem(events, 2), "AUDIO_VOLUME_STEP", "up", true);
    assert_event_bool(cJSON_GetArrayItem(events, 3), "AUDIO_VOLUME_STEP", "up", false);
    assert_event_bool(cJSON_GetArrayItem(events, 4), "AUDIO_TEL_STATUS", "active", true);
    assert_event_bool(cJSON_GetArrayItem(events, 5), "AUDIO_TEL_STATUS", "active", false);
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}

/**
 * @brief  Expected URI masking result for a call state event
 */
typedef struct {
    const char  *input;     /*!< Raw call URI passed in the call state event */
    const char  *expected;  /*!< Masked URI reported by esp_bt_service_get_events */
} mcp_call_uri_case_t;

TEST_CASE("mcp get_events - masks call URIs across digit-count and UTF-8 edge cases", UT_TAG)
{
    static const mcp_call_uri_case_t cases[] = {
        {"", "****"},
        {"9", "****"},
        {"91", "****"},
        {"911", "****1"},
        {"tel:911", "****1"},
        {"1234", "****34"},
        {"10086", "****086"},
        {"sip:alice@example.com", "****"},
        {"\xE4\xB8\xAD\xE6\x96\x87", "****"},
    };
    const int case_count = (int)(sizeof(cases) / sizeof(cases[0]));

    start_classic();
    ut_subscribe();

    cJSON *json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);

    for (int i = 0; i < case_count; i++) {
        esp_bt_audio_event_call_state_t call = {
            .tech = ESP_BT_AUDIO_TECH_CLASSIC,
            .idx = 1,
            .dir = ESP_BT_AUDIO_CALL_DIR_INCOMING,
            .state = ESP_BT_AUDIO_CALL_STATE_INCOMING,
        };
        strlcpy(call.uri, cases[i].input, sizeof(call.uri));
        fake_bt_emit(ESP_BT_AUDIO_EVENT_CALL_STATE_CHG, &call);
    }
    ut_wait_events(case_count);
    vTaskDelay(pdMS_TO_TICKS(20));

    json = invoke_utf8_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(case_count, cJSON_GetArraySize(events));
    TEST_ASSERT_EQUAL(0, cJSON_GetObjectItemCaseSensitive(json, "remaining")->valueint);
    for (int i = 0; i < case_count; i++) {
        cJSON *event = cJSON_GetArrayItem(events, i);
        TEST_ASSERT_NOT_NULL(event);
        TEST_ASSERT_EQUAL_STRING("AUDIO_CALL_STATE",
                                 cJSON_GetObjectItemCaseSensitive(event, "event")->valuestring);
        const cJSON *uri = cJSON_GetObjectItemCaseSensitive(event, "uri");
        TEST_ASSERT_TRUE(cJSON_IsString(uri));
        TEST_ASSERT_EQUAL_STRING(cases[i].expected, uri->valuestring);
    }
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp utf8 - valid multi-byte UTF-8 in device names, broadcast names and metadata is preserved", UT_TAG)
{
    static const char s_dev_name[] = "Caf\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x8E\xB5";
    static const char s_bcast_name[] = "\xC3\xBC\xE2\x82\xAC\xF0\x9F\x94\x8A";
    static const char s_meta_val[] = "\xC3\xA9\xE6\x97\xA5\xF0\x9F\x8E\xA7";
    static const char s_op_name[] = "\xC3\xB6\xE4\xB8\xAD\xF0\x9F\x93\xB6";
    static const uint8_t s_adv[] = {
        3, 0x03, 0x50, 0x18,
        10, 0x30, 0xC3, 0xBC, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x94, 0x8A,
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF,
                 ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));
    bt_service_inquiry_result_t found = {0};
    memset(found.addr, 0x11, sizeof(found.addr));
    strlcpy(found.name, s_dev_name, sizeof(found.name));
    fake_bt_emit_classic_result(&found);

    esp_bt_hub_le_adv_report_t report = {
        .addr_type = 1,
        .rssi = -55,
        .data = (uint8_t *)s_adv,
        .data_len = sizeof(s_adv),
    };
    memset(report.addr, 0x22, sizeof(report.addr));
    fake_bt_emit_le_report(&report);

    esp_bt_audio_event_playback_metadata_t meta = {
        .type = ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE,
        .length = sizeof(s_meta_val) - 1,
        .value = (uint8_t *)s_meta_val,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    esp_bt_audio_event_tel_status_chg_t tel = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .type = ESP_BT_AUDIO_TEL_STATUS_OPERATOR,
    };
    strlcpy(tel.data.operator_name.name, s_op_name, sizeof(tel.data.operator_name.name));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);

    ut_wait_events(4);

    cJSON *json = invoke_utf8_json("esp_bt_service_get_devices", NULL);
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    TEST_ASSERT_EQUAL(2, cJSON_GetArraySize(devices));
    const cJSON *dev1 = find_device_by_addr(devices, "11:11:11:11:11:11");
    TEST_ASSERT_NOT_NULL(dev1);
    TEST_ASSERT_EQUAL_STRING(s_dev_name, cJSON_GetObjectItemCaseSensitive(dev1, "name")->valuestring);
    const cJSON *dev2 = find_device_by_addr(devices, "22:22:22:22:22:22");
    TEST_ASSERT_NOT_NULL(dev2);
    TEST_ASSERT_EQUAL_STRING(s_bcast_name, cJSON_GetObjectItemCaseSensitive(dev2, "broadcast_name")->valuestring);
    cJSON_Delete(json);

    json = invoke_utf8_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(4, cJSON_GetArraySize(events));
    cJSON *evt = cJSON_GetArrayItem(events, 0);
    TEST_ASSERT_EQUAL_STRING("DEVICE_FOUND", cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_dev_name, cJSON_GetObjectItemCaseSensitive(evt, "name")->valuestring);
    evt = cJSON_GetArrayItem(events, 1);
    TEST_ASSERT_EQUAL_STRING("DEVICE_FOUND", cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_bcast_name, cJSON_GetObjectItemCaseSensitive(evt, "broadcast_name")->valuestring);
    evt = cJSON_GetArrayItem(events, 2);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PLAYBACK_METADATA", cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_meta_val, cJSON_GetObjectItemCaseSensitive(evt, "value")->valuestring);
    evt = cJSON_GetArrayItem(events, 3);
    TEST_ASSERT_EQUAL_STRING("AUDIO_TEL_STATUS", cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_op_name, cJSON_GetObjectItemCaseSensitive(evt, "operator")->valuestring);
    cJSON_Delete(json);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_ALL));
    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp utf8 - ill-formed octets and truncated sequences become '?' in get_devices and get_events", UT_TAG)
{
    static const char s_bad_all[] = "a\x80\xFF\xC0\xAF\xC1\xBF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80";
    static const char s_bad_all_exp[] = "a????????????????";
    static const char s_bad_nul[] = "ok\xE2\x82";
    static const char s_bad_nul_exp[] = "ok??";

    char trunc_31[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];
    char trunc_31_exp[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];
    memset(trunc_31, 'x', 29);
    trunc_31[29] = (char)0xE4;
    trunc_31[30] = (char)0xB8;
    trunc_31[31] = '\0';
    memset(trunc_31_exp, 'x', 29);
    trunc_31_exp[29] = '?';
    trunc_31_exp[30] = '?';
    trunc_31_exp[31] = '\0';

    uint8_t adv_le_bad[24];
    size_t adv_le_len = 0;
    adv_le_bad[adv_le_len++] = 3;
    adv_le_bad[adv_le_len++] = 0x03;
    adv_le_bad[adv_le_len++] = 0x50;
    adv_le_bad[adv_le_len++] = 0x18;
    adv_le_bad[adv_le_len++] = 6;
    adv_le_bad[adv_le_len++] = 0x09;
    memcpy(&adv_le_bad[adv_le_len], "LE\x80\xC0\xAF", 5);
    adv_le_len += 5;
    adv_le_bad[adv_le_len++] = 9;
    adv_le_bad[adv_le_len++] = 0x30;
    memcpy(&adv_le_bad[adv_le_len], "\xED\xA0\x80\xF4\x90\x80\x80\xFF", 8);
    adv_le_len += 8;

    uint8_t adv_bcast_trunc[36];
    char bcast_trunc_exp[ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN];
    size_t adv_trunc_len = 0;
    adv_bcast_trunc[adv_trunc_len++] = 3;
    adv_bcast_trunc[adv_trunc_len++] = 0x03;
    adv_bcast_trunc[adv_trunc_len++] = 0x50;
    adv_bcast_trunc[adv_trunc_len++] = 0x18;
    adv_bcast_trunc[adv_trunc_len++] = 1 + (ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 1);
    adv_bcast_trunc[adv_trunc_len++] = 0x30;
    memset(&adv_bcast_trunc[adv_trunc_len], 'b', ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 3);
    adv_bcast_trunc[adv_trunc_len + ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 3] = 0xE4;
    adv_bcast_trunc[adv_trunc_len + ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 2] = 0xB8;
    adv_trunc_len += ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 1;
    memset(bcast_trunc_exp, 'b', ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 3);
    bcast_trunc_exp[ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 3] = '?';
    bcast_trunc_exp[ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 2] = '?';
    bcast_trunc_exp[ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN - 1] = '\0';

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF,
                 ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), NULL));

    bt_service_inquiry_result_t found = {0};
    memset(found.addr, 0x11, sizeof(found.addr));
    strlcpy(found.name, s_bad_all, sizeof(found.name));
    fake_bt_emit_classic_result(&found);

    memset(found.addr, 0x22, sizeof(found.addr));
    strlcpy(found.name, s_bad_nul, sizeof(found.name));
    fake_bt_emit_classic_result(&found);

    memset(found.addr, 0x33, sizeof(found.addr));
    memcpy(found.name, trunc_31, sizeof(found.name));
    fake_bt_emit_classic_result(&found);

    esp_bt_hub_le_adv_report_t report = {
        .addr_type = 1,
        .rssi = -50,
        .data = adv_le_bad,
        .data_len = adv_le_len,
    };
    memset(report.addr, 0x44, sizeof(report.addr));
    fake_bt_emit_le_report(&report);

    memset(report.addr, 0x55, sizeof(report.addr));
    report.data = adv_bcast_trunc;
    report.data_len = adv_trunc_len;
    fake_bt_emit_le_report(&report);

    static const uint8_t s_bad_meta[] = "M\x80\xFF\xC0\xAF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80\xF0\x9F\x98";
    static const char s_bad_meta_exp[] = "M?????????????????";
    esp_bt_audio_event_playback_metadata_t meta = {
        .type = ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE,
        .length = sizeof(s_bad_meta) - 1,
        .value = (uint8_t *)s_bad_meta,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    uint8_t meta_trunc[64];
    char meta_trunc_exp[64];
    memset(meta_trunc, 'm', 61);
    meta_trunc[61] = 0xE4;
    meta_trunc[62] = 0xB8;
    meta_trunc[63] = 0xAD;
    memset(meta_trunc_exp, 'm', 61);
    meta_trunc_exp[61] = '?';
    meta_trunc_exp[62] = '?';
    meta_trunc_exp[63] = '\0';
    meta.length = sizeof(meta_trunc);
    meta.value = meta_trunc;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    static const char s_bad_op[] = "Op\x80\xFF\xC1\xBF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80\xC3";
    static const char s_bad_op_exp[] = "Op???????????????";
    esp_bt_audio_event_tel_status_chg_t tel = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .type = ESP_BT_AUDIO_TEL_STATUS_OPERATOR,
    };
    strlcpy(tel.data.operator_name.name, s_bad_op, sizeof(tel.data.operator_name.name));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);

    ut_wait_events(8);

    cJSON *json = invoke_utf8_json("esp_bt_service_get_devices", NULL);
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    TEST_ASSERT_EQUAL(5, cJSON_GetArraySize(devices));
    TEST_ASSERT_EQUAL_STRING(s_bad_all_exp,
                             cJSON_GetObjectItemCaseSensitive(find_device_by_addr(devices, "11:11:11:11:11:11"),
                                                              "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_bad_nul_exp,
                             cJSON_GetObjectItemCaseSensitive(find_device_by_addr(devices, "22:22:22:22:22:22"),
                                                              "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(trunc_31_exp,
                             cJSON_GetObjectItemCaseSensitive(find_device_by_addr(devices, "33:33:33:33:33:33"),
                                                              "name")->valuestring);
    const cJSON *dev4 = find_device_by_addr(devices, "44:44:44:44:44:44");
    TEST_ASSERT_NOT_NULL(dev4);
    TEST_ASSERT_EQUAL_STRING("LE???", cJSON_GetObjectItemCaseSensitive(dev4, "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING("????????", cJSON_GetObjectItemCaseSensitive(dev4, "broadcast_name")->valuestring);
    const cJSON *dev5 = find_device_by_addr(devices, "55:55:55:55:55:55");
    TEST_ASSERT_NOT_NULL(dev5);
    TEST_ASSERT_EQUAL_STRING(bcast_trunc_exp,
                             cJSON_GetObjectItemCaseSensitive(dev5, "broadcast_name")->valuestring);
    cJSON_Delete(json);

    json = invoke_utf8_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(8, cJSON_GetArraySize(events));
    TEST_ASSERT_EQUAL_STRING(s_bad_all_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 0), "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_bad_nul_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 1), "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(trunc_31_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 2), "name")->valuestring);
    cJSON *evt3 = cJSON_GetArrayItem(events, 3);
    TEST_ASSERT_EQUAL_STRING("LE???", cJSON_GetObjectItemCaseSensitive(evt3, "name")->valuestring);
    TEST_ASSERT_EQUAL_STRING("????????", cJSON_GetObjectItemCaseSensitive(evt3, "broadcast_name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(bcast_trunc_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 4),
                                                              "broadcast_name")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_bad_meta_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 5), "value")->valuestring);
    TEST_ASSERT_EQUAL_STRING(meta_trunc_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 6), "value")->valuestring);
    TEST_ASSERT_EQUAL_STRING(s_bad_op_exp,
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 7), "operator")->valuestring);
    cJSON_Delete(json);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_ALL));
    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp get_events - journal overflow and final brace overflow produce valid closed JSON", UT_TAG)
{
    start_classic();
    ut_subscribe();

    uint8_t fits[49];
    memset(fits, 0x01, 29);
    memset(&fits[29], 'a', 20);
    esp_bt_audio_event_playback_metadata_t meta = {
        .type = ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE,
        .length = sizeof(fits),
        .value = fits,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    uint8_t brace_overflow[50];
    memset(brace_overflow, 0x01, 29);
    memset(&brace_overflow[29], 'a', 21);
    meta.length = sizeof(brace_overflow);
    meta.value = brace_overflow;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    uint8_t long_escaped[63];
    memset(long_escaped, 0x01, sizeof(long_escaped));
    meta.length = sizeof(long_escaped);
    meta.value = long_escaped;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    uint8_t utf8_boundary[37];
    memset(utf8_boundary, 0x01, 32);
    utf8_boundary[32] = 'a';
    utf8_boundary[33] = 'a';
    utf8_boundary[34] = 0xE4;
    utf8_boundary[35] = 0xB8;
    utf8_boundary[36] = 0xAD;
    meta.length = sizeof(utf8_boundary);
    meta.value = utf8_boundary;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);

    ut_wait_events(4);

    cJSON *json = invoke_utf8_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(4, cJSON_GetArraySize(events));

    cJSON *evt = cJSON_GetArrayItem(events, 0);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PLAYBACK_METADATA", cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(evt, "value")));

    /* Event 1 (50 bytes escaped to 250 chars) and event 3 (37 bytes escaped to 252 chars) fit in EVENT_TEXT_MAX;
     * only event 2 (63 bytes escaped to 433 chars) overflows and is reduced to the event name. */
    evt = cJSON_GetArrayItem(events, 1);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PLAYBACK_METADATA",
                             cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(evt, "type")));
    TEST_ASSERT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(evt, "value")));

    evt = cJSON_GetArrayItem(events, 2);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PLAYBACK_METADATA",
                             cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(evt, "type"));
    TEST_ASSERT_NULL(cJSON_GetObjectItemCaseSensitive(evt, "value"));

    evt = cJSON_GetArrayItem(events, 3);
    TEST_ASSERT_EQUAL_STRING("AUDIO_PLAYBACK_METADATA",
                             cJSON_GetObjectItemCaseSensitive(evt, "event")->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(evt, "type")));
    TEST_ASSERT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(evt, "value")));
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp audio_connect - the arguments choose the technology, the address and the profiles", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    cJSON *json = invoke_json("esp_bt_service_audio_connect", "{\"addr\":\"" ADDR_A "\",\"roles\":[\"hfp_hf\"]}");
    cJSON_Delete(json);
    ut_expect_calls_contain("cl_connect:4");
    TEST_ASSERT_EQUAL_MEMORY(s_addr_a, fake->classic_addr, 6);

    /* Without profiles every profile of the setup is connected. */
    json = invoke_json("esp_bt_service_audio_connect", "{\"addr\":\"" ADDR_A "\"}");
    cJSON_Delete(json);
    ut_expect_calls_contain("cl_connect:2,cl_connect:4");

    json = invoke_json("esp_bt_service_audio_connect",
                       "{\"tech\":\"le\",\"addr\":\"" ADDR_A "\",\"addr_type\":1,\"timeout_ms\":700}");
    cJSON_Delete(json);
    ut_expect_calls_contain("le_connect");
    TEST_ASSERT_EQUAL_MEMORY(s_on_air_a, fake->le_addr, 6);
    TEST_ASSERT_EQUAL(1, fake->le_addr_type);
    TEST_ASSERT_EQUAL(700, fake->le_timeout_ms);

    json = invoke_json("esp_bt_service_audio_disconnect", "{\"addr\":\"" ADDR_A "\",\"roles\":[\"a2dp_snk\"]}");
    cJSON_Delete(json);
    ut_expect_calls_contain("cl_disconnect:2");
    json = invoke_json("esp_bt_service_audio_disconnect", "{\"tech\":\"le\",\"addr\":\"" ADDR_A "\"}");
    cJSON_Delete(json);
    ut_expect_calls_contain("le_disconnect");

    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_connect", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_connect", "{\"addr\":\"" ADDR_A "\",\"roles\":[\"avrc_ct\"]}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_connect", "{\"addr\":\"" ADDR_A "\",\"roles\":\"a2dp_snk\"}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_connect", "{\"tech\":\"all\",\"addr\":\"" ADDR_A "\"}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_connect", "{\"addr\":\"" ADDR_A "\",\"addr_type\":5}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_disconnect", "{\"addr\":\"\"}", result, sizeof(result)));

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp audio commands - playback, metadata, volume and calls reach the audio module", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();
    char result[128] = {0};

    cJSON *json = invoke_json("esp_bt_service_audio_playback", "{\"cmd\":\"next\"}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT, fake->playback_cmd);

    json = invoke_json("esp_bt_service_audio_request_metadata", "{\"fields\":[\"album\",\"title\"]}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_METADATA_ALBUM | ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE, fake->metadata_mask);
    json = invoke_json("esp_bt_service_audio_request_metadata", "{}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE | ESP_BT_AUDIO_PLAYBACK_METADATA_ARTIST, fake->metadata_mask);

    json = invoke_json("esp_bt_service_audio_set_volume", "{\"volume\":64}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(64, fake->volume);
    json = invoke_json("esp_bt_service_audio_set_volume", "{\"volume\":100}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(100, fake->volume);
    json = invoke_json("esp_bt_service_audio_step_volume", "{\"up\":true}");
    cJSON_Delete(json);
    TEST_ASSERT_TRUE(fake->volume_up);

    json = invoke_json("esp_bt_service_audio_answer_call", "{\"index\":2}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(2, fake->call_index);
    json = invoke_json("esp_bt_service_audio_reject_call", "{}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(0, fake->call_index);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_playback", "{\"cmd\":\"rewind\"}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_playback", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_request_metadata", "{\"fields\":[\"cover_art\"]}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_request_metadata", "{\"fields\":[]}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_request_metadata", "{\"fields\":\"title\"}", result,
                                                  sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_set_volume", "{\"volume\":101}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_set_volume", "{\"volume\":256}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_set_volume", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_step_volume", "{\"up\":\"yes\"}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_step_volume", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_answer_call", "{\"index\":300}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_reject_call", "{\"index\":-1}", result, sizeof(result)));

    ut_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, invoke("esp_bt_service_audio_playback", "{\"cmd\":\"play\"}", result, sizeof(result)));
    ut_destroy();
}

#if CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE
TEST_CASE("mcp audio_dial - dials the number, or redials without one", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    cJSON *json = invoke_json("esp_bt_service_audio_dial", "{\"number\":\"10086\"}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL_STRING("10086", fake->dial_number);
    json = invoke_json("esp_bt_service_audio_dial", "{}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL_STRING("", fake->dial_number);
    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_audio_dial", "{\"number\":10086}", result, sizeof(result)));

    ut_stop();
    ut_destroy();
}
#endif  /* CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE */

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
TEST_CASE("mcp pan - status, connect and disconnect", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_setup()->pan.role = ESP_PAN_ROLE_PANU;
    ut_apply();
    ut_start();
    fake_bt_t *fake = fake_bt_state();
    fake->stats.rejected_links = 2;

    cJSON *json = invoke_json("esp_bt_service_pan_get_status", NULL);
    TEST_ASSERT_EQUAL_STRING("role_ready", cJSON_GetObjectItemCaseSensitive(json, "state")->valuestring);
    TEST_ASSERT_EQUAL(2, cJSON_GetObjectItemCaseSensitive(json, "rejected_links")->valueint);
    cJSON_Delete(json);

    json = invoke_json("esp_bt_service_pan_connect",
                       "{\"addr\":\"" ADDR_A "\",\"local_role\":\"panu\",\"peer_role\":\"nap\"}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL_MEMORY(s_addr_a, fake->last_bda, 6);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_PANU, fake->last_local_role);
    TEST_ASSERT_EQUAL(ESP_PAN_ROLE_NAP, fake->last_peer_role);

    json = invoke_json("esp_bt_service_pan_disconnect", "{\"handle\":3}");
    cJSON_Delete(json);
    TEST_ASSERT_EQUAL(3, fake->last_handle);

    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_pan_connect", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_pan_connect", "{\"addr\":\"" ADDR_A "\",\"local_role\":\"host\"}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_pan_disconnect", "{}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke("esp_bt_service_pan_disconnect", "{\"handle\":70000}", result,
                                                  sizeof(result)));

    ut_stop();
    ut_destroy();
}

TEST_CASE("mcp pan get_events - serializes link booleans as JSON booleans", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_setup()->pan.role = ESP_PAN_ROLE_PANU;
    ut_apply();
    ut_start();
    ut_subscribe();

    cJSON *json = invoke_json("esp_bt_service_get_events", NULL);
    TEST_ASSERT_EQUAL(0, cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(json, "events")));
    cJSON_Delete(json);

    esp_bt_pan_event_data_t data = {
        .handle = 7,
        .local_role = ESP_PAN_ROLE_PANU,
        .peer_role = ESP_PAN_ROLE_NAP,
        .remote_bda = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
    };
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPENED, &data);
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_REJECTED, &data);
    esp_bt_pan_event_data_t open_failed = data;
    open_failed.status = ESP_FAIL;
    fake_bt_pan_emit(ESP_BT_PAN_EVENT_LINK_OPEN_FAILED, &open_failed);

    ut_wait_events(3);
    vTaskDelay(pdMS_TO_TICKS(20));

    json = invoke_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(3, cJSON_GetArraySize(events));
    cJSON *opened_evt = cJSON_GetArrayItem(events, 0);
    assert_event_bool(opened_evt, "PAN_LINK", "opened", true);
    assert_event_bool(opened_evt, "PAN_LINK", "rejected", false);
    cJSON *rejected_evt = cJSON_GetArrayItem(events, 1);
    assert_event_bool(rejected_evt, "PAN_LINK", "opened", false);
    assert_event_bool(rejected_evt, "PAN_LINK", "rejected", true);
    cJSON *failed_evt = cJSON_GetArrayItem(events, 2);
    assert_event_bool(failed_evt, "PAN_LINK", "opened", false);
    assert_event_bool(failed_evt, "PAN_LINK", "rejected", false);
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(failed_evt, "error");
    TEST_ASSERT_TRUE(cJSON_IsNumber(err));
    TEST_ASSERT_EQUAL(ESP_FAIL, err->valueint);
    cJSON_Delete(json);

    ut_stop();
    ut_destroy();
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

TEST_CASE("mcp le audio get_events and get_devices - serialize LE Audio metadata and events", UT_TAG)
{
    static const uint8_t s_adv[] = {
        3, 0x03, 0x50, 0x18,
        6, 0x16, 0x52, 0x18, 0x34, 0x12, 0x00,
        9, 0x30, 'A', 'u', 'r', 'a', 'c', 'a', 's', 't',
    };
    esp_bt_hub_le_adv_report_t report = {
        .addr = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA},
        .addr_type = 1,
        .rssi = -60,
        .data = (uint8_t *)s_adv,
        .data_len = sizeof(s_adv),
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &(esp_bt_service_discovery_params_t) {
        .tech = ESP_BT_SERVICE_TECH_LE,
        .timeout_ms = 500,
    }));
    fake_bt_emit_le_report(&report);
    esp_bt_audio_event_le_service_discovery_st_t disc = {
        .conn_handle = 2,
        .state = ESP_BT_AUDIO_LE_SERVICE_DISCOVERY_RESOLVED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_SERVICE_DISCOVERY_STATE_CHG, &disc);
    fake_bt_emit(ESP_BT_AUDIO_EVENT_BIG_SYNC_LOST, NULL);
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PA_SYNC_LOST, NULL);
    esp_bt_audio_event_mic_mute_t mic = {.mute = ESP_BT_AUDIO_MIC_MUTED};
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MIC_MUTE, &mic);
    ut_wait_events(5);

    cJSON *json = invoke_json("esp_bt_service_get_devices", NULL);
    cJSON *devices = cJSON_GetObjectItemCaseSensitive(json, "devices");
    TEST_ASSERT_EQUAL(1, cJSON_GetArraySize(devices));
    cJSON *dev = cJSON_GetArrayItem(devices, 0);
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dev, "le_audio")));
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dev, "pacs")));
    TEST_ASSERT_EQUAL_STRING("Auracast", cJSON_GetObjectItemCaseSensitive(dev, "broadcast_name")->valuestring);
    cJSON_Delete(json);

    json = invoke_json("esp_bt_service_get_events", NULL);
    cJSON *events = cJSON_GetObjectItemCaseSensitive(json, "events");
    TEST_ASSERT_EQUAL(5, cJSON_GetArraySize(events));
    TEST_ASSERT_EQUAL_STRING("DEVICE_FOUND",
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 0), "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING("AUDIO_LE_SERVICE_DISCOVERY",
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 1), "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING("AUDIO_LE_BIG_SYNC_LOST",
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 2), "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING("AUDIO_LE_PA_SYNC_LOST",
                             cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(events, 3), "event")->valuestring);
    cJSON *mic_evt = cJSON_GetArrayItem(events, 4);
    TEST_ASSERT_EQUAL_STRING("AUDIO_MIC_MUTE",
                             cJSON_GetObjectItemCaseSensitive(mic_evt, "event")->valuestring);
    TEST_ASSERT_EQUAL_STRING("muted", cJSON_GetObjectItemCaseSensitive(mic_evt, "mute")->valuestring);
    cJSON_Delete(json);

    TEST_ESP_OK(esp_bt_service_stop_discovery(ut_service(), ESP_BT_SERVICE_TECH_LE));
    ut_stop();
    ut_destroy();
}

#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
TEST_CASE("mcp le audio tools - unicast, broadcast and mic mute reach audio module", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0,
                 ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE
                     | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK,
                 true, true);
    ut_start();
    fake_bt_t *fake = fake_bt_state();
    char result[128] = {0};

    cJSON_Delete(invoke_json("esp_bt_service_audio_le_unicast_start", NULL));
    cJSON_Delete(invoke_json("esp_bt_service_audio_le_unicast_stop", NULL));
    cJSON_Delete(invoke_json("esp_bt_service_audio_le_broadcast_source_start", NULL));
    cJSON_Delete(invoke_json("esp_bt_service_audio_le_broadcast_source_stop", NULL));
    cJSON_Delete(invoke_json("esp_bt_service_audio_le_broadcast_sync",
                             "{\"broadcast_name\":\"TestBcast\",\"broadcast_code\":\"1234\",\"bis_sync\":1,\"timeout_ms\":5000}"));
    TEST_ASSERT_EQUAL_STRING("TestBcast", fake->bcast_sync_name);
    TEST_ASSERT_TRUE(fake->bcast_sync_encrypted);
    TEST_ASSERT_EQUAL(1, fake->bcast_sync_bis);
    TEST_ASSERT_EQUAL(5000, fake->bcast_sync_timeout_ms);
    cJSON_Delete(invoke_json("esp_bt_service_audio_le_broadcast_sync_stop", NULL));

    cJSON_Delete(invoke_json("esp_bt_service_audio_mic_mute", "{\"mute\":true}"));
    TEST_ASSERT_TRUE(fake->mic_muted);
    cJSON *json = invoke_json("esp_bt_service_audio_mic_mute", "{}");
    TEST_ASSERT_EQUAL_STRING("muted", cJSON_GetObjectItemCaseSensitive(json, "mute")->valuestring);
    cJSON_Delete(json);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_le_broadcast_sync", "{\"broadcast_name\":123}", result,
                             sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      invoke("esp_bt_service_audio_mic_mute", "{\"mute\":\"yes\"}", result, sizeof(result)));

    ut_stop();
    ut_destroy();
}
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */

#endif  /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
