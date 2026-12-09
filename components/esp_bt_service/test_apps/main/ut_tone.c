/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "unity.h"

#include "esp_aac_enc.h"
#include "esp_audio_enc.h"
#include "esp_lc3_enc.h"
#include "esp_sbc_enc.h"

#include "ut_tone.h"

#define TONE_HZ         997.0f
#define TONE_AMPLITUDE  20000

/* Encodes one frame of a tone at a time and keeps what the encoder writes. */
static void encode(ut_tone_t *tone, uint32_t frames, int channels, uint32_t sample_rate, int in_size, int out_size,
                   esp_audio_err_t (*process)(void *, esp_audio_enc_in_frame_t *, esp_audio_enc_out_frame_t *),
                   void *encoder)
{
    int16_t *pcm = malloc(in_size);
    uint8_t *packet = malloc(out_size);
    uint8_t *data = calloc(frames, (size_t)out_size);
    uint32_t *offsets = calloc(frames + 1, sizeof(*offsets));
    uint32_t used = 0;
    int samples = in_size / (2 * channels);

    TEST_ASSERT_NOT_NULL(pcm);
    TEST_ASSERT_NOT_NULL(packet);
    TEST_ASSERT_NOT_NULL(data);
    TEST_ASSERT_NOT_NULL(offsets);
    for (uint32_t f = 0; f < frames; f++) {
        for (int i = 0; i < samples; i++) {
            float phase = 6.2831853f * TONE_HZ * (float)(f * samples + i) / (float)sample_rate;
            int16_t value = (int16_t)(sinf(phase) * TONE_AMPLITUDE);

            for (int c = 0; c < channels; c++) {
                pcm[i * channels + c] = value;
            }
        }
        esp_audio_enc_in_frame_t in = {.buffer = (uint8_t *)pcm, .len = (uint32_t)in_size};
        esp_audio_enc_out_frame_t out = {.buffer = packet, .len = (uint32_t)out_size};
        TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, process(encoder, &in, &out));
        TEST_ASSERT_GREATER_THAN(0, out.encoded_bytes);
        offsets[f] = used;
        memcpy(data + used, packet, out.encoded_bytes);
        used += out.encoded_bytes;
    }
    offsets[frames] = used;
    free(pcm);
    free(packet);
    tone->data = data;
    tone->offsets = offsets;
    tone->frame_samples = samples;
    tone->frames = frames;
}

static void encode_sbc(ut_tone_t *tone, uint32_t frames, esp_sbc_ch_mode_t ch_mode, esp_sbc_mode_t mode,
                       uint32_t sample_rate, uint8_t bitpool, uint8_t block_length)
{
    esp_sbc_enc_config_t config = {
        .sbc_mode = mode,
        .allocation_method = ESP_SBC_ALLOC_LOUDNESS,
        .ch_mode = ch_mode,
        .sample_rate = sample_rate,
        .bits_per_sample = 16,
        .bitpool = bitpool,
        .block_length = block_length,
        .sub_bands_num = 8,
    };
    void *encoder = NULL;
    int in_size = 0;
    int out_size = 0;

    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_sbc_enc_open(&config, sizeof(config), &encoder));
    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_sbc_enc_get_frame_size(encoder, &in_size, &out_size));
    encode(tone, frames, (ch_mode == ESP_SBC_CH_MODE_MONO) ? 1 : 2, sample_rate, in_size, out_size,
           esp_sbc_enc_process, encoder);
    esp_sbc_enc_close(encoder);
}

void ut_tone_free(ut_tone_t *tone)
{
    free(tone->data);
    free(tone->offsets);
    tone->data = NULL;
    tone->offsets = NULL;
    tone->frame_samples = 0;
    tone->frames = 0;
}

void ut_tone_encode_sbc(ut_tone_t *tone, uint32_t frames)
{
    encode_sbc(tone, frames, ESP_SBC_CH_MODE_JOINT_STEREO, ESP_SBC_MODE_STD, 44100, 53, 16);
}

void ut_tone_encode_sbc_mono(ut_tone_t *tone, uint32_t frames)
{
    encode_sbc(tone, frames, ESP_SBC_CH_MODE_MONO, ESP_SBC_MODE_STD, 44100, 31, 16);
}

void ut_tone_encode_msbc(ut_tone_t *tone, uint32_t frames)
{
    encode_sbc(tone, frames, ESP_SBC_CH_MODE_MONO, ESP_SBC_MODE_MSBC, 16000, 26, 15);
}

void ut_tone_encode_aac(ut_tone_t *tone, uint32_t frames)
{
    esp_aac_enc_config_t config = {
        .sample_rate = 44100,
        .channel = 2,
        .bits_per_sample = 16,
        .bitrate = 128000,
        .adts_used = false,
    };
    void *encoder = NULL;
    int in_size = 0;
    int out_size = 0;

    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_aac_enc_open(&config, sizeof(config), &encoder));
    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_aac_enc_get_frame_size(encoder, &in_size, &out_size));
    encode(tone, frames, 2, 44100, in_size, out_size, esp_aac_enc_process, encoder);
    esp_aac_enc_close(encoder);
}

void ut_tone_encode_lc3(ut_tone_t *tone, uint32_t frames, uint32_t sample_rate, uint8_t channels, uint8_t frame_dms,
                        uint16_t nbyte)
{
    esp_lc3_enc_config_t config = {
        .sample_rate = sample_rate,
        .bits_per_sample = 16,
        .channel = channels,
        .frame_dms = frame_dms,
        .nbyte = nbyte,
        .len_prefixed = false,
    };
    void *encoder = NULL;
    int in_size = 0;
    int out_size = 0;

    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_lc3_enc_open(&config, sizeof(config), &encoder));
    TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_lc3_enc_get_frame_size(encoder, &in_size, &out_size));
    encode(tone, frames, channels, sample_rate, in_size, out_size, esp_lc3_enc_process, encoder);
    esp_lc3_enc_close(encoder);
}
