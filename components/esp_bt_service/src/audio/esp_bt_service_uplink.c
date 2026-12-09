/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_ae_rate_cvt.h"
#include "esp_fourcc.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "esp_aac_enc.h"
#include "esp_audio_enc.h"
#include "esp_lc3_enc.h"
#include "esp_sbc_enc.h"
#include "esp_media_provider.h"

#include "esp_bt_service_scheduler.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_audio_priv.h"
#include "esp_bt_service_ring.h"

static const char *TAG = "BT_SVC_UL";

#define UL_MAX_STREAMS       2
#define DEFAULT_STACK_SIZE   8192
#define DEFAULT_PRIORITY     10
#define READ_WAIT_MS         20
#define WAKE_WAIT_MS         20
#define BLOCKED_WAIT_MS      200
#define WAKE_MAX             16
#define CATCHUP_FRAMES       4
#define PULL_MAX_FRAMES      8
#define TASK_JOIN_MS         5000
#define CHUNK_MS             20
#define RING_DROP_MIN_MS     20
#define WRITE_WAIT_MS        20
#define DETAIL_MAX           112
#define NEVER_US             (INT64_MAX / 4)
#define RESAMPLE_COMPLEXITY  CONFIG_ESP_BT_SERVICE_RESAMPLE_QUALITY
#define BUFFER_MS_VOICE      120
#define BUFFER_MS_MEDIA      200
#define PREROLL_VOICE_MS     40
#define PREROLL_MEDIA_MS     40
#define UL_ERROR_NONE        ((esp_bt_service_audio_stream_error_t)-1)

typedef enum {
    BT_SERVICE_UL_FEEDING = 0,
    BT_SERVICE_UL_SOURCE_LOST,    /*!< The source delivers nothing any more */
    BT_SERVICE_UL_STREAM_LOST,    /*!< The stream takes no audio */
    BT_SERVICE_UL_ENCODE_FAILED,  /*!< The encoder failed */
} bt_service_ul_step_t;

/**
 * @brief  PCM a sink stream takes and how much of it is kept
 */
typedef struct {
    uint32_t  sample_rate;  /*!< Sample rate in Hz */
    uint8_t   channels;     /*!< Channels */
    uint32_t  buffer_ms;    /*!< Audio kept between the source and the encoder */
    uint32_t  preroll_ms;   /*!< Audio that is still sent when a stream starts */
} bt_service_ul_format_t;

static const bt_service_ul_format_t s_format[BT_SERVICE_AUDIO_UPLINK_MAX] = {
    [BT_SERVICE_AUDIO_UPLINK_VOICE] = {.sample_rate = 16000, .channels = 1, .buffer_ms = BUFFER_MS_VOICE, .preroll_ms = PREROLL_VOICE_MS},
    [BT_SERVICE_AUDIO_UPLINK_MEDIA] = {.sample_rate = 48000, .channels = 2, .buffer_ms = BUFFER_MS_MEDIA, .preroll_ms = PREROLL_MEDIA_MS},
};

static const char *const s_task_name[BT_SERVICE_AUDIO_UPLINK_MAX] = {
    [BT_SERVICE_AUDIO_UPLINK_VOICE] = ESP_BT_SERVICE_SCHED_TASK_UPLINK_VOICE,
    [BT_SERVICE_AUDIO_UPLINK_MEDIA] = ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA,
};

/**
 * @brief  Encoder calls of one codec
 */
typedef struct {
    esp_audio_err_t (*open)(void *cfg, uint32_t cfg_size, void **out_enc);
    esp_audio_err_t (*frame_size)(void *enc, int *in_size, int *out_size);
    esp_audio_err_t (*encode)(void *enc, esp_audio_enc_in_frame_t *in, esp_audio_enc_out_frame_t *out);
    esp_audio_err_t (*reset)(void *enc);
    void (*close)(void *enc);
    uint32_t  cfg_size;  /*!< Bytes of the configuration the package passes */
} bt_service_ul_codec_t;

static const bt_service_ul_codec_t s_sbc_enc = {
    .open       = esp_sbc_enc_open,
    .frame_size = esp_sbc_enc_get_frame_size,
    .encode     = esp_sbc_enc_process,
    .reset      = esp_sbc_enc_reset,
    .close      = esp_sbc_enc_close,
    .cfg_size   = sizeof(esp_sbc_enc_config_t),
};

static const bt_service_ul_codec_t s_aac_enc = {
    .open       = esp_aac_enc_open,
    .frame_size = esp_aac_enc_get_frame_size,
    .encode     = esp_aac_enc_process,
    .reset      = esp_aac_enc_reset,
    .close      = esp_aac_enc_close,
    .cfg_size   = sizeof(esp_aac_enc_config_t),
};

static const bt_service_ul_codec_t s_lc3_enc = {
    .open       = esp_lc3_enc_open,
    .frame_size = esp_lc3_enc_get_frame_size,
    .encode     = esp_lc3_enc_process,
    .reset      = esp_lc3_enc_reset,
    .close      = esp_lc3_enc_close,
    .cfg_size   = sizeof(esp_lc3_enc_config_t),
};

/**
 * @brief  Shared source PCM staging buffers owned by the uplink task
 */
typedef struct {
    const bt_service_ul_format_t *format;     /*!< Expected source PCM format */
    uint8_t                      *chunk;      /*!< Audio taken from the ring, in the stream format */
    size_t                        chunk_cap;  /*!< Bytes of chunk */
    uint8_t                      *mix;        /*!< Scratch mono PCM buffer for downmix or channel extraction */
    bt_service_ring_t             ring;       /*!< PCM in the stream format */
} bt_service_ul_pcm_t;

/**
 * @brief  Encode state of one stream slot: encoder, conversion, and ready PCM
 */
typedef struct {
    const bt_service_ul_format_t *format;        /*!< Stream PCM format */
    const bt_service_ul_codec_t  *codec;         /*!< Codec operations table */
    void                         *enc;           /*!< Open codec encoder handle */
    bt_service_audio_stream_t     opened_for;    /*!< Stream the encoder was opened for */
    int                           in_size;       /*!< Encoder input bytes of one frame */
    int                           out_size;      /*!< Encoder output bytes of one frame */
    uint32_t                      enc_rate;      /*!< Sample rate the encoder takes */
    uint8_t                       enc_channels;  /*!< Channels the encoder takes */
    bool                          converts;      /*!< The encoder format differs from the stream format */
    bool                          downmix;       /*!< Stereo input is reduced to mono */
    esp_ae_rate_cvt_handle_t      resampler;     /*!< NULL when the encoder takes the sample rate of the stream */
    uint8_t                      *rs;            /*!< Resampler output of one chunk */
    size_t                        rs_cap;        /*!< Bytes of rs */
    uint8_t                      *ready;         /*!< PCM in the encoder format, waiting for its frame time */
    size_t                        ready_cap;     /*!< Bytes of ready */
    size_t                        ready_len;     /*!< Valid bytes in ready */
    size_t                        chunk_out;     /*!< Most bytes one chunk adds to ready */
    uint32_t                      frames;        /*!< Encoded frames the stream took */
    uint32_t                      errors;        /*!< Frames the encoder or the stream rejected */
    uint32_t                      underruns;     /*!< Call packets that found no frame to send */
} bt_service_ul_feed_t;

/**
 * @brief  Per-stream handoff slot guarded by the uplink lock
 */
typedef struct {
    bt_service_audio_stream_t     pending;         /*!< Stream waiting for the task */
    bool                          has_pending;     /*!< True when pending holds a retained stream */
    bool                          pending_ending;  /*!< STOPPED or RELEASED was seen for pending */
    esp_bt_audio_stream_handle_t  active;          /*!< Stream the task holds */
    bt_service_audio_stream_t     active_info;     /*!< Attributes of the stream the task holds */
    bool                          ending;          /*!< STOPPED or RELEASED was seen for active */
} bt_service_ul_slot_t;

