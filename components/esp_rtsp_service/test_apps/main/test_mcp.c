/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "unity.h"
#include "sdkconfig.h"

#if CONFIG_ESP_RTSP_SERVICE_MCP_ENABLE

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_media_service.h"
#include "esp_service.h"
#include "esp_service_mcp_server.h"
#include "esp_rtsp_service.h"
#include "esp_rtsp_service_mcp.h"

static esp_rtsp_service_t *mcp_test_rtsp_create(void)
{
    esp_rtsp_service_cfg_t cfg = ESP_RTSP_SERVICE_CFG_DEFAULT(ESP_RTSP_SERVICE_ROLE_SERVER);
    esp_rtsp_service_t *rtsp = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_rtsp_service_create(&cfg, &rtsp));
    return rtsp;
}

static void mcp_test_rtsp_delete(esp_rtsp_service_t *rtsp)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_deinit(ESP_SERVICE_BASE(rtsp)));
    free(rtsp);
}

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

TEST_CASE("rtsp mcp schema exposes expected tools", "[esp_rtsp_service][mcp]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtsp_service_mcp_schema_get(NULL));
    const char *schema_text = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_rtsp_service_mcp_schema_get(&schema_text));
    cJSON *schema = cJSON_Parse(schema_text);
    TEST_ASSERT_NOT_NULL(schema);
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtsp_service_setup"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtsp_service_set_url"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtsp_service_set_ip"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtsp_service_start"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_rtsp_service_stop"));
    cJSON_Delete(schema);
}

TEST_CASE("rtsp mcp rejects unknown tool", "[esp_rtsp_service][mcp]")
{
    esp_rtsp_service_t *rtsp = mcp_test_rtsp_create();
    esp_service_tool_t tool = { .name = "esp_rtsp_service_not_a_tool" };
    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool, "{}", result, sizeof(result)));
    mcp_test_rtsp_delete(rtsp);
}

TEST_CASE("rtsp mcp rejects non-rtsp service with json result", "[esp_rtsp_service][mcp]")
{
    /* A non-RTSP service must not be reinterpreted as an RTSP instance */
    esp_service_t fake = {0};
    esp_service_tool_t tool = { .name = "esp_rtsp_service_start" };
    char result[128] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_rtsp_service_tool_invoke(&fake, &tool, "{}", result, sizeof(result)));
    TEST_ASSERT_NOT_NULL(strstr(result, "\"ok\":false"));
}

TEST_CASE("rtsp mcp setup rejects out of range numbers", "[esp_rtsp_service][mcp]")
{
    esp_rtsp_service_t *rtsp = mcp_test_rtsp_create();
    esp_service_tool_t tool = { .name = "esp_rtsp_service_setup" };
    char result[160] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool,
                                                                        "{\"local_port\":65536}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool,
                                                                        "{\"vid_frame_size\":4294967295}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool,
                                                                        "{\"aud_frame_size\":1.5}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool,
                                                           "{\"local_port\":8554}", result, sizeof(result)));
    TEST_ASSERT_NOT_NULL(strstr(result, "\"ok\":true"));
    mcp_test_rtsp_delete(rtsp);

    esp_rtsp_service_cfg_t src_cfg = ESP_RTSP_SERVICE_CFG_DEFAULT(ESP_RTSP_SERVICE_ROLE_SRC);
    esp_rtsp_service_t *src = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_rtsp_service_create(&src_cfg, &src));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(src), &tool,
                                                   "{\"video_cache_size\":2147483647}", result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(src), &tool,
                                                   "{\"audio_cache_size\":1073741824,\"video_cache_size\":1073741824}",
                                                   result, sizeof(result)));
    TEST_ASSERT_EQUAL(ESP_OK,
                      esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(src), &tool,
                                                   "{\"audio_cache_size\":8192,\"video_cache_size\":2147475455}",
                                                   result, sizeof(result)));
    mcp_test_rtsp_delete(src);
}

TEST_CASE("rtsp mcp argument errors still write a json result", "[esp_rtsp_service][mcp]")
{
    esp_rtsp_service_t *rtsp = mcp_test_rtsp_create();
    esp_service_tool_t tool = { .name = "esp_rtsp_service_set_url" };
    char result[160] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_rtsp_service_tool_invoke(ESP_SERVICE_BASE(rtsp), &tool, "not json", result, sizeof(result)));
    TEST_ASSERT_NOT_NULL(strstr(result, "\"ok\":false"));
    mcp_test_rtsp_delete(rtsp);
}

#endif  /* CONFIG_ESP_RTSP_SERVICE_MCP_ENABLE */
