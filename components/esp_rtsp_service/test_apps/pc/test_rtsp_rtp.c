/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <assert.h>
#include <string.h>
#include "rtsp_rtp.h"

static void clock_wrap_and_extensions(void)
{
    rtsp_rtp_clock_t c = {0};
    rtsp_rtp_packet_t p;
    uint8_t raw[] = {
        0xb1, 0xe0, 255, 255, 255, 255, 255, 255, 1, 2, 3, 4, 0, 0, 0, 1,
        0, 0, 0, 1, 0, 0, 0, 0, 0x65, 7, 8, 0, 2};
    for (unsigned i = 0; i < sizeof(raw) - 2; i++) {
        assert(!rtsp_rtp_parse(&c, raw, i, 96, 90, 30, &p));
    }
    assert(!rtsp_rtp_parse(&c, raw, sizeof(raw), 8, 90, 30, &p));
    assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 30, &p));
    assert(p.marker && p.new_stamp && !p.gap && p.size == 3 && *p.data == 0x65 && c.pts == 30);
    assert(!rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 30, &p));
    memset(raw + 2, 0, 6);
    raw[7] = 89;
    assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 900, &p));
    assert(c.pts == 31 && !p.gap);
    raw[3] = 2;
    assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 901, &p));
    assert(p.gap && !p.new_stamp);
}

static void fragments_and_loss(void)
{
    uint8_t buf[32];
    rtsp_h264_t f = {.data = buf, .capacity = sizeof(buf), .wait_key = true};
    const uint8_t first[] = {0x7c, 0x85, 1};
    const uint8_t last[] = {0x7c, 0x45, 2};
    const uint8_t p_slice[] = {0x41, 0x80};
    const uint8_t aggregation_packet[] = {0x78, 0, 2, 0x67, 3, 0, 2, 0x65, 4};
    const uint8_t expected[] = {0, 0, 0, 1, 0x65, 1, 2};
    rtsp_rtp_packet_t p = {.data = first, .size = sizeof(first), .new_stamp = true};
    assert(!rtsp_h264_push(&f, &p));
    p = (rtsp_rtp_packet_t) {.data = last, .size = sizeof(last), .marker = true};
    assert(rtsp_h264_push(&f, &p) && f.key && f.size == sizeof(expected));
    assert(!memcmp(buf, expected, sizeof(expected)));
    p.gap = true;
    assert(!rtsp_h264_push(&f, &p));
    p = (rtsp_rtp_packet_t) {.data = p_slice, .size = sizeof(p_slice), .marker = true, .new_stamp = true};
    assert(!rtsp_h264_push(&f, &p));
    p.data = aggregation_packet;
    p.size = sizeof(aggregation_packet) - 1;
    assert(!rtsp_h264_push(&f, &p));
    p.size++;
    assert(rtsp_h264_push(&f, &p) && f.key && f.size == 12);
    f.capacity = 11;
    assert(!rtsp_h264_push(&f, &p));
}

static void reordered_pts_and_restart(void)
{
    rtsp_rtp_clock_t c = {0};
    rtsp_rtp_packet_t p;
    uint8_t raw[] = {0x80, 0xe0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x65};
    uint16_t stamps[] = {0, 6000, 3000, 9000};
    uint32_t pts[] = {0, 66, 33, 100};
    for (int i = 0; i < 4; ++i) {
        raw[3] = i;
        raw[6] = stamps[i] >> 8;
        raw[7] = stamps[i];
        assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 0, &p));
        assert(!p.restart && c.pts == pts[i] && c.dts == (i == 2 ? 66 : pts[i]));
    }
    raw[2] = raw[3] = 0;
    raw[11] = 2;
    assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 140, &p));
    assert(p.restart && !p.gap && p.new_stamp && c.pts == 140);
    raw[3]++;
    raw[4] = 60;
    assert(rtsp_rtp_parse(&c, raw, sizeof(raw), 96, 90, 160, &p));
    assert(p.restart && c.pts == 160);
}

static void inband_parameters(void)
{
    uint8_t buf[32], data[] = {0x67, 1};
    rtsp_h264_t f = {.data = buf, .capacity = sizeof(buf), .wait_key = true};
    rtsp_rtp_packet_t p = {.marker = true, .new_stamp = true, .data = data, .size = sizeof(data)};
    assert(!rtsp_h264_push(&f, &p));
    data[0] = 0x68;
    assert(!rtsp_h264_push(&f, &p));
    data[0] = 0x65;
    assert(rtsp_h264_push(&f, &p) && f.size == 18);
    assert(buf[4] == 0x67 && buf[10] == 0x68 && buf[16] == 0x65);
    p.restart = true;
    data[0] = 0x41;
    assert(!rtsp_h264_push(&f, &p) && f.wait_key);
}

int main(void)
{
    reordered_pts_and_restart();
    inband_parameters();
    clock_wrap_and_extensions();
    fragments_and_loss();
    return 0;
}
