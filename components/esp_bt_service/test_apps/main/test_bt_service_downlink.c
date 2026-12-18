/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_OK                 every case
 *   ESP_ERR_NOT_SUPPORTED  provider and request of an uplink stream or of a foreign stream id
 *   ESP_ERR_INVALID_ARG    provider and request with a NULL out pointer or request
 *
 * The tones are encoded on the board with the encoders of esp_audio_codec and
 * queued to the fake package, which hands them to the service as esp_bt_audio does.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_aac_dec.h"
#include "esp_fourcc.h"
#include "esp_lc3_dec.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_sbc_dec.h"
#include "esp_timer.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"
#include "ut_media_sink.h"
#include "ut_tone.h"

#define UT_TAG  "[esp_bt_service]"

#define NO_LOST_FRAME        UINT32_MAX
#define FRAME_BYTES_MEDIA    (48000 * 2 * 2 / 100)
#define FRAME_BYTES_VOICE    (16000 * 1 * 2 / 100)
#define SINK_MEDIA           0
#define SINK_VOICE           1
#define RECONFIG_TASK_STACK  4096
#define RECONFIG_TASK_PRIO   5

/* ── Streams of the fake package ─────────────────────────── */

static const esp_sbc_dec_cfg_t s_a2dp_dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 2, .enable_plc = true};
static const esp_sbc_dec_cfg_t s_hfp_dec = {.sbc_mode = ESP_SBC_MODE_MSBC, .ch_num = 1, .enable_plc = true};
static const esp_aac_dec_cfg_t s_aac_dec = {
    .sample_rate     = 44100,
    .channel         = 2,
    .bits_per_sample = 16,
    .no_adts_header  = true,
};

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

static void push_frames(esp_bt_audio_stream_handle_t stream, const ut_tone_t *tone, uint32_t first, uint32_t count)
{
    fake_bt_stream_push(stream, tone->data + tone->offsets[first], tone->offsets[first + count] - tone->offsets[first]);
}

/* What A2DP reports for SBC: a sink stream of the media context with the decoder configuration of the package. */
static esp_bt_audio_stream_handle_t a2dp_stream(esp_bt_audio_stream_codec_type_t codec, const void *codec_cfg,
                                                uint32_t codec_cfg_size)
{
    return stream_open(ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
                       ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP, codec, 44100, 2, codec_cfg, codec_cfg_size);
}

static esp_bt_audio_stream_handle_t a2dp_mono_stream(void)
{
    static const esp_sbc_dec_cfg_t mono_dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 1, .enable_plc = true};

    return stream_open(ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
                       ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP, ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 1, &mono_dec,
                       sizeof(mono_dec));
}

static esp_bt_audio_stream_handle_t le_media_mono(uint32_t locations)
{
    esp_lc3_dec_cfg_t lc3_dec = {
        .sample_rate = 48000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 100,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    bt_service_audio_stream_t props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_LC3,
        .sample_rate = 48000,
        .channels = 1,
        .locations = locations,
        .bits = 16,
        .codec_cfg_size = sizeof(lc3_dec),
    };

    memcpy(props.codec_cfg, &lc3_dec, sizeof(lc3_dec));
    esp_bt_audio_stream_handle_t stream = fake_bt_stream_open(&props);
    TEST_ASSERT_NOT_NULL(stream);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    return stream;
}

/* Queues `count` frames from `first` packet by packet at the pace of their audio, as a phone sends them. */
static void feed(esp_bt_audio_stream_handle_t stream, const ut_tone_t *tone, uint32_t first, uint32_t count,
                 uint32_t per_packet, uint32_t packet_ms, uint32_t lost_frame)
{
    for (uint32_t at = first; at < first + count; at += per_packet) {
        uint32_t packets = (per_packet < first + count - at) ? per_packet : first + count - at;
        uint32_t rest = at;

        for (uint32_t f = at; f < at + packets; f++) {
            if (f == lost_frame) {
                if (f > rest) {
                    push_frames(stream, tone, rest, f - rest);
                }
                fake_bt_stream_push_bad(stream);
                rest = f + 1;
            }
        }
        if (at + packets > rest) {
            push_frames(stream, tone, rest, at + packets - rest);
        }
        vTaskDelay(pdMS_TO_TICKS(packet_ms));
    }
}

static void wait_refs(esp_bt_audio_stream_handle_t stream, int refs)
{
    for (int waited = 0; fake_bt_stream_refs(stream) != refs && waited < 2000; waited += 5) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    TEST_ASSERT_EQUAL_MESSAGE(refs, fake_bt_stream_refs(stream), "stream references");
}

