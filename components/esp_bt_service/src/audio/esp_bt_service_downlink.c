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

#include "esp_aac_dec.h"
#include "esp_audio_dec.h"
#include "esp_lc3_dec.h"
#include "esp_sbc_dec.h"
#include "esp_media_track.h"
#include "esp_media_track_mngr.h"

#include "esp_bt_service_scheduler.h"
#include "esp_bt_service_audio_priv.h"
#include "esp_bt_service_ring.h"

static const char *TAG = "BT_SVC_DL";

#define TRACK_ID_FIRST        1
#define DL_MAX_STREAMS        2
#define FRAME_MS              10
#define FRAME_US              (FRAME_MS * 1000)
#define TRACK_CACHE_FRAMES    6
#define TRACK_FRAME_OVERHEAD  256
#define DEFAULT_STACK_SIZE    8192
#define DEFAULT_PRIORITY      10
#define READ_WAIT_MS          10
#define DUAL_READ_WAIT_MS     2
#define CATCHUP_MS            10
#define CATCHUP_FRAMES        2
#define END_WAIT_MS           300
#define TASK_JOIN_MS          5000
#define RESAMPLE_COMPLEXITY   CONFIG_ESP_BT_SERVICE_RESAMPLE_QUALITY
#define PCM_OUT_INITIAL       4096
#define PCM_OUT_MAX           (16 * 1024)
#define BUFFER_MS_VOICE       120
#define PREROLL_MEDIA_MS      100
#define PREROLL_VOICE_MS      60
#define HOLD_MEDIA_MS         1500
#define HOLD_VOICE_MS         300
#define RING_DROP_MIN_MS      20
#define STAGE_MAX_MS          80
#define STAGE_LEAD_FLUSH_MS   40
#define STAGE_LEAD_KEEP_MS    20
/* A sink that stopped takes audio again once the track is announced; a restarting one needs this time. */
#define REANNOUNCE_US         (500 * 1000)

/**
 * @brief  PCM format of a downlink and how long it holds audio back
 */
typedef struct {
    uint32_t  sample_rate;  /*!< Output sample rate in Hz */
    uint8_t   channels;     /*!< Output channels */
    uint16_t  frame_bytes;  /*!< Bytes of one frame of FRAME_MS */
    uint32_t  preroll_ms;   /*!< Audio collected before any frame is sent */
    uint32_t  hold_ms;      /*!< Silence sent after a stream ended before the track ends */
} bt_service_dl_format_t;

static const bt_service_dl_format_t s_format[BT_SERVICE_AUDIO_DOWNLINK_MAX] = {
    [BT_SERVICE_AUDIO_DOWNLINK_MEDIA] = {.sample_rate = 48000, .channels = 2, .frame_bytes = 48000 * 2 * 2 / 100, .preroll_ms = PREROLL_MEDIA_MS, .hold_ms = HOLD_MEDIA_MS},
    [BT_SERVICE_AUDIO_DOWNLINK_VOICE] = {.sample_rate = 16000, .channels = 1, .frame_bytes = 16000 * 1 * 2 / 100, .preroll_ms = PREROLL_VOICE_MS, .hold_ms = HOLD_VOICE_MS},
};

/**
 * @brief  Decoder calls of one codec
 */
typedef struct {
    esp_audio_err_t (*open)(void *cfg, uint32_t cfg_size, void **out_dec);
    esp_audio_err_t (*decode)(void *dec, esp_audio_dec_in_raw_t *raw, esp_audio_dec_out_frame_t *frame,
                              esp_audio_dec_info_t *info);
    esp_audio_err_t (*reset)(void *dec);
    esp_audio_err_t (*close)(void *dec);
    uint32_t  cfg_size;  /*!< Bytes of the configuration the package passes */
} bt_service_dl_codec_t;

static const bt_service_dl_codec_t s_sbc = {
    .open     = esp_sbc_dec_open,
    .decode   = esp_sbc_dec_decode,
    .reset    = esp_sbc_dec_reset,
    .close    = esp_sbc_dec_close,
    .cfg_size = sizeof(esp_sbc_dec_cfg_t),
};

static const bt_service_dl_codec_t s_aac = {
    .open     = esp_aac_dec_open,
    .decode   = esp_aac_dec_decode,
    .reset    = esp_aac_dec_reset,
    .close    = esp_aac_dec_close,
    .cfg_size = sizeof(esp_aac_dec_cfg_t),
};

static const bt_service_dl_codec_t s_lc3 = {
    .open     = esp_lc3_dec_open,
    .decode   = esp_lc3_dec_decode,
    .reset    = esp_lc3_dec_reset,
    .close    = esp_lc3_dec_close,
    .cfg_size = sizeof(esp_lc3_dec_cfg_t),
};

/**
 * @brief  Decode state of one stream slot
 */
typedef struct {
    const bt_service_dl_codec_t  *codec;       /*!< Codec operations table */
    void                         *dec;         /*!< Open codec decoder handle */
    bt_service_audio_stream_t     opened_for;  /*!< Stream the decoder was opened for */
    uint8_t                      *pcm;         /*!< Decoded frame before resampling */
    size_t                        pcm_cap;     /*!< Capacity of pcm in bytes */
    uint32_t                      in_rate;     /*!< Decoder output sample rate */
    uint8_t                       in_channels; /*!< Decoder output channel count */
    esp_ae_rate_cvt_handle_t      resampler;   /*!< NULL when the stream already has the output rate */
    uint8_t                      *rs;          /*!< Resampler output */
    size_t                        rs_cap;      /*!< Bytes of rs */
    bool                          upmix;       /*!< Duplicate a mono stream to stereo */
    const bt_service_dl_format_t *format;      /*!< Target downlink PCM format */
    uint8_t                      *stage;       /*!< Mono PCM staging buffer for dual-stream merge */
    size_t                        stage_cap;   /*!< Capacity of stage in bytes */
    size_t                        stage_len;   /*!< Valid mono PCM bytes in stage */
    uint32_t                      errors;      /*!< Frames the decoder rejected */
} bt_service_dl_decode_t;

/**
 * @brief  Per-stream handoff slot guarded by the downlink lock
 */
typedef struct {
    bt_service_audio_stream_t     pending;         /*!< Stream waiting for the task */
    bool                          has_pending;     /*!< True when pending holds a retained stream */
    bool                          pending_ending;  /*!< STOPPED or RELEASED was seen for pending */
    esp_bt_audio_stream_handle_t  active;          /*!< Stream the task reads */
    bt_service_audio_stream_t     active_info;     /*!< Attributes of the stream the task reads */
    bool                          ending;          /*!< STOPPED or RELEASED was seen for active */
    esp_bt_audio_stream_handle_t  evict;           /*!< Active stream to end immediately after preemption */
} bt_service_dl_slot_t;

/**
 * @brief  Shared downlink ring and output frame state
 */
typedef struct {
    const bt_service_dl_format_t *format;     /*!< Output PCM format */
    bt_service_ring_t             ring;       /*!< Audio in the output format, waiting for its frame time */
    uint8_t                      *frame;      /*!< One frame on its way to the sink */
    uint32_t                      underruns;  /*!< Frames that were partly silence */
} bt_service_dl_mix_t;

/**
 * @brief  One downlink
 */
