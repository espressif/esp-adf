/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "esp_aac_enc.h"
#include "esp_adpcm_enc.h"
#include "esp_ae_rate_cvt.h"
#include "esp_amrnb_enc.h"
#include "esp_audio_enc.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_codec_dev.h"
#include "esp_g711_enc.h"
#include "esp_gmf_oal_mem.h"
#include "esp_opus_enc.h"

#include "lite_audio_priv.h"

#ifdef CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
#include "dev_audio_codec.h"
#include "esp_gmf_ai_audio_helper.h"
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */

#ifdef CONFIG_ESP_LITE_AUDIO_WAKEWORD
#include "esp_gmf_element.h"
#include "esp_gmf_obj.h"
#include "esp_gmf_port.h"
#include "esp_gmf_wn.h"
#endif  /* CONFIG_ESP_LITE_AUDIO_WAKEWORD */

static const char *const TAG = "LITE_RECORD";

#define LITE_RECORD_RATE_COMPLEXITY  (1U)

typedef struct lite_frontend lite_frontend_t;

/** @brief  Worker-local state for ADC capture, optional resampling, and optional WakeNet processing */
typedef struct {
    esp_codec_dev_handle_t    device;          /*!< Opened board ADC codec device */
    lite_frontend_t          *frontend;        /*!< Optional WakeNet frontend handle */
    esp_ae_rate_cvt_handle_t  rate_cvt;        /*!< Optional mono resampler when hardware and record rates differ */
    int16_t                  *input;           /*!< Interleaved ADC read buffer */
    int16_t                  *mono;            /*!< Selected mono mic frame (aliases input when 1 ch) */
    int16_t                  *resampled;       /*!< Mono resampler output buffer */
    int16_t                  *pcm_out;         /*!< Mono PCM delivered to WakeNet and record queue */
    size_t                    hw_samples;      /*!< Samples per hardware read frame on one channel */
    uint32_t                  resampled_cap;   /*!< Capacity of resampled in samples */
    size_t                    out_samples;     /*!< Valid mono samples in pcm_out */
    uint8_t                   input_channels;  /*!< Hardware ADC channel count */
    uint8_t                   mic_channel;     /*!< Selected microphone channel index */
} lite_record_ctx_t;

/** @brief  Codec-worker record encoder handle and staging buffers */
struct lite_record_enc {
    esp_audio_enc_handle_t  handle;      /*!< Active audio encoder handle */
    uint8_t                *in_buf;      /*!< Lazily allocated PCM staging buffer for reblocking */
    uint8_t                *out_buf;     /*!< Encoded frame output buffer */
    size_t                  in_size;     /*!< Required encoder input block size in bytes */
    size_t                  in_used;     /*!< Valid bytes currently buffered in in_buf */
    size_t                  out_size;    /*!< Capacity of out_buf in bytes */
    int64_t                 in_pts;      /*!< Start timestamp of buffered partial block */
    uint32_t                generation;  /*!< Last record generation encoded */
};

#ifdef CONFIG_ESP_LITE_AUDIO_WAKEWORD
/** @brief  GMF WakeNet element wrapper owned by lite_record_task */
struct lite_frontend {
    esp_gmf_element_handle_t  element;   /*!< WakeNet GMF element handle */
    srmodel_list_t           *models;    /*!< Loaded SR model list */
    lite_record_ctx_t        *ctx;       /*!< Enclosing record worker context */
    bool                      opened;    /*!< True after process_open succeeds */
    bool                      supplied;  /*!< Prevents re-reading the same frame per step */
};

static esp_gmf_err_io_t wn_acquire(void *arg, esp_gmf_payload_t *load, uint32_t wanted, int timeout)
{
    (void)wanted;
    (void)timeout;
    lite_frontend_t *frontend = arg;
    if (frontend->supplied) {
        return ESP_GMF_IO_TIMEOUT;
    }
    frontend->supplied = true;
    load->buf = (uint8_t *)frontend->ctx->pcm_out;
    load->buf_length = frontend->ctx->out_samples * sizeof(int16_t);
    load->valid_size = load->buf_length;
    load->is_done = false;
    load->needs_free = false;
    return ESP_GMF_IO_OK;
}

static esp_gmf_err_io_t wn_release(void *ctx, esp_gmf_payload_t *load, int timeout)
{
    (void)ctx;
    (void)load;
    (void)timeout;
    return ESP_GMF_IO_OK;
}

static void wn_detect(esp_gmf_element_handle_t element, int32_t trigger_channel, void *ctx)
{
    (void)element;
    (void)trigger_channel;
    lite_emit(ctx, ESP_LITE_AUDIO_EVENT_WAKEUP, ESP_OK);
}