/**
 * @brief  Task-local runtime state for one stream slot
 */
typedef struct {
    bt_service_ul_feed_t                 feed;      /*!< Encoder and conversion state */
    bt_service_audio_stream_t            current;   /*!< Active stream snapshot */
    esp_bt_audio_stream_handle_t         stream;    /*!< Owned stream reference */
    esp_bt_service_audio_stream_error_t  reported;  /*!< Last error reported for this stream */
    int64_t                              probe_us;  /*!< Next retry timestamp when blocked */
    bool                                 feeding;   /*!< True when encoder is open and feeding */
    bool                                 ending;    /*!< STOPPED or RELEASED seen for stream */
    bool                                 woken;     /*!< Control wake seen while blocked */
} bt_service_ul_task_slot_t;

struct bt_service_uplink {
    struct bt_service_audio  *audio;                 /*!< Owning audio module */
    bt_service_uplink_id_t    id;                    /*!< Uplink identifier (voice or media) */
    SemaphoreHandle_t         lock;                  /*!< Guards the fields below */
    SemaphoreHandle_t         wake;                  /*!< Wakes the task for a change that is not a call packet */
    SemaphoreHandle_t         pulse;                 /*!< Counts the call packets to answer */
    SemaphoreHandle_t         done;                  /*!< Given by the task when it has exited */
    SemaphoreHandle_t         join;                  /*!< Serializes one start or stop against another */
    TaskHandle_t              task;                  /*!< Active uplink task handle */
    bool                      running;               /*!< The audio module is started */
    bool                      quitting;              /*!< The task was told to exit; clears itself when it has */
    bool                      consuming;             /*!< The task reads the source; the source has to be aborted then */
    esp_media_provider_t      provider;              /*!< Linked PCM source provider */
    bt_service_ul_slot_t      slot[UL_MAX_STREAMS];  /*!< Concurrent stream slots (0: Left/single, 1: Right) */
    _Atomic bool              source_gone;           /*!< The source aborted or removed its track */
    _Atomic bool              source_changed;        /*!< The source announced or changed a track */
};

static bt_service_uplink_id_t uplink_of(const bt_service_audio_stream_t *stream)
{
    if (stream->direction != ESP_BT_AUDIO_STREAM_DIR_SOURCE) {
        return BT_SERVICE_AUDIO_UPLINK_MAX;
    }
    return ((stream->context & ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL) != 0) ? BT_SERVICE_AUDIO_UPLINK_VOICE
                                                                                 : BT_SERVICE_AUDIO_UPLINK_MEDIA;
}

static bool is_le_profile(esp_bt_audio_stream_profile_t profile)
{
    return profile == ESP_BT_AUDIO_STREAM_PROFILE_LE_UNICAST
           || profile == ESP_BT_AUDIO_STREAM_PROFILE_LE_BROADCAST;
}

static bool are_paired_le_front_mono(const bt_service_audio_stream_t *a, const bt_service_audio_stream_t *b)
{
    uint32_t front = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT | ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
    uint32_t loc_a;
    uint32_t loc_b;

    if (a == NULL || b == NULL) {
        return false;
    }
    if (!is_le_profile(a->profile) || a->profile != b->profile) {
        return false;
    }
    if (a->channels != 1 || b->channels != 1) {
        return false;
    }
    loc_a = a->locations & front;
    loc_b = b->locations & front;
    if (loc_a != ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT && loc_a != ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT) {
        return false;
    }
    if (loc_b != ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT && loc_b != ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT) {
        return false;
    }
    return (loc_a ^ loc_b) == front;
}

static bool are_paired_lr(const bt_service_audio_stream_t *left, const bt_service_audio_stream_t *right)
{
    uint32_t front = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT | ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;

    if (!are_paired_le_front_mono(left, right)) {
        return false;
    }
    return (left->locations & front) == ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT
           && (right->locations & front) == ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
}

static bool are_paired_le_mono(const bt_service_audio_stream_t *a, const bt_service_audio_stream_t *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    return is_le_profile(a->profile) && a->profile == b->profile && a->channels == 1 && b->channels == 1;
}

static uint32_t bytes_per_ms(bt_service_uplink_id_t id)
{
    return s_format[id].sample_rate * s_format[id].channels * 2 / 1000;
}

static bool stopping(bt_service_uplink_t *ul)
{
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    bool quitting = ul->quitting;
    xSemaphoreGive(ul->lock);
    return quitting;
}

static void release_handle(bt_service_uplink_t *ul, esp_bt_audio_stream_handle_t handle)
{
    esp_err_t ret = ul->audio->backend->stream_release(handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stream %u: release stream failed: %s", (unsigned)ul->id, esp_err_to_name(ret));
    }
}

static void report(bt_service_uplink_t *ul, esp_bt_service_audio_stream_error_t error, const char *detail)
{
    esp_bt_service_audio_stream_error_payload_t payload = {
        .stream = (esp_media_stream_id_t)(ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE + ul->id),
        .error = error,
    };
    ESP_LOGE(TAG, "Stream %u: audio to send is dropped: %s", (unsigned)ul->id, detail);
    if (!bt_service_post(ul->audio->service, BT_SERVICE_MODULE_AUDIO, BT_SERVICE_AUDIO_EVENT_STREAM_ERROR,
                         &payload, sizeof(payload))) {
        ESP_LOGW(TAG, "Stream %u: event queue full, stream error dropped", (unsigned)ul->id);
    }
}

static void on_source_event(esp_media_provider_event_t event, const esp_media_track_info_t *info, void *ctx)
{
    bt_service_uplink_t *ul = ctx;

    if (event == ESP_MEDIA_PROVIDER_EVENT_TRACKS_ABORT || event == ESP_MEDIA_PROVIDER_EVENT_TRACK_REMOVED) {
        atomic_store(&ul->source_gone, true);
    } else if (event == ESP_MEDIA_PROVIDER_EVENT_TRACK_ADDED || event == ESP_MEDIA_PROVIDER_EVENT_TRACK_UPDATED) {
        atomic_store(&ul->source_changed, true);
        atomic_store(&ul->source_gone, false);
    }
}

