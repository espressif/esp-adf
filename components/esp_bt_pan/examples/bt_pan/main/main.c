/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <string.h>
#if CONFIG_EXAMPLE_PANU_PEER_NAP
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nvs_flash.h"

#include "esp_bt_hub.h"
#include "esp_bt_hub_classic.h"
#include "esp_bt_pan.h"
#include "esp_event.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_netif.h"
#if CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_WIFI
#include "esp_wifi.h"
#elif CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_ETHERNET
#include "esp_eth.h"

#include "eth_phy.h"
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_WIFI */
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "ping/ping_sock.h"
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */

#define APP_HUB_CLIENT_NAME  "bt_pan_example"
#define EXAMPLE_ADDR_FMT     "%02x:%02x:%02x:%02x:%02x:%02x"
#define EXAMPLE_ADDR(addr)   (addr)[0], (addr)[1], (addr)[2], (addr)[3], (addr)[4], (addr)[5]

#if CONFIG_EXAMPLE_PAN_ROLE_PANU
#define EXAMPLE_BT_DEVICE_NAME       CONFIG_EXAMPLE_BT_DEVICE_NAME_PANU
#define EXAMPLE_PANU_RETRY_DELAY_MS  2000
#define EXAMPLE_PANU_SEARCH_STACK    4096
#define EXAMPLE_PANU_SEARCH_PRIO     5
#if CONFIG_EXAMPLE_PANU_PEER_NAP
#define EXAMPLE_PEER_DEVICE_NAME  CONFIG_EXAMPLE_PEER_DEVICE_NAME_NAP
#else
#define EXAMPLE_PEER_DEVICE_NAME  CONFIG_EXAMPLE_PEER_DEVICE_NAME_GN
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
#elif CONFIG_EXAMPLE_PAN_ROLE_NAP
#define EXAMPLE_BT_DEVICE_NAME  CONFIG_EXAMPLE_BT_DEVICE_NAME_NAP
#else
#define EXAMPLE_BT_DEVICE_NAME  CONFIG_EXAMPLE_BT_DEVICE_NAME_GN
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */

static const char *TAG = "BT_PAN_EXAMPLE";
static esp_bt_pan_netif_lease_t s_pan_lease;
static esp_netif_t *s_pan_netif;

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data);

#if CONFIG_EXAMPLE_PAN_ROLE_PANU
/**
 * @brief  PANU ICMP verification phase after DHCP
 */
typedef enum {
    EXAMPLE_PING_IDLE = 0,  /*!< No ping session */
    EXAMPLE_PING_HUB,       /*!< Pinging the PAN DHCP gateway */
} example_ping_phase_t;

static esp_ping_handle_t s_ping;
static portMUX_TYPE s_ping_lock = portMUX_INITIALIZER_UNLOCKED;
static example_ping_phase_t s_ping_phase;
static esp_ip4_addr_t s_hub_gw;
static bool s_run_speedtest;

static void example_ping_start(const esp_ip4_addr_t *target, example_ping_phase_t phase);

#if CONFIG_EXAMPLE_PANU_PEER_NAP
#define EXAMPLE_SPEEDTEST_STACK         8192
#define EXAMPLE_SPEEDTEST_PRIO          5
#define EXAMPLE_SPEEDTEST_HOST_MAX      128
#define EXAMPLE_SPEEDTEST_PATH_MAX      256
#define EXAMPLE_SPEEDTEST_HDR_MAX       4096
#define EXAMPLE_SPEEDTEST_RX            1024
#define EXAMPLE_SPEEDTEST_CONNECT_S     10
#define EXAMPLE_SPEEDTEST_TOTAL_MS      60000
#define EXAMPLE_SPEEDTEST_IO_TIMEOUT_S  1
#define EXAMPLE_SPEEDTEST_USER_AGENT    "esp-bt-pan"

static volatile uint32_t s_net_epoch;
static volatile bool s_speedtest_stop;
static volatile bool s_speedtest_busy;

static uint32_t example_elapsed_ms(const struct timeval *start, const struct timeval *now)
{
    int64_t ms = (int64_t)(now->tv_sec - start->tv_sec) * 1000 + (int64_t)(now->tv_usec - start->tv_usec) / 1000;
    if (ms <= 0) {
        return 0;
    }
    return (uint32_t)ms;
}

static bool example_speedtest_parse_url(const char *url, char *host, size_t host_cap, char *path, size_t path_cap,
                                        uint16_t *port)
{
    const char *p = url;
    if (strncasecmp(p, "http://", 7) != 0) {
        return false;
    }
    p += 7;

    const char *host_begin = p;
    while (*p != '\0' && *p != '/' && *p != ':' && *p != '?' && *p != '#') {
        if (*p == '@' || *p == ' ' || *p == '\\') {
            return false;
        }
        p++;
    }
    size_t host_len = (size_t)(p - host_begin);
    if (host_len == 0 || host_len >= host_cap) {
        return false;
    }
    memcpy(host, host_begin, host_len);
    host[host_len] = '\0';

    *port = 80;
    if (*p == ':') {
        p++;
        if (*p < '0' || *p > '9') {
            return false;
        }
        unsigned port_val = 0;
        while (*p >= '0' && *p <= '9') {
            port_val = port_val * 10U + (unsigned)(*p - '0');
            if (port_val > 65535U) {
                return false;
            }
            p++;
        }
        if (port_val == 0) {
            return false;
        }
        *port = (uint16_t)port_val;
    }

    if (*p == '\0') {
        if (path_cap < 2) {
            return false;
        }
        path[0] = '/';
        path[1] = '\0';
        return true;
    }
    if (*p != '/') {
        return false;
    }
    size_t path_len = strlen(p);
    if (path_len >= path_cap) {
        return false;
    }
    memcpy(path, p, path_len + 1);
    return true;
}

static bool example_speedtest_stopping(uint32_t epoch)
{
    return s_speedtest_stop || epoch != s_net_epoch;
}

static const char *example_hdr_end(const char *buf, size_t len)
{
    if (len < 4) {
        return NULL;
    }
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static int example_http_status(const char *hdr, size_t len)
{
    const char *sp = memchr(hdr, ' ', len);
    if (sp == NULL) {
        return -1;
    }
    size_t idx = (size_t)(sp - hdr) + 1;
    if (idx + 3 > len) {
        return -1;
    }
    if (hdr[idx] < '0' || hdr[idx] > '9' || hdr[idx + 1] < '0' || hdr[idx + 1] > '9' ||
        hdr[idx + 2] < '0' || hdr[idx + 2] > '9') {
        return -1;
    }
    return (hdr[idx] - '0') * 100 + (hdr[idx + 1] - '0') * 10 + (hdr[idx + 2] - '0');
}

static int example_http_content_length(const char *hdr, size_t len)
{
    const char *p = hdr;
    const char *end = hdr + len;
    const char *key = "Content-Length:";
    size_t key_len = strlen(key);

    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        size_t line_len = eol != NULL ? (size_t)(eol - p) : (size_t)(end - p);
        if (line_len > 0 && p[line_len - 1] == '\r') {
            line_len--;
        }
        if (line_len > key_len && strncasecmp(p, key, key_len) == 0) {
            size_t i = key_len;
            while (i < line_len && (p[i] == ' ' || p[i] == '\t')) {
                i++;
            }
            if (i >= line_len || p[i] < '0' || p[i] > '9') {
                return -1;
            }
            unsigned long value = 0;
            for (; i < line_len && p[i] >= '0' && p[i] <= '9'; i++) {
                value = value * 10UL + (unsigned long)(p[i] - '0');
                if (value > 0x7fffffffUL) {
                    return -1;
                }
            }
            return (int)value;
        }
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }
    return -1;
}

