/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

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
static esp_llm_service_t *s_borrowed_service;
static TaskHandle_t s_borrower_task;
static portMUX_TYPE s_active_ctx_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t own_strings(esp_llm_baidu_ctx_t *ctx, const char ***fields, size_t count)
{
    size_t size = 0;
    for (size_t i = 0; i < count; i++) {
        if (*fields[i] != NULL) {
            size_t len = strlen(*fields[i]) + 1;
            if (len > SIZE_MAX - size) {
                return ESP_ERR_INVALID_SIZE;
            }
            size += len;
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

esp_err_t baidu_activate_ctx(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->evt_group == NULL) {
        ESP_LOGE(TAG, "Activate context failed: context or event group is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    xEventGroupClearBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);

    esp_err_t ret = ESP_OK;
    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_active_ctx != NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else {
        ctx->callback_refs = 0;
        ctx->callbacks_enabled = true;
        s_active_ctx = ctx;
    }
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Activate context failed: another Baidu adapter instance is active");
    }
    return ret;
}

esp_llm_baidu_ctx_t *baidu_callback_enter(void)
{
    esp_llm_baidu_ctx_t *ctx = NULL;

    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_active_ctx != NULL && s_active_ctx->callbacks_enabled) {
        ctx = s_active_ctx;
        ctx->callback_refs++;
    }
    portEXIT_CRITICAL(&s_active_ctx_lock);
    return ctx;
}

void baidu_callback_exit(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }

    bool notify = false;
    portENTER_CRITICAL(&s_active_ctx_lock);
    if (ctx->callback_refs > 0) {
        ctx->callback_refs--;
    }
    notify = !ctx->callbacks_enabled && ctx->callback_refs == 0;
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (notify && ctx->evt_group != NULL) {
        xEventGroupSetBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);
    }
}

void baidu_deactivate_ctx(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->evt_group == NULL) {
        return;
    }

    bool wait_callbacks = false;
    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_active_ctx == ctx) {
        ctx->callbacks_enabled = false;
        s_active_ctx = NULL;
    }
    wait_callbacks = ctx->callback_refs > 0;
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (wait_callbacks) {
        (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT,
                                  pdFALSE, pdTRUE, portMAX_DELAY);
    }
}

void baidu_callbacks_quiesce(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->evt_group == NULL) {
        return;
    }

    bool wait_callbacks = false;
    portENTER_CRITICAL(&s_active_ctx_lock);
    ctx->callbacks_enabled = false;
    wait_callbacks = ctx->callback_refs > 0;
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (wait_callbacks) {
        (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT,
                                  pdFALSE, pdTRUE, portMAX_DELAY);
    }
}

void baidu_callbacks_resume(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->evt_group != NULL) {
        xEventGroupClearBits(ctx->evt_group, BAIDU_CALLBACK_DONE_BIT);
    }
    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_active_ctx == ctx) {
        ctx->callbacks_enabled = true;
    }
    portEXIT_CRITICAL(&s_active_ctx_lock);
}

bool baidu_engine_lock(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->engine_mux == NULL) {
        return false;
    }
    return xSemaphoreTakeRecursive(ctx->engine_mux, portMAX_DELAY) == pdTRUE;
}

bool baidu_engine_trylock(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->engine_mux == NULL) {
        return false;
    }
    /* Zero timeout: frame-path callers must not stall behind stop or reconnect. */
    return xSemaphoreTakeRecursive(ctx->engine_mux, 0) == pdTRUE;
}

void baidu_engine_unlock(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx != NULL && ctx->engine_mux != NULL) {
        (void)xSemaphoreGiveRecursive(ctx->engine_mux);
    }
}

