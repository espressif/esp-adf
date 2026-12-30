/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"

#include "dev_audio_codec.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_capture_defaults.h"

#include "capture_service_err.h"
#include "internal/esp_audio_capture_service_priv.h"
#include "esp_audio_capture_service_setup.h"
#include "esp_audio_capture_scheduler.h"
#include "esp_service.h"
#include "esp_codec_dev.h"
#if CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED
#include "ai_audio/esp_ai_audio_src.h"
#include "esp_gmf_ai_audio_helper.h"
#if CONFIG_ESP_BOARD_PERIPH_I2S_SUPPORT && CONFIG_SOC_I2S_SUPPORTS_TDM
#include "esp_board_periph.h"
#include "periph_i2s.h"
#endif  /* CONFIG_ESP_BOARD_PERIPH_I2S_SUPPORT && CONFIG_SOC_I2S_SUPPORTS_TDM */
#endif  /* CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED */

static const char *TAG = "AUDIO_CAPTURE";
/* Protects s_ctx_list; only held for short list operations, never across blocking calls */
static portMUX_TYPE s_ctx_lock = portMUX_INITIALIZER_UNLOCKED;
static esp_audio_capture_service_ctx_t *s_ctx_list;

#if CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED
static void discover_mic_layout(esp_audio_capture_service_ctx_t *rec, esp_ai_audio_src_cfg_t *cfg)
{
    // A probe open/close can silence the next duplex capture on shared codecs.
    const char *name = rec->cfg.dev_name ? rec->cfg.dev_name : ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
    dev_audio_codec_config_t *adc = NULL;
    if (esp_board_manager_get_device_config(name, (void **)&adc) != ESP_OK) {
        adc = NULL;
    }
    char label[24] = {0};
    if (esp_codec_dev_get_data_layout_label(rec->record_handle, label, sizeof(label)) == ESP_CODEC_DEV_OK &&
        esp_gmf_ai_audio_ch_layout_to_sr_format(label, rec->mic_layout, sizeof(rec->mic_layout)) == ESP_GMF_ERR_OK) {
#if CONFIG_ESP_BOARD_PERIPH_I2S_SUPPORT && CONFIG_SOC_I2S_SUPPORTS_TDM
        // The codec expects the full TDM frame width. AFE sees only the selected slots.
        periph_i2s_config_t *bus = NULL;
        if (adc && adc->i2s_cfg.name && esp_board_periph_get_config(adc->i2s_cfg.name, (void **)&bus) == ESP_OK &&
            bus && bus->mode == I2S_COMM_MODE_TDM) {
            const i2s_tdm_slot_config_t *slots = &bus->i2s_cfg.tdm.slot_cfg;
            if (slots->total_slot > 0 && (size_t)__builtin_popcount(slots->slot_mask) == strlen(rec->mic_layout)) {
                cfg->tdm_slots = slots->total_slot;
                cfg->tdm_mask = slots->slot_mask;
            }
        }
#endif  /* CONFIG_ESP_BOARD_PERIPH_I2S_SUPPORT && CONFIG_SOC_I2S_SUPPORTS_TDM */
        return;
    }
    if (!adc || esp_gmf_ai_audio_ch_layout_to_sr_format(adc->codec_adc_cfg.label, rec->mic_layout,
                                                        sizeof(rec->mic_layout)) != ESP_GMF_ERR_OK) {
        strlcpy(rec->mic_layout, "MR", sizeof(rec->mic_layout));
    } else if (strlen(rec->mic_layout) == 4) {
        // Four-slot board labels are in logical order. The default capture order is 1, 3, 2, 4.
        char second = rec->mic_layout[1];
        rec->mic_layout[1] = rec->mic_layout[2];
        rec->mic_layout[2] = second;
    }
}
#endif  /* CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED */

