/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "sdkconfig.h"

#include "esp_aac_dec.h"
#include "esp_ae_ch_cvt.h"
#include "esp_ae_rate_cvt.h"
#include "esp_audio_simple_dec.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_codec_dev.h"
#include "esp_extractor.h"
#include "esp_g711_dec.h"
#include "esp_gmf_oal_mem.h"
#include "esp_opus_dec.h"

#include "lite_audio_priv.h"

#ifdef CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
#include "dev_audio_codec.h"
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */

#define LITE_RATE_COMPLEXITY       (1U)
#define LITE_DEC_OUT_DEFAULT_SIZE  (4096U)
#define LITE_TONE_POOL_BYTES       (2048U)
#define LITE_MIN(a, b)             ((a) < (b) ? (a) : (b))

/** @brief  Demuxer session state for one local tone file */
struct lite_tone {
    esp_extractor_handle_t  extractor;  /*!< Active audio extractor handle */
    esp_media_audio_info_t  format;     /*!< Audio stream format parsed from header */
    FILE                   *file;       /*!< Open VFS file handle */
    bool                    has_audio;  /*!< True once at least one payload frame was read */
};

/** @brief  Codec-worker decoder, PCM converter, and board DAC output state */
struct lite_playback_ctx {
    esp_codec_dev_handle_t         device;            /*!< Opened board DAC codec device */
    esp_ae_ch_cvt_handle_t         ch_cvt;            /*!< Active channel converter handle */
    esp_ae_rate_cvt_handle_t       rate_cvt;          /*!< Active resampler handle */
    uint32_t                       src_rate;          /*!< Last source PCM sample rate in Hz */
    uint8_t                        src_channels;      /*!< Last source PCM channel count */
    bool                           out_is_tone;       /*!< True when last output came from a tone */
    bool                           out_ended;         /*!< True after last output reached EOS */
    uint32_t                       out_generation;    /*!< Last stream generation written to DAC */
    int16_t                       *bits16;            /*!< Scratch buffer for 24/32-bit -> 16-bit */
    size_t                         bits16_cap;        /*!< Capacity of bits16 in bytes */
    int16_t                       *scratch;           /*!< Scratch buffer for ch_cvt or soft volume */
    size_t                         scratch_cap;       /*!< Capacity of scratch in bytes */
    int16_t                       *resampled;         /*!< Scratch buffer for rate_cvt output */
    size_t                         resampled_cap;     /*!< Capacity of resampled in bytes */
    uint8_t                        hw_volume;         /*!< Last volume pushed to hardware DAC */
    bool                           hw_vol_supported;  /*!< True when DAC accepts set_out_vol */
    esp_audio_simple_dec_handle_t  decoder;           /*!< Shared playback decoder handle */
    esp_media_audio_info_t         dec_format;        /*!< Format configured on active decoder */
    esp_audio_simple_dec_info_t    dec_out_info;      /*!< Cached decoded PCM output format */
    uint8_t                       *dec_out;           /*!< Decoded PCM scratch buffer */
    size_t                         dec_out_size;      /*!< Capacity of dec_out in bytes */
    bool                           dec_use_frame;     /*!< Decoder use_frame_dec mode flag */
    bool                           dec_is_tone;       /*!< True when decoder was last fed by tone */
    bool                           dec_ended;         /*!< True after decoder processed EOS */
    uint32_t                       dec_generation;    /*!< Last stream generation decoded */
};

static const char *const TAG = "LITE_PLAYBACK";

static esp_err_t ae_error(esp_ae_err_t ret, const char *operation)
{
    if (ret == ESP_AE_ERR_OK) {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "%s failed: audio effect error %d", operation, ret);
    switch (ret) {
        case ESP_AE_ERR_MEM_LACK:
            return ESP_ERR_NO_MEM;
        case ESP_AE_ERR_NOT_SUPPORT:
            return ESP_ERR_NOT_SUPPORTED;
        case ESP_AE_ERR_INVALID_PARAMETER:
            return ESP_ERR_INVALID_ARG;
        default:
            return ESP_FAIL;
    }
}

bool lite_playback_codec_supported(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_AUDIO_TYPE_PCM:
        case ESP_AUDIO_TYPE_OPUS:
        case ESP_AUDIO_TYPE_G711A:
        case ESP_AUDIO_TYPE_G711U:
        case ESP_AUDIO_TYPE_AAC:
        case ESP_AUDIO_TYPE_MP3:
        case ESP_AUDIO_TYPE_FLAC:
        case ESP_AUDIO_TYPE_AMRNB:
        case ESP_AUDIO_TYPE_AMRWB:
        case ESP_AUDIO_TYPE_ADPCM:
        case ESP_AUDIO_TYPE_VORBIS:
        case ESP_AUDIO_TYPE_ALAC:
            return true;
        default:
            return false;
    }
}

static bool stream_needs_parser(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_AUDIO_TYPE_AAC:
        case ESP_AUDIO_TYPE_MP3:
        case ESP_AUDIO_TYPE_FLAC:
        case ESP_AUDIO_TYPE_AMRNB:
        case ESP_AUDIO_TYPE_AMRWB:
            return true;
        default:
            return false;
    }
}

static bool polling_active(const esp_lite_audio_service_t *service)
{
    return service->cfg.playback.enable && service->playback.provider.ops != NULL &&
           !atomic_load(&service->playback.tone_playing);
}

static bool playback_still_active(const esp_lite_audio_service_t *service, bool is_tone, uint32_t generation)
{
    return !atomic_load(&service->stopping) &&
           (is_tone || generation == atomic_load(&service->playback.stream_generation));
}

