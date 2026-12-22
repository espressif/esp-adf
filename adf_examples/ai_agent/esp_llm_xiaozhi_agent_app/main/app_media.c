/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <inttypes.h>
#include <string.h>

#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_audio_capture_service_setup.h"
#include "esp_audio_player_service.h"
#include "esp_audio_player_service_setup.h"
#include "esp_board_manager_includes.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_extractor_defaults.h"
#include "esp_gmf_ai_audio_helper.h"
#include "esp_log.h"
#include "esp_media_service.h"
#include "esp_player_service_playback.h"
#include "esp_player_scheduler.h"
#include "esp_service.h"
#include "esp_service_scheduler.h"

#include "app_media.h"

#define AENC_TASK_STACK  (40 * 1024)
#define AFE_FEED_STACK   (8 * 1024)
#define AFE_FETCH_STACK  (12 * 1024)
#if CONFIG_SOC_CPU_CORES_NUM > 1
#define AFE_FEED_CORE  1
#define AENC_CORE      1
#else
#define AFE_FEED_CORE  0
#define AENC_CORE      0
#endif  /* CONFIG_SOC_CPU_CORES_NUM > 1 */
#define AFE_FEED_PRIO    15
#define AFE_FETCH_CORE   0
#define AFE_FETCH_PRIO   16
#define AENC_PRIO        5
#define DAC_CHANNELS     1
#define ADC_CH_FALLBACK  2

static const char *TAG = "APP_MEDIA";

static void stop_service_if_present(void *svc, const char *name)
{
    if (svc != NULL) {
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(svc));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Stop '%s': %s", name, esp_err_to_name(ret));
        }
    }
}

static esp_err_t media_scheduler_cb(const esp_service_thread_request_t *request,
                                    esp_service_thread_cfg_t *cfg,
                                    void *ctx)
{
    (void)ctx;
    if (request == NULL || cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ESP_SERVICE_SCHEDULER_SERVICE_NAME_IS(request, ESP_AUDIO_PLAYER_SERVICE_DEFAULT_NAME) &&
        ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, ESP_PLAYER_SERVICE_PLAYER_EXTRACTOR_TASK_NAME)) {
        cfg->is_ext = false;
        return ESP_OK;
    }
    static const struct {
        const char *name;
        size_t      stack;
        int         core;
        int         prio;
        bool        is_ext;
    } k_rules[] = {
        { ESP_AUDIO_CAPTURE_TASK_AFE_FEED,  AFE_FEED_STACK,  AFE_FEED_CORE,  AFE_FEED_PRIO,  false },
        { ESP_AUDIO_CAPTURE_TASK_AFE_FETCH, AFE_FETCH_STACK, AFE_FETCH_CORE, AFE_FETCH_PRIO, false },
        { ESP_AUDIO_CAPTURE_TASK_AENC_0,    AENC_TASK_STACK, AENC_CORE,      AENC_PRIO,      true  },
        { ESP_AUDIO_CAPTURE_TASK_AENC_1,    AENC_TASK_STACK, AENC_CORE,      AENC_PRIO,      true  },
    };
    for (size_t i = 0; i < sizeof(k_rules) / sizeof(k_rules[0]); i++) {
        if (ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, k_rules[i].name)) {
            cfg->stack_size = k_rules[i].stack;
            cfg->core_id = k_rules[i].core;
            cfg->priority = k_rules[i].prio;
            cfg->is_ext = k_rules[i].is_ext;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t resolve_stream(const esp_llm_xiaozhi_cfg_t *xz_cfg,
                                esp_llm_media_stream_t stream,
                                esp_media_track_info_t *out_info)
{
    if (xz_cfg == NULL || out_info == NULL || stream >= ESP_LLM_MEDIA_STREAM_COUNT ||
        !xz_cfg->service.streams[stream].enabled) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_info = xz_cfg->service.streams[stream].info;
    return ESP_OK;
}

static esp_codec_dev_handle_t codec_dev(const char *name)
{
    dev_audio_codec_handles_t *dev = NULL;
    if (esp_board_manager_get_device_handle(name, (void **)&dev) != ESP_OK || dev == NULL) {
        return NULL;
    }
    return dev->codec_dev;
}

static bool query_adc_ref_channel(uint8_t *out_total, uint8_t *out_ref_ch)
{
    /* Korvo-2 ES7210 is "FL,FR,RE,NA" ("MMRN": 4ch, R at index 2). get_data_layout()
       before I2S runs times out (0x106). */
    dev_audio_codec_config_t *adc_cfg = NULL;
    if (esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_AUDIO_ADC,
                                            (void **)&adc_cfg) == ESP_OK &&
        adc_cfg != NULL && adc_cfg->codec_adc_cfg.label != NULL) {
        char sr_format[ESP_GMF_AI_AUDIO_SR_FORMAT_MAX_CH + 1] = {0};
        if (esp_gmf_ai_audio_ch_layout_to_sr_format(adc_cfg->codec_adc_cfg.label,
                                                    sr_format, sizeof(sr_format)) == ESP_GMF_ERR_OK) {
            if (out_total != NULL) {
                *out_total = (uint8_t)strlen(sr_format);
            }
            const char *ref = strchr(sr_format, 'R');
            if (ref != NULL) {
                if (out_ref_ch != NULL) {
                    *out_ref_ch = (uint8_t)(ref - sr_format);
                }
                return true;
            }
        } else {
            ESP_LOGW(TAG, "Parse ADC channel label '%s' failed; AEC ref gain skipped",
                     adc_cfg->codec_adc_cfg.label);
        }
    }
    return false;
}