static esp_gmf_err_t wn_event(esp_gmf_event_pkt_t *event, void *ctx)
{
    if (event->type == ESP_GMF_EVT_TYPE_CHANGE_STATE && event->sub == ESP_GMF_EVENT_STATE_ERROR) {
        lite_fail(ctx, ESP_FAIL, "Process WakeNet element");
    }
    return ESP_GMF_ERR_OK;
}

static void frontend_close(lite_record_ctx_t *ctx)
{
    lite_frontend_t *frontend = ctx->frontend;
    if (frontend == NULL) {
        return;
    }
    if (frontend->element != NULL) {
        if (frontend->opened) {
            esp_gmf_element_process_close(frontend->element, NULL);
        }
        esp_gmf_obj_delete(frontend->element);
    }
    if (frontend->models != NULL) {
        esp_srmodel_deinit(frontend->models);
    }
    esp_gmf_oal_free(frontend);
    ctx->frontend = NULL;
}

static esp_err_t frontend_open(esp_lite_audio_service_t *service, lite_record_ctx_t *ctx)
{
    if ((service->cfg.record.afe.mask & ESP_LITE_AUDIO_AFE_WAKEWORD) == 0) {
        return ESP_OK;
    }
    lite_frontend_t *frontend = esp_gmf_oal_calloc(1, sizeof(*frontend));
    if (frontend == NULL) {
        ESP_LOGE(TAG, "Open WakeNet failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    ctx->frontend = frontend;
    frontend->ctx = ctx;
    const char *partition =
        service->cfg.record.afe.wake.model_partition != NULL ? service->cfg.record.afe.wake.model_partition : "model";
    frontend->models = esp_srmodel_init(partition);
    if (frontend->models == NULL) {
        ESP_LOGE(TAG, "Open WakeNet failed: model partition '%s' is unavailable", partition);
        return ESP_ERR_NOT_FOUND;
    }
    esp_gmf_wn_cfg_t cfg = {
        .models = frontend->models,
        .det_mode = DET_MODE_90,
        .input_format = "M",
        .detect_cb = wn_detect,
        .user_ctx = service,
    };
    if (esp_gmf_wn_init(&cfg, &frontend->element) != ESP_GMF_ERR_OK ||
        esp_gmf_element_set_event_func(frontend->element, wn_event, service) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Open WakeNet failed: element init failed");
        return ESP_FAIL;
    }
    esp_gmf_port_config_t in_cfg = {
        .dir = ESP_GMF_PORT_DIR_IN,
        .type = ESP_GMF_PORT_TYPE_BLOCK,
        .ops = {.acquire = wn_acquire, .release = wn_release},
        .ctx = frontend,
    };
    esp_gmf_port_config_t out_cfg = {
        .dir = ESP_GMF_PORT_DIR_OUT,
        .type = ESP_GMF_PORT_TYPE_BYTE,
        .ops = {.release = wn_release},
    };
    esp_gmf_port_handle_t in = NULL;
    esp_gmf_port_handle_t out = NULL;
    if (esp_gmf_port_init(&in_cfg, &in) != ESP_GMF_ERR_OK ||
        esp_gmf_port_init(&out_cfg, &out) != ESP_GMF_ERR_OK) {
        if (in != NULL) {
            esp_gmf_port_deinit(in);
        }
        if (out != NULL) {
            esp_gmf_port_deinit(out);
        }
        ESP_LOGE(TAG, "Open WakeNet failed: no memory for ports");
        return ESP_ERR_NO_MEM;
    }
    if (esp_gmf_element_register_in_port(frontend->element, in) != ESP_GMF_ERR_OK) {
        esp_gmf_port_deinit(in);
        esp_gmf_port_deinit(out);
        ESP_LOGE(TAG, "Open WakeNet failed: input port registration failed");
        return ESP_FAIL;
    }
    if (esp_gmf_element_register_out_port(frontend->element, out) != ESP_GMF_ERR_OK) {
        esp_gmf_port_deinit(out);
        ESP_LOGE(TAG, "Open WakeNet failed: output port registration failed");
        return ESP_FAIL;
    }
    esp_gmf_port_enable_payload_share(in, false);
    esp_gmf_port_enable_payload_share(out, false);
    if (esp_gmf_element_process_open(frontend->element, NULL) != ESP_GMF_JOB_ERR_OK) {
        ESP_LOGE(TAG, "Open WakeNet failed: model initialization failed");
        return ESP_FAIL;
    }
    frontend->opened = true;
    return ESP_OK;
}

static esp_err_t frontend_process(lite_record_ctx_t *ctx)
{
    if (ctx->frontend == NULL) {
        return ESP_OK;
    }
    ctx->frontend->supplied = false;
    esp_gmf_job_err_t ret;
    do {
        ret = esp_gmf_element_process_running(ctx->frontend->element, NULL);
    } while (ret == ESP_GMF_JOB_ERR_TRUNCATE);
    return ret < 0 ? ESP_FAIL : ESP_OK;
}
#else
static void frontend_close(lite_record_ctx_t *ctx)
{
    (void)ctx;
}

static esp_err_t frontend_open(esp_lite_audio_service_t *service, lite_record_ctx_t *ctx)
{
    (void)service;
    (void)ctx;
    return ESP_OK;
}

static esp_err_t frontend_process(lite_record_ctx_t *ctx)
{
    (void)ctx;
    return ESP_OK;
}
#endif  /* CONFIG_ESP_LITE_AUDIO_WAKEWORD */

#ifdef CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
static const char *adc_board_label(void)
{
    dev_audio_codec_config_t *adc_cfg = NULL;
    if (esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&adc_cfg) == ESP_OK &&
        adc_cfg != NULL) {
        return adc_cfg->codec_adc_cfg.label;
    }
    return NULL;
}

static uint8_t parse_mic_layout(const char *label, uint8_t *out_mic)
{
    char sr_format[ESP_GMF_AI_AUDIO_SR_FORMAT_MAX_CH + 1] = {0};
    if (label == NULL ||
        esp_gmf_ai_audio_ch_layout_to_sr_format(label, sr_format, sizeof(sr_format)) != ESP_GMF_ERR_OK) {
        return 0;
    }
    if (out_mic != NULL) {
        const char *mic = strchr(sr_format, 'M');
        *out_mic = mic != NULL ? (uint8_t)(mic - sr_format) : 0;
    }
    return (uint8_t)strlen(sr_format);
}
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */

esp_err_t lite_record_create(esp_lite_audio_service_t *service)
{
    if (!service->cfg.record.enable) {
        return ESP_OK;
    }
    lite_record_t *record = &service->record;
    bool needs_enc = service->cfg.record.audio_info.codec != ESP_AUDIO_TYPE_PCM;
    record->provider_lock = xSemaphoreCreateMutex();
    if (needs_enc) {
        record->pcm = esp_gmf_data_queue_create((int)service->cfg.queue_bytes);
    }
    record->encoded = esp_gmf_data_queue_create((int)service->cfg.queue_bytes);
    if (record->provider_lock == NULL || (needs_enc && record->pcm == NULL) || record->encoded == NULL) {
        ESP_LOGE(TAG, "Create record failed: no memory");
        lite_record_destroy(service);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void lite_record_destroy(esp_lite_audio_service_t *service)
{
    lite_record_t *record = &service->record;
    if (record->pcm != NULL) {
        esp_gmf_data_queue_destroy(record->pcm);
        record->pcm = NULL;
    }
    if (record->encoded != NULL) {
        esp_gmf_data_queue_destroy(record->encoded);
        record->encoded = NULL;
    }
    if (record->provider_lock != NULL) {
        vSemaphoreDelete(record->provider_lock);
        record->provider_lock = NULL;
    }
}

void lite_record_abort(esp_lite_audio_service_t *service)
{
    atomic_store(&service->record.aborted, true);
    int expected = LITE_READER_WAITING;
    if (service->record.encoded != NULL &&
        atomic_compare_exchange_strong(&service->record.reader_state, &expected, LITE_READER_ABORTING)) {
        (void)esp_gmf_data_queue_wakeup(service->record.encoded);
        atomic_store(&service->record.reader_state, LITE_READER_IDLE);
    }
}

static esp_err_t record_ae_err(esp_ae_err_t ret, const char *operation)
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

static esp_err_t open_adc(esp_lite_audio_service_t *service, lite_record_ctx_t *ctx)
{
#ifdef CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    dev_audio_codec_handles_t *device = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&device);
    if (ret != ESP_OK || device == NULL || device->codec_dev == NULL) {
        ESP_LOGE(TAG, "Open record failed: board ADC is unavailable");
        return ret == ESP_OK ? ESP_ERR_INVALID_STATE : ret;
    }
    const char *board_label = adc_board_label();
    uint8_t board_mic = 0;
    uint8_t board_ch = parse_mic_layout(board_label, &board_mic);
    uint32_t hw_rate = service->cfg.audio_info.sample_rate;
    uint32_t rec_rate = service->cfg.record.audio_info.sample_rate;
    ctx->input_channels = board_ch > 0 ? board_ch : 1;
    ctx->hw_samples = hw_rate * service->cfg.record.frame_ms / 1000;
    ctx->input = esp_gmf_oal_calloc(ctx->hw_samples * ctx->input_channels, sizeof(int16_t));
    ctx->mono = ctx->input_channels > 1 ? esp_gmf_oal_calloc(ctx->hw_samples, sizeof(int16_t)) : ctx->input;
    if (ctx->input == NULL || ctx->mono == NULL) {
        ESP_LOGE(TAG, "Open record failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    ctx->pcm_out = ctx->mono;
    ctx->out_samples = ctx->hw_samples;
    if (hw_rate != rec_rate) {
        esp_ae_rate_cvt_cfg_t rate_cfg = {
            .src_rate = hw_rate,
            .dest_rate = rec_rate,
            .channel = 1,
            .bits_per_sample = ESP_AE_BIT16,
            .complexity = LITE_RECORD_RATE_COMPLEXITY,
            .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_MEMORY,
        };
        ret = record_ae_err(esp_ae_rate_cvt_open(&rate_cfg, &ctx->rate_cvt), "Open record rate converter");
        if (ret != ESP_OK) {
            return ret;
        }
        uint32_t max_out = 0;
        ret = record_ae_err(esp_ae_rate_cvt_get_max_out_sample_num(ctx->rate_cvt, (uint32_t)ctx->hw_samples, &max_out),
                            "Query record resampler output");
        if (ret != ESP_OK) {
            return ret;
        }
        if (max_out > 0) {
            ctx->resampled = esp_gmf_oal_calloc(max_out, sizeof(int16_t));
            if (ctx->resampled == NULL) {
                ESP_LOGE(TAG, "Open record failed: no memory for resampler buffer");
                return ESP_ERR_NO_MEM;
            }
            ctx->resampled_cap = max_out;
        }
        ctx->pcm_out = ctx->resampled;
    }
    esp_codec_dev_sample_info_t info = {
        .sample_rate = hw_rate,
        .bits_per_sample = 16,
        .channel = ctx->input_channels,
    };
    if (esp_codec_dev_open(device->codec_dev, &info) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Open record failed: ADC format rejected");
        return ESP_FAIL;
    }
    ctx->device = device->codec_dev;
    if (service->cfg.record.mic_gain_db >= 0) {
        int gain_ret = esp_codec_dev_set_in_gain(ctx->device, service->cfg.record.mic_gain_db);
        if (gain_ret != ESP_CODEC_DEV_OK && gain_ret != ESP_CODEC_DEV_NOT_SUPPORT) {
            ESP_LOGE(TAG, "Set microphone gain failed: codec returned %d", gain_ret);
            return ESP_FAIL;
        }
    }
    char label[32] = {0};
    if (esp_codec_dev_get_data_layout_label(device->codec_dev, label, sizeof(label)) == ESP_CODEC_DEV_OK &&
        label[0] != '\0') {
        uint8_t mic = 0;
        if (parse_mic_layout(label, &mic) > 0 && mic < ctx->input_channels) {
            ctx->mic_channel = mic;
        }
    } else if (board_mic < ctx->input_channels) {
        ctx->mic_channel = board_mic;
    }
    return ESP_OK;
#else
    (void)service;
    (void)ctx;
    ESP_LOGE(TAG, "Open record failed: enable board audio codec support");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */
}

void lite_record_task(void *arg)
{
    esp_lite_audio_service_t *service = arg;
    lite_record_t *record = &service->record;
    lite_record_ctx_t ctx = {0};
    esp_err_t ret = open_adc(service, &ctx);
    if (ret == ESP_OK) {
        ret = frontend_open(service, &ctx);
    }
    if (ret != ESP_OK) {
        lite_fail(service, ret, "Start record");
        xEventGroupSetBits(service->tasks, LITE_RECORD_READY);
        goto cleanup;
    }
    xEventGroupSetBits(service->tasks, LITE_RECORD_READY);

    esp_gmf_data_queue_t *dst_queue = record->pcm != NULL ? record->pcm : record->encoded;
    int64_t pts = esp_timer_get_time();
    size_t read_bytes = ctx.hw_samples * ctx.input_channels * sizeof(int16_t);
    while (!atomic_load(&service->stopping)) {
        int dev_ret = esp_codec_dev_read(ctx.device, ctx.input, (int)read_bytes);
        if (dev_ret != ESP_CODEC_DEV_OK) {
            if (!atomic_load(&service->stopping)) {
                lite_fail(service, ESP_FAIL, "Read record PCM");
            }
            break;
        }
        if (ctx.input_channels > 1) {
            for (size_t i = 0; i < ctx.hw_samples; i++) {
                ctx.mono[i] = ctx.input[i * ctx.input_channels + ctx.mic_channel];
            }
        }
        if (ctx.rate_cvt != NULL) {
            uint32_t out_samples = ctx.resampled_cap;
            ret = record_ae_err(esp_ae_rate_cvt_process(ctx.rate_cvt, (esp_ae_sample_t)ctx.mono,
                                                        (uint32_t)ctx.hw_samples, ctx.resampled, &out_samples),
                                "Resample record PCM");
            if (ret != ESP_OK) {
                lite_fail(service, ret, "Resample record PCM");
                break;
            }
            ctx.pcm_out = ctx.resampled;
            ctx.out_samples = out_samples;
        }
        if (ctx.out_samples == 0) {
            continue;
        }
        if (frontend_process(&ctx) != ESP_OK) {
            lite_fail(service, ESP_FAIL, "Process WakeNet");
            break;
        }
        if (atomic_load(&record->enabled)) {
            lite_packet_t packet = {
                .pts = pts,
                .generation = atomic_load(&record->generation),
                .size = ctx.out_samples * sizeof(int16_t),
            };
            ret = lite_queue_write(dst_queue, &packet, ctx.pcm_out, 0);
            if (ret == ESP_OK) {
                if (record->pcm != NULL) {
                    lite_codec_wake(service);
                }
            } else if (ret != ESP_ERR_TIMEOUT && !atomic_load(&service->stopping)) {
                lite_fail(service, ret, "Queue record PCM");
            }
        }
        pts += (int64_t)ctx.out_samples * 1000000 / service->cfg.record.audio_info.sample_rate;
    }

cleanup:
    frontend_close(&ctx);
    if (ctx.device != NULL && esp_codec_dev_close(ctx.device) != ESP_CODEC_DEV_OK) {
        lite_fail(service, ESP_FAIL, "Close record device");
    }
    if (ctx.rate_cvt != NULL) {
        esp_ae_rate_cvt_close(ctx.rate_cvt);
    }
    esp_gmf_oal_free(ctx.resampled);
    if (ctx.mono != ctx.input) {
        esp_gmf_oal_free(ctx.mono);
    }
    esp_gmf_oal_free(ctx.input);
    lite_task_exit(service, LITE_RECORD_DONE);
}

static esp_opus_enc_frame_duration_t opus_frame_duration(uint16_t frame_ms)
{
    switch (frame_ms) {
        case 5:
            return ESP_OPUS_ENC_FRAME_DURATION_5_MS;
        case 10:
            return ESP_OPUS_ENC_FRAME_DURATION_10_MS;
        case 20:
            return ESP_OPUS_ENC_FRAME_DURATION_20_MS;
        case 40:
            return ESP_OPUS_ENC_FRAME_DURATION_40_MS;
        case 60:
            return ESP_OPUS_ENC_FRAME_DURATION_60_MS;
        case 80:
            return ESP_OPUS_ENC_FRAME_DURATION_80_MS;
        case 100:
            return ESP_OPUS_ENC_FRAME_DURATION_100_MS;
        case 120:
            return ESP_OPUS_ENC_FRAME_DURATION_120_MS;
        default:
            return ESP_OPUS_ENC_FRAME_DURATION_ARG;
    }
}

bool lite_record_codec_supported(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_AUDIO_TYPE_PCM:
        case ESP_AUDIO_TYPE_OPUS:
        case ESP_AUDIO_TYPE_G711A:
        case ESP_AUDIO_TYPE_G711U:
        case ESP_AUDIO_TYPE_AAC:
        case ESP_AUDIO_TYPE_AMRNB:
        case ESP_AUDIO_TYPE_ADPCM:
            return true;
        default:
            return false;
    }
}

bool lite_record_opus_frame_ms_valid(uint16_t frame_ms)
{
    return opus_frame_duration(frame_ms) != ESP_OPUS_ENC_FRAME_DURATION_ARG;
}

void lite_record_enc_close(lite_record_enc_t *enc)
{
    if (enc == NULL) {
        return;
    }
    if (enc->handle != NULL) {
        esp_audio_enc_close(enc->handle);
    }
    esp_gmf_oal_free(enc->in_buf);
    esp_gmf_oal_free(enc->out_buf);
    esp_gmf_oal_free(enc);
}

esp_err_t lite_record_enc_open(esp_lite_audio_service_t *service, lite_record_enc_t **out_enc)
{
    *out_enc = NULL;
    const esp_media_audio_info_t *info = &service->cfg.record.audio_info;
    if (!service->cfg.record.enable || info->codec == ESP_AUDIO_TYPE_PCM) {
        return ESP_OK;
    }

    union {
        esp_opus_enc_config_t  opus;
        esp_g711_enc_config_t  g711;
        esp_aac_enc_config_t  aac;
        esp_amrnb_enc_config_t  amrnb;
        esp_adpcm_enc_config_t  adpcm;
    } sub;
    esp_audio_enc_config_t cfg = {
        .type = (esp_audio_type_t)info->codec,
        .cfg = &sub,
    };

    switch (info->codec) {
        case ESP_AUDIO_TYPE_OPUS: {
            esp_opus_enc_frame_duration_t dur = opus_frame_duration(service->cfg.record.frame_ms);
            if (dur == ESP_OPUS_ENC_FRAME_DURATION_ARG) {
                ESP_LOGE(TAG, "Open encoder failed: unsupported Opus frame duration %u ms",
                         (unsigned)service->cfg.record.frame_ms);
                return ESP_ERR_INVALID_ARG;
            }
            sub.opus = (esp_opus_enc_config_t)ESP_OPUS_ENC_CONFIG_DEFAULT();
            sub.opus.sample_rate = (int)info->sample_rate;
            sub.opus.channel = info->channel;
            sub.opus.bits_per_sample = info->bits_per_sample;
            sub.opus.bitrate = info->bitrate > 0 ? (int)info->bitrate : 64000;
            sub.opus.frame_duration = dur;
            cfg.cfg_sz = sizeof(sub.opus);
            break;
        }
        case ESP_AUDIO_TYPE_G711A:
        case ESP_AUDIO_TYPE_G711U:
            sub.g711 = (esp_g711_enc_config_t)ESP_G711_ENC_CONFIG_DEFAULT();
            sub.g711.sample_rate = (int)info->sample_rate;
            sub.g711.channel = info->channel;
            sub.g711.bits_per_sample = info->bits_per_sample;
            sub.g711.frame_duration = service->cfg.record.frame_ms;
            cfg.cfg_sz = sizeof(sub.g711);
            break;
        case ESP_AUDIO_TYPE_AAC:
            sub.aac = (esp_aac_enc_config_t)ESP_AAC_ENC_CONFIG_DEFAULT();
            sub.aac.sample_rate = (int)info->sample_rate;
            sub.aac.channel = info->channel;
            sub.aac.bits_per_sample = info->bits_per_sample;
            sub.aac.bitrate = info->bitrate > 0 ? (int)info->bitrate : 90000;
            sub.aac.adts_used = true;
            cfg.cfg_sz = sizeof(sub.aac);
            break;
        case ESP_AUDIO_TYPE_AMRNB:
            sub.amrnb = (esp_amrnb_enc_config_t) {
                .sample_rate = (int)info->sample_rate,
                .channel = info->channel,
                .bits_per_sample = info->bits_per_sample,
                .bitrate_mode = info->bitrate > 0 ? (esp_amrnb_enc_bitrate_t)info->bitrate
                                                  : ESP_AMRNB_ENC_BITRATE_MR122,
            };
            cfg.cfg_sz = sizeof(sub.amrnb);
            break;
        case ESP_AUDIO_TYPE_ADPCM:
            sub.adpcm = (esp_adpcm_enc_config_t)ESP_ADPCM_ENC_CONFIG_DEFAULT();
            sub.adpcm.sample_rate = (int)info->sample_rate;
            sub.adpcm.channel = info->channel;
            sub.adpcm.bits_per_sample = info->bits_per_sample;
            cfg.cfg_sz = sizeof(sub.adpcm);
            break;
        default:
            ESP_LOGE(TAG, "Open encoder failed: unsupported codec 0x%08" PRIx32, info->codec);
            return ESP_ERR_NOT_SUPPORTED;
    }

    lite_record_enc_t *enc = esp_gmf_oal_calloc(1, sizeof(*enc));
    if (enc == NULL) {
        ESP_LOGE(TAG, "Open encoder failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = lite_audio_err(esp_audio_enc_open(&cfg, &enc->handle), "Open encoder");
    if (ret != ESP_OK) {
        lite_record_enc_close(enc);
        return ret;
    }
    int in_sz = 0;
    int out_sz = 0;
    ret = lite_audio_err(esp_audio_enc_get_frame_size(enc->handle, &in_sz, &out_sz), "Query encoder frame size");
    if (ret != ESP_OK || in_sz <= 0 || out_sz <= 0) {
        lite_record_enc_close(enc);
        return ret != ESP_OK ? ret : ESP_FAIL;
    }
    enc->in_size = (size_t)in_sz;
    enc->out_size = (size_t)out_sz;
    enc->out_buf = esp_gmf_oal_malloc(enc->out_size);
    if (enc->out_buf == NULL) {
        lite_record_enc_close(enc);
        ESP_LOGE(TAG, "Open encoder failed: no memory for output buffer");
        return ESP_ERR_NO_MEM;
    }
    enc->generation = atomic_load(&service->record.generation);
    *out_enc = enc;
    return ESP_OK;
}

static esp_err_t encode_block(esp_lite_audio_service_t *service, lite_record_enc_t *enc, const void *pcm, int64_t pts,
                              uint32_t generation)
{
    esp_audio_enc_in_frame_t in = {
        .buffer = (uint8_t *)pcm,
        .len = (uint32_t)enc->in_size,
    };
    esp_audio_enc_out_frame_t out = {
        .buffer = enc->out_buf,
        .len = (uint32_t)enc->out_size,
    };
    esp_err_t ret = lite_audio_err(esp_audio_enc_process(enc->handle, &in, &out), "Encode record frame");
    if (ret != ESP_OK) {
        return ret;
    }
    if (out.encoded_bytes == 0 || !atomic_load(&service->record.enabled) ||
        generation != atomic_load(&service->record.generation)) {
        return ESP_OK;
    }
    lite_packet_t encoded = {
        .pts = pts,
        .generation = generation,
        .size = out.encoded_bytes,
    };
    ret = lite_queue_write(service->record.encoded, &encoded, enc->out_buf, 0);
    return ret == ESP_ERR_TIMEOUT ? ESP_OK : ret;
}

bool lite_record_enc_step(esp_lite_audio_service_t *service, lite_record_enc_t *enc)
{
    lite_record_t *record = &service->record;
    if (enc == NULL || record->pcm == NULL) {
        return false;
    }

    lite_packet_t *packet = NULL;
    esp_err_t qret = lite_queue_read(record->pcm, &packet, 0);
    if (qret != ESP_OK) {
        if (qret == ESP_FAIL) {
            lite_fail(service, ESP_FAIL, "Decode record queue packet");
        }
        return false;
    }

    if (!atomic_load(&record->enabled) || packet->generation != atomic_load(&record->generation)) {
        esp_gmf_data_queue_release_read(record->pcm);
        return true;
    }

    if (enc->generation != packet->generation) {
        enc->in_used = 0;
        enc->generation = packet->generation;
        (void)esp_audio_enc_reset(enc->handle);
    }

    const uint8_t *src = (const uint8_t *)(packet + 1);
    size_t remaining = packet->size;
    int64_t pts = packet->pts;
    uint32_t generation = packet->generation;
    uint32_t sample_rate = service->cfg.record.audio_info.sample_rate;
    esp_err_t ret = ESP_OK;

    while (remaining > 0 && ret == ESP_OK) {
        if (enc->in_used == 0 && remaining >= enc->in_size) {
            ret = encode_block(service, enc, src, pts, generation);
            src += enc->in_size;
            remaining -= enc->in_size;
            pts += (int64_t)(enc->in_size / sizeof(int16_t)) * 1000000 / sample_rate;
            continue;
        }
        if (enc->in_buf == NULL) {
            enc->in_buf = esp_gmf_oal_malloc(enc->in_size);
            if (enc->in_buf == NULL) {
                ESP_LOGE(TAG, "Encode record failed: no memory for staging buffer");
                ret = ESP_ERR_NO_MEM;
                break;
            }
        }
        if (enc->in_used == 0) {
            enc->in_pts = pts;
        }
        size_t take = enc->in_size - enc->in_used;
        if (take > remaining) {
            take = remaining;
        }
        memcpy(enc->in_buf + enc->in_used, src, take);
        enc->in_used += take;
        src += take;
        remaining -= take;
        pts += (int64_t)(take / sizeof(int16_t)) * 1000000 / sample_rate;
        if (enc->in_used == enc->in_size) {
            ret = encode_block(service, enc, enc->in_buf, enc->in_pts, generation);
            enc->in_used = 0;
        }
    }

    esp_gmf_data_queue_release_read(record->pcm);
    if (ret != ESP_OK && !atomic_load(&service->stopping)) {
        lite_fail(service, ret, "Encode record");
    }
    return true;
}

static esp_err_t provider_track_num(void *ctx, uint16_t *count)
{
    (void)ctx;
    *count = 1;
    return ESP_OK;
}

static esp_err_t provider_track_info(void *ctx, uint16_t index, esp_media_track_info_t *info)
{
    esp_lite_audio_service_t *service = ctx;
    if (index != 0) {
        ESP_LOGE(TAG, "Get record track info failed: invalid track index %u", (unsigned)index);
        return ESP_ERR_INVALID_ARG;
    }
    *info = (esp_media_track_info_t) {
        .id = 0,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = service->cfg.record.audio_info,
    };
    return ESP_OK;
}

static esp_err_t provider_acquire(void *ctx, esp_media_frame_t *frame, uint32_t timeout_ms)
{
    esp_lite_audio_service_t *service = ctx;
    lite_record_t *record = &service->record;
    if (frame->track_id != 0 ||
        (frame->type != ESP_MEDIA_TRACK_TYPE_UNKNOWN && frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO)) {
        ESP_LOGE(TAG, "Acquire record frame failed: invalid track %u or type %d", frame->track_id, frame->type);
        return ESP_ERR_INVALID_ARG;
    }
    TickType_t started = xTaskGetTickCount();
    TickType_t ticks = timeout_ms == UINT32_MAX ? portMAX_DELAY : lite_wait_ticks(timeout_ms);
    if (xSemaphoreTake(record->provider_lock, ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (record->borrowed != NULL) {
        xSemaphoreGive(record->provider_lock);
        ESP_LOGE(TAG, "Acquire record frame failed: previous frame not released");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = ESP_ERR_TIMEOUT;
    for (;;) {
        int expected = LITE_READER_IDLE;
        if (atomic_load(&record->aborted) ||
            !atomic_compare_exchange_strong(&record->reader_state, &expected, LITE_READER_WAITING)) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        if (atomic_load(&record->aborted)) {
            expected = LITE_READER_WAITING;
            (void)atomic_compare_exchange_strong(&record->reader_state, &expected, LITE_READER_IDLE);
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        uint32_t wait_ms = ESP_GMF_DATA_QUEUE_WAIT_FOREVER;
        if (timeout_ms != UINT32_MAX) {
            uint32_t elapsed_ms = (uint32_t)(xTaskGetTickCount() - started) * portTICK_PERIOD_MS;
            wait_ms = elapsed_ms >= timeout_ms ? 0 : timeout_ms - elapsed_ms;
        }
        lite_packet_t *packet = NULL;
        esp_err_t ret = lite_queue_read(record->encoded, &packet, wait_ms);
        expected = LITE_READER_WAITING;
        bool aborted = !atomic_compare_exchange_strong(&record->reader_state, &expected, LITE_READER_IDLE);
        if (ret == ESP_OK) {
            if (!aborted && !atomic_load(&record->aborted) &&
                atomic_load(&record->enabled) && packet->generation == atomic_load(&record->generation)) {
                record->borrowed = packet;
                *frame = (esp_media_frame_t) {
                    .track_id = 0,
                    .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
                    .data = packet + 1,
                    .size = packet->size,
                    .pts = packet->pts,
                    .dts = packet->pts,
                    .user_data = packet,
                };
                result = ESP_OK;
                break;
            }
            esp_gmf_data_queue_release_read(record->encoded);
            if (aborted || atomic_load(&record->aborted)) {
                result = ESP_ERR_INVALID_STATE;
                break;
            }
            continue;
        }
        if (aborted) {
            result = ESP_ERR_INVALID_STATE;
        } else if (ret != ESP_ERR_TIMEOUT) {
            result = ret;
        }
        break;
    }
    xSemaphoreGive(record->provider_lock);
    return result;
}

static esp_err_t provider_release(void *ctx, esp_media_frame_t *frame)
{
    esp_lite_audio_service_t *service = ctx;
    lite_record_t *record = &service->record;
    xSemaphoreTake(record->provider_lock, portMAX_DELAY);
    if (record->borrowed == NULL || frame->user_data != record->borrowed || frame->data != record->borrowed + 1) {
        xSemaphoreGive(record->provider_lock);
        ESP_LOGE(TAG, "Release record frame failed: frame mismatch or none borrowed");
        return ESP_ERR_INVALID_ARG;
    }
    int ret = esp_gmf_data_queue_release_read(record->encoded);
    record->borrowed = NULL;
    *frame = (esp_media_frame_t) {0};
    xSemaphoreGive(record->provider_lock);
    return ret == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t provider_abort(void *ctx)
{
    lite_record_abort(ctx);
    return ESP_OK;
}

const esp_media_provider_ops_t lite_record_provider_ops = {
    .get_track_num  = provider_track_num,
    .get_track_info = provider_track_info,
    .acquire_frame  = provider_acquire,
    .release_frame  = provider_release,
    .abort          = provider_abort,
};