esp_err_t baidu_enter_control(esp_llm_service_t *service,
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
    if (!baidu_engine_lock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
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

void baidu_exit_control(esp_llm_baidu_ctx_t *ctx)
{
    baidu_engine_unlock(ctx);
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
    if (ctx == NULL || ctx->event_cb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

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

bool baidu_tts_lock(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->tts_mux == NULL) {
        return false;
    }
    return xSemaphoreTake(ctx->tts_mux, portMAX_DELAY) == pdTRUE;
}

void baidu_tts_unlock(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx != NULL && ctx->tts_mux != NULL) {
        (void)xSemaphoreGive(ctx->tts_mux);
    }
}

static uint32_t baidu_opus_packet_duration_us(const uint8_t *data, size_t len)
{
    if (data == NULL || len == 0) {
        return 0;
    }
    /* RFC 6716 Section 3.1/3.2: TOC byte config (bits 7..3) gives frame size,
       code c (bits 1..0) gives frame count M (or byte 1 low 6 bits for code 3). */
    uint8_t toc = data[0];
    uint8_t config = (uint8_t)(toc >> 3);
    uint32_t frame_us;
    if (config < 12U) {
        static const uint32_t silk_us[4] = {10000U, 20000U, 40000U, 60000U};
        frame_us = silk_us[config & 0x03U];
    } else if (config < 16U) {
        frame_us = (config & 0x01U) ? 20000U : 10000U;
    } else {
        static const uint32_t celt_us[4] = {2500U, 5000U, 10000U, 20000U};
        frame_us = celt_us[config & 0x03U];
    }

    uint32_t frames;
    switch (toc & 0x03U) {
        case 0U:
            frames = 1U;
            break;
        case 1U:
        case 2U:
            frames = 2U;
            break;
        default:
            frames = (len >= 2U) ? (uint32_t)(data[1] & 0x3FU) : 1U;
            if (frames == 0U) {
                frames = 1U;
            }
            break;
    }
    return frame_us * frames;
}

esp_err_t baidu_feed_tts_locked(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len, bool eos)
{
    if (ctx == NULL || ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!eos && (data == NULL || len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = eos ? NULL : (void *)data,
        .size = eos ? 0 : len,
        .flags = 0,
        .dts = ESP_LLM_PTS_ABSENT,
    };
    if (eos) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_EOS;
    }
    if (ctx->tts_stream_start) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_KEY;
        ctx->tts_stream_start = false;
        ctx->pcm_bytes = 0;
        ctx->opus_pts_us = 0;
    }
    if (ctx->downlink_codec == ESP_FOURCC_OPUS) {
        frame.pts = (int64_t)(ctx->opus_pts_us / 1000ULL);
        if (!eos) {
            ctx->opus_pts_us += baidu_opus_packet_duration_us(data, len);
        }
    } else {
        uint8_t channel = ctx->downlink_channel != 0 ? ctx->downlink_channel : 1U;
        uint8_t bits = ctx->downlink_bits >= 8U ? ctx->downlink_bits : 16U;
        uint32_t rate = ctx->downlink_rate != 0 ? ctx->downlink_rate : BAIDU_TTS_PCM_RATE;
        frame.pts = esp_llm_pts_from_pcm(rate, channel, bits, &ctx->pcm_bytes, frame.size);
    }
    return ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

esp_err_t baidu_feed_tts(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len, bool eos)
{
    if (!baidu_tts_lock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = baidu_feed_tts_locked(ctx, data, len, eos);
    baidu_tts_unlock(ctx);
    return ret;
}

void baidu_snapshot_reset_locked(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    free(ctx->uplink_jpeg);
    ctx->uplink_jpeg = NULL;
    ctx->uplink_jpeg_size = 0;
}

void baidu_snapshot_release(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->snap_mux == NULL) {
        baidu_snapshot_reset_locked(ctx);
        return;
    }
    if (xSemaphoreTake(ctx->snap_mux, pdMS_TO_TICKS(BAIDU_SNAPSHOT_LOCK_MS)) != pdTRUE) {
        /* The uplink path still owns the buffer while send_video() runs; freeing it
           here would pull it out from under the SDK. The next snapshot or stop
           reclaims it instead. */
        ESP_LOGW(TAG, "Snapshot release: lock busy, deferring reset");
        return;
    }
    baidu_snapshot_reset_locked(ctx);
    xSemaphoreGive(ctx->snap_mux);
}

void baidu_on_video_data(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len,
                         int img_type, int width, int height)
{
    if (ctx == NULL || data == NULL || len == 0 ||
        !baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN)) {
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
    /* Per-frame trace: VERBOSE so the callback thread is not blocked on the UART. */
    ESP_LOGV(TAG, "[VIDEO] Received: %zu bytes, %dx%d type=%d", len, width, height, img_type);
    esp_err_t ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Video output failed: %s", esp_err_to_name(ret));
    }
}

void baidu_ctx_cleanup(esp_llm_baidu_ctx_t *ctx, bool release_active)
{
    if (ctx == NULL) {
        return;
    }

    ctx->started = false;
    if (release_active) {
        baidu_deactivate_ctx(ctx);
    }
    if (ctx->mode_ops != NULL && ctx->mode_ops->stop != NULL) {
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
        ctx->evt_group = NULL;
    }
    if (ctx->tts_mux != NULL) {
        vSemaphoreDelete(ctx->tts_mux);
        ctx->tts_mux = NULL;
    }
    if (ctx->snap_mux != NULL) {
        vSemaphoreDelete(ctx->snap_mux);
        ctx->snap_mux = NULL;
    }
    if (ctx->engine_mux != NULL) {
        vSemaphoreDelete(ctx->engine_mux);
        ctx->engine_mux = NULL;
    }
    free(ctx->query_text);
    ctx->query_text = NULL;
    if (ctx->config_strings != NULL) {
        /* Holds copies of app_id, license_key and token; do not leave them on the heap. */
        mbedtls_platform_zeroize(ctx->config_strings, ctx->config_strings_size);
    }
    free(ctx->config_strings);
    ctx->config_strings = NULL;
    ctx->config_strings_size = 0;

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
    switch (cfg->mode) {
        case ESP_LLM_BAIDU_MODE_INTERCOM:
            mode_ops = &baidu_intercom_mode_ops;
            break;
        case ESP_LLM_BAIDU_MODE_AGENT:
            mode_ops = &baidu_agent_mode_ops;
            break;
        default:
            ESP_LOGE(TAG, "Adapter create failed: unsupported mode=%d", (int)cfg->mode);
            return ESP_ERR_INVALID_ARG;
    }

    *out_ctx = NULL;

    esp_llm_baidu_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Adapter create failed: memory allocation failed");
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
        baidu_ctx_cleanup(ctx, false);
        return ret;
    }
    ret = own_config_strings(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Adapter create failed: copy config strings returned %s",
                 esp_err_to_name(ret));
        baidu_ctx_cleanup(ctx, false);
        return ret;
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
            ESP_LOGE(TAG, "Adapter create failed: query buffer allocation failed");
            baidu_ctx_cleanup(ctx, false);
            return ESP_ERR_NO_MEM;
        }
    }

    ret = baidu_validate_streams(&ctx->cfg,
                                 ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT ? &ctx->resolved_scene : NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Adapter create failed: stream configuration is not supported");
        baidu_ctx_cleanup(ctx, false);
        return ret;
    }
    if (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT) {
        /* Reject strings that do not fit the SDK's fixed-size fields now instead of
           failing later with a truncated credential. */
        ret = baidu_agent_check_params(ctx);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Adapter create failed: agent parameters returned %s",
                     esp_err_to_name(ret));
            baidu_ctx_cleanup(ctx, false);
            return ret;
        }
    }

    ctx->evt_group = xEventGroupCreate();
    ctx->snap_mux = xSemaphoreCreateMutex();
    ctx->tts_mux = xSemaphoreCreateMutex();
    ctx->engine_mux = xSemaphoreCreateRecursiveMutex();
    if (ctx->evt_group == NULL || ctx->snap_mux == NULL ||
        ctx->tts_mux == NULL || ctx->engine_mux == NULL) {
        ESP_LOGE(TAG, "Adapter create failed: synchronization object allocation failed");
        baidu_ctx_cleanup(ctx, false);
        return ESP_ERR_NO_MEM;
    }

    baidu_apply_downlink_audio_profile(ctx);
    ctx->tts_session_open = true;
    ret = baidu_activate_ctx(ctx);
    if (ret != ESP_OK) {
        baidu_ctx_cleanup(ctx, false);
        return ret;
    }
    *out_ctx = ctx;
    ESP_LOGI(TAG, "Create '%s': adapter context created", ESP_LLM_ADAPTER_BAIDU);
    return ESP_OK;
}

