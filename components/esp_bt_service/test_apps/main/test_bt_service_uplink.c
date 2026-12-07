/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_OK                 link, unlink, request and the media control of every case
 *   ESP_ERR_INVALID_ARG    request without an output, a source without operations, a NULL service
 *   ESP_ERR_NOT_SUPPORTED  request and source of a stream that carries received audio, or of a foreign stream id
 *   ESP_ERR_INVALID_STATE  media control before the service runs
 *   ESP_FAIL               media control the package refuses
 *
 * The PCM comes from ut_pcm_source (a relink-recoverable test double that clears aborted
 * in get_provider(), unlike esp_audio_capture_service which recovers on service start or
 * esp_capture_service_enable_stream(..., true)), and the tones are encoded on the board
 * with the encoders of esp_audio_codec.
 */

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_aac_dec.h"
#include "esp_aac_enc.h"
#include "esp_fourcc.h"
#include "esp_lc3_dec.h"
#include "esp_lc3_enc.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_sbc_dec.h"
#include "esp_sbc_enc.h"
#include "esp_timer.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_scheduler.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"
#include "ut_pcm_source.h"
#include "ut_tone.h"

#define UT_TAG        "[esp_bt_service]"
#define SOURCE_VOICE  0
#define SOURCE_MEDIA  1
#define UL_VOICE      ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE
#define UL_MEDIA      ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA
#define SEND_ROLES    (ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT  \
                     | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF)
#define CALL          ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL
#define MEDIA         ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA
#define PACKET_MS     8
#define WAIT_MS       4000
#define SETTLE_MS     100
#define DECODE_BYTES  16384
#define MSBC_FRAME    57

/* ── What the package negotiates ─────────────────────────── */

static const esp_sbc_dec_cfg_t s_msbc_dec = {.sbc_mode = ESP_SBC_MODE_MSBC, .ch_num = 1, .enable_plc = true};

/* The hands-free uplink leaves the sample width at zero. */
static const esp_sbc_enc_config_t s_msbc_enc = {
    .sbc_mode          = ESP_SBC_MODE_MSBC,
    .allocation_method = ESP_SBC_ALLOC_LOUDNESS,
    .ch_mode           = ESP_SBC_CH_MODE_MONO,
    .sample_rate       = 16000,
    .bitpool           = 26,
    .block_length      = 15,
    .sub_bands_num     = 8,
};

static const esp_sbc_enc_config_t s_sbc_48_stereo = {
    .sbc_mode          = ESP_SBC_MODE_STD,
    .allocation_method = ESP_SBC_ALLOC_SNR,
    .ch_mode           = ESP_SBC_CH_MODE_STEREO,
    .sample_rate       = 48000,
    .bits_per_sample   = 16,
    .bitpool           = 53,
    .block_length      = 16,
    .sub_bands_num     = 8,
};

static const esp_sbc_enc_config_t s_sbc_44_mono = {
    .sbc_mode          = ESP_SBC_MODE_STD,
    .allocation_method = ESP_SBC_ALLOC_LOUDNESS,
    .ch_mode           = ESP_SBC_CH_MODE_MONO,
    .sample_rate       = 44100,
    .bits_per_sample   = 16,
    .bitpool           = 32,
    .block_length      = 16,
    .sub_bands_num     = 8,
};

static const esp_aac_enc_config_t s_aac_44_stereo = {
    .sample_rate     = 44100,
    .channel         = ESP_AUDIO_DUAL,
    .bits_per_sample = 16,
    .bitrate         = 128000,
    .adts_used       = false,
};

/* ── Streams of the fake package ─────────────────────────── */

static void emit_state(esp_bt_audio_stream_handle_t stream, esp_bt_audio_stream_state_t state)
{
    esp_bt_audio_event_stream_st_t st = {.stream_handle = stream, .state = state};

    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
}

static esp_bt_audio_stream_handle_t stream_open(esp_bt_audio_stream_dir_t direction, uint32_t context,
                                                esp_bt_audio_stream_profile_t profile,
                                                esp_bt_audio_stream_codec_type_t codec, uint32_t sample_rate,
                                                uint32_t channels, const void *codec_cfg, uint32_t codec_cfg_size)
{
    bt_service_audio_stream_t props = {
        .direction = direction,
        .profile = profile,
        .context = context,
        .codec_type = codec,
        .sample_rate = sample_rate,
        .channels = channels,
        .bits = 16,
        .codec_cfg_size = codec_cfg_size,
    };

    if (codec_cfg_size > 0) {
        memcpy(props.codec_cfg, codec_cfg, codec_cfg_size);
    }
    esp_bt_audio_stream_handle_t stream = fake_bt_stream_open(&props);
    TEST_ASSERT_NOT_NULL(stream);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    return stream;
}

/* The audio the device receives during a call: what paces the audio it sends. */
static esp_bt_audio_stream_handle_t call_downlink(void)
{
    return stream_open(ESP_BT_AUDIO_STREAM_DIR_SINK, CALL, ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_HFP,
                       ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_dec, sizeof(s_msbc_dec));
}

static esp_bt_audio_stream_handle_t uplink(uint32_t context, esp_bt_audio_stream_codec_type_t codec,
                                           uint32_t sample_rate, uint32_t channels, const void *codec_cfg,
                                           uint32_t codec_cfg_size)
{
    esp_bt_audio_stream_profile_t profile = ((context & CALL) != 0) ? ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_HFP
                                                                    : ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP;
    return stream_open(ESP_BT_AUDIO_STREAM_DIR_SOURCE, context, profile, codec, sample_rate, channels, codec_cfg,
                       codec_cfg_size);
}

static void wait_refs(esp_bt_audio_stream_handle_t stream, int refs)
{
    for (int waited = 0; fake_bt_stream_refs(stream) != refs && waited < 2000; waited += 5) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    TEST_ASSERT_EQUAL_MESSAGE(refs, fake_bt_stream_refs(stream), "stream references");
}

/* Ends the stream as the package does, waits until the service gave it back and frees it. */
static void end_downlink(esp_bt_audio_stream_handle_t stream)
{
    fake_bt_stream_finish(stream);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(stream);
}

static void end_uplink(esp_bt_audio_stream_handle_t stream)
{
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(stream);
}

/* Queues `count` received packets one by one, 8 ms apart, with one frame of call audio before each. */
static void call_packets(esp_bt_audio_stream_handle_t down, const ut_tone_t *tone, uint32_t first, uint32_t count,
                         ut_pcm_source_t *source)
{
    for (uint32_t f = first; f < first + count; f++) {
        if (source != NULL) {
            ut_source_push_tone(source, SOURCE_VOICE, 1);
        }
        fake_bt_stream_push(down, tone->data + tone->offsets[f], tone->offsets[f + 1] - tone->offsets[f]);
        vTaskDelay(pdMS_TO_TICKS(PACKET_MS));
    }
}

/* ── What the stream to send came out as ─────────────────── */

typedef struct {
    uint32_t  packets;    /*!< Packets taken from the stream */
    uint32_t  bytes;      /*!< Payload bytes */
    uint32_t  counted;    /*!< Decoded samples of the first channel that take part in the statistics */
    uint32_t  decoded;    /*!< Decoded samples of the first channel */
    uint32_t  crossings;  /*!< Sign changes of the first channel */
    int32_t   peak;       /*!< Largest sample magnitude */
    uint32_t  bad;        /*!< Packets the decoder rejected */
} ut_sent_t;

static const char *sent_text(const ut_sent_t *sent)
{
    static char text[160];

    snprintf(text, sizeof(text), "packets %" PRIu32 " bytes %" PRIu32 " counted %" PRIu32 " crossings %" PRIu32
                                 " decoded %" PRIu32 " peak %" PRId32 " bad %" PRIu32,
             sent->packets, sent->bytes, sent->counted, sent->crossings, sent->decoded, sent->peak, sent->bad);
    return text;
}

#define CHECK_SENT(condition, sent)  TEST_ASSERT_MESSAGE((condition), sent_text(&(sent)))

/* Frequency of the tone over the decoded audio, in thousandths of a hertz. */
static uint32_t tone_mhz(const ut_sent_t *sent, uint32_t sample_rate)
{
    return (sent->counted != 0) ? (uint32_t)((uint64_t)sent->crossings * sample_rate * 500 / sent->counted) : 0;
}

/* Decodes everything the service wrote to a stream so far, one frame a packet. */
static void decode_sent_codec(ut_sent_t *sent, esp_bt_audio_stream_handle_t stream, const void *cfg, uint32_t cfg_size,
                              esp_bt_audio_stream_codec_type_t codec, int channels)
{
    void *decoder = NULL;
    uint8_t *packet = malloc(FAKE_STREAM_DATA_MAX);
    int16_t *pcm = malloc(DECODE_BYTES);
    int32_t last = 0;
    int size;
    bool first = true;

    TEST_ASSERT_NOT_NULL(packet);
    TEST_ASSERT_NOT_NULL(pcm);
    memset(sent, 0, sizeof(*sent));
    if (codec == ESP_BT_AUDIO_STREAM_CODEC_AAC) {
        TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_aac_dec_open((void *)cfg, cfg_size, &decoder));
    } else if (codec == ESP_BT_AUDIO_STREAM_CODEC_LC3) {
        TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_lc3_dec_open((void *)cfg, cfg_size, &decoder));
    } else {
        TEST_ASSERT_EQUAL(ESP_AUDIO_ERR_OK, esp_sbc_dec_open((void *)cfg, cfg_size, &decoder));
    }
    while ((size = fake_bt_stream_take(stream, packet, FAKE_STREAM_DATA_MAX)) > 0) {
        esp_audio_dec_in_raw_t raw = {.buffer = packet, .len = (uint32_t)size};
        esp_audio_dec_out_frame_t frame = {.buffer = (uint8_t *)pcm, .len = DECODE_BYTES};
        esp_audio_dec_info_t info = {0};
        esp_audio_err_t ret = (codec == ESP_BT_AUDIO_STREAM_CODEC_AAC)
                                  ? esp_aac_dec_decode(decoder, &raw, &frame, &info)
                                  : (codec == ESP_BT_AUDIO_STREAM_CODEC_LC3)
                                        ? esp_lc3_dec_decode(decoder, &raw, &frame, &info)
                                        : esp_sbc_dec_decode(decoder, &raw, &frame, &info);

        sent->packets++;
        sent->bytes += (uint32_t)size;
        if (ret != ESP_AUDIO_ERR_OK || frame.decoded_size == 0) {
            sent->bad++;
            continue;
        }
        sent->decoded += (uint32_t)(frame.decoded_size / (size_t)(channels * 2));
        /* A decoder that starts in the middle of a tone rings in its first frame. */
        if (first) {
            first = false;
            continue;
        }
        for (size_t i = 0; i + (size_t)channels <= frame.decoded_size / sizeof(pcm[0]); i += channels) {
            int32_t sample = pcm[i];
            int32_t magnitude = (sample < 0) ? -sample : sample;

            sent->counted++;
            if (sample != 0) {
                if ((last < 0 && sample > 0) || (last > 0 && sample < 0)) {
                    sent->crossings++;
                }
                last = sample;
            }
            if (magnitude > sent->peak) {
                sent->peak = magnitude;
            }
        }
    }
    if (codec == ESP_BT_AUDIO_STREAM_CODEC_AAC) {
        esp_aac_dec_close(decoder);
    } else if (codec == ESP_BT_AUDIO_STREAM_CODEC_LC3) {
        esp_lc3_dec_close(decoder);
    } else {
        esp_sbc_dec_close(decoder);
    }
    free(packet);
    free(pcm);
}

