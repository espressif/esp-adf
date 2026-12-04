/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "unity.h"
#include "sdkconfig.h"

#if CONFIG_ESP_VIDEO_CAPTURE_SERVICE_MCP_ENABLE

#include <string.h>

#include "cJSON.h"
#include "esp_service.h"
#include "esp_service_mcp_server.h"
#include "esp_video_capture_service.h"
#include "esp_video_capture_service_mcp.h"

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

TEST_CASE("video capture mcp schema exposes expected tools", "[esp_video_capture_service][mcp]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_video_capture_service_mcp_schema_get(NULL));

    const char *schema_text = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_mcp_schema_get(&schema_text));
    TEST_ASSERT_NOT_NULL(schema_text);

    cJSON *schema = cJSON_Parse(schema_text);
    TEST_ASSERT_NOT_NULL(schema);
    TEST_ASSERT_TRUE(cJSON_IsArray(schema));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_video_capture_service_apply_setup"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_video_capture_service_start"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_video_capture_service_overlay_enable_redraw"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_video_capture_service_get_status"));
    TEST_ASSERT_TRUE(schema_has_tool(schema, "esp_video_capture_service_get_storage_file_info"));
    cJSON_Delete(schema);
}

TEST_CASE("video capture mcp rejects unknown tool", "[esp_video_capture_service][mcp]")
{
    esp_service_t fake = {0};
    esp_service_tool_t tool = {
        .name = "esp_video_capture_service_not_a_tool",
    };
    char result[64] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_video_capture_service_tool_invoke(&fake, &tool, "{}", result, sizeof(result)));
}

TEST_CASE("video capture mcp apply_setup rejects out of range arguments", "[esp_video_capture_service][mcp]")
{
    /* Every case fails while parsing, before the (fake) service is touched */
    static const char *const bad_args[] = {
        "{\"streams\":[{\"audio_codec\":\"AAC\",\"bits_per_sample\":272}]}",
        "{\"streams\":[{\"audio_codec\":\"AAC\",\"channel\":257}]}",
        "{\"streams\":[{\"audio_codec\":\"AAC\",\"sample_rate\":0}]}",
        "{\"streams\":[{\"video_codec\":\"H2645\",\"width\":320,\"height\":240,\"fps\":15}]}",
        "{\"streams\":[{\"video_codec\":\"H264\",\"width\":0,\"height\":240,\"fps\":15}]}",
        "{\"streams\":[{\"video_codec\":\"H264\",\"width\":320,\"height\":240,\"fps\":0}]}",
        "{\"streams\":[{\"video_codec\":\"H264\",\"width\":320,\"height\":240,\"fps\":15,\"muxer_type\":\"MP4XX\"}]}",
    };
    esp_service_t fake = {0};
    esp_service_tool_t tool = {
        .name = "esp_video_capture_service_apply_setup",
    };
    for (size_t i = 0; i < sizeof(bad_args) / sizeof(bad_args[0]); i++) {
        char result[64] = {0};
        TEST_ASSERT_EQUAL_MESSAGE(ESP_ERR_INVALID_ARG,
                                  esp_video_capture_service_tool_invoke(&fake, &tool, bad_args[i], result, sizeof(result)),
                                  bad_args[i]);
    }
}

TEST_CASE("video capture mcp tools reject malformed arguments", "[esp_video_capture_service][mcp]")
{
    /* Every case fails while parsing, before the (fake) service is touched */
    static const struct {
        char       *tool;  /* esp_service_tool_t::name is a non-const char pointer */
        const char *args;
    } bad_calls[] = {
        {"esp_video_capture_service_apply_setup", "[]"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":"},
        {"esp_video_capture_service_apply_setup", "{}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":{}}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[]}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{},{},{}]}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[1]}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{}],\"fb_num\":256}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{}],\"share_overlay\":1}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{}],\"overlay\":true}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{}],\"overlay\":{\"camera_type\":5}}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{\"enabled\":\"yes\"}]}"},
        {"esp_video_capture_service_apply_setup",
         "{\"streams\":[{\"video_codec\":\"H264\",\"width\":-1,\"height\":240}]}"},
        {"esp_video_capture_service_apply_setup",
         "{\"streams\":[{\"video_codec\":\"H264\",\"width\":320.5,\"height\":240}]}"},
        {"esp_video_capture_service_apply_setup", "{\"streams\":[{\"storage_dir\":1}]}"},
        {"esp_video_capture_service_enable_stream", "{}"},
        {"esp_video_capture_service_enable_stream", "{\"stream\":0}"},
        {"esp_video_capture_service_enable_stream", "{\"stream\":-1,\"enable\":true}"},
        {"esp_video_capture_service_enable_stream", "{\"stream\":0,\"enable\":\"yes\"}"},
        {"esp_video_capture_service_start_record", "{\"stream\":65536}"},
        {"esp_video_capture_service_stop_record", "{\"stream\":1.5}"},
        {"esp_video_capture_service_set_storage_url", "{\"url\":7}"},
        {"esp_video_capture_service_get_last_storage_url", "{\"stream\":\"0\"}"},
        {"esp_video_capture_service_get_storage_file_info", "{\"url\":true}"},
        {"esp_video_capture_service_overlay_enable_redraw", "{}"},
        {"esp_video_capture_service_overlay_enable_redraw", "{\"enable\":1}"},
    };
    esp_service_t fake = {0};
    for (size_t i = 0; i < sizeof(bad_calls) / sizeof(bad_calls[0]); i++) {
        esp_service_tool_t tool = {
            .name = bad_calls[i].tool,
        };
        char result[64] = {0};
        TEST_ASSERT_EQUAL_MESSAGE(ESP_ERR_INVALID_ARG,
                                  esp_video_capture_service_tool_invoke(&fake, &tool, bad_calls[i].args,
                                                                        result, sizeof(result)),
                                  bad_calls[i].args);
    }
}

TEST_CASE("video capture mcp get_status reports service name", "[esp_video_capture_service][mcp]")
{
    esp_capture_service_t *capture = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_create(NULL, &capture));
    esp_service_tool_t tool = {
        .name = "esp_video_capture_service_get_status",
    };
    char result[256] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_video_capture_service_tool_invoke(ESP_SERVICE_BASE(capture), &tool, "{}",
                                                                    result, sizeof(result)));
    cJSON *root = cJSON_Parse(result);
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok")));
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
    TEST_ASSERT_TRUE(cJSON_IsString(name));
    TEST_ASSERT_EQUAL_STRING(ESP_VIDEO_CAPTURE_SERVICE_NAME, name->valuestring);
    TEST_ASSERT_TRUE(cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "service_state")));
    cJSON_Delete(root);
    esp_capture_service_destroy(capture);
}

#endif  /* CONFIG_ESP_VIDEO_CAPTURE_SERVICE_MCP_ENABLE */
