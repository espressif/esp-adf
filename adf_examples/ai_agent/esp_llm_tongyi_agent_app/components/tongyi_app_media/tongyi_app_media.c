/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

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
#include "esp_service_scheduler.h"

#include "tongyi_app_media.h"
#include "tongyi_vision.h"

#define TONGYI_APP_MEDIA_STREAM              ESP_MEDIA_DEFAULT_STREAM
#define TONGYI_APP_MEDIA_PLAYER_STREAM_NUM   1
#define TONGYI_APP_MEDIA_AENC_TASK_STACK     (40 * 1024)
#define TONGYI_APP_MEDIA_AFE_FEED_STACK      (8 * 1024)
#define TONGYI_APP_MEDIA_AFE_FETCH_STACK     (12 * 1024)
#define TONGYI_APP_MEDIA_AFE_FEED_CORE       (1)
#define TONGYI_APP_MEDIA_AFE_FEED_PRIO       (15)
#define TONGYI_APP_MEDIA_AFE_FETCH_CORE      (0)
#define TONGYI_APP_MEDIA_AFE_FETCH_PRIO      (16)
#define TONGYI_APP_MEDIA_AENC_CORE           (1)
#define TONGYI_APP_MEDIA_AENC_PRIO           (5)
#define TONGYI_APP_MEDIA_ADC_MIC_GAIN_DB     (32.0f)
#define TONGYI_APP_MEDIA_ADC_REF_GAIN_DB     (20.0f)
#define TONGYI_APP_MEDIA_DAC_CHANNELS        (1)
#define TONGYI_APP_MEDIA_ADC_CH_FALLBACK     (2)

static const char *TAG = "TONGYI_APP_MEDIA";

/**
 * @brief  Private application media graph
 */
struct tongyi_app_media {
    esp_capture_service_t *audio_capture;  /*!< Application-owned audio capture */
    esp_player_service_t  *audio_player;   /*!< Application-owned audio player */
    esp_llm_service_t     *llm;            /*!< Borrowed LLM while the graph is linked */
    bool                   scheduler_on;   /*!< Capture thread scheduler callback installed */
    uint8_t                audio_init;     /*!< Bitmask of initialized board audio resources */
#if CONFIG_TONGYI_APP_MODE_VISION
    tongyi_vision_t       *vision;         /*!< Optional camera / LCD preview / JPEG cache module */
#endif  /* CONFIG_TONGYI_APP_MODE_VISION */
};

static esp_err_t stop_service_if_present(void *svc, const char *name)
{
    if (svc != NULL) {
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(svc));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Stop %s failed: %s", name, esp_err_to_name(ret));
        }
        return ret;
    }
    return ESP_OK;
}

