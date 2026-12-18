/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_service_internal.h"

static const char *TAG = "ESP_LLM_SVC";

static esp_err_t validate_adapter_desc(const esp_llm_adapter_desc_t *adapter)
{
    if (adapter == NULL || adapter->name == NULL || adapter->name[0] == '\0' ||
        adapter->ops == NULL || adapter->ops->create == NULL ||
        adapter->ops->destroy == NULL || adapter->ops->start == NULL ||
        adapter->ops->stop == NULL) {
        ESP_LOGE(TAG, "Create failed: invalid adapter descriptor");
        return ESP_ERR_INVALID_ARG;
    }
    if ((adapter->capabilities &
         (ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_VIDEO_INPUT | ESP_LLM_CAP_VISION)) != 0 &&
        adapter->ops->send_frame == NULL) {
        ESP_LOGE(TAG, "Create failed: adapter advertises media input without send_frame");
        return ESP_ERR_INVALID_ARG;
    }
    if ((adapter->capabilities & ESP_LLM_CAP_TEXT_INPUT) != 0 &&
        adapter->ops->send_text == NULL) {
        ESP_LOGE(TAG, "Create failed: adapter advertises text input without send_text");
        return ESP_ERR_INVALID_ARG;
    }
    if ((adapter->capabilities & ESP_LLM_CAP_CUSTOM_DATA) != 0 &&
        adapter->ops->send_custom_data == NULL) {
        ESP_LOGE(TAG, "Create failed: adapter advertises custom data without send_custom_data");
        return ESP_ERR_INVALID_ARG;
    }
    if ((adapter->capabilities & ESP_LLM_CAP_CANCEL_RESPONSE) != 0 &&
        adapter->ops->cancel_response == NULL) {
        ESP_LOGE(TAG, "Create failed: adapter advertises cancel without cancel_response");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t require_running(esp_llm_service_t *service, const char *what)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "%s failed: service is NULL", what);
        return ESP_ERR_INVALID_ARG;
    }

    esp_service_state_t state;
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(service), &state);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: get state returned %s", what, esp_err_to_name(ret));
        return ret;
    }
    if (state != ESP_SERVICE_STATE_RUNNING) {
        ESP_LOGE(TAG, "%s failed: service state is %s",
                 what, esp_llm_service_state_name(state));
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static esp_err_t adapter_precheck(esp_llm_service_t *service,
                                  esp_llm_capability_t cap, const char *what)
{
    esp_err_t ret = require_running(service, what);
    if (ret != ESP_OK) {
        return ret;
    }
    if ((service->effective_capabilities & cap) == 0) {
        ESP_LOGW(TAG, "%s failed: backend '%s' does not support it",
                 what, esp_llm_adapter_name(service));
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t service_event_cb(void *ctx, const esp_llm_event_t *event)
{
    return esp_llm_event_dispatch((esp_llm_service_t *)ctx, event);
}

static bool enter_active_call(esp_llm_service_t *service)
{
    if (!atomic_load_explicit(&service->accepting_calls, memory_order_acquire)) {
        return false;
    }
    atomic_fetch_add_explicit(&service->active_calls, 1, memory_order_seq_cst);
    if (!atomic_load_explicit(&service->accepting_calls, memory_order_seq_cst)) {
        atomic_fetch_sub_explicit(&service->active_calls, 1, memory_order_release);
        return false;
    }
    return true;
}

static void exit_active_call(esp_llm_service_t *service)
{
    atomic_fetch_sub_explicit(&service->active_calls, 1, memory_order_release);
}

static esp_err_t drain_active_calls(esp_llm_service_t *service)
{
    atomic_store_explicit(&service->accepting_calls, false, memory_order_seq_cst);
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(CONFIG_ESP_LLM_SERVICE_UPLINK_STOP_TIMEOUT_MS);
    while (atomic_load_explicit(&service->active_calls, memory_order_seq_cst) > 0) {
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
            ESP_LOGE(TAG, "Stop '%s': timed out waiting for %d in-flight adapter call(s)",
                     esp_llm_adapter_name(service),
                     atomic_load_explicit(&service->active_calls, memory_order_relaxed));
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

static esp_err_t service_on_start(esp_service_t *base)
{
    esp_llm_service_t *service = (esp_llm_service_t *)base;
    const char *name = esp_llm_adapter_name(service);
    esp_err_t ret = esp_llm_audio_ai_attach(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start '%s' failed: AI audio attach returned %s",
                 name, esp_err_to_name(ret));
        goto detach_audio_ai;
    }

    ret = esp_llm_media_prepare(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start '%s' failed: media prepare returned %s",
                 name, esp_err_to_name(ret));
        goto detach_audio_ai;
    }

    ret = service->adapter_desc->ops->start(service->adapter_ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start '%s' failed: adapter returned %s", name, esp_err_to_name(ret));
        goto detach_audio_ai;
    }

    atomic_store(&service->uplink_send_allowed, true);

    ret = esp_llm_media_start_uplink(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start '%s' failed: uplink start returned %s",
                 name, esp_err_to_name(ret));
        if (esp_llm_uplink_running(service)) {
            atomic_store(&service->uplink_send_allowed, false);
            return ret;
        }
        goto stop_adapter;
    }
    atomic_store_explicit(&service->accepting_calls, true, memory_order_release);
    return ESP_OK;

stop_adapter:
    (void)service->adapter_desc->ops->stop(service->adapter_ctx);
detach_audio_ai:
    (void)esp_llm_audio_ai_detach(service);
    return ret;
}

static esp_err_t service_on_stop(esp_service_t *base)
{
    esp_llm_service_t *service = (esp_llm_service_t *)base;
    const char *name = esp_llm_adapter_name(service);

    /* Block new external adapter calls before tearing down uplink, AFE, and the adapter. */
    atomic_store_explicit(&service->accepting_calls, false, memory_order_seq_cst);

    esp_err_t ret = esp_llm_media_stop_uplink(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop '%s': uplink stop returned %s", name, esp_err_to_name(ret));
    }
    if (esp_llm_uplink_running(service)) {
        /* Keep adapter and downlink alive while a consume task is still running. */
        return ret != ESP_OK ? ret : ESP_ERR_TIMEOUT;
    }

    esp_err_t ai_ret = esp_llm_audio_ai_detach(service);
    if (ai_ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop '%s': audio AI detach returned %s", name, esp_err_to_name(ai_ret));
        record_first_error(&ret, ai_ret);
        /* Keep adapter and downlink alive while capture AFE callbacks may still invoke service. */
        return ret;
    }

    esp_err_t adapter_ret = service->adapter_desc->ops->stop(service->adapter_ctx);
    if (adapter_ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop '%s': adapter stop returned %s", name, esp_err_to_name(adapter_ret));
        record_first_error(&ret, adapter_ret);
        /* Keep downlink alive while adapter callbacks may still be active. */
        return ret;
    }

    esp_err_t drain_ret = drain_active_calls(service);
    if (drain_ret != ESP_OK) {
        record_first_error(&ret, drain_ret);
        return ret;
    }

    esp_err_t downlink_ret = esp_llm_media_stop_downlink(service);
    if (downlink_ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop '%s': downlink stop returned %s", name, esp_err_to_name(downlink_ret));
        record_first_error(&ret, downlink_ret);
    }
    return ret;
}

static void destroy_uplink_semaphores(esp_llm_service_t *service)
{
    for (int i = ESP_LLM_MEDIA_STREAM_AUDIO_UP; i <= ESP_LLM_MEDIA_STREAM_VIDEO_UP; i++) {
        esp_llm_media_path_t *path = &service->paths[i];
        if (path->up.done != NULL) {
            vSemaphoreDelete(path->up.done);
            path->up.done = NULL;
        }
    }
}

static esp_err_t release_service_resources(esp_llm_service_t *service)
{
    if (esp_llm_uplink_running(service)) {
        ESP_LOGE(TAG, "Destroy '%s' failed: uplink task is still running; call esp_service_stop() first",
                 esp_llm_adapter_name(service));
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_OK;
    esp_err_t ai_ret = esp_llm_audio_ai_detach(service);
    if (ai_ret != ESP_OK) {
        record_first_error(&ret, ai_ret);
        return ret;
    }
    esp_err_t drain_ret = drain_active_calls(service);
    if (drain_ret != ESP_OK) {
        record_first_error(&ret, drain_ret);
        return ret;
    }
    if (service->adapter_ctx != NULL) {
        esp_err_t destroy_ret = service->adapter_desc->ops->destroy(service->adapter_ctx);
        if (destroy_ret != ESP_OK) {
            record_first_error(&ret, destroy_ret);
            return ret;
        }
        service->adapter_ctx = NULL;
    }
    service->adapter_desc = NULL;
    esp_llm_media_destroy_downlink(service);
    destroy_uplink_semaphores(service);
    return ret;
}

static esp_err_t service_on_deinit(esp_service_t *base)
{
    return release_service_resources((esp_llm_service_t *)base);
}

static const esp_service_ops_t s_service_ops = {
    .on_start = service_on_start,
    .on_stop = service_on_stop,
    .on_deinit = service_on_deinit,
    .event_to_name = esp_llm_event_to_name,
};

esp_err_t esp_llm_service_create(const esp_llm_adapter_desc_t *adapter,
                                 const void *adapter_cfg,
                                 size_t adapter_cfg_size,
                                 const esp_llm_service_cfg_t *cfg,
                                 esp_llm_service_t **out_service)
{
    esp_err_t ret = validate_adapter_desc(adapter);
    if (ret != ESP_OK) {
        return ret;
    }
    if (cfg == NULL || out_service == NULL || ((adapter_cfg == NULL) != (adapter_cfg_size == 0))) {
        ESP_LOGE(TAG, "Create failed: invalid service config");
        return ESP_ERR_INVALID_ARG;
    }
    *out_service = NULL;

    esp_llm_service_t *service = (esp_llm_service_t *)calloc(1, sizeof(*service));
    if (service == NULL) {
        ESP_LOGE(TAG, "Create '%s' failed: memory allocation failed", adapter->name);
        return ESP_ERR_NO_MEM;
    }

    service->adapter_desc = adapter;
    service->cfg = *cfg;
    ret = esp_llm_media_resolve_paths(service);
    if (ret != ESP_OK) {
        goto fail;
    }
    if (cfg->downlink_cb != NULL &&
        !service->paths[ESP_LLM_MEDIA_STREAM_AUDIO_DN].enabled &&
        !service->paths[ESP_LLM_MEDIA_STREAM_VIDEO_DN].enabled) {
        ESP_LOGE(TAG, "Create failed: downlink callback set without enabled downlink stream");
        ret = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }
    if (esp_llm_audio_ai_requested(&cfg->audio_ai_cfg)) {
        if (cfg->audio_ai_cfg.capture == NULL) {
            ESP_LOGE(TAG, "Create failed: audio_ai_cfg requires a borrowed audio capture");
            ret = ESP_ERR_INVALID_ARG;
            goto fail;
        }
        if ((service->effective_capabilities & ESP_LLM_CAP_AUDIO_INPUT) == 0) {
            ESP_LOGE(TAG, "Create failed: audio AI requires AUDIO_UP");
            ret = ESP_ERR_NOT_SUPPORTED;
            goto fail;
        }
    }

    atomic_init(&service->audio_uplink_enabled, true);
    atomic_init(&service->video_uplink_enabled, true);
    atomic_init(&service->uplink_send_allowed, false);
    atomic_init(&service->accepting_calls, false);
    atomic_init(&service->active_calls, 0);
    atomic_init(&service->wakeup_cancel_response, false);

    ret = esp_llm_media_create_downlink(service);
    if (ret != ESP_OK) {
        goto fail;
    }

    esp_llm_adapter_cbs_t cbs = {
        .event_cb = service_event_cb,
        .event_ctx = service,
        .downlink_frame = esp_llm_media_write,
        .downlink_frame_ctx = service,
    };
    ret = service->adapter_desc->ops->create(
        adapter_cfg, adapter_cfg_size, &cbs, &service->adapter_ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create '%s' failed: adapter create returned %s",
                 adapter->name, esp_err_to_name(ret));
        goto fail;
    }
    esp_media_service_config_t media_cfg = {
        .name = cfg->name != NULL ? cfg->name : adapter->name,
        .service_ops = &s_service_ops,
        .media_ops = esp_llm_media_ops(),
    };
    ret = esp_media_service_init(&service->media, &media_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create '%s' failed: esp_media_service_init returned %s",
                 esp_llm_adapter_name(service), esp_err_to_name(ret));
        goto fail;
    }
    *out_service = service;
    ESP_LOGI(TAG, "Create '%s': service created, adapter version %s",
             esp_llm_adapter_name(service),
             adapter->api_version != NULL ? adapter->api_version : "unknown");
    return ESP_OK;

fail:
    if (service->adapter_ctx != NULL) {
        (void)service->adapter_desc->ops->destroy(service->adapter_ctx);
        service->adapter_ctx = NULL;
    }
    esp_llm_media_destroy_downlink(service);
    destroy_uplink_semaphores(service);
    free(service);
    return ret;
}

esp_err_t esp_llm_service_destroy(esp_llm_service_t **service)
{
    if (service == NULL || *service == NULL) {
        ESP_LOGE(TAG, "Destroy failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_service_t *svc = *service;
    const char *adapter_name = esp_llm_adapter_name(svc);
    esp_err_t ret = esp_media_service_deinit(ESP_SERVICE_BASE(svc));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy '%s' failed: %s; service retained for retry",
                 adapter_name, esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "Destroy '%s': service destroyed", adapter_name);
    free(svc);
    *service = NULL;
    return ESP_OK;
}

static esp_err_t send_string_op(esp_llm_service_t *service, const char *value,
                                esp_llm_capability_t cap, const char *what,
                                esp_err_t (*op)(void *ctx, const char *value))
{
    if (value == NULL || value[0] == '\0') {
        ESP_LOGE(TAG, "%s failed: payload is empty", what);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = adapter_precheck(service, cap, what);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!enter_active_call(service)) {
        ESP_LOGE(TAG, "%s failed: service is stopping", what);
        return ESP_ERR_INVALID_STATE;
    }
    ret = op(service->adapter_ctx, value);
    exit_active_call(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: backend '%s' returned %s",
                 what, esp_llm_adapter_name(service), esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_llm_service_send_text(esp_llm_service_t *service, const char *text)
{
    const esp_llm_adapter_ops_t *ops = esp_llm_adapter_ops(service);
    return send_string_op(service, text, ESP_LLM_CAP_TEXT_INPUT, "Send text",
                          ops != NULL ? ops->send_text : NULL);
}

esp_err_t esp_llm_service_send_frame(esp_llm_service_t *service, const esp_media_frame_t *frame)
{
    if (service == NULL || frame == NULL || frame->size == 0 || frame->data == NULL) {
        ESP_LOGE(TAG, "Send frame failed: invalid service or frame");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_capability_t cap;
    const char *kind;
    if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        cap = ESP_LLM_CAP_AUDIO_INPUT;
        kind = "Send audio";
    } else if (frame->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        cap = (esp_llm_capability_t)(ESP_LLM_CAP_VIDEO_INPUT | ESP_LLM_CAP_VISION);
        kind = "Send video/vision";
    } else {
        ESP_LOGE(TAG, "Send frame failed: unsupported track type %d", (int)frame->type);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = adapter_precheck(service, cap, kind);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!esp_llm_uplink_type_enabled(service, frame->type)) {
        return ESP_OK;
    }
    if (!enter_active_call(service)) {
        ESP_LOGE(TAG, "%s failed: service is stopping", kind);
        return ESP_ERR_INVALID_STATE;
    }
    ret = service->adapter_desc->ops->send_frame(service->adapter_ctx, frame);
    exit_active_call(service);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE && ret != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGE(TAG, "%s failed: backend '%s' returned %s",
                 kind, esp_llm_adapter_name(service), esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_llm_service_send_custom_data(esp_llm_service_t *service, const char *data)
{
    const esp_llm_adapter_ops_t *ops = esp_llm_adapter_ops(service);
    return send_string_op(service, data, ESP_LLM_CAP_CUSTOM_DATA, "Send custom data",
                          ops != NULL ? ops->send_custom_data : NULL);
}

esp_err_t esp_llm_service_cancel_response(esp_llm_service_t *service)
{
    esp_err_t ret = adapter_precheck(service, ESP_LLM_CAP_CANCEL_RESPONSE, "Cancel response");
    if (ret != ESP_OK) {
        return ret;
    }
    if (!enter_active_call(service)) {
        ESP_LOGE(TAG, "Cancel response failed: service is stopping");
        return ESP_ERR_INVALID_STATE;
    }
    ret = service->adapter_desc->ops->cancel_response(service->adapter_ctx);
    exit_active_call(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Cancel response failed: backend '%s' returned %s",
                 esp_llm_adapter_name(service), esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_llm_service_enable_uplink_track(esp_llm_service_t *service,
                                             esp_media_track_type_t type,
                                             bool enabled)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "Enable uplink track failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        atomic_store(&service->audio_uplink_enabled, enabled);
        return ESP_OK;
    }
    if (type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        atomic_store(&service->video_uplink_enabled, enabled);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Enable uplink track failed: type %d is not audio or video", (int)type);
    return ESP_ERR_INVALID_ARG;
}

esp_err_t esp_llm_service_trigger_wakeup(esp_llm_service_t *service)
{
    esp_err_t ret = require_running(service, "Trigger wakeup");
    if (ret != ESP_OK) {
        return ret;
    }
    return esp_llm_audio_ai_trigger_wakeup(service);
}

esp_err_t esp_llm_service_trigger_sleep(esp_llm_service_t *service)
{
    esp_err_t ret = require_running(service, "Trigger sleep");
    if (ret != ESP_OK) {
        return ret;
    }
    return esp_llm_audio_ai_trigger_sleep(service);
}

esp_err_t esp_llm_service_keep_awake(esp_llm_service_t *service, bool enable)
{
    esp_err_t ret = require_running(service, "Keep awake");
    if (ret != ESP_OK) {
        return ret;
    }
    return esp_llm_audio_ai_keep_awake(service, enable);
}

esp_err_t esp_llm_service_set_wakeup_cancel_response(esp_llm_service_t *service, bool enable)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "Set wakeup cancel response failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_llm_audio_ai_requested(&service->cfg.audio_ai_cfg) ||
        (service->cfg.audio_ai_cfg.feature_mask & ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN) == 0) {
        ESP_LOGE(TAG, "Set wakeup cancel response failed: WakeNet is not enabled");
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&service->wakeup_cancel_response, enable);
    return ESP_OK;
}

esp_err_t esp_llm_service_set_downlink_cache_size(esp_llm_service_t *service,
                                                  esp_media_track_type_t type,
                                                  uint32_t cache_size)
{
    if (service == NULL ||
        (type != ESP_MEDIA_TRACK_TYPE_AUDIO && type != ESP_MEDIA_TRACK_TYPE_VIDEO)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(service), &state);
    if (ret != ESP_OK) {
        return ret;
    }
    if (state != ESP_SERVICE_STATE_INITIALIZED) {
        return ESP_ERR_INVALID_STATE;
    }
    for (int i = 0; i < ESP_LLM_DOWNLINK_COUNT; i++) {
        if (atomic_load(&service->downlinks[i].exported)) {
            return ESP_ERR_INVALID_STATE;
        }
    }

    esp_llm_media_stream_t stream = type == ESP_MEDIA_TRACK_TYPE_AUDIO ?
                                    ESP_LLM_MEDIA_STREAM_AUDIO_DN : ESP_LLM_MEDIA_STREAM_VIDEO_DN;
    uint32_t old_size = service->paths[stream].dn.cache_size;
    service->paths[stream].dn.cache_size = cache_size;
    /* Release old managers before allocating replacement caches. */
    esp_llm_media_destroy_downlink(service);
    ret = esp_llm_media_create_downlink(service);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Set downlink cache size %" PRIu32 " failed: %s; restoring %" PRIu32,
                 cache_size, esp_err_to_name(ret), old_size);
        service->paths[stream].dn.cache_size = old_size;
        esp_err_t restore_ret = esp_llm_media_create_downlink(service);
        if (restore_ret != ESP_OK) {
            ESP_LOGE(TAG, "Restore downlink cache size %" PRIu32 " failed: %s",
                     old_size, esp_err_to_name(restore_ret));
        }
    }
    return ret;
}

esp_err_t esp_llm_service_get_capabilities(esp_llm_service_t *service, esp_llm_capability_t *out_caps)
{
    if (service == NULL || out_caps == NULL) {
        ESP_LOGE(TAG, "Get capabilities failed: service or out_caps is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_caps = service->effective_capabilities;
    return ESP_OK;
}

esp_err_t esp_llm_service_get_stream_info(esp_llm_service_t *service,
                                          esp_llm_media_stream_t stream,
                                          esp_media_track_info_t *out_info)
{
    if (service == NULL || out_info == NULL || stream >= ESP_LLM_MEDIA_STREAM_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!service->paths[stream].enabled) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_info = service->paths[stream].info;
    return ESP_OK;
}

esp_err_t esp_llm_adapter_ctx_get(esp_llm_service_t *service,
                                  const char *adapter_name,
                                  void **out_ctx)
{
    if (service == NULL || adapter_name == NULL || out_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_ctx = NULL;

    if (strcmp(esp_llm_adapter_name(service), adapter_name) != 0) {
        ESP_LOGE(TAG, "Adapter context lookup failed: '%s' requested on backend '%s'",
                 adapter_name, esp_llm_adapter_name(service));
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (service->adapter_ctx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_ctx = service->adapter_ctx;
    return ESP_OK;
}