static void wait_refs_within(esp_bt_audio_stream_handle_t stream, int refs, int limit_ms)
{
    int64_t start_us = esp_timer_get_time();

    while (fake_bt_stream_refs(stream) != refs) {
        int elapsed_ms = (int)((esp_timer_get_time() - start_us) / 1000);
        TEST_ASSERT_LESS_THAN_MESSAGE(limit_ms, elapsed_ms, "stream release was not immediate");
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

/* Ends the stream as the package does, waits until the service gave it back and frees it. */
static void finish(esp_bt_audio_stream_handle_t stream)
{
    fake_bt_stream_finish(stream);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(stream, 0);
    fake_bt_stream_close(stream);
}

/* Plays `count` frames and ends the stream. */
static void play(esp_bt_audio_stream_handle_t stream, const ut_tone_t *tone, uint32_t first, uint32_t count,
                 uint32_t per_packet, uint32_t packet_ms)
{
    feed(stream, tone, first, count, per_packet, packet_ms, NO_LOST_FRAME);
    finish(stream);
}

/* ── What the sink received ──────────────────────────────── */

static const char *stats_text(const ut_sink_stats_t *stats)
{
    static char text[256];

    snprintf(text, sizeof(text),
             "frames %" PRIu32 " loud %" PRIu32 " silent %" PRIu32 " eos %" PRIu32 " after %" PRIu32 " runs %" PRIu32
             " gap %" PRIu32 " peak %" PRId32 " crossings %" PRIu32 " samples %" PRIu32 " unequal %" PRIu32
             " pts %" PRId64 "..%" PRId64 " breaks %" PRIu32 " aborts %" PRIu32 " added %" PRIu32,
             stats->frames, stats->loud, stats->silent, stats->eos, stats->after_eos, stats->loud_runs, stats->max_gap,
             stats->peak, stats->crossings, stats->samples, stats->unequal, stats->first_pts, stats->last_pts,
             stats->pts_breaks, stats->aborts, stats->added);
    return text;
}

#define CHECK_STATS(condition, stats)  TEST_ASSERT_MESSAGE((condition), stats_text(&(stats)))

/* Frequency of the tone over the loud frames, in thousandths of a hertz. */
static uint32_t tone_mhz(const ut_sink_stats_t *stats, uint32_t sample_rate)
{
    if (stats->samples == 0) {
        return 0;
    }
    return (uint32_t)((uint64_t)stats->crossings * sample_rate * 500 / stats->samples);
}

/* The tone came through with its level; the frames are contiguous and all of one size. */
static void check_level(const ut_sink_stats_t *stats, uint32_t frame_bytes)
{
    CHECK_STATS(stats->peak > 14000 && stats->peak < 26000, *stats);
    CHECK_STATS(stats->bytes == stats->frames * frame_bytes, *stats);
    CHECK_STATS(stats->first_pts == 0 && stats->last_pts == (int64_t)(stats->frames - 1) * 10 && stats->pts_breaks == 0,
                *stats);
}

static void check_tone(const ut_sink_stats_t *stats, uint32_t sample_rate, uint32_t frame_bytes)
{
    check_level(stats, frame_bytes);
    CHECK_STATS(tone_mhz(stats, sample_rate) > 970000 && tone_mhz(stats, sample_rate) < 1024000, *stats);
}

/* ── Setup with a linked sink ────────────────────────────── */

static ut_media_sink_t *begin_media_le(void)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    TEST_ESP_OK(ut_sink_start(sink));
    return sink;
}

/* Runs the service with the Classic roles and a sink that is linked to both streams and reading. */
static ut_media_sink_t *begin_linked(uint32_t classic_roles, bool global_cache)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(classic_roles, 0, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    ut_sink_request_global_cache(sink, global_cache);
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    TEST_ESP_OK(ut_sink_link(sink, SINK_VOICE, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE));
    TEST_ESP_OK(ut_sink_start(sink));
    return sink;
}

/* Waits for a sink stream to reach counts; 0 does not take part. Fails with the statistics of the stream. */
static void sink_reaches(ut_media_sink_t *sink, esp_media_stream_id_t stream, uint32_t timeout_ms, uint32_t frames,
                         uint32_t loud, uint32_t eos, uint32_t aborts)
{
    ut_sink_stats_t least = {.frames = frames, .loud = loud, .eos = eos, .aborts = aborts};

    if (!ut_sink_wait(sink, stream, &least, timeout_ms)) {
        ut_sink_stats(sink, stream, &least);
        TEST_FAIL_MESSAGE(stats_text(&least));
    }
}

static void end_linked(ut_media_sink_t *sink)
{
    ut_sink_destroy(sink);
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    ut_destroy();
}

/* ── Group 5: received audio ─────────────────────────────── */

TEST_CASE("provider - both received-audio streams carry a PCM track; uplink streams and other ids do not", UT_TAG)
{
    static const struct {
        esp_media_stream_id_t  stream;
        uint32_t  sample_rate;
        uint8_t  channels;
    } tracks[] = {
        {ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, 48000, 2},
        {ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE, 16000, 1},
    };
    esp_media_provider_t provider = {0};
    esp_media_track_info_t info = {0};
    esp_media_service_request_t request = {.need_global_cache = true};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, 0, true, true);
    ut_start();

    for (size_t i = 0; i < sizeof(tracks) / sizeof(tracks[0]); i++) {
        uint16_t count = 0;
        TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), tracks[i].stream, &provider));
        TEST_ESP_OK(esp_media_provider_get_track_num(&provider, &count));
        TEST_ASSERT_EQUAL(1, count);
        TEST_ESP_OK(esp_media_provider_get_track_info(&provider, 0, &info));
        TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, info.type);
        TEST_ASSERT_EQUAL(ESP_FOURCC_PCM, info.info.audio.codec);
        TEST_ASSERT_EQUAL(tracks[i].sample_rate, info.info.audio.sample_rate);
        TEST_ASSERT_EQUAL(16, info.info.audio.bits_per_sample);
        TEST_ASSERT_EQUAL(tracks[i].channels, info.info.audio.channel);
    }

    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()),
                                                                            ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA,
                                                                            &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()),
                                                                            ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE,
                                                                            &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), 99, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_media_service_get_provider(NULL, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, &provider));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                                     NULL));

    TEST_ESP_OK(esp_media_service_set_request(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                              &request));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_media_service_set_request(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA,
                                                    &request));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_media_service_set_request(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                                    NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_media_service_set_request(NULL, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, &request));

    /* The tracks belong to the service, so a sink can link before a run. */
    ut_stop();
    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                               &provider));
    ut_destroy();
}