static void decode_close(lite_playback_ctx_t *play)
{
    if (play->decoder != NULL) {
        esp_audio_simple_dec_close(play->decoder);
        play->decoder = NULL;
    }
    play->dec_format = (esp_media_audio_info_t) {0};
    play->dec_out_info = (esp_audio_simple_dec_info_t) {0};
    play->dec_use_frame = false;
    play->dec_is_tone = false;
    play->dec_ended = false;
    play->dec_generation = 0;
}

static esp_err_t ensure_pcm_buf(int16_t **buf, size_t *cap, size_t needed, const char *operation)
{
    if (*cap >= needed) {
        return ESP_OK;
    }
    int16_t *resized = esp_gmf_oal_realloc(*buf, needed);
    if (resized == NULL) {
        ESP_LOGE(TAG, "%s failed: no memory for %u B", operation, (unsigned)needed);
        return ESP_ERR_NO_MEM;
    }
    *buf = resized;
    *cap = needed;
    return ESP_OK;
}

static esp_err_t ensure_converters(lite_playback_ctx_t *play, uint32_t src_rate, uint8_t src_ch, uint32_t dest_rate,
                                   uint8_t dest_ch, bool discontinuity)
{
    bool rate_changed = play->src_rate != src_rate;
    bool ch_changed = play->src_channels != src_ch;

    if (src_ch == dest_ch) {
        if (play->ch_cvt != NULL) {
            esp_ae_ch_cvt_close(play->ch_cvt);
            play->ch_cvt = NULL;
        }
    } else if (play->ch_cvt == NULL || ch_changed || rate_changed) {
        if (play->ch_cvt != NULL) {
            esp_ae_ch_cvt_close(play->ch_cvt);
            play->ch_cvt = NULL;
        }
        esp_ae_ch_cvt_cfg_t cfg = {
            .sample_rate = src_rate,
            .bits_per_sample = ESP_AE_BIT16,
            .src_ch = src_ch,
            .dest_ch = dest_ch,
        };
        esp_err_t ret = ae_error(esp_ae_ch_cvt_open(&cfg, &play->ch_cvt), "Open channel converter");
        if (ret != ESP_OK) {
            play->src_rate = 0;
            play->src_channels = 0;
            return ret;
        }
    }

    if (rate_changed || discontinuity) {
        if (play->rate_cvt != NULL) {
            esp_ae_rate_cvt_close(play->rate_cvt);
            play->rate_cvt = NULL;
        }
        if (src_rate != dest_rate) {
            esp_ae_rate_cvt_cfg_t cfg = {
                .src_rate = src_rate,
                .dest_rate = dest_rate,
                .channel = dest_ch,
                .bits_per_sample = ESP_AE_BIT16,
                .complexity = LITE_RATE_COMPLEXITY,
                .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY,
            };
            esp_err_t ret = ae_error(esp_ae_rate_cvt_open(&cfg, &play->rate_cvt), "Open rate converter");
            if (ret != ESP_OK) {
                play->src_rate = 0;
                play->src_channels = 0;
                return ret;
            }
        }
    }

    play->src_rate = src_rate;
    play->src_channels = src_ch;
    return ESP_OK;
}

static esp_err_t open_dac(esp_lite_audio_service_t *service, lite_playback_ctx_t *play)
{
#ifdef CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    dev_audio_codec_handles_t *device = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, (void **)&device);
    if (ret != ESP_OK || device == NULL || device->codec_dev == NULL) {
        ESP_LOGE(TAG, "Open playback failed: board DAC is unavailable");
        return ret == ESP_OK ? ESP_ERR_INVALID_STATE : ret;
    }
    esp_codec_dev_sample_info_t info = {
        .sample_rate = service->cfg.audio_info.sample_rate,
        .bits_per_sample = 16,
        .channel = service->cfg.audio_info.channel,
    };
    if (esp_codec_dev_open(device->codec_dev, &info) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Open playback failed: DAC format rejected");
        return ESP_FAIL;
    }
    uint8_t volume = (uint8_t)atomic_load(&service->playback.volume);
    int vol_ret = esp_codec_dev_set_out_vol(device->codec_dev, volume);
    if (vol_ret == ESP_CODEC_DEV_OK) {
        play->hw_vol_supported = true;
        play->hw_volume = volume;
    } else if (vol_ret == ESP_CODEC_DEV_NOT_SUPPORT) {
        play->hw_vol_supported = false;
        ESP_LOGD(TAG, "DAC hardware volume unsupported; using software scaling");
    } else {
        (void)esp_codec_dev_close(device->codec_dev);
        ESP_LOGE(TAG, "Open playback failed: DAC volume control rejected");
        return ESP_FAIL;
    }
    int mute_ret = esp_codec_dev_set_out_mute(device->codec_dev, false);
    if (mute_ret != ESP_CODEC_DEV_OK && mute_ret != ESP_CODEC_DEV_NOT_SUPPORT) {
        (void)esp_codec_dev_close(device->codec_dev);
        ESP_LOGE(TAG, "Open playback failed: DAC mute control rejected");
        return ESP_FAIL;
    }
    play->device = device->codec_dev;
    return ESP_OK;
#else
    (void)service;
    (void)play;
    ESP_LOGE(TAG, "Open playback failed: enable board audio codec support");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */
}