static esp_err_t init_record_handle(esp_audio_capture_service_ctx_t *rec)
{
    dev_audio_codec_handles_t *codec_handle = NULL;
    const char *dev_name = rec->cfg.dev_name ? rec->cfg.dev_name : ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
    esp_err_t ret = esp_board_manager_get_device_handle(dev_name, (void **)&codec_handle);
    if (ret != ESP_OK || codec_handle == NULL || codec_handle->codec_dev == NULL) {
        /* Normalize board-manager missing-device codes to ESP_ERR_NOT_FOUND. */
        return ESP_ERR_NOT_FOUND;
    }
    rec->record_handle = codec_handle->codec_dev;
    return ESP_OK;
}

static esp_err_t create_sources(esp_audio_capture_service_ctx_t *rec)
{
    esp_err_t ret = init_record_handle(rec);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_capture_audio_dev_src_cfg_t codec_cfg = {
        .record_handle = rec->record_handle,
    };
    rec->codec_src = esp_capture_new_audio_dev_src(&codec_cfg);
    if (rec->codec_src == NULL) {
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED
    const char *service_name = rec->cfg.service_name;
    if (service_name == NULL && rec->capture != NULL) {
        (void)esp_service_get_name(ESP_SERVICE_BASE(rec->capture), &service_name);
    }
    if (service_name == NULL) {
        service_name = ESP_AUDIO_CAPTURE_SERVICE_NAME;
    }
    esp_ai_audio_src_cfg_t ai_cfg = {
        .record_handle = rec->record_handle,
        .mic_layout = rec->mic_layout,
        .pool = rec->cfg.pool,
        .service_name = service_name,
    };
    discover_mic_layout(rec, &ai_cfg);
    rec->ai_aud_src = esp_ai_audio_new_src(&ai_cfg);
    if (rec->ai_aud_src == NULL) {
        return ESP_ERR_NO_MEM;
    }
#endif  /* CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED */
    return ESP_OK;
}

static esp_audio_capture_service_ctx_t *find_ctx_locked(esp_capture_service_t *capture)
{
    for (esp_audio_capture_service_ctx_t *cur = s_ctx_list; cur != NULL; cur = cur->next) {
        if (cur->capture == capture) {
            return cur;
        }
    }
    return NULL;
}

static esp_err_t register_ctx(esp_audio_capture_service_ctx_t *rec)
{
    esp_err_t ret = ESP_OK;
    portENTER_CRITICAL(&s_ctx_lock);
    if (find_ctx_locked(rec->capture) != NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        rec->next = s_ctx_list;
        s_ctx_list = rec;
    }
    portEXIT_CRITICAL(&s_ctx_lock);
    return ret;
}

static void unregister_ctx(esp_audio_capture_service_ctx_t *rec)
{
    portENTER_CRITICAL(&s_ctx_lock);
    esp_audio_capture_service_ctx_t **cur = &s_ctx_list;
    while (*cur != NULL) {
        if (*cur == rec) {
            *cur = rec->next;
            rec->next = NULL;
            break;
        }
        cur = &(*cur)->next;
    }
    portEXIT_CRITICAL(&s_ctx_lock);
}

/* Find the context of @capture and unlink it in one step, so only one caller can own its destruction */
static esp_audio_capture_service_ctx_t *take_ctx(esp_capture_service_t *capture)
{
    esp_audio_capture_service_ctx_t *rec = NULL;
    portENTER_CRITICAL(&s_ctx_lock);
    esp_audio_capture_service_ctx_t **cur = &s_ctx_list;
    while (*cur != NULL) {
        if ((*cur)->capture == capture) {
            rec = *cur;
            *cur = rec->next;
            rec->next = NULL;
            break;
        }
        cur = &(*cur)->next;
    }
    portEXIT_CRITICAL(&s_ctx_lock);
    return rec;
}

static esp_audio_capture_service_ctx_t *find_ctx(esp_capture_service_t *capture)
{
    portENTER_CRITICAL(&s_ctx_lock);
    esp_audio_capture_service_ctx_t *rec = find_ctx_locked(capture);
    portEXIT_CRITICAL(&s_ctx_lock);
    return rec;
}

static esp_err_t create_ctx(esp_capture_service_t *capture,
                            const esp_audio_capture_service_cfg_t *cfg,
                            esp_audio_capture_service_ctx_t **out_ctx)
{
    if (out_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_audio_capture_service_ctx_t *rec = calloc(1, sizeof(*rec));
    if (rec == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (cfg != NULL) {
        rec->cfg = *cfg;
    }
    rec->capture = capture;

    esp_err_t ret = create_sources(rec);
    if (ret != ESP_OK) {
        free(rec->codec_src);
#if CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED
        esp_ai_audio_destroy_src(rec->ai_aud_src);
#endif  /* CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED */
        free(rec);
        return ret;
    }
    *out_ctx = rec;
    return ESP_OK;
}

static void destroy_ctx(esp_audio_capture_service_ctx_t *rec)
{
    if (rec == NULL) {
        return;
    }
    unregister_ctx(rec);
    free(rec->codec_src);
    /* Capture owns open/close; destroy the src object and its cached settings. */
#if CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED
    esp_ai_audio_destroy_src(rec->ai_aud_src);
#endif  /* CONFIG_ESP_AUDIO_CAPTURE_SERVICE_AI_SRC_ENABLED */
    free(rec);
}

esp_audio_capture_service_ctx_t *esp_audio_capture_service_ctx_find(esp_capture_service_t *capture)
{
    return find_ctx(capture);
}

esp_err_t esp_audio_capture_service_attach(esp_capture_service_t *capture,
                                           const esp_audio_capture_service_cfg_t *cfg,
                                           esp_capture_audio_src_if_t **out_src)
{
    if (capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid capture");
    }
    if (find_ctx(capture) != NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_STATE, "Already attached");
    }

    esp_audio_capture_service_ctx_t *rec = NULL;
    esp_err_t ret = create_ctx(capture, cfg, &rec);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Create context failed");
    }
    ret = register_ctx(rec);
    if (ret != ESP_OK) {
        destroy_ctx(rec);
        CAPTURE_SERVICE_RET_FOR(ret, "Already attached");
    }
    if (out_src != NULL) {
        *out_src = esp_audio_capture_service_select_src(capture);
    }
    return ESP_OK;
}

esp_err_t esp_audio_capture_service_detach(esp_capture_service_t *capture)
{
    if (capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid capture");
    }
    esp_audio_capture_service_ctx_t *rec = take_ctx(capture);
    if (rec == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_FOUND, "Context not found");
    }
    destroy_ctx(rec);
    return ESP_OK;
}

