/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>
#include <stdatomic.h>

#include "esp_log.h"

#include "esp_llm_service_internal.h"

static const char *TAG = "ESP_LLM_AUDIO_AI";

struct esp_llm_audio_ai {
    esp_llm_service_t      *service;
    esp_capture_service_t  *capture;
    esp_llm_audio_ai_cfg_t  cfg;
    uint32_t                attached_cbs;
    bool                    features_set;
};

static bool capture_is_running(esp_capture_service_t *capture)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    return capture != NULL &&
           esp_service_get_state(ESP_SERVICE_BASE(capture), &state) == ESP_OK &&
           state == ESP_SERVICE_STATE_RUNNING;
}

static void emit_event(esp_llm_audio_ai_t *helper, esp_llm_event_common_id_t id,
                       const char *name, const void *payload, size_t payload_len)
{
    esp_llm_event_t event = {
        .common_id = id,
        .backend_event_name = (id == ESP_LLM_EVENT_NONE) ? name : NULL,
        .payload_type = ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY,
        .role = ESP_LLM_ROLE_USER,
        .last_payload = true,
        .payload = payload,
        .payload_len = payload_len,
    };
    esp_err_t ret = esp_llm_event_dispatch(helper->service, &event);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Dispatch AI audio event failed: %s", esp_err_to_name(ret));
    }
}

static void vad_callback(int state, void *ctx)
{
    emit_event((esp_llm_audio_ai_t *)ctx, ESP_LLM_EVENT_VAD,
               "VAD", &state, sizeof(state));
}

static void wakeup_callback(int state, int trigger_channel, void *ctx)
{
    esp_llm_audio_ai_t *helper = (esp_llm_audio_ai_t *)ctx;
    esp_llm_wakeup_info_t info = {
        .state = state,
        .trigger_ch = trigger_channel,
    };
    emit_event(helper, ESP_LLM_EVENT_WAKEUP, state ? "WAKEUP" : "WAKEUP_END",
               &info, sizeof(info));
    if (state != 0 && atomic_load(&helper->service->wakeup_cancel_response)) {
        esp_err_t ret = esp_llm_service_cancel_response(helper->service);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Wake-up response cancellation failed: %s", esp_err_to_name(ret));
        }
    }
}

static void doa_callback(float doa_result, void *ctx)
{
    emit_event((esp_llm_audio_ai_t *)ctx, ESP_LLM_EVENT_NONE,
               "DOA", &doa_result, sizeof(doa_result));
}

static esp_err_t attach_callbacks(esp_llm_audio_ai_t *helper)
{
    uint32_t mask = helper->cfg.feature_mask;
    if ((mask & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD) != 0) {
        esp_err_t ret = esp_capture_service_ai_audio_src_set_vad_cb(helper->capture, vad_callback, helper);
        if (ret != ESP_OK) {
            return ret;
        }
        helper->attached_cbs |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD;
    }
    if ((mask & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN) != 0) {
        esp_err_t ret = esp_capture_service_ai_audio_src_set_wn_cb(helper->capture, wakeup_callback, helper);
        if (ret != ESP_OK) {
            return ret;
        }
        helper->attached_cbs |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN;
    }
    if ((mask & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA) != 0) {
        esp_err_t ret = esp_capture_service_ai_audio_src_set_doa_cb(helper->capture, doa_callback, helper);
        if (ret != ESP_OK) {
            return ret;
        }
        helper->attached_cbs |= ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA;
    }
    return ESP_OK;
}