esp_err_t lite_playback_open(esp_lite_audio_service_t *service, lite_playback_ctx_t **out_play)
{
    *out_play = NULL;
    if (!service->cfg.playback.enable) {
        return ESP_OK;
    }
    lite_playback_ctx_t *play = esp_gmf_oal_calloc(1, sizeof(*play));
    if (play == NULL) {
        ESP_LOGE(TAG, "Open playback failed: no memory for playback context");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = open_dac(service, play);
    if (ret != ESP_OK) {
        esp_gmf_oal_free(play);
        /* helper already logged */
        return ret;
    }
    *out_play = play;
    return ESP_OK;
}

void lite_playback_close(esp_lite_audio_service_t *service, lite_playback_ctx_t *play)
{
    if (play == NULL) {
        return;
    }
    decode_close(play);
    esp_gmf_oal_free(play->dec_out);
    if (play->ch_cvt != NULL) {
        esp_ae_ch_cvt_close(play->ch_cvt);
    }
    if (play->rate_cvt != NULL) {
        esp_ae_rate_cvt_close(play->rate_cvt);
    }
    if (play->device != NULL && esp_codec_dev_close(play->device) != ESP_CODEC_DEV_OK) {
        lite_fail(service, ESP_FAIL, "Close playback device");
    }
    esp_gmf_oal_free(play->bits16);
    esp_gmf_oal_free(play->scratch);
    esp_gmf_oal_free(play->resampled);
    esp_gmf_oal_free(play);
}

static esp_err_t convert_to_pcm16(lite_playback_ctx_t *play, const void *pcm_bytes, size_t chunk_size,
                                  unsigned bytes_per_sample, const void **out_buf, size_t *out_size)
{
    size_t total_samples = chunk_size / bytes_per_sample;
    size_t needed = total_samples * sizeof(int16_t);
    esp_err_t ret = ensure_pcm_buf(&play->bits16, &play->bits16_cap, needed, "Convert 16-bit PCM");
    if (ret != ESP_OK) {
        return ret;
    }
    size_t high = bytes_per_sample - sizeof(int16_t);
    const uint8_t *pcm = pcm_bytes;
    for (size_t i = 0; i < total_samples; i++) {
        const uint8_t *s = pcm + i * bytes_per_sample + high;
        play->bits16[i] = (int16_t)((unsigned)s[0] | ((unsigned)s[1] << 8));
    }
    *out_buf = play->bits16;
    *out_size = needed;
    return ESP_OK;
}

static esp_err_t convert_channels(lite_playback_ctx_t *play, const void *in_buf, uint32_t samples, uint8_t target_ch,
                                  const void **out_buf, size_t *out_size)
{
    size_t needed = (size_t)samples * target_ch * sizeof(int16_t);
    esp_err_t ret = ensure_pcm_buf(&play->scratch, &play->scratch_cap, needed, "Convert channels");
    if (ret != ESP_OK) {
        return ret;
    }
    ret = ae_error(esp_ae_ch_cvt_process(play->ch_cvt, samples, (esp_ae_sample_t)in_buf, play->scratch),
                   "Convert channels");
    if (ret != ESP_OK) {
        return ret;
    }
    *out_buf = play->scratch;
    *out_size = needed;
    return ESP_OK;
}

static esp_err_t resample_pcm(const esp_lite_audio_service_t *service, lite_playback_ctx_t *play, const void *in_buf,
                              uint32_t samples, uint8_t target_ch, const void **out_buf, size_t *out_size)
{
    uint32_t max_out = 0;
    esp_err_t ret = ae_error(esp_ae_rate_cvt_get_max_out_sample_num(play->rate_cvt, samples, &max_out),
                             "Query resampler output");
    if (ret != ESP_OK) {
        return ret;
    }
    size_t needed = (size_t)max_out * target_ch * sizeof(int16_t);
    if (needed > service->cfg.max_frame_bytes) {
        ESP_LOGE(TAG, "Resample output failed: %u B exceeds max_frame_bytes (%u B)",
                 (unsigned)needed, (unsigned)service->cfg.max_frame_bytes);
        return ESP_ERR_INVALID_SIZE;
    }
    ret = ensure_pcm_buf(&play->resampled, &play->resampled_cap, needed, "Resample output");
    if (ret != ESP_OK) {
        return ret;
    }
    uint32_t out_samples = max_out;
    ret = ae_error(
        esp_ae_rate_cvt_process(play->rate_cvt, (esp_ae_sample_t)in_buf, samples, play->resampled, &out_samples),
        "Resample output");
    if (ret != ESP_OK) {
        return ret;
    }
    *out_buf = play->resampled;
    *out_size = (size_t)out_samples * target_ch * sizeof(int16_t);
    return ESP_OK;
}

static esp_err_t apply_soft_volume(lite_playback_ctx_t *play, const void *orig_buf, const void **cur_buf,
                                   size_t cur_size, uint8_t volume)
{
    int16_t *pcm16 = (int16_t *)*cur_buf;
    if (*cur_buf == orig_buf) {
        esp_err_t ret = ensure_pcm_buf(&play->scratch, &play->scratch_cap, cur_size, "Scale software volume");
        if (ret != ESP_OK) {
            return ret;
        }
        memcpy(play->scratch, orig_buf, cur_size);
        pcm16 = play->scratch;
        *cur_buf = play->scratch;
    }
    size_t out_samples = cur_size / sizeof(int16_t);
    for (size_t i = 0; i < out_samples; i++) {
        pcm16[i] = (int16_t)((int32_t)pcm16[i] * (int32_t)volume / 100);
    }
    return ESP_OK;
}

static esp_err_t write_chunk(const esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                             const esp_media_audio_info_t *format, const void *pcm_bytes, size_t chunk_size,
                             bool *out_device_err)
{
    uint8_t target_ch = service->cfg.audio_info.channel;
    unsigned bytes = format->bits_per_sample / 8;
    uint32_t samples = (uint32_t)(chunk_size / (bytes * format->channel));
    uint8_t volume = (uint8_t)atomic_load(&service->playback.volume);

    if (play->hw_vol_supported && volume != play->hw_volume) {
        if (esp_codec_dev_set_out_vol(play->device, volume) == ESP_CODEC_DEV_OK) {
            play->hw_volume = volume;
        }
    }

    const void *cur_buf = pcm_bytes;
    size_t cur_size = chunk_size;
    esp_err_t ret = ESP_OK;

    if (format->bits_per_sample != 16) {
        ret = convert_to_pcm16(play, pcm_bytes, chunk_size, bytes, &cur_buf, &cur_size);
    }
    if (ret == ESP_OK && play->ch_cvt != NULL) {
        ret = convert_channels(play, cur_buf, samples, target_ch, &cur_buf, &cur_size);
    }
    if (ret == ESP_OK && play->rate_cvt != NULL) {
        ret = resample_pcm(service, play, cur_buf, samples, target_ch, &cur_buf, &cur_size);
    }
    if (ret == ESP_OK && !play->hw_vol_supported && volume < 100 && cur_size > 0) {
        ret = apply_soft_volume(play, pcm_bytes, &cur_buf, cur_size, volume);
    }
    if (ret != ESP_OK || cur_size == 0) {
        return ret;
    }
    if (esp_codec_dev_write(play->device, (void *)cur_buf, (int)cur_size) != ESP_CODEC_DEV_OK) {
        if (out_device_err != NULL) {
            *out_device_err = true;
        }
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t write_pcm(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                           const esp_media_audio_info_t *format, const void *pcm, size_t size, bool eos,
                           bool is_tone, uint32_t generation, bool *out_device_err)
{
    if (play == NULL || play->device == NULL) {
        ESP_LOGE(TAG, "Write output failed: playback output is closed");
        if (out_device_err != NULL) {
            *out_device_err = true;
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (pcm == NULL || format->sample_rate == 0 || format->channel == 0 || format->channel > 2 ||
        (format->bits_per_sample != 16 && format->bits_per_sample != 24 && format->bits_per_sample != 32)) {
        ESP_LOGE(TAG, "Convert output failed: unsupported PCM format");
        return ESP_ERR_NOT_SUPPORTED;
    }
    unsigned frame_bytes = format->channel * (format->bits_per_sample / 8);
    if (size % frame_bytes != 0) {
        ESP_LOGE(TAG, "Convert output failed: unaligned PCM size %u B", (unsigned)size);
        return ESP_ERR_NOT_SUPPORTED;
    }

    bool discontinuity = play->out_is_tone != is_tone || play->out_generation != generation || play->out_ended;
    play->out_is_tone = is_tone;
    play->out_generation = generation;
    play->out_ended = false;

    esp_err_t ret = ensure_converters(play, format->sample_rate, format->channel,
                                      service->cfg.audio_info.sample_rate, service->cfg.audio_info.channel,
                                      discontinuity);
    if (ret != ESP_OK) {
        return ret;
    }

    size_t max_chunk = LITE_PCM_CHUNK - (LITE_PCM_CHUNK % frame_bytes);
    const uint8_t *cursor = pcm;
    for (size_t offset = 0; offset < size;) {
        if (!playback_still_active(service, is_tone, generation)) {
            return ESP_OK;
        }
        size_t chunk = LITE_MIN(size - offset, max_chunk);
        ret = write_chunk(service, play, format, cursor + offset, chunk, out_device_err);
        if (ret != ESP_OK) {
            return ret;
        }
        offset += chunk;
    }
    if (eos) {
        play->out_ended = true;
    }
    return ESP_OK;
}

static bool is_opus_rate(uint32_t sample_rate)
{
    return sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
           sample_rate == 24000 || sample_rate == 48000;
}

static uint32_t opus_decode_rate(const esp_lite_audio_service_t *service, uint32_t source_rate)
{
    uint32_t out_rate = service->cfg.audio_info.sample_rate;
    if (is_opus_rate(out_rate)) {
        return out_rate;
    }
    return is_opus_rate(source_rate) ? source_rate : 48000;
}

static bool dec_format_matches(const esp_media_audio_info_t *a, const esp_media_audio_info_t *b)
{
    return a->codec == b->codec && a->sample_rate == b->sample_rate && a->channel == b->channel &&
           a->bits_per_sample == b->bits_per_sample;
}

static esp_err_t decode_ensure(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                               const esp_media_audio_info_t *format, bool is_tone, uint32_t generation)
{
    if (format->codec == ESP_AUDIO_TYPE_PCM) {
        decode_close(play);
        play->dec_format = *format;
        play->dec_is_tone = is_tone;
        play->dec_generation = generation;
        return ESP_OK;
    }

    esp_media_audio_info_t effective = *format;
    if (effective.codec == ESP_AUDIO_TYPE_OPUS) {
        effective.sample_rate = opus_decode_rate(service, effective.sample_rate);
    }

    bool use_frame_dec = is_tone || !stream_needs_parser(effective.codec);
    bool same_cfg = play->decoder != NULL && dec_format_matches(&play->dec_format, &effective) && play->dec_use_frame == use_frame_dec;
    bool same_run = same_cfg && play->dec_is_tone == is_tone && play->dec_generation == generation && !play->dec_ended;

    if (same_run) {
        return ESP_OK;
    }
    if (same_cfg) {
        if (esp_audio_simple_dec_reset(play->decoder) == ESP_AUDIO_ERR_OK) {
            play->dec_out_info = (esp_audio_simple_dec_info_t) {0};
            play->dec_is_tone = is_tone;
            play->dec_generation = generation;
            play->dec_ended = false;
            return ESP_OK;
        }
    }

    decode_close(play);
    if (!lite_playback_codec_supported(effective.codec)) {
        ESP_LOGE(TAG, "Open decoder failed: unsupported codec 0x%08" PRIx32, effective.codec);
        return ESP_ERR_NOT_SUPPORTED;
    }

    union {
        esp_opus_dec_cfg_t  opus;
        esp_g711_dec_cfg_t  g711;
        esp_aac_dec_cfg_t  aac;
    } sub;
    esp_audio_simple_dec_cfg_t cfg = {
        .dec_type = (esp_audio_simple_dec_type_t)effective.codec,
        .use_frame_dec = use_frame_dec,
    };
    uint32_t sample_rate = effective.sample_rate > 0 ? effective.sample_rate : service->cfg.audio_info.sample_rate;
    uint8_t channel = effective.channel > 0 ? effective.channel : 1;
    uint8_t bits = effective.bits_per_sample > 0 ? effective.bits_per_sample : 16;

    if (effective.codec == ESP_AUDIO_TYPE_OPUS) {
        sub.opus = (esp_opus_dec_cfg_t)ESP_OPUS_DEC_CONFIG_DEFAULT();
        sub.opus.sample_rate = sample_rate;
        sub.opus.channel = channel;
        cfg.dec_cfg = &sub.opus;
        cfg.cfg_size = sizeof(sub.opus);
    } else if (effective.codec == ESP_AUDIO_TYPE_G711A || effective.codec == ESP_AUDIO_TYPE_G711U) {
        sub.g711 = (esp_g711_dec_cfg_t)ESP_G711_DEC_CONFIG_DEFAULT();
        sub.g711.channel = channel;
        cfg.dec_cfg = &sub.g711;
        cfg.cfg_size = sizeof(sub.g711);
    } else if (effective.codec == ESP_AUDIO_TYPE_AAC) {
        sub.aac = (esp_aac_dec_cfg_t) {
            .sample_rate = (int32_t)sample_rate,
            .channel = channel,
            .bits_per_sample = bits,
            .no_adts_header = false,
            .aac_plus_enable = true,
        };
        cfg.dec_cfg = &sub.aac;
        cfg.cfg_size = sizeof(sub.aac);
    }

    if (play->dec_out == NULL) {
        play->dec_out = esp_gmf_oal_malloc(LITE_DEC_OUT_DEFAULT_SIZE);
        if (play->dec_out == NULL) {
            ESP_LOGE(TAG, "Open decoder failed: no memory for decode buffer");
            return ESP_ERR_NO_MEM;
        }
        play->dec_out_size = LITE_DEC_OUT_DEFAULT_SIZE;
    }

    esp_err_t ret = lite_audio_err(esp_audio_simple_dec_open(&cfg, &play->decoder), "Open decoder");
    if (ret != ESP_OK) {
        return ret;
    }
    play->dec_format = effective;
    play->dec_use_frame = use_frame_dec;
    play->dec_is_tone = is_tone;
    play->dec_ended = false;
    play->dec_generation = generation;
    return ESP_OK;
}

static esp_err_t decode_packet(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                               const esp_media_audio_info_t *format, const void *payload, uint32_t size,
                               bool eos, bool is_tone, uint32_t generation, bool *out_device_err)
{
    if (out_device_err != NULL) {
        *out_device_err = false;
    }
    if (size == 0 && (!eos || play->decoder == NULL)) {
        if (eos) {
            play->out_ended = true;
        }
        return ESP_OK;
    }

    esp_err_t ret = decode_ensure(service, play, format, is_tone, generation);
    if (ret != ESP_OK) {
        return ret;
    }
    if (format->codec == ESP_AUDIO_TYPE_PCM) {
        if (size == 0) {
            if (eos) {
                play->out_ended = true;
            }
            return ESP_OK;
        }
        return write_pcm(service, play, format, payload, size, eos, is_tone, generation, out_device_err);
    }

    esp_audio_simple_dec_raw_t raw = {
        .buffer = (uint8_t *)payload,
        .len = size,
        .eos = eos,
        .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
    };

    do {
        if (!playback_still_active(service, is_tone, generation)) {
            return ESP_OK;
        }
        esp_audio_simple_dec_out_t out = {
            .buffer = play->dec_out,
            .len = (uint32_t)play->dec_out_size,
        };
        esp_audio_err_t dec_ret = esp_audio_simple_dec_process(play->decoder, &raw, &out);
        if (dec_ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (out.needed_size == 0 || out.needed_size > service->cfg.max_frame_bytes) {
                ESP_LOGE(TAG, "Decode audio failed: needed %u B exceeds max_frame_bytes (%u B)",
                         (unsigned)out.needed_size, (unsigned)service->cfg.max_frame_bytes);
                return ESP_ERR_INVALID_SIZE;
            }
            uint8_t *resized = esp_gmf_oal_realloc(play->dec_out, out.needed_size);
            if (resized == NULL) {
                ESP_LOGE(TAG, "Decode audio failed: no memory for %u B", (unsigned)out.needed_size);
                return ESP_ERR_NO_MEM;
            }
            play->dec_out = resized;
            play->dec_out_size = out.needed_size;
            continue;
        }
        if (dec_ret != ESP_AUDIO_ERR_OK) {
            return lite_audio_err(dec_ret, "Decode audio");
        }
        if (raw.consumed <= raw.len) {
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        } else {
            raw.len = 0;
        }
        if (out.decoded_size > 0) {
            if (play->dec_out_info.sample_rate == 0) {
                (void)esp_audio_simple_dec_get_info(play->decoder, &play->dec_out_info);
            }
            esp_media_audio_info_t pcm_fmt = play->dec_format;
            pcm_fmt.codec = ESP_AUDIO_TYPE_PCM;
            if (play->dec_out_info.sample_rate > 0 && play->dec_out_info.channel > 0 &&
                play->dec_out_info.bits_per_sample > 0) {
                pcm_fmt.sample_rate = play->dec_out_info.sample_rate;
                pcm_fmt.channel = play->dec_out_info.channel;
                pcm_fmt.bits_per_sample = play->dec_out_info.bits_per_sample;
            }
            ret = write_pcm(service, play, &pcm_fmt, play->dec_out, out.decoded_size, eos && raw.len == 0,
                            is_tone, generation, out_device_err);
            if (ret != ESP_OK) {
                return ret;
            }
        } else if (raw.consumed == 0) {
            break;
        }
    } while (raw.len > 0);

    if (eos) {
        play->dec_ended = true;
        play->out_ended = true;
    }
    return ESP_OK;
}

static esp_err_t refresh_track_format(esp_lite_audio_service_t *service, lite_playback_ctx_t *play)
{
    uint16_t count = 0;
    esp_err_t ret = esp_media_provider_get_track_num(&service->playback.provider, &count);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Refresh track format failed: get_track_num returned %s", esp_err_to_name(ret));
        return ret;
    }
    const esp_media_audio_info_t *expected = &service->cfg.playback.audio_info;
    for (uint16_t i = 0; i < count; i++) {
        esp_media_track_info_t info = {0};
        ret = esp_media_provider_get_track_info(&service->playback.provider, i, &info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Refresh track format failed: get_track_info returned %s", esp_err_to_name(ret));
            return ret;
        }
        if (info.id != service->playback.track_id || info.type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
            continue;
        }
        if (!lite_playback_track_matches(&info.info.audio, expected)) {
            ESP_LOGE(TAG, "Refresh track format failed: unsupported format (codec=0x%08" PRIx32 " rate=%" PRIu32
                          " ch=%u bits=%u)", info.info.audio.codec, info.info.audio.sample_rate,
                     (unsigned)info.info.audio.channel, (unsigned)info.info.audio.bits_per_sample);
            return ESP_ERR_NOT_SUPPORTED;
        }
        service->playback.track_format = info.info.audio;
        if (service->playback.track_format.bits_per_sample == 0) {
            service->playback.track_format.bits_per_sample =
                expected->bits_per_sample != 0 ? expected->bits_per_sample : 16;
        }
        if (!play->dec_is_tone) {
            decode_close(play);
            play->out_ended = true;
        }
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Refresh track format failed: track %u not found", service->playback.track_id);
    return ESP_ERR_NOT_FOUND;
}

static void finish_tone(esp_lite_audio_service_t *service, esp_err_t ret)
{
    atomic_store(&service->playback.tone_req, NULL);
    atomic_store(&service->playback.tone_result, ret);
    xEventGroupSetBits(service->tasks, LITE_TONE_DONE);
}

static void fail_tone_decode(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                             esp_err_t ret, bool device_err)
{
    if (play->dec_is_tone) {
        decode_close(play);
    }
    if (device_err && !atomic_load(&service->stopping)) {
        lite_fail(service, ret, "Play tone");
    }
    finish_tone(service, ret);
}

bool lite_playback_tone_step(esp_lite_audio_service_t *service, lite_playback_ctx_t *play)
{
    lite_tone_t *tone = atomic_load(&service->playback.tone_req);
    if (tone == NULL || play == NULL) {
        return false;
    }

    esp_extractor_frame_info_t frame = {0};
    esp_extractor_err_t ext_ret = esp_extractor_read_frame(tone->extractor, &frame);
    if (ext_ret == ESP_EXTRACTOR_ERR_EOS) {
        if (!tone->has_audio) {
            ESP_LOGE(TAG, "Play tone failed: audio file has no audio");
            finish_tone(service, ESP_ERR_NOT_SUPPORTED);
            return true;
        }
        bool device_err = false;
        esp_err_t ret = decode_packet(service, play, &tone->format, NULL, 0, true, true, 0, &device_err);
        if (ret != ESP_OK) {
            fail_tone_decode(service, play, ret, device_err);
        } else {
            finish_tone(service, ESP_OK);
        }
        return true;
    }
    if (ext_ret != ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "Read tone failed: extractor error %d", ext_ret);
        finish_tone(service, ESP_FAIL);
        return true;
    }

    bool eos = EXTRACTOR_IS_EOS(frame.frame_flag);
    if (frame.frame_size > 0) {
        tone->has_audio = true;
    }
    if (eos && frame.frame_size == 0 && !tone->has_audio) {
        esp_extractor_release_frame(tone->extractor, &frame);
        ESP_LOGE(TAG, "Play tone failed: audio file has no audio");
        finish_tone(service, ESP_ERR_NOT_SUPPORTED);
        return true;
    }

    bool device_err = false;
    esp_err_t ret = decode_packet(service, play, &tone->format, frame.frame_buffer, frame.frame_size,
                                  eos, true, 0, &device_err);
    esp_extractor_release_frame(tone->extractor, &frame);
    if (ret != ESP_OK) {
        fail_tone_decode(service, play, ret, device_err);
    } else if (eos) {
        finish_tone(service, ESP_OK);
    }
    return true;
}

bool lite_playback_stream_step(esp_lite_audio_service_t *service, lite_playback_ctx_t *play,
                               uint32_t timeout_ms, TickType_t *out_wait)
{
    *out_wait = portMAX_DELAY;
    if (!polling_active(service) || play == NULL) {
        return false;
    }

    uint32_t generation = atomic_load(&service->playback.stream_generation);
    esp_media_frame_t frame = {
        .track_id = service->playback.track_id,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
    };
    TickType_t before = xTaskGetTickCount();
    esp_err_t ret = esp_media_provider_acquire_frame(&service->playback.provider, &frame, timeout_ms);
    if (ret == ESP_ERR_TIMEOUT) {
        if (timeout_ms == 0) {
            *out_wait = 0;
        } else {
            TickType_t target = lite_wait_ticks(timeout_ms);
            TickType_t elapsed = xTaskGetTickCount() - before;
            *out_wait = elapsed < target ? (target - elapsed) : 0;
        }
        return false;
    }
    if (ret != ESP_OK) {
        if (!atomic_load(&service->stopping)) {
            if (ret == ESP_ERR_INVALID_STATE) {
                *out_wait = lite_wait_ticks(LITE_IDLE_WAIT_MS);
            } else {
                lite_fail(service, ret, "Acquire playback frame");
            }
        }
        return false;
    }

    esp_err_t decode_ret = ESP_OK;
    bool eos = (frame.flags & ESP_MEDIA_FRAME_FLAG_EOS) != 0;
    bool track_active = !atomic_load(&service->stopping) && frame.track_id == service->playback.track_id && (frame.flags & ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED) == 0;
    if (track_active && (frame.flags & ESP_MEDIA_FRAME_FLAG_TRACK_CHANGED) != 0) {
        decode_ret = refresh_track_format(service, play);
    }
    bool same_generation = (generation == atomic_load(&service->playback.stream_generation));
    bool should_play = track_active && same_generation && atomic_load(&service->playback.stream_enabled) && !atomic_load(&service->playback.tone_playing);
    if (decode_ret == ESP_OK && should_play) {
        if (frame.size > service->cfg.max_frame_bytes) {
            ESP_LOGE(TAG, "Play stream failed: frame size %u B exceeds max_frame_bytes (%u B)",
                     (unsigned)frame.size, (unsigned)service->cfg.max_frame_bytes);
            decode_ret = ESP_ERR_INVALID_SIZE;
        } else {
            decode_ret = decode_packet(service, play, &service->playback.track_format, frame.data,
                                       (uint32_t)frame.size, eos, false, generation, NULL);
        }
    }

    esp_err_t rel_ret = esp_media_provider_release_frame(&service->playback.provider, &frame);
    if (decode_ret != ESP_OK) {
        if (!atomic_load(&service->stopping)) {
            lite_fail(service, decode_ret, "Play stream");
        }
        return true;
    }
    if (rel_ret != ESP_OK) {
        if (!atomic_load(&service->stopping)) {
            lite_fail(service, rel_ret, "Release playback frame");
        }
        return true;
    }

    if (should_play && eos && generation == atomic_load(&service->playback.stream_generation)) {
        lite_emit(service, ESP_LITE_AUDIO_EVENT_STREAM_FINISHED, ESP_OK);
    }
    return true;
}

static int read_file(void *buffer, uint32_t size, void *ctx)
{
    FILE *file = ctx;
    size_t count = fread(buffer, 1, size, file);
    return ferror(file) ? -1 : (int)count;
}

static int seek_file(uint32_t position, void *ctx)
{
    return fseek(ctx, (long)position, SEEK_SET);
}

static uint32_t size_file(void *ctx)
{
    FILE *file = ctx;
    long pos = ftell(file);
    if (pos < 0 || fseek(file, 0, SEEK_END) != 0) {
        return 0;
    }
    long end = ftell(file);
    (void)fseek(file, pos, SEEK_SET);
    return end > 0 ? (uint32_t)end : 0;
}

static esp_audio_type_t map_extractor_codec(esp_extractor_format_t format)
{
    switch (format) {
        case ESP_EXTRACTOR_AUDIO_FORMAT_PCM:
            return ESP_AUDIO_TYPE_PCM;
        case ESP_EXTRACTOR_AUDIO_FORMAT_ADPCM:
            return ESP_AUDIO_TYPE_ADPCM;
        case ESP_EXTRACTOR_AUDIO_FORMAT_AAC:
            return ESP_AUDIO_TYPE_AAC;
        case ESP_EXTRACTOR_AUDIO_FORMAT_MP3:
            return ESP_AUDIO_TYPE_MP3;
        case ESP_EXTRACTOR_AUDIO_FORMAT_VORBIS:
            return ESP_AUDIO_TYPE_VORBIS;
        case ESP_EXTRACTOR_AUDIO_FORMAT_OPUS:
            return ESP_AUDIO_TYPE_OPUS;
        case ESP_EXTRACTOR_AUDIO_FORMAT_FLAC:
            return ESP_AUDIO_TYPE_FLAC;
        case ESP_EXTRACTOR_AUDIO_FORMAT_AMRNB:
            return ESP_AUDIO_TYPE_AMRNB;
        case ESP_EXTRACTOR_AUDIO_FORMAT_AMRWB:
            return ESP_AUDIO_TYPE_AMRWB;
        case ESP_EXTRACTOR_AUDIO_FORMAT_G711A:
            return ESP_AUDIO_TYPE_G711A;
        case ESP_EXTRACTOR_AUDIO_FORMAT_G711U:
            return ESP_AUDIO_TYPE_G711U;
        case ESP_EXTRACTOR_AUDIO_FORMAT_ALAC:
            return ESP_AUDIO_TYPE_ALAC;
        default:
            return ESP_AUDIO_TYPE_UNSUPPORT;
    }
}

static void tone_close(lite_tone_t *tone)
{
    if (tone == NULL) {
        return;
    }
    if (tone->extractor != NULL) {
        esp_extractor_close(tone->extractor);
    }
    if (tone->file != NULL) {
        fclose(tone->file);
    }
    esp_gmf_oal_free(tone);
}

static esp_err_t tone_open(const char *path, size_t max_frame_bytes, lite_tone_t **out_tone)
{
    *out_tone = NULL;
    lite_tone_t *tone = esp_gmf_oal_calloc(1, sizeof(*tone));
    if (tone == NULL) {
        ESP_LOGE(TAG, "Open tone failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    tone->file = fopen(path, "rb");
    if (tone->file == NULL) {
        ESP_LOGE(TAG, "Open tone failed: %s", path);
        tone_close(tone);
        return ESP_ERR_NOT_FOUND;
    }
    esp_extractor_config_t cfg = {
        .type = ESP_EXTRACTOR_TYPE_NONE,
        .extract_mask = ESP_EXTRACT_MASK_AUDIO,
        .out_pool_size = (uint32_t)LITE_MIN(max_frame_bytes, LITE_TONE_POOL_BYTES),
        .in_read_cb = read_file,
        .in_seek_cb = seek_file,
        .in_size_cb = size_file,
        .in_ctx = tone->file,
    };
    esp_extractor_stream_info_t info = {0};
    if (esp_extractor_open(&cfg, &tone->extractor) != ESP_EXTRACTOR_ERR_OK ||
        esp_extractor_parse_stream(tone->extractor) != ESP_EXTRACTOR_ERR_OK ||
        esp_extractor_get_stream_info(tone->extractor, ESP_EXTRACTOR_STREAM_TYPE_AUDIO, 0, &info) !=
            ESP_EXTRACTOR_ERR_OK) {
        ESP_LOGE(TAG, "Open tone failed: unsupported or invalid audio");
        tone_close(tone);
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_audio_type_t codec = map_extractor_codec(info.audio_info.format);
    uint8_t bits = info.audio_info.bits_per_sample;
    bool valid_bits = bits == 0 || bits == 16 || (codec == ESP_AUDIO_TYPE_PCM && (bits == 24 || bits == 32));
    if (codec == ESP_AUDIO_TYPE_UNSUPPORT ||
        info.audio_info.sample_rate == 0 || info.audio_info.channel == 0 || info.audio_info.channel > 2 ||
        !valid_bits) {
        ESP_LOGE(TAG, "Open tone failed: unsupported or invalid audio format");
        tone_close(tone);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (codec == ESP_AUDIO_TYPE_MP3) {
        size_t decoded_bytes = (info.audio_info.sample_rate >= 32000U ? 1152U : 576U) *
                               info.audio_info.channel * sizeof(int16_t);
        if (decoded_bytes > max_frame_bytes) {
            ESP_LOGE(TAG, "Open tone failed: MP3 decoded frame (%u B) exceeds max_frame_bytes (%u B)",
                     (unsigned)decoded_bytes, (unsigned)max_frame_bytes);
            tone_close(tone);
            return ESP_ERR_INVALID_SIZE;
        }
    }
    tone->format = (esp_media_audio_info_t) {
        .codec = codec,
        .sample_rate = info.audio_info.sample_rate,
        .channel = info.audio_info.channel,
        .bits_per_sample = bits != 0 ? bits : 16,
    };
    *out_tone = tone;
    return ESP_OK;
}

static esp_err_t resolve_path(const char *uri, char **out)
{
    *out = NULL;
    if (uri == NULL || uri[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (uri[0] == '/') {
        if (uri[1] == '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        *out = esp_gmf_oal_strdup(uri);
        return *out != NULL ? ESP_OK : ESP_ERR_NO_MEM;
    }
    if (strncasecmp(uri, "file://", 7) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *rest = uri + 7;
    if (rest[0] == '\0' || strpbrk(rest, "?#@:") != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (rest[0] == '/') {
        if (rest[1] == '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        *out = esp_gmf_oal_strdup(rest);
        return *out != NULL ? ESP_OK : ESP_ERR_NO_MEM;
    }
    const char *slash = strchr(rest, '/');
    if (slash == NULL || slash[1] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = strlen(rest) + 2;
    *out = esp_gmf_oal_malloc(len);
    if (*out == NULL) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(*out, len, "/%s", rest);
    return ESP_OK;
}

esp_err_t esp_lite_audio_service_play_tone(esp_lite_audio_service_t *service, const char *uri)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "Play tone failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    char *resolved = NULL;
    esp_err_t ret = resolve_path(uri, &resolved);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Play tone failed: %s", ret == ESP_ERR_NO_MEM ? "no memory" : "invalid path");
        return ret;
    }
    if (!service->cfg.playback.enable) {
        esp_gmf_oal_free(resolved);
        ESP_LOGE(TAG, "Play tone failed: playback disabled");
        return ESP_ERR_INVALID_STATE;
    }

    atomic_fetch_add(&service->playback.tone_waiters, 1);
    if (atomic_load(&service->stopping)) {
        atomic_fetch_sub(&service->playback.tone_waiters, 1);
        esp_gmf_oal_free(resolved);
        ESP_LOGE(TAG, "Play tone failed: service stopped");
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(service->playback.tone_lock, portMAX_DELAY);

    if (atomic_load(&service->stopping)) {
        esp_gmf_oal_free(resolved);
        ESP_LOGW(TAG, "Play tone cancelled: service stopped");
        ret = ESP_ERR_INVALID_STATE;
        goto unlock;
    }

    lite_tone_t *tone = NULL;
    ret = tone_open(resolved, service->cfg.max_frame_bytes, &tone);
    esp_gmf_oal_free(resolved);
    if (ret != ESP_OK) {
        /* helper already logged */
        goto unlock;
    }

    atomic_store(&service->playback.tone_playing, true);
    atomic_fetch_add(&service->playback.stream_generation, 1);
    atomic_store(&service->playback.tone_result, ESP_OK);
    xEventGroupClearBits(service->tasks, LITE_TONE_DONE);
    atomic_store(&service->playback.tone_req, tone);
    lite_codec_wake(service);

    EventBits_t bits =
        xEventGroupWaitBits(service->tasks, LITE_TONE_DONE | LITE_CODEC_DONE, pdFALSE, pdFALSE, portMAX_DELAY);
    atomic_store(&service->playback.tone_req, NULL);
    tone_close(tone);

    esp_err_t play_ret = atomic_load(&service->playback.tone_result);
    bool completed = (bits & LITE_TONE_DONE) != 0;
    if (play_ret != ESP_OK) {
        /* codec worker already logged */
        ret = play_ret;
    } else if (!completed) {
        ESP_LOGW(TAG, "Play tone cancelled: service stopped");
        ret = ESP_ERR_INVALID_STATE;
    }

unlock:
    if (atomic_fetch_sub(&service->playback.tone_waiters, 1) == 1) {
        if (atomic_exchange(&service->playback.tone_playing, false)) {
            lite_codec_wake(service);
        }
    }
    xSemaphoreGive(service->playback.tone_lock);
    return ret;
}