static void example_speedtest_log(uint32_t bytes, uint32_t elapsed_ms, uint32_t connect_ms, bool timed_out)
{
    if (elapsed_ms == 0) {
        elapsed_ms = 1;
    }
    uint64_t kbit_s = ((uint64_t)bytes * 8ULL) / elapsed_ms;
    if (timed_out) {
        ESP_LOGW(TAG, "Internet speed test timed out: %" PRIu32 " bytes in %" PRIu32 " ms (%" PRIu64 " kbit/s)",
                 bytes, elapsed_ms, kbit_s);
        return;
    }
    ESP_LOGI(TAG, "Internet speed: %" PRIu32 " bytes in %" PRIu32 " ms (%" PRIu64 " kbit/s), connect %" PRIu32 " ms",
             bytes, elapsed_ms, kbit_s, connect_ms);
}

static int example_speedtest_connect(int sock, const struct sockaddr *addr, socklen_t addrlen, uint32_t epoch)
{
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        ESP_LOGW(TAG, "Internet speed test failed: non-blocking errno %d", errno);
        return -1;
    }

    int rc = connect(sock, addr, addrlen);
    if (rc < 0 && errno != EINPROGRESS) {
        ESP_LOGW(TAG, "Internet speed test failed: connect errno %d", errno);
        return -1;
    }
    if (rc < 0) {
        int waited_s = 0;
        while (waited_s < EXAMPLE_SPEEDTEST_CONNECT_S) {
            if (example_speedtest_stopping(epoch)) {
                ESP_LOGW(TAG, "Internet speed test stopped");
                return -1;
            }
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(sock, &wfds);
            struct timeval tv = {
                .tv_sec = 1,
                .tv_usec = 0,
            };
            rc = select(sock + 1, NULL, &wfds, NULL, &tv);
            if (rc > 0) {
                break;
            }
            if (rc < 0 && errno != EINTR) {
                ESP_LOGW(TAG, "Internet speed test failed: connect select errno %d", errno);
                return -1;
            }
            if (rc == 0) {
                waited_s++;
            }
        }
        if (rc <= 0) {
            ESP_LOGW(TAG, "Internet speed test failed: connect timeout");
            return -1;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            ESP_LOGW(TAG, "Internet speed test failed: connect errno %d", so_err != 0 ? so_err : errno);
            return -1;
        }
    }

    if (fcntl(sock, F_SETFL, flags) < 0) {
        ESP_LOGW(TAG, "Internet speed test failed: blocking errno %d", errno);
        return -1;
    }
    return 0;
}

static int example_speedtest_send_all(int sock, const char *data, size_t len, uint32_t epoch)
{
    size_t off = 0;
    int waits = 0;
    while (off < len) {
        if (example_speedtest_stopping(epoch)) {
            ESP_LOGW(TAG, "Internet speed test stopped");
            return -1;
        }
        int n = send(sock, data + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
                if (++waits > EXAMPLE_SPEEDTEST_CONNECT_S) {
                    ESP_LOGW(TAG, "Internet speed test failed: send timeout");
                    return -1;
                }
                continue;
            }
            ESP_LOGW(TAG, "Internet speed test failed: send errno %d", errno);
            return -1;
        }
        if (n == 0) {
            ESP_LOGW(TAG, "Internet speed test failed: send returned 0");
            return -1;
        }
        waits = 0;
        off += (size_t)n;
    }
    return 0;
}

