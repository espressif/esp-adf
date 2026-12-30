/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

// RTSP/1.0 unicast pull. One reader owns the control socket, including
// interleaved RTP, RTCP and replies arriving in the same TCP segment.
/** FIXME: Migrate unicast live_h264 pull transport into esp_media_protocols
 *  once __esp_rtsp_receive_{audio,video} provide RTP PTS and H.264 frames. **/
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_transport_tcp.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "esp_rtsp_service_priv.h"
#include "rtsp_rtp.h"

static const char *TAG = "RTSP_LIVE";

#include "rtsp_live_reader.h"

static char *exchange(rtsp_live_t *s, const char *method, const char *url, const char *extra)
{
    char c;
    int64_t deadline = now_ms() + IO_TIMEOUT_MS;
    if (!send_method(s, method, url, extra) || !take(s, &c, 1, deadline, false) || c != 'R') {
        return NULL;
    }
    char *body = read_reply(s, deadline, false);
    return s->reply_seq == s->seq ? body : NULL;
}

static bool parameters(rtsp_live_t *s, const char *p)
{
    static const uint8_t prefix[] = {0, 0, 0, 1};
    do {
        size_t n = strcspn(p, ",; \t");
        size_t used = s->config_len + sizeof(prefix);
        size_t bytes;
        if (!n || used >= MAX_CONFIG || mbedtls_base64_decode(s->config + used, MAX_CONFIG - used, &bytes,
                                                              (const uint8_t *)p, n) != 0 || !bytes) {
            return false;
        }
        memcpy(s->config + s->config_len, prefix, sizeof(prefix));
        s->config_len = used + bytes;
        p += n;
        if (*p != ',') {
            break;
        }
        ++p;
    } while (true);
    return true;
}

static bool description(rtsp_live_t *s, char *body)
{
    const char *base = header(s, "Content-Base");
    if (!*base) {
        base = s->service->url;
    }
    if (strncasecmp(base, "rtsp://", 7) || strlcpy(s->base, base, sizeof(s->base)) >= sizeof(s->base)) {
        return false;
    }
    bool h264 = false;
    live_track_t *t = NULL;
    char *save = NULL;
    for (char *line = strtok_r(body, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(line, "m=", 2)) {
            t = NULL;
            if (!strncmp(line, "m=video ", 8)) {
                t = &s->video;
            } else if (!strncmp(line, "m=audio ", 8) && s->service->setup.audio_enable) {
                t = &s->audio;
            }
            if (t) {
                const char *pt = strstr(line, " RTP/AVP ");
                if (t->payload >= 0 || !pt || sscanf(pt, " RTP/AVP %3d", &t->payload) != 1 ||
                    t->payload < 0 || t->payload > 127) {
                    return false;
                }
            }
        } else if (t && !strncmp(line, "a=control:", 10)) {
            const char *path = line + 10;
            int n;
            if (!strncasecmp(path, "rtsp://", 7)) {
                n = snprintf(t->control, MAX_URL, "%s", path);
            } else if (*path == '/') {
                n = snprintf(t->control, MAX_URL, "%.*s%s", (int)(7 + strcspn(base + 7, "/")), base, path);
            } else {
                n = snprintf(t->control, MAX_URL, "%s%s%s", base, base[strlen(base) - 1] == '/' ? "" : "/", path);
            }
            if (!*path || n <= 0 || n >= MAX_URL) {
                return false;
            }
        } else if (t == &s->video && !strncmp(line, "a=rtpmap:", 9)) {
            unsigned pt;
            char codec[20];
            if (sscanf(line + 9, "%3u %19s", &pt, codec) == 2 && pt == t->payload) {
                h264 = !strcasecmp(codec, "H264/90000");
            }
        } else if (t == &s->video && !strncmp(line, "a=fmtp:", 7)) {
            const char *param = strstr(line, "sprop-parameter-sets=");
            if (param && !parameters(s, param + strlen("sprop-parameter-sets="))) {
                return false;
            }
        }
    }
    return h264 && *s->video.control && (s->audio.payload < 0 ||
                                         (*s->audio.control && (s->audio.payload == 0 || s->audio.payload == 8)));
}

static void close_udp(live_track_t *t)
{
    drain_pending(NULL, t);
    for (int i = 0; i < 2; ++i) {
        if (t->udp[i] >= 0) {
            close(t->udp[i]);
            t->udp[i] = -1;
        }
    }
}