static void decode_sent(ut_sent_t *sent, esp_bt_audio_stream_handle_t stream, const void *cfg, uint32_t cfg_size,
                        bool aac, int channels)
{
    decode_sent_codec(sent, stream, cfg, cfg_size,
                      aac ? ESP_BT_AUDIO_STREAM_CODEC_AAC : ESP_BT_AUDIO_STREAM_CODEC_SBC, channels);
}

/* The tone came through with its level. */
static void check_sent(const ut_sent_t *sent, uint32_t sample_rate)
{
    CHECK_SENT(sent->bad == 0, *sent);
    CHECK_SENT(sent->peak > 14000 && sent->peak < 26000, *sent);
    CHECK_SENT(tone_mhz(sent, sample_rate) > 970000 && tone_mhz(sent, sample_rate) < 1024000, *sent);
}

/* ── Setup ───────────────────────────────────────────────── */

/* Runs the service with the roles that send audio, and a PCM source that runs with it. */
static ut_pcm_source_t *begin(void)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(SEND_ROLES, 0, true, true);
    ut_start();
    ut_subscribe();

    ut_pcm_source_t *source = ut_source_create();
    TEST_ASSERT_NOT_NULL(source);
    TEST_ESP_OK(ut_source_start(source));
    return source;
}

/* Stops the service before the source goes: the service has to give every stream back first. */
static void end(ut_pcm_source_t *source)
{
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    ut_source_destroy(source);
    ut_destroy();
}

static esp_err_t link(ut_pcm_source_t *source, esp_media_stream_id_t stream, esp_media_stream_id_t sink_stream)
{
    return ut_source_link(source, stream, ut_service(), sink_stream);
}

static void wait_events(uint32_t count)
{
    for (uint32_t waited = 0; ut_events()->count < (int)count && waited < WAIT_MS; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_GREATER_OR_EQUAL((int)count, ut_events()->count);
}

static void wait_errors(uint32_t count)
{
    for (uint32_t waited = 0; ut_events()->stream_errors < count && waited < WAIT_MS; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(count, ut_events()->stream_errors);
}

static void wait_written(esp_bt_audio_stream_handle_t stream, uint32_t count)
{
    for (uint32_t waited = 0; (uint32_t)fake_bt_stream_written(stream) < count && waited < WAIT_MS; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_GREATER_OR_EQUAL(count, fake_bt_stream_written(stream));
}

/* ── Group 8: audio to send ──────────────────────────────── */

TEST_CASE("link - the streams that carry audio to send take a source and ask for track caches; other streams do not",
          UT_TAG)
{
    esp_media_provider_t provider = {.ops = NULL, .ctx = NULL};
    esp_media_provider_t no_ops = {0};
    esp_media_role_t role = ESP_MEDIA_ROLE_NONE;
    esp_media_service_request_t request = {.need_global_cache = true};
    esp_service_t *bt = NULL;

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(SEND_ROLES, 0, true, true);
    bt = ESP_SERVICE_BASE(ut_service());
    ut_pcm_source_t *source = ut_source_create();
    TEST_ASSERT_NOT_NULL(source);
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));

    /* The hands-free role receives and sends; the A2DP source role sends. */
    TEST_ESP_OK(esp_media_service_get_role(bt, &role));
    TEST_ASSERT_EQUAL((esp_media_role_t)(ESP_MEDIA_ROLE_SRC | ESP_MEDIA_ROLE_SINK), role);

    /* A source can link before the service runs. */
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source), SOURCE_MEDIA, &provider));
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_media_service_set_provider(bt, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_media_service_set_provider(bt, 4, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_set_provider(bt, UL_MEDIA, &no_ops));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_set_provider(NULL, UL_MEDIA, &provider));
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, NULL));

    TEST_ESP_OK(esp_media_service_get_request(bt, UL_VOICE, &request));
    TEST_ASSERT_FALSE(request.need_global_cache);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_media_service_get_request(bt, ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE, &request));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_media_service_get_request(bt, 4, &request));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_get_request(bt, UL_VOICE, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_get_request(NULL, UL_VOICE, &request));

    ut_source_destroy(source);
    ut_destroy();
}

TEST_CASE("link - a source that is linked while running is read at once, and is left alone once it is unlinked", UT_TAG)
{
    ut_source_stats_t stats = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(40, ut_source_push_tone(source, SOURCE_VOICE, 40));

    /* No stream is active and the source is still read: a capture source blocks its pipeline when nobody reads. */
    TEST_ASSERT_TRUE(ut_source_wait(source, SOURCE_VOICE, 40, 2000));
    ut_source_stats(source, SOURCE_VOICE, &stats);
    TEST_ASSERT_EQUAL(40, stats.frames);
    TEST_ASSERT_EQUAL(0, stats.aborts);

    TEST_ESP_OK(ut_source_unlink(source, ut_service(), UL_VOICE));
    ut_source_stats(source, SOURCE_VOICE, &stats);
    /* The reader that goes tells the source. */
    TEST_ASSERT_EQUAL(1, stats.aborts);

    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));
    vTaskDelay(pdMS_TO_TICKS(300));
    ut_source_stats(source, SOURCE_VOICE, &stats);
    TEST_ASSERT_EQUAL(40, stats.frames);

    end(source);
}

TEST_CASE("voice - an mSBC call answers every received packet with one 57-byte frame and the tone survives", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_STREAM_DIR_SOURCE, ut_events()->stream.direction);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 60, source);
    wait_written(up, 60);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(60, fake_bt_stream_written(up));

    decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    TEST_ASSERT_EQUAL(60, sent.packets);
    TEST_ASSERT_EQUAL(60 * MSBC_FRAME, sent.bytes);
    TEST_ASSERT_EQUAL(60 * 120, sent.decoded);
    check_sent(&sent, 16000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("voice - a source that falls behind leaves the packets of the link unsent and does not catch up with a burst",
          UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(10, ut_source_push_tone(source, SOURCE_VOICE, 10));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    /* No audio is captured during the call: only what was kept for its start is sent, one frame for 40 ms. */
    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 40, NULL);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(5, fake_bt_stream_written(up));

    /* Audio that is captured from now on is sent as it comes. */
    call_packets(down, &tone, 40, 40, source);
    wait_written(up, 45);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(45, fake_bt_stream_written(up));

    decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    TEST_ASSERT_EQUAL(45, sent.packets);
    check_sent(&sent, 16000);

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("media - SBC at 48 kHz stereo takes the PCM as it comes: one packet a frame of 128 samples", UT_TAG)
{
    esp_sbc_dec_cfg_t dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 2, .enable_plc = true};
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                             sizeof(s_sbc_48_stereo));
    wait_events(1);
    TEST_ASSERT_EQUAL(UL_MEDIA, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP, ut_events()->stream.profile);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    /* 480 ms of audio are 480 samples per channel and 10 ms frame, 128 of them in an SBC frame. */
    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_MEDIA, 48));
    wait_written(up, 180);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(180, fake_bt_stream_written(up));

    decode_sent(&sent, up, &dec, sizeof(dec), false, 2);
    TEST_ASSERT_EQUAL(180, sent.packets);
    TEST_ASSERT_EQUAL(180 * 128, sent.decoded);
    check_sent(&sent, 48000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up);
    end(source);
}

TEST_CASE("media - SBC at 44.1 kHz in mono is resampled and mixed down, and the tone survives", UT_TAG)
{
    esp_sbc_dec_cfg_t dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 1, .enable_plc = true};
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 1, &s_sbc_44_mono,
                                             sizeof(s_sbc_44_mono));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_MEDIA, 48));
    /* 480 ms at 44.1 kHz are 21168 samples in mono: 165 frames of 128 samples, less what the resampler delays. */
    wait_written(up, 164);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    int frames = fake_bt_stream_written(up);
    TEST_ASSERT_GREATER_OR_EQUAL(164, frames);
    TEST_ASSERT_LESS_OR_EQUAL(166, frames);

    decode_sent(&sent, up, &dec, sizeof(dec), false, 1);
    TEST_ASSERT_EQUAL(frames, sent.packets);
    TEST_ASSERT_EQUAL((uint32_t)frames * 128, sent.decoded);
    check_sent(&sent, 44100);

    end_uplink(up);
    end(source);
}

