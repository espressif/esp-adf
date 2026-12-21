/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_service_mcp_origin.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Copy one request header into a heap buffer sized to the value
 *
 * @return
 *       - Header  value, or NULL when the header is absent or allocation fails
 *       - err     ESP_OK, ESP_ERR_NOT_FOUND, or ESP_ERR_NO_MEM
 */
static inline char *mcp_httpd_hdr_dup(httpd_req_t *req, const char *field, esp_err_t *err)
{
    size_t len = httpd_req_get_hdr_value_len(req, field);
    if (len == 0) {
        char empty[1];
        esp_err_t probe = httpd_req_get_hdr_value_str(req, field, empty, sizeof(empty));
        *err = probe;
        if (*err != ESP_OK) {
            return NULL;
        }
        char *empty_val = malloc(1);
        if (!empty_val) {
            *err = ESP_ERR_NO_MEM;
            return NULL;
        }
        empty_val[0] = '\0';
        return empty_val;
    }
    char *val = malloc(len + 1);
    if (!val) {
        *err = ESP_ERR_NO_MEM;
        return NULL;
    }
    *err = httpd_req_get_hdr_value_str(req, field, val, len + 1);
    if (*err != ESP_OK) {
        free(val);
        return NULL;
    }
    return val;
}

/* httpd_req_recv() timeouts tolerated while reading one body.
 * Each timeout is one httpd recv_wait_timeout (5 s by default), so a client
 * that sends nothing is dropped after ~15 s instead of blocking the single
 * httpd task forever. */
#define MCP_HTTPD_RECV_TIMEOUT_RETRIES  3

/* Wall-clock limit for reading one body, whatever the client sends. Progress
 * does not extend it: a client that dribbles one byte inside every recv
 * window would otherwise hold the httpd task for content_len recv timeouts.
 * It is checked after each httpd_req_recv() returns, so the task can be held
 * for the deadline plus one recv_wait_timeout (5 s by default) at most. */
#define MCP_HTTPD_RECV_BODY_TIMEOUT_MS  CONFIG_ESP_MCP_HTTPD_BODY_TIMEOUT_MS

#define MCP_HTTPD_AUTH_HDR_MAX    160
/* Longest auth_token that fits the header buffer after "Bearer " */
#define MCP_HTTPD_AUTH_TOKEN_MAX  (MCP_HTTPD_AUTH_HDR_MAX - sizeof("Bearer "))

/**
 * @brief  Check the Authorization header against a configured bearer token
 *
 *         The scheme name is matched case-insensitively (RFC 9110 §11.1),
 *         the token byte for byte.
 *
 * @return
 *       - true  when token is NULL/empty (auth disabled) or the request carries
 *               "Bearer <token>"
 */