struct bt_service_downlink {
    struct bt_service_audio  *audio;                 /*!< Owning audio module */
    bt_service_downlink_id_t  id;                    /*!< Downlink identifier (media or voice) */
    uint16_t                  track_id;              /*!< Id of the PCM track in the manager */
    esp_media_track_mngr_t   *mngr;                  /*!< Track manager exposed to media sink */
    esp_media_provider_t      raw_provider;          /*!< Unwrapped track manager provider */
    SemaphoreHandle_t         reconfig_lock;         /*!< Serializes track manager reconfigurations */
    SemaphoreHandle_t         read_idle;             /*!< Signaled when reconfiguring readers reach zero */
    SemaphoreHandle_t         lock;                  /*!< Guards reader state, downlink fields, and track manager */
    bool                      reconfiguring;         /*!< True while track manager is being reconfigured */
    uint32_t                  active_reads;          /*!< In-flight provider acquire or read calls */
    uint32_t                  held_frames;           /*!< Acquired frames not yet released */
    SemaphoreHandle_t         signal;                /*!< Wakes the task */
    SemaphoreHandle_t         done;                  /*!< Given by the task when it has exited */
    TaskHandle_t              task;                  /*!< Active downlink task handle */
    bool                      quitting;              /*!< Task shutdown requested */
    _Atomic bool              aborted;               /*!< The sink takes no audio until the track is announced again */
    int64_t                   abort_us;              /*!< When the sink last refused a frame */
    bool                      track_open;            /*!< True while track_id is added to mngr */
    uint32_t                  frames_written;        /*!< Total frames written for monotonic PTS */
    uint32_t                  drops;                 /*!< Frames the sink did not take in time */
    bt_service_dl_slot_t      slot[DL_MAX_STREAMS];  /*!< Concurrent stream slots (0: Left/single, 1: Right) */
};

static bt_service_downlink_id_t downlink_of(const bt_service_audio_stream_t *stream)
{
    if (stream->direction != ESP_BT_AUDIO_STREAM_DIR_SINK) {
        return BT_SERVICE_AUDIO_DOWNLINK_MAX;
    }
    return ((stream->context & ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL) != 0) ? BT_SERVICE_AUDIO_DOWNLINK_VOICE
                                                                                 : BT_SERVICE_AUDIO_DOWNLINK_MEDIA;
}

static size_t track_cache_bytes(bt_service_downlink_id_t id)
{
    return (size_t)(s_format[id].frame_bytes + TRACK_FRAME_OVERHEAD) * (TRACK_CACHE_FRAMES + 1);
}

static esp_err_t dl_provider_get_track_num(void *ctx, uint16_t *out_num)
{
    bt_service_downlink_t *dl = ctx;
    return dl->raw_provider.ops->get_track_num(dl->raw_provider.ctx, out_num);
}

static esp_err_t dl_provider_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    bt_service_downlink_t *dl = ctx;
    return dl->raw_provider.ops->get_track_info(dl->raw_provider.ctx, index, out_info);
}

static esp_err_t dl_provider_set_event_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    bt_service_downlink_t *dl = ctx;
    return dl->raw_provider.ops->set_event_cb(dl->raw_provider.ctx, cb, event_ctx);
}

static esp_err_t dl_provider_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    bt_service_downlink_t *dl = ctx;

    if (dl == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    if (dl->reconfiguring) {
        xSemaphoreGive(dl->lock);
        return ESP_ERR_INVALID_STATE;
    }
    dl->active_reads++;
    xSemaphoreGive(dl->lock);

    esp_err_t ret = dl->raw_provider.ops->acquire_frame(dl->raw_provider.ctx, out_frame, timeout_ms);

    xSemaphoreTake(dl->lock, portMAX_DELAY);
    dl->active_reads--;
    if (ret == ESP_OK) {
        dl->held_frames++;
    }
    if (dl->reconfiguring && dl->active_reads == 0 && dl->held_frames == 0) {
        xSemaphoreGive(dl->read_idle);
    }
    xSemaphoreGive(dl->lock);
    return ret;
}

static esp_err_t dl_provider_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    bt_service_downlink_t *dl = ctx;

    if (dl == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    if (dl->reconfiguring) {
        xSemaphoreGive(dl->lock);
        return ESP_ERR_INVALID_STATE;
    }
    dl->active_reads++;
    xSemaphoreGive(dl->lock);

    esp_err_t ret = dl->raw_provider.ops->read_frame(dl->raw_provider.ctx, out_frame, timeout_ms);

    xSemaphoreTake(dl->lock, portMAX_DELAY);
    dl->active_reads--;
    if (dl->reconfiguring && dl->active_reads == 0 && dl->held_frames == 0) {
        xSemaphoreGive(dl->read_idle);
    }
    xSemaphoreGive(dl->lock);
    return ret;
}