static esp_err_t source_matches(const esp_media_provider_t *provider, bt_service_uplink_id_t id, char *detail)
{
    uint16_t tracks = 0;

    detail[0] = '\0';
    if (esp_media_provider_get_track_num(provider, &tracks) != ESP_OK || tracks == 0) {
        snprintf(detail, DETAIL_MAX, "the source reports no track");
        return ESP_ERR_INVALID_STATE;
    }
    for (uint16_t i = 0; i < tracks; i++) {
        esp_media_track_info_t info = {0};
        if (esp_media_provider_get_track_info(provider, i, &info) != ESP_OK
            || info.type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
            continue;
        }
        const esp_media_audio_info_t *audio = &info.info.audio;
        if (audio->codec != ESP_FOURCC_PCM && audio->codec != ESP_FOURCC_PCM_S16) {
            snprintf(detail, DETAIL_MAX, "the source delivers codec 0x%08" PRIx32 " and not PCM", audio->codec);
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (audio->sample_rate != s_format[id].sample_rate || audio->channel != s_format[id].channels ||
            audio->bits_per_sample != 16) {
            snprintf(detail, DETAIL_MAX, "the source delivers %" PRIu32 " Hz, %u channel%s and %u bits, not %" PRIu32
                                         " Hz, %u channel%s and 16 bits",
                     audio->sample_rate, audio->channel, (audio->channel == 1) ? "" : "s", audio->bits_per_sample,
                     s_format[id].sample_rate, s_format[id].channels, (s_format[id].channels == 1) ? "" : "s");
            return ESP_ERR_INVALID_SIZE;
        }
        return ESP_OK;
    }
    snprintf(detail, DETAIL_MAX, "the source has no audio track");
    return ESP_ERR_NOT_SUPPORTED;
}

static TickType_t ticks_of(uint32_t wait_ms)
{
    TickType_t ticks = pdMS_TO_TICKS(wait_ms);

    return (ticks != 0) ? ticks : 1;
}

/* Waits for the task to be woken for a change; true when it was. */
static bool take_wake(bt_service_uplink_t *ul, uint32_t wait_ms)
{
    return (xSemaphoreTake(ul->wake, ticks_of(wait_ms)) == pdTRUE);
}

/* Returns how many call packets are to be answered, at most CATCHUP_FRAMES; the rest of a burst is not answered. */
static uint32_t take_pulse(bt_service_uplink_t *ul, uint32_t wait_ms)
{
    if (xSemaphoreTake(ul->pulse, ticks_of(wait_ms)) != pdTRUE) {
        return 0;
    }
    uint32_t packets = 1;
    while (xSemaphoreTake(ul->pulse, 0) == pdTRUE) {
        if (packets < CATCHUP_FRAMES) {
            packets++;
        }
    }
    return packets;
}

static void clear_pulse(bt_service_uplink_t *ul)
{
    while (xSemaphoreTake(ul->pulse, 0) == pdTRUE) {
    }
}

/* Takes what the source holds. Only the first read waits; a source with nothing at once makes the task wait. */
static esp_err_t pull(bt_service_uplink_t *ul, const esp_media_provider_t *provider, bt_service_ul_pcm_t *pcm,
                      uint32_t wait_ms)
{
    int64_t start_us = esp_timer_get_time();

    for (int n = 0; n < PULL_MAX_FRAMES; n++) {
        esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
        esp_err_t ret = esp_media_provider_acquire_frame(provider, &frame, wait_ms);
        if (ret == ESP_ERR_TIMEOUT) {
            if (n == 0) {
                int64_t left_us = (int64_t)wait_ms * 1000 - (esp_timer_get_time() - start_us);
                if (left_us > 1000) {
                    take_wake(ul, (uint32_t)(left_us / 1000));
                }
            }
            return ESP_ERR_TIMEOUT;
        }
        if (ret != ESP_OK) {
            return ret;
        }
        uint32_t control = ESP_MEDIA_FRAME_FLAG_TRACK_CHANGED | ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED;
        if (frame.data != NULL && frame.size != 0 && (frame.flags & control) == 0) {
            esp_err_t write_ret = bt_service_ring_write(&pcm->ring, frame.data, frame.size);
            if (write_ret != ESP_OK) {
                ESP_LOGW(TAG, "Stream %u: ring write failed (%zu bytes): %s", (unsigned)ul->id,
                         (size_t)frame.size, esp_err_to_name(write_ret));
                esp_media_provider_release_frame(provider, &frame);
                return ESP_ERR_INVALID_SIZE;
            }
        }
        esp_media_provider_release_frame(provider, &frame);
        wait_ms = 0;
    }
    return ESP_OK;
}

static bool grow(uint8_t **buffer, size_t *cap, size_t need)
{
    if (*cap >= need) {
        return true;
    }
    uint8_t *memory = realloc(*buffer, need);
    if (memory == NULL) {
        return false;
    }
    *buffer = memory;
    *cap = need;
    return true;
}

static void close_encoder(bt_service_ul_feed_t *feed)
{
    if (feed->enc != NULL) {
        feed->codec->close(feed->enc);
        feed->enc = NULL;
    }
    if (feed->resampler != NULL) {
        esp_ae_rate_cvt_close(feed->resampler);
        feed->resampler = NULL;
    }
    feed->ready_len = 0;
}

static esp_err_t open_resampler(bt_service_ul_feed_t *feed)
{
    esp_ae_rate_cvt_cfg_t cfg = {
        .src_rate = feed->format->sample_rate,
        .dest_rate = feed->enc_rate,
        .channel = feed->downmix ? 1 : feed->format->channels,
        .bits_per_sample = 16,
        .complexity = RESAMPLE_COMPLEXITY,
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY,
    };
    esp_ae_err_t rc = esp_ae_rate_cvt_open(&cfg, &feed->resampler);
    if (rc != ESP_AE_ERR_OK || feed->resampler == NULL) {
        ESP_LOGE(TAG, "Open resampler %" PRIu32 " -> %" PRIu32 " failed: %d", feed->format->sample_rate, feed->enc_rate,
                 (int)rc);
        feed->resampler = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static bool same_format(const bt_service_ul_feed_t *feed, const bt_service_audio_stream_t *stream)
{
    return feed->enc != NULL && feed->opened_for.codec_type == stream->codec_type
           && feed->opened_for.codec_cfg_size == stream->codec_cfg_size
           && stream->codec_cfg_size <= sizeof(stream->codec_cfg)
           && feed->opened_for.codec_cfg_size <= sizeof(feed->opened_for.codec_cfg)
           && memcmp(feed->opened_for.codec_cfg, stream->codec_cfg, stream->codec_cfg_size) == 0;
}

/* Opens the encoder of a stream, or keeps the open one when the package negotiated the same settings again. */
static esp_err_t open_encoder(bt_service_ul_feed_t *feed, const bt_service_ul_pcm_t *pcm,
                              const bt_service_audio_stream_t *stream)
{
    esp_sbc_enc_config_t sbc_cfg = {0};
    esp_aac_enc_config_t aac_cfg = {0};
    esp_lc3_enc_config_t lc3_cfg = {0};
    const bt_service_ul_codec_t *codec = NULL;
    void *cfg = NULL;
    uint32_t rate = 0;
    uint8_t channels = 0;

    if (same_format(feed, stream)) {
        if (feed->codec->reset(feed->enc) == ESP_AUDIO_ERR_OK
            && (feed->resampler == NULL || esp_ae_rate_cvt_reset(feed->resampler) == ESP_AE_ERR_OK)) {
            feed->ready_len = 0;
            return ESP_OK;
        }
    }
    close_encoder(feed);
    if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_SBC && stream->codec_cfg_size == sizeof(sbc_cfg)) {
        codec = &s_sbc_enc;
        memcpy(&sbc_cfg, stream->codec_cfg, sizeof(sbc_cfg));
        /* esp_bt_audio leaves this at zero for the hands-free uplink. */
        if (sbc_cfg.bits_per_sample == 0) {
            sbc_cfg.bits_per_sample = 16;
        }
        cfg = &sbc_cfg;
        rate = sbc_cfg.sample_rate;
        channels = (sbc_cfg.ch_mode == ESP_SBC_CH_MODE_MONO) ? 1 : 2;
    } else if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_AAC && stream->codec_cfg_size == sizeof(aac_cfg)) {
        codec = &s_aac_enc;
        memcpy(&aac_cfg, stream->codec_cfg, sizeof(aac_cfg));
        if (aac_cfg.bits_per_sample == 0) {
            aac_cfg.bits_per_sample = 16;
        }
        cfg = &aac_cfg;
        rate = aac_cfg.sample_rate;
        channels = (aac_cfg.channel == ESP_AUDIO_MONO) ? 1 : 2;
    } else if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_LC3 && stream->codec_cfg_size == sizeof(lc3_cfg)) {
        codec = &s_lc3_enc;
        memcpy(&lc3_cfg, stream->codec_cfg, sizeof(lc3_cfg));
        if (lc3_cfg.bits_per_sample == 0) {
            lc3_cfg.bits_per_sample = 16;
        }
        if (lc3_cfg.channel == 0) {
            lc3_cfg.channel = (stream->channels == 2) ? 2 : 1;
        }
        cfg = &lc3_cfg;
        rate = lc3_cfg.sample_rate;
        channels = lc3_cfg.channel;
    }
    if (codec == NULL) {
        ESP_LOGW(TAG, "Codec %d with %" PRIu32 " configuration bytes is not encoded", (int)stream->codec_type,
                 stream->codec_cfg_size);
        return ESP_ERR_NOT_SUPPORTED;
    }

    void *enc = NULL;
    int in_size = 0;
    int out_size = 0;
    esp_audio_err_t ret = codec->open(cfg, codec->cfg_size, &enc);
    if (ret == ESP_AUDIO_ERR_OK) {
        ret = codec->frame_size(enc, &in_size, &out_size);
    }
    if (ret != ESP_AUDIO_ERR_OK || enc == NULL || in_size <= 0 || out_size <= 0 || in_size % (channels * 2) != 0) {
        ESP_LOGE(TAG, "Open encoder %d failed: %d", (int)stream->codec_type, (int)ret);
        if (enc != NULL) {
            codec->close(enc);
        }
        return ESP_FAIL;
    }
    feed->codec = codec;
    feed->enc = enc;
    feed->in_size = in_size;
    feed->out_size = out_size;
    feed->enc_rate = rate;
    feed->enc_channels = channels;
    feed->downmix = (feed->format->channels == 2) && (channels == 1);
    feed->converts = feed->downmix || (rate != feed->format->sample_rate);
    /* Audio that is not converted leaves the ring in whole samples, so a frame never starts between two of them. */
    feed->chunk_out = feed->converts ? pcm->chunk_cap : (size_t)feed->format->channels * 2;
    if (feed->downmix) {
        feed->chunk_out /= 2;
    }
    if (rate != feed->format->sample_rate) {
        uint32_t in_sample_bytes = feed->downmix ? 2 : feed->format->channels * 2;
        uint32_t need = 0;
        if (open_resampler(feed) != ESP_OK
            || esp_ae_rate_cvt_get_max_out_sample_num(feed->resampler, (uint32_t)feed->chunk_out / in_sample_bytes,
                                                      &need) != ESP_AE_ERR_OK
            || need == 0 || !grow(&feed->rs, &feed->rs_cap, (size_t)need * channels * 2)) {
            ESP_LOGE(TAG, "Open resampler %" PRIu32 " -> %" PRIu32 " failed: no memory or no output size",
                     feed->format->sample_rate, rate);
            close_encoder(feed);
            return ESP_FAIL;
        }
        feed->chunk_out = (size_t)need * channels * 2;
    }
    if (!grow(&feed->ready, &feed->ready_cap, (size_t)in_size + feed->chunk_out)) {
        ESP_LOGE(TAG, "Open encoder %d failed: no memory for a frame", (int)stream->codec_type);
        close_encoder(feed);
        return ESP_FAIL;
    }
    feed->opened_for = *stream;
    return ESP_OK;
}