TEST_CASE("media - AAC at 44.1 kHz in stereo is resampled and sent as raw frames", UT_TAG)
{
    esp_aac_dec_cfg_t dec = {
        .sample_rate = 44100,
        .channel = 2,
        .bits_per_sample = 16,
        .no_adts_header = true,
    };
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_AAC, 44100, 2, &s_aac_44_stereo,
                                             sizeof(s_aac_44_stereo));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_MEDIA, 48));
    /* 480 ms at 44.1 kHz are 21168 samples a channel: 20 frames of 1024 samples and a rest. */
    wait_written(up, 20);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    int frames = fake_bt_stream_written(up);
    TEST_ASSERT_GREATER_OR_EQUAL(20, frames);
    TEST_ASSERT_LESS_OR_EQUAL(21, frames);

    decode_sent(&sent, up, &dec, sizeof(dec), true, 2);
    TEST_ASSERT_EQUAL(frames, sent.packets);
    TEST_ASSERT_EQUAL((uint32_t)frames * 1024, sent.decoded);
    check_sent(&sent, 44100);

    end_uplink(up);
    end(source);
}

TEST_CASE("format - a source of another format is reported once and nothing is sent", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 8000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_OPUS, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t call = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                               sizeof(s_msbc_enc));
    esp_bt_audio_stream_handle_t media = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                                sizeof(s_sbc_48_stereo));
    wait_events(3);
    /* Both streams are fed by their own task, so which one reports last is not fixed. */
    wait_errors(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_FORMAT, ut_events()->stream_error.error);

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 20, source);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(call));
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(media));
    /* Not a word more, and the streams are held until they end. */
    TEST_ASSERT_EQUAL(2, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(call));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(media));

    end_uplink(call);
    end_uplink(media);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("format - a stream that starts without a source is reported, and a source linked later is sent at once",
          UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    wait_errors(1);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream_error.stream);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 20, source);
    wait_written(up, 20);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);

    /* The call is still up when the service stops: the handle goes back before the package does. */
    ut_tone_free(&tone);
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(up));
    ut_source_destroy(source);
    fake_bt_stream_close(up);
    fake_bt_stream_close(down);
    ut_destroy();
}

TEST_CASE("codec - unknown codec and a broken codec configuration are reported, and the handle waits for the end of the stream",
          UT_TAG)
{
    static const uint8_t s_broken[3] = {1, 2, 3};
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t unknown = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_UNKNOWN, 16000, 1, &s_msbc_enc,
                                                  sizeof(s_msbc_enc));
    wait_events(2);
    wait_errors(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE, ut_events()->stream_error.error);

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 10, source);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(unknown));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(unknown));
    end_uplink(unknown);

    esp_bt_audio_stream_handle_t broken = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, s_broken,
                                                 sizeof(s_broken));
    wait_events(3);
    wait_errors(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(broken));

    end_uplink(broken);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("stream - a call that ended gives its handle back, and the next call is sent with the same encoder", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    ut_tone_encode_msbc(&tone, 200);

    for (int call = 0; call < 2; call++) {
        ut_sent_t sent = {0};
        esp_bt_audio_stream_handle_t down = call_downlink();
        esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                                 sizeof(s_msbc_enc));

        wait_events(4 * call + 2);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        call_packets(down, &tone, 20 * call, 20, source);
        wait_written(up, 20);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        TEST_ASSERT_EQUAL(20, fake_bt_stream_written(up));
        decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
        check_sent(&sent, 16000);

        end_uplink(up);
        end_downlink(down);
        wait_events(4 * call + 4);
    }
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end(source);
    ut_tone_free(&tone);
}

TEST_CASE("stream - audio the package refuses is reported once and nothing is written", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    fake_bt_stream_refuse(up, 100);

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 10, source);
    wait_errors(1);
    vTaskDelay(pdMS_TO_TICKS(500));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(up));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("stream - recurring SEND error after frame recovery on the same stream: reported again", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    fake_bt_stream_refuse(up, 100);

    /* Continuous refusal across probe retries still emits only one SEND error. */
    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 40, source);
    wait_errors(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream_error.stream);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_written(up));

    /* Clear refusal, wait past BLOCKED_WAIT_MS so start_feeding() reopens, then confirm frames are written. */
    fake_bt_stream_refuse(up, 0);
    vTaskDelay(pdMS_TO_TICKS(300));
    call_packets(down, &tone, 40, 10, source);
    wait_written(up, 5);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);

    /* A subsequent refusal after recovery reports SEND again. */
    fake_bt_stream_refuse(up, 100);
    call_packets(down, &tone, 50, 10, source);
    wait_errors(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream_error.stream);
    TEST_ASSERT_EQUAL(2, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("stop - the service stops in a call: the source is told, the task goes and the handle is back", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sent_t sent = {0};
    ut_source_stats_t stats = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 20, source);
    wait_written(up, 20);
    ut_stop();

    ut_source_stats(source, SOURCE_VOICE, &stats);
    TEST_ASSERT_EQUAL(1, stats.aborts);
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(up));

    /* Packets that arrive after the stop are not answered. */
    call_packets(down, &tone, 20, 10, NULL);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(20, fake_bt_stream_written(up));
    decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    check_sent(&sent, 16000);

    ut_tone_free(&tone);
    ut_source_destroy(source);
    fake_bt_stream_close(up);
    fake_bt_stream_close(down);
    ut_destroy();
}

TEST_CASE("link - the source unlinked in a call is told and missed; linked again the call goes on", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sent_t sent = {0};
    ut_source_stats_t stats = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 20, source);
    wait_written(up, 20);

    TEST_ESP_OK(ut_source_unlink(source, ut_service(), UL_VOICE));
    ut_source_stats(source, SOURCE_VOICE, &stats);
    TEST_ASSERT_EQUAL(1, stats.aborts);
    call_packets(down, &tone, 20, 10, NULL);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(20, fake_bt_stream_written(up));
    /* The call is still up, so the service keeps its handle for the source that comes. */
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    call_packets(down, &tone, 30, 20, source);
    wait_written(up, 40);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(40, fake_bt_stream_written(up));

    decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    check_sent(&sent, 16000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("source - a source that stops in a call is reported, and is read again after the next link", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 10, source);
    wait_written(up, 10);

    /* Stopping ut_pcm_source aborts its streams and notifies the sink. */
    TEST_ESP_OK(ut_source_stop(source));
    wait_errors(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ut_events()->stream_error.error);
    call_packets(down, &tone, 10, 10, NULL);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(10, fake_bt_stream_written(up));

    /* ut_pcm_source is a relink-recoverable test double: get_provider() clears aborted on link. */
    TEST_ESP_OK(ut_source_start(source));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    call_packets(down, &tone, 20, 10, source);
    wait_written(up, 20);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("source - recurring NO_SOURCE after recovery on the same stream: reported again", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 10, source);
    wait_written(up, 10);

    /* First NO_SOURCE episode on the stream. */
    TEST_ESP_OK(ut_source_stop(source));
    wait_errors(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream_error.stream);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);

    /* Recover source, relink, and verify frames flow on the same stream. */
    TEST_ESP_OK(ut_source_start(source));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    call_packets(down, &tone, 10, 10, source);
    wait_written(up, 20);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);

    /* Second NO_SOURCE episode on the same stream reports NO_SOURCE again. */
    TEST_ESP_OK(ut_source_stop(source));
    wait_errors(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ut_events()->stream_error.error);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream_error.stream);
    TEST_ASSERT_EQUAL(2, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("lifecycle - five runs with a call in each leave no handle and no source behind", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    ut_tone_encode_msbc(&tone, 400);

    for (int run = 0; run < 5; run++) {
        ut_sent_t sent = {0};

        if (run > 0) {
            ut_start();
        }
        /* The stop before aborted the test source; as a relink-recoverable double, get_provider() clears aborted. */
        TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

        esp_bt_audio_stream_handle_t down = call_downlink();
        esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                                 sizeof(s_msbc_enc));
        wait_events(4 * run + 2);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        call_packets(down, &tone, 20 * run, 20, source);
        wait_written(up, 20);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        TEST_ASSERT_EQUAL(20, fake_bt_stream_written(up));
        decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
        TEST_ASSERT_EQUAL(20, sent.packets);
        check_sent(&sent, 16000);

        end_uplink(up);
        end_downlink(down);
        ut_stop();
        TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    }
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    ut_tone_free(&tone);
    ut_source_destroy(source);
    ut_destroy();
}

TEST_CASE("media control - start and stop reach the package once the service runs", UT_TAG)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_media_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_media_stop(NULL));

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(SEND_ROLES, 0, true, true);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_media_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_media_stop(ut_service()));

    ut_start();
    TEST_ESP_OK(esp_bt_service_audio_media_start(ut_service()));
    TEST_ESP_OK(esp_bt_service_audio_media_stop(ut_service()));
    ut_expect_calls_contain("media_start,media_stop");

    fake_bt_state()->ctrl_fails = 2;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_media_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_media_stop(ut_service()));

    ut_stop();
    ut_destroy();
}

TEST_CASE("both - a call and media are sent at the same time, each from its own stream", UT_TAG)
{
    esp_sbc_dec_cfg_t dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 2, .enable_plc = true};
    ut_tone_t tone = {0};
    ut_sent_t call = {0};
    ut_sent_t media = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_VOICE, 20));

    esp_bt_audio_stream_handle_t down = call_downlink();
    esp_bt_audio_stream_handle_t up_call = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                                  sizeof(s_msbc_enc));
    esp_bt_audio_stream_handle_t up_media = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                                   sizeof(s_sbc_48_stereo));
    wait_events(3);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    TEST_ASSERT_EQUAL(24, ut_source_push_tone(source, SOURCE_MEDIA, 24));
    call_packets(down, &tone, 0, 20, source);
    wait_written(up_call, 20);
    wait_written(up_media, 90);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(20, fake_bt_stream_written(up_call));
    TEST_ASSERT_EQUAL(90, fake_bt_stream_written(up_media));

    decode_sent(&call, up_call, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    decode_sent(&media, up_media, &dec, sizeof(dec), false, 2);
    TEST_ASSERT_EQUAL(20 * MSBC_FRAME, call.bytes);
    TEST_ASSERT_EQUAL(90 * 128, media.decoded);
    check_sent(&call, 16000);
    check_sent(&media, 48000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up_call);
    end_uplink(up_media);
    end_downlink(down);
    ut_tone_free(&tone);
    end(source);
}