TEST_CASE("link - a sink that links before any audio gets the A2DP stream as 48 kHz stereo, then EOS", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_sbc(&tone, 400);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, true);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    /* The package callback retained the stream for the downlink. */
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(44100, ut_events()->stream.sample_rate);
    TEST_ASSERT_EQUAL(2, ut_events()->stream.channels);

    /* Four frames a packet are 11.6 ms of audio; 400 frames are 1.16 s. */
    TEST_ASSERT_EQUAL(128, tone.frame_samples);
    play(stream, &tone, 0, tone.frames, 4, 12);

    sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
    /* Nothing follows the end of the track. */
    vTaskDelay(pdMS_TO_TICKS(300));
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_wait_events(2);
    ut_tone_free(&tone);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, ut_events()->stream.stream);

    /* 1.16 s of tone, then silence until the track ends. */
    CHECK_STATS(stats.loud >= 110 && stats.loud <= 122, stats);
    CHECK_STATS(stats.loud_runs == 1 && stats.max_gap == 0, stats);
    CHECK_STATS(stats.silent >= 130 && stats.silent <= 152, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("track - a stream that starts inside the hold continues the audio; after EOS the next stream uses the track again",
          UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_sbc(&tone, 140);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    /* Two streams one after the other; the second starts inside the hold of the first. */
    for (int i = 0; i < 2; i++) {
        esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));

        play(stream, &tone, 0, tone.frames, 4, 12);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_wait_events(4);

    /* Each stream is 0.41 s of tone, and the sink hears one stretch that ends once. */
    CHECK_STATS(stats.eos == 1 && stats.loud >= 74 && stats.loud <= 88, stats);
    CHECK_STATS(stats.loud_runs == 1 && stats.max_gap == 0, stats);

    /* The track stays, so the next stream plays without a new link. */
    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));

    play(stream, &tone, 0, tone.frames, 4, 12);
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 2, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_wait_events(6);
    ut_tone_free(&tone);

    CHECK_STATS(stats.eos == 2 && stats.after_eos >= 30, stats);
    CHECK_STATS(stats.loud >= 112 && stats.loud <= 130, stats);
    check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("voice - call audio of HFP reaches DL_VOICE as 16 kHz mono and a lost frame leaves no gap", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_msbc(&tone, 120);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, false);

    esp_bt_audio_stream_handle_t stream = stream_open(ESP_BT_AUDIO_STREAM_DIR_SINK,
                                                      ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL,
                                                      ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_HFP,
                                                      ESP_BT_AUDIO_STREAM_CODEC_SBC, 16000, 1, &s_hfp_dec,
                                                      sizeof(s_hfp_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(1, ut_events()->stream.channels);

    /* One mSBC frame a packet, 7.5 ms each; the frame in the middle is lost. */
    TEST_ASSERT_EQUAL(120, tone.frame_samples);
    feed(stream, &tone, 0, tone.frames, 1, 7, 60);
    finish(stream);

    sink_reaches(sink, SINK_VOICE, 5000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_VOICE, &stats);
    ut_wait_events(2);
    ut_tone_free(&tone);

    /* 0.9 s of tone is 90 frames; the concealed frame may come out as silence. */
    CHECK_STATS(stats.loud >= 84 && stats.loud <= 94, stats);
    CHECK_STATS(stats.max_gap <= 1 && stats.loud_runs <= 2, stats);
    CHECK_STATS(stats.silent >= 14 && stats.silent <= 30, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 16000, FRAME_BYTES_VOICE);

    end_linked(sink);
}

TEST_CASE("codec - AAC frames without ADTS header are decoded and resampled like SBC", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_aac(&tone, 50);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_AAC, &s_aac_dec, sizeof(s_aac_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_FOURCC_AAC, ut_events()->stream.codec);

    /* One frame a packet is 23.2 ms of audio. */
    TEST_ASSERT_EQUAL(1024, tone.frame_samples);
    play(stream, &tone, 0, tone.frames, 1, 24);

    sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);

    CHECK_STATS(stats.loud >= 104 && stats.loud <= 122, stats);
    CHECK_STATS(stats.loud_runs == 1 && stats.max_gap == 0, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("not decoded - unknown codec and a broken codec configuration give the handle back at once; a stream to send waits",
          UT_TAG)
{
    static const uint8_t s_broken_cfg[3] = {1, 2, 3};
    ut_sink_stats_t stats = {0};
    esp_bt_audio_stream_handle_t streams[3];

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC, false);

    streams[0] = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_UNKNOWN, NULL, 0);
    streams[1] = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, s_broken_cfg, sizeof(s_broken_cfg));
    /* A stream the device sends belongs to the uplink, which waits for its end with no source linked. */
    streams[2] = stream_open(ESP_BT_AUDIO_STREAM_DIR_SOURCE, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
                             ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP, ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 2,
                             &s_a2dp_dec, sizeof(s_a2dp_dec));

    /* Three streams started, and the one to send is reported without a source. */
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_STREAM_DIR_SOURCE, ut_events()->stream.direction);
    TEST_ASSERT_EQUAL(1, ut_events()->stream_errors);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, ut_events()->stream_error.error);
    wait_refs(streams[0], 0);
    wait_refs(streams[1], 0);
    wait_refs(streams[2], 1);
    for (size_t i = 0; i < 2; i++) {
        emit_state(streams[i], ESP_BT_AUDIO_STREAM_STATE_RELEASED);
        fake_bt_stream_close(streams[i]);
    }
    ut_wait_events(6);
    emit_state(streams[2], ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(streams[2], 0);
    ut_wait_events(7);
    emit_state(streams[2], ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(streams[2]);

    /* Nothing is decoded, so the sink hears nothing and no track ends. */
    vTaskDelay(pdMS_TO_TICKS(300));
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    CHECK_STATS(stats.frames == 0 && stats.eos == 0, stats);

    end_linked(sink);
}

TEST_CASE("codec - LC3 stereo 48 kHz 10 ms and 7.5 ms frames are decoded and PLC conceals lost frames", UT_TAG)
{
    static const struct {
        uint8_t   frame_dms;
        uint16_t  nbyte;
        uint32_t  frames;
        uint32_t  packet_ms;
    } cases[] = {
        {100, 100, 200, 9},
        {75, 75, 260, 7},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ut_tone_t tone = {0};
        ut_sink_stats_t stats = {0};
        esp_lc3_dec_cfg_t lc3_dec = {
            .sample_rate = 48000,
            .channel = 2,
            .bits_per_sample = 16,
            .frame_dms = cases[i].frame_dms,
            .nbyte = cases[i].nbyte,
            .is_cbr = true,
            .len_prefixed = false,
            .enable_plc = true,
        };

        ut_tone_encode_lc3(&tone, cases[i].frames, 48000, 2, cases[i].frame_dms, cases[i].nbyte);

        ut_create(ESP_BT_SERVICE_HOST_OWNED);
        ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
        ut_start();
        ut_subscribe();

        ut_media_sink_t *sink = ut_sink_create();
        TEST_ASSERT_NOT_NULL(sink);
        TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
        TEST_ESP_OK(ut_sink_start(sink));

        esp_bt_audio_stream_handle_t stream = stream_open(
            ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
            ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST, ESP_BT_AUDIO_STREAM_CODEC_LC3, 48000, 2, &lc3_dec,
            sizeof(lc3_dec));
        ut_wait_events(1);
        TEST_ASSERT_EQUAL(ESP_FOURCC_LC3, ut_events()->stream.codec);

        feed(stream, &tone, 0, tone.frames, 1, cases[i].packet_ms, NO_LOST_FRAME);
        finish(stream);

        sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
        ut_sink_stats(sink, SINK_MEDIA, &stats);
        ut_tone_free(&tone);

        CHECK_STATS(stats.loud >= 180 && stats.loud <= 220, stats);
        CHECK_STATS(stats.loud_runs == 1 && stats.max_gap == 0, stats);
        CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
        check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

        end_linked(sink);
        ut_prepare();
    }

    /* Lost frame triggers LC3 PLC without leaving a silent gap. */
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    esp_lc3_dec_cfg_t lc3_dec = {
        .sample_rate = 48000,
        .channel = 2,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 100,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };
    ut_tone_encode_lc3(&tone, 100, 48000, 2, 100, 100);
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_subscribe();
    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    TEST_ESP_OK(ut_sink_start(sink));
    esp_bt_audio_stream_handle_t stream = stream_open(
        ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST, ESP_BT_AUDIO_STREAM_CODEC_LC3, 48000, 2, &lc3_dec, sizeof(lc3_dec));
    ut_wait_events(1);
    feed(stream, &tone, 0, tone.frames, 1, 9, 50);
    finish(stream);
    sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);
    CHECK_STATS(stats.loud >= 80 && stats.loud <= 110, stats);
    CHECK_STATS(stats.max_gap <= 1 && stats.loud_runs <= 2, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_level(&stats, FRAME_BYTES_MEDIA);
    end_linked(sink);
}

TEST_CASE("codec - LC3 conversational 16 kHz mono reaches DL_VOICE and PLC conceals lost frames", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    esp_lc3_dec_cfg_t lc3_dec = {
        .sample_rate = 16000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 40,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };

    ut_tone_encode_lc3(&tone, 90, 16000, 1, 100, 40);

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_link(sink, SINK_VOICE, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE));
    TEST_ESP_OK(ut_sink_start(sink));

    esp_bt_audio_stream_handle_t stream = stream_open(
        ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL,
        ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST, ESP_BT_AUDIO_STREAM_CODEC_LC3, 16000, 1, &lc3_dec, sizeof(lc3_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE, ut_events()->stream.stream);
    TEST_ASSERT_EQUAL(ESP_FOURCC_LC3, ut_events()->stream.codec);

    feed(stream, &tone, 0, tone.frames, 1, 10, 45);
    finish(stream);

    sink_reaches(sink, SINK_VOICE, 5000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_VOICE, &stats);
    ut_tone_free(&tone);

    CHECK_STATS(stats.loud >= 80 && stats.loud <= 94, stats);
    CHECK_STATS(stats.max_gap <= 1 && stats.loud_runs <= 2, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 16000, FRAME_BYTES_VOICE);

    end_linked(sink);
}

TEST_CASE("dual - two mono LC3 sink streams (Left and Right) merge into stereo DL_MEDIA", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    esp_lc3_dec_cfg_t lc3_dec = {
        .sample_rate = 48000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 100,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };

    ut_tone_encode_lc3(&tone, 90, 48000, 1, 100, 100);

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    TEST_ESP_OK(ut_sink_start(sink));

    bt_service_audio_stream_t left_props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_LC3,
        .sample_rate = 48000,
        .channels = 1,
        .locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT,
        .bits = 16,
        .codec_cfg_size = sizeof(lc3_dec),
    };
    memcpy(left_props.codec_cfg, &lc3_dec, sizeof(lc3_dec));
    bt_service_audio_stream_t right_props = left_props;
    right_props.locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;

    esp_bt_audio_stream_handle_t left = fake_bt_stream_open(&left_props);
    esp_bt_audio_stream_handle_t right = fake_bt_stream_open(&right_props);
    TEST_ASSERT_NOT_NULL(left);
    TEST_ASSERT_NOT_NULL(right);
    emit_state(left, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    emit_state(right, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(left));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(right));

    for (uint32_t f = 0; f < tone.frames; f++) {
        push_frames(left, &tone, f, 1);
        push_frames(right, &tone, f, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    fake_bt_stream_finish(left);
    fake_bt_stream_finish(right);
    emit_state(left, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(right, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(left, 0);
    wait_refs(right, 0);
    fake_bt_stream_close(left);
    fake_bt_stream_close(right);

    sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);

    CHECK_STATS(stats.loud >= 80 && stats.loud <= 95, stats);
    CHECK_STATS(stats.unequal == 0 && stats.loud_runs == 1 && stats.max_gap == 0, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("dual - A2DP stereo then LE mono keeps only the LE stream on DL_MEDIA", UT_TAG)
{
    esp_lc3_dec_cfg_t lc3_dec = {
        .sample_rate = 48000,
        .channel = 1,
        .bits_per_sample = 16,
        .frame_dms = 100,
        .nbyte = 100,
        .is_cbr = true,
        .len_prefixed = false,
        .enable_plc = true,
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    TEST_ESP_OK(ut_sink_start(sink));

    esp_bt_audio_stream_handle_t a2dp = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(a2dp));

    bt_service_audio_stream_t le_props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_LC3,
        .sample_rate = 48000,
        .channels = 1,
        .locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT,
        .bits = 16,
        .codec_cfg_size = sizeof(lc3_dec),
    };
    memcpy(le_props.codec_cfg, &lc3_dec, sizeof(lc3_dec));

    esp_bt_audio_stream_handle_t le = fake_bt_stream_open(&le_props);
    TEST_ASSERT_NOT_NULL(le);
    emit_state(le, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    ut_wait_events(2);
    wait_refs(a2dp, 0);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(le));

    fake_bt_stream_close(a2dp);
    finish(le);
    end_linked(sink);
}

TEST_CASE("dual - A2DP media then LE Front Right mono releases A2DP and plays equal stereo", UT_TAG)
{
    static const uint32_t a2dp_channels[] = {2, 1};

    for (size_t i = 0; i < sizeof(a2dp_channels) / sizeof(a2dp_channels[0]); i++) {
        ut_tone_t tone = {0};
        ut_sink_stats_t stats = {0};

        ut_tone_encode_lc3(&tone, 90, 48000, 1, 100, 100);
        ut_media_sink_t *sink = begin_media_le();
        esp_bt_audio_stream_handle_t a2dp = (a2dp_channels[i] == 1) ? a2dp_mono_stream()
                                                                    : a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC,
                                                                                  &s_a2dp_dec, sizeof(s_a2dp_dec));
        wait_refs(a2dp, 1);

        esp_bt_audio_stream_handle_t le = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT);
        wait_refs_within(a2dp, 0, 250);
        TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(le));
        fake_bt_stream_close(a2dp);

        for (uint32_t f = 0; f < tone.frames; f++) {
            push_frames(le, &tone, f, 1);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        finish(le);

        sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
        ut_sink_stats(sink, SINK_MEDIA, &stats);
        ut_tone_free(&tone);

        CHECK_STATS(stats.loud >= 80 && stats.loud <= 95, stats);
        CHECK_STATS(stats.unequal == 0 && stats.loud_runs == 1 && stats.max_gap == 0, stats);
        CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
        check_tone(&stats, 48000, FRAME_BYTES_MEDIA);
        end_linked(sink);
    }
}

TEST_CASE("dual - LE Front Right mono then A2DP mono releases the LE stream", UT_TAG)
{
    ut_media_sink_t *sink = begin_media_le();
    esp_bt_audio_stream_handle_t le = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT);
    wait_refs(le, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_bt_audio_stream_handle_t a2dp = a2dp_mono_stream();
    wait_refs_within(le, 0, 250);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(a2dp));

    fake_bt_stream_close(le);
    finish(a2dp);
    end_linked(sink);
}

TEST_CASE("dual - A2DP stereo preempts paired LE mono streams and drops queued Right audio", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_tone_encode_lc3(&tone, 8, 48000, 1, 100, 100);

    ut_media_sink_t *sink = begin_media_le();
    esp_bt_audio_stream_handle_t left = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT);
    esp_bt_audio_stream_handle_t right = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT);
    wait_refs(left, 1);
    wait_refs(right, 1);

    const int extra = 4;

    /* Hold right-channel reads only while queueing packets and triggering A2DP preemption so the
     * downlink task cannot drain the queue across cores before evicting the LE streams. */
    fake_bt_stream_hold_reads(right, true);
    for (int n = 0; n < FAKE_STREAM_QUEUE_LEN - extra; n++) {
        push_frames(right, &tone, 0, 1);
    }
    esp_bt_audio_stream_handle_t a2dp = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    wait_refs_within(left, 0, 250);
    wait_refs_within(right, 0, 250);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(a2dp));

    /* Re-enable reads before checking that neither queued nor newly pushed packets are read. */
    fake_bt_stream_hold_reads(right, false);
    int queued = ((fake_stream_t *)right)->count;
    TEST_ASSERT_GREATER_THAN(0, queued);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(queued, ((fake_stream_t *)right)->count);
    for (int n = 0; n < extra; n++) {
        push_frames(right, &tone, 0, 1);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(queued + extra, ((fake_stream_t *)right)->count);

    ut_tone_free(&tone);
    fake_bt_stream_close(left);
    fake_bt_stream_close(right);
    finish(a2dp);
    end_linked(sink);
}