static void downmix_pcm(const uint8_t *stereo, size_t bytes, uint8_t *out)
{
    const int16_t *in = (const int16_t *)stereo;
    int16_t *mono = (int16_t *)out;

    for (size_t i = 0; i < bytes / 4; i++) {
        mono[i] = (int16_t)(((int32_t)in[2 * i] + in[2 * i + 1]) / 2);
    }
}

static void extract_channel_pcm(const uint8_t *stereo, size_t bytes, size_t channel, uint8_t *out)
{
    const int16_t *in = (const int16_t *)stereo;
    int16_t *mono = (int16_t *)out;

    for (size_t i = 0; i < bytes / 4; i++) {
        mono[i] = in[2 * i + channel];
    }
}

static void feed_append_chunk(bt_service_ul_feed_t *feed, bt_service_ul_pcm_t *pcm, size_t len, size_t channel,
                              bool dual_split)
{
    const uint8_t *src = pcm->chunk;
    size_t bytes = len;
    uint32_t sample_bytes = feed->format->channels * 2;

    if (feed->downmix) {
        if (dual_split) {
            extract_channel_pcm(pcm->chunk, len, channel, pcm->mix);
        } else {
            downmix_pcm(pcm->chunk, len, pcm->mix);
        }
        src = pcm->mix;
        bytes = len / 2;
        sample_bytes = 2;
    }
    if (feed->resampler != NULL) {
        uint32_t out_num = (uint32_t)(feed->rs_cap / (feed->enc_channels * 2));
        if (esp_ae_rate_cvt_process(feed->resampler, (esp_ae_sample_t)src, (uint32_t)(bytes / sample_bytes),
                                    (esp_ae_sample_t)feed->rs, &out_num) != ESP_AE_ERR_OK) {
            feed->errors++;
            return;
        }
        src = feed->rs;
        bytes = (size_t)out_num * feed->enc_channels * 2;
    }
    if (feed->ready_len + bytes <= feed->ready_cap) {
        memcpy(&feed->ready[feed->ready_len], src, bytes);
        feed->ready_len += bytes;
    } else {
        feed->errors++;
    }
}

/* Moves audio from the shared ring to all feeding slots in lockstep. */
static size_t convert_slots(bt_service_ul_task_slot_t slots[UL_MAX_STREAMS], bt_service_ul_pcm_t *pcm)
{
    size_t feeding_count = 0;

    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        if (slots[s].feeding) {
            feeding_count++;
        }
    }
    if (feeding_count == 0) {
        return 0;
    }
    bool dual_split = pcm->format->channels == 2 && feeding_count == UL_MAX_STREAMS
                      && are_paired_lr(&slots[0].current, &slots[1].current);
    size_t total_moved = 0;

    while (pcm->ring.len != 0) {
        size_t max_len = pcm->chunk_cap;
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (!slots[s].feeding) {
                continue;
            }
            bt_service_ul_feed_t *feed = &slots[s].feed;
            if (feed->ready_cap - feed->ready_len < feed->chunk_out) {
                return total_moved;
            }
            if (!feed->converts) {
                size_t room = feed->ready_cap - feed->ready_len;
                size_t cap = room - room % feed->chunk_out;
                if (cap < max_len) {
                    max_len = cap;
                }
            }
        }
        /* A converting slot takes any length; non-converting slots bound read_req to their ready room. */
        size_t read_req = max_len;
        if (read_req == 0) {
            break;
        }
        size_t len = bt_service_ring_read(&pcm->ring, pcm->chunk, read_req);
        if (len == 0) {
            break;
        }
        total_moved += len;
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (slots[s].feeding) {
                feed_append_chunk(&slots[s].feed, pcm, len, s, dual_split);
            }
        }
    }
    return total_moved;
}

static bool slots_need_frame(bt_service_ul_task_slot_t slots[UL_MAX_STREAMS])
{
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        if (slots[s].feeding && slots[s].feed.ready_len < (size_t)slots[s].feed.in_size) {
            return true;
        }
    }
    return false;
}

static void convert_for_frame(bt_service_ul_task_slot_t slots[UL_MAX_STREAMS], bt_service_ul_pcm_t *pcm)
{
    size_t before;

    do {
        before = pcm->ring.len;
        convert_slots(slots, pcm);
    } while (pcm->ring.len != before && slots_need_frame(slots));
}

/* Encodes the frame at the front of `ready` and hands it to the stream. */
static bt_service_ul_step_t feed_frame(bt_service_uplink_t *ul, bt_service_ul_feed_t *feed,
                                       esp_bt_audio_stream_handle_t stream)
{
    const bt_service_audio_backend_t *backend = ul->audio->backend;
    esp_bt_audio_stream_packet_t packet = {0};
    esp_err_t ret = backend->stream_acquire_write(stream, &packet, (uint32_t)feed->out_size);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stream %u: take a packet for the audio to send failed: %s", (unsigned)ul->id,
                 esp_err_to_name(ret));
        feed->errors++;
        return BT_SERVICE_UL_STREAM_LOST;
    }
    esp_audio_enc_in_frame_t in = {.buffer = feed->ready, .len = (uint32_t)feed->in_size};
    esp_audio_enc_out_frame_t out = {.buffer = packet.data, .len = packet.size};
    esp_audio_err_t encoded = feed->codec->encode(feed->enc, &in, &out);
    if (encoded != ESP_AUDIO_ERR_OK) {
        /* The package sets a packet without data free. */
        packet.size = 0;
        backend->stream_release_write(stream, &packet, WRITE_WAIT_MS);
        ESP_LOGW(TAG, "Stream %u: encode frame failed: %d", (unsigned)ul->id, (int)encoded);
        feed->errors++;
        return BT_SERVICE_UL_ENCODE_FAILED;
    }
    packet.size = out.encoded_bytes;
    ret = backend->stream_release_write(stream, &packet, WRITE_WAIT_MS);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stream %u: send frame failed: %s", (unsigned)ul->id, esp_err_to_name(ret));
        feed->errors++;
        return BT_SERVICE_UL_STREAM_LOST;
    }
    feed->ready_len -= (size_t)feed->in_size;
    memmove(feed->ready, &feed->ready[feed->in_size], feed->ready_len);
    feed->frames++;
    return BT_SERVICE_UL_FEEDING;
}