TEST_CASE("link - unlink and replace clear dropped provider callback: stopping source after destroy is safe", UT_TAG)
{
    ut_source_stats_t stats_a = {0};
    ut_source_stats_t stats_b = {0};

    /* 1. Linking registers the callback; unlinking clears it before abort and stopping after destroy is safe. */
    ut_pcm_source_t *source_a = begin();
    TEST_ESP_OK(ut_source_set_format(source_a, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source_a, SOURCE_VOICE, UL_VOICE));

    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_TRUE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.cb_sets);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_clears);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_calls);

    TEST_ASSERT_EQUAL(1, ut_source_push_tone(source_a, SOURCE_VOICE, 1));
    TEST_ASSERT_TRUE(ut_source_wait(source_a, SOURCE_VOICE, 1, WAIT_MS));

    TEST_ESP_OK(ut_source_unlink(source_a, ut_service(), UL_VOICE));
    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_FALSE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.cb_clears);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.aborts);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_calls);

    ut_stop();
    ut_destroy();
    TEST_ESP_OK(ut_source_stop(source_a));
    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_FALSE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_calls);
    ut_source_destroy(source_a);

    /* 2. Replacing source A with source B clears A's callback, registers B's, and stopping A after destroy is safe. */
    ut_prepare();
    memset(&stats_a, 0, sizeof(stats_a));
    source_a = begin();
    ut_pcm_source_t *source_b = ut_source_create();
    TEST_ASSERT_NOT_NULL(source_b);
    TEST_ESP_OK(ut_source_start(source_b));
    TEST_ESP_OK(ut_source_set_format(source_a, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(ut_source_set_format(source_b, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));

    TEST_ESP_OK(link(source_a, SOURCE_VOICE, UL_VOICE));
    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_TRUE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.cb_sets);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_clears);
    TEST_ASSERT_EQUAL(1, ut_source_push_tone(source_a, SOURCE_VOICE, 1));
    TEST_ASSERT_TRUE(ut_source_wait(source_a, SOURCE_VOICE, 1, WAIT_MS));

    TEST_ESP_OK(link(source_b, SOURCE_VOICE, UL_VOICE));
    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_FALSE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.cb_clears);
    TEST_ASSERT_EQUAL_UINT32(1, stats_a.aborts);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_calls);

    ut_source_stats(source_b, SOURCE_VOICE, &stats_b);
    TEST_ASSERT_TRUE(stats_b.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(1, stats_b.cb_sets);
    TEST_ASSERT_EQUAL_UINT32(0, stats_b.cb_clears);
    TEST_ASSERT_EQUAL_UINT32(0, stats_b.cb_calls);

    TEST_ESP_OK(ut_source_unlink(source_b, ut_service(), UL_VOICE));
    ut_stop();
    ut_destroy();
    TEST_ESP_OK(ut_source_stop(source_a));
    ut_source_stats(source_a, SOURCE_VOICE, &stats_a);
    TEST_ASSERT_FALSE(stats_a.cb_registered);
    TEST_ASSERT_EQUAL_UINT32(0, stats_a.cb_calls);

    ut_source_destroy(source_a);
    ut_source_destroy(source_b);
}

/**
 * @brief  Context for stopping the service from a helper task
 */
typedef struct {
    SemaphoreHandle_t  done;  /*!< Signaled after esp_service_stop() returns */
    esp_err_t          ret;   /*!< Return code from esp_service_stop() */
} ut_stop_ctx_t;

static void stop_helper_task(void *arg)
{
    ut_stop_ctx_t *ctx = arg;

    ctx->ret = esp_service_stop(ESP_SERVICE_BASE(ut_service()));
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("stop - stopping while release_handle runs: stop_task waits before audio_deinit", UT_TAG)
{
    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc,
                                             sizeof(s_msbc_enc));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    SemaphoreHandle_t release_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t release_allow = xSemaphoreCreateBinary();
    SemaphoreHandle_t stop_done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(release_entered);
    TEST_ASSERT_NOT_NULL(release_allow);
    TEST_ASSERT_NOT_NULL(stop_done);

    fake_bt_state()->release_entered = release_entered;
    fake_bt_state()->release_allow = release_allow;

    ut_stop_ctx_t stop_ctx = {
        .done = stop_done,
        .ret = ESP_FAIL,
    };
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(stop_helper_task, "ut_stop", 4096, &stop_ctx, 5, NULL));

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(release_entered, pdMS_TO_TICKS(WAIT_MS)));
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(stop_done, 0));
    TEST_ASSERT_TRUE(fake_bt_state()->audio_inited);

    xSemaphoreGive(release_allow);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(stop_done, pdMS_TO_TICKS(WAIT_MS)));
    TEST_ESP_OK(stop_ctx.ret);
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(up));

    fake_bt_state()->release_entered = NULL;
    fake_bt_state()->release_allow = NULL;
    vSemaphoreDelete(release_entered);
    vSemaphoreDelete(release_allow);
    vSemaphoreDelete(stop_done);
    ut_source_destroy(source);
    fake_bt_stream_close(up);
    ut_destroy();
}

TEST_CASE("media - LC3 mono 48 kHz 10 ms and 7.5 ms frames downmix stereo source and survive decode", UT_TAG)
{
    static const struct {
        uint8_t   frame_dms;
        uint16_t  nbyte;
        uint32_t  expected_packets;
    } cases[] = {
        {100, 100, 48},
        {75, 75, 64},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        esp_lc3_enc_config_t enc_cfg = {
            .sample_rate = 48000,
            .bits_per_sample = 16,
            .channel = 1,
            .frame_dms = cases[i].frame_dms,
            .nbyte = cases[i].nbyte,
            .len_prefixed = false,
        };
        esp_lc3_dec_cfg_t dec_cfg = {
            .sample_rate = 48000,
            .channel = 1,
            .bits_per_sample = 16,
            .frame_dms = cases[i].frame_dms,
            .nbyte = cases[i].nbyte,
            .is_cbr = true,
            .len_prefixed = false,
            .enable_plc = true,
        };
        ut_sent_t sent = {0};

        ut_pcm_source_t *source = begin();
        TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
        TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

        esp_bt_audio_stream_handle_t up = stream_open(
            ESP_BT_AUDIO_STREAM_DIR_SOURCE, MEDIA, ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST,
            ESP_BT_AUDIO_STREAM_CODEC_LC3, 48000, 1, &enc_cfg, sizeof(enc_cfg));
        wait_events(1);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

        TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_MEDIA, 48));
        wait_written(up, cases[i].expected_packets);
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        TEST_ASSERT_EQUAL((int)cases[i].expected_packets, fake_bt_stream_written(up));

        decode_sent_codec(&sent, up, &dec_cfg, sizeof(dec_cfg), ESP_BT_AUDIO_STREAM_CODEC_LC3, 1);
        TEST_ASSERT_EQUAL(cases[i].expected_packets, sent.packets);
        check_sent(&sent, 48000);
        TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

        end_uplink(up);
        end(source);
        ut_prepare();
    }
}

TEST_CASE("dual - two mono LC3 source streams (Left and Right) split stereo UL_MEDIA and survive single fallback",
          UT_TAG)
{
    esp_lc3_enc_config_t enc_cfg = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 1,
        .frame_dms = 100,
        .nbyte = 100,
        .len_prefixed = false,
    };
    esp_lc3_dec_cfg_t dec_cfg = {
        .sample_rate = 48000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 100,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    ut_sent_t sent_l = {0};
    ut_sent_t sent_r = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    bt_service_audio_stream_t props_l = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SOURCE,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST,
        .context = MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_LC3,
        .sample_rate = 48000,
        .channels = 1,
        .locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT,
        .bits = 16,
        .codec_cfg_size = sizeof(enc_cfg),
    };
    memcpy(props_l.codec_cfg, &enc_cfg, sizeof(enc_cfg));
    bt_service_audio_stream_t props_r = props_l;
    props_r.locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;

    esp_bt_audio_stream_handle_t up_l = fake_bt_stream_open(&props_l);
    esp_bt_audio_stream_handle_t up_r = fake_bt_stream_open(&props_r);
    TEST_ASSERT_NOT_NULL(up_l);
    TEST_ASSERT_NOT_NULL(up_r);
    emit_state(up_l, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    emit_state(up_r, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    TEST_ASSERT_EQUAL(40, ut_source_push_tone(source, SOURCE_MEDIA, 40));
    wait_written(up_l, 40);
    wait_written(up_r, 40);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(40, fake_bt_stream_written(up_l));
    TEST_ASSERT_EQUAL(40, fake_bt_stream_written(up_r));

    /* Stop Right stream: Left stream continues alone seamlessly. */
    end_uplink(up_r);
    TEST_ASSERT_EQUAL(20, ut_source_push_tone(source, SOURCE_MEDIA, 20));
    wait_written(up_l, 60);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(60, fake_bt_stream_written(up_l));

    decode_sent_codec(&sent_l, up_l, &dec_cfg, sizeof(dec_cfg), ESP_BT_AUDIO_STREAM_CODEC_LC3, 1);
    TEST_ASSERT_EQUAL(60, sent_l.packets);
    check_sent(&sent_l, 48000);
    /* Re-open up_r metrics check isn't needed since end_uplink closed it; test 40 packets prior to stop separately. */
    (void)sent_r;

    end_uplink(up_l);
    end(source);
}

TEST_CASE("dual - UL_MEDIA A2DP mono and LE Front Right mono release each other", UT_TAG)
{
    esp_lc3_enc_config_t enc_cfg = {
        .sample_rate = 48000,
        .bits_per_sample = 16,
        .channel = 1,
        .frame_dms = 100,
        .nbyte = 100,
        .len_prefixed = false,
    };
    bt_service_audio_stream_t le_props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SOURCE,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST,
        .context = MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_LC3,
        .sample_rate = 48000,
        .channels = 1,
        .locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT,
        .bits = 16,
        .codec_cfg_size = sizeof(enc_cfg),
    };
    memcpy(le_props.codec_cfg, &enc_cfg, sizeof(enc_cfg));

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t a2dp = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 1, &s_sbc_44_mono,
                                               sizeof(s_sbc_44_mono));
    wait_refs(a2dp, 1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    esp_bt_audio_stream_handle_t le = fake_bt_stream_open(&le_props);
    TEST_ASSERT_NOT_NULL(le);
    emit_state(le, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    wait_refs(a2dp, 0);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(le));
    end_uplink(a2dp);
    end_uplink(le);

    le = fake_bt_stream_open(&le_props);
    TEST_ASSERT_NOT_NULL(le);
    emit_state(le, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    wait_refs(le, 1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    a2dp = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 1, &s_sbc_44_mono, sizeof(s_sbc_44_mono));
    wait_refs(le, 0);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(a2dp));
    fake_bt_stream_close(le);
    end_uplink(a2dp);
    end(source);
}