TEST_CASE("dual - one LE mono STOPPED without is_done times out while the other keeps packets", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_tone_encode_lc3(&tone, 80, 48000, 1, 100, 100);

    ut_media_sink_t *sink = begin_media_le();
    esp_bt_audio_stream_handle_t left = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT);
    esp_bt_audio_stream_handle_t right = le_media_mono(ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT);
    wait_refs(left, 1);
    wait_refs(right, 1);
    for (uint32_t f = 0; f < 4; f++) {
        push_frames(left, &tone, f, 1);
        push_frames(right, &tone, f, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    emit_state(left, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(right, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    int64_t start_us = esp_timer_get_time();
    uint32_t frame = 4;
    while (fake_bt_stream_refs(right) != 0) {
        int elapsed_ms = (int)((esp_timer_get_time() - start_us) / 1000);
        TEST_ASSERT_LESS_THAN_MESSAGE(800, elapsed_ms, "Right slot ending was not bounded by the wall clock");
        push_frames(left, &tone, frame % tone.frames, 1);
        frame++;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    int elapsed_ms = (int)((esp_timer_get_time() - start_us) / 1000);
    TEST_ASSERT_GREATER_OR_EQUAL(200, elapsed_ms);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(left));

    fake_bt_stream_finish(left);
    wait_refs(left, 0);
    ut_tone_free(&tone);
    fake_bt_stream_close(left);
    fake_bt_stream_close(right);
    end_linked(sink);
}

TEST_CASE("stop - a playing stream is given back before the package is deinitialized, and a new run plays again", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    uint32_t frames_before = 0;

    ut_tone_encode_sbc(&tone, 200);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));
    feed(stream, &tone, 0, 120, 4, 12, NO_LOST_FRAME);
    sink_reaches(sink, SINK_MEDIA, 3000, 0, 20, 0, 0);

    /* The stream is still open and playing when the service stops. */
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(stream));
    fake_bt_stream_close(stream);
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    sink_reaches(sink, SINK_MEDIA, 2000, 0, 0, 0, 1);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    frames_before = stats.frames;
    vTaskDelay(pdMS_TO_TICKS(300));
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    TEST_ASSERT_EQUAL(frames_before, stats.frames);

    /* The sink stayed linked: the next stream announces the track again and plays on it. */
    ut_start();
    stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    play(stream, &tone, 120, 80, 4, 12);
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);

    /* About 0.35 s before the stop and the 0.23 s of the second stream. */
    CHECK_STATS(stats.loud >= 38 && stats.loud <= 60, stats);
    CHECK_STATS(stats.eos == 1 && stats.aborts == 1 && stats.added >= 1, stats);

    end_linked(sink);
}