static bool any_slot_ready(bt_service_ul_task_slot_t slots[UL_MAX_STREAMS])
{
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        if (slots[s].feeding && slots[s].feed.ready_len >= (size_t)slots[s].feed.in_size) {
            return true;
        }
    }
    return false;
}

static void handle_slot_failure(bt_service_uplink_t *ul, bt_service_ul_task_slot_t *slot, bt_service_ul_step_t step)
{
    if (step == BT_SERVICE_UL_STREAM_LOST) {
        if (slot->reported != ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND) {
            report(ul, ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND, "esp_bt_audio takes no audio for the stream");
            slot->reported = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND;
        }
        close_encoder(&slot->feed);
        slot->feeding = false;
    } else if (step == BT_SERVICE_UL_ENCODE_FAILED) {
        if (slot->reported != ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE) {
            report(ul, ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE, "the encoder of the stream failed on its audio");
            slot->reported = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE;
        }
        /* An encoder that fails on valid audio keeps failing: the stream waits for its end. */
        close_encoder(&slot->feed);
        slot->feeding = false;
        slot->probe_us = NEVER_US;
    }
}

/* Answers the call packets that arrived with one frame each: the link carries one packet per interval. */
static bool voice_step(bt_service_uplink_t *ul, bt_service_ul_pcm_t *pcm, const esp_media_provider_t *provider,
                       bt_service_ul_task_slot_t slots[UL_MAX_STREAMS])
{
    uint32_t packets = take_pulse(ul, WAKE_WAIT_MS);
    esp_err_t ret = pull(ul, provider, pcm, 0);

    if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
        return false;
    }
    for (uint32_t n = 0; n < packets; n++) {
        convert_for_frame(slots, pcm);
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (!slots[s].feeding) {
                continue;
            }
            if (slots[s].feed.ready_len < (size_t)slots[s].feed.in_size) {
                slots[s].feed.underruns += packets - n;
                continue;
            }
            bt_service_ul_step_t step = feed_frame(ul, &slots[s].feed, slots[s].stream);
            if (step == BT_SERVICE_UL_FEEDING) {
                slots[s].reported = UL_ERROR_NONE;
            } else {
                handle_slot_failure(ul, &slots[s], step);
            }
        }
    }
    return true;
}

/* Hands every complete frame to the package, which keeps media and LE streams at the pace of the link. */
static bool media_step(bt_service_uplink_t *ul, bt_service_ul_pcm_t *pcm, const esp_media_provider_t *provider,
                       bt_service_ul_task_slot_t slots[UL_MAX_STREAMS])
{
    esp_err_t ret = pull(ul, provider, pcm, READ_WAIT_MS);
    if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
        return false;
    }
    for (bool more = true; more;) {
        while (any_slot_ready(slots)) {
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (!slots[s].feeding || slots[s].feed.ready_len < (size_t)slots[s].feed.in_size) {
                    continue;
                }
                bt_service_ul_step_t step = feed_frame(ul, &slots[s].feed, slots[s].stream);
                if (step == BT_SERVICE_UL_FEEDING) {
                    slots[s].reported = UL_ERROR_NONE;
                } else {
                    handle_slot_failure(ul, &slots[s], step);
                }
            }
        }
        size_t before = pcm->ring.len;
        convert_slots(slots, pcm);
        more = (pcm->ring.len != before);
    }
    return true;
}

/* Keeps the source flowing while no stream is fed: a capture source blocks its pipeline when nobody reads. */
static void drain(bt_service_uplink_t *ul, bt_service_ul_pcm_t *pcm, const esp_media_provider_t *provider, bool *gone)
{
    esp_err_t ret = pull(ul, provider, pcm, READ_WAIT_MS);

    if (ret == ESP_ERR_TIMEOUT || ret == ESP_OK) {
        *gone = false;
        return;
    }
    if (!*gone && !stopping(ul)) {
        ESP_LOGI(TAG, "Stream %u: the source delivers nothing; it is read again once it does", (unsigned)ul->id);
        *gone = true;
    }
    take_wake(ul, BLOCKED_WAIT_MS);
}

/* Gives up the owned stream reference; the encoder stays open for a stream with the same settings. */
static void end_stream(bt_service_uplink_t *ul, size_t slot_idx, bt_service_ul_task_slot_t *slot,
                       bt_service_ul_pcm_t *pcm, bool clear_active)
{
    esp_bt_audio_stream_handle_t handle = slot->stream;

    slot->stream = NULL;
    slot->feeding = false;
    release_handle(ul, handle);
    if (slot->feed.enc != NULL) {
        ESP_LOGI(TAG, "Stream %u[%zu]: audio to send ended, %" PRIu32 " frames sent, %" PRIu32 " frames not encoded or "
                      "refused, %" PRIu32 " bytes dropped on overflow, %" PRIu32 " call packets without audio",
                 (unsigned)ul->id, slot_idx, slot->feed.frames, slot->feed.errors, pcm->ring.overflows,
                 slot->feed.underruns);
    }
    close_encoder(&slot->feed);
    slot->feed.frames = 0;
    slot->feed.errors = 0;
    slot->feed.underruns = 0;
    if (clear_active) {
        xSemaphoreTake(ul->lock, portMAX_DELAY);
        if (ul->slot[slot_idx].active == handle) {
            ul->slot[slot_idx].active = NULL;
            ul->slot[slot_idx].ending = false;
            memset(&ul->slot[slot_idx].active_info, 0, sizeof(ul->slot[slot_idx].active_info));
        }
        xSemaphoreGive(ul->lock);
    }
}

/* Checks the source and opens the encoder of the held stream; a cause that stands in the way is reported when
   it is new. */
static bool start_feeding(bt_service_uplink_t *ul, bt_service_ul_task_slot_t *slot, bt_service_ul_pcm_t *pcm,
                          const esp_media_provider_t *provider, esp_bt_service_audio_stream_error_t last,
                          esp_bt_service_audio_stream_error_t *cause, bool keep_preroll)
{
    char detail[DETAIL_MAX];
    esp_err_t ret;

    if (provider->ops == NULL) {
        *cause = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE;
        snprintf(detail, sizeof(detail), "no PCM source is linked to the stream");
    } else if ((ret = source_matches(provider, ul->id, detail)) != ESP_OK) {
        *cause = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_FORMAT;
    } else if ((ret = pull(ul, provider, pcm, 0)) != ESP_OK && ret != ESP_ERR_TIMEOUT) {
        *cause = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE;
        snprintf(detail, sizeof(detail), "the source was stopped or aborted; restart or re-enable it before it can be read");
    } else if (open_encoder(&slot->feed, pcm, &slot->current) != ESP_OK) {
        *cause = ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE;
        snprintf(detail, sizeof(detail), "the codec of the stream is not supported or its encoder failed");
    } else {
        if (keep_preroll) {
            /* Older audio would only add to the delay of what is captured from now on. */
            size_t keep = (size_t)slot->feed.format->preroll_ms * bytes_per_ms(ul->id);
            if (pcm->ring.len > keep) {
                bt_service_ring_drop(&pcm->ring, pcm->ring.len - keep);
            }
            /* Packets that arrived by now belong to audio that was not captured for this stream. */
            clear_pulse(ul);
        }
        slot->feed.ready_len = 0;
        /* The source delivers again: a loss that was reported before belongs to the past. */
        atomic_store(&ul->source_gone, false);
        return true;
    }
    if (*cause != last) {
        report(ul, *cause, detail);
    }
    return false;
}