static esp_err_t dl_provider_release_frame(void *ctx, esp_media_frame_t *frame)
{
    bt_service_downlink_t *dl = ctx;

    if (dl == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = dl->raw_provider.ops->release_frame(dl->raw_provider.ctx, frame);

    xSemaphoreTake(dl->lock, portMAX_DELAY);
    if (ret == ESP_OK && dl->held_frames > 0) {
        dl->held_frames--;
    }
    if (dl->reconfiguring && dl->active_reads == 0 && dl->held_frames == 0) {
        xSemaphoreGive(dl->read_idle);
    }
    xSemaphoreGive(dl->lock);
    return ret;
}

static esp_err_t dl_provider_abort(void *ctx)
{
    bt_service_downlink_t *dl = ctx;

    if (dl == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* reconfig_lock serializes this abort with prepare_track()'s reset while
     * keeping dl->lock free for the reader to finish acquire/release. */
    xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
    esp_err_t ret = dl->raw_provider.ops->abort(dl->raw_provider.ctx);
    xSemaphoreGive(dl->reconfig_lock);
    return ret;
}

static const esp_media_provider_ops_t s_dl_provider_ops = {
    .get_track_num  = dl_provider_get_track_num,
    .get_track_info = dl_provider_get_track_info,
    .set_event_cb   = dl_provider_set_event_cb,
    .acquire_frame  = dl_provider_acquire_frame,
    .read_frame     = dl_provider_read_frame,
    .release_frame  = dl_provider_release_frame,
    .abort          = dl_provider_abort,
};

static void quiesce_readers_begin(bt_service_downlink_t *dl)
{
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    dl->reconfiguring = true;
    xSemaphoreTake(dl->read_idle, 0);
    bool busy = (dl->active_reads > 0 || dl->held_frames > 0);
    xSemaphoreGive(dl->lock);

    if (busy) {
        dl->raw_provider.ops->abort(dl->raw_provider.ctx);
        for (;;) {
            xSemaphoreTake(dl->lock, portMAX_DELAY);
            bool idle = (dl->active_reads == 0 && dl->held_frames == 0);
            xSemaphoreGive(dl->lock);
            if (idle) {
                break;
            }
            xSemaphoreTake(dl->read_idle, portMAX_DELAY);
        }
    }
}

static void quiesce_readers_end(bt_service_downlink_t *dl)
{
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    dl->reconfiguring = false;
    xSemaphoreGive(dl->lock);
}

/* Runs under the lock. */
static esp_err_t prepare_track(bt_service_downlink_t *dl)
{
    if (dl->track_open && !atomic_load(&dl->aborted)) {
        return ESP_OK;
    }
    /* An aborted manager refuses every frame until it is reset. */
    esp_media_track_mngr_reset(dl->mngr);
    dl->track_open = false;
    dl->reconfiguring = false;
    esp_media_track_mngr_track_cfg_t cfg = {
        .info = {
            .id = dl->track_id,
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .info.audio = {
                .codec = ESP_FOURCC_PCM,
                .sample_rate = s_format[dl->id].sample_rate,
                .bits_per_sample = 16,
                .channel = s_format[dl->id].channels,
            },
        },
        .cache_cfg = {
            .cache_type = ESP_MEDIA_TRACK_CACHE_INTERNAL, .track_cache = {.cache_size = track_cache_bytes(dl->id)},
        },
    };
    esp_err_t ret = esp_media_track_mngr_add_track(dl->mngr, &cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stream %u: add track failed: %s", (unsigned)dl->id, esp_err_to_name(ret));
        return ret;
    }
    dl->track_open = true;
    atomic_store(&dl->aborted, false);
    dl->drops = 0;
    return ESP_OK;
}

/* Runs under the lock. */
static void write_frame(bt_service_downlink_t *dl, const uint8_t *data, uint32_t flags)
{
    esp_media_frame_t frame = {
        .track_id = dl->track_id,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = (void *)data,
        .size = s_format[dl->id].frame_bytes,
        .pts = (int64_t)dl->frames_written * FRAME_MS,
        .flags = flags,
    };
    frame.dts = frame.pts;
    dl->frames_written++;

    if (!dl->track_open || atomic_load(&dl->aborted)) {
        return;
    }
    esp_err_t ret = esp_media_track_write_frame(dl->mngr, &frame, 0);
    if (ret == ESP_ERR_TIMEOUT) {
        dl->drops++;
    } else if (ret != ESP_OK) {
        /* Nothing but announcing the track again makes the sink take audio. */
        dl->abort_us = esp_timer_get_time();
        if (ret == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Stream %u: the sink takes no audio; the track is announced again until it does", (unsigned)dl->id);
        } else {
            ESP_LOGE(TAG, "Stream %u: write frame failed: %s; the track is announced again until the sink takes audio",
                     (unsigned)dl->id, esp_err_to_name(ret));
        }
        atomic_store(&dl->aborted, true);
    }
}

/* A sink that stopped may come back without a new link, as a restarted player service does. */
static void reannounce_track(bt_service_downlink_t *dl)
{
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    int64_t waited_us = esp_timer_get_time() - dl->abort_us;
    bool need_reannounce = atomic_load(&dl->aborted) && waited_us >= REANNOUNCE_US;
    if (need_reannounce) {
        dl->abort_us += waited_us;
    }
    xSemaphoreGive(dl->lock);

    if (need_reannounce) {
        xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
        quiesce_readers_begin(dl);
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        prepare_track(dl);
        xSemaphoreGive(dl->lock);
        quiesce_readers_end(dl);
        xSemaphoreGive(dl->reconfig_lock);
    }
}

static void close_decoder(bt_service_dl_decode_t *dec)
{
    if (dec->dec != NULL) {
        dec->codec->close(dec->dec);
        dec->dec = NULL;
    }
    if (dec->resampler != NULL) {
        esp_ae_rate_cvt_close(dec->resampler);
        dec->resampler = NULL;
    }
    dec->stage_len = 0;
}

static bool pcm_grow(bt_service_dl_decode_t *dec, size_t size)
{
    if (size == 0 || size <= dec->pcm_cap) {
        return false;
    }
    uint8_t *pcm = realloc(dec->pcm, size);
    if (pcm == NULL) {
        return false;
    }
    dec->pcm = pcm;
    dec->pcm_cap = size;
    return true;
}

static esp_err_t open_resampler(bt_service_dl_decode_t *dec)
{
    esp_ae_rate_cvt_cfg_t rate_cfg = {
        .src_rate = dec->in_rate,
        .dest_rate = dec->format->sample_rate,
        .channel = dec->in_channels,
        .bits_per_sample = 16,
        .complexity = RESAMPLE_COMPLEXITY,
        .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY,
    };
    esp_ae_err_t rc = esp_ae_rate_cvt_open(&rate_cfg, &dec->resampler);
    if (rc != ESP_AE_ERR_OK || dec->resampler == NULL) {
        ESP_LOGE(TAG, "Open resampler %" PRIu32 " -> %" PRIu32 " failed: %d", dec->in_rate, dec->format->sample_rate,
                 (int)rc);
        dec->resampler = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* The next track usually comes with the same codec settings, and opening a resampler is slow. */
static bool same_format(const bt_service_dl_decode_t *dec, const bt_service_audio_stream_t *stream)
{
    return dec->dec != NULL && dec->opened_for.codec_type == stream->codec_type
           && dec->opened_for.sample_rate == stream->sample_rate && dec->opened_for.channels == stream->channels
           && dec->opened_for.codec_cfg_size == stream->codec_cfg_size
           && stream->codec_cfg_size <= sizeof(stream->codec_cfg)
           && dec->opened_for.codec_cfg_size <= sizeof(dec->opened_for.codec_cfg)
           && memcmp(dec->opened_for.codec_cfg, stream->codec_cfg, stream->codec_cfg_size) == 0;
}

static esp_err_t open_decoder(bt_service_dl_decode_t *dec, const bt_service_audio_stream_t *stream)
{
    const bt_service_dl_codec_t *codec = NULL;
    esp_sbc_dec_cfg_t sbc_cfg = {0};
    esp_aac_dec_cfg_t aac_cfg = {0};
    esp_lc3_dec_cfg_t lc3_cfg = {0};
    void *cfg = NULL;

    if (same_format(dec, stream)) {
        if (dec->codec->reset(dec->dec) == ESP_AUDIO_ERR_OK
            && (dec->resampler == NULL || esp_ae_rate_cvt_reset(dec->resampler) == ESP_AE_ERR_OK)) {
            dec->stage_len = 0;
            dec->opened_for = *stream;
            return ESP_OK;
        }
    }
    close_decoder(dec);
    if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_SBC) {
        codec = &s_sbc;
        cfg = &sbc_cfg;
    } else if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_AAC) {
        codec = &s_aac;
        cfg = &aac_cfg;
    } else if (stream->codec_type == ESP_BT_AUDIO_STREAM_CODEC_LC3) {
        codec = &s_lc3;
        cfg = &lc3_cfg;
    }
    if (codec == NULL || stream->codec_cfg_size != codec->cfg_size) {
        ESP_LOGW(TAG, "Stream of context 0x%" PRIx32 ": codec %d with %" PRIu32 " configuration bytes is not decoded",
                 stream->context, (int)stream->codec_type, stream->codec_cfg_size);
        return ESP_ERR_NOT_SUPPORTED;
    }
    memcpy(cfg, stream->codec_cfg, codec->cfg_size);

    void *decoder = NULL;
    esp_audio_err_t ret = codec->open(cfg, codec->cfg_size, &decoder);
    if (ret != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Open decoder %d failed: %d", (int)stream->codec_type, (int)ret);
        return ESP_FAIL;
    }
    dec->codec = codec;
    dec->dec = decoder;
    dec->in_rate = stream->sample_rate;
    dec->in_channels = (stream->channels == 1) ? 1 : 2;
    dec->upmix = (dec->in_channels == 1) && (dec->format->channels == 2);

    if (dec->in_rate != dec->format->sample_rate && open_resampler(dec) != ESP_OK) {
        close_decoder(dec);
        return ESP_FAIL;
    }
    dec->opened_for = *stream;
    return ESP_OK;
}

static void ring_write_upmix(bt_service_ring_t *ring, const uint8_t *mono, size_t samples)
{
    if (samples * 4 > ring->cap) {
        size_t skip = (samples * 4 - ring->cap + 3) / 4;
        ring->overflows += skip * 4;
        samples -= skip;
        mono += skip * 2;
    }
    bt_service_ring_reserve(ring, samples * 4);
    for (size_t i = 0; i < samples; i++) {
        int16_t pair[2] = {((const int16_t *)mono)[i], ((const int16_t *)mono)[i]};
        size_t pos = (ring->pos + ring->len + i * 4) % ring->cap;
        size_t first = ring->cap - pos;
        if (first > sizeof(pair)) {
            first = sizeof(pair);
        }
        memcpy(&ring->data[pos], pair, first);
        memcpy(ring->data, (const uint8_t *)pair + first, sizeof(pair) - first);
    }
    bt_service_ring_commit(ring, samples * 4);
}

static void ring_write_stereo_pair(bt_service_ring_t *ring, const int16_t *left, const int16_t *right, size_t samples)
{
    if (samples == 0) {
        return;
    }
    if (samples * 4 > ring->cap) {
        size_t skip = (samples * 4 - ring->cap + 3) / 4;
        ring->overflows += skip * 4;
        samples -= skip;
        if (left != NULL) {
            left += skip;
        }
        if (right != NULL) {
            right += skip;
        }
    }
    bt_service_ring_reserve(ring, samples * 4);
    for (size_t i = 0; i < samples; i++) {
        int16_t pair[2] = {(left != NULL) ? left[i] : 0, (right != NULL) ? right[i] : 0};
        size_t pos = (ring->pos + ring->len + i * 4) % ring->cap;
        size_t first = ring->cap - pos;
        if (first > sizeof(pair)) {
            first = sizeof(pair);
        }
        memcpy(&ring->data[pos], pair, first);
        memcpy(ring->data, (const uint8_t *)pair + first, sizeof(pair) - first);
    }
    bt_service_ring_commit(ring, samples * 4);
}

static bool stage_append(bt_service_dl_decode_t *dec, const uint8_t *pcm, size_t bytes)
{
    size_t max_bytes = (size_t)dec->format->sample_rate * 2 * STAGE_MAX_MS / 1000;

    if (bytes == 0) {
        return true;
    }
    if (bytes > max_bytes) {
        size_t skip = (bytes - max_bytes + 1) & ~(size_t)1;
        pcm += skip;
        bytes -= skip;
    }
    if (dec->stage_len + bytes > dec->stage_cap) {
        size_t need = dec->stage_len + bytes;
        if (need > max_bytes) {
            need = max_bytes;
        }
        if (need > dec->stage_cap) {
            uint8_t *buf = realloc(dec->stage, need);
            if (buf == NULL) {
                dec->errors++;
                return false;
            }
            dec->stage = buf;
            dec->stage_cap = need;
        }
    }
    if (dec->stage_len + bytes > dec->stage_cap) {
        size_t drop = (dec->stage_len + bytes - dec->stage_cap + 1) & ~(size_t)1;
        if (drop > dec->stage_len) {
            drop = dec->stage_len;
        }
        memmove(dec->stage, &dec->stage[drop], dec->stage_len - drop);
        dec->stage_len -= drop;
    }
    memcpy(&dec->stage[dec->stage_len], pcm, bytes);
    dec->stage_len += bytes;
    return true;
}

static void stage_consume(bt_service_dl_decode_t *dec, size_t bytes)
{
    if (bytes >= dec->stage_len) {
        dec->stage_len = 0;
        return;
    }
    memmove(dec->stage, &dec->stage[bytes], dec->stage_len - bytes);
    dec->stage_len -= bytes;
}

static void flush_dual_stage(bt_service_dl_decode_t dec[DL_MAX_STREAMS], bt_service_dl_mix_t *mix, bool dual_active)
{
    size_t min_bytes = (dec[0].stage_len < dec[1].stage_len) ? dec[0].stage_len : dec[1].stage_len;

    min_bytes &= ~(size_t)1;
    if (min_bytes >= 2) {
        size_t samples = min_bytes / 2;
        ring_write_stereo_pair(&mix->ring, (const int16_t *)dec[0].stage, (const int16_t *)dec[1].stage, samples);
        stage_consume(&dec[0], min_bytes);
        stage_consume(&dec[1], min_bytes);
    }
    if (!dual_active) {
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            size_t rem = dec[s].stage_len & ~(size_t)1;
            if (rem >= 2) {
                ring_write_upmix(&mix->ring, dec[s].stage, rem / 2);
            }
            dec[s].stage_len = 0;
        }
        return;
    }
    size_t lead_flush = (size_t)mix->format->sample_rate * 2 * STAGE_LEAD_FLUSH_MS / 1000;
    size_t lead_keep = (size_t)mix->format->sample_rate * 2 * STAGE_LEAD_KEEP_MS / 1000;
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        if (dec[s].stage_len >= lead_flush && dec[s ^ 1].stage_len < 2) {
            size_t drain = (dec[s].stage_len - lead_keep) & ~(size_t)1;
            if (drain >= 2) {
                const int16_t *left = (s == 0) ? (const int16_t *)dec[0].stage : NULL;
                const int16_t *right = (s == 1) ? (const int16_t *)dec[1].stage : NULL;
                ring_write_stereo_pair(&mix->ring, left, right, drain / 2);
                stage_consume(&dec[s], drain);
            }
        }
    }
}