static void apply_adc_gain(void)
{
    esp_codec_dev_handle_t adc = codec_dev(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    if (adc == NULL) {
        ESP_LOGW(TAG, "ADC gain skipped: audio ADC unavailable");
        return;
    }
    if (esp_codec_dev_set_in_gain(adc, APP_MEDIA_MIC_GAIN_DB) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Set mic gain failed: %.1f dB", APP_MEDIA_MIC_GAIN_DB);
    }

    uint8_t adc_ch = ADC_CH_FALLBACK;
    uint8_t label_ref_ch = 0;
    bool has_ref = query_adc_ref_channel(&adc_ch, &label_ref_ch);
    if (APP_MEDIA_REF_CHANNEL == 0xff && adc_ch <= 2) {
        return;
    }
    uint8_t ref_channel = 0;
    if (APP_MEDIA_REF_CHANNEL != 0xff) {
        ref_channel = APP_MEDIA_REF_CHANNEL;
    } else if (has_ref) {
        ref_channel = label_ref_ch;
    } else {
        ESP_LOGW(TAG, "AEC ref gain skipped: no RE channel in %u-ch ADC label", (unsigned)adc_ch);
        return;
    }
    if (ref_channel >= adc_ch) {
        ESP_LOGW(TAG, "Set AEC reference: channel %u exceeds ADC slots %u", ref_channel, adc_ch);
        return;
    }
    if (esp_codec_dev_set_in_channel_gain(adc, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(ref_channel),
                                          APP_MEDIA_REF_GAIN_DB) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Set AEC reference gain failed: codec rejected the value");
    } else {
        ESP_LOGI(TAG, "Set AEC ref gain %.1f dB on channel %u",
                 APP_MEDIA_REF_GAIN_DB, (unsigned)ref_channel);
    }
}

static esp_err_t create_capture(const esp_llm_xiaozhi_cfg_t *xz_cfg, app_media_t *media)
{
    esp_media_track_info_t track = {0};
    ESP_RETURN_ON_ERROR(resolve_stream(xz_cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP, &track),
                        TAG, "Resolve uplink failed");

    esp_codec_dev_handle_t adc = codec_dev(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    if (adc != NULL) {
        (void)esp_codec_dev_set_disable_when_closed(adc, false);
    }

    esp_audio_capture_service_cfg_t service_cfg = ESP_AUDIO_CAPTURE_SERVICE_CFG_DEFAULT();
    service_cfg.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_create(&service_cfg, &media->capture),
                        TAG, "Create audio capture failed");

    uint32_t ai_mask = xz_cfg->service.audio_ai_cfg.feature_mask;
    if (ai_mask != 0) {
        ESP_RETURN_ON_ERROR(esp_capture_service_ai_audio_src_set_feature(media->capture, ai_mask,
                                                                         &xz_cfg->service.audio_ai_cfg.feature_cfg),
                            TAG, "Set capture AI features 0x%" PRIx32 " failed", ai_mask);
    }

    esp_audio_capture_service_setup_t setup = {
        .stream_num = 1,
        .fixed_src_sample_rate = track.info.audio.sample_rate,
        .streams[0] = {
            .enabled = true,
            .audio_info = track.info.audio,
        },
    };
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_apply_setup(media->capture, &setup),
                        TAG, "Configure audio capture failed");
    return ESP_OK;
}