static void example_speedtest_task(void *arg)
{
    uint32_t epoch = (uint32_t)(uintptr_t)arg;
    char host[EXAMPLE_SPEEDTEST_HOST_MAX];
    char path[EXAMPLE_SPEEDTEST_PATH_MAX];
    char rx[EXAMPLE_SPEEDTEST_RX];
    char *req = NULL;
    char *hdr = NULL;
    struct addrinfo *res = NULL;
    int sock = -1;
    uint16_t port = 80;
    uint32_t connect_ms = 0;
    uint32_t body = 0;
    uint32_t limit = CONFIG_EXAMPLE_SPEEDTEST_MAX_BYTES;
    bool hdr_done = false;
    bool timed_out = false;
    int http_status = -1;

    if (example_speedtest_stopping(epoch)) {
        goto done;
    }
    ESP_LOGI(TAG, "Internet speed test %s", CONFIG_EXAMPLE_SPEEDTEST_URL);
    if (strncasecmp(CONFIG_EXAMPLE_SPEEDTEST_URL, "https://", 8) == 0) {
        ESP_LOGW(TAG, "Internet speed test failed: HTTPS is not supported");
        goto done;
    }
    if (!example_speedtest_parse_url(CONFIG_EXAMPLE_SPEEDTEST_URL, host, sizeof(host), path, sizeof(path), &port)) {
        ESP_LOGW(TAG, "Internet speed test failed: unsupported URL");
        goto done;
    }
    if (example_speedtest_stopping(epoch)) {
        ESP_LOGW(TAG, "Internet speed test stopped");
        goto done;
    }

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || res == NULL || res->ai_addr == NULL || res->ai_family != AF_INET) {
        ESP_LOGW(TAG, "Internet speed test failed: DNS error %d", gai);
        if (res != NULL) {
            freeaddrinfo(res);
            res = NULL;
        }
        goto done;
    }
    if (example_speedtest_stopping(epoch)) {
        ESP_LOGW(TAG, "Internet speed test stopped");
        goto done;
    }

    esp_netif_ip_info_t local_ip = {0};
    if (s_pan_netif == NULL || esp_netif_get_ip_info(s_pan_netif, &local_ip) != ESP_OK || local_ip.ip.addr == 0) {
        ESP_LOGW(TAG, "Internet speed test failed: PAN address unavailable");
        goto done;
    }

    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        ESP_LOGW(TAG, "Internet speed test failed: socket errno %d", errno);
        goto done;
    }
    struct sockaddr_in local_addr = {0};
    local_addr.sin_family = AF_INET;
    local_addr.sin_addr.s_addr = local_ip.ip.addr;
    if (bind(sock, (const struct sockaddr *)&local_addr, sizeof(local_addr)) != 0) {
        ESP_LOGW(TAG, "Internet speed test failed: bind errno %d", errno);
        goto done;
    }

    struct timeval t_conn_start;
    struct timeval t_conn_done;
    gettimeofday(&t_conn_start, NULL);
    if (example_speedtest_connect(sock, res->ai_addr, res->ai_addrlen, epoch) != 0) {
        goto done;  /* helper already logged */
    }
    gettimeofday(&t_conn_done, NULL);
    connect_ms = example_elapsed_ms(&t_conn_start, &t_conn_done);

    const struct sockaddr_in *peer = (const struct sockaddr_in *)res->ai_addr;
    esp_ip4_addr_t peer_ip = {.addr = peer->sin_addr.s_addr};
    ESP_LOGI(TAG, "Internet speed test connected to " IPSTR ":%u in %" PRIu32 " ms", IP2STR(&peer_ip),
             (unsigned)port, connect_ms);

    struct timeval io_tv = {
        .tv_sec = EXAMPLE_SPEEDTEST_IO_TIMEOUT_S,
        .tv_usec = 0,
    };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv)) != 0 ||
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv)) != 0) {
        ESP_LOGW(TAG, "Internet speed test failed: set timeout errno %d", errno);
        goto done;
    }

    char host_hdr[EXAMPLE_SPEEDTEST_HOST_MAX + 8];
    if (port == 80) {
        snprintf(host_hdr, sizeof(host_hdr), "%s", host);
    } else {
        snprintf(host_hdr, sizeof(host_hdr), "%s:%u", host, (unsigned)port);
    }
    size_t req_cap = strlen(path) + strlen(host_hdr) + strlen(EXAMPLE_SPEEDTEST_USER_AGENT) + 80;
    req = malloc(req_cap);
    if (req == NULL) {
        ESP_LOGW(TAG, "Internet speed test failed: no memory");
        goto done;
    }
    int req_len = snprintf(req, req_cap,
                           "GET %s HTTP/1.0\r\n"
                           "Host: %s\r\n"
                           "User-Agent: %s\r\n"
                           "Connection: close\r\n"
                           "\r\n",
                           path, host_hdr, EXAMPLE_SPEEDTEST_USER_AGENT);
    if (req_len < 0 || (size_t)req_len >= req_cap ||
        example_speedtest_send_all(sock, req, (size_t)req_len, epoch) != 0) {
        if (req_len < 0 || (size_t)req_len >= req_cap) {
            ESP_LOGW(TAG, "Internet speed test failed: request too long");
        }
        goto done;
    }
    free(req);
    req = NULL;

    hdr = malloc(EXAMPLE_SPEEDTEST_HDR_MAX);
    if (hdr == NULL) {
        ESP_LOGW(TAG, "Internet speed test failed: no memory");
        goto done;
    }

    struct timeval t_req;
    gettimeofday(&t_req, NULL);
    size_t hdr_len = 0;
    while (body < limit) {
        struct timeval now;
        gettimeofday(&now, NULL);
        if (example_elapsed_ms(&t_req, &now) > EXAMPLE_SPEEDTEST_TOTAL_MS) {
            timed_out = true;
            break;
        }
        if (example_speedtest_stopping(epoch)) {
            ESP_LOGW(TAG, "Internet speed test stopped");
            goto done;
        }

        if (!hdr_done) {
            if (hdr_len >= EXAMPLE_SPEEDTEST_HDR_MAX) {
                ESP_LOGW(TAG, "Internet speed test failed: HTTP header too large");
                goto done;
            }
            int n = recv(sock, hdr + hdr_len, EXAMPLE_SPEEDTEST_HDR_MAX - hdr_len, 0);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
                    continue;
                }
                ESP_LOGW(TAG, "Internet speed test failed: recv errno %d", errno);
                goto done;
            }
            if (n == 0) {
                ESP_LOGW(TAG, "Internet speed test failed: connection closed before HTTP headers");
                goto done;
            }
            hdr_len += (size_t)n;
            const char *end = example_hdr_end(hdr, hdr_len);
            if (end == NULL) {
                continue;
            }
            size_t header_size = (size_t)(end - hdr) + 4;
            http_status = example_http_status(hdr, header_size);
            if (http_status != 200) {
                if (http_status < 0) {
                    ESP_LOGW(TAG, "Internet speed test failed: bad HTTP status");
                } else {
                    ESP_LOGW(TAG, "Internet speed test failed: HTTP %d", http_status);
                }
                goto done;
            }
            int content_length = example_http_content_length(hdr, header_size);
            if (content_length >= 0 && (uint32_t)content_length < limit) {
                limit = (uint32_t)content_length;
            }
            uint32_t already = (uint32_t)(hdr_len - header_size);
            body = already > limit ? limit : already;
            hdr_done = true;
            continue;
        }

        int n = recv(sock, rx, sizeof(rx), 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
                continue;
            }
            ESP_LOGW(TAG, "Internet speed test failed: recv errno %d", errno);
            goto done;
        }
        if (n == 0) {
            break;
        }
        uint32_t room = limit - body;
        uint32_t take = (uint32_t)n;
        body += take > room ? room : take;
    }

    struct timeval t_end;
    gettimeofday(&t_end, NULL);
    uint32_t elapsed_ms = example_elapsed_ms(&t_req, &t_end);
    if (timed_out) {
        if (body > 0) {
            example_speedtest_log(body, elapsed_ms, connect_ms, true);
        } else {
            ESP_LOGW(TAG, "Internet speed test failed: timeout");
        }
        goto done;
    }
    if (!hdr_done || http_status != 200 || body == 0) {
        ESP_LOGW(TAG, "Internet speed test failed: empty body");
        goto done;
    }
    example_speedtest_log(body, elapsed_ms, connect_ms, false);

done:
    free(req);
    free(hdr);
    if (sock >= 0) {
        close(sock);
    }
    if (res != NULL) {
        freeaddrinfo(res);
    }
    portENTER_CRITICAL(&s_ping_lock);
    s_speedtest_busy = false;
    portEXIT_CRITICAL(&s_ping_lock);
    vTaskDelete(NULL);
}

static void example_speedtest_abort(void)
{
    s_speedtest_stop = true;
}

static void example_speedtest_start(uint32_t expected_epoch)
{
    if (CONFIG_EXAMPLE_SPEEDTEST_URL[0] == '\0') {
        return;
    }
    bool claimed = false;
    portENTER_CRITICAL(&s_ping_lock);
    if (!s_speedtest_busy && s_run_speedtest && expected_epoch == s_net_epoch) {
        s_run_speedtest = false;
        s_speedtest_stop = false;
        s_speedtest_busy = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_ping_lock);
    if (!claimed) {
        return;
    }
    if (xTaskCreate(example_speedtest_task, "pan_spd", EXAMPLE_SPEEDTEST_STACK,
                    (void *)(uintptr_t)expected_epoch, EXAMPLE_SPEEDTEST_PRIO, NULL) != pdPASS) {
        portENTER_CRITICAL(&s_ping_lock);
        s_speedtest_busy = false;
        portEXIT_CRITICAL(&s_ping_lock);
        ESP_LOGE(TAG, "Create Internet speed test task failed");
    }
}
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */

static void example_ping_stop(void)
{
    esp_ping_handle_t hdl;

    portENTER_CRITICAL(&s_ping_lock);
    hdl = s_ping;
    s_ping = NULL;
    s_ping_phase = EXAMPLE_PING_IDLE;
    portEXIT_CRITICAL(&s_ping_lock);
    if (hdl == NULL) {
        return;
    }
    esp_ping_stop(hdl);
    esp_ping_delete_session(hdl);
}

static void example_ping_on_success(esp_ping_handle_t hdl, void *args)
{
    uint8_t ttl = 0;
    uint16_t seqno = 0;
    uint32_t elapsed = 0;
    uint32_t recv_len = 0;
    ip_addr_t target_addr = {0};
    bool active;

    (void)args;
    portENTER_CRITICAL(&s_ping_lock);
    active = (s_ping == hdl);
    portEXIT_CRITICAL(&s_ping_lock);
    if (!active) {
        return;
    }
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    esp_ping_get_profile(hdl, ESP_PING_PROF_SIZE, &recv_len, sizeof(recv_len));
    esp_ping_get_profile(hdl, ESP_PING_PROF_TIMEGAP, &elapsed, sizeof(elapsed));
    ESP_LOGI(TAG, "%" PRIu32 " bytes from %s icmp_seq=%u ttl=%u time=%" PRIu32 " ms", recv_len,
             ipaddr_ntoa(&target_addr), seqno, ttl, elapsed);
}

static void example_ping_on_timeout(esp_ping_handle_t hdl, void *args)
{
    uint16_t seqno = 0;
    ip_addr_t target_addr = {0};

    (void)args;
    esp_ping_get_profile(hdl, ESP_PING_PROF_SEQNO, &seqno, sizeof(seqno));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    ESP_LOGW(TAG, "From %s icmp_seq=%u timeout", ipaddr_ntoa(&target_addr), seqno);
}