static void push_pcm(bt_service_dl_decode_t *dec, bt_service_ring_t *ring, const uint8_t *pcm, size_t bytes,
                     bool dual_stage)
{
    const uint8_t *out = pcm;
    size_t out_bytes = bytes;
    size_t sample_bytes = dec->in_channels * 2;

    if (dec->resampler != NULL) {
        uint32_t in_num = bytes / sample_bytes;
        uint32_t need = 0;
        if (esp_ae_rate_cvt_get_max_out_sample_num(dec->resampler, in_num, &need) != ESP_AE_ERR_OK) {
            dec->errors++;
            return;
        }
        if (need * sample_bytes > dec->rs_cap) {
            uint8_t *rs = realloc(dec->rs, need * sample_bytes);
            if (rs == NULL) {
                dec->errors++;
                return;
            }
            dec->rs = rs;
            dec->rs_cap = need * sample_bytes;
        }
        uint32_t out_num = dec->rs_cap / sample_bytes;
        if (esp_ae_rate_cvt_process(dec->resampler, (esp_ae_sample_t)pcm, in_num, (esp_ae_sample_t)dec->rs, &out_num)
            != ESP_AE_ERR_OK) {
            dec->errors++;
            return;
        }
        out = dec->rs;
        out_bytes = out_num * sample_bytes;
    }
    if (dual_stage) {
        stage_append(dec, out, out_bytes);
    } else if (dec->upmix) {
        ring_write_upmix(ring, out, out_bytes / 2);
    } else if (bt_service_ring_write(ring, out, out_bytes) != ESP_OK) {
        dec->errors++;
    }
}

