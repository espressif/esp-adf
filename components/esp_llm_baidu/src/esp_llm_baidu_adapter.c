/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sys/lock.h"

#include "esp_log.h"
#include "mbedtls/platform_util.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_baidu_internal.h"

static const char *TAG = "ESP_LLM_BAIDU";

static esp_llm_baidu_ctx_t *s_active_ctx;
/* Context borrowed by esp_llm_baidu_backend_acquire(). Tracked separately from
   s_active_ctx because destroy clears s_active_ctx before it waits for the
   borrow to be returned. */
static esp_llm_baidu_ctx_t *s_borrowed_ctx;
static TaskHandle_t s_borrower_task;
static _lock_t s_active_ctx_lock;

static esp_err_t own_strings(esp_llm_baidu_ctx_t *ctx, const char ***fields, size_t count)
{
    size_t size = 0;
    for (size_t i = 0; i < count; i++) {
        if (*fields[i] != NULL) {
            size += strlen(*fields[i]) + 1;
        }
    }
    if (size == 0) {
        return ESP_OK;
    }
    ctx->config_strings = malloc(size);
    if (ctx->config_strings == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ctx->config_strings_size = size;
    char *dst = ctx->config_strings;
    for (size_t i = 0; i < count; i++) {
        if (*fields[i] != NULL) {
            size_t len = strlen(*fields[i]) + 1;
            memcpy(dst, *fields[i], len);
            *fields[i] = dst;
            dst += len;
        }
    }
    return ESP_OK;
}

static esp_err_t own_config_strings(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_INTERCOM) {
        const char **fields[] = {
            &ctx->cfg.intercom.app_id, &ctx->cfg.intercom.server_url,
            &ctx->cfg.intercom.room_name, &ctx->cfg.intercom.user_id,
            &ctx->cfg.intercom.display_name, &ctx->cfg.intercom.token,
            &ctx->cfg.intercom.cer,
        };
        return own_strings(ctx, fields, sizeof(fields) / sizeof(fields[0]));
    }
    const char **fields[] = {
        &ctx->cfg.agent.account.app_id, &ctx->cfg.agent.account.user_id,
        &ctx->cfg.agent.account.license_key, &ctx->cfg.agent.account.server_url,
        &ctx->cfg.agent.account.workflow, &ctx->cfg.agent.account.llm,
        &ctx->cfg.agent.account.lang, &ctx->cfg.agent.engine.config_json_raw,
        &ctx->cfg.agent.engine.cer, &ctx->cfg.agent.engine.dfda,
        &ctx->cfg.agent.prompt.vision_prompt, &ctx->cfg.agent.prompt.vision_prompt_cmd,
        &ctx->cfg.agent.prompt.vision_model_type, &ctx->cfg.agent.greeting_text,
        &ctx->cfg.agent.wakeup_interrupt_cmd,
    };
    return own_strings(ctx, fields, sizeof(fields) / sizeof(fields[0]));
}

static esp_err_t validate_mode_config(const esp_llm_baidu_ctx_t *ctx)
{
    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT) {
        if (baidu_str_or(ctx->cfg.agent.account.app_id, NULL) == NULL ||
            baidu_str_or(ctx->cfg.agent.account.user_id, NULL) == NULL ||
            baidu_str_or(ctx->cfg.agent.account.server_url, NULL) == NULL) {
            ESP_LOGE(TAG, "Adapter create failed: agent app_id, user_id, or server_url is empty");
            return ESP_ERR_INVALID_ARG;
        }
        return ESP_OK;
    }
    if (baidu_str_or(ctx->cfg.intercom.app_id, NULL) == NULL ||
        baidu_str_or(ctx->cfg.intercom.server_url, NULL) == NULL ||
        baidu_str_or(ctx->cfg.intercom.room_name, NULL) == NULL ||
        baidu_str_or(ctx->cfg.intercom.cer, NULL) == NULL) {
        ESP_LOGE(TAG, "Adapter create failed: intercom app_id, server_url, room_name, or cer is empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->cfg.intercom.user_id != NULL &&
        strlen(ctx->cfg.intercom.user_id) >= sizeof(ctx->intercom_user_id)) {
        ESP_LOGE(TAG, "Adapter create failed: intercom user_id is longer than %u characters",
                 (unsigned)(sizeof(ctx->intercom_user_id) - 1));
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static esp_err_t baidu_activate_ctx(esp_llm_baidu_ctx_t *ctx)
{
    xEventGroupClearBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);

    esp_err_t ret = ESP_OK;
    _lock_acquire(&s_active_ctx_lock);
    if (s_active_ctx != NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ctx->callback_refs = 0;
        ctx->callbacks_enabled = true;
        s_active_ctx = ctx;
    }
    _lock_release(&s_active_ctx_lock);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Activate context failed: another Baidu adapter instance is active");
    }
    return ret;
}