static void example_ping_on_end(esp_ping_handle_t hdl, void *args)
{
    uint32_t transmitted = 0;
    uint32_t received = 0;
    uint32_t total_time_ms = 0;
    ip_addr_t target_addr = {0};
    example_ping_phase_t finished;
    bool claimed;
#if CONFIG_EXAMPLE_PANU_PEER_NAP
    uint32_t epoch = (uint32_t)(uintptr_t)args;
#else
    (void)args;
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */

    portENTER_CRITICAL(&s_ping_lock);
    claimed = (s_ping == hdl);
    if (claimed) {
        finished = s_ping_phase;
        s_ping = NULL;
        s_ping_phase = EXAMPLE_PING_IDLE;
    } else {
        finished = EXAMPLE_PING_IDLE;
    }
    portEXIT_CRITICAL(&s_ping_lock);

    esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &transmitted, sizeof(transmitted));
    esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));
    esp_ping_get_profile(hdl, ESP_PING_PROF_IPADDR, &target_addr, sizeof(target_addr));
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &total_time_ms, sizeof(total_time_ms));
    ESP_LOGI(TAG, "Ping %s: %" PRIu32 " transmitted, %" PRIu32 " received, time %" PRIu32 " ms",
             ipaddr_ntoa(&target_addr), transmitted, received, total_time_ms);

    if (claimed) {
        esp_ping_delete_session(hdl);
    }

    if (finished == EXAMPLE_PING_HUB) {
        if (received == 0) {
            ESP_LOGW(TAG, "PAN hub unreachable");
        } else {
            ESP_LOGI(TAG, "PAN hub reachable");
#if CONFIG_EXAMPLE_PANU_PEER_NAP
            example_speedtest_start(epoch);
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
        }
    }
}

static void example_ping_start(const esp_ip4_addr_t *target, example_ping_phase_t phase)
{
    bool session_active;

    if (target == NULL || target->addr == 0 || s_pan_netif == NULL) {
        ESP_LOGW(TAG, "Skip ping: no target or PAN netif");
        return;
    }
    portENTER_CRITICAL(&s_ping_lock);
    session_active = (s_ping != NULL);
    portEXIT_CRITICAL(&s_ping_lock);
    if (session_active) {
        example_ping_stop();
    }

    ip_addr_t target_addr = {0};
    target_addr.type = IPADDR_TYPE_V4;
    target_addr.u_addr.ip4.addr = target->addr;

    esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
    config.target_addr = target_addr;
    config.count = CONFIG_EXAMPLE_PING_COUNT;
    config.timeout_ms = CONFIG_EXAMPLE_PING_TIMEOUT_MS;
    config.interface = esp_netif_get_netif_impl_index(s_pan_netif);

    esp_ping_callbacks_t cbs = {
        .on_ping_success = example_ping_on_success,
        .on_ping_timeout = example_ping_on_timeout,
        .on_ping_end = example_ping_on_end,
#if CONFIG_EXAMPLE_PANU_PEER_NAP
        .cb_args = (void *)(uintptr_t)s_net_epoch,
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
    };

    esp_ping_handle_t ping = NULL;
    esp_err_t err = esp_ping_new_session(&config, &cbs, &ping);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Create ping session failed: %s", esp_err_to_name(err));
        return;
    }
    portENTER_CRITICAL(&s_ping_lock);
    s_ping = ping;
    s_ping_phase = phase;
    portEXIT_CRITICAL(&s_ping_lock);
    ESP_LOGI(TAG, "Start ping " IPSTR " (%u packets)", IP2STR(target), (unsigned)config.count);
    err = esp_ping_start(ping);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Start ping failed: %s", esp_err_to_name(err));
        example_ping_stop();
    }
}
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */

#if CONFIG_EXAMPLE_PAN_ROLE_NAP
static esp_netif_t *s_uplink_netif;

#if CONFIG_EXAMPLE_UPLINK_WIFI
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == WIFI_EVENT && (event_id == WIFI_EVENT_STA_START || event_id == WIFI_EVENT_STA_DISCONNECTED)) {
        esp_wifi_connect();
    }
}

static esp_err_t start_wifi_uplink(void)
{
    s_uplink_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init));

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, CONFIG_EXAMPLE_WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, CONFIG_EXAMPLE_WIFI_PASSWORD, sizeof(wifi_config.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    return ESP_OK;
}
#elif CONFIG_EXAMPLE_UPLINK_ETHERNET

static void eth_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != ETH_EVENT || event_data == NULL) {
        return;
    }
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;

    switch (event_id) {
        case ETHERNET_EVENT_CONNECTED: {
            eth_speed_t speed = ETH_SPEED_10M;
            eth_duplex_t duplex = ETH_DUPLEX_HALF;

            esp_eth_ioctl(eth_handle, ETH_CMD_G_SPEED, &speed);
            esp_eth_ioctl(eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
            ESP_LOGI(TAG, "Ethernet link up: %u Mbps %s duplex",
                     speed == ETH_SPEED_10M ? 10U : speed == ETH_SPEED_100M ? 100U : 1000U,
                     duplex == ETH_DUPLEX_FULL ? "full" : "half");
            break;
        }
        case ETHERNET_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Ethernet link down");
            break;
        default:
            break;
    }
}

