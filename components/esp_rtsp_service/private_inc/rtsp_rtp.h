/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

/** FIXME: Temporary unicast RTP parser for setup.src.live_h264 until
 *  esp_media_protocols exposes client RTP timestamps and H.264 reassembly. **/

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t  stamp;
    uint16_t  next;
    bool      started;
    uint32_t  pts;
    uint32_t  dts;
    uint32_t  ssrc;
    int64_t   ticks;
} rtsp_rtp_clock_t;

typedef struct {
    const uint8_t *data;
    size_t         size;
    bool           marker;
    bool           gap;
    bool           new_stamp;
    bool           restart;
} rtsp_rtp_packet_t;

typedef struct {
    uint8_t *data;
    size_t   capacity;
    size_t   size;
    uint8_t  fragment;
    bool     key;
    bool     slice;
    bool     parameters;
    bool     complete;
    bool     damaged;
    bool     wait_key;
} rtsp_h264_t;

/* One clock per SSRC, rate in ticks per millisecond. */
bool rtsp_rtp_parse(rtsp_rtp_clock_t *clock, const uint8_t *buf, size_t len, uint8_t payload,
                    unsigned rate, uint32_t now_ms, rtsp_rtp_packet_t *packet);

/* Returns true only for a complete Annex B access unit. Consume before the next call. */
bool rtsp_h264_push(rtsp_h264_t *frame, const rtsp_rtp_packet_t *packet);