TEST_CASE("sink - a sink that stopped hears the stream again when it runs, links again, or the next stream starts", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    uint32_t frames_before = 0;

    ut_tone_encode_sbc(&tone, 600);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    /* The sink stops in the middle of a stream, which aborts the track of the source. */
    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);
    sink_reaches(sink, SINK_MEDIA, 3000, 0, 10, 0, 0);
    TEST_ESP_OK(ut_sink_stop(sink));
    feed(stream, &tone, 80, 80, 4, 12, NO_LOST_FRAME);
    vTaskDelay(pdMS_TO_TICKS(100));
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    frames_before = stats.frames;

    /* The sink runs again without a new link: the track is announced again and the same stream goes on. */
    TEST_ESP_OK(ut_sink_start(sink));
    feed(stream, &tone, 160, 160, 4, 12, NO_LOST_FRAME);
    sink_reaches(sink, SINK_MEDIA, 3000, frames_before + 10, 0, 0, 0);
    play(stream, &tone, 320, 80, 4, 12);
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 1, 0);

    /* Linked anew after the sink stopped once more. */
    TEST_ESP_OK(ut_sink_stop(sink));
    ut_sink_unlink(sink, SINK_MEDIA);
    TEST_ESP_OK(ut_sink_start(sink));
    TEST_ESP_OK(ut_sink_link(sink, SINK_MEDIA, ut_service(), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA));
    stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    play(stream, &tone, 400, 80, 4, 12);
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 2, 0);

    /* A stream that starts while the sink is stopped is there once the sink runs. */
    TEST_ESP_OK(ut_sink_stop(sink));
    stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    feed(stream, &tone, 480, 60, 4, 12, NO_LOST_FRAME);
    TEST_ESP_OK(ut_sink_start(sink));
    feed(stream, &tone, 540, 60, 4, 12, NO_LOST_FRAME);
    finish(stream);
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 3, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);

    /* Only a stop of the service aborts the track from the side of the source. */
    CHECK_STATS(stats.eos == 3 && stats.aborts == 0 && stats.added >= 2, stats);
    CHECK_STATS(stats.loud >= 60, stats);

    end_linked(sink);
}