static esp_err_t start_eth_uplink(void)
{
    esp_netif_t *netif = NULL;
    esp_eth_mac_t *mac = NULL;
    esp_eth_phy_t *phy = NULL;
    esp_eth_handle_t eth_handle = NULL;
    esp_eth_netif_glue_handle_t netif_glue = NULL;
    esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    eth_esp32_emac_config_t emac_config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    esp_eth_config_t eth_config = {0};
    bool driver_installed = false;
    bool handler_registered = false;
    bool start_attempted = false;
    esp_err_t err = ESP_OK;

    netif = esp_netif_new(&netif_config);
    if (netif == NULL) {
        ESP_LOGE(TAG, "Create Ethernet netif failed");
        err = ESP_FAIL;
        goto fail;
    }

    emac_config.smi_gpio.mdc_num = CONFIG_EXAMPLE_ETH_MDC_GPIO;
    emac_config.smi_gpio.mdio_num = CONFIG_EXAMPLE_ETH_MDIO_GPIO;
    emac_config.interface = EMAC_DATA_INTERFACE_RGMII;
    emac_config.clock_config.rgmii.clock_rx_gpio = CONFIG_EXAMPLE_ETH_RGMII_RX_CLK_GPIO;
    emac_config.clock_config.rgmii.clock_tx_gpio = CONFIG_EXAMPLE_ETH_RGMII_TX_CLK_GPIO;
    emac_config.clock_config.rgmii.clock_phy_ref_gpio = CONFIG_EXAMPLE_ETH_RGMII_PHY_REF_CLK_GPIO;
    emac_config.emac_dataif_gpio.rgmii.tx_ctl_num = CONFIG_EXAMPLE_ETH_RGMII_TX_CTL_GPIO;
    emac_config.emac_dataif_gpio.rgmii.txd0_num = CONFIG_EXAMPLE_ETH_RGMII_TXD0_GPIO;
    emac_config.emac_dataif_gpio.rgmii.txd1_num = CONFIG_EXAMPLE_ETH_RGMII_TXD1_GPIO;
    emac_config.emac_dataif_gpio.rgmii.txd2_num = CONFIG_EXAMPLE_ETH_RGMII_TXD2_GPIO;
    emac_config.emac_dataif_gpio.rgmii.txd3_num = CONFIG_EXAMPLE_ETH_RGMII_TXD3_GPIO;
    emac_config.emac_dataif_gpio.rgmii.rx_ctl_num = CONFIG_EXAMPLE_ETH_RGMII_RX_CTL_GPIO;
    emac_config.emac_dataif_gpio.rgmii.rxd0_num = CONFIG_EXAMPLE_ETH_RGMII_RXD0_GPIO;
    emac_config.emac_dataif_gpio.rgmii.rxd1_num = CONFIG_EXAMPLE_ETH_RGMII_RXD1_GPIO;
    emac_config.emac_dataif_gpio.rgmii.rxd2_num = CONFIG_EXAMPLE_ETH_RGMII_RXD2_GPIO;
    emac_config.emac_dataif_gpio.rgmii.rxd3_num = CONFIG_EXAMPLE_ETH_RGMII_RXD3_GPIO;
    mac = esp_eth_mac_new_esp32(&emac_config, &mac_config);
    if (mac == NULL) {
        ESP_LOGE(TAG, "Create Ethernet MAC failed");
        err = ESP_FAIL;
        goto fail;
    }

    phy_config.phy_addr = CONFIG_EXAMPLE_ETH_PHY_ADDR;
    phy_config.reset_gpio_num = CONFIG_EXAMPLE_ETH_PHY_RST_GPIO;
    phy = esp_eth_phy_new_generic(&phy_config);
    if (phy == NULL) {
        ESP_LOGE(TAG, "Create Ethernet PHY failed");
        err = ESP_FAIL;
        goto fail;
    }

    eth_config = (esp_eth_config_t)ETH_DEFAULT_CONFIG(mac, phy);
    err = esp_eth_driver_install(&eth_config, &eth_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Install Ethernet driver failed: %s", esp_err_to_name(err));
        goto fail;
    }
    driver_installed = true;

    err = eth_phy_specific_init(eth_handle);
    if (err != ESP_OK) {
        goto fail;  /* helper already logged */
    }

    netif_glue = esp_eth_new_netif_glue(eth_handle);
    if (netif_glue == NULL) {
        ESP_LOGE(TAG, "Create Ethernet netif glue failed");
        err = ESP_FAIL;
        goto fail;
    }

    err = esp_netif_attach(netif, netif_glue);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Attach Ethernet netif failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Register Ethernet handler failed: %s", esp_err_to_name(err));
        goto fail;
    }
    handler_registered = true;

    ESP_LOGI(TAG, "Ethernet uplink started (YT8531 RGMII, MDC=%d MDIO=%d PHY addr=%d)",
             CONFIG_EXAMPLE_ETH_MDC_GPIO, CONFIG_EXAMPLE_ETH_MDIO_GPIO, CONFIG_EXAMPLE_ETH_PHY_ADDR);
    start_attempted = true;
    err = esp_eth_start(eth_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Start Ethernet failed: %s", esp_err_to_name(err));
        goto fail;
    }

    s_uplink_netif = netif;
    return ESP_OK;

fail:
    if (handler_registered) {
        esp_err_t unreg_err = esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler);
        if (unreg_err != ESP_OK) {
            ESP_LOGW(TAG, "Unregister Ethernet handler during cleanup: %s", esp_err_to_name(unreg_err));
        }
    }
    if (start_attempted) {
        esp_err_t stop_err = esp_eth_stop(eth_handle);
        if (stop_err != ESP_OK) {
            ESP_LOGW(TAG, "Stop Ethernet during cleanup: %s", esp_err_to_name(stop_err));
            /* INVALID_STATE means start never left STOP. Any other error can leave the link running. */
            if (stop_err != ESP_ERR_INVALID_STATE) {
                return err;
            }
        }
    }
    if (netif_glue != NULL) {
        esp_err_t glue_err = esp_eth_del_netif_glue(netif_glue);
        if (glue_err != ESP_OK) {
            ESP_LOGW(TAG, "Delete Ethernet netif glue during cleanup: %s", esp_err_to_name(glue_err));
            return err;
        }
    }
    if (netif != NULL) {
        esp_netif_destroy(netif);
    }
    if (driver_installed) {
        esp_err_t uninstall_err = esp_eth_driver_uninstall(eth_handle);
        if (uninstall_err != ESP_OK) {
            ESP_LOGW(TAG, "Uninstall Ethernet driver during cleanup: %s", esp_err_to_name(uninstall_err));
            return err;
        }
    }
    if (phy != NULL) {
        esp_err_t phy_err = phy->del(phy);
        if (phy_err != ESP_OK) {
            ESP_LOGW(TAG, "Delete Ethernet PHY during cleanup: %s", esp_err_to_name(phy_err));
        }
    }
    if (mac != NULL) {
        esp_err_t mac_err = mac->del(mac);
        if (mac_err != ESP_OK) {
            ESP_LOGW(TAG, "Delete Ethernet MAC during cleanup: %s", esp_err_to_name(mac_err));
        }
    }
    return err;
}
#endif  /* CONFIG_EXAMPLE_UPLINK_WIFI */
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP */

#if CONFIG_EXAMPLE_PAN_ROLE_PANU
/**
 * @brief  PANU search-task connection lifecycle
 */
typedef enum {
    EXAMPLE_PANU_SEARCHING = 0,  /*!< Looking for a name-matched peer */
    EXAMPLE_PANU_CONNECTING,     /*!< Connect submitted; waiting for link result */
    EXAMPLE_PANU_LINKED,         /*!< PAN link is open */
} example_panu_state_t;

static esp_bt_hub_client_handle_t s_app_client;
static esp_bt_hub_gap_sub_handle_t s_gap_sub;
static esp_bt_hub_discovery_handle_t s_discovery;
static esp_pan_role_t s_peer_role;
static esp_bd_addr_t s_peer_bda;
static portMUX_TYPE s_panu_lock = portMUX_INITIALIZER_UNLOCKED;
static example_panu_state_t s_panu_state = EXAMPLE_PANU_SEARCHING;
static TaskHandle_t s_search_task;
static bool s_inquiry_running;

static void panu_request_search(void)
{
    if (s_search_task != NULL) {
        xTaskNotifyGive(s_search_task);
    }
}

static void panu_enter_searching(void)
{
    portENTER_CRITICAL(&s_panu_lock);
    s_panu_state = EXAMPLE_PANU_SEARCHING;
    portEXIT_CRITICAL(&s_panu_lock);
    panu_request_search();
}

static esp_err_t panu_release_discovery(void)
{
    esp_bt_hub_discovery_handle_t discovery;

    portENTER_CRITICAL(&s_panu_lock);
    discovery = s_discovery;
    portEXIT_CRITICAL(&s_panu_lock);
    if (discovery == NULL) {
        return ESP_OK;
    }

    esp_err_t err = esp_bt_hub_classic_discovery_stop(discovery);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_panu_lock);
        if (s_discovery == discovery) {
            s_discovery = NULL;
            s_inquiry_running = false;
        }
        portEXIT_CRITICAL(&s_panu_lock);
    }
    return err;
}