TEST_CASE("voice - LE Unicast conversational 16 kHz mono LC3 uses ISO pacing without downlink pulse", UT_TAG)
{
    esp_lc3_enc_config_t enc_cfg = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
        .frame_dms = 100,
        .nbyte = 40,
        .len_prefixed = false,
    };
    esp_lc3_dec_cfg_t dec_cfg = {
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 40,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    ut_sent_t sent = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t up = stream_open(
        ESP_BT_AUDIO_STREAM_DIR_SOURCE, CALL, ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST,
        ESP_BT_AUDIO_STREAM_CODEC_LC3, 16000, 1, &enc_cfg, sizeof(enc_cfg));
    wait_events(1);
    TEST_ASSERT_EQUAL(UL_VOICE, ut_events()->stream.stream);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    /* No call downlink is opened: LE UL_VOICE still pushes encoded LC3 frames directly. */
    TEST_ASSERT_EQUAL(30, ut_source_push_tone(source, SOURCE_VOICE, 30));
    wait_written(up, 30);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(30, fake_bt_stream_written(up));

    decode_sent_codec(&sent, up, &dec_cfg, sizeof(dec_cfg), ESP_BT_AUDIO_STREAM_CODEC_LC3, 1);
    TEST_ASSERT_EQUAL(30, sent.packets);
    check_sent(&sent, 16000);

    end_uplink(up);
    end(source);
}

TEST_CASE("dual - mixed non-converting and resampling LC3 streams on UL_VOICE do not overflow ready buffer", UT_TAG)
{
    esp_lc3_enc_config_t enc_16k = {
        .sample_rate = 16000,
        .bits_per_sample = 16,
        .channel = 1,
        .frame_dms = 100,
        .nbyte = 40,
        .len_prefixed = false,
    };
    esp_lc3_dec_cfg_t dec_16k = {
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 40,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    esp_lc3_enc_config_t enc_24k = {
        .sample_rate = 24000,
        .bits_per_sample = 16,
        .channel = 1,
        .frame_dms = 100,
        .nbyte = 60,
        .len_prefixed = false,
    };
    esp_lc3_dec_cfg_t dec_24k = {
        .sample_rate = 24000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 60,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    ut_sent_t sent_16k = {0};
    ut_sent_t sent_24k = {0};

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(link(source, SOURCE_VOICE, UL_VOICE));

    esp_bt_audio_stream_handle_t up_16k = stream_open(
        ESP_BT_AUDIO_STREAM_DIR_SOURCE, CALL, ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST,
        ESP_BT_AUDIO_STREAM_CODEC_LC3, 16000, 1, &enc_16k, sizeof(enc_16k));
    esp_bt_audio_stream_handle_t up_24k = stream_open(
        ESP_BT_AUDIO_STREAM_DIR_SOURCE, CALL, ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST,
        ESP_BT_AUDIO_STREAM_CODEC_LC3, 24000, 1, &enc_24k, sizeof(enc_24k));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_VOICE, 48));
    wait_written(up_16k, 48);
    wait_written(up_24k, 46);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    TEST_ASSERT_EQUAL(48, fake_bt_stream_written(up_16k));
    int frames_24k = fake_bt_stream_written(up_24k);
    TEST_ASSERT_GREATER_OR_EQUAL(46, frames_24k);
    TEST_ASSERT_LESS_OR_EQUAL(48, frames_24k);

    decode_sent_codec(&sent_16k, up_16k, &dec_16k, sizeof(dec_16k), ESP_BT_AUDIO_STREAM_CODEC_LC3, 1);
    TEST_ASSERT_EQUAL(48, sent_16k.packets);
    check_sent(&sent_16k, 16000);

    decode_sent_codec(&sent_24k, up_24k, &dec_24k, sizeof(dec_24k), ESP_BT_AUDIO_STREAM_CODEC_LC3, 1);
    TEST_ASSERT_EQUAL(frames_24k, sent_24k.packets);
    check_sent(&sent_24k, 24000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up_16k);
    end_uplink(up_24k);
    end(source);
}

TEST_CASE("uplink - same-handle STOP then START during release: keeps new stream active and delivers audio", UT_TAG)
{
    esp_sbc_dec_cfg_t dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 2, .enable_plc = true};
    ut_sent_t sent = {0};
    uint8_t drain[FAKE_STREAM_DATA_MAX];

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                             sizeof(s_sbc_48_stereo));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    TEST_ASSERT_EQUAL(16, ut_source_push_tone(source, SOURCE_MEDIA, 16));
    wait_written(up, 55);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    while (fake_bt_stream_take(up, drain, sizeof(drain)) > 0) {
    }

    SemaphoreHandle_t release_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t release_allow = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(release_entered);
    TEST_ASSERT_NOT_NULL(release_allow);
    fake_bt_state()->release_entered = release_entered;
    fake_bt_state()->release_allow = release_allow;

    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STARTED);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(release_entered, pdMS_TO_TICKS(WAIT_MS)));
    TEST_ASSERT_EQUAL(2, fake_bt_stream_refs(up));
    fake_bt_state()->release_entered = NULL;
    fake_bt_state()->release_allow = NULL;
    xSemaphoreGive(release_allow);

    wait_refs(up, 1);
    wait_events(3);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source, SOURCE_MEDIA, 48));
    wait_written(up, 180);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    decode_sent(&sent, up, &dec, sizeof(dec), false, 2);
    TEST_ASSERT_GREATER_OR_EQUAL(180, sent.packets);
    check_sent(&sent, 48000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    end_uplink(up);
    vSemaphoreDelete(release_entered);
    vSemaphoreDelete(release_allow);
    end(source);
}

TEST_CASE("uplink - same-handle STOP, START, STOP during release: releases both refs cleanly", UT_TAG)
{
    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                             sizeof(s_sbc_48_stereo));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    SemaphoreHandle_t release_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t release_allow = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(release_entered);
    TEST_ASSERT_NOT_NULL(release_allow);
    fake_bt_state()->release_entered = release_entered;
    fake_bt_state()->release_allow = release_allow;

    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STARTED);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(release_entered, pdMS_TO_TICKS(WAIT_MS)));
    TEST_ASSERT_EQUAL(2, fake_bt_stream_refs(up));

    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_events(4);

    fake_bt_state()->release_entered = NULL;
    fake_bt_state()->release_allow = NULL;
    xSemaphoreGive(release_allow);

    wait_refs(up, 0);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(up);
    vSemaphoreDelete(release_entered);
    vSemaphoreDelete(release_allow);
    end(source);
}

TEST_CASE("uplink - queued same-handle STOP, START, STOP: releases both refs cleanly", UT_TAG)
{
    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(link(source, SOURCE_MEDIA, UL_MEDIA));

    esp_bt_audio_stream_handle_t up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo,
                                             sizeof(s_sbc_48_stereo));
    wait_events(1);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_events(4);

    wait_refs(up, 0);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(up);
    end(source);
}

/**
 * @brief  Wrapper around a media provider to synchronize on task restart
 */
typedef struct {
    esp_media_provider_t  inner;            /*!< Underlying source provider */
    SemaphoreHandle_t     acquire_entered;  /*!< Signaled when acquire_frame() pauses the task */
    SemaphoreHandle_t     acquire_release;  /*!< Given by abort() to let acquire_frame() resume */
    SemaphoreHandle_t     abort_entered;    /*!< Signaled on abort() entry while quitting is true */
    SemaphoreHandle_t     abort_release;    /*!< Waited on inside abort() to hold the restart window */
    atomic_bool           hold_acquire;     /*!< Armed to pause the next acquire_frame() call */
    _Atomic uintptr_t     uplink_task;      /*!< Handle of the uplink task that polled the source */
} ut_wrap_provider_t;

/**
 * @brief  Context for swapping the media provider from a helper task
 */
typedef struct {
    esp_service_t               *service;   /*!< Target Bluetooth media service */
    esp_media_stream_id_t        stream;    /*!< Target uplink stream identifier */
    const esp_media_provider_t  *provider;  /*!< Replacement provider, or NULL to unlink */
    SemaphoreHandle_t            done;      /*!< Signaled after esp_media_service_set_provider() returns */
    esp_err_t                    ret;       /*!< Return code from esp_media_service_set_provider() */
} ut_set_provider_ctx_t;

static esp_err_t wrap_get_track_num(void *ctx, uint16_t *out_num)
{
    ut_wrap_provider_t *wrap = ctx;

    atomic_store(&wrap->uplink_task, (uintptr_t)xTaskGetCurrentTaskHandle());
    return wrap->inner.ops->get_track_num(wrap->inner.ctx, out_num);
}

static esp_err_t wrap_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    ut_wrap_provider_t *wrap = ctx;

    return wrap->inner.ops->get_track_info(wrap->inner.ctx, index, out_info);
}

static esp_err_t wrap_set_event_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    ut_wrap_provider_t *wrap = ctx;

    return wrap->inner.ops->set_event_cb(wrap->inner.ctx, cb, event_ctx);
}

static esp_err_t wrap_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    ut_wrap_provider_t *wrap = ctx;

    if (atomic_exchange(&wrap->hold_acquire, false)) {
        xSemaphoreGive(wrap->acquire_entered);
        xSemaphoreTake(wrap->acquire_release, portMAX_DELAY);
    }
    return wrap->inner.ops->acquire_frame(wrap->inner.ctx, out_frame, timeout_ms);
}

static esp_err_t wrap_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    ut_wrap_provider_t *wrap = ctx;

    return wrap->inner.ops->read_frame(wrap->inner.ctx, out_frame, timeout_ms);
}

