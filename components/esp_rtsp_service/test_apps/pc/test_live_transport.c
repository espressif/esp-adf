/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "rtsp_rtp.h"
typedef int esp_err_t;
#define ESP_ERR_TIMEOUT  263
#define ESP_LOGW(...)    ((void)0)
typedef struct {
    struct {
        int64_t  start_time_us;
        void    *mngr;
    } src;
} esp_rtsp_service_t;
typedef void *esp_transport_handle_t, *SemaphoreHandle_t;

static int64_t tick = 1, step;

static const char *wire;
static size_t left, chunk;
static atomic_bool *stop_on_timeout;
static int read_timeouts;
static int esp_transport_read(void *handle, char *data, int n, int timeout)
{
    assert(!handle && timeout > 0);
    if (stop_on_timeout) {
        read_timeouts++;
        tick += timeout;
        atomic_store(stop_on_timeout, true);
        return 0;
    }
    if (!left) {
        return -1;
    }
    size_t len = left < chunk ? left : chunk;
    if (len > (size_t)n) {
        len = n;
    }
    memcpy(data, wire, len);
    left -= len;
    wire += len;
    return (int)len;
}
static int esp_transport_write(void *handle, char *data, int n, int timeout)
{
    assert(!handle && data && timeout > 0);
    return n;
}

enum {
    ESP_OK,
    RTSP_TRACK_VIDEO_ID,
    RTSP_TRACK_AUDIO_ID,
    ESP_MEDIA_TRACK_TYPE_VIDEO,
    ESP_MEDIA_TRACK_TYPE_AUDIO,
    ESP_MEDIA_FRAME_FLAG_KEY
};
typedef struct {
    int       track_id, type, flags;
    uint32_t  pts, dts;
    uint8_t  *data;
    size_t    size;
} esp_media_frame_t;
static int64_t esp_timer_get_time(void)
{
    tick += step;
    return tick * 1000;
}
static int write_result;
static unsigned videos, audios;
static atomic_bool *stop_after_burst;
static int esp_media_track_write_frame(void *mngr, esp_media_frame_t *f, unsigned wait)
{
    assert(!mngr && f->data && f->size && wait == 20);
    if (f->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        assert(f->track_id == RTSP_TRACK_VIDEO_ID);
        videos++;
    } else {
        assert(f->track_id == RTSP_TRACK_AUDIO_ID && f->size == 3 && !memcmp(f->data, "aud", 3));
        audios++;
    }
    if (stop_after_burst && videos == 20 && audios == 20) {
        atomic_store(stop_after_burst, true);
    }
    return write_result;
}
#include "rtsp_live_reader.h"

static void drop_accounting(void)
{
    esp_rtsp_service_t svc = {0};
    uint8_t buf[64];
    rtsp_live_t s = {
        .service = &svc,
        .video.payload = 96,
        .frame = {.wait_key = true, .data = buf, .capacity = sizeof(buf)},
    };
    s.packet[0] = 0x80;
    s.packet[1] = 0x80 | 96;
    s.packet[12] = 0x41;
    receive_rtp(&s, &s.video, s.packet, 14);
    assert(!s.video.delivered && !s.video.drops);
    s.packet[3] = s.packet[7] = 1;
    s.packet[12] = 0x65;
    receive_rtp(&s, &s.video, s.packet, 14);
    assert(s.video.delivered && !s.video.drops);
    s.packet[3] = s.packet[7] = 3;
    s.packet[12] = 0x41;
    receive_rtp(&s, &s.video, s.packet, 14);
    assert(s.video.drops == 1 && s.video.gaps == 1 && !s.video.write_failures);
    s.packet[3] = s.packet[7] = 4;
    receive_rtp(&s, &s.video, s.packet, 14);
    assert(s.video.drops == 2 && s.video.gaps == 1);
    s.packet[3] = s.packet[7] = 5;
    s.packet[12] = 0x65;
    write_result = ESP_ERR_TIMEOUT;
    receive_rtp(&s, &s.video, s.packet, 14);
    assert(s.video.drops == 3 && s.video.write_failures == 1 && s.frame.wait_key);
    write_result = ESP_OK;
}