static void panu_search_task(void *arg)
{
    (void)arg;

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        portENTER_CRITICAL(&s_panu_lock);
        example_panu_state_t state = s_panu_state;
        portEXIT_CRITICAL(&s_panu_lock);

        if (state == EXAMPLE_PANU_CONNECTING) {
            esp_err_t err = panu_release_discovery();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Stop discovery failed: %s", esp_err_to_name(err));
                vTaskDelay(pdMS_TO_TICKS(EXAMPLE_PANU_RETRY_DELAY_MS));
                panu_request_search();
                continue;
            }
            err = esp_bt_pan_connect(s_peer_bda, ESP_PAN_ROLE_PANU, s_peer_role);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Connect failed: %s", esp_err_to_name(err));
                panu_enter_searching();
            }
            continue;
        }

        bool need_delay = false;

        portENTER_CRITICAL(&s_panu_lock);
        if (s_panu_state != EXAMPLE_PANU_SEARCHING) {
            portEXIT_CRITICAL(&s_panu_lock);
            continue;
        }
        if (s_discovery != NULL) {
            need_delay = true;
        } else if (s_inquiry_running) {
            portEXIT_CRITICAL(&s_panu_lock);
            continue;
        }
        portEXIT_CRITICAL(&s_panu_lock);

        if (need_delay) {
            esp_err_t stop_err = panu_release_discovery();
            if (stop_err != ESP_OK) {
                ESP_LOGE(TAG, "Release discovery lease failed: %s", esp_err_to_name(stop_err));
                vTaskDelay(pdMS_TO_TICKS(EXAMPLE_PANU_RETRY_DELAY_MS));
                panu_request_search();
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(EXAMPLE_PANU_RETRY_DELAY_MS));
        }

        portENTER_CRITICAL(&s_panu_lock);
        if (s_panu_state != EXAMPLE_PANU_SEARCHING || s_discovery != NULL || s_inquiry_running) {
            portEXIT_CRITICAL(&s_panu_lock);
            continue;
        }
        s_inquiry_running = true;
        portEXIT_CRITICAL(&s_panu_lock);

        esp_bt_hub_discovery_handle_t discovery = NULL;
        ESP_LOGI(TAG, "Searching for peer \"%s\"", EXAMPLE_PEER_DEVICE_NAME);
        esp_err_t err = esp_bt_hub_classic_discovery_start(s_app_client, ESP_BT_INQ_MODE_GENERAL_INQUIRY, 5, 0,
                                                           &discovery);
        if (err != ESP_OK) {
            portENTER_CRITICAL(&s_panu_lock);
            s_inquiry_running = false;
            portEXIT_CRITICAL(&s_panu_lock);
            ESP_LOGE(TAG, "Start discovery failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(EXAMPLE_PANU_RETRY_DELAY_MS));
            panu_request_search();
            continue;
        }

        portENTER_CRITICAL(&s_panu_lock);
        s_discovery = discovery;
        portEXIT_CRITICAL(&s_panu_lock);
    }
}

static void classic_gap_cb(uint32_t event, void *param, void *user_ctx)
{
    const esp_bt_hub_gap_classic_param_t *gap = param;
    (void)user_ctx;

    switch ((esp_bt_gap_cb_event_t)event) {
        case ESP_BT_GAP_DISC_RES_EVT: {
            esp_bt_hub_classic_inquiry_result_t result;
            esp_err_t err = esp_bt_hub_classic_inquiry_result_parse(param, &result);

            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Parse Classic inquiry result failed: %s", esp_err_to_name(err));
                break;
            }
            if (result.has_rssi) {
                ESP_LOGI(TAG, "Classic result " EXAMPLE_ADDR_FMT " name='%s' rssi=%d", EXAMPLE_ADDR(result.addr),
                         result.name[0] == '\0' ? "<unknown>" : result.name, result.rssi);
            } else {
                ESP_LOGI(TAG, "Classic result " EXAMPLE_ADDR_FMT " name='%s' rssi=unavailable",
                         EXAMPLE_ADDR(result.addr), result.name[0] == '\0' ? "<unknown>" : result.name);
            }

            portENTER_CRITICAL(&s_panu_lock);
            if (s_panu_state != EXAMPLE_PANU_SEARCHING || result.name[0] == '\0' ||
                strcmp(result.name, EXAMPLE_PEER_DEVICE_NAME) != 0) {
                portEXIT_CRITICAL(&s_panu_lock);
                break;
            }
            s_panu_state = EXAMPLE_PANU_CONNECTING;
            memcpy(s_peer_bda, result.addr, sizeof(s_peer_bda));
            portEXIT_CRITICAL(&s_panu_lock);

            ESP_LOGI(TAG, "Selected peer \"%s\"", result.name);
            panu_request_search();
            break;
        }
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic inquiry state failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic inquiry state: %d", gap->disc_st_chg.state);
            if (gap->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
                bool restart = false;
                portENTER_CRITICAL(&s_panu_lock);
                if (s_panu_state == EXAMPLE_PANU_SEARCHING && s_inquiry_running) {
                    s_inquiry_running = false;
                    restart = true;
                }
                portEXIT_CRITICAL(&s_panu_lock);
                if (restart) {
                    panu_request_search();
                }
            }
            break;
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic authentication complete failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic authentication complete: " EXAMPLE_ADDR_FMT " status=%d name='%s'",
                     EXAMPLE_ADDR(gap->auth_cmpl.bda), gap->auth_cmpl.stat, (const char *)gap->auth_cmpl.device_name);
            break;
        case ESP_BT_GAP_PIN_REQ_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic PIN request failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic PIN request: " EXAMPLE_ADDR_FMT " min_16_digit=%d", EXAMPLE_ADDR(gap->pin_req.bda),
                     gap->pin_req.min_16_digit);
            break;
        case ESP_BT_GAP_CFM_REQ_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic numeric comparison failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic numeric comparison: " EXAMPLE_ADDR_FMT " value=%lu", EXAMPLE_ADDR(gap->cfm_req.bda),
                     (unsigned long)gap->cfm_req.num_val);
            break;
        case ESP_BT_GAP_KEY_NOTIF_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic passkey notification failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic passkey notification: " EXAMPLE_ADDR_FMT " passkey=%lu",
                     EXAMPLE_ADDR(gap->key_notif.bda), (unsigned long)gap->key_notif.passkey);
            break;
        case ESP_BT_GAP_KEY_REQ_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic passkey request failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic passkey request: " EXAMPLE_ADDR_FMT, EXAMPLE_ADDR(gap->key_req.bda));
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic remote name failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic remote name: " EXAMPLE_ADDR_FMT " status=%d name='%s'",
                     EXAMPLE_ADDR(gap->read_rmt_name.bda), gap->read_rmt_name.stat,
                     (const char *)gap->read_rmt_name.rmt_name);
            break;
        case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic ACL connected failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic ACL connected: " EXAMPLE_ADDR_FMT " status=%d handle=%u",
                     EXAMPLE_ADDR(gap->acl_conn_cmpl_stat.bda), gap->acl_conn_cmpl_stat.stat,
                     gap->acl_conn_cmpl_stat.handle);
            break;
        case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic ACL disconnected failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic ACL disconnected: " EXAMPLE_ADDR_FMT " reason=%d handle=%u",
                     EXAMPLE_ADDR(gap->acl_disconn_cmpl_stat.bda), gap->acl_disconn_cmpl_stat.reason,
                     gap->acl_disconn_cmpl_stat.handle);
            break;
        case ESP_BT_GAP_ENC_CHG_EVT:
            if (gap == NULL) {
                ESP_LOGW(TAG, "Classic encryption change failed: parameter is NULL");
                break;
            }
            ESP_LOGI(TAG, "Classic encryption changed: " EXAMPLE_ADDR_FMT " mode=%u", EXAMPLE_ADDR(gap->enc_chg.bda),
                     gap->enc_chg.enc_mode);
            break;
        default:
            ESP_LOGD(TAG, "Classic GAP event=%lu", (unsigned long)event);
            break;
    }
}

