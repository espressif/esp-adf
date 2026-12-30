/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

/** FIXME: Temporary unicast RTSP client reader for setup.src.live_h264 until
 *  esp_media_protocols exposes client RTP timestamps and H.264 reassembly. **/

#define IO_TIMEOUT_MS     4500
#define MEDIA_TIMEOUT_MS  12000
#define TRACK_WAIT_MS     20
#define KEEPALIVE_MS      15000
#define MAX_MESSAGE       8192
#define MAX_URL           512
#define MAX_CONFIG        1024
#define MAX_PACKET        16384
#define UDP_BURST         8
#define REORDER_MS        25
#define REORDER_MAX_SIZE  1500

typedef struct pending_rtp {
    struct pending_rtp *next;
    uint16_t            seq;
    uint16_t            len;
    uint8_t             data[];
} pending_rtp_t;

typedef struct {
    char              control[MAX_URL];
    int               payload;
    int               channel;
    int               udp[2];
    rtsp_rtp_clock_t  clock;
    pending_rtp_t    *pending;
    int64_t           reorder_deadline;
    int64_t           last_media;
    uint32_t          drops;
    uint32_t          gaps;
    uint32_t          write_failures;
    bool              delivered;
} live_track_t;

typedef struct rtsp_live {
    esp_rtsp_service_t     *service;
    esp_transport_handle_t  transport;
    int                     fd;
    bool                    tcp;
    atomic_bool             stop;
    SemaphoreHandle_t       done;
    live_track_t            video;
    live_track_t            audio;
    rtsp_h264_t             frame;
    uint8_t                 config[MAX_CONFIG];
    size_t                  config_len;
    unsigned                seq;
    unsigned                reply_seq;
    unsigned                interval_ms;
    int64_t                 reply_deadline;
    esp_err_t               error;
    char                    session[128];
    char                    base[MAX_URL];
    char                    request[2 * MAX_URL + 512];
    char                    reply[MAX_MESSAGE + 1];
    uint8_t                 packet[MAX_PACKET];
    uint8_t                 buf[4096];
    size_t                  begin;
    size_t                  end;
} rtsp_live_t;

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static bool take(rtsp_live_t *s, void *out, size_t len, int64_t deadline, bool closing)
{
    uint8_t *p = out;
    while (len) {
        if (s->begin == s->end) {
            if (!closing && atomic_load(&s->stop)) {
                return false;
            }
            int64_t remaining = deadline - now_ms();
            if (remaining <= 0) {
                return false;
            }
            int n = esp_transport_read(s->transport, (char *)s->buf, sizeof(s->buf), remaining > 250 ? 250 : remaining);
            if (n < 0) {
                return false;
            }
            if (!n) {
                continue;
            }
            s->begin = 0;
            s->end = n;
        }
        size_t n = s->end - s->begin;
        if (n > len) {
            n = len;
        }
        memcpy(p, s->buf + s->begin, n);
        s->begin += n;
        len -= n;
        p += n;
    }
    return len == 0;
}

static bool send_method(rtsp_live_t *s, const char *method, const char *url, const char *headers)
{
    if (strpbrk(url, "\r\n ")) {
        return false;
    }
    int n = snprintf(s->request, sizeof(s->request), "%s %s RTSP/1.0\r\nCSeq: %u\r\n%s%s%s%s\r\n",
                     method, url, ++s->seq, *s->session ? "Session: " : "", s->session,
                     *s->session ? "\r\n" : "", headers);
    if (n <= 0 || (size_t)n >= sizeof(s->request)) {
        return false;
    }
    int64_t deadline = now_ms() + 1000;
    for (int pos = 0; pos < n;) {
        int64_t remaining = deadline - now_ms();
        if (remaining <= 0) {
            return false;
        }
        int sent = esp_transport_write(s->transport, s->request + pos, n - pos, remaining);
        if (sent <= 0) {
            return false;
        }
        pos += sent;
    }
    return true;
}

// The status and each header are terminated individually by read_reply().
static const char *header(rtsp_live_t *s, const char *name)
{
    size_t len = strlen(name);
    for (const char *p = s->reply; *p; p += strlen(p) + 1) {
        if (!strncasecmp(p, name, len) && p[len] == ':') {
            p += len + 1;
            return p + strspn(p, " \t");
        }
    }
    return "";
}