static void interleaved(void)
{
    static const char stream[] =
        "$\0\0\16\200\340\0\1\0\0\0\1\0\0\0\1\145\200$\1\0\4rtcp"
        "RTSP/1.0 200 OK\r\nCSeq: 5\r\nContent-Length: 3\r\n\r\nabc"
        "$\2\0\17\200\210\0\1\0\0\0\1\0\0\0\2aud$\3\0\4rtcp";
    for (chunk = 1; chunk <= sizeof(stream); chunk++) {
        esp_rtsp_service_t service = {0};
        uint8_t frame[64];
        rtsp_live_t s = {
            .service = &service,
            .tcp = true,
            .seq = 5,
            .video.payload = 96,
            .audio = {.channel = 2, .payload = 8},
            .frame = {.data = frame, .capacity = sizeof(frame)},
        };
        wire = stream;
        left = sizeof(stream) - 1;
        videos = audios = 0;
        for (int i = 0; i < 5; i++) {
            assert(read_control(&s, 2, false));
        }
        assert(!left && s.begin == s.end && videos == 1 && audios == 1);
    }
    rtsp_live_t s = {.tcp = true};
    wire = "$\0\0\5vid";
    left = 7;
    assert(!read_control(&s, 2, false));
    wire = "$\0\xff\xff";
    left = 4;
    assert(!read_control(&s, 2, false));
    assert(videos == 1 && audios == 1);
}

static void delayed_reply(void)
{
    static const char replies[] = "RTSP/1.0 200 OK\r\nCSeq: 5\r\nContent-Length: 3\r\n\r\nabc"
                                  "RTSP/1.0 200 OK\r\nCSeq: 6\r\n\r\n";
    rtsp_live_t s = {.seq = 6, .reply_deadline = 40};
    wire = replies;
    left = sizeof(replies) - 1;
    chunk = sizeof(replies);
    assert(read_control(&s, 2, true) && s.reply_deadline == 40);
    assert(!read_control(&s, 2, true) && !s.reply_deadline && s.begin == s.end);
    s = (rtsp_live_t) {.seq = 4};
    wire = replies;
    left = sizeof(replies) - 1;
    assert(!read_control(&s, 2, false));
}

static void missing_media(void)
{
    rtsp_live_t s = {.fd = 0, .interval_ms = KEEPALIVE_MS};
    atomic_init(&s.stop, false);
    step = MEDIA_TIMEOUT_MS;
    assert(!pump(&s) && s.error == ESP_ERR_TIMEOUT);
    s.error = 0;
    s.reply_deadline = tick + 2;
    step = 1;
    assert(!pump(&s) && s.error == ESP_ERR_TIMEOUT);
    step = 0;
}