static void panu_cleanup_note(esp_err_t *first_err, esp_err_t err, const char *step)
{
    if (err == ESP_OK) {
        return;
    }
    ESP_LOGW(TAG, "%s during PANU startup cleanup: %s", step, esp_err_to_name(err));
    if (*first_err == ESP_OK) {
        *first_err = err;
    }
}

static esp_err_t panu_cleanup_startup_failure(void)
{
    esp_err_t first_err = ESP_OK;

    /* Search task calls the hub client. */
    if (s_search_task != NULL) {
        ESP_LOGW(TAG, "PANU startup cleanup failed: search task still exists");
        return ESP_ERR_INVALID_STATE;
    }

    if (s_gap_sub != NULL) {
        esp_err_t err = esp_bt_hub_gap_unsubscribe(s_gap_sub);
        panu_cleanup_note(&first_err, err, "Unsubscribe GAP");
        if (err == ESP_OK) {
            s_gap_sub = NULL;
        }
    }

    if (s_app_client != NULL) {
        esp_err_t err = esp_bt_hub_client_close(s_app_client);
        panu_cleanup_note(&first_err, err, "Close hub client");
        if (err == ESP_OK) {
            s_app_client = NULL;
        }
    }

    esp_err_t unreg_got = esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler);
    esp_err_t unreg_lost = esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_LOST_IP, ip_event_handler);
    panu_cleanup_note(&first_err, unreg_got, "Unregister PAN got-IP handler");
    panu_cleanup_note(&first_err, unreg_lost, "Unregister PAN lost-IP handler");
    if (unreg_got != ESP_OK || unreg_lost != ESP_OK) {
        /* A handler can still run against s_pan_netif. Keep the lease and PAN. */
        return first_err;
    }

    esp_err_t err = esp_bt_pan_netif_lease_release(&s_pan_lease);
    panu_cleanup_note(&first_err, err, "Release PAN netif lease");
    if (err != ESP_OK) {
        /* Lease stays held. pan_deinit is rejected in that state. */
        return first_err;
    }
    s_pan_netif = NULL;

    err = esp_bt_pan_deinit();
    panu_cleanup_note(&first_err, err, "Deinitialize PAN");
    if (err != ESP_OK) {
        /* PAN may still own the netif and its hub client. Do not stop the hub. */
        return first_err;
    }

    err = esp_bt_hub_stop();
    panu_cleanup_note(&first_err, err, "Stop hub");
    if (err != ESP_OK) {
        /* Host runtime is still running. Do not deinit the hub or delete the loop. */
        return first_err;
    }

    if (s_gap_sub != NULL || s_app_client != NULL) {
        ESP_LOGW(TAG, "Deinitialize hub during PANU startup cleanup: client or GAP subscription still held");
        if (first_err == ESP_OK) {
            first_err = ESP_ERR_INVALID_STATE;
        }
        /* hub_deinit rejects a held client or subscription. Leave the host initialized. */
        return first_err;
    }

    err = esp_bt_hub_deinit();
    panu_cleanup_note(&first_err, err, "Deinitialize hub");
    if (err != ESP_OK) {
        /* Hub teardown is incomplete. Do not delete the event loop. */
        return first_err;
    }

    err = esp_event_loop_delete_default();
    panu_cleanup_note(&first_err, err, "Delete default event loop");
    return first_err;
}
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */

static void log_pan_stats(void)
{
    esp_bt_pan_stats_t stats;
    esp_err_t err = esp_bt_pan_get_stats(&stats);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Get PAN stats failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGW(TAG, "PAN stats: dropped_rx_packets=%" PRIu32 ", dropped_control_events=%" PRIu32
                  ", rejected_links=%" PRIu32,
             stats.dropped_rx_packets, stats.dropped_control_events, stats.rejected_links);
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != IP_EVENT || event_data == NULL) {
        return;
    }

    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;

    if (event_id == IP_EVENT_ETH_GOT_IP) {
        if (event->esp_netif != s_pan_netif) {
#if CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_ETHERNET
            if (event->esp_netif == s_uplink_netif) {
                ESP_LOGI(TAG, "Ethernet uplink got IP: " IPSTR ", mask: " IPSTR ", gw: " IPSTR,
                         IP2STR(&event->ip_info.ip), IP2STR(&event->ip_info.netmask), IP2STR(&event->ip_info.gw));
            }
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_ETHERNET */
            return;
        }
        ESP_LOGI(TAG, "PAN got IP: " IPSTR ", mask: " IPSTR ", gw: " IPSTR, IP2STR(&event->ip_info.ip),
                 IP2STR(&event->ip_info.netmask), IP2STR(&event->ip_info.gw));
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
        s_hub_gw = event->ip_info.gw;
        portENTER_CRITICAL(&s_ping_lock);
        s_run_speedtest = false;
#if CONFIG_EXAMPLE_PANU_PEER_NAP
        s_net_epoch++;
        example_speedtest_abort();
        s_run_speedtest = (CONFIG_EXAMPLE_SPEEDTEST_URL[0] != '\0');
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
        portEXIT_CRITICAL(&s_ping_lock);
        example_ping_start(&s_hub_gw, EXAMPLE_PING_HUB);
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
    } else if (event_id == IP_EVENT_ETH_LOST_IP) {
        if (event->esp_netif != s_pan_netif) {
#if CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_ETHERNET
            if (event->esp_netif == s_uplink_netif) {
                ESP_LOGW(TAG, "Ethernet uplink lost IP");
            }
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_ETHERNET */
            return;
        }
        ESP_LOGW(TAG, "PAN lost IP");
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
        portENTER_CRITICAL(&s_ping_lock);
#if CONFIG_EXAMPLE_PANU_PEER_NAP
        s_net_epoch++;
        example_speedtest_abort();
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
        s_run_speedtest = false;
        portEXIT_CRITICAL(&s_ping_lock);
        example_ping_stop();
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
#if CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_WIFI
    } else if (event_id == IP_EVENT_STA_GOT_IP) {
        if (event->esp_netif != s_uplink_netif) {
            return;
        }
        ESP_LOGI(TAG, "Wi-Fi STA got IP: " IPSTR ", mask: " IPSTR ", gw: " IPSTR, IP2STR(&event->ip_info.ip),
                 IP2STR(&event->ip_info.netmask), IP2STR(&event->ip_info.gw));
    } else if (event_id == IP_EVENT_STA_LOST_IP) {
        if (event->esp_netif != s_uplink_netif) {
            return;
        }
        ESP_LOGW(TAG, "Wi-Fi STA lost IP");
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP && CONFIG_EXAMPLE_UPLINK_WIFI */
    }
}