TEST_CASE("stress - ten streams back to back are all given back and end as one track", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_sbc(&tone, 40);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    for (int i = 0; i < 10; i++) {
        esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));

        TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));
        /* Each stream is 0.12 s of tone; the next one starts before the hold ends. */
        play(stream, &tone, 0, tone.frames, 4, 12);
    }
    sink_reaches(sink, SINK_MEDIA, 7000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_wait_events(20);
    ut_tone_free(&tone);

    /* 1.16 s of tone in all. Every decoder start begins with a quiet ripple, so the frequency is not measured here. */
    CHECK_STATS(stats.loud >= 108 && stats.loud <= 122, stats);
    CHECK_STATS(stats.loud_runs == 1 && stats.max_gap == 0, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_level(&stats, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("lifecycle - five runs with a playing stream leave no handle behind and the sink recovers every time", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_sbc(&tone, 400);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    for (int run = 0; run < 5; run++) {
        esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));

        feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);
        sink_reaches(sink, SINK_MEDIA, 3000, (uint32_t)(10 * (run + 1)), 0, 0, 0);
        ut_stop();
        TEST_ASSERT_EQUAL(0, fake_bt_stream_refs(stream));
        fake_bt_stream_close(stream);
        TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
        sink_reaches(sink, SINK_MEDIA, 2000, 0, 0, 0, (uint32_t)(run + 1));
        ut_start();
    }
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_tone_free(&tone);

    CHECK_STATS(stats.frames >= 50 && stats.loud >= 40, stats);
    CHECK_STATS(stats.aborts == 5 && stats.eos == 0, stats);

    end_linked(sink);
}

TEST_CASE("mono - an A2DP stream in mono is played as stereo with both channels alike", UT_TAG)
{
    static const esp_sbc_dec_cfg_t mono_dec = {.sbc_mode = ESP_SBC_MODE_STD, .ch_num = 1, .enable_plc = true};
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};

    ut_tone_encode_sbc_mono(&tone, 300);

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = stream_open(ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
                                                      ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
                                                      ESP_BT_AUDIO_STREAM_CODEC_SBC, 44100, 1, &mono_dec, sizeof(mono_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(1, ut_events()->stream.channels);

    /* 128 samples of one channel a frame: 300 frames are 0.87 s of audio. */
    TEST_ASSERT_EQUAL(128, tone.frame_samples);
    play(stream, &tone, 0, tone.frames, 4, 12);

    sink_reaches(sink, SINK_MEDIA, 6000, 0, 0, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    ut_wait_events(2);
    ut_tone_free(&tone);

    CHECK_STATS(stats.loud >= 80 && stats.loud <= 94, stats);
    CHECK_STATS(stats.unequal == 0 && stats.loud_runs == 1 && stats.max_gap == 0, stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0, stats);
    check_tone(&stats, 48000, FRAME_BYTES_MEDIA);

    end_linked(sink);
}

TEST_CASE("downlink - stream_release_read failure: ends stream and stops decoding queued packets", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    bt_service_audio_stream_t props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
        .sample_rate = 44100,
        .channels = 2,
        .bits = 16,
        .codec_cfg_size = sizeof(s_a2dp_dec),
    };

    ut_tone_encode_sbc(&tone, 60);
    memcpy(props.codec_cfg, &s_a2dp_dec, sizeof(s_a2dp_dec));

    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = fake_bt_stream_open(&props);
    TEST_ASSERT_NOT_NULL(stream);
    for (uint32_t i = 0; i < 60; i += 4) {
        push_frames(stream, &tone, i, 4);
    }
    fake_bt_stream_fail_read_release(stream, 1);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);

    ut_wait_events(1);
    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    ut_wait_events(2);
    fake_bt_stream_close(stream);
    ut_tone_free(&tone);

    vTaskDelay(pdMS_TO_TICKS(300));
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    CHECK_STATS(stats.frames == 0 && stats.eos == 0, stats);

    end_linked(sink);
}

TEST_CASE("downlink - same-handle STOP then START during release: keeps new stream active and delivers audio", UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t before = {0};
    ut_sink_stats_t after = {0};

    ut_tone_encode_sbc(&tone, 200);
    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));

    feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);
    sink_reaches(sink, SINK_MEDIA, 3000, 10, 5, 0, 0);

    SemaphoreHandle_t release_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t release_allow = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(release_entered);
    TEST_ASSERT_NOT_NULL(release_allow);
    fake_bt_state()->release_entered = release_entered;
    fake_bt_state()->release_allow = release_allow;

    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(release_entered, pdMS_TO_TICKS(3000)));
    TEST_ASSERT_EQUAL(2, fake_bt_stream_refs(stream));
    fake_bt_state()->release_entered = NULL;
    fake_bt_state()->release_allow = NULL;
    xSemaphoreGive(release_allow);

    wait_refs(stream, 1);
    ut_wait_events(3);
    ut_sink_stats(sink, SINK_MEDIA, &before);

    feed(stream, &tone, 80, 120, 4, 12, NO_LOST_FRAME);
    sink_reaches(sink, SINK_MEDIA, 4000, before.frames + 20, before.loud + 15, 0, 0);
    ut_sink_stats(sink, SINK_MEDIA, &after);
    CHECK_STATS(after.loud > before.loud, after);

    /* Omit the done marker so slot-based ending timeout exercises active handle tracking. */
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(stream);
    sink_reaches(sink, SINK_MEDIA, 4000, 0, 0, 1, 0);

    vSemaphoreDelete(release_entered);
    vSemaphoreDelete(release_allow);
    ut_tone_free(&tone);
    end_linked(sink);
}