static esp_err_t capture_scheduler_cb(const esp_service_thread_request_t *request,
                                      esp_service_thread_cfg_t *cfg,
                                      void *ctx)
{
    (void)ctx;
    if (request == NULL || cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    static const struct {
        const char *name;
        size_t      stack;
        int         core;
        int         prio;
        bool        is_ext;
    } k_rules[] = {
        { ESP_AUDIO_CAPTURE_TASK_AFE_FEED,  TONGYI_APP_MEDIA_AFE_FEED_STACK,  TONGYI_APP_MEDIA_AFE_FEED_CORE,  TONGYI_APP_MEDIA_AFE_FEED_PRIO,  false },
        { ESP_AUDIO_CAPTURE_TASK_AFE_FETCH, TONGYI_APP_MEDIA_AFE_FETCH_STACK, TONGYI_APP_MEDIA_AFE_FETCH_CORE, TONGYI_APP_MEDIA_AFE_FETCH_PRIO, false },
        { ESP_AUDIO_CAPTURE_TASK_AENC_0,    TONGYI_APP_MEDIA_AENC_TASK_STACK, TONGYI_APP_MEDIA_AENC_CORE,      TONGYI_APP_MEDIA_AENC_PRIO,      true  },
        { ESP_AUDIO_CAPTURE_TASK_AENC_1,    TONGYI_APP_MEDIA_AENC_TASK_STACK, TONGYI_APP_MEDIA_AENC_CORE,      TONGYI_APP_MEDIA_AENC_PRIO,      true  },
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

static esp_err_t resolve_stream_info(const esp_llm_tongyi_cfg_t *tongyi_cfg,
                                     esp_llm_media_stream_t stream,
                                     esp_media_track_info_t *out_info)
{
    if (tongyi_cfg == NULL || out_info == NULL || stream >= ESP_LLM_MEDIA_STREAM_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!tongyi_cfg->service.streams[stream].enabled) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_info = tongyi_cfg->service.streams[stream].info;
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

static void apply_adc_gain(esp_codec_dev_handle_t adc)
{
    if (adc == NULL) {
        ESP_LOGW(TAG, "ADC gain skipped: audio ADC unavailable");
        return;
    }
    if (esp_codec_dev_set_in_gain(adc, TONGYI_APP_MEDIA_ADC_MIC_GAIN_DB) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Set mic gain failed: %.1f dB", TONGYI_APP_MEDIA_ADC_MIC_GAIN_DB);
    } else {
        ESP_LOGI(TAG, "Set mic gain %.1f dB", TONGYI_APP_MEDIA_ADC_MIC_GAIN_DB);
    }
    uint8_t adc_ch = TONGYI_APP_MEDIA_ADC_CH_FALLBACK;
    uint8_t ref_ch = 0;
    bool has_ref = query_adc_ref_channel(&adc_ch, &ref_ch);
    if (adc_ch <= 2) {
        return;
    }
    if (!has_ref) {
        ESP_LOGW(TAG, "AEC ref gain skipped: no RE channel in %u-ch ADC label", (unsigned)adc_ch);
        return;
    }
    if (esp_codec_dev_set_in_channel_gain(adc, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(ref_ch),
                                          TONGYI_APP_MEDIA_ADC_REF_GAIN_DB) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Set AEC ref gain failed on channel %u", (unsigned)ref_ch);
    } else {
        ESP_LOGI(TAG, "Set AEC ref gain %.1f dB on channel %u",
                 TONGYI_APP_MEDIA_ADC_REF_GAIN_DB, (unsigned)ref_ch);
    }
}

static esp_err_t create_audio_capture(const esp_llm_tongyi_cfg_t *tongyi_cfg, tongyi_app_media_t *media)
{
    esp_media_track_info_t track_info = {0};
    ESP_RETURN_ON_ERROR(resolve_stream_info(tongyi_cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP, &track_info),
                        TAG, "Resolve AUDIO_UP failed");

    esp_codec_dev_handle_t adc = codec_dev(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    if (adc != NULL) {
        (void)esp_codec_dev_set_disable_when_closed(adc, false);
    }
    apply_adc_gain(adc);

    esp_audio_capture_service_cfg_t service_cfg = ESP_AUDIO_CAPTURE_SERVICE_CFG_DEFAULT();
    service_cfg.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_create(&service_cfg, &media->audio_capture),
                        TAG, "Create audio capture failed");

    uint32_t ai_mask = tongyi_cfg->service.audio_ai_cfg.feature_mask;
    if (ai_mask != 0) {
        ESP_RETURN_ON_ERROR(esp_capture_service_ai_audio_src_set_feature(media->audio_capture, ai_mask,
                           &tongyi_cfg->service.audio_ai_cfg.feature_cfg),
                           TAG, "Set capture AI features 0x%" PRIx32 " failed", ai_mask);
        ESP_LOGI(TAG, "Set capture AI features 0x%" PRIx32 " before setup", ai_mask);
    }

    esp_audio_capture_service_setup_t setup = {
        .stream_num = 1,
        .fixed_src_sample_rate = track_info.info.audio.sample_rate,
        .streams[0] = {
            .enabled = true,
            .audio_info = track_info.info.audio,
        },
    };
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_apply_setup(media->audio_capture, &setup),
                        TAG, "Configure audio capture failed");
    return ESP_OK;
}

static esp_err_t create_audio_player(const esp_llm_tongyi_cfg_t *tongyi_cfg,
                                     const tongyi_app_media_cfg_t *cfg,
                                     tongyi_app_media_t *media)
{
    esp_media_track_info_t track_info = {0};
    ESP_RETURN_ON_ERROR(resolve_stream_info(tongyi_cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN, &track_info),
                        TAG, "Resolve AUDIO_DN failed");

    esp_audio_player_service_cfg_t service_cfg = ESP_AUDIO_PLAYER_SERVICE_CFG_DEFAULT();
    service_cfg.max_stream_num = TONGYI_APP_MEDIA_PLAYER_STREAM_NUM;
    ESP_RETURN_ON_ERROR(esp_audio_player_service_create(&service_cfg, &media->audio_player),
                        TAG, "Create audio player failed");

    esp_audio_player_service_setup_t setup = ESP_AUDIO_PLAYER_SERVICE_SETUP_DEFAULT();
    setup.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_DAC;
    setup.fixed_out_sample_info.sample_rate = track_info.info.audio.sample_rate;
    setup.fixed_out_sample_info.bits_per_sample = track_info.info.audio.bits_per_sample;
    setup.fixed_out_sample_info.channel = TONGYI_APP_MEDIA_DAC_CHANNELS;
    ESP_RETURN_ON_ERROR(esp_audio_player_service_apply_setup(media->audio_player, &setup),
                        TAG, "Configure audio player failed");

    ESP_RETURN_ON_ERROR(esp_player_service_set_output_volume(media->audio_player, cfg->output_volume),
                        TAG, "Set output volume %u failed", (unsigned)cfg->output_volume);
    return ESP_OK;
}

enum {
    TONGYI_AUDIO_INIT_SDCARD    = 1U << 0,
    TONGYI_AUDIO_INIT_DAC       = 1U << 1,
    TONGYI_AUDIO_INIT_ADC       = 1U << 2,
    TONGYI_AUDIO_INIT_ENC       = 1U << 3,
    TONGYI_AUDIO_INIT_DEC       = 1U << 4,
    TONGYI_AUDIO_INIT_EXTRACTOR = 1U << 5,
};

static esp_err_t init_board_audio(tongyi_app_media_t *media)
{
    if (esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_FS_SDCARD)) {
        esp_err_t sd_ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_FS_SDCARD);
        if (sd_ret == ESP_OK) {
            media->audio_init |= TONGYI_AUDIO_INIT_SDCARD;
        } else {
            ESP_LOGW(TAG, "Init SD card skipped: %s", esp_err_to_name(sd_ret));
        }
    }
    ESP_RETURN_ON_ERROR(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC),
                        TAG, "Init DAC failed");
    media->audio_init |= TONGYI_AUDIO_INIT_DAC;
    ESP_RETURN_ON_ERROR(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC),
                        TAG, "Init ADC failed");
    media->audio_init |= TONGYI_AUDIO_INIT_ADC;
    ESP_RETURN_ON_FALSE(esp_audio_enc_register_default() == ESP_AUDIO_ERR_OK, ESP_FAIL, TAG,
                        "Register audio encoders failed");
    media->audio_init |= TONGYI_AUDIO_INIT_ENC;
    ESP_RETURN_ON_FALSE(esp_audio_dec_register_default() == ESP_AUDIO_ERR_OK, ESP_FAIL, TAG,
                        "Register audio decoders failed");
    media->audio_init |= TONGYI_AUDIO_INIT_DEC;
    ESP_RETURN_ON_FALSE(esp_extractor_register_default() >= 0, ESP_FAIL, TAG, "Register extractors failed");
    media->audio_init |= TONGYI_AUDIO_INIT_EXTRACTOR;
    return ESP_OK;
}