esp_llm_baidu_ctx_t *baidu_callback_enter(void)
{
    esp_llm_baidu_ctx_t *ctx = NULL;

    _lock_acquire(&s_active_ctx_lock);
    if (s_active_ctx != NULL && s_active_ctx->callbacks_enabled) {
        ctx = s_active_ctx;
        ctx->callback_refs++;
    }
    _lock_release(&s_active_ctx_lock);
    return ctx;
}

void baidu_callback_exit(esp_llm_baidu_ctx_t *ctx)
{
    bool notify = false;
    _lock_acquire(&s_active_ctx_lock);
    if (ctx->callback_refs > 0) {
        ctx->callback_refs--;
    }
    notify = !ctx->callbacks_enabled && ctx->callback_refs == 0;
    _lock_release(&s_active_ctx_lock);

    if (notify) {
        xEventGroupSetBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);
    }
}

static void baidu_callbacks_disable(esp_llm_baidu_ctx_t *ctx, bool clear_active)
{
    if (ctx == NULL || ctx->evt_group == NULL) {
        return;
    }

    bool wait_callbacks = false;
    _lock_acquire(&s_active_ctx_lock);
    if (!clear_active) {
        ctx->callbacks_enabled = false;
    } else if (s_active_ctx == ctx) {
        ctx->callbacks_enabled = false;
        s_active_ctx = NULL;
    }
    wait_callbacks = ctx->callback_refs > 0;
    _lock_release(&s_active_ctx_lock);

    if (wait_callbacks) {
        (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT,
                                  pdFALSE, pdTRUE, portMAX_DELAY);
    }
}

void baidu_callbacks_quiesce(esp_llm_baidu_ctx_t *ctx)
{
    baidu_callbacks_disable(ctx, false);
}

void baidu_callbacks_resume(esp_llm_baidu_ctx_t *ctx)
{
    _lock_acquire(&s_active_ctx_lock);
    if (s_active_ctx == ctx) {
        xEventGroupClearBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);
        ctx->callbacks_enabled = true;
    }
    _lock_release(&s_active_ctx_lock);
}

void baidu_engine_lock(esp_llm_baidu_ctx_t *ctx)
{
    (void)xSemaphoreTakeRecursive(ctx->engine_mux, portMAX_DELAY);
}

bool baidu_engine_trylock(esp_llm_baidu_ctx_t *ctx)
{
    /* Zero timeout: frame-path callers must not stall behind stop or reconnect. */
    return xSemaphoreTakeRecursive(ctx->engine_mux, 0) == pdTRUE;
}

void baidu_engine_unlock(esp_llm_baidu_ctx_t *ctx)
{
    (void)xSemaphoreGiveRecursive(ctx->engine_mux);
}