static esp_err_t detach_helper(esp_llm_audio_ai_t *helper)
{
    esp_err_t ret = ESP_OK;
    if ((helper->attached_cbs & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD) != 0) {
        esp_err_t err = esp_capture_service_ai_audio_src_set_vad_cb(helper->capture, NULL, NULL);
        if (err == ESP_OK) {
            helper->attached_cbs &= ~ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD;
        } else {
            record_first_error(&ret, err);
        }
    }
    if ((helper->attached_cbs & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN) != 0) {
        esp_err_t err = esp_capture_service_ai_audio_src_set_wn_cb(helper->capture, NULL, NULL);
        if (err == ESP_OK) {
            helper->attached_cbs &= ~ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN;
        } else {
            record_first_error(&ret, err);
        }
    }
    if ((helper->attached_cbs & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA) != 0) {
        esp_err_t err = esp_capture_service_ai_audio_src_set_doa_cb(helper->capture, NULL, NULL);
        if (err == ESP_OK) {
            helper->attached_cbs &= ~ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA;
        } else {
            record_first_error(&ret, err);
        }
    }
    if (helper->features_set) {
        esp_err_t err = esp_capture_service_ai_audio_src_set_feature(helper->capture, 0, NULL);
        if (err == ESP_OK) {
            helper->features_set = false;
        } else {
            record_first_error(&ret, err);
        }
    }
    return ret;
}

bool esp_llm_audio_ai_requested(const esp_llm_audio_ai_cfg_t *cfg)
{
    return cfg != NULL && cfg->feature_mask != 0;
}

esp_err_t esp_llm_audio_ai_attach(esp_llm_service_t *service)
{
    if (service->audio_ai != NULL || !esp_llm_audio_ai_requested(&service->cfg.audio_ai_cfg)) {
        return ESP_OK;
    }

    esp_capture_service_t *capture = service->cfg.audio_ai_cfg.capture;
    if (capture_is_running(capture)) {
        ESP_LOGE(TAG, "Attach failed: capture is busy, another agent may still be running");
        return ESP_ERR_INVALID_STATE;
    }

    esp_llm_audio_ai_t *helper = calloc(1, sizeof(*helper));
    if (helper == NULL) {
        return ESP_ERR_NO_MEM;
    }
    helper->service = service;
    helper->capture = capture;
    helper->cfg = service->cfg.audio_ai_cfg;

    esp_err_t ret = attach_callbacks(helper);
    if (ret == ESP_OK) {
        ret = esp_capture_service_ai_audio_src_set_feature(capture, helper->cfg.feature_mask,
                                                           &helper->cfg.feature_cfg);
        if (ret == ESP_OK) {
            helper->features_set = true;
        }
    }
    if (ret != ESP_OK) {
        (void)detach_helper(helper);
        if (helper->attached_cbs == 0 && !helper->features_set) {
            free(helper);
        } else {
            /* Retain helper while capture may still hold active AFE callbacks or features. */
            service->audio_ai = helper;
        }
        return ret;
    }

    service->audio_ai = helper;
    return ESP_OK;
}

esp_err_t esp_llm_audio_ai_detach(esp_llm_service_t *service)
{
    if (service->audio_ai == NULL) {
        return ESP_OK;
    }

    esp_llm_audio_ai_t *helper = service->audio_ai;
    esp_err_t ret = detach_helper(helper);
    if (helper->attached_cbs != 0 || helper->features_set) {
        /* Capture is still running or refused cleanup; keep helper alive for retry. */
        ESP_LOGE(TAG, "Detach audio AI failed: %s; stop capture before detaching",
                 esp_err_to_name(ret));
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
    }
    service->audio_ai = NULL;
    free(helper);
    return ESP_OK;
}

static esp_capture_service_t *require_capture(esp_llm_service_t *service, const char *what)
{
    if (service->audio_ai == NULL) {
        ESP_LOGE(TAG, "%s failed: audio AI is not attached", what);
        return NULL;
    }
    return service->audio_ai->capture;
}

esp_err_t esp_llm_audio_ai_trigger_wakeup(esp_llm_service_t *service)
{
    esp_capture_service_t *capture = require_capture(service, "Trigger wakeup");
    return capture != NULL ? esp_capture_service_ai_audio_src_trigger_wakeup(capture) : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_llm_audio_ai_trigger_sleep(esp_llm_service_t *service)
{
    esp_capture_service_t *capture = require_capture(service, "Trigger sleep");
    return capture != NULL ? esp_capture_service_ai_audio_src_trigger_sleep(capture) : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_llm_audio_ai_keep_awake(esp_llm_service_t *service, bool enable)
{
    esp_capture_service_t *capture = require_capture(service, "Keep awake");
    return capture != NULL ? esp_capture_service_ai_audio_src_keep_awake(capture, enable) : ESP_ERR_INVALID_STATE;
}