static void decode_packet(bt_service_dl_decode_t *dec, bt_service_ring_t *ring,
                          const esp_bt_audio_stream_packet_t *packet, bool dual_stage)
{
    esp_audio_dec_in_raw_t raw = {.buffer = packet->data, .len = packet->size};

    if (packet->bad_frame) {
        raw.buffer = NULL;
        raw.len = 0;
        raw.frame_recover = ESP_AUDIO_DEC_RECOVERY_PLC;
    }
    while (true) {
        esp_audio_dec_out_frame_t out = {.buffer = dec->pcm, .len = dec->pcm_cap};
        esp_audio_dec_info_t info = {0};
        esp_audio_err_t ret = dec->codec->decode(dec->dec, &raw, &out, &info);
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (out.needed_size == 0 || out.needed_size <= dec->pcm_cap || out.needed_size > PCM_OUT_MAX
                || !pcm_grow(dec, out.needed_size)) {
                dec->errors++;
                return;
            }
            continue;
        }
        if (ret == ESP_AUDIO_ERR_DATA_LACK) {
            return;
        }
        if (ret != ESP_AUDIO_ERR_OK) {
            dec->errors++;
            return;
        }
        push_pcm(dec, ring, dec->pcm, out.decoded_size, dual_stage);
        /* A frame recovered from a loss carries no input of its own. */
        if (raw.buffer == NULL || raw.consumed == 0 || raw.consumed > raw.len) {
            return;
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
        raw.frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE;
        if (raw.len == 0) {
            return;
        }
    }
}

static void emit_frame(bt_service_downlink_t *dl, bt_service_dl_mix_t *mix, uint32_t flags, bool from_ring)
{
    memset(mix->frame, 0, mix->format->frame_bytes);
    if (from_ring
        && bt_service_ring_read(&mix->ring, mix->frame, mix->format->frame_bytes) < mix->format->frame_bytes) {
        mix->underruns++;
    }
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    write_frame(dl, mix->frame, flags);
    xSemaphoreGive(dl->lock);
}

static void release_stream(bt_service_downlink_t *dl, esp_bt_audio_stream_handle_t handle)
{
    esp_err_t ret = dl->audio->backend->stream_release(handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Stream %u: release stream failed: %s", (unsigned)dl->id, esp_err_to_name(ret));
    }
}

