/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "unity.h"
#include "sdkconfig.h"

#if CONFIG_ESP_EXTRACTOR_SERVICE_MCP_ENABLE

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_service.h"
#include "esp_service_mcp_server.h"
#include "esp_extractor_service.h"
#include "esp_extractor_service_mcp.h"
#include "esp_extractor_service_ops.h"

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

TEST_CASE("extractor mcp schema exposes expected tools", "[esp_extractor_service][mcp]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_extractor_service_mcp_schema_get(NULL));
    const char *schema_text = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_extractor_service_mcp_schema_get(&schema_text));
    cJSON *schema = cJSON_Parse(schema_text);
    TEST_ASSERT_NOT_NULL(schema);
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_extractor_service_set_extract_mask"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_extractor_service_set_out_pool_size"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_extractor_service_set_url"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_extractor_service_start"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_extractor_service_stop"));
    cJSON_Delete(schema);
}

static esp_err_t invoke_tool(esp_extractor_service_t *svc, const char *name, const char *args)
{
    esp_service_tool_t tool = {.name = name};
    char result[256] = {0};
    return esp_extractor_service_tool_invoke(ESP_SERVICE_BASE(svc), &tool, args, result, sizeof(result));
}

TEST_CASE("extractor mcp rejects non extractor service", "[esp_extractor_service][mcp]")
{
    esp_service_t fake = {0};
    esp_service_tool_t tool = {.name = "esp_extractor_service_set_url"};
    char result[64] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_extractor_service_tool_invoke(&fake, &tool, "{\"url\":\"/a.wav\"}", result, sizeof(result)));
}

TEST_CASE("extractor mcp validates tool arguments", "[esp_extractor_service][mcp]")
{
    esp_extractor_service_cfg_t cfg = ESP_EXTRACTOR_SERVICE_CFG_DEFAULT();
    esp_extractor_service_t *svc = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_extractor_service_create(&cfg, &svc));

    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, invoke_tool(svc, "esp_extractor_service_not_a_tool", "{}"));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_extract_mask", "{\"mask\":\"bad\"}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_extract_mask", "{\"mask\":3}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_extract_mask", "{}"));
    TEST_ASSERT_EQUAL(ESP_OK, invoke_tool(svc, "esp_extractor_service_set_extract_mask", "{\"mask\":\"audio\"}"));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":-1}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":1.5}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":4294967296}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":16777216}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":\"4096\"}"));
    TEST_ASSERT_EQUAL(ESP_OK, invoke_tool(svc, "esp_extractor_service_set_out_pool_size", "{\"out_pool_size\":32768}"));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_url", "{\"url\":\"\"}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_url", "{}"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, invoke_tool(svc, "esp_extractor_service_set_url", "not json"));
    TEST_ASSERT_EQUAL(ESP_OK, invoke_tool(svc, "esp_extractor_service_set_url", "{\"url\":\"/sdcard/a.wav\"}"));

    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_deinit(ESP_SERVICE_BASE(svc)));
    free(svc);
}

#endif  /* CONFIG_ESP_EXTRACTOR_SERVICE_MCP_ENABLE */