static esp_err_t create_player(const esp_llm_xiaozhi_cfg_t *xz_cfg, app_media_t *media, uint8_t volume)
{
    esp_media_track_info_t track = {0};
    ESP_RETURN_ON_ERROR(resolve_stream(xz_cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN, &track),
                        TAG, "Resolve downlink failed");

    esp_audio_player_service_cfg_t service_cfg = ESP_AUDIO_PLAYER_SERVICE_CFG_DEFAULT();
    service_cfg.max_stream_num = 2;
    ESP_RETURN_ON_ERROR(esp_audio_player_service_create(&service_cfg, &media->player),
                        TAG, "Create audio player failed");

    esp_audio_player_service_setup_t setup = ESP_AUDIO_PLAYER_SERVICE_SETUP_DEFAULT();
    setup.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_DAC;
    setup.fixed_out_sample_info.sample_rate = track.info.audio.sample_rate;
    setup.fixed_out_sample_info.bits_per_sample = track.info.audio.bits_per_sample;
    setup.fixed_out_sample_info.channel = DAC_CHANNELS;
    ESP_RETURN_ON_ERROR(esp_audio_player_service_apply_setup(media->player, &setup),
                        TAG, "Configure audio player failed");

    /* TTS ducks when the prompt plays. The prompt pauses if something more urgent arrives. */
    const esp_player_mix_cfg_t tts_mix = {
        .active_gain = 1.0f,
        .duck_gain = 0.2f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_NOTIFY,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    ESP_RETURN_ON_ERROR(esp_player_service_set_mix_cfg(media->player, APP_MEDIA_TTS_STREAM, &tts_mix),
                        TAG, "Set TTS mix failed");
    const esp_player_mix_cfg_t prompt_mix = {
        .active_gain = 1.0f,
        .duck_gain = 0.0f,
        .transition_ms = 1,
        .priority = ESP_PLAYER_PRIO_URGENT,
        .preempt_mode = ESP_PLAYER_PREEMPT_EXCLUSIVE,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_PAUSE,
    };
    ESP_RETURN_ON_ERROR(esp_player_service_set_mix_cfg(media->player, APP_MEDIA_PROMPT_STREAM, &prompt_mix),
                        TAG, "Set prompt mix failed");
    ESP_RETURN_ON_ERROR(esp_player_service_set_output_volume(media->player, volume),
                        TAG, "Set output volume %u failed", (unsigned)volume);
    return ESP_OK;
}

static esp_err_t init_board_audio(void)
{
    esp_err_t ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init DAC failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init ADC failed: %s", esp_err_to_name(ret));
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        return ret;
    }
    if (esp_audio_enc_register_default() != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Register audio encoders failed");
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        return ESP_FAIL;
    }
    if (esp_audio_dec_register_default() != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Register audio decoders failed");
        esp_audio_enc_unregister_default();
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        return ESP_FAIL;
    }
    /* A positive code means an extractor was already registered. */
    esp_extractor_err_t extractor_ret = esp_extractor_register_default();
    if (extractor_ret < 0) {
        ESP_LOGE(TAG, "Register extractors failed: %d", (int)extractor_ret);
        esp_audio_dec_unregister_default();
        esp_audio_enc_unregister_default();
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void deinit_board_audio(void)
{
    esp_extractor_unregister_default();
    esp_audio_dec_unregister_default();
    esp_audio_enc_unregister_default();
    (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
}

static void unlink_services(app_media_t *media)
{
    if (media->llm == NULL) {
        return;
    }
    (void)esp_media_service_unlink(ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                   ESP_SERVICE_BASE(media->player), APP_MEDIA_TTS_STREAM);
    (void)esp_media_service_unlink(ESP_SERVICE_BASE(media->capture), ESP_MEDIA_DEFAULT_STREAM,
                                   ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    media->llm = NULL;
}

static esp_err_t link_services(app_media_t *media)
{
    esp_err_t ret = esp_media_service_link(ESP_SERVICE_BASE(media->capture), ESP_MEDIA_DEFAULT_STREAM,
                                           ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    if (ret == ESP_OK) {
        ret = esp_media_service_link(ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                     ESP_SERVICE_BASE(media->player), APP_MEDIA_TTS_STREAM);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Link media graph failed: %s", esp_err_to_name(ret));
        unlink_services(media);
        return ret;
    }
    return ESP_OK;
}

static esp_err_t start_player(app_media_t *media)
{
    if (media->player_on) {
        return ESP_OK;
    }
    esp_err_t ret = esp_service_start(ESP_SERVICE_BASE(media->player));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start player failed: %s", esp_err_to_name(ret));
        return ret;
    }
    media->player_on = true;
    return ESP_OK;
}

esp_err_t app_media_open(app_media_t *media, const esp_llm_xiaozhi_cfg_t *xz_cfg, uint8_t volume)
{
    if (media == NULL || xz_cfg == NULL || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (media->capture != NULL || media->player != NULL || media->scheduler_on) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = esp_service_scheduler_set_cb(media_scheduler_cb, NULL);
    if (ret == ESP_OK) {
        media->scheduler_on = true;
        ret = init_board_audio();
        if (ret == ESP_OK) {
            media->board_on = true;
        }
    }
    if (ret == ESP_OK) {
        ret = create_capture(xz_cfg, media);
    }
    if (ret == ESP_OK) {
        ret = create_player(xz_cfg, media, volume);
    }
    if (ret == ESP_OK) {
        ret = start_player(media);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Open media failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t app_media_stop(app_media_t *media)
{
    if (media == NULL) {
        return ESP_OK;
    }
    stop_service_if_present(media->capture, "audio capture");
    /* Release frames held by BLOCK before the LLM waits for its readers. */
    stop_service_if_present(media->player, "audio player");
    media->player_on = false;
    stop_service_if_present(media->llm, "LLM");
    unlink_services(media);
    return ESP_OK;
}

esp_err_t app_media_start(app_media_t *media, esp_llm_service_t *llm)
{
    if (media == NULL || llm == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (media->llm != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    media->llm = llm;
    esp_err_t ret = link_services(media);
    if (ret == ESP_OK) {
        ret = start_player(media);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(media->llm));
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(media->capture));
    }
    if (ret == ESP_OK) {
        apply_adc_gain();
    } else {
        ESP_LOGE(TAG, "Start media graph failed: %s", esp_err_to_name(ret));
        (void)app_media_stop(media);
    }
    return ret;
}

esp_err_t app_media_close(app_media_t *media)
{
    if (media == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    (void)app_media_stop(media);
    if (media->player != NULL) {
        esp_err_t ret = esp_player_service_destroy(media->player);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy audio player failed: %s", esp_err_to_name(ret));
            return ret;
        }
        media->player = NULL;
    }
    if (media->capture != NULL) {
        esp_err_t ret = esp_capture_service_destroy(media->capture);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy audio capture failed: %s", esp_err_to_name(ret));
            return ret;
        }
        media->capture = NULL;
    }
    if (media->board_on) {
        deinit_board_audio();
    }
    if (media->scheduler_on) {
        (void)esp_service_scheduler_set_cb(NULL, NULL);
    }
    memset(media, 0, sizeof(*media));
    return ESP_OK;
}