static esp_err_t baidu_enter_control(esp_llm_service_t *service,
                                     esp_llm_baidu_mode_t require_mode,
                                     esp_llm_baidu_ctx_t **out_ctx)
{
    if (service == NULL || out_ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_ctx = NULL;

    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(ESP_SERVICE_BASE(service), &state) != ESP_OK ||
        state != ESP_SERVICE_STATE_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_llm_baidu_ctx_t *ctx = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_BAIDU, (void **)&ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    if (ctx->cfg.mode != require_mode) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    baidu_engine_lock(ctx);
    bool backend_up = ctx->connected &&
                      (require_mode == ESP_LLM_BAIDU_MODE_AGENT ? ctx->engine != NULL
                                                                : ctx->rtc_client != NULL);
    if (!backend_up) {
        baidu_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    *out_ctx = ctx;
    return ESP_OK;
}

esp_err_t baidu_emit(esp_llm_baidu_ctx_t *ctx,
                     esp_llm_event_common_id_t common_id,
                     const char *backend_event_name,
                     esp_llm_event_payload_type_t payload_type,
                     esp_llm_role_t role,
                     const void *payload,
                     size_t payload_len)
{
    return baidu_emit_chunk(ctx, common_id, backend_event_name, payload_type, role,
                            payload, payload_len, true);
}

esp_err_t baidu_emit_chunk(esp_llm_baidu_ctx_t *ctx,
                           esp_llm_event_common_id_t common_id,
                           const char *backend_event_name,
                           esp_llm_event_payload_type_t payload_type,
                           esp_llm_role_t role,
                           const void *payload,
                           size_t payload_len,
                           bool last_payload)
{
    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = backend_event_name,
        .payload_type = payload_type,
        .role = role,
        .last_payload = last_payload,
        .payload = payload,
        .payload_len = payload_len,
    };
    return ctx->event_cb(ctx->event_ctx, &event);
}

void baidu_tts_lock(esp_llm_baidu_ctx_t *ctx)
{
    (void)xSemaphoreTake(ctx->tts_mux, portMAX_DELAY);
}

void baidu_tts_unlock(esp_llm_baidu_ctx_t *ctx)
{
    (void)xSemaphoreGive(ctx->tts_mux);
}

void baidu_tts_reset(esp_llm_baidu_ctx_t *ctx)
{
    baidu_tts_lock(ctx);
    ctx->tts_session_open = true;
    ctx->tts_stream_start = false;
    ctx->pcm_bytes = 0;
    ctx->opus_pts_us = 0;
    baidu_tts_unlock(ctx);
}

esp_err_t baidu_feed_tts_locked(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len, bool eos)
{
    if (ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!eos && (data == NULL || len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = eos ? NULL : (void *)data,
        .size = eos ? 0 : len,
        .flags = eos ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        .dts = ESP_LLM_PTS_ABSENT,
    };
    if (ctx->tts_stream_start) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_KEY;
        ctx->tts_stream_start = false;
        ctx->pcm_bytes = 0;
        ctx->opus_pts_us = 0;
    }
    if (ctx->downlink_codec == ESP_FOURCC_OPUS) {
        frame.pts = (int64_t)(ctx->opus_pts_us / 1000ULL);
        if (!eos) {
            ctx->opus_pts_us += esp_llm_opus_packet_duration_us(data, len);
        }
    } else {
        frame.pts = esp_llm_pts_from_pcm(ctx->downlink_rate, ctx->downlink_channel,
                                         ctx->downlink_bits, &ctx->pcm_bytes, frame.size);
    }
    return ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

void baidu_snapshot_reset_locked(esp_llm_baidu_ctx_t *ctx)
{
    free(ctx->uplink_jpeg);
    ctx->uplink_jpeg = NULL;
    ctx->uplink_jpeg_size = 0;
}

void baidu_snapshot_release(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx->snap_mux == NULL) {
        baidu_snapshot_reset_locked(ctx);
        return;
    }
    if (xSemaphoreTake(ctx->snap_mux, pdMS_TO_TICKS(BAIDU_SNAPSHOT_LOCK_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "Snapshot release: lock busy, deferring reset");
        return;
    }
    baidu_snapshot_reset_locked(ctx);
    xSemaphoreGive(ctx->snap_mux);
}

void baidu_on_video_data(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len,
                         int img_type, int width, int height)
{
    if (data == NULL || len == 0 ||
        esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) == NULL) {
        return;
    }
    if (ctx->downlink_frame == NULL) {
        ESP_LOGW(TAG, "Video output ignored: downlink frame callback is not set");
        return;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = (void *)data,
        .size = len,
        .pts = esp_llm_pts_from_video_fps(ctx->downlink_fps, &ctx->video_frames),
        .dts = ESP_LLM_PTS_ABSENT,
    };
    ESP_LOGV(TAG, "[VIDEO] Received: %zu bytes, %dx%d type=%d", len, width, height, img_type);
    esp_err_t ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Video output failed: %s", esp_err_to_name(ret));
    }
}