// The initial 'R' has already been read. Keep any bytes after the body buffered.
static char *read_reply(rtsp_live_t *s, int64_t deadline, bool closing)
{
    size_t pos = 0;
    for (;;) {
        char c;
        if (pos >= MAX_MESSAGE || now_ms() >= deadline || !take(s, &c, 1, deadline, closing) || !c) {
            return NULL;
        }
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            s->reply[pos++] = 0;
            if (pos < 2 || s->reply[pos - 2] == 0) {
                break;
            }
        } else {
            s->reply[pos++] = c;
        }
    }
    const char *length = header(s, "Content-Length");
    char *end;
    unsigned long n = strtoul(length, &end, 10);
    if (*end || n > MAX_MESSAGE - pos || !take(s, s->reply + pos, n, deadline, closing)) {
        return NULL;
    }
    unsigned long seq = strtoul(header(s, "CSeq"), &end, 10);
    if (*end || !seq || seq > s->seq || strncmp(s->reply, "TSP/1.0 200", 11) ||
        (s->reply[11] && s->reply[11] != ' ')) {
        return NULL;
    }
    s->reply_seq = seq;
    s->reply[pos + n] = 0;
    return s->reply + pos;
}

static void receive_rtp(rtsp_live_t *s, live_track_t *t, const uint8_t *data, size_t len)
{
    bool video = t == &s->video;
    rtsp_rtp_packet_t p;
    uint32_t elapsed = (esp_timer_get_time() - s->service->src.start_time_us) / 1000;
    if (!rtsp_rtp_parse(&t->clock, data, len, t->payload, video ? 90 : 8, elapsed, &p)) {
        return;
    }
    if (p.gap) {
        t->gaps++;
    }
    esp_media_frame_t frame = {
        .track_id = video ? RTSP_TRACK_VIDEO_ID : RTSP_TRACK_AUDIO_ID,
        .type = video ? ESP_MEDIA_TRACK_TYPE_VIDEO : ESP_MEDIA_TRACK_TYPE_AUDIO,
        .pts = t->clock.pts,
        .dts = t->clock.dts,
    };
    if (video) {
        if (!rtsp_h264_push(&s->frame, &p)) {
            // Before the first IDR, intact predicted pictures cannot be decoded.
            // Keep counting damaged units and any loss after playback starts.
            if (p.marker && (s->frame.damaged || (t->delivered && s->frame.slice))) {
                t->drops++;
            }
            return;
        }
        frame.data = s->frame.data;
        frame.size = s->frame.size;
        if (s->frame.key) {
            frame.flags = ESP_MEDIA_FRAME_FLAG_KEY;
            frame.data = s->frame.data - s->config_len;
            frame.size += s->config_len;
        }
    } else {
        frame.data = (uint8_t *)p.data;
        frame.size = p.size;
    }
    // One G.711 packet interval lets a concurrent consumer release its slot.
    // Do not block the shared control and media reader on a stalled decoder.
    esp_err_t ret = esp_media_track_write_frame(s->service->src.mngr, &frame, TRACK_WAIT_MS);
    if (ret == ESP_OK) {
        t->delivered = true;
        t->last_media = now_ms();
    } else {
        if (!t->write_failures) {
            ESP_LOGW(TAG, "First %s write failure at %u ms (%d)", video ? "video" : "audio", (unsigned)elapsed, ret);
        }
        t->write_failures++;
        t->drops++;
        if (video) {
            s->frame.wait_key = true;
        }
    }
}

static void pop_pending(rtsp_live_t *s, live_track_t *t)
{
    pending_rtp_t *p = t->pending;
    t->pending = p->next;
    if (s) {
        receive_rtp(s, t, p->data, p->len);
    }
    free(p);
}

static void drain_pending(rtsp_live_t *s, live_track_t *t)
{
    while (t->pending) {
        pop_pending(s, t);
    }
}

static void reorder_timeout(rtsp_live_t *s, live_track_t *t, struct timeval *timeout)
{
    if (!t->pending) {
        return;
    }
    int64_t remaining = t->reorder_deadline - now_ms();
    if (remaining <= 0) {
        drain_pending(s, t);
    } else if (remaining * 1000 < timeout->tv_usec) {
        timeout->tv_usec = remaining * 1000;
    }
}

// Keep the clock at the last contiguous sequence number. Only allocate on
// a short UDP gap. A duplicate or another gap must not extend the deadline.
static void receive_udp(rtsp_live_t *s, live_track_t *t, size_t len)
{
    if (len < 12) {
        return;
    }
    uint16_t seq = (s->packet[2] << 8) | s->packet[3];
    if (!t->pending && (!t->clock.started || seq == t->clock.next)) {
        receive_rtp(s, t, s->packet, len);
        return;
    }
    rtsp_rtp_clock_t clock = t->clock;
    rtsp_rtp_packet_t packet;
    if (!rtsp_rtp_parse(&clock, s->packet, len, t->payload, t == &s->video ? 90 : 8, 0, &packet)) {
        return;
    }
    if (packet.restart) {
        drain_pending(NULL, t);
    } else if (packet.gap) {
        if ((uint16_t)(seq - t->clock.next) <= UDP_BURST && len <= REORDER_MAX_SIZE) {
            pending_rtp_t **pos = &t->pending;
            while (*pos && (int16_t)((*pos)->seq - seq) < 0) {
                pos = &(*pos)->next;
            }
            if (*pos && (*pos)->seq == seq) {
                return;
            }
            pending_rtp_t *p = malloc(sizeof(*p) + len);
            if (p) {
                if (!t->pending) {
                    t->reorder_deadline = now_ms() + REORDER_MS;
                }
                p->seq = seq;
                p->len = len;
                memcpy(p->data, s->packet, len);
                p->next = *pos;
                *pos = p;
                return;
            }
        }
        // On allocation failure or window overflow, deliver the oldest
        // packet first. Never discard an earlier arrival behind the queue.
        while (t->pending && (int16_t)(t->pending->seq - seq) < 0) {
            pop_pending(s, t);
        }
        if (t->pending && t->pending->seq == seq) {
            return;
        }
    }
    receive_rtp(s, t, s->packet, len);
    while (t->pending && t->pending->seq == t->clock.next) {
        pop_pending(s, t);
    }
}