/* Gives up the owned stream reference; the decoder closes when a stream with other settings comes. */
static void end_stream(bt_service_downlink_t *dl, size_t slot_idx, bt_service_dl_decode_t *dec,
                       bt_service_dl_mix_t *mix, esp_bt_audio_stream_handle_t *stream, bool clear_active)
{
    esp_bt_audio_stream_handle_t handle = *stream;

    *stream = NULL;
    release_stream(dl, handle);
    ESP_LOGI(TAG, "Stream %u[%zu]: audio ended, %" PRIu32 " frames not decoded, %" PRIu32 " bytes dropped on overflow, "
                  "%" PRIu32 " frames partly silent", (unsigned)dl->id, slot_idx, dec->errors, mix->ring.overflows,
             mix->underruns);
    dec->errors = 0;
    mix->ring.overflows = 0;
    mix->underruns = 0;
    if (clear_active) {
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        if (dl->slot[slot_idx].active == handle) {
            dl->slot[slot_idx].active = NULL;
            dl->slot[slot_idx].ending = false;
            dl->slot[slot_idx].evict = NULL;
            memset(&dl->slot[slot_idx].active_info, 0, sizeof(dl->slot[slot_idx].active_info));
        }
        xSemaphoreGive(dl->lock);
    }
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

static bool is_media_le_front_right(const bt_service_downlink_t *dl, const bt_service_audio_stream_t *stream)
{
    uint32_t front = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT | ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;

    return dl->id == BT_SERVICE_AUDIO_DOWNLINK_MEDIA && is_le_profile(stream->profile) && stream->channels == 1
           && (stream->locations & front) == ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
}

static bool other_pending_pairs(const bt_service_downlink_t *dl, size_t slot_idx,
                                const bt_service_audio_stream_t *slot_stream)
{
    const bt_service_dl_slot_t *other = &dl->slot[slot_idx ^ 1];

    if (slot_stream == NULL || !other->has_pending) {
        return false;
    }
    if (slot_idx == 0) {
        return are_paired_lr(slot_stream, &other->pending);
    }
    return are_paired_lr(&other->pending, slot_stream);
}

static bool is_dual_merge(const esp_bt_audio_stream_handle_t stream[DL_MAX_STREAMS],
                          const bt_service_dl_decode_t dec[DL_MAX_STREAMS], const bt_service_dl_format_t *format)
{
    return format->channels == 2 && stream[0] != NULL && stream[1] != NULL
           && dec[0].in_channels == 1 && dec[1].in_channels == 1
           && are_paired_lr(&dec[0].opened_for, &dec[1].opened_for);
}

static void downlink_task(void *arg)
{
    bt_service_downlink_t *dl = arg;
    const bt_service_dl_format_t *format = &s_format[dl->id];
    bt_service_dl_decode_t dec[DL_MAX_STREAMS] = {
        {.format = format},
        {.format = format},
    };
    bt_service_dl_mix_t mix = {.format = format};
    bt_service_audio_stream_t next[DL_MAX_STREAMS] = {0};
    esp_bt_audio_stream_handle_t stream[DL_MAX_STREAMS] = {0};
    bool ending[DL_MAX_STREAMS] = {false, false};
    bool has_next[DL_MAX_STREAMS] = {false, false};
    int64_t end_deadline_us[DL_MAX_STREAMS] = {0, 0};
    bool fed = false;
    bool holding = false;
    bool refilling = false;
    int64_t next_frame_us = 0;
    int64_t hold_end_us = 0;
    uint32_t buffer_ms = CONFIG_ESP_BT_SERVICE_AUDIO_BUFFER_MS;
    uint32_t preroll_ms = format->preroll_ms;
    uint32_t bytes_per_ms = format->sample_rate * format->channels * 2 / 1000;

    if (dl->id == BT_SERVICE_AUDIO_DOWNLINK_VOICE && buffer_ms > BUFFER_MS_VOICE) {
        buffer_ms = BUFFER_MS_VOICE;
    }
    if (preroll_ms >= buffer_ms) {
        preroll_ms = (buffer_ms > RING_DROP_MIN_MS) ? buffer_ms - RING_DROP_MIN_MS : 0;
    }

    mix.frame = malloc(format->frame_bytes);
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        dec[s].pcm = malloc(PCM_OUT_INITIAL);
        dec[s].pcm_cap = (dec[s].pcm != NULL) ? PCM_OUT_INITIAL : 0;
    }
    if (mix.frame == NULL || dec[0].pcm == NULL || dec[1].pcm == NULL ||
        bt_service_ring_alloc(&mix.ring, (size_t)buffer_ms * bytes_per_ms, format->channels * 2, bytes_per_ms,
                              (size_t)bytes_per_ms * RING_DROP_MIN_MS) != ESP_OK) {
        ESP_LOGE(TAG, "Stream %u: no memory for the downlink", (unsigned)dl->id);
        goto exit;
    }

    while (true) {
        bool was_ending[DL_MAX_STREAMS];
        esp_bt_audio_stream_handle_t evict_handle[DL_MAX_STREAMS] = {0};

        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            was_ending[s] = ending[s];
            has_next[s] = false;
        }
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        if (dl->quitting) {
            xSemaphoreGive(dl->lock);
            break;
        }
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (dl->slot[s].evict != NULL) {
                evict_handle[s] = dl->slot[s].evict;
                dl->slot[s].evict = NULL;
            }
            if (dl->slot[s].ending) {
                ending[s] = true;
                dl->slot[s].ending = false;
            }
            if (dl->slot[s].has_pending) {
                next[s] = dl->slot[s].pending;
                has_next[s] = true;
                ending[s] = dl->slot[s].pending_ending;
                dl->slot[s].has_pending = false;
                dl->slot[s].pending_ending = false;
                dl->slot[s].ending = false;
                dl->slot[s].active = next[s].handle;
                dl->slot[s].active_info = next[s];
                /* A pending stream replaces this slot, so an older eviction must not drop it. */
                evict_handle[s] = NULL;
            }
        }
        xSemaphoreGive(dl->lock);

        bool started_any = false;
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (has_next[s] || evict_handle[s] == NULL || stream[s] != evict_handle[s]) {
                continue;
            }
            end_stream(dl, s, &dec[s], &mix, &stream[s], true);
            dec[s].stage_len = 0;
            ending[s] = false;
            end_deadline_us[s] = 0;
            started_any = true;
        }
        int64_t armed_us = esp_timer_get_time();
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (has_next[s] || stream[s] == NULL || !ending[s]) {
                continue;
            }
            if (!was_ending[s] || end_deadline_us[s] == 0) {
                end_deadline_us[s] = armed_us + (int64_t)END_WAIT_MS * 1000;
            }
        }
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (!has_next[s]) {
                continue;
            }
            has_next[s] = false;
            started_any = true;
            if (stream[s] != NULL) {
                /* Keep active/ending because next[s].handle was already installed above and may equal stream[s]. */
                end_stream(dl, s, &dec[s], &mix, &stream[s], false);
            }
            esp_err_t opened = open_decoder(&dec[s], &next[s]);
            if (opened == ESP_OK) {
                xSemaphoreTake(dl->lock, portMAX_DELAY);
                bool need_prepare = !dl->track_open || atomic_load(&dl->aborted);
                xSemaphoreGive(dl->lock);
                if (need_prepare) {
                    xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
                    quiesce_readers_begin(dl);
                    xSemaphoreTake(dl->lock, portMAX_DELAY);
                    opened = prepare_track(dl);
                    xSemaphoreGive(dl->lock);
                    quiesce_readers_end(dl);
                    xSemaphoreGive(dl->reconfig_lock);
                }
            }
            if (opened != ESP_OK) {
                release_stream(dl, next[s].handle);
                close_decoder(&dec[s]);
                xSemaphoreTake(dl->lock, portMAX_DELAY);
                if (dl->slot[s].active == next[s].handle) {
                    dl->slot[s].active = NULL;
                    dl->slot[s].ending = false;
                    dl->slot[s].evict = NULL;
                    memset(&dl->slot[s].active_info, 0, sizeof(dl->slot[s].active_info));
                }
                xSemaphoreGive(dl->lock);
                ending[s] = false;
                end_deadline_us[s] = 0;
            } else {
                /* The ring keeps the tail of the previous stream, so one track hands over to the next without a gap. */
                stream[s] = next[s].handle;
                holding = false;
                if (ending[s]) {
                    end_deadline_us[s] = esp_timer_get_time() + (int64_t)END_WAIT_MS * 1000;
                } else {
                    end_deadline_us[s] = 0;
                }
            }
        }
        if (started_any) {
            continue;
        }

        if (fed && atomic_load(&dl->aborted)) {
            reannounce_track(dl);
        }

        int64_t now = esp_timer_get_time();
        uint32_t wait_ms = READ_WAIT_MS;
        if (fed) {
            wait_ms = (now >= next_frame_us) ? CATCHUP_MS : (uint32_t)((next_frame_us - now) / 1000) + 1;
            if (wait_ms > READ_WAIT_MS) {
                wait_ms = READ_WAIT_MS;
            }
        }
        if (wait_ms < portTICK_PERIOD_MS) {
            wait_ms = portTICK_PERIOD_MS;
        }

        bool any_pending = false;
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (dl->slot[s].has_pending) {
                any_pending = true;
                break;
            }
        }
        xSemaphoreGive(dl->lock);
        if (any_pending) {
            continue;
        }

        bool dual_active = is_dual_merge(stream, dec, format);
        size_t active_slots = (stream[0] != NULL ? 1 : 0) + (stream[1] != NULL ? 1 : 0);
        uint32_t slot_wait = (active_slots > 1) ? 0 : wait_ms;
        if (active_slots == 1) {
            size_t only = (stream[0] != NULL) ? 0 : 1;
            if (is_le_profile(dec[only].opened_for.profile) && dec[only].in_channels == 1 && format->channels == 2
                && slot_wait > DUAL_READ_WAIT_MS) {
                slot_wait = DUAL_READ_WAIT_MS;
            }
        }
        bool got_packet = false;

        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (stream[s] == NULL) {
                continue;
            }
            esp_bt_audio_stream_packet_t packet = {0};
            esp_err_t ret = dl->audio->backend->stream_acquire_read(stream[s], &packet, slot_wait);
            if (ret == ESP_OK) {
                got_packet = true;
                bool done = packet.is_done;
                if (!done && dl->id == BT_SERVICE_AUDIO_DOWNLINK_VOICE && s == 0) {
                    /* The call audio to send follows the pace of the link, which the received packets give. */
                    bt_service_uplink_pulse(dl->audio);
                }
                if (!done) {
                    if (ending[s]) {
                        end_deadline_us[s] = esp_timer_get_time() + (int64_t)END_WAIT_MS * 1000;
                    } else {
                        end_deadline_us[s] = 0;
                    }
                    bool stage_for_dual = dual_active;
                    if (!stage_for_dual && format->channels == 2 && dec[s].in_channels == 1) {
                        xSemaphoreTake(dl->lock, portMAX_DELAY);
                        stage_for_dual = other_pending_pairs(dl, s, &dec[s].opened_for);
                        xSemaphoreGive(dl->lock);
                    }
                    decode_packet(&dec[s], &mix.ring, &packet, stage_for_dual);
                }
                ret = dl->audio->backend->stream_release_read(stream[s], &packet);
                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "Stream %u: release read failed: %s", (unsigned)dl->id, esp_err_to_name(ret));
                }
                if (done || ret != ESP_OK) {
                    end_stream(dl, s, &dec[s], &mix, &stream[s], true);
                    ending[s] = false;
                    end_deadline_us[s] = 0;
                }
            } else if (ret != ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "Stream %u: read failed: %s", (unsigned)dl->id, esp_err_to_name(ret));
                end_stream(dl, s, &dec[s], &mix, &stream[s], true);
                ending[s] = false;
                end_deadline_us[s] = 0;
            }
        }
        if (active_slots > 1 && !got_packet) {
            uint32_t pause_ms = (wait_ms < DUAL_READ_WAIT_MS) ? wait_ms : DUAL_READ_WAIT_MS;
            if (pause_ms < portTICK_PERIOD_MS) {
                pause_ms = portTICK_PERIOD_MS;
            }
            xSemaphoreTake(dl->signal, pdMS_TO_TICKS(pause_ms));
        }
        /* Each STOPPED slot waits END_WAIT_MS of wall time after its own last packet. */
        int64_t end_now = esp_timer_get_time();
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (stream[s] != NULL && ending[s] && end_deadline_us[s] > 0 && end_now >= end_deadline_us[s]) {
                end_stream(dl, s, &dec[s], &mix, &stream[s], true);
                ending[s] = false;
                end_deadline_us[s] = 0;
            }
        }

        dual_active = is_dual_merge(stream, dec, format);
        bool keep_stage = dual_active;
        size_t live_slots = (stream[0] != NULL ? 1 : 0) + (stream[1] != NULL ? 1 : 0);
        if (!keep_stage && live_slots == 1 && format->channels == 2) {
            size_t live = (stream[0] != NULL) ? 0 : 1;
            xSemaphoreTake(dl->lock, portMAX_DELAY);
            keep_stage = other_pending_pairs(dl, live, &dec[live].opened_for);
            xSemaphoreGive(dl->lock);
        }
        flush_dual_stage(dec, &mix, keep_stage);

        bool any_stream = (stream[0] != NULL || stream[1] != NULL);
        if (!any_stream && fed && !holding) {
            holding = true;
            hold_end_us = esp_timer_get_time() + (int64_t)format->hold_ms * 1000;
        }

        now = esp_timer_get_time();
        if (!fed && any_stream && bt_service_ring_ms(&mix.ring) >= preroll_ms) {
            fed = true;
            next_frame_us = now;
        }
        if (fed) {
            for (int sent = 0; fed && sent < CATCHUP_FRAMES && now >= next_frame_us; sent++) {
                bool last = holding && next_frame_us >= hold_end_us;
                emit_frame(dl, &mix, last ? ESP_MEDIA_FRAME_FLAG_EOS : 0, !refilling);
                next_frame_us += FRAME_US;
                if (last) {
                    fed = false;
                    holding = false;
                    refilling = false;
                }
            }
            if (fed && any_stream && !holding && bt_service_ring_ms(&mix.ring) == 0) {
                refilling = true;
            }
            if (refilling && bt_service_ring_ms(&mix.ring) >= preroll_ms) {
                refilling = false;
            }
        }

        if (!fed) {
            xSemaphoreTake(dl->lock, portMAX_DELAY);
            bool idle = !any_stream && !dl->slot[0].has_pending && !dl->slot[1].has_pending && !dl->quitting;
            if (idle) {
                dl->task = NULL;
                xSemaphoreGive(dl->done);
            }
            xSemaphoreGive(dl->lock);
            if (idle) {
                /* The downlink no longer refers to this task, so nothing of it is left to hand back. */
                goto teardown;
            }
            continue;
        }
        if (!any_stream) {
            int64_t left_us = next_frame_us - esp_timer_get_time();
            TickType_t ticks = (left_us > 0) ? pdMS_TO_TICKS(left_us / 1000) + 1 : pdMS_TO_TICKS(CATCHUP_MS);
            xSemaphoreTake(dl->signal, ticks);
        }
    }