static inline bool mcp_httpd_check_bearer(httpd_req_t *req, const char *token)
{
    if (!token || token[0] == '\0') {
        return true;
    }
    char hdr[MCP_HTTPD_AUTH_HDR_MAX];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    static const char prefix[] = "Bearer ";
    if (strncasecmp(hdr, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    const char *got = hdr + sizeof(prefix) - 1;
    size_t want_len = strlen(token);
    if (strlen(got) != want_len) {
        return false;
    }
    /* Constant-time compare so the token cannot be guessed byte by byte */
    unsigned diff = 0;
    for (size_t i = 0; i < want_len; i++) {
        diff |= (unsigned)(got[i] ^ token[i]);
    }
    return diff == 0;
}

/**
 * @brief  Require Content-Type: application/json (a missing header is rejected)
 *
 *         Only the media type is compared, case-insensitively, not any
 *         occurrence of the token: "application/json; charset=utf-8" is
 *         accepted, "application/jsonp" or a type that merely carries the
 *         token in a parameter is not.
 */
static inline bool mcp_httpd_content_type_is_json(httpd_req_t *req)
{
    char content_type[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK) {
        return false;
    }
    static const char json[] = "application/json";
    const char *p = content_type;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (strncasecmp(p, json, sizeof(json) - 1) != 0) {
        return false;
    }
    char next = p[sizeof(json) - 1];
    return next == '\0' || next == ';' || next == ' ' || next == '\t';
}

/**
 * @brief  Apply the Origin check and, when asked, the CORS headers
 *
 *         Origin and Host are read once. A missing Origin is allowed. A present
 *         Origin must match Host, or match allowed_origins when that list is set.
 *         Host may be an IP address or a name.
 *
 *         When the Origin is allowed and enable_cors is true, the request Origin
 *         is echoed. The response never uses `*`. httpd_resp_set_hdr() stores
 *         that pointer and does not copy it, so the returned buffer must stay
 *         alive until the response is sent. Free it after httpd_resp_send() or
 *         the first chunk.
 *
 * @param[out]  allowed  true when the request may be served
 *
 * @return
 *       - Heap  Origin to keep until the response is sent, or NULL
 */
static inline char *mcp_httpd_accept_origin(httpd_req_t *req, const char *allowed_origins, bool enable_cors,
                                            const char *allow_headers, bool *allowed)
{
    *allowed = false;
    esp_err_t origin_ret = ESP_OK;
    char *origin = mcp_httpd_hdr_dup(req, "Origin", &origin_ret);
    if (origin_ret == ESP_ERR_NOT_FOUND) {
        *allowed = mcp_origin_is_allowed(false, false, NULL, NULL, allowed_origins);
        return NULL;
    }
    if (origin_ret != ESP_OK || !origin) {
        ESP_LOGW("mcp_httpd", "Rejected request with unreadable Origin header (%s)", esp_err_to_name(origin_ret));
        free(origin);
        return NULL;
    }

    char *host = NULL;
    if (!allowed_origins || allowed_origins[0] == '\0') {
        esp_err_t host_ret = ESP_OK;
        host = mcp_httpd_hdr_dup(req, "Host", &host_ret);
        if (host_ret != ESP_OK) {
            free(host);
            host = NULL;
        }
    }

    bool ok = mcp_origin_is_allowed(true, true, origin, host, allowed_origins);
    free(host);
    if (!ok) {
        ESP_LOGW("mcp_httpd", "Rejected Origin %s", origin);
        free(origin);
        return NULL;
    }

    *allowed = true;
    if (!enable_cors || !allow_headers) {
        free(origin);
        return NULL;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", origin);
    httpd_resp_set_hdr(req, "Vary", "Origin");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", allow_headers);
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "86400");
    return origin;
}

/**
 * @brief  Check the request Origin against allowed_origins
 *
 * @return
 *       - true  when the request may be served
 */
static inline bool mcp_httpd_origin_allowed(httpd_req_t *req, const char *allowed_origins)
{
    bool allowed = false;
    free(mcp_httpd_accept_origin(req, allowed_origins, false, NULL, &allowed));
    return allowed;
}

/**
 * @brief  Reject a request that carries a body the handler never reads
 *
 *         When a handler returns ESP_OK, httpd purges the unread remainder of
 *         the body in httpd_req_delete() with only the per-read socket timeout
 *         as a bound, so a client that dribbles one byte per window holds the
 *         single httpd task for content_len windows. GET and OPTIONS have no
 *         body in MCP, so a request that announces one with Content-Length is
 *         answered with 400 and ESP_FAIL, which makes httpd close the socket
 *         instead of purging. A chunked body has no Content-Length: httpd
 *         neither reads nor purges it, so nothing is refused here (on ESP-IDF
 *         v6.2.0 and later, and on the release/v5.5 and release/v6.0 branches
 *         ahead of their next release, the parser answers any
 *         Transfer-Encoding request 501 before a handler runs).
 *
 * @return
 *       - true  when the request was rejected; the handler must return ESP_FAIL
 */
static inline bool mcp_httpd_reject_body(httpd_req_t *req)
{
    if (req->content_len == 0) {
        return false;
    }
    ESP_LOGW(
        "mcp_httpd", "Rejected a request that carries a %d byte body its handler never reads", (int)req->content_len);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, NULL, 0);
    return true;
}

/**
 * @brief  Read exactly req->content_len bytes into buf and NUL-terminate
 *
 * @param[in]   req       Request whose body is read
 * @param[out]  buf       Destination; must hold content_len + 1 bytes
 * @param[in]   buf_size  Capacity of buf in bytes
 *
 * @return
 *       - ESP_OK                Body fully read
 *       - ESP_ERR_INVALID_SIZE  buf_size <= req->content_len
 *       - ESP_ERR_TIMEOUT       MCP_HTTPD_RECV_TIMEOUT_RETRIES recv timeouts, or
 *                               MCP_HTTPD_RECV_BODY_TIMEOUT_MS elapsed before the body was complete
 *                               (detected after the read in progress returns, up to one recv timeout later)
 *       - ESP_FAIL  Socket error
 */
static inline esp_err_t mcp_httpd_recv_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (buf_size <= req->content_len) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t total = 0;
    size_t remaining = req->content_len;
    int timeouts = 0;
    int64_t deadline = esp_timer_get_time() + (int64_t)MCP_HTTPD_RECV_BODY_TIMEOUT_MS * 1000;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf + total, remaining);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts >= MCP_HTTPD_RECV_TIMEOUT_RETRIES) {
                return ESP_ERR_TIMEOUT;
            }
        } else if (n <= 0) {
            return ESP_FAIL;
        } else {
            total += (size_t)n;
            remaining -= (size_t)n;
        }
        if (remaining > 0 && esp_timer_get_time() >= deadline) {
            return ESP_ERR_TIMEOUT;
        }
    }
    buf[total] = '\0';
    return ESP_OK;
}

#ifdef __cplusplus
}
#endif  /* __cplusplus */