static esp_err_t baidu_adapter_destroy(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Adapter destroy failed: context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    baidu_ctx_cleanup(ctx, true);
    ESP_LOGI(TAG, "Destroy '%s': adapter context destroyed", ESP_LLM_ADAPTER_BAIDU);
    return ESP_OK;
}

static esp_err_t baidu_adapter_start(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL || ctx->mode_ops == NULL) {
        ESP_LOGE(TAG, "Adapter start failed: context or mode operations are NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->started) {
        return ESP_OK;
    }

    /* Reset per-session state before reopening SDK callbacks. */
    if (baidu_tts_lock(ctx)) {
        ctx->tts_session_open = true;
        ctx->tts_stream_start = false;
        ctx->pcm_bytes = 0;
        ctx->opus_pts_us = 0;
        baidu_tts_unlock(ctx);
    }
    if (baidu_engine_lock(ctx)) {
        memset(ctx->fc_id, 0, sizeof(ctx->fc_id));
        baidu_engine_unlock(ctx);
    }
    ctx->pending_snapshot = false;
    ctx->video_frames = 0;
    ctx->uplink_send_log_count = 0;

    /* A previous stop() silenced SDK callbacks; reopen them for the new session. */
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
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Adapter stop failed: context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->mode_ops == NULL) {
        ESP_LOGE(TAG, "Adapter stop failed: mode operations are NULL");
        return ESP_ERR_INVALID_STATE;
    }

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
    if (ctx == NULL || ctx->mode_ops == NULL || ctx->mode_ops->send_text == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return ctx->mode_ops->send_text(ctx, text);
}