static void baidu_ctx_cleanup(esp_llm_baidu_ctx_t *ctx, bool release_active)
{
    ctx->started = false;
    if (release_active) {
        baidu_callbacks_disable(ctx, true);
    }
    if (ctx->mode_ops != NULL && ctx->mode_ops->stop != NULL && ctx->engine_mux != NULL) {
        esp_err_t ret = ctx->mode_ops->stop(ctx);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Cleanup mode stop failed: %s", esp_err_to_name(ret));
        }
    }

    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_INTERCOM) {
        baidu_intercom_release_sdk(ctx);
    }
    baidu_snapshot_release(ctx);

    if (ctx->evt_group != NULL) {
        vEventGroupDelete(ctx->evt_group);
    }
    if (ctx->tts_mux != NULL) {
        vSemaphoreDelete(ctx->tts_mux);
    }
    if (ctx->snap_mux != NULL) {
        vSemaphoreDelete(ctx->snap_mux);
    }
    if (ctx->engine_mux != NULL) {
        vSemaphoreDelete(ctx->engine_mux);
    }
    free(ctx->query_text);
    if (ctx->config_strings != NULL) {
        mbedtls_platform_zeroize(ctx->config_strings, ctx->config_strings_size);
    }
    free(ctx->config_strings);
    free(ctx);
}

