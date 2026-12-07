/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  A tone of 997 Hz, encoded on the board frame by frame
 */
typedef struct {
    uint8_t  *data;           /*!< Encoded frames back to back */
    uint32_t *offsets;        /*!< Byte offset of every frame and of the end of the last one */
    uint32_t  frame_samples;  /*!< Samples of one channel in one encoded frame */
    uint32_t  frames;         /*!< Encoded frames */
} ut_tone_t;

/**
 * @brief  Release the frames of a tone
 *
 * @param[in]  tone  Tone to release; its fields are cleared
 */
void ut_tone_free(ut_tone_t *tone);

/**
 * @brief  Encode a tone as A2DP carries SBC: joint stereo, 44.1 kHz, 128 samples a frame
 *
 * @param[out]  tone    Receives the frames
 * @param[in]   frames  Frames to encode
 */
void ut_tone_encode_sbc(ut_tone_t *tone, uint32_t frames);

/**
 * @brief  Encode a tone as SBC in the mono channel mode: 44.1 kHz, 128 samples a frame
 *
 * @param[out]  tone    Receives the frames
 * @param[in]   frames  Frames to encode
 */
void ut_tone_encode_sbc_mono(ut_tone_t *tone, uint32_t frames);

/**
 * @brief  Encode a tone as the hands-free profile carries it: mSBC, 16 kHz mono, 120 samples a frame
 *
 * @param[out]  tone    Receives the frames
 * @param[in]   frames  Frames to encode
 */
void ut_tone_encode_msbc(ut_tone_t *tone, uint32_t frames);

/**
 * @brief  Encode a tone as A2DP carries AAC: AAC-LC frames without ADTS header, 1024 samples each
 *
 * @param[out]  tone    Receives the frames
 * @param[in]   frames  Frames to encode
 */
void ut_tone_encode_aac(ut_tone_t *tone, uint32_t frames);

/**
 * @brief  Encode a tone as LE Audio carries LC3
 *
 * @param[out]  tone         Receives the frames
 * @param[in]   frames       Frames to encode
 * @param[in]   sample_rate  Sample rate in Hz
 * @param[in]   channels     Channel count, 1 or 2
 * @param[in]   frame_dms    Frame duration in dms: 75 or 100
 * @param[in]   nbyte        Bytes per channel in one encoded frame
 */
void ut_tone_encode_lc3(ut_tone_t *tone, uint32_t frames, uint32_t sample_rate, uint8_t channels, uint8_t frame_dms,
                        uint16_t nbyte);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
