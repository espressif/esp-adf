/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"

#include "esp_llm_service_mcp.h"
#include "esp_llm_service_internal.h"

static const char *TAG = "ESP_LLM_MCP";

extern const uint8_t esp_llm_service_mcp_json_start[] asm("_binary_esp_llm_service_mcp_json_start");

typedef struct {
    const char *name;
    uint32_t    flag;
} esp_llm_cap_desc_t;

static const char *session_instance_name(esp_llm_service_t *service);

static const esp_llm_cap_desc_t s_cap_desc[] = {
    { "text_input", ESP_LLM_CAP_TEXT_INPUT },
    { "audio_input", ESP_LLM_CAP_AUDIO_INPUT },
    { "video_input", ESP_LLM_CAP_VIDEO_INPUT },
    { "text_output", ESP_LLM_CAP_TEXT_OUTPUT },
    { "audio_output", ESP_LLM_CAP_AUDIO_OUTPUT },
    { "video_output", ESP_LLM_CAP_VIDEO_OUTPUT },
    { "cancel_response", ESP_LLM_CAP_CANCEL_RESPONSE },
    { "function_call", ESP_LLM_CAP_FUNCTION_CALL },
    { "vision", ESP_LLM_CAP_VISION },
    { "custom_data", ESP_LLM_CAP_CUSTOM_DATA },
};

static esp_err_t write_json_result(cJSON *json, char *result, size_t result_size)
{
    char *payload = cJSON_PrintUnformatted(json);
    if (payload == NULL) {
        return ESP_ERR_NO_MEM;
    }

    size_t payload_len = strlen(payload);
    if (payload_len >= result_size) {
        cJSON_free(payload);
        ESP_LOGE(TAG, "Write result failed: result buffer is too small");
        return ESP_ERR_NO_MEM;
    }
    memcpy(result, payload, payload_len + 1);
    cJSON_free(payload);
    return ESP_OK;
}

static esp_err_t write_operation_result(char *result, size_t result_size,
                                        const char *operation, esp_err_t operation_ret)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_ERR_NO_MEM;
    if (cJSON_AddStringToObject(root, "operation", operation) &&
        cJSON_AddBoolToObject(root, "ok", operation_ret == ESP_OK) &&
        cJSON_AddNumberToObject(root, "error", operation_ret) &&
        cJSON_AddStringToObject(root, "error_name", esp_err_to_name(operation_ret))) {
        ret = write_json_result(root, result, result_size);
    }
    cJSON_Delete(root);
    return ret;
}

static esp_err_t parse_args(const char *args, cJSON **out_root)
{
    cJSON *root = cJSON_Parse(args != NULL && args[0] != '\0' ? args : "{}");
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        ESP_LOGE(TAG, "Parse arguments failed: arguments are not a JSON object");
        return ESP_ERR_INVALID_ARG;
    }
    *out_root = root;
    return ESP_OK;
}