static esp_err_t baidu_adapter_create(const void *adapter_cfg, size_t adapter_cfg_size,
                                      const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_baidu_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL) {
        ESP_LOGE(TAG, "Adapter create failed: invalid config or callbacks");
        return ESP_ERR_INVALID_ARG;
    }

    const esp_llm_baidu_cfg_t *cfg = (const esp_llm_baidu_cfg_t *)adapter_cfg;
    const esp_llm_baidu_mode_ops_t *mode_ops = NULL;
    if (cfg->mode == ESP_LLM_BAIDU_MODE_INTERCOM) {
        mode_ops = &baidu_intercom_mode_ops;
    } else if (cfg->mode == ESP_LLM_BAIDU_MODE_AGENT) {
        mode_ops = &baidu_agent_mode_ops;
    } else {
        ESP_LOGE(TAG, "Adapter create failed: unsupported mode=%d", (int)cfg->mode);
        return ESP_ERR_INVALID_ARG;
    }

    *out_ctx = NULL;
    esp_llm_baidu_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    ctx->mode_ops = mode_ops;
    memcpy(&ctx->cfg, cfg, sizeof(ctx->cfg));
    ctx->cfg.service.name = NULL;
    ctx->cfg.service.audio_ai_cfg = (esp_llm_audio_ai_cfg_t){0};
    ctx->cfg.service.downlink_cb = NULL;
    ctx->cfg.service.downlink_cb_ctx = NULL;

    if (ctx->cfg.connect_timeout_ms == 0) {
        ctx->cfg.connect_timeout_ms = ESP_LLM_BAIDU_DEFAULT_CONNECT_TIMEOUT_MS;
    }

    esp_err_t ret = validate_mode_config(ctx);
    if (ret != ESP_OK) {
        goto fail;
    }
    ret = own_config_strings(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Adapter create failed: copy config strings returned %s", esp_err_to_name(ret));
        goto fail;
    }

    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT) {
        if (ctx->cfg.agent.engine_stack_size == 0) {
            ctx->cfg.agent.engine_stack_size = ESP_LLM_BAIDU_DEFAULT_ENGINE_STACK;
        }
        if (ctx->cfg.agent.engine_priority == 0) {
            ctx->cfg.agent.engine_priority = ESP_LLM_BAIDU_DEFAULT_ENGINE_PRIO;
        }
        if (ctx->cfg.agent.prompt.query_buf_size == 0) {
            ctx->cfg.agent.prompt.query_buf_size = ESP_LLM_BAIDU_DEFAULT_QUERY_BUF_SIZE;
        }
        if (ctx->cfg.vision.vision_expire_sec == 0) {
            ctx->cfg.vision.vision_expire_sec = ESP_LLM_BAIDU_DEFAULT_VISION_EXPIRE_SEC;
        }
        baidu_resolve_scene(ctx->cfg.agent.scene.scene_type, &ctx->resolved_scene);

        ctx->query_text = calloc(1, (size_t)ctx->cfg.agent.prompt.query_buf_size);
        if (ctx->query_text == NULL) {
            ret = ESP_ERR_NO_MEM;
            goto fail;
        }
    }

    ret = baidu_validate_streams(&ctx->cfg,
                                 ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT ? &ctx->resolved_scene : NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Adapter create failed: stream configuration is not supported");
        goto fail;
    }
    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT) {
        ret = baidu_agent_check_params(ctx);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Adapter create failed: agent parameters returned %s", esp_err_to_name(ret));
            goto fail;
        }
    }

    ctx->evt_group = xEventGroupCreate();
    ctx->snap_mux = xSemaphoreCreateMutex();
    ctx->tts_mux = xSemaphoreCreateMutex();
    ctx->engine_mux = xSemaphoreCreateRecursiveMutex();
    if (ctx->evt_group == NULL || ctx->snap_mux == NULL ||
        ctx->tts_mux == NULL || ctx->engine_mux == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

    baidu_apply_downlink_audio_profile(ctx);
    ctx->tts_session_open = true;
    ret = baidu_activate_ctx(ctx);
    if (ret != ESP_OK) {
        goto fail;
    }
    *out_ctx = ctx;
    ESP_LOGI(TAG, "Create '%s': adapter context created", ESP_LLM_ADAPTER_BAIDU);
    return ESP_OK;

fail:
    baidu_ctx_cleanup(ctx, false);
    return ret;
}

static esp_err_t baidu_adapter_destroy(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    baidu_ctx_cleanup(ctx, true);
    ESP_LOGI(TAG, "Destroy '%s': adapter context destroyed", ESP_LLM_ADAPTER_BAIDU);
    return ESP_OK;
}

static esp_err_t baidu_adapter_start(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx->started) {
        return ESP_OK;
    }

    baidu_tts_reset(ctx);
    baidu_engine_lock(ctx);
    memset(ctx->fc_id, 0, sizeof(ctx->fc_id));
    baidu_engine_unlock(ctx);
    ctx->pending_snapshot = false;
    ctx->video_frames = 0;
    ctx->uplink_send_log_count = 0;

    baidu_callbacks_resume(ctx);
    esp_err_t ret = ctx->mode_ops->start(ctx);
    if (ret != ESP_OK) {
        baidu_callbacks_quiesce(ctx);
        baidu_snapshot_release(ctx);
        ESP_LOGE(TAG, "Adapter start failed: mode=%d returned %s",
                 (int)ctx->cfg.mode, esp_err_to_name(ret));
        return ret;
    }

    ctx->started = true;
    return ESP_OK;
}

