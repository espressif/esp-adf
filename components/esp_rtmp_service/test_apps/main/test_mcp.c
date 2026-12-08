/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "unity.h"
#include "sdkconfig.h"

#if CONFIG_ESP_RTMP_SERVICE_MCP_ENABLE

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_service.h"
#include "esp_service_mcp_server.h"
#include "esp_rtmp_service.h"
#include "esp_rtmp_service_mcp.h"

static bool schema_has_tool(const cJSON *schema, const char *tool_name)
{
    const cJSON *tool = NULL;
    cJSON_ArrayForEach(tool, schema)
    {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(tool, "name");
        if (cJSON_IsString(name) && strcmp(name->valuestring, tool_name) == 0) {
            return true;
        }
    }
    return false;
}

TEST_CASE("rtmp mcp schema exposes expected tools", "[esp_rtmp_service][mcp]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtmp_service_mcp_schema_get(NULL));

    const char *schema_text = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_rtmp_service_mcp_schema_get(&schema_text));
    TEST_ASSERT_NOT_NULL(schema_text);

    cJSON *schema = cJSON_Parse(schema_text);
    TEST_ASSERT_NOT_NULL(schema);
    TEST_ASSERT_TRUE(cJSON_IsArray(schema));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtmp_service_setup"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtmp_service_set_url"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtmp_service_start"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtmp_service_stop"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtmp_service_query"));
    cJSON_Delete(schema);
}

TEST_CASE("rtmp mcp rejects unknown tool", "[esp_rtmp_service][mcp]")
{
    esp_service_t fake = {0};
    esp_service_tool_t tool = {
        .name = "esp_rtmp_service_not_a_tool",
    };
    char result[64] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_rtmp_service_tool_invoke(&fake, &tool, "{}", result, sizeof(result)));
}

static esp_err_t rtmp_mcp_call(esp_rtmp_service_t *rtmp, const char *tool_name, const char *args)
{
    esp_service_tool_t tool = {
        .name = tool_name,
    };
    char result[256] = {0};
    return esp_rtmp_service_tool_invoke(ESP_SERVICE_BASE(rtmp), &tool, args, result, sizeof(result));
}

TEST_CASE("rtmp mcp setup and set_url on server", "[esp_rtmp_service][mcp]")
{
    esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SERVER);
    esp_rtmp_service_t *server = NULL;
    TEST_ESP_OK(esp_rtmp_service_create(&cfg, &server));

    /* SRC-only fields share a union with the server fields and must be ignored for SERVER */
    TEST_ESP_OK(rtmp_mcp_call(server, "esp_rtmp_service_setup",
                              "{\"port\":1936,\"app_name\":\"live\",\"max_clients\":2,"
                              "\"cache_size\":1,\"audio_cache_size\":1,\"video_cache_size\":1}"));
    /* Out of range or non-integer numbers are rejected instead of truncated */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_setup", "{\"port\":70000}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_setup", "{\"max_clients\":256}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_setup", "{\"chunk_size\":1.5}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_setup", "{\"port\":-1}"));

    TEST_ESP_OK(rtmp_mcp_call(server, "esp_rtmp_service_set_url", "{\"url\":\"rtmp://127.0.0.1:1936/live\"}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_set_url", "{}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, rtmp_mcp_call(server, "esp_rtmp_service_set_url", "{\"url\":\"\"}"));

    TEST_ESP_OK(esp_media_service_deinit(ESP_SERVICE_BASE(server)));
    free(server);
}

#endif  /* CONFIG_ESP_RTMP_SERVICE_MCP_ENABLE */