static esp_err_t wrap_release_frame(void *ctx, esp_media_frame_t *frame)
{
    ut_wrap_provider_t *wrap = ctx;

    return wrap->inner.ops->release_frame(wrap->inner.ctx, frame);
}

static esp_err_t wrap_abort(void *ctx)
{
    ut_wrap_provider_t *wrap = ctx;

    if (wrap->abort_entered != NULL) {
        xSemaphoreGive(wrap->abort_entered);
    }
    if (wrap->abort_release != NULL) {
        xSemaphoreTake(wrap->abort_release, portMAX_DELAY);
    }
    esp_err_t ret = wrap->inner.ops->abort(wrap->inner.ctx);
    if (wrap->acquire_release != NULL) {
        xSemaphoreGive(wrap->acquire_release);
    }
    return ret;
}

static const esp_media_provider_ops_t s_wrap_provider_ops = {
    .get_track_num  = wrap_get_track_num,
    .get_track_info = wrap_get_track_info,
    .set_event_cb   = wrap_set_event_cb,
    .acquire_frame  = wrap_acquire_frame,
    .read_frame     = wrap_read_frame,
    .release_frame  = wrap_release_frame,
    .abort          = wrap_abort,
};

static void set_provider_helper_task(void *arg)
{
    ut_set_provider_ctx_t *ctx = arg;

    ctx->ret = esp_media_service_set_provider(ctx->service, ctx->stream, ctx->provider);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void cleanup_restart_test(ut_wrap_provider_t *wrap, SemaphoreHandle_t set_done,
                                 esp_bt_audio_stream_handle_t up, ut_pcm_source_t *source_a,
                                 ut_pcm_source_t *source_b)
{
    ut_stop();
    if (up != NULL) {
        emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
        fake_bt_stream_close(up);
    }
    if (wrap->acquire_entered != NULL) {
        vSemaphoreDelete(wrap->acquire_entered);
    }
    if (wrap->acquire_release != NULL) {
        vSemaphoreDelete(wrap->acquire_release);
    }
    if (wrap->abort_entered != NULL) {
        vSemaphoreDelete(wrap->abort_entered);
    }
    if (wrap->abort_release != NULL) {
        vSemaphoreDelete(wrap->abort_release);
    }
    if (set_done != NULL) {
        vSemaphoreDelete(set_done);
    }
    ut_source_destroy(source_a);
    ut_source_destroy(source_b);
    ut_destroy();
}

TEST_CASE("uplink - STARTED during task restart window: retains stream and feeds audio from new provider", UT_TAG)
{
    esp_sbc_dec_cfg_t dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 2, .enable_plc = true};
    ut_sent_t sent = {0};
    esp_media_provider_t provider_a_inner = {0};
    esp_media_provider_t provider_b = {0};
    esp_bt_audio_stream_handle_t up = NULL;

    ut_pcm_source_t *source_a = begin();
    ut_pcm_source_t *source_b = ut_source_create();
    TEST_ASSERT_NOT_NULL(source_b);
    TEST_ESP_OK(ut_source_start(source_b));
    TEST_ESP_OK(ut_source_set_format(source_a, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(ut_source_set_format(source_b, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));

    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_a), SOURCE_MEDIA, &provider_a_inner));
    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_b), SOURCE_MEDIA, &provider_b));

    ut_wrap_provider_t wrap = {
        .inner = provider_a_inner,
        .acquire_entered = xSemaphoreCreateBinary(),
        .acquire_release = xSemaphoreCreateBinary(),
        .abort_entered = xSemaphoreCreateBinary(),
        .abort_release = xSemaphoreCreateBinary(),
    };
    SemaphoreHandle_t set_done = xSemaphoreCreateBinary();
    if (wrap.acquire_entered == NULL || wrap.acquire_release == NULL || wrap.abort_entered == NULL
        || wrap.abort_release == NULL || set_done == NULL) {
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    esp_media_provider_t provider_a = {.ops = &s_wrap_provider_ops, .ctx = &wrap};
    esp_service_t *bt = ESP_SERVICE_BASE(ut_service());
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, &provider_a));

    /* Ensure the uplink task has entered consuming state before arming the acquire pause. */
    TEST_ASSERT_EQUAL(1, ut_source_push_tone(source_a, SOURCE_MEDIA, 1));
    TEST_ASSERT_TRUE(ut_source_wait(source_a, SOURCE_MEDIA, 1, WAIT_MS));

    atomic_store(&wrap.hold_acquire, true);
    bool acquire_paused = (xSemaphoreTake(wrap.acquire_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!acquire_paused) {
        atomic_store(&wrap.hold_acquire, false);
        xSemaphoreGive(wrap.acquire_release);
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Timed out waiting for acquire_frame pause");
    }

    ut_set_provider_ctx_t set_ctx = {
        .service = bt,
        .stream = UL_MEDIA,
        .provider = &provider_b,
        .done = set_done,
        .ret = ESP_FAIL,
    };
    BaseType_t task_ok = xTaskCreate(set_provider_helper_task, "ut_set_prov", 4096, &set_ctx, 5, NULL);
    if (task_ok != pdPASS) {
        xSemaphoreGive(wrap.acquire_release);
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create set_provider helper task");
    }

    bool abort_paused = (xSemaphoreTake(wrap.abort_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    int refs_during_quit = -1;
    esp_err_t flush_ret = ESP_FAIL;
    if (abort_paused) {
        up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo, sizeof(s_sbc_48_stereo));
        flush_ret = bt_service_event_flush(ut_service(), WAIT_MS);
        refs_during_quit = fake_bt_stream_refs(up);
    }

    xSemaphoreGive(wrap.abort_release);
    bool set_finished = (xSemaphoreTake(set_done, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!set_finished) {
        xSemaphoreGive(wrap.acquire_release);
    }
    if (!abort_paused || !set_finished || flush_ret != ESP_OK || set_ctx.ret != ESP_OK || refs_during_quit != 1) {
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_ASSERT_TRUE_MESSAGE(abort_paused, "Timed out waiting for abort() entry");
        TEST_ASSERT_TRUE_MESSAGE(set_finished, "Timed out waiting for set_provider() completion");
        TEST_ESP_OK(flush_ret);
        TEST_ESP_OK(set_ctx.ret);
        TEST_ASSERT_EQUAL(1, refs_during_quit);
    }

    wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    TEST_ASSERT_EQUAL(48, ut_source_push_tone(source_b, SOURCE_MEDIA, 48));
    wait_written(up, 180);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    decode_sent(&sent, up, &dec, sizeof(dec), false, 2);
    TEST_ASSERT_GREATER_OR_EQUAL(180, sent.packets);
    check_sent(&sent, 48000);
    TEST_ASSERT_EQUAL(0, ut_events()->stream_errors);

    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(up));

    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(up);
    vSemaphoreDelete(wrap.acquire_entered);
    vSemaphoreDelete(wrap.acquire_release);
    vSemaphoreDelete(wrap.abort_entered);
    vSemaphoreDelete(wrap.abort_release);
    vSemaphoreDelete(set_done);
    ut_source_destroy(source_a);
    ut_source_destroy(source_b);
    ut_destroy();
}

TEST_CASE("uplink - STARTED then STOPPED during task restart window and while unlinked: releases stream cleanly",
          UT_TAG)
{
    esp_media_provider_t provider_a_inner = {0};
    esp_media_provider_t provider_b = {0};
    esp_bt_audio_stream_handle_t up = NULL;

    ut_pcm_source_t *source_a = begin();
    ut_pcm_source_t *source_b = ut_source_create();
    TEST_ASSERT_NOT_NULL(source_b);
    TEST_ESP_OK(ut_source_start(source_b));
    TEST_ESP_OK(ut_source_set_format(source_a, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(ut_source_set_format(source_b, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));

    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_a), SOURCE_MEDIA, &provider_a_inner));
    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_b), SOURCE_MEDIA, &provider_b));

    ut_wrap_provider_t wrap = {
        .inner = provider_a_inner,
        .acquire_entered = xSemaphoreCreateBinary(),
        .acquire_release = xSemaphoreCreateBinary(),
        .abort_entered = xSemaphoreCreateBinary(),
        .abort_release = xSemaphoreCreateBinary(),
    };
    SemaphoreHandle_t set_done = xSemaphoreCreateBinary();
    if (wrap.acquire_entered == NULL || wrap.acquire_release == NULL || wrap.abort_entered == NULL
        || wrap.abort_release == NULL || set_done == NULL) {
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    esp_media_provider_t provider_a = {.ops = &s_wrap_provider_ops, .ctx = &wrap};
    esp_service_t *bt = ESP_SERVICE_BASE(ut_service());
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, &provider_a));

    TEST_ASSERT_EQUAL(1, ut_source_push_tone(source_a, SOURCE_MEDIA, 1));
    TEST_ASSERT_TRUE(ut_source_wait(source_a, SOURCE_MEDIA, 1, WAIT_MS));

    atomic_store(&wrap.hold_acquire, true);
    bool acquire_paused = (xSemaphoreTake(wrap.acquire_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!acquire_paused) {
        atomic_store(&wrap.hold_acquire, false);
        xSemaphoreGive(wrap.acquire_release);
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Timed out waiting for acquire_frame pause");
    }

    ut_set_provider_ctx_t set_ctx = {
        .service = bt,
        .stream = UL_MEDIA,
        .provider = &provider_b,
        .done = set_done,
        .ret = ESP_FAIL,
    };
    BaseType_t task_ok = xTaskCreate(set_provider_helper_task, "ut_set_prov", 4096, &set_ctx, 5, NULL);
    if (task_ok != pdPASS) {
        xSemaphoreGive(wrap.acquire_release);
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create set_provider helper task");
    }

    bool abort_paused = (xSemaphoreTake(wrap.abort_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    esp_err_t flush_ret = ESP_FAIL;
    if (abort_paused) {
        up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo, sizeof(s_sbc_48_stereo));
        emit_state(up, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
        flush_ret = bt_service_event_flush(ut_service(), WAIT_MS);
    }

    xSemaphoreGive(wrap.abort_release);
    bool set_finished = (xSemaphoreTake(set_done, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!set_finished) {
        xSemaphoreGive(wrap.acquire_release);
    }
    if (!abort_paused || !set_finished || flush_ret != ESP_OK || set_ctx.ret != ESP_OK) {
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_ASSERT_TRUE_MESSAGE(abort_paused, "Timed out waiting for abort() entry");
        TEST_ASSERT_TRUE_MESSAGE(set_finished, "Timed out waiting for set_provider() completion");
        TEST_ESP_OK(flush_ret);
        TEST_ESP_OK(set_ctx.ret);
    }

    wait_refs(up, 0);
    emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(up);

    /* Also verify STOPPED while unlinked (ul->task == NULL) releases pending and clears pending_ending. */
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, NULL));
    esp_bt_audio_stream_handle_t up_unlinked = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2,
                                                      &s_sbc_48_stereo, sizeof(s_sbc_48_stereo));
    TEST_ESP_OK(bt_service_event_flush(ut_service(), WAIT_MS));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up_unlinked));

    emit_state(up_unlinked, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    TEST_ESP_OK(bt_service_event_flush(ut_service(), WAIT_MS));
    wait_refs(up_unlinked, 0);
    emit_state(up_unlinked, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(up_unlinked);

    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
}

TEST_CASE("uplink - set_provider races service stop: both succeed and no task or stream remains", UT_TAG)
{
    esp_media_provider_t provider_a_inner = {0};
    esp_media_provider_t provider_b = {0};
    esp_bt_audio_stream_handle_t up = NULL;
    TaskHandle_t stop_task = NULL;

    ut_pcm_source_t *source_a = begin();
    ut_pcm_source_t *source_b = ut_source_create();
    TEST_ASSERT_NOT_NULL(source_b);
    TEST_ESP_OK(ut_source_start(source_b));
    TEST_ESP_OK(ut_source_set_format(source_a, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));
    TEST_ESP_OK(ut_source_set_format(source_b, SOURCE_MEDIA, ESP_FOURCC_PCM, 48000, 2, 16));

    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_a), SOURCE_MEDIA, &provider_a_inner));
    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_b), SOURCE_MEDIA, &provider_b));

    ut_wrap_provider_t wrap = {
        .inner = provider_a_inner,
        .acquire_entered = xSemaphoreCreateBinary(),
        .acquire_release = xSemaphoreCreateBinary(),
        .abort_entered = xSemaphoreCreateBinary(),
        .abort_release = xSemaphoreCreateBinary(),
    };
    SemaphoreHandle_t set_done = xSemaphoreCreateBinary();
    SemaphoreHandle_t stop_done = xSemaphoreCreateBinary();
    if (wrap.acquire_entered == NULL || wrap.acquire_release == NULL || wrap.abort_entered == NULL
        || wrap.abort_release == NULL || set_done == NULL || stop_done == NULL) {
        if (stop_done != NULL) {
            vSemaphoreDelete(stop_done);
        }
        cleanup_restart_test(&wrap, set_done, NULL, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create synchronization semaphores");
    }

    esp_media_provider_t provider_a = {.ops = &s_wrap_provider_ops, .ctx = &wrap};
    esp_service_t *bt = ESP_SERVICE_BASE(ut_service());
    TEST_ESP_OK(esp_media_service_set_provider(bt, UL_MEDIA, &provider_a));

    TEST_ASSERT_EQUAL(1, ut_source_push_tone(source_a, SOURCE_MEDIA, 1));
    TEST_ASSERT_TRUE(ut_source_wait(source_a, SOURCE_MEDIA, 1, WAIT_MS));

    up = uplink(MEDIA, ESP_BT_AUDIO_STREAM_CODEC_SBC, 48000, 2, &s_sbc_48_stereo, sizeof(s_sbc_48_stereo));
    wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(up));

    atomic_store(&wrap.hold_acquire, true);
    bool acquire_paused = (xSemaphoreTake(wrap.acquire_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!acquire_paused) {
        atomic_store(&wrap.hold_acquire, false);
        xSemaphoreGive(wrap.acquire_release);
        vSemaphoreDelete(stop_done);
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_FAIL_MESSAGE("Timed out waiting for acquire_frame pause");
    }

    ut_set_provider_ctx_t set_ctx = {
        .service = bt,
        .stream = UL_MEDIA,
        .provider = &provider_b,
        .done = set_done,
        .ret = ESP_FAIL,
    };
    /* Below the stop helper, so a restart cannot run until stop has observed the joined task. */
    BaseType_t task_ok = xTaskCreate(set_provider_helper_task, "ut_set_prov", 4096, &set_ctx, 5, NULL);
    if (task_ok != pdPASS) {
        xSemaphoreGive(wrap.acquire_release);
        vSemaphoreDelete(stop_done);
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create set_provider helper task");
    }

    bool abort_paused = (xSemaphoreTake(wrap.abort_entered, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!abort_paused) {
        xSemaphoreGive(wrap.abort_release);
        xSemaphoreGive(wrap.acquire_release);
        xSemaphoreTake(set_done, pdMS_TO_TICKS(WAIT_MS));
        vSemaphoreDelete(stop_done);
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_FAIL_MESSAGE("Timed out waiting for abort() entry");
    }

    ut_stop_ctx_t stop_ctx = {
        .done = stop_done,
        .ret = ESP_FAIL,
    };
    /* Priority 6 is above the set_provider helper and below the uplink task. */
    task_ok = xTaskCreate(stop_helper_task, "ut_stop", 4096, &stop_ctx, 6, &stop_task);
    if (task_ok != pdPASS) {
        xSemaphoreGive(wrap.abort_release);
        xSemaphoreTake(set_done, pdMS_TO_TICKS(WAIT_MS));
        vSemaphoreDelete(stop_done);
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_FAIL_MESSAGE("Failed to create stop helper task");
    }

    bool stop_blocked = false;
    for (int waited = 0; waited < WAIT_MS; waited += 5) {
        if (xSemaphoreTake(stop_done, 0) == pdTRUE) {
            xSemaphoreGive(stop_done);
            break;
        }
        if (eTaskGetState(stop_task) == eBlocked) {
            stop_blocked = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (stop_blocked) {
        /* A mutex take would have moved on; the join wait is still blocked after the settle. */
        vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
        if (xSemaphoreTake(stop_done, 0) == pdTRUE) {
            xSemaphoreGive(stop_done);
            stop_blocked = false;
        } else {
            stop_blocked = (eTaskGetState(stop_task) == eBlocked);
        }
    }
    xSemaphoreGive(wrap.abort_release);

    /* Join timeout is 5 s; wait past it so a lost done token comes back as ESP_ERR_TIMEOUT. */
    const uint32_t race_wait_ms = WAIT_MS + 3000;
    bool set_finished = (xSemaphoreTake(set_done, pdMS_TO_TICKS(race_wait_ms)) == pdTRUE);
    if (!set_finished) {
        xSemaphoreGive(wrap.acquire_release);
        set_finished = (xSemaphoreTake(set_done, pdMS_TO_TICKS(race_wait_ms)) == pdTRUE);
    }
    bool stop_finished = (xSemaphoreTake(stop_done, pdMS_TO_TICKS(race_wait_ms)) == pdTRUE);

    TaskHandle_t uplink_left = NULL;
    if (set_finished && stop_finished) {
        for (int waited = 0; waited <= WAIT_MS; waited += 10) {
            uplink_left = xTaskGetHandle(ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA);
            if (uplink_left == NULL || waited == WAIT_MS) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    int refs_after = fake_bt_stream_refs(up);
    int held_after = fake_bt_state()->streams_held_at_deinit;

    if (!stop_blocked || !set_finished || !stop_finished || set_ctx.ret != ESP_OK || stop_ctx.ret != ESP_OK
        || uplink_left != NULL || refs_after != 0 || held_after != 0) {
        vSemaphoreDelete(stop_done);
        cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
        TEST_ASSERT_TRUE_MESSAGE(stop_blocked, "Service stop did not stay blocked during set_provider");
        TEST_ASSERT_TRUE_MESSAGE(set_finished, "Timed out waiting for set_provider()");
        TEST_ASSERT_TRUE_MESSAGE(stop_finished, "Timed out waiting for esp_service_stop()");
        TEST_ESP_OK(set_ctx.ret);
        TEST_ESP_OK(stop_ctx.ret);
        TEST_ASSERT_NULL_MESSAGE(uplink_left, "uplink task still running");
        TEST_ASSERT_EQUAL(0, refs_after);
        TEST_ASSERT_EQUAL(0, held_after);
    }

    vSemaphoreDelete(stop_done);
    cleanup_restart_test(&wrap, set_done, up, source_a, source_b);
}

/**
 * @brief  Task handles and error state captured by the stream error task-context test
 */
typedef struct {
    TaskHandle_t                         started_task;   /*!< Task executing AUDIO_STREAM_STARTED handler */
    TaskHandle_t                         error_task;     /*!< Task executing AUDIO_STREAM_ERROR handler */
    esp_bt_service_audio_stream_error_t  error;          /*!< Error code carried by AUDIO_STREAM_ERROR */
    uint32_t                             started_count;  /*!< Count of AUDIO_STREAM_STARTED callbacks */
    uint32_t                             error_count;    /*!< Count of AUDIO_STREAM_ERROR callbacks */
    SemaphoreHandle_t                    error_seen;     /*!< Signaled when AUDIO_STREAM_ERROR handler runs */
} ut_error_task_ctx_t;

static void error_task_handler(const adf_event_t *event, void *arg)
{
    ut_error_task_ctx_t *ctx = arg;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED) {
        ctx->started_task = xTaskGetCurrentTaskHandle();
        ctx->started_count++;
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR) {
        const esp_bt_service_audio_stream_error_payload_t *payload = event->payload;
        ctx->error_task = xTaskGetCurrentTaskHandle();
        ctx->error = payload->error;
        ctx->error_count++;
        xSemaphoreGive(ctx->error_seen);
    }
}

static void cleanup_error_task_test(bool sub_started, bool sub_error, esp_bt_audio_stream_handle_t up,
                                    SemaphoreHandle_t error_seen, ut_pcm_source_t *source)
{
    if (sub_started) {
        esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL, ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED);
    }
    if (sub_error) {
        esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL, ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR);
    }
    ut_stop();
    if (up != NULL) {
        emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
        fake_bt_stream_close(up);
    }
    if (error_seen != NULL) {
        vSemaphoreDelete(error_seen);
    }
    ut_source_destroy(source);
    ut_destroy();
}

TEST_CASE("event - AUDIO_STREAM_ERROR handler runs on the service event task, not the test or uplink task", UT_TAG)
{
    esp_media_provider_t provider_inner = {0};
    ut_error_task_ctx_t ctx = {0};
    bool sub_started = false;
    bool sub_error = false;
    esp_bt_audio_stream_handle_t up = NULL;

    ut_pcm_source_t *source = begin();
    TEST_ESP_OK(ut_source_set_format(source, SOURCE_VOICE, ESP_FOURCC_PCM, 8000, 1, 16));
    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source), SOURCE_VOICE, &provider_inner));

    ut_wrap_provider_t wrap = {.inner = provider_inner};
    esp_media_provider_t provider = {.ops = &s_wrap_provider_ops, .ctx = &wrap};

    ctx.error_seen = xSemaphoreCreateBinary();
    if (ctx.error_seen == NULL) {
        cleanup_error_task_test(sub_started, sub_error, up, ctx.error_seen, source);
        TEST_FAIL_MESSAGE("Failed to create error_seen semaphore");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED;
    info.handler = error_task_handler;
    info.handler_ctx = &ctx;
    if (esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info) != ESP_OK) {
        cleanup_error_task_test(sub_started, sub_error, up, ctx.error_seen, source);
        TEST_FAIL_MESSAGE("Failed to subscribe to AUDIO_STREAM_STARTED");
    }
    sub_started = true;

    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR;
    if (esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info) != ESP_OK) {
        cleanup_error_task_test(sub_started, sub_error, up, ctx.error_seen, source);
        TEST_FAIL_MESSAGE("Failed to subscribe to AUDIO_STREAM_ERROR");
    }
    sub_error = true;

    TEST_ESP_OK(esp_media_service_set_provider(ESP_SERVICE_BASE(ut_service()), UL_VOICE, &provider));
    up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc, sizeof(s_msbc_enc));

    bool seen = (xSemaphoreTake(ctx.error_seen, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    esp_err_t flush_ret = bt_service_event_flush(ut_service(), WAIT_MS);
    if (!seen || flush_ret != ESP_OK) {
        cleanup_error_task_test(sub_started, sub_error, up, ctx.error_seen, source);
        TEST_ASSERT_TRUE_MESSAGE(seen, "Timed out waiting for AUDIO_STREAM_ERROR");
        TEST_ESP_OK(flush_ret);
    }

    TaskHandle_t test_task = xTaskGetCurrentTaskHandle();
    TaskHandle_t uplink_task = (TaskHandle_t)(uintptr_t)atomic_load(&wrap.uplink_task);
    TEST_ASSERT_NOT_NULL(ctx.started_task);
    TEST_ASSERT_NOT_NULL(ctx.error_task);
    TEST_ASSERT_NOT_NULL(uplink_task);
    TEST_ASSERT_EQUAL_PTR(ctx.started_task, ctx.error_task);
    TEST_ASSERT_NOT_EQUAL(test_task, ctx.error_task);
    TEST_ASSERT_NOT_EQUAL(uplink_task, ctx.error_task);
    TEST_ASSERT_EQUAL_STRING(ESP_BT_SERVICE_SCHED_TASK_EVENT, pcTaskGetName(ctx.error_task));
    TEST_ASSERT_EQUAL_UINT32(1, ctx.started_count);
    TEST_ASSERT_EQUAL_UINT32(1, ctx.error_count);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_FORMAT, ctx.error);

    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED));
    TEST_ESP_OK(esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL,
                                              ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR));
    end_uplink(up);
    vSemaphoreDelete(ctx.error_seen);
    end(source);
}