static esp_err_t baidu_adapter_stop(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    ctx->started = false;
    ctx->pending_snapshot = false;
    esp_err_t ret = ctx->mode_ops->stop(ctx);
    baidu_snapshot_release(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Adapter stop failed: mode=%d returned %s",
                 (int)ctx->cfg.mode, esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t baidu_adapter_send_text(void *adapter_ctx, const char *text)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    return ctx->mode_ops->send_text(ctx, text);
}

static esp_err_t baidu_adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    return ctx->mode_ops->send_frame(ctx, frame);
}

static esp_err_t baidu_adapter_send_custom_data(void *adapter_ctx, const char *data)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    return ctx->mode_ops->send_custom_data(ctx, data);
}

static esp_err_t baidu_adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    return ctx->mode_ops->cancel_response(ctx);
}

static const esp_llm_adapter_ops_t s_baidu_agent_ops = {
    .create           = baidu_adapter_create,
    .destroy          = baidu_adapter_destroy,
    .start            = baidu_adapter_start,
    .stop             = baidu_adapter_stop,
    .send_text        = baidu_adapter_send_text,
    .send_frame       = baidu_adapter_send_frame,
    .send_custom_data = baidu_adapter_send_custom_data,
    .cancel_response  = baidu_adapter_cancel_response,
};

static const esp_llm_adapter_ops_t s_baidu_intercom_ops = {
    .create           = baidu_adapter_create,
    .destroy          = baidu_adapter_destroy,
    .start            = baidu_adapter_start,
    .stop             = baidu_adapter_stop,
    .send_text        = NULL,
    .send_frame       = baidu_adapter_send_frame,
    .send_custom_data = baidu_adapter_send_custom_data,
    .cancel_response  = NULL,
};

static const esp_llm_adapter_desc_t s_baidu_agent_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_BAIDU,
    .capabilities = ESP_LLM_BAIDU_AGENT_CAPABILITIES,
    .ops          = &s_baidu_agent_ops,
};

static const esp_llm_adapter_desc_t s_baidu_intercom_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_BAIDU,
    .capabilities = ESP_LLM_BAIDU_INTERCOM_CAPABILITIES,
    .ops          = &s_baidu_intercom_ops,
};

esp_err_t esp_llm_baidu_create(const esp_llm_baidu_cfg_t *cfg,
                               esp_llm_service_t **out_service)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    const esp_llm_adapter_desc_t *desc = NULL;
    if (cfg->mode == ESP_LLM_BAIDU_MODE_AGENT) {
        desc = &s_baidu_agent_desc;
    } else if (cfg->mode == ESP_LLM_BAIDU_MODE_INTERCOM) {
        desc = &s_baidu_intercom_desc;
    } else {
        ESP_LOGE(TAG, "Create failed: unsupported mode=%d", (int)cfg->mode);
        return ESP_ERR_INVALID_ARG;
    }
    return esp_llm_service_create(desc, cfg, sizeof(*cfg), &cfg->service, out_service);
}

esp_err_t esp_llm_baidu_send_text_to_tts(esp_llm_service_t *service, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        ESP_LOGE(TAG, "Send TTS failed: text is empty");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_baidu_ctx_t *ctx = NULL;
    esp_err_t ret = baidu_enter_control(service, ESP_LLM_BAIDU_MODE_AGENT, &ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send TTS failed: %s", esp_err_to_name(ret));
        return ret;
    }
    baidu_chat_agent_engine_send_text_to_TTS(ctx->engine, text);
    baidu_engine_unlock(ctx);
    return ESP_OK;
}

