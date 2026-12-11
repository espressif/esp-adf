/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_check.h"
#include "esp_http_client.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif  /* CONFIG_MBEDTLS_CERTIFICATE_BUNDLE */

#include "esp_coze_http.h"

static const char *TAG = "ESP_COZE_HTTP";

#define COZE_HTTP_INITIAL_BUF  (1024)
#define COZE_HTTP_READ_CHUNK   (1024)
#define COZE_HTTP_MAX_RESPONSE_BYTES  \
    (256 * 1024)
#define COZE_HTTP_TX_BUFFER  \
    (8192)
#define COZE_HTTP_TIMEOUT_MS  \
    (10 * 1000)

esp_err_t esp_coze_http_post(const char *url,
                             esp_coze_http_header_t *header,
                             char *body,
                             esp_coze_http_response_t *response)
{
    return esp_coze_http_post_with_cert(url, header, body, NULL, response);
}

esp_err_t esp_coze_http_post_with_cert(const char *url,
                                       esp_coze_http_header_t *header,
                                       char *body,
                                       const char *cert_pem,
                                       esp_coze_http_response_t *response)
{
    esp_err_t ret = ESP_OK;

    ESP_RETURN_ON_FALSE(url != NULL && response != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid arguments");

    esp_http_client_handle_t client = NULL;
    esp_coze_http_response_t rsp_data = {0};
    size_t capacity = COZE_HTTP_INITIAL_BUF;
    size_t written = 0;

    rsp_data.body = (char *)malloc(capacity);
    ESP_GOTO_ON_FALSE(rsp_data.body != NULL, ESP_ERR_NO_MEM, cleanup, TAG, "No memory for response body");

    esp_http_client_config_t config = {
        .url = url,
        .buffer_size_tx = COZE_HTTP_TX_BUFFER,
        .buffer_size = COZE_HTTP_INITIAL_BUF,
        .timeout_ms = COZE_HTTP_TIMEOUT_MS,
        /* Disable esp_http_client's 401 Digest/Basic retry path (incompatible with Bearer OAuth). */
        .max_authorization_retries = -1,
    };
    if (cert_pem != NULL && cert_pem[0] != '\0') {
        /* An explicit CA replaces the bundle (esp-tls prefers the bundle when both are set). */
        config.cert_pem = cert_pem;
    } else {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        config.crt_bundle_attach = esp_crt_bundle_attach;
#endif  /* CONFIG_MBEDTLS_CERTIFICATE_BUNDLE */
    }
    client = esp_http_client_init(&config);
    ESP_GOTO_ON_FALSE(client != NULL, ESP_FAIL, cleanup, TAG, "HTTP client initialization failed");

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    if (header) {
        for (int i = 0; header[i].key && header[i].value; i++) {
            ESP_GOTO_ON_ERROR(esp_http_client_set_header(client, header[i].key, header[i].value),
                              cleanup, TAG, "Set header '%s' failed", header[i].key);
        }
    }

    const int body_len = body ? (int)strlen(body) : 0;

    ret = esp_http_client_open(client, body_len);
    ESP_GOTO_ON_ERROR(ret, cleanup, TAG, "HTTP open failed");

    if (body_len > 0) {
        int wlen = esp_http_client_write(client, body, body_len);
        ESP_GOTO_ON_FALSE(wlen == body_len, ESP_FAIL, cleanup, TAG,
                          "HTTP write failed: incomplete payload (%d / %d)", wlen, body_len);
    }

    int64_t hdr_ret = esp_http_client_fetch_headers(client);
    ESP_GOTO_ON_FALSE(hdr_ret != -ESP_ERR_HTTP_EAGAIN, ESP_ERR_TIMEOUT, cleanup, TAG,
                      "HTTP fetch headers timed out");
    ESP_GOTO_ON_FALSE(hdr_ret >= 0, ESP_FAIL, cleanup, TAG,
                      "HTTP fetch headers failed (%" PRId64 ")", hdr_ret);
    ESP_GOTO_ON_FALSE(hdr_ret <= COZE_HTTP_MAX_RESPONSE_BYTES, ESP_ERR_INVALID_SIZE, cleanup, TAG,
                      "HTTP response too large (%" PRId64 " > %u)",
                      hdr_ret, (unsigned)COZE_HTTP_MAX_RESPONSE_BYTES);

    while (true) {
        /* Reserve 1 byte for the trailing NUL terminator. */
        size_t avail = capacity - written - 1;
        bool at_limit = (avail == 0 && written >= COZE_HTTP_MAX_RESPONSE_BYTES);
        if (avail == 0 && !at_limit) {
            size_t new_cap = capacity * 2;
            if (new_cap < capacity || new_cap > COZE_HTTP_MAX_RESPONSE_BYTES + 1) {
                new_cap = COZE_HTTP_MAX_RESPONSE_BYTES + 1;
            }
            char *grown = (char *)realloc(rsp_data.body, new_cap);
            ESP_GOTO_ON_FALSE(grown != NULL, ESP_ERR_NO_MEM, cleanup, TAG,
                              "Realloc failed: cannot grow response body to %zu bytes", new_cap);
            rsp_data.body = grown;
            capacity = new_cap;
            avail = capacity - written - 1;
        }

        char probe = 0;
        char *dst = at_limit ? &probe : (rsp_data.body + written);
        int to_read = at_limit ? 1 : ((avail > COZE_HTTP_READ_CHUNK) ? COZE_HTTP_READ_CHUNK : (int)avail);
        errno = 0;
        int rlen = esp_http_client_read(client, dst, to_read);
        if (rlen > 0) {
            if (at_limit) {
                ESP_LOGE(TAG, "HTTP response exceeds max size (%u bytes)",
                         (unsigned)COZE_HTTP_MAX_RESPONSE_BYTES);
                ret = ESP_ERR_INVALID_SIZE;
                goto cleanup;
            }
            written += (size_t)rlen;
            continue;
        }
        if (rlen == -ESP_ERR_HTTP_EAGAIN) {
            ESP_LOGE(TAG, "HTTP read timed out");
            ret = ESP_ERR_TIMEOUT;
            goto cleanup;
        }
        if (rlen < 0) {
            ESP_LOGE(TAG, "HTTP read failed (%d)", rlen);
            ret = ESP_FAIL;
            goto cleanup;
        }
        /* rlen == 0 */
        if (esp_http_client_is_complete_data_received(client)) {
            break;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            ESP_LOGE(TAG, "HTTP read timed out (errno=%d)", errno);
            ret = ESP_ERR_TIMEOUT;
            goto cleanup;
        }
        ESP_LOGE(TAG, "HTTP read ended with incomplete response (errno=%d)", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }

    rsp_data.body[written] = '\0';
    rsp_data.body_len = (int)written;
    rsp_data.status_code = esp_http_client_get_status_code(client);
    if (rsp_data.status_code < 200 || rsp_data.status_code >= 300) {
        /* Still ESP_OK: the body usually carries the server's error JSON. */
        ESP_LOGW(TAG, "HTTP status %d", rsp_data.status_code);
    }

    /* Transfer body ownership to the caller. */
    *response = rsp_data;
    rsp_data.body = NULL;

cleanup:
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    free(rsp_data.body);
    return ret;
}