static int udp_pair(live_track_t *t)
{
    for (int attempt = 0; attempt < 8; ++attempt) {
        struct sockaddr_in addr = {.sin_family = AF_INET};
        socklen_t size = sizeof(addr);
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
            return -1;
        }
        if (bind(fd, (struct sockaddr *)&addr, size) || getsockname(fd, (struct sockaddr *)&addr, &size)) {
            close(fd);
            return -1;
        }
        unsigned port = ntohs(addr.sin_port);
        int second = (port & 1) ^ 1;
        t->udp[port & 1] = fd;
        addr.sin_port = htons(port ^ 1);
        t->udp[second] = socket(AF_INET, SOCK_DGRAM, 0);
        if (t->udp[second] >= 0 && !bind(t->udp[second], (struct sockaddr *)&addr, size)) {
            return port & ~1;
        }
        close_udp(t);
    }
    return -1;
}

static bool setup_track(rtsp_live_t *s, live_track_t *t)
{
    char extra[112];
    if (s->tcp) {
        snprintf(extra, sizeof(extra), "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n",
                 t->channel, t->channel + 1);
    } else {
        int port = udp_pair(t);
        if (port < 0) {
            return false;
        }
        snprintf(extra, sizeof(extra), "Transport: RTP/AVP;unicast;client_port=%d-%d\r\n", port, port + 1);
    }
    if (!exchange(s, "SETUP", t->control, extra)) {
        return false;
    }
    const char *session = header(s, "Session");
    size_t n = strcspn(session, "; \t");
    if (!n || n >= sizeof(s->session) ||
        (*s->session && (strlen(s->session) != n || memcmp(session, s->session, n)))) {
        return false;
    }
    memcpy(s->session, session, n);
    s->session[n] = 0;
    const char *timeout = strstr(session + n, "timeout=");
    if (timeout) {
        unsigned long seconds = strtoul(timeout + 8, NULL, 10);
        if (seconds && seconds < KEEPALIVE_MS / 500 && seconds * 500 < s->interval_ms) {
            s->interval_ms = seconds * 500;
        }
    }
    const char *transport = header(s, "Transport");
    if (s->tcp) {
        const char *value = strstr(transport, "interleaved=");
        int channel, control;
        if (!value || sscanf(value, "interleaved=%3d-%3d", &channel, &control) != 2 ||
            channel < 0 || channel >= 255 || control != channel + 1) {
            return false;
        }
        t->channel = channel;
    } else {
        const char *value = strstr(transport, "server_port=");
        int port;
        struct sockaddr_in peer;
        socklen_t size = sizeof(peer);
        if (!value || sscanf(value, "server_port=%5d", &port) != 1 || port < 1 || port > 65534 ||
            getpeername(s->fd, (struct sockaddr *)&peer, &size) || peer.sin_family != AF_INET) {
            return false;
        }
        for (int i = 0; i < 2; i++) {
            peer.sin_port = htons(port + i);
            if (connect(t->udp[i], (struct sockaddr *)&peer, sizeof(peer))) {
                return false;
            }
        }
    }
    return true;
}

static void live_task(void *ctx)
{
    rtsp_live_t *s = ctx;
    if (!pump(s) && !atomic_load(&s->stop)) {
        if (s->error == ESP_OK) {
            s->error = ESP_FAIL;
        }
        ESP_LOGW(TAG, "RTSP stream ended (%d)", s->error);
    }
    // Do not drop the Wi-Fi interface while the last control message is
    // still in the TCP send queue. Drain interleaved data up to the reply.
    if (s->error == ESP_OK && send_method(s, "TEARDOWN", s->base, "")) {
        int64_t deadline = now_ms() + 1500;
        while (now_ms() < deadline && read_control(s, deadline, true)) {
            // Ignore queued RTP until the server acknowledges TEARDOWN.
        }
    }
    esp_media_track_write_abort(s->service->src.mngr);
    if (s->video.drops || s->audio.drops || s->video.gaps || s->audio.gaps) {
        ESP_LOGW(TAG, "RTSP dropped video=%u audio=%u RTP gaps=%u/%u write failures=%u/%u",
                 (unsigned)s->video.drops, (unsigned)s->audio.drops, (unsigned)s->video.gaps,
                 (unsigned)s->audio.gaps, (unsigned)s->video.write_failures, (unsigned)s->audio.write_failures);
    }
    rtsp_service_publish_state(s->service, RTSP_STATE_TEARDOWN, s->error);
    xSemaphoreGive(s->done);
    vTaskDelete(NULL);
}

static void release(rtsp_live_t *s)
{
    close_udp(&s->audio);
    close_udp(&s->video);
    if (s->transport) {
        esp_transport_close(s->transport);
        esp_transport_destroy(s->transport);
    }
    if (s->done) {
        vSemaphoreDelete(s->done);
    }
    if (s->frame.data) {
        free(s->frame.data - s->config_len);
    }
    free(s);
}