static void datagrams(void)
{
    int control[2], pair[4][2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
    esp_rtsp_service_t service = {0};
    uint8_t frame[64];
    rtsp_live_t s = {
        .service = &service,
        .fd = control[0],
        .interval_ms = KEEPALIVE_MS,
        .video.payload = 96,
        .audio.payload = 8,
        .frame = {.data = frame, .capacity = sizeof(frame)},
    };
    stop_after_burst = &s.stop;
    atomic_init(&s.stop, false);
    for (int i = 0; i < 4; i++) {
        assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair[i]) == 0);
        live_track_t *t = i < 2 ? &s.video : &s.audio;
        t->udp[i & 1] = pair[i][0];
        for (int j = 0; j < 20; j++) {
            uint8_t packet[] = {0x80, 0x80 | t->payload, 0, j, 0, 0, 0, j, 0, 0, 0, 1, 0x65, 0x80, 0};
            if (i == 2) {
                memcpy(packet + 12, "aud", 3);
            }
            int len = i & 1 ? 3 : i == 0 ? 14
                                         : 15;
            assert(send(pair[i][1], packet, len, 0) == len);
        }
    }
    videos = audios = 0;
    // Stop after both RTP tracks have delivered their last packet.
    // If either control socket is missing from the watch set, recv below finds it.
    assert(pump(&s));
    stop_after_burst = NULL;
    assert(videos == 20 && audios == 20);
    for (int i = 0; i < 4; i++) {
        char b;
        assert(recv(pair[i][0], &b, 1, MSG_DONTWAIT) < 0);
        close(pair[i][0]);
        close(pair[i][1]);
    }
    close(control[0]);
    close(control[1]);
}
static void udp_audio(rtsp_live_t *s, uint16_t seq, uint8_t source)
{
    uint8_t packet[] = {0x80, 8, seq >> 8, seq, 0, 0, 0, seq, 0, 0, 0, source, 'a', 'u', 'd'};
    memcpy(s->packet, packet, sizeof(packet));
    receive_udp(s, &s->audio, sizeof(packet));
}

static void reorder_and_loss(void)
{
    esp_rtsp_service_t service = {0};
    rtsp_live_t s = {.service = &service, .audio.payload = 8};
    live_track_t *t = &s.audio;
    audios = 0;
    udp_audio(&s, 65534, 1);
    udp_audio(&s, 1, 1);
    udp_audio(&s, 0, 1);
    udp_audio(&s, 1, 1);
    assert(audios == 1 && t->clock.next == 65535);
    udp_audio(&s, 65535, 1);
    assert(audios == 4 && !t->gaps && !t->pending && t->clock.next == 2);
    udp_audio(&s, 3, 1);
    tick += REORDER_MS - 1;
    udp_audio(&s, 4, 1);
    struct timeval timeout = {.tv_usec = 100000};
    reorder_timeout(&s, t, &timeout);
    assert(timeout.tv_usec == 1000 && audios == 4);
    tick++;
    reorder_timeout(&s, t, &timeout);
    udp_audio(&s, 2, 1);
    assert(!t->pending && t->gaps == 1 && audios == 6);
    udp_audio(&s, 6, 1);
    udp_audio(&s, 5 + UDP_BURST + 1, 1);
    assert(!t->pending && t->gaps == 3 && audios == 8);
    udp_audio(&s, t->clock.next + 1, 1);
    udp_audio(&s, 1, 2);
    assert(!t->pending && t->clock.ssrc == 2 && audios == 9);
    udp_audio(&s, 3, 2);
    drain_pending(NULL, t);
    assert(!t->pending && audios == 9);
}

static void stop_aborts_control_read(void)
{
    rtsp_live_t s = {.tcp = true};
    atomic_init(&s.stop, false);
    wire = "$\0\0\16";
    left = 4;
    chunk = 4;
    assert(take(&s, s.packet, 4, tick + IO_TIMEOUT_MS, false));
    int64_t before = tick;
    stop_on_timeout = &s.stop;
    read_timeouts = 0;
    assert(!read_control(&s, before + IO_TIMEOUT_MS, false));
    stop_on_timeout = NULL;
    assert(read_timeouts == 1 && tick - before <= 250);

    /* During TEARDOWN (closing = true), s->stop is already true and must not abort reply draining */
    static const char reply[] = "RTSP/1.0 200 OK\r\nCSeq: 1\r\n\r\n";
    s.seq = 1;
    wire = reply;
    left = sizeof(reply) - 1;
    chunk = sizeof(reply);
    assert(!read_control(&s, tick + 1500, true) && s.reply_seq == 1);
}

int main(void)
{
    drop_accounting();
    interleaved();
    delayed_reply();
    missing_media();
    datagrams();
    reorder_and_loss();
    stop_aborts_control_read();
}