esp_capture_audio_src_if_t *esp_audio_capture_service_select_src(esp_capture_service_t *capture)
{
    esp_audio_capture_service_ctx_t *rec = find_ctx(capture);
    if (rec == NULL) {
        return NULL;
    }
    if (rec->ai_features != 0) {
        return rec->ai_aud_src;
    }
    return rec->codec_src;
}

static esp_err_t audio_capture_service_deinit_cb(esp_capture_service_t *capture, void *user_data)
{
    (void)user_data;
    return esp_audio_capture_service_detach(capture);
}

esp_err_t esp_audio_capture_service_create(const esp_audio_capture_service_cfg_t *cfg,
                                           esp_capture_service_t **out_capture)
{
    if (out_capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid output handle");
    }
    esp_capture_service_cfg_t capture_cfg = {
        .name = (cfg != NULL && cfg->service_name != NULL) ? cfg->service_name : ESP_AUDIO_CAPTURE_SERVICE_NAME,
        .max_stream_num = (cfg != NULL && cfg->max_stream_num) ? cfg->max_stream_num : 1,
    };
    esp_capture_service_t *capture = NULL;
    esp_err_t ret = esp_capture_service_create(&capture_cfg, &capture);
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Create capture failed");
    }
    ret = esp_audio_capture_service_attach(capture, cfg, NULL);
    if (ret != ESP_OK) {
        esp_capture_service_destroy(capture);
        CAPTURE_SERVICE_RET_FOR(ret, "Attach capture failed");
    }
    ret = esp_capture_service_set_deinit_cb(capture, audio_capture_service_deinit_cb, NULL);
    if (ret != ESP_OK) {
        esp_audio_capture_service_detach(capture);
        esp_capture_service_destroy(capture);
        CAPTURE_SERVICE_RET_FOR(ret, "Set deinit callback failed");
    }
    *out_capture = capture;
    return ESP_OK;
}