static bool read_control(rtsp_live_t *s, int64_t deadline, bool closing)
{
    uint8_t prefix[3];
    if (!take(s, prefix, 1, deadline, closing)) {
        return false;
    }
    if (*prefix == 'R') {
        if (!read_reply(s, deadline, closing)) {
            return false;
        }
        // OPTIONS can still be in flight when TEARDOWN is sent.
        if (s->reply_seq < s->seq) {
            return true;
        }
        s->reply_deadline = 0;
        return !closing;
    }
    if (*prefix != '$' || !s->tcp || !take(s, prefix, 3, deadline, closing)) {
        return false;
    }
    size_t len = (prefix[1] << 8) | prefix[2];
    if (len > sizeof(s->packet) || !take(s, s->packet, len, deadline, closing)) {
        return false;
    }
    if (closing) {
        return true;
    }
    if (*prefix == s->video.channel) {
        receive_rtp(s, &s->video, s->packet, len);
    } else if (s->audio.payload >= 0 && *prefix == s->audio.channel) {
        receive_rtp(s, &s->audio, s->packet, len);
    }
    return true;
}

static bool pump(rtsp_live_t *s)
{
    int64_t start = now_ms();
    int64_t keepalive = start + s->interval_ms;
    s->video.last_media = s->audio.last_media = start;
    int max_fd = s->fd;
    live_track_t *tracks[] = {&s->video, &s->audio};
    fd_set watch;
    FD_ZERO(&watch);
    FD_SET(s->fd, &watch);
    for (int i = 0; i < 2; ++i) {
        for (int port = 0; port < 2; ++port) {
            int fd = tracks[i]->udp[port];
            if (fd >= 0) {
                FD_SET(fd, &watch);
                if (fd > max_fd) {
                    max_fd = fd;
                }
            }
        }
    }
    while (!atomic_load(&s->stop)) {
        int64_t now = now_ms();
        if ((s->reply_deadline && now >= s->reply_deadline) ||
            now - s->video.last_media >= MEDIA_TIMEOUT_MS ||
            (s->audio.payload >= 0 && now - s->audio.last_media >= MEDIA_TIMEOUT_MS)) {
            s->error = ESP_ERR_TIMEOUT;
            return false;
        }
        if (!s->reply_deadline && now >= keepalive) {
            if (!send_method(s, "OPTIONS", s->base, "")) {
                return false;
            }
            s->reply_deadline = now_ms() + IO_TIMEOUT_MS;
            keepalive = now_ms() + s->interval_ms;
        }
        if (s->begin != s->end) {
            if (!read_control(s, now_ms() + IO_TIMEOUT_MS, false)) {
                return false;
            }
            continue;
        }
        fd_set ready = watch;
        struct timeval timeout = {.tv_usec = 100000};
        reorder_timeout(s, &s->video, &timeout);
        reorder_timeout(s, &s->audio, &timeout);
        if (select(max_fd + 1, &ready, NULL, NULL, &timeout) < 0) {
            return false;
        }
        if (FD_ISSET(s->fd, &ready) && !read_control(s, now_ms() + IO_TIMEOUT_MS, false)) {
            return false;
        }
        for (int i = 0; i < 2; ++i) {
            // Read both sockets. On zero-copy Wi-Fi each queued sender
            // report holds one RX buffer until recv() releases its pbuf.
            for (int port = 0; port < 2; ++port) {
                int fd = tracks[i]->udp[port];
                if (fd >= 0 && FD_ISSET(fd, &ready)) {
                    for (int j = 0; j < UDP_BURST; ++j) {
                        int n = recv(fd, s->packet, sizeof(s->packet), MSG_DONTWAIT);
                        if (n <= 0) {
                            break;
                        }
                        if (port == 0) {
                            receive_udp(s, tracks[i], n);
                        }
                    }
                }
            }
        }
    }
    return true;
}