static void uplink_task(void *arg)
{
    bt_service_uplink_t *ul = arg;
    bt_service_uplink_id_t id = ul->id;
    uint32_t rate = bytes_per_ms(id);
    bt_service_ul_pcm_t pcm = {.format = &s_format[id]};
    esp_media_provider_t provider = {0};
    bt_service_ul_task_slot_t slots[UL_MAX_STREAMS] = {
        {.feed = {.format = &s_format[id]}, .reported = UL_ERROR_NONE},
        {.feed = {.format = &s_format[id]}, .reported = UL_ERROR_NONE},
    };
    bool gone = false;

    pcm.chunk = malloc((size_t)CHUNK_MS * rate);
    pcm.mix = malloc((size_t)CHUNK_MS * rate);
    if (pcm.chunk == NULL || pcm.mix == NULL
        || bt_service_ring_alloc(&pcm.ring, (size_t)s_format[id].buffer_ms * rate, s_format[id].channels * 2, rate,
                                 (size_t)rate * RING_DROP_MIN_MS) != ESP_OK) {
        ESP_LOGE(TAG, "Stream %u: no memory for the uplink", (unsigned)id);
        goto exit;
    }
    pcm.chunk_cap = (size_t)CHUNK_MS * rate;

    xSemaphoreTake(ul->lock, portMAX_DELAY);
    provider = ul->provider;
    ul->consuming = true;
    xSemaphoreGive(ul->lock);

    while (true) {
        bt_service_audio_stream_t next[UL_MAX_STREAMS] = {0};
        bool has_next[UL_MAX_STREAMS] = {false, false};

        xSemaphoreTake(ul->lock, portMAX_DELAY);
        if (ul->quitting) {
            xSemaphoreGive(ul->lock);
            break;
        }
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (ul->slot[s].has_pending) {
                next[s] = ul->slot[s].pending;
                has_next[s] = true;
                slots[s].ending = ul->slot[s].pending_ending;
                ul->slot[s].has_pending = false;
                ul->slot[s].pending_ending = false;
                ul->slot[s].active = next[s].handle;
                ul->slot[s].active_info = next[s];
                /* Drop any stale ending flag from the stream being replaced. */
                ul->slot[s].ending = false;
            } else if (ul->slot[s].ending) {
                slots[s].ending = true;
                ul->slot[s].ending = false;
            }
        }
        xSemaphoreGive(ul->lock);

        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (has_next[s]) {
                if (slots[s].stream != NULL) {
                    /* Keep active/ending because next[s].handle was already installed above and may equal stream. */
                    end_stream(ul, s, &slots[s], &pcm, false);
                }
                slots[s].current = next[s];
                slots[s].stream = next[s].handle;
                slots[s].feeding = false;
                slots[s].reported = UL_ERROR_NONE;
                slots[s].probe_us = 0;
                slots[s].woken = false;
                atomic_store(&ul->source_gone, false);
                atomic_store(&ul->source_changed, false);
            }
            if (slots[s].stream != NULL && slots[s].ending) {
                slots[s].ending = false;
                slots[s].woken = false;
                end_stream(ul, s, &slots[s], &pcm, true);
            }
        }

        if (slots[0].stream == NULL && slots[1].stream == NULL) {
            drain(ul, &pcm, &provider, &gone);
            continue;
        }

        if (atomic_exchange(&ul->source_gone, false)) {
            bool any_was_feeding = false;
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (slots[s].feeding) {
                    any_was_feeding = true;
                    close_encoder(&slots[s].feed);
                    slots[s].feeding = false;
                    slots[s].probe_us = 0;
                }
            }
            if (any_was_feeding) {
                ESP_LOGW(TAG, "Stream %u: the source stopped; audio to send is dropped until it delivers again",
                         (unsigned)id);
            }
        }

        bool any_feeding = (slots[0].feeding || slots[1].feeding);
        bool need_probe = (slots[0].stream != NULL && !slots[0].feeding)
                          || (slots[1].stream != NULL && !slots[1].feeding);
        if (need_probe) {
            bool source_changed = atomic_exchange(&ul->source_changed, false);
            bool any_woken = slots[0].woken || slots[1].woken;
            if (!source_changed && !any_woken && take_wake(ul, 0)) {
                /* A wake asks to look at the stream first: it may have ended or been replaced. */
                for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                    if (slots[s].stream != NULL && !slots[s].feeding) {
                        slots[s].woken = true;
                    }
                }
                continue;
            }
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (slots[s].stream == NULL || slots[s].feeding) {
                    continue;
                }
                bool changed = slots[s].woken || source_changed;
                slots[s].woken = false;
                int64_t now = esp_timer_get_time();
                if (!changed && now < slots[s].probe_us) {
                    continue;
                }
                slots[s].probe_us = esp_timer_get_time() + (int64_t)BLOCKED_WAIT_MS * 1000;
                esp_bt_service_audio_stream_error_t cause = UL_ERROR_NONE;
                bool keep_preroll = !any_feeding;
                if (start_feeding(ul, &slots[s], &pcm, &provider, slots[s].reported, &cause, keep_preroll)) {
                    slots[s].feeding = true;
                    if (slots[s].reported != ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND) {
                        slots[s].reported = UL_ERROR_NONE;
                    }
                    any_feeding = true;
                    gone = false;
                } else {
                    slots[s].reported = cause;
                    if (cause == ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE) {
                        /* A codec that is not supported now is not supported later either. */
                        slots[s].probe_us = NEVER_US;
                    }
                }
            }
        }

        if (!slots[0].feeding && !slots[1].feeding) {
            int64_t now = esp_timer_get_time();
            int64_t earliest = NEVER_US;
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (slots[s].stream != NULL && slots[s].probe_us < earliest) {
                    earliest = slots[s].probe_us;
                }
            }
            uint32_t wait_ms = BLOCKED_WAIT_MS;
            if (earliest > now && earliest < NEVER_US) {
                uint32_t left_ms = (uint32_t)((earliest - now) / 1000);
                if (left_ms < wait_ms) {
                    wait_ms = left_ms;
                }
            }
            if (wait_ms < portTICK_PERIOD_MS) {
                wait_ms = portTICK_PERIOD_MS;
            }
            bool w = take_wake(ul, wait_ms);
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (slots[s].stream != NULL && !slots[s].feeding) {
                    slots[s].woken = w;
                }
            }
            continue;
        }

        bool use_pulse = false;
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (slots[s].feeding && slots[s].current.profile == ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_HFP) {
                use_pulse = true;
                break;
            }
        }
        bool ok = use_pulse ? voice_step(ul, &pcm, &provider, slots) : media_step(ul, &pcm, &provider, slots);
        if (!ok) {
            /* The source of the service is aborted on purpose when the service stops. */
            if (!stopping(ul)) {
                ESP_LOGW(TAG, "Stream %u: the source stopped; audio to send is dropped until it delivers again",
                         (unsigned)id);
            }
            for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
                if (slots[s].feeding) {
                    close_encoder(&slots[s].feed);
                    slots[s].feeding = false;
                    slots[s].probe_us = 0;
                }
            }
        }
    }

