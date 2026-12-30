/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <assert.h>
#include <string.h>

#include "sip_dtmf.h"

static bool feed_rfc2833(sip_dtmf_state_t *st, uint8_t event, bool end, uint16_t duration,
                         int64_t ms, char *out)
{
    unsigned char pkt[4] = {
        event,
        (unsigned char)((end ? 0x80U : 0x00U) | 0x0AU),
        (unsigned char)(duration >> 8),
        (unsigned char)(duration & 0xFFU),
    };
    return sip_dtmf_decode(st, pkt, sizeof(pkt), ms * 1000LL, out);
}

static void test_normal_and_redundant_end(void)
{
    sip_dtmf_state_t st = {0};
    char d = 0;

    assert(feed_rfc2833(&st, 9, false, 160, 20, &d) && d == '9');
    for (uint16_t dur = 320; dur <= 1120; dur += 160) {
        assert(!feed_rfc2833(&st, 9, false, dur, dur / 8, &d));
    }
    assert(!feed_rfc2833(&st, 9, true, 1280, 160, &d));
    assert(!feed_rfc2833(&st, 9, true, 1280, 180, &d));
    assert(!feed_rfc2833(&st, 9, true, 1280, 200, &d));

    /* Back-to-back press of the same key after >= 80 ms pause */
    assert(feed_rfc2833(&st, 9, false, 160, 270, &d) && d == '9');
    assert(!feed_rfc2833(&st, 9, true, 1280, 410, &d));

    /* Different key immediately emits */
    assert(feed_rfc2833(&st, 11, false, 160, 440, &d) && d == '#');
}

static void test_udp_out_of_order_and_lost_end(void)
{
    sip_dtmf_state_t st = {0};
    char d = 0;

    /* Mid-tone UDP reorder: dur=480 arrives before dur=160 and dur=320 */
    assert(feed_rfc2833(&st, 5, false, 480, 60, &d) && d == '5');
    assert(!feed_rfc2833(&st, 5, false, 160, 65, &d));
    assert(!feed_rfc2833(&st, 5, false, 320, 70, &d));

    /* Late mid-tone packet arriving right after End packet */
    assert(!feed_rfc2833(&st, 5, true, 1280, 160, &d));
    assert(!feed_rfc2833(&st, 5, false, 1120, 170, &d));

    /* Lost End packet: only first packet of first press arrived, then user presses '5' again 350 ms later */
    memset(&st, 0, sizeof(st));
    assert(feed_rfc2833(&st, 5, false, 160, 20, &d) && d == '5');
    assert(feed_rfc2833(&st, 5, false, 160, 380, &d) && d == '5');
    /* Even if new press lost its first packet so duration >= previous residual duration */
    memset(&st, 0, sizeof(st));
    assert(feed_rfc2833(&st, 5, false, 160, 20, &d) && d == '5');
    assert(feed_rfc2833(&st, 5, false, 320, 400, &d) && d == '5');
}

static void test_non_dtmf_and_string_filter(void)
{
    sip_dtmf_state_t st = {0};
    char d = 0;

    /* 4-byte non-DTMF RFC 2833 events (16..255) with printable ASCII bytes must NOT leak */
    unsigned char flash[4] = {16, '5', '9', '#'};
    unsigned char fax[4] = {36, 0x8A, 'A', '1'};
    assert(!sip_dtmf_decode(&st, flash, 4, 1000, &d));
    assert(!sip_dtmf_decode(&st, fax, 4, 2000, &d));

    /* Arbitrary binary or non-DTMF strings are rejected */
    const unsigned char junk[] = {'x', 'y', 'z', '1', '2'};
    assert(!sip_dtmf_decode(&st, junk, sizeof(junk), 3000, &d));
    assert(!sip_dtmf_decode(&st, (const unsigned char *)"DTMF-16", 7, 4000, &d));

    /* Valid "DTMF-<id>" and "DTMF-<char>" payloads */
    assert(sip_dtmf_decode(&st, (const unsigned char *)"DTMF-5", 6, 5000, &d) && d == '5');
    assert(sip_dtmf_decode(&st, (const unsigned char *)"DTMF-10", 7, 6000, &d) && d == '*');
    assert(sip_dtmf_decode(&st, (const unsigned char *)"DTMF-15\0", 8, 7000, &d) && d == 'D');
    assert(sip_dtmf_decode(&st, (const unsigned char *)"DTMF-#", 6, 8000, &d) && d == '#');
}

int main(void)
{
    test_normal_and_redundant_end();
    test_udp_out_of_order_and_lost_end();
    test_non_dtmf_and_string_filter();
    return 0;
}