exit:
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        if (stream[s] != NULL) {
            end_stream(dl, s, &dec[s], &mix, &stream[s], true);
        }
    }
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        if (dl->slot[s].has_pending) {
            release_stream(dl, dl->slot[s].pending.handle);
            dl->slot[s].has_pending = false;
        }
        dl->slot[s].pending_ending = false;
        dl->slot[s].ending = false;
        dl->slot[s].active = NULL;
        dl->slot[s].evict = NULL;
        memset(&dl->slot[s].active_info, 0, sizeof(dl->slot[s].active_info));
    }
    dl->task = NULL;
    xSemaphoreGive(dl->done);
    xSemaphoreGive(dl->lock);

teardown:
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        close_decoder(&dec[s]);
        free(dec[s].pcm);
        free(dec[s].rs);
        free(dec[s].stage);
    }
    free(mix.frame);
    bt_service_ring_free(&mix.ring);
}

esp_err_t bt_service_downlink_init(struct bt_service_audio *audio)
{
    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        bt_service_downlink_t *dl = calloc(1, sizeof(*dl));
        if (dl == NULL) {
            break;
        }
        dl->audio = audio;
        dl->id = id;
        dl->track_id = TRACK_ID_FIRST + id;
        esp_media_track_mngr_cfg_t cfg = {.max_track_num = 1};
        if (esp_media_track_mngr_create(&cfg, &dl->mngr) != ESP_OK) {
            free(dl);
            break;
        }
        if (esp_media_track_mngr_get_provider(dl->mngr, &dl->raw_provider) != ESP_OK) {
            esp_media_track_mngr_destroy(dl->mngr);
            free(dl);
            break;
        }
        dl->reconfig_lock = xSemaphoreCreateMutex();
        dl->read_idle = xSemaphoreCreateBinary();
        dl->lock = xSemaphoreCreateMutex();
        dl->signal = xSemaphoreCreateBinary();
        dl->done = xSemaphoreCreateBinary();
        if (dl->reconfig_lock == NULL || dl->read_idle == NULL
            || dl->lock == NULL || dl->signal == NULL || dl->done == NULL) {
            esp_media_track_mngr_destroy(dl->mngr);
            if (dl->reconfig_lock != NULL) {
                vSemaphoreDelete(dl->reconfig_lock);
            }
            if (dl->read_idle != NULL) {
                vSemaphoreDelete(dl->read_idle);
            }
            if (dl->lock != NULL) {
                vSemaphoreDelete(dl->lock);
            }
            if (dl->signal != NULL) {
                vSemaphoreDelete(dl->signal);
            }
            if (dl->done != NULL) {
                vSemaphoreDelete(dl->done);
            }
            free(dl);
            break;
        }
        audio->downlink[id] = dl;
    }
    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        if (audio->downlink[id] == NULL) {
            ESP_LOGE(TAG, "Init failed: no memory for downlink %u", (unsigned)id);
            bt_service_downlink_deinit(audio);
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void bt_service_downlink_deinit(struct bt_service_audio *audio)
{
    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        bt_service_downlink_t *dl = audio->downlink[id];
        if (dl == NULL) {
            continue;
        }
        audio->downlink[id] = NULL;
        esp_media_track_mngr_destroy(dl->mngr);
        vSemaphoreDelete(dl->reconfig_lock);
        vSemaphoreDelete(dl->read_idle);
        vSemaphoreDelete(dl->lock);
        vSemaphoreDelete(dl->signal);
        vSemaphoreDelete(dl->done);
        free(dl);
    }
}

void bt_service_downlink_start(struct bt_service_audio *audio)
{
    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        bt_service_downlink_t *dl = audio->downlink[id];
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        dl->quitting = false;
        xSemaphoreGive(dl->lock);
    }
}