exit:
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    esp_bt_audio_stream_handle_t spares[UL_MAX_STREAMS] = {0};
    bool end_now[UL_MAX_STREAMS] = {false, false};
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        if (ul->slot[s].has_pending && !ul->running) {
            spares[s] = ul->slot[s].pending.handle;
            ul->slot[s].has_pending = false;
            ul->slot[s].pending_ending = false;
        }
        end_now[s] = (slots[s].stream != NULL) && (!ul->running || ul->slot[s].has_pending || ul->slot[s].ending);
    }
    xSemaphoreGive(ul->lock);

    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        if (spares[s] != NULL) {
            release_handle(ul, spares[s]);
        }
        if (end_now[s]) {
            end_stream(ul, s, &slots[s], &pcm, true);
        }
        if (slots[s].stream != NULL) {
            xSemaphoreTake(ul->lock, portMAX_DELAY);
            if (ul->running && !ul->slot[s].has_pending && !ul->slot[s].ending) {
                ul->slot[s].pending = slots[s].current;
                ul->slot[s].has_pending = true;
                ul->slot[s].pending_ending = false;
                ul->slot[s].active = NULL;
                slots[s].stream = NULL;
            }
            xSemaphoreGive(ul->lock);
            if (slots[s].stream != NULL) {
                end_stream(ul, s, &slots[s], &pcm, true);
            }
        }
    }

    xSemaphoreTake(ul->lock, portMAX_DELAY);
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        ul->slot[s].ending = false;
        ul->slot[s].active = NULL;
        memset(&ul->slot[s].active_info, 0, sizeof(ul->slot[s].active_info));
    }
    ul->consuming = false;
    ul->quitting = false;
    ul->task = NULL;
    xSemaphoreGive(ul->done);  /* The token and ul->task become visible together */
    xSemaphoreGive(ul->lock);
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        close_encoder(&slots[s].feed);
        free(slots[s].feed.rs);
        free(slots[s].feed.ready);
    }
    free(pcm.chunk);
    free(pcm.mix);
    bt_service_ring_free(&pcm.ring);
}

static esp_err_t start_task(bt_service_uplink_t *ul)
{
    esp_err_t ret = ESP_OK;

    xSemaphoreTake(ul->join, portMAX_DELAY);
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    if (ul->task == NULL && ul->running) {
        xSemaphoreTake(ul->done, 0);
        ret = bt_service_task_start(ul->audio->service, s_task_name[ul->id], uplink_task, ul, DEFAULT_STACK_SIZE,
                                    DEFAULT_PRIORITY, true, &ul->task);
    }
    xSemaphoreGive(ul->wake);
    xSemaphoreGive(ul->lock);
    xSemaphoreGive(ul->join);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stream %u: start the uplink task failed: %s", (unsigned)ul->id, esp_err_to_name(ret));
    }
    return ret;
}

/* Lets the task exit. A source the task reads is aborted first: that returns a blocked read and tells the source
   to stop filling its queues. */
static esp_err_t stop_task(bt_service_uplink_t *ul, const esp_media_provider_t *abort)
{
    bool running = false;
    bool consuming = false;

    xSemaphoreTake(ul->join, portMAX_DELAY);
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    running = (ul->task != NULL);
    consuming = running && ul->consuming;
    ul->quitting = ul->quitting || running;
    xSemaphoreGive(ul->wake);
    xSemaphoreGive(ul->lock);

    if (consuming) {
        esp_media_provider_abort(abort);
    }
    if (!running) {
        xSemaphoreGive(ul->join);
        return ESP_OK;
    }
    if (xSemaphoreTake(ul->done, pdMS_TO_TICKS(TASK_JOIN_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Stream %u: the uplink task did not stop", (unsigned)ul->id);
        xSemaphoreGive(ul->join);
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    ul->consuming = false;
    xSemaphoreGive(ul->lock);
    xSemaphoreGive(ul->join);
    return ESP_OK;
}

esp_err_t bt_service_uplink_init(struct bt_service_audio *audio)
{
    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        bt_service_uplink_t *ul = calloc(1, sizeof(*ul));
        if (ul == NULL) {
            break;
        }
        ul->audio = audio;
        ul->id = id;
        ul->lock = xSemaphoreCreateMutex();
        ul->wake = xSemaphoreCreateBinary();
        ul->pulse = xSemaphoreCreateCounting(WAKE_MAX, 0);
        ul->done = xSemaphoreCreateBinary();
        ul->join = xSemaphoreCreateMutex();
        if (ul->lock == NULL || ul->wake == NULL || ul->pulse == NULL || ul->done == NULL || ul->join == NULL) {
            if (ul->lock != NULL) {
                vSemaphoreDelete(ul->lock);
            }
            if (ul->wake != NULL) {
                vSemaphoreDelete(ul->wake);
            }
            if (ul->pulse != NULL) {
                vSemaphoreDelete(ul->pulse);
            }
            if (ul->done != NULL) {
                vSemaphoreDelete(ul->done);
            }
            if (ul->join != NULL) {
                vSemaphoreDelete(ul->join);
            }
            free(ul);
            break;
        }
        audio->uplink[id] = ul;
    }
    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        if (audio->uplink[id] == NULL) {
            ESP_LOGE(TAG, "Init failed: no memory for uplink %u", (unsigned)id);
            bt_service_uplink_deinit(audio);
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void bt_service_uplink_deinit(struct bt_service_audio *audio)
{
    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        bt_service_uplink_t *ul = audio->uplink[id];
        if (ul == NULL) {
            continue;
        }
        audio->uplink[id] = NULL;
        vSemaphoreDelete(ul->lock);
        vSemaphoreDelete(ul->wake);
        vSemaphoreDelete(ul->pulse);
        vSemaphoreDelete(ul->done);
        vSemaphoreDelete(ul->join);
        free(ul);
    }
}

void bt_service_uplink_start(struct bt_service_audio *audio)
{
    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        bt_service_uplink_t *ul = audio->uplink[id];
        xSemaphoreTake(ul->lock, portMAX_DELAY);
        ul->running = true;
        ul->quitting = false;
        bool linked = (ul->provider.ops != NULL);
        xSemaphoreGive(ul->lock);
        if (linked) {
            start_task(ul);
        }
    }
}

esp_err_t bt_service_uplink_stop(struct bt_service_audio *audio)
{
    esp_err_t result = ESP_OK;

    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        bt_service_uplink_t *ul = audio->uplink[id];
        if (ul == NULL) {
            continue;
        }
        esp_media_provider_t provider = {0};
        xSemaphoreTake(ul->lock, portMAX_DELAY);
        ul->running = false;
        provider = ul->provider;
        xSemaphoreGive(ul->lock);
        esp_err_t ret = stop_task(ul, (provider.ops != NULL) ? &provider : NULL);
        if (ret != ESP_OK) {
            result = ret;
            continue;
        }
        esp_bt_audio_stream_handle_t release_handles[UL_MAX_STREAMS] = {0};
        xSemaphoreTake(ul->lock, portMAX_DELAY);
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (ul->slot[s].has_pending) {
                release_handles[s] = ul->slot[s].pending.handle;
                ul->slot[s].has_pending = false;
            }
            ul->slot[s].pending_ending = false;
            ul->slot[s].ending = false;
        }
        xSemaphoreGive(ul->lock);
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (release_handles[s] != NULL) {
                release_handle(ul, release_handles[s]);
            }
        }
    }
    return result;
}

static bool ul_slot_busy(const bt_service_ul_slot_t *slot)
{
    return slot->has_pending || slot->active != NULL;
}

static const bt_service_audio_stream_t *ul_slot_current(const bt_service_ul_slot_t *slot)
{
    if (slot->has_pending) {
        return &slot->pending;
    }
    if (slot->active != NULL) {
        return &slot->active_info;
    }
    return NULL;
}

static bool is_strict_front_right(const bt_service_audio_stream_t *stream)
{
    uint32_t front = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT | ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;

    return (stream->locations & front) == ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
}