static esp_err_t resolve_llm_service(esp_llm_service_t *self, const cJSON *root)
{
    if (self == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (name_item != NULL) {
        if (!cJSON_IsString(name_item) || name_item->valuestring[0] == '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        if (strcmp(name_item->valuestring, session_instance_name(self)) != 0) {
            return ESP_ERR_NOT_FOUND;
        }
        return ESP_OK;
    }

    const cJSON *index_item = cJSON_GetObjectItemCaseSensitive(root, "index");
    if (index_item != NULL && (!cJSON_IsNumber(index_item) || index_item->valuedouble != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static cJSON *capability_names_create(esp_llm_capability_t caps)
{
    cJSON *names = cJSON_CreateArray();
    if (names == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_cap_desc) / sizeof(s_cap_desc[0]); ++i) {
        if ((caps & s_cap_desc[i].flag) == 0) {
            continue;
        }
        if (!cJSON_AddItemToArray(names, cJSON_CreateString(s_cap_desc[i].name))) {
            cJSON_Delete(names);
            return NULL;
        }
    }
    return names;
}

static const char *session_instance_name(esp_llm_service_t *service)
{
    const char *name = NULL;
    if (service != NULL &&
        esp_service_get_name(ESP_SERVICE_BASE(service), &name) == ESP_OK &&
        name != NULL) {
        return name;
    }
    return "";
}

static esp_err_t append_session_fields(cJSON *obj, esp_llm_service_t *service)
{
    esp_llm_capability_t capabilities = service->effective_capabilities;
    cJSON *cap_names = capability_names_create(capabilities);
    if (cap_names == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_AddNumberToObject(obj, "index", 0) ||
        !cJSON_AddStringToObject(obj, "name", session_instance_name(service)) ||
        !cJSON_AddStringToObject(obj, "backend", esp_llm_adapter_name(service)) ||
        !cJSON_AddNumberToObject(obj, "capabilities", capabilities) ||
        !cJSON_AddItemToObject(obj, "capability_names", cap_names)) {
        cJSON_Delete(cap_names);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t tool_list(esp_llm_service_t *service, char *result, size_t result_size)
{
    if (service == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *services = root != NULL ? cJSON_AddArrayToObject(root, "services") : NULL;
    cJSON *entry = services != NULL ? cJSON_CreateObject() : NULL;
    esp_err_t ret = ESP_ERR_NO_MEM;
    if (entry != NULL && cJSON_AddBoolToObject(root, "ok", true)) {
        ret = append_session_fields(entry, service);
        if (ret == ESP_OK && !cJSON_AddItemToArray(services, entry)) {
            ret = ESP_ERR_NO_MEM;
        }
        if (ret == ESP_OK) {
            entry = NULL;
            ret = write_json_result(root, result, result_size);
        }
    }
    cJSON_Delete(entry);
    cJSON_Delete(root);
    return ret;
}

static esp_err_t tool_send_string(esp_llm_service_t *self, const char *args,
                                  char *result, size_t result_size,
                                  const char *field, const char *operation,
                                  esp_err_t (*fn)(esp_llm_service_t *service, const char *value))
{
    cJSON *root = NULL;
    esp_err_t ret = parse_args(args, &root);
    if (ret != ESP_OK) {
        return ret;
    }
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, field);
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    ret = resolve_llm_service(self, root);
    if (ret == ESP_OK) {
        ret = fn(self, item->valuestring);
    }
    esp_err_t json_ret = write_operation_result(result, result_size, operation, ret);
    cJSON_Delete(root);
    return ret == ESP_OK ? json_ret : ret;
}

static esp_err_t tool_session_control(esp_llm_service_t *self, const char *args,
                                      char *result, size_t result_size,
                                      const char *operation,
                                      esp_err_t (*fn)(esp_service_t *base))
{
    cJSON *root = NULL;
    esp_err_t ret = parse_args(args, &root);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = resolve_llm_service(self, root);
    if (ret == ESP_OK) {
        ret = fn != NULL ? fn(ESP_SERVICE_BASE(self)) : esp_llm_service_cancel_response(self);
    }
    esp_err_t json_ret = write_operation_result(result, result_size, operation, ret);
    cJSON_Delete(root);
    return ret == ESP_OK ? json_ret : ret;
}

static esp_err_t tool_get_session(esp_llm_service_t *self, const char *args,
                                  char *result, size_t result_size)
{
    cJSON *root = NULL;
    esp_err_t ret = parse_args(args, &root);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = resolve_llm_service(self, root);
    if (ret != ESP_OK) {
        esp_err_t json_ret = write_operation_result(result, result_size,
                                                    "esp_llm_service_get_session", ret);
        cJSON_Delete(root);
        return json_ret == ESP_OK ? ret : json_ret;
    }

    cJSON *response = cJSON_CreateObject();
    if (response == NULL || !cJSON_AddBoolToObject(response, "ok", true)) {
        ret = ESP_ERR_NO_MEM;
    } else {
        ret = append_session_fields(response, self);
        if (ret == ESP_OK) {
            ret = write_json_result(response, result, result_size);
        }
    }
    cJSON_Delete(response);
    cJSON_Delete(root);
    return ret;
}

esp_err_t esp_llm_service_mcp_schema_get(const char **out_schema)
{
    if (out_schema == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_schema = (const char *)esp_llm_service_mcp_json_start;
    return ESP_OK;
}

esp_err_t esp_llm_service_tool_invoke(esp_service_t *service,
                                      const esp_service_tool_t *tool,
                                      const char *args,
                                      char *result,
                                      size_t result_size)
{
    if (tool == NULL || tool->name == NULL || result == NULL || result_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_llm_service_t *self = (esp_llm_service_t *)service;
    const char *name = tool->name;
    if (strcmp(name, "esp_llm_service_list") == 0) {
        return tool_list(self, result, result_size);
    }
    if (strcmp(name, "esp_llm_service_get_session") == 0) {
        return tool_get_session(self, args, result, result_size);
    }
    if (strcmp(name, "esp_llm_service_start") == 0) {
        return tool_session_control(self, args, result, result_size, name, esp_service_start);
    }
    if (strcmp(name, "esp_llm_service_stop") == 0) {
        return tool_session_control(self, args, result, result_size, name, esp_service_stop);
    }
    if (strcmp(name, "esp_llm_service_cancel_response") == 0) {
        return tool_session_control(self, args, result, result_size, name, NULL);
    }
    if (strcmp(name, "esp_llm_service_send_text") == 0) {
        return tool_send_string(self, args, result, result_size, "text", name, esp_llm_service_send_text);
    }
    if (strcmp(name, "esp_llm_service_send_custom_data") == 0) {
        return tool_send_string(self, args, result, result_size, "data", name, esp_llm_service_send_custom_data);
    }
    ESP_LOGW(TAG, "Invoke tool: tool '%s' is not supported", name);
    return ESP_ERR_NOT_SUPPORTED;
}