static void pan_callback(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *user_ctx)
{
    (void)user_ctx;
    if (data == NULL) {
        ESP_LOGW(TAG, "Handle PAN event failed: data is NULL");
        return;
    }
    switch (event) {
        case ESP_BT_PAN_EVENT_READY:
            ESP_LOGI(TAG, "PAN profile and role ready");
            break;
        case ESP_BT_PAN_EVENT_STOPPED:
            ESP_LOGI(TAG, "PAN stopped, status=%s", esp_err_to_name(data->status));
            break;
        case ESP_BT_PAN_EVENT_LINK_OPENED:
            ESP_LOGI(TAG, "PAN link open, status=%s, handle=%u, local=%u, peer=%u, addr=" EXAMPLE_ADDR_FMT,
                     esp_err_to_name(data->status), data->handle, data->local_role, data->peer_role,
                     EXAMPLE_ADDR(data->remote_bda));
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
            if (data->status == ESP_OK) {
                portENTER_CRITICAL(&s_panu_lock);
                s_panu_state = EXAMPLE_PANU_LINKED;
                portEXIT_CRITICAL(&s_panu_lock);
            }
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
            break;
        case ESP_BT_PAN_EVENT_LINK_OPEN_FAILED:
            ESP_LOGW(TAG, "PAN link open failed: status=%s, handle=%u, local=%u, peer=%u, addr=" EXAMPLE_ADDR_FMT,
                     esp_err_to_name(data->status), data->handle, data->local_role, data->peer_role,
                     EXAMPLE_ADDR(data->remote_bda));
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
            panu_enter_searching();
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
            break;
        case ESP_BT_PAN_EVENT_LINK_CLOSED:
            ESP_LOGW(TAG, "PAN link closed, handle=%u addr=" EXAMPLE_ADDR_FMT, data->handle,
                     EXAMPLE_ADDR(data->remote_bda));
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
            panu_enter_searching();
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
            break;
        case ESP_BT_PAN_EVENT_LINK_REJECTED:
            ESP_LOGW(TAG, "PAN link rejected at capacity, handle=%u addr=" EXAMPLE_ADDR_FMT, data->handle,
                     EXAMPLE_ADDR(data->remote_bda));
            log_pan_stats();
            break;
        case ESP_BT_PAN_EVENT_CONGESTION:
            ESP_LOGI(TAG, "PAN congestion, handle=%u congested=%d", data->handle, data->congested);
            break;
        case ESP_BT_PAN_EVENT_RX_DROPPED:
            ESP_LOGW(TAG, "PAN RX dropped, total=%" PRIu32, data->dropped_rx_packets);
            log_pan_stats();
            break;
        case ESP_BT_PAN_EVENT_FAULT:
            ESP_LOGE(TAG, "PAN fault, status=%s", esp_err_to_name(data->status));
            break;
        default:
            ESP_LOGD(TAG, "PAN event=%d", event);
            break;
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

#if CONFIG_EXAMPLE_PAN_ROLE_NAP
    /* Validate the fallback DNS before Bluetooth and uplink startup so a bad string cannot leave them running. */
    esp_ip4_addr_t nap_fallback_dns = {0};
    if (CONFIG_EXAMPLE_NAP_FALLBACK_DNS[0] == '\0') {
        ESP_LOGI(TAG, "NAP fallback DNS disabled");
    } else {
        ret = esp_netif_str_to_ip4(CONFIG_EXAMPLE_NAP_FALLBACK_DNS, &nap_fallback_dns);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Invalid NAP fallback DNS \"%s\": %s", CONFIG_EXAMPLE_NAP_FALLBACK_DNS,
                     esp_err_to_name(ret));
            return;
        }
        ESP_LOGI(TAG, "NAP fallback DNS: " IPSTR, IP2STR(&nap_fallback_dns));
    }
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_NAP */

    esp_bt_hub_config_t hub_config = ESP_BT_HUB_CONFIG_DEFAULT();
    strlcpy(hub_config.device_name, EXAMPLE_BT_DEVICE_NAME, sizeof(hub_config.device_name));
    hub_config.pairing_auto_reply = true;
    ESP_ERROR_CHECK(esp_bt_hub_init(&hub_config));
    ESP_ERROR_CHECK(esp_bt_hub_start());

    esp_bt_pan_config_t pan_config = ESP_BT_PAN_CONFIG_DEFAULT();
    pan_config.event_cb = pan_callback;
#if CONFIG_EXAMPLE_PAN_ROLE_PANU
    pan_config.pan_cfg.role = ESP_PAN_ROLE_PANU;
#if CONFIG_EXAMPLE_PANU_PEER_NAP
    s_peer_role = ESP_PAN_ROLE_NAP;
#else
    s_peer_role = ESP_PAN_ROLE_GN;
#endif  /* CONFIG_EXAMPLE_PANU_PEER_NAP */
#elif CONFIG_EXAMPLE_PAN_ROLE_NAP
    pan_config.pan_cfg.role = ESP_PAN_ROLE_NAP;
#if CONFIG_EXAMPLE_UPLINK_ETHERNET
    ESP_ERROR_CHECK(start_eth_uplink());
#else
    ESP_ERROR_CHECK(start_wifi_uplink());
#endif  /* CONFIG_EXAMPLE_UPLINK_ETHERNET */
    pan_config.netif.mode         = ESP_BT_PAN_NETIF_NAP;
    pan_config.netif.uplink_netif = s_uplink_netif;
    pan_config.netif.fallback_dns = nap_fallback_dns;
#if CONFIG_EXAMPLE_UPLINK_ETHERNET
    ESP_LOGI(TAG, "NAP waiting for PANU peers, Ethernet uplink");
#else
    ESP_LOGI(TAG, "NAP waiting for PANU peers, Wi-Fi uplink \"%s\"", CONFIG_EXAMPLE_WIFI_SSID);
#endif  /* CONFIG_EXAMPLE_UPLINK_ETHERNET */
#else
    pan_config.pan_cfg.role = ESP_PAN_ROLE_GN;
    ESP_LOGI(TAG, "GN waiting for PANU peers");
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
    ESP_ERROR_CHECK(esp_bt_pan_init(&pan_config));

    ESP_ERROR_CHECK(esp_bt_pan_netif_lease_acquire(&s_pan_lease));
    ESP_ERROR_CHECK(esp_bt_pan_netif_lease_get(&s_pan_lease, &s_pan_netif));
    esp_bt_pan_state_t pan_state = ESP_BT_PAN_STATE_UNINITIALIZED;
    ESP_ERROR_CHECK(esp_bt_pan_get_state(&pan_state));
    ESP_LOGI(TAG, "PAN state=%d", (int)pan_state);

#if !CONFIG_EXAMPLE_PAN_ROLE_PANU
    {
        esp_netif_ip_info_t ip_info;
        ESP_ERROR_CHECK(esp_netif_get_ip_info(s_pan_netif, &ip_info));
        ESP_LOGI(TAG, "PAN netif IP: " IPSTR ", mask: " IPSTR ", gw: " IPSTR, IP2STR(&ip_info.ip),
                 IP2STR(&ip_info.netmask), IP2STR(&ip_info.gw));
    }
#endif  /* !CONFIG_EXAMPLE_PAN_ROLE_PANU */

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, ip_event_handler, NULL));

#if CONFIG_EXAMPLE_PAN_ROLE_PANU
    ESP_ERROR_CHECK(esp_bt_hub_client_open(APP_HUB_CLIENT_NAME, &s_app_client));
    ESP_ERROR_CHECK(esp_bt_hub_gap_subscribe(ESP_BT_HUB_GAP_DOMAIN_CLASSIC, classic_gap_cb, NULL, &s_gap_sub));
    s_panu_state = EXAMPLE_PANU_SEARCHING;
    BaseType_t task_ok = xTaskCreate(panu_search_task, "panu_search", EXAMPLE_PANU_SEARCH_STACK, NULL,
                                     EXAMPLE_PANU_SEARCH_PRIO, &s_search_task);
    if (task_ok != pdPASS) {
        ESP_LOGE(TAG, "Create PANU search task failed");
        esp_err_t cleanup_err = panu_cleanup_startup_failure();
        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "PANU startup cleanup failed: %s", esp_err_to_name(cleanup_err));
        }
        return;
    }
    panu_request_search();
#endif  /* CONFIG_EXAMPLE_PAN_ROLE_PANU */
}