/**
 * @brief  State for recovering an uplink source inside the AUDIO_STREAM_ERROR handler
 */
typedef struct {
    esp_service_t                       *service;             /*!< Target Bluetooth media service */
    esp_media_provider_t                 recovered_provider;  /*!< Replacement provider installed on error */
    esp_bt_service_audio_stream_error_t  error;               /*!< Error code received in handler */
    esp_err_t                            set_ret;             /*!< Return code from esp_media_service_set_provider() */
    int64_t                              elapsed_ms;          /*!< Duration of esp_media_service_set_provider() in ms */
    uint32_t                             error_count;         /*!< Number of AUDIO_STREAM_ERROR deliveries */
    SemaphoreHandle_t                    recovered_sem;       /*!< Signaled after set_provider() returns */
} ut_error_recover_ctx_t;

static void error_recover_handler(const adf_event_t *event, void *arg)
{
    ut_error_recover_ctx_t *ctx = arg;

    if (event->event_id != ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR) {
        return;
    }
    const esp_bt_service_audio_stream_error_payload_t *payload = event->payload;
    ctx->error = payload->error;
    ctx->error_count++;
    if (ctx->error_count == 1) {
        int64_t start_us = esp_timer_get_time();
        ctx->set_ret = esp_media_service_set_provider(ctx->service, UL_VOICE, &ctx->recovered_provider);
        ctx->elapsed_ms = (esp_timer_get_time() - start_us) / 1000;
        xSemaphoreGive(ctx->recovered_sem);
    }
}