static esp_err_t baidu_adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL || ctx->mode_ops == NULL || ctx->mode_ops->send_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return ctx->mode_ops->send_frame(ctx, frame);
}

static esp_err_t baidu_adapter_send_custom_data(void *adapter_ctx, const char *data)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL || ctx->mode_ops == NULL || ctx->mode_ops->send_custom_data == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ctx->mode_ops->send_custom_data(ctx, data);
}

static esp_err_t baidu_adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)adapter_ctx;
    if (ctx == NULL || ctx->mode_ops == NULL || ctx->mode_ops->cancel_response == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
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
    switch (cfg->mode) {
        case ESP_LLM_BAIDU_MODE_AGENT:
            desc = &s_baidu_agent_desc;
            break;
        case ESP_LLM_BAIDU_MODE_INTERCOM:
            desc = &s_baidu_intercom_desc;
            break;
        default:
            ESP_LOGE(TAG, "Create failed: unsupported mode=%d", (int)cfg->mode);
            return ESP_ERR_INVALID_ARG;
    }
    esp_llm_service_cfg_t service_cfg = cfg->service;
    return esp_llm_service_create(desc, cfg, sizeof(*cfg),
                                  &service_cfg, out_service);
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
    baidu_exit_control(ctx);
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
    /* fc_id is written under the same mutex by the FUNCTION_CALL callback. */
    const char *call_id = (id != NULL && id[0] != '\0') ? id : ctx->fc_id;
    if (call_id[0] == '\0') {
        baidu_exit_control(ctx);
        ESP_LOGE(TAG, "Send function call result failed: no call id is available");
        return ESP_ERR_INVALID_STATE;
    }
    baidu_chat_agent_engine_send_functioncall_result(ctx->engine, call_id, result);
    baidu_exit_control(ctx);
    return ESP_OK;
}