static void deinit_board_audio(tongyi_app_media_t *media)
{
    if (media->audio_init & TONGYI_AUDIO_INIT_EXTRACTOR) {
        esp_extractor_unregister_default();
        media->audio_init &= ~TONGYI_AUDIO_INIT_EXTRACTOR;
    }
    if (media->audio_init & TONGYI_AUDIO_INIT_DEC) {
        esp_audio_dec_unregister_default();
        media->audio_init &= ~TONGYI_AUDIO_INIT_DEC;
    }
    if (media->audio_init & TONGYI_AUDIO_INIT_ENC) {
        esp_audio_enc_unregister_default();
        media->audio_init &= ~TONGYI_AUDIO_INIT_ENC;
    }
    if (media->audio_init & TONGYI_AUDIO_INIT_ADC) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
        media->audio_init &= ~TONGYI_AUDIO_INIT_ADC;
    }
    if (media->audio_init & TONGYI_AUDIO_INIT_DAC) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC);
        media->audio_init &= ~TONGYI_AUDIO_INIT_DAC;
    }
    if (media->audio_init & TONGYI_AUDIO_INIT_SDCARD) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_FS_SDCARD);
        media->audio_init &= ~TONGYI_AUDIO_INIT_SDCARD;
    }
}

static esp_err_t unlink_services(tongyi_app_media_t *media)
{
    if (media->llm == NULL) {
        return ESP_OK;
    }
    esp_err_t dn_ret = esp_media_service_unlink(ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                                ESP_SERVICE_BASE(media->audio_player), TONGYI_APP_MEDIA_STREAM);
    esp_err_t up_ret = esp_media_service_unlink(ESP_SERVICE_BASE(media->audio_capture), TONGYI_APP_MEDIA_STREAM,
                                                ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    if (dn_ret == ESP_OK && up_ret == ESP_OK) {
        media->llm = NULL;
    }
    return dn_ret != ESP_OK ? dn_ret : up_ret;
}

static esp_err_t link_services(tongyi_app_media_t *media)
{
    esp_err_t ret = esp_media_service_link(ESP_SERVICE_BASE(media->audio_capture), TONGYI_APP_MEDIA_STREAM,
                                           ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    if (ret == ESP_OK) {
        ret = esp_media_service_link(ESP_SERVICE_BASE(media->llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                     ESP_SERVICE_BASE(media->audio_player), TONGYI_APP_MEDIA_STREAM);
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Link 'media_graph': capture to LLM to player");
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Link media graph failed: %s", esp_err_to_name(ret));
    (void)unlink_services(media);
    return ret;
}

esp_err_t tongyi_app_media_create(const esp_llm_tongyi_cfg_t *tongyi_cfg,
                                 const tongyi_app_media_cfg_t *cfg,
                                 tongyi_app_media_t **out_media)
{
    if (tongyi_cfg == NULL || cfg == NULL || out_media == NULL || *out_media != NULL ||
        cfg->output_volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }

    tongyi_app_media_t *media = calloc(1, sizeof(*media));
    if (media == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = esp_service_scheduler_set_cb(capture_scheduler_cb, NULL);
    if (ret == ESP_OK) {
        media->scheduler_on = true;
        ret = init_board_audio(media);
    }
    if (ret == ESP_OK) {
        ret = create_audio_capture(tongyi_cfg, media);
    }
    if (ret == ESP_OK) {
        ret = create_audio_player(tongyi_cfg, cfg, media);
    }
#if CONFIG_TONGYI_APP_MODE_VISION
    if (ret == ESP_OK) {
        esp_err_t vision_ret = tongyi_vision_create(&media->vision);
        if (vision_ret != ESP_OK) {
            ESP_LOGW(TAG, "Vision disabled, audio continues: %s", esp_err_to_name(vision_ret));
        }
    }
#endif
    if (ret != ESP_OK) {
        (void)tongyi_app_media_destroy(&media);
        return ret;
    }

    *out_media = media;
    ESP_LOGI(TAG, "Create 'media_graph'");
    return ESP_OK;
}

esp_err_t tongyi_app_media_get_audio_capture(tongyi_app_media_t *media,
                                            esp_capture_service_t **out_capture)
{
    if (media == NULL || out_capture == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (media->audio_capture == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_capture = media->audio_capture;
    return ESP_OK;
}

esp_err_t tongyi_app_media_capture_jpeg(tongyi_app_media_t *media, uint8_t **out_data, size_t *out_size)
{
    if (media == NULL || out_data == NULL || out_size == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_size = 0;
#if !CONFIG_TONGYI_APP_MODE_VISION
    return ESP_ERR_NOT_SUPPORTED;
#else
    return tongyi_vision_capture_jpeg(media->vision, out_data, out_size);
#endif  /* !CONFIG_TONGYI_APP_MODE_VISION */
}

esp_err_t tongyi_app_media_stop(tongyi_app_media_t *media)
{
    if (media == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
#if CONFIG_TONGYI_APP_MODE_VISION
    ret = tongyi_vision_stop(media->vision);
#endif  /* CONFIG_TONGYI_APP_MODE_VISION */
    esp_err_t err = stop_service_if_present(media->audio_capture, "audio capture");
    if (ret == ESP_OK) {
        ret = err;
    }
    /* Release frames held by BLOCK before the LLM waits for its readers. */
    err = stop_service_if_present(media->audio_player, "audio player");
    if (ret == ESP_OK) {
        ret = err;
    }
    err = stop_service_if_present(media->llm, "LLM service");
    if (ret == ESP_OK) {
        ret = err;
    }
    err = unlink_services(media);
    if (ret == ESP_OK) {
        ret = err;
    }
    ESP_LOGI(TAG, "Stop 'media_graph'");
    return ret;
}

esp_err_t tongyi_app_media_start(tongyi_app_media_t *media, esp_llm_service_t *llm)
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
        ret = esp_service_start(ESP_SERVICE_BASE(media->audio_player));
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(media->llm));
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(media->audio_capture));
    }
#if CONFIG_TONGYI_APP_MODE_VISION
    if (ret == ESP_OK) {
        ret = tongyi_vision_start(media->vision);
    }
#endif  /* CONFIG_TONGYI_APP_MODE_VISION */
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Start 'media_graph'");
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Start media graph failed: %s", esp_err_to_name(ret));
    (void)tongyi_app_media_stop(media);
    return ret;
}

esp_err_t tongyi_app_media_destroy(tongyi_app_media_t **media)
{
    if (media == NULL || *media == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    tongyi_app_media_t *ctx = *media;
    esp_err_t stop_ret = tongyi_app_media_stop(ctx);
    if (stop_ret != ESP_OK) {
        return stop_ret;
    }
#if CONFIG_TONGYI_APP_MODE_VISION
    if (ctx->vision != NULL) {
        esp_err_t ret = tongyi_vision_destroy(&ctx->vision);
        if (ctx->vision != NULL) {
            return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
        }
    }
#endif  /* CONFIG_TONGYI_APP_MODE_VISION */

    if (ctx->audio_player != NULL) {
        esp_err_t ret = esp_player_service_destroy(ctx->audio_player);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy audio player failed: %s", esp_err_to_name(ret));
            return ret;
        }
        ctx->audio_player = NULL;
    }
    if (ctx->audio_capture != NULL) {
        esp_err_t ret = esp_capture_service_destroy(ctx->audio_capture);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy audio capture failed: %s", esp_err_to_name(ret));
            return ret;
        }
        ctx->audio_capture = NULL;
    }
    deinit_board_audio(ctx);
    if (ctx->scheduler_on) {
        (void)esp_service_scheduler_set_cb(NULL, NULL);
        ctx->scheduler_on = false;
    }

    free(ctx);
    *media = NULL;
    ESP_LOGI(TAG, "Destroy 'media_graph'");
    return ESP_OK;
}
