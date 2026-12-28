/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Browser Origin check for the MCP HTTP, SSE and WebSocket transports
 *
 *         A browser sets Origin itself; page script cannot change it. A
 *         non-browser client can send any Origin, so this check is not
 *         authentication. Use auth_token when the network is not trusted.
 *
 *         Policy:
 *         - No Origin header: accepted. Native MCP clients do not send one.
 *         - Origin present but unreadable: rejected.
 *         - allowed_origins is "*": any Origin is accepted.
 *         - allowed_origins lists this Origin (comma-separated, case-insensitive): accepted.
 *         - allowed_origins is NULL or empty: accepted only when the Origin
 *           host and port equal the Host header. An omitted port is 80 for
 *           http and 443 for https. Host may be an IP address or a name.
 *
 *         Set allowed_origins only when a browser page is served from another
 *         origin.
 */

static inline const char *mcp_origin_skip_space(const char *s)
{
    while (s && (*s == ' ' || *s == '\t')) {
        s++;
    }
    return s;
}

static inline bool mcp_origin_token_equal(const char *token, size_t token_len, const char *want)
{
    size_t want_len = strlen(want);
    return token_len == want_len && strncasecmp(token, want, token_len) == 0;
}

static inline bool mcp_origin_is_reg_name_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_';
}

static inline bool mcp_origin_is_ipv6_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
           c == ':' || c == '.';
}

static inline bool mcp_origin_parse_port(const char *s, size_t len)
{
    if (len == 0 || len > 5) {
        return false;
    }
    unsigned port = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        port = port * 10u + (unsigned)(s[i] - '0');
    }
    return port >= 1 && port <= 65535;
}

static inline bool mcp_origin_parse_authority(const char *authority, size_t authority_len,
                                              const char **host, size_t *host_len,
                                              const char **port, size_t *port_len)
{
    if (!authority || authority_len == 0 || !host || !host_len || !port || !port_len) {
        return false;
    }
    *host = authority;
    *port = NULL;
    *port_len = 0;

    size_t i = 0;
    if (authority[0] == '[') {
        bool saw_colon = false;
        i = 1;
        while (i < authority_len && authority[i] != ']') {
            if (!mcp_origin_is_ipv6_char(authority[i])) {
                return false;
            }
            if (authority[i] == ':') {
                saw_colon = true;
            }
            i++;
        }
        if (!saw_colon || i >= authority_len || authority[i] != ']' || i == 1) {
            return false;
        }
        i++;
        *host_len = i;
    } else {
        while (i < authority_len && authority[i] != ':') {
            if (!mcp_origin_is_reg_name_char(authority[i])) {
                return false;
            }
            i++;
        }
        if (i == 0) {
            return false;
        }
        *host_len = i;
    }

    if (i == authority_len) {
        return true;
    }
    if (authority[i] != ':' || i + 1 >= authority_len) {
        return false;
    }
    *port = authority + i + 1;
    *port_len = authority_len - i - 1;
    return mcp_origin_parse_port(*port, *port_len);
}

static inline bool mcp_origin_slice_equal(const char *a, size_t a_len, const char *b, size_t b_len)
{
    return a_len == b_len && (a_len == 0 || strncasecmp(a, b, a_len) == 0);
}

/* An omitted port is the scheme default: browsers drop :80 and :443. */
static inline unsigned mcp_origin_port_number(const char *port, size_t port_len, unsigned omitted)
{
    if (!port || port_len == 0) {
        return omitted;
    }
    unsigned value = 0;
    for (size_t i = 0; i < port_len; i++) {
        value = value * 10u + (unsigned)(port[i] - '0');
    }
    return value;
}

static inline bool mcp_origin_matches_host(const char *origin, const char *host)
{
    if (!origin || !host || host[0] == '\0') {
        return false;
    }

    const char *authority = NULL;
    unsigned omitted_port = 80;
    if (strncasecmp(origin, "http://", 7) == 0) {
        authority = origin + 7;
    } else if (strncasecmp(origin, "https://", 8) == 0) {
        authority = origin + 8;
        omitted_port = 443;
    } else {
        return false;
    }

    size_t authority_len = strlen(authority);
    if (authority_len == 0) {
        return false;
    }

    const char *origin_host = NULL;
    const char *origin_port = NULL;
    size_t origin_host_len = 0;
    size_t origin_port_len = 0;
    const char *req_host = NULL;
    const char *req_port = NULL;
    size_t req_host_len = 0;
    size_t req_port_len = 0;
    if (!mcp_origin_parse_authority(authority, authority_len, &origin_host, &origin_host_len,
                                    &origin_port, &origin_port_len) ||
        !mcp_origin_parse_authority(host, strlen(host), &req_host, &req_host_len,
                                    &req_port, &req_port_len)) {
        return false;
    }
    return mcp_origin_slice_equal(origin_host, origin_host_len, req_host, req_host_len) &&
           mcp_origin_port_number(origin_port, origin_port_len, omitted_port) ==
               mcp_origin_port_number(req_port, req_port_len, omitted_port);
}

static inline bool mcp_origin_listed(const char *origin, const char *allowed_origins)
{
    if (!origin || !allowed_origins) {
        return false;
    }
    const char *p = allowed_origins;
    while (*p) {
        p = mcp_origin_skip_space(p);
        const char *start = p;
        while (*p && *p != ',') {
            p++;
        }
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) {
            end--;
        }
        size_t len = (size_t)(end - start);
        if (len == 1 && start[0] == '*') {
            return true;
        }
        if (mcp_origin_token_equal(start, len, origin)) {
            return true;
        }
        if (*p == ',') {
            p++;
        }
    }
    return false;
}

/**
 * @param  origin_present   false when the request has no Origin header
 * @param  origin_readable  false when Origin is present but could not be read
 * @param  origin           Origin value; ignored when origin_present is false
 * @param  host             Host header value, or NULL when it could not be read
 * @param  allowed_origins  config list; NULL or empty means same-origin only
 */
static inline bool mcp_origin_is_allowed(bool origin_present, bool origin_readable, const char *origin,
                                         const char *host, const char *allowed_origins)
{
    if (!origin_present) {
        return true;
    }
    if (!origin_readable || !origin || origin[0] == '\0') {
        return false;
    }
    if (allowed_origins && allowed_origins[0] != '\0') {
        return mcp_origin_listed(origin, allowed_origins);
    }
    return mcp_origin_matches_host(origin, host);
}

#ifdef __cplusplus
}
#endif  /* __cplusplus */