static bool ul_media_right_slot(const bt_service_uplink_t *ul, const bt_service_audio_stream_t *stream)
{
    return ul->id == BT_SERVICE_AUDIO_UPLINK_MEDIA && is_le_profile(stream->profile) && stream->channels == 1
           && is_strict_front_right(stream);
}

static bool uplink_slots_paired(const bt_service_uplink_t *ul, size_t slot_idx, const bt_service_audio_stream_t *stream,
                                const bt_service_audio_stream_t *other)
{
    if (stream == NULL || other == NULL || stream->handle == other->handle) {
        return false;
    }
    if (ul->id == BT_SERVICE_AUDIO_UPLINK_MEDIA) {
        return (slot_idx == 0) ? are_paired_lr(stream, other) : are_paired_lr(other, stream);
    }
    if (ul->id == BT_SERVICE_AUDIO_UPLINK_VOICE) {
        return are_paired_le_mono(stream, other);
    }
    return false;
}

static size_t pick_uplink_slot(const bt_service_uplink_t *ul, const bt_service_audio_stream_t *stream)
{
    for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
        bool same = (ul->slot[s].has_pending && ul->slot[s].pending.handle == stream->handle)
                    || ul->slot[s].active == stream->handle;
        if (!same) {
            continue;
        }
        if (s == 0 || ul->id != BT_SERVICE_AUDIO_UPLINK_MEDIA || ul_media_right_slot(ul, stream)) {
            return s;
        }
        return 0;
    }
    if (ul->id == BT_SERVICE_AUDIO_UPLINK_MEDIA) {
        return ul_media_right_slot(ul, stream) ? 1 : 0;
    }
    if (is_le_profile(stream->profile) && stream->channels == 1) {
        size_t pref = is_strict_front_right(stream) ? 1 : 0;
        if (!ul_slot_busy(&ul->slot[pref])) {
            return pref;
        }
        size_t other = pref ^ 1;
        const bt_service_audio_stream_t *pref_stream = ul_slot_current(&ul->slot[pref]);
        if (!ul_slot_busy(&ul->slot[other]) && are_paired_le_mono(stream, pref_stream)) {
            return other;
        }
        if (pref_stream != NULL && pref_stream->profile == ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_HFP) {
            return 0;
        }
        return pref;
    }
    return 0;
}

void bt_service_uplink_stream_started(struct bt_service_audio *audio, const bt_service_audio_stream_t *stream)
{
    if (!stream->retained) {
        return;
    }
    bt_service_uplink_id_t id = uplink_of(stream);
    if (id == BT_SERVICE_AUDIO_UPLINK_MAX) {
        audio->backend->stream_release(stream->handle);
        return;
    }
    bt_service_uplink_t *ul = audio->uplink[id];
    esp_bt_audio_stream_handle_t release[UL_MAX_STREAMS] = {0};

    xSemaphoreTake(ul->lock, portMAX_DELAY);
    bool linked = (ul->provider.ops != NULL);
    if (!ul->running) {
        release[0] = stream->handle;
    } else {
        size_t s = pick_uplink_slot(ul, stream);
        if (ul->slot[s].has_pending) {
            release[0] = ul->slot[s].pending.handle;
        }
        ul->slot[s].pending = *stream;
        ul->slot[s].has_pending = true;
        ul->slot[s].pending_ending = false;
        size_t other = s ^ 1;
        const bt_service_audio_stream_t *other_stream = ul_slot_current(&ul->slot[other]);
        if (!uplink_slots_paired(ul, s, stream, other_stream)) {
            if (ul->slot[other].has_pending) {
                release[1] = ul->slot[other].pending.handle;
                ul->slot[other].has_pending = false;
                ul->slot[other].pending_ending = false;
            }
            if (ul->slot[other].active != NULL) {
                ul->slot[other].ending = true;
            }
        }
        xSemaphoreGive(ul->wake);
    }
    xSemaphoreGive(ul->lock);
    for (size_t i = 0; i < UL_MAX_STREAMS; i++) {
        if (release[i] != NULL) {
            audio->backend->stream_release(release[i]);
        }
    }
    if (release[0] == NULL && !linked) {
        report(ul, ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE, "no PCM source is linked to the stream");
    }
}

void bt_service_uplink_stream_ended(struct bt_service_audio *audio, esp_bt_audio_stream_handle_t handle)
{
    for (bt_service_uplink_id_t id = 0; id < BT_SERVICE_AUDIO_UPLINK_MAX; id++) {
        bt_service_uplink_t *ul = audio->uplink[id];
        esp_bt_audio_stream_handle_t release[UL_MAX_STREAMS] = {0};
        bool followed = false;

        xSemaphoreTake(ul->lock, portMAX_DELAY);
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (ul->slot[s].has_pending && ul->slot[s].pending.handle == handle) {
                if (ul->task == NULL) {
                    release[s] = ul->slot[s].pending.handle;
                    ul->slot[s].has_pending = false;
                    ul->slot[s].pending_ending = false;
                } else {
                    ul->slot[s].pending_ending = true;
                    followed = true;
                }
            } else if (ul->slot[s].active == handle) {
                ul->slot[s].ending = true;
                followed = true;
            }
        }
        xSemaphoreGive(ul->lock);
        for (size_t s = 0; s < UL_MAX_STREAMS; s++) {
            if (release[s] != NULL) {
                release_handle(ul, release[s]);
            }
        }
        if (followed) {
            xSemaphoreGive(ul->wake);
        }
    }
}

void bt_service_uplink_pulse(struct bt_service_audio *audio)
{
    bt_service_uplink_t *ul = audio->uplink[BT_SERVICE_AUDIO_UPLINK_VOICE];

    if (ul != NULL) {
        xSemaphoreGive(ul->pulse);
    }
}

esp_err_t bt_service_uplink_set_provider(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                         const esp_media_provider_t *provider)
{
    if (stream < ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE || stream > ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    bt_service_uplink_t *ul = audio->uplink[stream - ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE];
    if (ul == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (provider != NULL && provider->ops == NULL) {
        ESP_LOGE(TAG, "Stream %u: set source failed: the source has no operations", (unsigned)ul->id);
        return ESP_ERR_INVALID_ARG;
    }

    esp_media_provider_t dropped = {0};
    bool stop = false;
    bool start = false;
    xSemaphoreTake(ul->lock, portMAX_DELAY);
    if (provider == NULL) {
        /* Nobody reads the source from now on, so it is told before the task goes. */
        dropped = ul->provider;
        memset(&ul->provider, 0, sizeof(ul->provider));
        stop = (ul->task != NULL);
    } else if (ul->provider.ops != provider->ops || ul->provider.ctx != provider->ctx) {
        dropped = ul->provider;
        ul->provider = *provider;
        stop = (ul->task != NULL);
        start = true;
    } else {
        /* Linked again, as after the service stopped and started: the task only has to look again. */
        start = (ul->task == NULL);
    }
    bool running = ul->running;
    xSemaphoreGive(ul->wake);
    xSemaphoreGive(ul->lock);

    if (dropped.ops != NULL) {
        esp_err_t ret = esp_media_provider_set_event_cb(&dropped, NULL, NULL);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Stream %u: clear source events failed: %s", (unsigned)ul->id, esp_err_to_name(ret));
        }
    }
    if (stop) {
        esp_err_t ret = stop_task(ul, (dropped.ops != NULL) ? &dropped : NULL);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (provider != NULL) {
        esp_err_t ret = esp_media_provider_set_event_cb(provider, on_source_event, ul);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Stream %u: source events failed: %s", (unsigned)ul->id, esp_err_to_name(ret));
        }
    }
    if (start && running) {
        return start_task(ul);
    }
    return ESP_OK;
}

esp_err_t bt_service_uplink_get_request(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                        esp_media_service_request_t *out_request)
{
    if (stream < ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE || stream > ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (audio == NULL || out_request == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_request, 0, sizeof(*out_request));
    return ESP_OK;
}