esp_err_t esp_llm_baidu_set_enhance_query(esp_llm_service_t *service,
                                          esp_llm_baidu_enhance_query_t type,
                                          const char *pre_query,
                                          const char *post_query)
{
    if (type < ESP_LLM_BAIDU_ENHANCE_QUERY_NONE || type > ESP_LLM_BAIDU_ENHANCE_QUERY_BOTHWAY) {
        ESP_LOGE(TAG, "Set enhance query failed: type %d is out of range", (int)type);
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_baidu_ctx_t *ctx = NULL;
    esp_err_t ret = baidu_enter_control(service, ESP_LLM_BAIDU_MODE_AGENT, &ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Set enhance query failed: %s", esp_err_to_name(ret));
        return ret;
    }
    baidu_chat_agent_engine_set_enhance_query(ctx->engine, (int)type,
                                              pre_query != NULL ? pre_query : "",
                                              post_query != NULL ? post_query : "");
    baidu_exit_control(ctx);
    return ESP_OK;
}

esp_err_t esp_llm_baidu_backend_acquire(esp_llm_service_t *service,
                                        esp_llm_baidu_backend_t *out_backend)
{
    if (out_backend == NULL) {
        ESP_LOGE(TAG, "Acquire backend failed: out_backend is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (service == NULL) {
        ESP_LOGE(TAG, "Acquire backend failed: service is NULL");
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

    /* Atomically pin the active context owned by service and claim the borrow
       slot so destroy cannot complete and concurrent acquires cannot race. */
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    esp_llm_baidu_ctx_t *ctx = NULL;
    bool already_borrowed = false;
    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_borrowed_ctx != NULL) {
        already_borrowed = true;
    } else if (s_active_ctx != NULL && s_active_ctx == svc_ctx &&
               s_active_ctx->callbacks_enabled) {
        ctx = s_active_ctx;
        ctx->callback_refs++;
        s_borrowed_ctx = ctx;
        s_borrowed_service = service;
        s_borrower_task = self;
    }
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (already_borrowed) {
        ESP_LOGE(TAG, "Acquire backend failed: a borrow is already outstanding");
        return ESP_ERR_INVALID_STATE;
    }
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Acquire backend failed: adapter context is not active");
        return ESP_ERR_INVALID_STATE;
    }
    if (!baidu_engine_lock(ctx)) {
        portENTER_CRITICAL(&s_active_ctx_lock);
        s_borrowed_ctx = NULL;
        s_borrowed_service = NULL;
        s_borrower_task = NULL;
        portEXIT_CRITICAL(&s_active_ctx_lock);
        baidu_callback_exit(ctx);
        ESP_LOGE(TAG, "Acquire backend failed: engine lock is unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    bool backend_ready = ctx->connected && (ctx->cfg.mode == ESP_LLM_BAIDU_MODE_AGENT ? ctx->engine != NULL : ctx->rtc_client != NULL);
    if (!backend_ready) {
        baidu_engine_unlock(ctx);
        portENTER_CRITICAL(&s_active_ctx_lock);
        s_borrowed_ctx = NULL;
        s_borrowed_service = NULL;
        s_borrower_task = NULL;
        portEXIT_CRITICAL(&s_active_ctx_lock);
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

    portENTER_CRITICAL(&s_active_ctx_lock);
    if (s_borrowed_ctx != NULL) {
        if (s_borrowed_ctx == svc_ctx && s_borrowed_service == service &&
            s_borrower_task == self) {
            ctx = s_borrowed_ctx;
            s_borrowed_ctx = NULL;
            s_borrowed_service = NULL;
            s_borrower_task = NULL;
        } else {
            wrong_owner = true;
        }
    }
    portEXIT_CRITICAL(&s_active_ctx_lock);

    if (wrong_owner) {
        ESP_LOGE(TAG, "Release backend failed: service or calling task does not own the borrow");
        return ESP_ERR_INVALID_STATE;
    }
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Release backend failed: no borrow is outstanding");
        return ESP_ERR_INVALID_STATE;
    }
    baidu_engine_unlock(ctx);
    baidu_callback_exit(ctx);
    return ESP_OK;
}
