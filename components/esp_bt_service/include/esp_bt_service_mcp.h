/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "esp_service.h"
#include "esp_service_mcp_server.h"

#include "esp_bt_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Get the MCP tool descriptions of esp_bt_service
 *
 *         The text stays valid until the service is destroyed and lists the tools of
 *         the modules that are built in.
 *
 * @note  Concurrent calls are thread-safe; esp_bt_service_destroy() must not run
 *        concurrently with this call.
 *
 * @param[in]   service     Service handle
 * @param[out]  out_schema  Receives the JSON array
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  service or out_schema is NULL
 *       - ESP_ERR_NO_MEM       The descriptions could not be combined
 */
esp_err_t esp_bt_service_mcp_schema_get(esp_bt_service_t *service, const char **out_schema);

/**
 * @brief  Invoke an esp_bt_service MCP tool
 *
 *         A failed tool call returns its error code and, when the buffer allows, a JSON
 *         object with `operation`, `ok`, `error` and `error_name`. A successful call that
 *         returns data writes a JSON object with `ok` and the data.
 *
 * @param[in]   service      Bluetooth service as an esp_service_t base pointer
 * @param[in]   tool         MCP tool descriptor
 * @param[in]   args         JSON arguments string; NULL or "" is an empty object
 * @param[out]  result       Caller-provided buffer for the JSON result
 * @param[in]   result_size  Size of result in bytes
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid arguments, or an argument is missing or out of range
 *       - ESP_ERR_NOT_SUPPORTED  Unknown tool name, or the tool is not built in
 *       - ESP_ERR_NO_MEM         The result does not fit into the buffer
 *       - Others                 Error returned by the service API the tool calls
 */
esp_err_t esp_bt_service_tool_invoke(esp_service_t *service, const esp_service_tool_t *tool, const char *args,
                                     char *result, size_t result_size);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