static void cleanup_error_recover_test(bool sub_error, esp_bt_audio_stream_handle_t up,
                                       esp_bt_audio_stream_handle_t down, ut_tone_t *tone,
                                       SemaphoreHandle_t recovered_sem, ut_pcm_source_t *source_bad,
                                       ut_pcm_source_t *source_good)
{
    if (sub_error) {
        esp_service_event_unsubscribe(ESP_SERVICE_BASE(ut_service()), NULL, ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR);
    }
    ut_stop();
    if (up != NULL) {
        emit_state(up, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
        fake_bt_stream_close(up);
    }
    if (down != NULL) {
        emit_state(down, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
        fake_bt_stream_close(down);
    }
    ut_tone_free(tone);
    if (recovered_sem != NULL) {
        vSemaphoreDelete(recovered_sem);
    }
    ut_source_destroy(source_bad);
    ut_source_destroy(source_good);
    ut_destroy();
}

TEST_CASE("source - set_provider from inside AUDIO_STREAM_ERROR handler succeeds without timeout and resumes audio",
          UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sent_t sent = {0};
    ut_error_recover_ctx_t ctx = {.set_ret = ESP_FAIL};
    bool sub_error = false;
    esp_bt_audio_stream_handle_t down = NULL;
    esp_bt_audio_stream_handle_t up = NULL;

    ut_pcm_source_t *source_bad = begin();
    ut_pcm_source_t *source_good = ut_source_create();
    if (source_good == NULL) {
        cleanup_error_recover_test(sub_error, up, down, &tone, ctx.recovered_sem, source_bad, source_good);
        TEST_FAIL_MESSAGE("Failed to create recovered source");
    }
    TEST_ESP_OK(ut_source_start(source_good));
    TEST_ESP_OK(ut_source_set_format(source_bad, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));
    TEST_ESP_OK(ut_source_set_format(source_good, SOURCE_VOICE, ESP_FOURCC_PCM, 16000, 1, 16));

    ctx.service = ESP_SERVICE_BASE(ut_service());
    TEST_ESP_OK(esp_media_service_get_provider(ut_source_base(source_good), SOURCE_VOICE, &ctx.recovered_provider));
    ctx.recovered_sem = xSemaphoreCreateBinary();
    if (ctx.recovered_sem == NULL) {
        cleanup_error_recover_test(sub_error, up, down, &tone, ctx.recovered_sem, source_bad, source_good);
        TEST_FAIL_MESSAGE("Failed to create recovered_sem");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR;
    info.handler = error_recover_handler;
    info.handler_ctx = &ctx;
    if (esp_service_event_subscribe(ctx.service, &info) != ESP_OK) {
        cleanup_error_recover_test(sub_error, up, down, &tone, ctx.recovered_sem, source_bad, source_good);
        TEST_FAIL_MESSAGE("Failed to subscribe to AUDIO_STREAM_ERROR");
    }
    sub_error = true;

    TEST_ESP_OK(link(source_bad, SOURCE_VOICE, UL_VOICE));
    down = call_downlink();
    up = uplink(CALL, ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_msbc_enc, sizeof(s_msbc_enc));
    wait_events(2);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));

    ut_tone_encode_msbc(&tone, 200);
    call_packets(down, &tone, 0, 10, source_bad);
    wait_written(up, 10);

    TEST_ESP_OK(ut_source_stop(source_bad));
    bool recovered = (xSemaphoreTake(ctx.recovered_sem, pdMS_TO_TICKS(WAIT_MS)) == pdTRUE);
    if (!recovered) {
        cleanup_error_recover_test(sub_error, up, down, &tone, ctx.recovered_sem, source_bad, source_good);
        TEST_FAIL_MESSAGE("Timed out waiting for handler recovery");
    }

    TEST_ESP_OK(ctx.set_ret);
    TEST_ASSERT_LESS_THAN(1000, (int)ctx.elapsed_ms);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ctx.error);
    TEST_ASSERT_EQUAL_UINT32(1, ctx.error_count);

    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    call_packets(down, &tone, 10, 20, source_good);
    wait_written(up, 30);
    vTaskDelay(pdMS_TO_TICKS(SETTLE_MS));
    TEST_ASSERT_EQUAL(30, fake_bt_stream_written(up));
    TEST_ASSERT_EQUAL_UINT32(1, ctx.error_count);

    decode_sent(&sent, up, &s_msbc_dec, sizeof(s_msbc_dec), false, 1);
    TEST_ASSERT_EQUAL(30, sent.packets);
    TEST_ASSERT_EQUAL(30 * MSBC_FRAME, sent.bytes);
    check_sent(&sent, 16000);

    TEST_ESP_OK(esp_service_event_unsubscribe(ctx.service, NULL, ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR));
    end_uplink(up);
    end_downlink(down);
    ut_tone_free(&tone);
    vSemaphoreDelete(ctx.recovered_sem);
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    ut_source_destroy(source_bad);
    ut_source_destroy(source_good);
    ut_destroy();
}
