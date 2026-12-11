/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  HTTP response buffer returned by #esp_coze_http_post().
 *
 *         On success the caller takes ownership of body and must `free()` it.
 *         ESP_OK is returned for any HTTP status; check status_code before
 *         treating body as a successful result (4xx/5xx bodies carry the error).
 */
typedef struct {
    char *body;         /*!< Response body bytes; NUL-terminated for convenience */
    int   body_len;     /*!< Length of body in bytes, excluding the trailing NUL */
    int   status_code;  /*!< HTTP status code of the response (for example 200 or 401) */
} esp_coze_http_response_t;

/**
 * @brief  One HTTP header field for #esp_coze_http_post().
 *
 *         Pass an array terminated by a `{NULL, NULL}` sentinel entry.
 */
typedef struct {
    const char *key;    /*!< Header name (for example, "Authorization") */
    const char *value;  /*!< Header value corresponding to key */
} esp_coze_http_header_t;

/**
 * @brief  Issue a synchronous HTTP POST and capture the response body.
 *
 *         Blocks the calling task until the response is fully received or the
 *         internal timeout elapses. On success the response body is stored in
 *         response->body (caller takes ownership and must `free()` it) and
 *         response->body_len holds its byte length excluding the trailing NUL.
 *         response->status_code holds the HTTP status; ESP_OK does not imply 2xx.
 *
 * @note  Not ISR-safe; call only from a task context.
 *
 * @param[in]   url       Target URL
 * @param[in]   header    Optional header list terminated by `{NULL, NULL}`, or NULL
 * @param[in]   body      Optional NUL-terminated request body, or NULL
 * @param[out]  response  Filled with the response body on success
 *
 * @return
 *       - ESP_OK                A response was received (any HTTP status, see response->status_code)
 *       - ESP_ERR_INVALID_ARG   url or response is NULL
 *       - ESP_ERR_INVALID_SIZE  Response body exceeds the internal size cap (256 KiB)
 *       - ESP_ERR_NO_MEM        Allocation failure
 *       - ESP_ERR_TIMEOUT       Response headers or body timed out
 *       - ESP_ERR_HTTP_*        Connection/open failure, as returned by esp_http_client_open
 *       - ESP_FAIL              Client init, write or other transport-level failure
 *       - Other                 Header setup failure, as returned by esp_http_client_set_header
 */
esp_err_t esp_coze_http_post(const char *url,
                             esp_coze_http_header_t *header,
                             char *body,
                             esp_coze_http_response_t *response);

/**
 * @brief  Same as #esp_coze_http_post(), verifying the server with a caller-supplied CA.
 *
 * @note  #esp_coze_http_post() verifies the server with the certificate bundle and
 *        therefore needs CONFIG_MBEDTLS_CERTIFICATE_BUNDLE; use this variant to pin
 *        a private or specific CA instead.
 *
 * @param[in]   url       Target URL
 * @param[in]   header    Optional header list terminated by `{NULL, NULL}`, or NULL
 * @param[in]   body      Optional NUL-terminated request body, or NULL
 * @param[in]   cert_pem  NUL-terminated PEM CA certificate; NULL or empty falls back to the bundle
 * @param[out]  response  Filled with the response body on success
 *
 * @return
 *       - Same  as #esp_coze_http_post()
 */
esp_err_t esp_coze_http_post_with_cert(const char *url,
                                       esp_coze_http_header_t *header,
                                       char *body,
                                       const char *cert_pem,
                                       esp_coze_http_response_t *response);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