TEST_CASE("downlink - same-handle STOP, START, STOP during release: releases both refs via ending timeout", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_tone_encode_sbc(&tone, 80);
    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));

    feed(stream, &tone, 0, 40, 4, 12, NO_LOST_FRAME);

    SemaphoreHandle_t release_entered = xSemaphoreCreateBinary();
    SemaphoreHandle_t release_allow = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(release_entered);
    TEST_ASSERT_NOT_NULL(release_allow);
    fake_bt_state()->release_entered = release_entered;
    fake_bt_state()->release_allow = release_allow;

    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(release_entered, pdMS_TO_TICKS(3000)));
    TEST_ASSERT_EQUAL(2, fake_bt_stream_refs(stream));

    /* Second STOP arrives while the old reference is releasing, with no done marker. */
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    ut_wait_events(4);

    fake_bt_state()->release_entered = NULL;
    fake_bt_state()->release_allow = NULL;
    xSemaphoreGive(release_allow);

    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(stream);

    vSemaphoreDelete(release_entered);
    vSemaphoreDelete(release_allow);
    ut_tone_free(&tone);
    end_linked(sink);
}

TEST_CASE("downlink - queued same-handle STOP, START, STOP: releases both refs via ending timeout", UT_TAG)
{
    ut_tone_t tone = {0};

    ut_tone_encode_sbc(&tone, 80);
    ut_media_sink_t *sink = begin_linked(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, false);

    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(1, fake_bt_stream_refs(stream));

    feed(stream, &tone, 0, 40, 4, 12, NO_LOST_FRAME);

    /* Omit the done marker on the second stop so slot-based ending timeout runs. */
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STARTED);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_STOPPED);
    ut_wait_events(4);

    wait_refs(stream, 0);
    emit_state(stream, ESP_BT_AUDIO_STREAM_STATE_RELEASED);
    fake_bt_stream_close(stream);
    ut_tone_free(&tone);
    end_linked(sink);
}

/**
 * @brief  Context for helper task invoking set_request or link concurrently
 */
typedef struct {
    esp_bt_service_t             *service;  /*!< Bluetooth service under test */
    ut_media_sink_t              *sink;     /*!< Media sink for live link test */
    esp_media_service_request_t   request;  /*!< Request passed to set_request */
    esp_err_t                     ret;      /*!< Return code from the concurrent call */
    SemaphoreHandle_t             started;  /*!< Given right before entering the concurrent call */
    SemaphoreHandle_t             done;     /*!< Given once the concurrent call returns */
} dl_reconfig_task_ctx_t;

static void set_request_task(void *arg)
{
    dl_reconfig_task_ctx_t *ctx = arg;

    xSemaphoreGive(ctx->started);
    ctx->ret = esp_media_service_set_request(ESP_SERVICE_BASE(ctx->service), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                             &ctx->request);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

static void live_link_task(void *arg)
{
    dl_reconfig_task_ctx_t *ctx = arg;

    xSemaphoreGive(ctx->started);
    ctx->ret = ut_sink_link(ctx->sink, SINK_MEDIA, ctx->service, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("downlink - held frame across set_request: waits until release_frame then resumes delivery", UT_TAG)
{
    static const bool cache_modes[2] = {false, true};
    ut_tone_t tone = {0};
    esp_media_provider_t provider = {0};

    ut_tone_encode_sbc(&tone, 240);
    uint8_t *saved = malloc(FRAME_BYTES_MEDIA);
    TEST_ASSERT_NOT_NULL(saved);
    SemaphoreHandle_t started = xSemaphoreCreateBinary();
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(started);
    TEST_ASSERT_NOT_NULL(done);

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                               &provider));
    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);

    for (size_t i = 0; i < 2; i++) {
        esp_media_frame_t held = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
        TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &held, 2000));
        TEST_ASSERT_NOT_NULL(held.data);
        TEST_ASSERT_EQUAL_UINT32(FRAME_BYTES_MEDIA, held.size);
        memcpy(saved, held.data, FRAME_BYTES_MEDIA);

        dl_reconfig_task_ctx_t ctx = {
            .service = ut_service(),
            .request = {.need_global_cache = cache_modes[i]},
            .ret = ESP_FAIL,
            .started = started,
            .done = done,
        };
        BaseType_t created = xTaskCreate(set_request_task, "dl_set_req", RECONFIG_TASK_STACK, &ctx, RECONFIG_TASK_PRIO,
                                         NULL);
        TEST_ASSERT_EQUAL(pdPASS, created);
        TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(started, pdMS_TO_TICKS(1000)));
        TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(done, pdMS_TO_TICKS(50)));
        TEST_ASSERT_EQUAL_INT(0, memcmp(saved, held.data, FRAME_BYTES_MEDIA));

        TEST_ESP_OK(esp_media_provider_release_frame(&provider, &held));
        TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(done, pdMS_TO_TICKS(2000)));
        TEST_ESP_OK(ctx.ret);

        feed(stream, &tone, 80 + (uint32_t)i * 60, 60, 4, 12, NO_LOST_FRAME);
        esp_media_frame_t next_frame = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
        TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &next_frame, 2000));
        TEST_ASSERT_NOT_NULL(next_frame.data);
        TEST_ASSERT_EQUAL_UINT32(FRAME_BYTES_MEDIA, next_frame.size);
        TEST_ESP_OK(esp_media_provider_release_frame(&provider, &next_frame));
    }

    finish(stream);
    vSemaphoreDelete(started);
    vSemaphoreDelete(done);
    free(saved);
    ut_tone_free(&tone);
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    ut_destroy();
}