esp_err_t esp_llm_baidu_send_function_call_result(esp_llm_service_t *service,
                                                  const char *id,
                                                  const char *result)
{
    if (result == NULL || result[0] == '\0') {
        ESP_LOGE(TAG, "Send function call result failed: result is empty");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_baidu_ctx_t *ctx = NULL;
    esp_err_t ret = baidu_enter_control(service, ESP_LLM_BAIDU_MODE_AGENT, &ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send function call result failed: %s", esp_err_to_name(ret));
        return ret;
    }
    const char *call_id = (id != NULL && id[0] != '\0') ? id : ctx->fc_id;
    if (call_id[0] == '\0') {
        baidu_engine_unlock(ctx);
        ESP_LOGE(TAG, "Send function call result failed: no call id is available");
        return ESP_ERR_INVALID_STATE;
    }
    baidu_chat_agent_engine_send_functioncall_result(ctx->engine, call_id, result);
    baidu_engine_unlock(ctx);
    return ESP_OK;
}

esp_err_t esp_llm_baidu_backend_acquire(esp_llm_service_t *service,
                                        esp_llm_baidu_backend_t *out_backend)
{
    if (service == NULL || out_backend == NULL) {
        ESP_LOGE(TAG, "Acquire backend failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }

    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(ESP_SERVICE_BASE(service), &state) != ESP_OK ||
        state != ESP_SERVICE_STATE_RUNNING) {
        ESP_LOGE(TAG, "Acquire backend failed: service is not running");
        return ESP_ERR_INVALID_STATE;
    }

    esp_llm_baidu_ctx_t *svc_ctx = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_BAIDU, (void **)&svc_ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Acquire backend failed: %s", esp_err_to_name(ret));
        return ret;
    }

    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    esp_llm_baidu_ctx_t *ctx = NULL;
    bool already_borrowed = false;
    _lock_acquire(&s_active_ctx_lock);
    if (s_borrowed_ctx != NULL) {
        already_borrowed = true;
    } else if (s_active_ctx == svc_ctx && s_active_ctx->callbacks_enabled) {
        ctx = s_active_ctx;
        ctx->callback_refs++;
        s_borrowed_ctx = ctx;
        s_borrower_task = self;
    }
    _lock_release(&s_active_ctx_lock);

    if (already_borrowed || ctx == NULL) {
        ESP_LOGE(TAG, "Acquire backend failed: %s",
                 already_borrowed ? "a borrow is already outstanding" : "adapter context is not active");
        return ESP_ERR_INVALID_STATE;
    }

    baidu_engine_lock(ctx);
    bool backend_ready = ctx->connected &&
                         (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT ? ctx->engine != NULL
                                                                    : ctx->rtc_client != NULL);
    if (!backend_ready) {
        baidu_engine_unlock(ctx);
        _lock_acquire(&s_active_ctx_lock);
        s_borrowed_ctx = NULL;
        s_borrower_task = NULL;
        _lock_release(&s_active_ctx_lock);
        baidu_callback_exit(ctx);
        ESP_LOGE(TAG, "Acquire backend failed: backend session is not connected");
        return ESP_ERR_INVALID_STATE;
    }

    out_backend->mode = ctx->cfg.mode;
    out_backend->engine = ctx->engine;
    out_backend->rtc_client = ctx->rtc_client;
    return ESP_OK;
}

esp_err_t esp_llm_baidu_backend_release(esp_llm_service_t *service)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "Release backend failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_baidu_ctx_t *svc_ctx = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_BAIDU, (void **)&svc_ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Release backend failed: %s", esp_err_to_name(ret));
        return ret;
    }

    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    esp_llm_baidu_ctx_t *ctx = NULL;
    bool wrong_owner = false;

    _lock_acquire(&s_active_ctx_lock);
    if (s_borrowed_ctx != NULL) {
        if (s_borrowed_ctx == svc_ctx && s_borrower_task == self) {
            ctx = s_borrowed_ctx;
            s_borrowed_ctx = NULL;
            s_borrower_task = NULL;
        } else {
            wrong_owner = true;
        }
    }
    _lock_release(&s_active_ctx_lock);

    if (wrong_owner || ctx == NULL) {
        ESP_LOGE(TAG, "Release backend failed: %s",
                 wrong_owner ? "service or calling task does not own the borrow" : "no borrow is outstanding");
        return ESP_ERR_INVALID_STATE;
    }
    baidu_engine_unlock(ctx);
    baidu_callback_exit(ctx);
    return ESP_OK;
}