static esp_err_t negotiate(rtsp_live_t *s, const char *host, int port)
{
    esp_rtsp_service_t *service = s->service;
    s->transport = esp_transport_tcp_init();
    s->done = xSemaphoreCreateBinary();
    if (!s->transport || !s->done) {
        return ESP_ERR_NO_MEM;
    }
    if (esp_transport_connect(s->transport, host, port, IO_TIMEOUT_MS) < 0 ||
        (s->fd = esp_transport_get_socket(s->transport)) < 0) {
        return ESP_FAIL;
    }
    if (!exchange(s, "OPTIONS", service->url, "")) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    rtsp_service_state_handler(RTSP_STATE_OPTIONS, service);
    rtsp_service_state_handler(RTSP_STATE_DESCRIBING, service);
    char *body = exchange(s, "DESCRIBE", service->url, "Accept: application/sdp\r\n");
    if (!body || !description(s, body)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    rtsp_service_state_handler(RTSP_STATE_DESCRIBE, service);
    int cap = rtsp_setup_vid_frame_size(&service->setup);
    if (cap <= 0 || s->config_len >= cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = malloc(cap);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(buf, s->config, s->config_len);
    s->frame.data = buf + s->config_len;
    s->frame.capacity = cap - s->config_len;
    s->frame.wait_key = true;
    bool audio = s->audio.payload >= 0;
    if (!setup_track(s, &s->video) || (audio && (!setup_track(s, &s->audio) ||
                                                 (s->tcp && abs(s->video.channel - s->audio.channel) < 2)))) {
        return ESP_FAIL;
    }
    rtsp_service_state_handler(RTSP_STATE_SETUP, service);
    if (!exchange(s, "PLAY", s->base, "Range: npt=0.000-\r\n")) {
        return ESP_FAIL;
    }
    esp_rtsp_video_info_t vid = {.vcodec = RTSP_VCODEC_H264};
    esp_rtsp_aud_info_t aud = {
        .aud_codec = s->audio.payload == 8 ? RTSP_ACODEC_G711A : RTSP_ACODEC_G711U,
        .sample_rate = 8000,
        .channel = 1,
    };
    if (rtsp_src_data_cb()->stream_codec(audio ? &aud : NULL, &vid, service)) {
        return ESP_FAIL;
    }
    service->src.start_time_us = esp_timer_get_time();
    rtsp_service_state_handler(RTSP_STATE_PLAY, service);
    return ESP_OK;
}

esp_err_t rtsp_live_start(esp_rtsp_service_t *service, const media_lib_thread_cfg_t *cfg)
{
    const char *authority = service->url + 7;
    size_t n = strcspn(authority, "/?#");
    char host[128];
    if (strpbrk(service->url, "\r\n ")) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!n || n >= sizeof(host) || memchr(authority, '@', n) || *authority == '[' || service->local_addr) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    memcpy(host, authority, n);
    host[n] = 0;
    int port = 554;
    char *colon = strchr(host, ':');
    if (colon) {
        *colon++ = 0;
        char *end;
        long value = strtol(colon, &end, 10);
        if (*end || value < 1 || value > 65535) {
            return ESP_ERR_INVALID_ARG;
        }
        port = value;
    }
    rtsp_live_t *s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_ERR_NO_MEM;
    }
    s->service = service;
    s->interval_ms = KEEPALIVE_MS;
    s->tcp = service->setup.transport == RTSP_TRANSPORT_TCP;
    s->video = (live_track_t) {.payload = -1, .channel = 0, .udp = {-1, -1}};
    s->audio = (live_track_t) {.payload = -1, .channel = 2, .udp = {-1, -1}};
    atomic_init(&s->stop, false);
    esp_err_t ret = negotiate(s, host, port);
    if (ret == ESP_OK) {
        size_t stack = cfg->stack_size < 6144 ? 6144 : cfg->stack_size;
        if (xTaskCreate(live_task, ESP_RTSP_SERVICE_SRC_TASK_NAME, stack, s, cfg->priority, NULL) == pdPASS) {
            service->src.live = s;
            return ESP_OK;
        }
        ret = ESP_ERR_NO_MEM;
    }
    release(s);
    return ret;
}

esp_err_t rtsp_live_stop(esp_rtsp_service_t *service)
{
    rtsp_live_t *s = service->src.live;
    atomic_store(&s->stop, true);
    if (xSemaphoreTake(s->done, pdMS_TO_TICKS(IO_TIMEOUT_MS + 3000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    service->src.live = NULL;
    release(s);
    return ESP_OK;
}
