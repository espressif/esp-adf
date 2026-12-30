/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

/** FIXME: Move RTP clock tracking and H.264 FU-A/STAP-A reassembly into
 *  esp_media_protocols once __esp_rtsp_receive_{audio,video} expose RTP PTS. **/

#include <string.h>
#include "rtsp_rtp.h"

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static bool append(rtsp_h264_t *f, const uint8_t *data, size_t n)
{
    if (n > f->capacity - f->size) {
        return false;
    }
    memcpy(f->data + f->size, data, n);
    f->size += n;
    return true;
}

static bool nal(rtsp_h264_t *f, const uint8_t *data, size_t n)
{
    static const uint8_t start[] = {0, 0, 0, 1};
    if (!n || (data[0] & 0x80)) {
        return false;
    }
    unsigned type = data[0] & 31;
    f->slice |= type == 1 || type == 5;
    f->key |= type == 5;
    f->parameters |= type == 7 || type == 8;
    return type && type < 24 && append(f, start, sizeof(start)) && append(f, data, n);
}

static bool unpack(rtsp_h264_t *f, const uint8_t *data, size_t n)
{
    if (!n || (data[0] & 0x80)) {
        return false;
    }
    unsigned type = data[0] & 31;
    if (type == 28) {  /* RFC 6184 FU-A */
        if (n < 3 || (data[1] & 0xc0) == 0xc0) {
            return false;
        }
        uint8_t header = (data[0] & 0xe0) | (data[1] & 31);
        if (data[1] & 0x80) {
            if (f->fragment || !nal(f, &header, 1)) {
                return false;
            }
            f->fragment = header;
        } else if (!f->fragment || f->fragment != header) {
            return false;
        }
        if (data[1] & 0x40) {
            f->fragment = 0;
        }
        return append(f, data + 2, n - 2);
    }
    if (f->fragment) {
        return false;
    }
    if (type == 24) {  /* STAP-A */
        size_t pos = 1;
        while (n - pos >= 2) {
            size_t size = read_be16(data + pos);
            pos += 2;
            if (size > n - pos || !nal(f, data + pos, size)) {
                return false;
            }
            pos += size;
        }
        return pos > 1 && pos == n;
    }
    return nal(f, data, n);
}

bool rtsp_rtp_parse(rtsp_rtp_clock_t *clock, const uint8_t *buf, size_t len, uint8_t payload,
                    unsigned rate, uint32_t now_ms, rtsp_rtp_packet_t *packet)
{
    if (len < 12 || (buf[0] >> 6) != 2 || (buf[1] & 127) != payload || !rate) {
        return false;
    }
    size_t pos = 12 + 4 * (buf[0] & 15);
    if (buf[0] & 0x10) {
        if (len < pos + 4) {
            return false;
        }
        pos += 4 + 4 * read_be16(buf + pos + 2);
    }
    if (buf[0] & 0x20) {
        uint8_t padding = buf[len - 1];
        if (!padding || padding > len) {
            return false;
        }
        len -= padding;
    }
    if (pos >= len) {
        return false;
    }
    uint16_t seq = read_be16(buf + 2);
    uint32_t stamp = ((uint32_t)read_be16(buf + 4) << 16) | read_be16(buf + 6);
    uint32_t ssrc = ((uint32_t)read_be16(buf + 8) << 16) | read_be16(buf + 10);
    bool changed = clock->started && ssrc != clock->ssrc;
    if (clock->started && !changed && (int16_t)(seq - clock->next) < 0) {
        return false;  /* Duplicate or late packet within the same source */
    }
    /* In transmission order PTS may move backwards (e.g. B pictures).
     * Signed modular distance also covers a forward wrap through zero. */
    int64_t delta = (int32_t)(stamp - clock->stamp);
    int64_t limit = (int64_t)rate * 10000;
    bool restart = changed || (clock->started && (delta > limit || delta < -limit));
    *packet = (rtsp_rtp_packet_t) {
        .data = buf + pos,
        .size = len - pos,
        .marker = (buf[1] & 128) != 0,
        .gap = clock->started && !restart && seq != clock->next,
        .new_stamp = !clock->started || restart || stamp != clock->stamp,
        .restart = restart,
    };
    if (!clock->started || restart) {
        clock->ticks = (int64_t)now_ms * rate;
        clock->dts = now_ms;
    } else {
        clock->ticks += delta;
    }
    clock->pts = clock->ticks > 0 ? (uint32_t)(clock->ticks / rate) : 0;
    if ((int32_t)(clock->pts - clock->dts) > 0) {
        clock->dts = clock->pts;
    }
    clock->ssrc = ssrc;
    clock->stamp = stamp;
    clock->next = seq + 1;
    clock->started = true;
    return true;
}

bool rtsp_h264_push(rtsp_h264_t *f, const rtsp_rtp_packet_t *p)
{
    if (p->new_stamp) {
        /* Parameter-only packets can have their own marker and timestamp.
         * Carry intact in-band configuration forward to the next picture. */
        if (p->restart || p->gap || f->damaged || f->fragment || f->slice || !f->parameters) {
            f->size = 0;
            f->parameters = false;
        }
        f->wait_key |= p->restart || f->damaged || f->fragment || p->gap || (f->slice && !f->complete);
        f->complete = false;
        f->slice = f->key = f->damaged = false;
        f->fragment = 0;
    }
    if (p->gap || f->complete || f->damaged || !unpack(f, p->data, p->size) || (p->marker && f->fragment)) {
        f->damaged = f->wait_key = true;
        return false;
    }
    if (!p->marker || !f->slice || (f->wait_key && !f->key)) {
        return false;
    }
    f->complete = true;
    f->wait_key = false;
    return true;
}
