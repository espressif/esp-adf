/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define SIP_DTMF_TICK_US           125LL
#define SIP_DTMF_JITTER_US         (250 * 1000LL)
#define SIP_DTMF_SILENCE_RESET_US  (300 * 1000LL)
#define SIP_DTMF_END_GUARD_US      (80 * 1000LL)

/**
 * @brief  RFC 2833 DTMF deduplication state guarded by downlink.lock
 */
typedef struct {
    int64_t   tone_start_us;  /*!< Reconstructed start timestamp of the current tone */
    int64_t   last_pkt_us;    /*!< Arrival timestamp of the latest packet in the current tone */
    uint16_t  max_duration;   /*!< Highest RFC 2833 duration seen for the current tone */
    uint8_t   event;          /*!< Current RFC 2833 event code (0..15) */
    bool      have_tone;      /*!< True after at least one valid tone in this call */
    bool      end_seen;       /*!< True after an RFC 2833 End packet for the current tone */
} sip_dtmf_state_t;

static inline bool sip_dtmf_decode(sip_dtmf_state_t *st, const unsigned char *data, int len,
                                   int64_t now_us, char *out_digit)
{
    static const char k_digits[] = "0123456789*#ABCD";
    if (st == NULL || data == NULL || len <= 0 || out_digit == NULL) {
        return false;
    }

    if (len == 4) {
        uint8_t event = data[0];
        if (event >= sizeof(k_digits) - 1) {
            return false;
        }
        bool end = (data[1] & 0x80U) != 0U;
        uint16_t duration = (uint16_t)(((uint16_t)data[2] << 8) | (uint16_t)data[3]);
        int64_t pkt_start_us = now_us - (int64_t)duration * SIP_DTMF_TICK_US;
        bool same_tone = false;

        if (st->have_tone && event == st->event) {
            if (!st->end_seen) {
                if (now_us - st->last_pkt_us <= SIP_DTMF_SILENCE_RESET_US &&
                    pkt_start_us - st->tone_start_us <= SIP_DTMF_JITTER_US) {
                    same_tone = true;
                }
            } else {
                int64_t tone_end_us = st->tone_start_us + (int64_t)st->max_duration * SIP_DTMF_TICK_US;
                if (pkt_start_us < tone_end_us + SIP_DTMF_END_GUARD_US) {
                    same_tone = true;
                }
            }
        }

        if (same_tone) {
            st->last_pkt_us = now_us;
            if (pkt_start_us < st->tone_start_us) {
                st->tone_start_us = pkt_start_us;
            }
            if (duration > st->max_duration) {
                st->max_duration = duration;
            }
            if (end) {
                st->end_seen = true;
            }
            return false;
        }

        st->have_tone = true;
        st->event = event;
        st->end_seen = end;
        st->max_duration = duration;
        st->tone_start_us = pkt_start_us;
        st->last_pkt_us = now_us;
        *out_digit = k_digits[event];
        return true;
    }

    if (len >= 6 && memcmp(data, "DTMF-", 5) == 0) {
        size_t slen = (size_t)(len - 5);
        const unsigned char *s = data + 5;
        while (slen > 0 && s[slen - 1] == '\0') {
            slen--;
        }
        if (slen == 1) {
            char c = (char)s[0];
            if ((c >= '0' && c <= '9') || c == '*' || c == '#' || (c >= 'A' && c <= 'D')) {
                *out_digit = c;
                return true;
            }
        } else if (slen == 2 && s[0] == '1' && s[1] >= '0' && s[1] <= '5') {
            *out_digit = k_digits[10 + (s[1] - '0')];
            return true;
        }
    }
    return false;
}

#ifdef __cplusplus
}
#endif  /* __cplusplus */