TEST_CASE("downlink - held frame across live link without unlink: waits until release_frame then sink receives frames",
          UT_TAG)
{
    ut_tone_t tone = {0};
    ut_sink_stats_t stats = {0};
    esp_media_provider_t provider = {0};

    ut_tone_encode_sbc(&tone, 240);
    uint8_t *saved = malloc(FRAME_BYTES_MEDIA);
    TEST_ASSERT_NOT_NULL(saved);
    SemaphoreHandle_t started = xSemaphoreCreateBinary();
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(started);
    TEST_ASSERT_NOT_NULL(done);

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    ut_media_sink_t *sink = ut_sink_create();
    TEST_ASSERT_NOT_NULL(sink);
    TEST_ESP_OK(ut_sink_start(sink));

    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                               &provider));
    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);

    esp_media_frame_t held = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &held, 2000));
    TEST_ASSERT_NOT_NULL(held.data);
    TEST_ASSERT_EQUAL_UINT32(FRAME_BYTES_MEDIA, held.size);
    memcpy(saved, held.data, FRAME_BYTES_MEDIA);

    dl_reconfig_task_ctx_t ctx = {
        .service = ut_service(),
        .sink = sink,
        .ret = ESP_FAIL,
        .started = started,
        .done = done,
    };
    BaseType_t created = xTaskCreate(live_link_task, "dl_live_link", RECONFIG_TASK_STACK, &ctx, RECONFIG_TASK_PRIO,
                                     NULL);
    TEST_ASSERT_EQUAL(pdPASS, created);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(started, pdMS_TO_TICKS(1000)));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(done, pdMS_TO_TICKS(50)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(saved, held.data, FRAME_BYTES_MEDIA));

    TEST_ESP_OK(esp_media_provider_release_frame(&provider, &held));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(done, pdMS_TO_TICKS(2000)));
    TEST_ESP_OK(ctx.ret);

    play(stream, &tone, 80, 160, 4, 12);
    sink_reaches(sink, SINK_MEDIA, 6000, 20, 10, 1, 0);
    ut_sink_stats(sink, SINK_MEDIA, &stats);
    CHECK_STATS(stats.eos == 1 && stats.after_eos == 0 && stats.aborts == 0 && stats.loud >= 10, stats);

    vSemaphoreDelete(started);
    vSemaphoreDelete(done);
    free(saved);
    ut_tone_free(&tone);
    end_linked(sink);
}

/**
 * @brief  Context for the task that aborts the downlink provider
 */
typedef struct {
    const esp_media_provider_t *provider;  /*!< Provider aborted while a frame is held */
    esp_err_t                   ret;       /*!< Return code from abort */
    SemaphoreHandle_t           started;   /*!< Given right before abort */
    SemaphoreHandle_t           done;      /*!< Given once abort returns */
} dl_abort_task_ctx_t;

static void provider_abort_task(void *arg)
{
    dl_abort_task_ctx_t *ctx = arg;

    xSemaphoreGive(ctx->started);
    ctx->ret = esp_media_provider_abort(ctx->provider);
    xSemaphoreGive(ctx->done);
    vTaskDelete(NULL);
}

TEST_CASE("downlink - held frame across concurrent abort and set_request: both return and a later frame is acquired",
          UT_TAG)
{
    ut_tone_t tone = {0};
    esp_media_provider_t provider = {0};

    ut_tone_encode_sbc(&tone, 240);
    uint8_t *saved = malloc(FRAME_BYTES_MEDIA);
    TEST_ASSERT_NOT_NULL(saved);
    SemaphoreHandle_t abort_started = xSemaphoreCreateBinary();
    SemaphoreHandle_t abort_done = xSemaphoreCreateBinary();
    SemaphoreHandle_t reconfig_started = xSemaphoreCreateBinary();
    SemaphoreHandle_t reconfig_done = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(abort_started);
    TEST_ASSERT_NOT_NULL(abort_done);
    TEST_ASSERT_NOT_NULL(reconfig_started);
    TEST_ASSERT_NOT_NULL(reconfig_done);

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    TEST_ESP_OK(esp_media_service_get_provider(ESP_SERVICE_BASE(ut_service()), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                               &provider));
    esp_bt_audio_stream_handle_t stream = a2dp_stream(ESP_BT_AUDIO_STREAM_CODEC_SBC, &s_a2dp_dec, sizeof(s_a2dp_dec));
    feed(stream, &tone, 0, 80, 4, 12, NO_LOST_FRAME);

    esp_media_frame_t held = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &held, 2000));
    TEST_ASSERT_NOT_NULL(held.data);
    TEST_ASSERT_EQUAL_UINT32(FRAME_BYTES_MEDIA, held.size);
    memcpy(saved, held.data, FRAME_BYTES_MEDIA);

    dl_abort_task_ctx_t abort_ctx = {
        .provider = &provider,
        .ret = ESP_FAIL,
        .started = abort_started,
        .done = abort_done,
    };
    /* Above this task so abort enters and waits on the held frame before set_request starts. */
    UBaseType_t abort_prio = uxTaskPriorityGet(NULL);
    if (abort_prio < (configMAX_PRIORITIES - 1)) {
        abort_prio++;
    }
    BaseType_t created = xTaskCreate(provider_abort_task, "dl_abort", RECONFIG_TASK_STACK, &abort_ctx, abort_prio,
                                     NULL);
    TEST_ASSERT_EQUAL(pdPASS, created);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(abort_started, pdMS_TO_TICKS(1000)));

    dl_reconfig_task_ctx_t reconfig_ctx = {
        .service = ut_service(),
        .request = {.need_global_cache = false},
        .ret = ESP_FAIL,
        .started = reconfig_started,
        .done = reconfig_done,
    };
    created = xTaskCreate(set_request_task, "dl_set_req", RECONFIG_TASK_STACK, &reconfig_ctx, RECONFIG_TASK_PRIO, NULL);
    TEST_ASSERT_EQUAL(pdPASS, created);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(reconfig_started, pdMS_TO_TICKS(1000)));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(abort_done, pdMS_TO_TICKS(50)));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(reconfig_done, pdMS_TO_TICKS(50)));
    TEST_ASSERT_EQUAL_INT(0, memcmp(saved, held.data, FRAME_BYTES_MEDIA));

    TEST_ESP_OK(esp_media_provider_release_frame(&provider, &held));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(abort_done, pdMS_TO_TICKS(2000)));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(reconfig_done, pdMS_TO_TICKS(2000)));
    TEST_ESP_OK(abort_ctx.ret);
    TEST_ESP_OK(reconfig_ctx.ret);

    feed(stream, &tone, 80, 60, 4, 12, NO_LOST_FRAME);
    esp_media_frame_t next_frame = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    TEST_ESP_OK(esp_media_provider_acquire_frame(&provider, &next_frame, 2000));
    TEST_ASSERT_NOT_NULL(next_frame.data);
    TEST_ASSERT_EQUAL_UINT32(FRAME_BYTES_MEDIA, next_frame.size);
    TEST_ESP_OK(esp_media_provider_release_frame(&provider, &next_frame));

    finish(stream);
    vSemaphoreDelete(abort_started);
    vSemaphoreDelete(abort_done);
    vSemaphoreDelete(reconfig_started);
    vSemaphoreDelete(reconfig_done);
    free(saved);
    ut_tone_free(&tone);
    ut_stop();
    TEST_ASSERT_EQUAL(0, fake_bt_state()->streams_held_at_deinit);
    ut_destroy();
}