esp_err_t bt_service_downlink_stop(struct bt_service_audio *audio)
{
    esp_err_t result = ESP_OK;

    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        bt_service_downlink_t *dl = audio->downlink[id];
        if (dl == NULL) {
            continue;
        }
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        dl->quitting = true;
        bool running = (dl->task != NULL);
        xSemaphoreGive(dl->signal);
        xSemaphoreGive(dl->lock);
        if (running && xSemaphoreTake(dl->done, pdMS_TO_TICKS(TASK_JOIN_MS)) != pdTRUE) {
            ESP_LOGE(TAG, "Stream %u: the downlink task did not stop", (unsigned)id);
            result = ESP_ERR_TIMEOUT;
        }
        esp_bt_audio_stream_handle_t release_handles[DL_MAX_STREAMS] = {0};
        xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (dl->slot[s].has_pending) {
                release_handles[s] = dl->slot[s].pending.handle;
                dl->slot[s].has_pending = false;
                dl->slot[s].pending_ending = false;
            }
            dl->slot[s].ending = false;
            dl->slot[s].evict = NULL;
        }
        bool track_open = dl->track_open;
        xSemaphoreGive(dl->lock);
        if (track_open) {
            /* The sink learns through TRACKS_ABORT that its audio ended; the manager itself stays usable. */
            esp_media_track_write_abort(dl->mngr);
            quiesce_readers_begin(dl);
            xSemaphoreTake(dl->lock, portMAX_DELAY);
            if (dl->track_open) {
                esp_media_track_clear_abort(dl->mngr);
                dl->track_open = false;
            }
            xSemaphoreGive(dl->lock);
            quiesce_readers_end(dl);
        }
        xSemaphoreGive(dl->reconfig_lock);
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (release_handles[s] != NULL) {
                release_stream(dl, release_handles[s]);
            }
        }
    }
    return result;
}

static size_t pick_downlink_slot(const bt_service_downlink_t *dl, const bt_service_audio_stream_t *stream)
{
    for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
        bool same = (dl->slot[s].has_pending && dl->slot[s].pending.handle == stream->handle)
                    || dl->slot[s].active == stream->handle;
        if (!same) {
            continue;
        }
        if (s == 0 || is_media_le_front_right(dl, stream)) {
            return s;
        }
        return 0;
    }
    if (is_media_le_front_right(dl, stream)) {
        return 1;
    }
    return 0;
}

void bt_service_downlink_stream_started(struct bt_service_audio *audio, const bt_service_audio_stream_t *stream)
{
    if (!stream->retained) {
        return;
    }
    bt_service_downlink_id_t id = downlink_of(stream);
    if (id == BT_SERVICE_AUDIO_DOWNLINK_MAX) {
        audio->backend->stream_release(stream->handle);
        return;
    }
    bt_service_downlink_t *dl = audio->downlink[id];
    esp_bt_audio_stream_handle_t release[DL_MAX_STREAMS] = {0};

    xSemaphoreTake(dl->lock, portMAX_DELAY);
    if (dl->quitting) {
        release[0] = stream->handle;
    } else {
        size_t s = pick_downlink_slot(dl, stream);
        if (dl->slot[s].has_pending) {
            release[0] = dl->slot[s].pending.handle;
        }
        dl->slot[s].pending = *stream;
        dl->slot[s].has_pending = true;
        dl->slot[s].pending_ending = false;
        dl->slot[s].evict = NULL;
        size_t other = s ^ 1;
        const bt_service_audio_stream_t *other_stream = NULL;
        if (dl->slot[other].has_pending) {
            other_stream = &dl->slot[other].pending;
        } else if (dl->slot[other].active != NULL) {
            other_stream = &dl->slot[other].active_info;
        }
        bool paired = false;
        if (dl->id == BT_SERVICE_AUDIO_DOWNLINK_MEDIA && other_stream != NULL
            && other_stream->handle != stream->handle) {
            paired = (s == 0) ? are_paired_lr(stream, other_stream) : are_paired_lr(other_stream, stream);
        }
        if (paired) {
            dl->slot[other].evict = NULL;
        } else {
            if (dl->slot[other].has_pending) {
                release[1] = dl->slot[other].pending.handle;
                dl->slot[other].has_pending = false;
                dl->slot[other].pending_ending = false;
            }
            if (dl->slot[other].active != NULL) {
                dl->slot[other].evict = dl->slot[other].active;
            }
        }
        if (dl->task == NULL) {
            xSemaphoreTake(dl->done, 0);
            esp_err_t ret = bt_service_task_start(audio->service, ESP_BT_SERVICE_SCHED_TASK_DOWNLINK, downlink_task, dl,
                                                  DEFAULT_STACK_SIZE, DEFAULT_PRIORITY, true, &dl->task);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Stream %u: start the downlink task failed: %s", (unsigned)id, esp_err_to_name(ret));
                dl->slot[s].has_pending = false;
                release[0] = stream->handle;
            }
        }
        xSemaphoreGive(dl->signal);
    }
    xSemaphoreGive(dl->lock);
    for (size_t i = 0; i < DL_MAX_STREAMS; i++) {
        if (release[i] != NULL) {
            audio->backend->stream_release(release[i]);
        }
    }
}

void bt_service_downlink_stream_ended(struct bt_service_audio *audio, esp_bt_audio_stream_handle_t handle)
{
    for (bt_service_downlink_id_t id = 0; id < BT_SERVICE_AUDIO_DOWNLINK_MAX; id++) {
        bt_service_downlink_t *dl = audio->downlink[id];
        xSemaphoreTake(dl->lock, portMAX_DELAY);
        bool followed = false;
        for (size_t s = 0; s < DL_MAX_STREAMS; s++) {
            if (dl->slot[s].has_pending && dl->slot[s].pending.handle == handle) {
                dl->slot[s].pending_ending = true;
                followed = true;
            } else if (dl->slot[s].active == handle) {
                dl->slot[s].ending = true;
                followed = true;
            }
        }
        xSemaphoreGive(dl->lock);
        if (followed) {
            xSemaphoreGive(dl->signal);
        }
    }
}

esp_err_t bt_service_downlink_get_provider(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                           esp_media_provider_t *out_provider)
{
    if (audio == NULL || out_provider == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stream >= BT_SERVICE_AUDIO_DOWNLINK_MAX) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    bt_service_downlink_t *dl = audio->downlink[stream];
    if (dl == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
    quiesce_readers_begin(dl);
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    /* A sink that stopped aborts the track without telling the source, so a link finds it usable again. */
    esp_err_t ret = esp_media_track_clear_abort(dl->mngr);
    if (ret == ESP_OK) {
        /* The track is announced here, so a sink that links before any audio waits instead of polling. */
        ret = prepare_track(dl);
    }
    xSemaphoreGive(dl->lock);
    quiesce_readers_end(dl);
    xSemaphoreGive(dl->reconfig_lock);
    if (ret == ESP_OK) {
        *out_provider = (esp_media_provider_t){.ops = &s_dl_provider_ops, .ctx = dl};
    }
    return ret;
}

esp_err_t bt_service_downlink_set_request(struct bt_service_audio *audio, esp_media_stream_id_t stream,
                                          const esp_media_service_request_t *request)
{
    if (audio == NULL || request == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stream >= BT_SERVICE_AUDIO_DOWNLINK_MAX) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    bt_service_downlink_t *dl = audio->downlink[stream];
    if (dl == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(dl->reconfig_lock, portMAX_DELAY);
    quiesce_readers_begin(dl);
    xSemaphoreTake(dl->lock, portMAX_DELAY);
    esp_err_t ret = esp_media_track_mngr_set_global_cache(dl->mngr, request->need_global_cache,
                                                          request->need_global_cache ? track_cache_bytes(stream) : 0);
    /* The sink may have aborted the track since the last link, so it is announced again. */
    dl->track_open = false;
    atomic_store(&dl->aborted, false);
    if (ret == ESP_OK) {
        ret = prepare_track(dl);
    }
    xSemaphoreGive(dl->lock);
    quiesce_readers_end(dl);
    xSemaphoreGive(dl->reconfig_lock);
    return ret;
}
