/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_xiaozhi_info.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_xiaozhi_priv.h"

static const char *TAG = "ESP_LLM_XIAOZHI";
static atomic_bool s_xz_instance_active;

#define XZ_CANCEL_LOCK_TIMEOUT_MS  (50)
#define XZ_SEND_DRAIN_TIMEOUT_MS   (500)

static void record_err(esp_err_t *first, esp_err_t err)
{
    if (*first == ESP_OK && err != ESP_OK) {
        *first = err;
    }
}

static bool stream_enabled(const esp_llm_xiaozhi_cfg_t *cfg, esp_llm_media_stream_t stream)
{
    return stream < ESP_LLM_MEDIA_STREAM_COUNT && cfg->service.streams[stream].enabled;
}

static void normalize_audio_defaults(esp_llm_xiaozhi_cfg_t *cfg)
{
    const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP,
        ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < sizeof(audio_streams) / sizeof(audio_streams[0]); i++) {
        esp_llm_media_stream_t stream = audio_streams[i];
        if (!stream_enabled(cfg, stream)) {
            continue;
        }
        esp_media_audio_info_t *audio = &cfg->service.streams[stream].info.info.audio;
        if (audio->sample_rate == 0) {
            audio->sample_rate = ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE;
        }
    }
}

static esp_err_t validate_streams(const esp_llm_xiaozhi_cfg_t *cfg)
{
    if (stream_enabled(cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP) ||
        stream_enabled(cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN) ||
        !stream_enabled(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP) ||
        !stream_enabled(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN)) {
        ESP_LOGE(TAG, "Create failed: Xiaozhi requires two Opus audio streams and no video streams");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP,
        ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < sizeof(audio_streams) / sizeof(audio_streams[0]); i++) {
        esp_llm_media_stream_t stream = audio_streams[i];
        const esp_media_audio_info_t *audio = &cfg->service.streams[stream].info.info.audio;
        if (audio->codec != ESP_FOURCC_OPUS || audio->channel != 1 ||
            audio->sample_rate != ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE) {
            ESP_LOGE(TAG, "Create failed: audio stream %d must be Opus mono 16 kHz", (int)stream);
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    return ESP_OK;
}

static bool valid_listening_mode(esp_xiaozhi_chat_listening_mode_t mode)
{
    return mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_REALTIME ||
           mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO ||
           mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL ||
           mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO_STOP ||
           mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL_STOP ||
           mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_UNKNOWN;
}

static esp_err_t get_ctx(esp_llm_service_t *service, const char *op, esp_llm_xiaozhi_ctx_t **out_ctx)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "%s failed: service is NULL", op);
        return ESP_ERR_INVALID_ARG;
    }
    void *raw = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_XIAOZHI, &raw);
    if (ret != ESP_OK) {
        if (ret == ESP_ERR_INVALID_STATE) {
            ESP_LOGE(TAG, "%s failed: adapter context is unavailable", op);
        } else {
            ESP_LOGE(TAG, "%s failed: %s", op, esp_err_to_name(ret));
        }
        return ret;
    }
    *out_ctx = raw;
    return ESP_OK;
}

static esp_err_t adapter_create(const void *adapter_cfg, size_t adapter_cfg_size,
                                const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_xiaozhi_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL || cbs->downlink_frame == NULL) {
        ESP_LOGE(TAG, "Create failed: configuration, callbacks, or output context is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    esp_llm_xiaozhi_cfg_t cfg;
    memcpy(&cfg, adapter_cfg, sizeof(cfg));
    cfg.service.name = NULL;
    cfg.service.audio_ai_cfg = (esp_llm_audio_ai_cfg_t) {0};
    cfg.service.downlink_cb = NULL;
    cfg.service.downlink_cb_ctx = NULL;
    if (!valid_listening_mode(cfg.listening_mode)) {
        ESP_LOGE(TAG, "Create failed: unsupported listening mode %d", (int)cfg.listening_mode);
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg.transport < ESP_LLM_XIAOZHI_TRANSPORT_AUTO ||
        cfg.transport > ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET) {
        ESP_LOGE(TAG, "Create failed: unsupported transport %d", (int)cfg.transport);
        return ESP_ERR_INVALID_ARG;
    }
    normalize_audio_defaults(&cfg);
    esp_err_t ret = validate_streams(&cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    /* ESP_XIAOZHI_CHAT_EVENTS does not carry a chat handle for filtering. */
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_xz_instance_active, &expected, true)) {
        ESP_LOGE(TAG, "Create failed: another Xiaozhi adapter instance is active");
        return ESP_ERR_INVALID_STATE;
    }

    esp_llm_xiaozhi_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        atomic_store(&s_xz_instance_active, false);
        ESP_LOGE(TAG, "Create failed: no memory");
        return ESP_ERR_NO_MEM;
    }
    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    ctx->cfg = cfg;
    atomic_init(&ctx->audio_channel_open, false);
    atomic_init(&ctx->channel_gen, 0);
    atomic_init(&ctx->media_ready, false);
    atomic_init(&ctx->closing_channel, false);
    atomic_init(&ctx->stopping, false);
    atomic_init(&ctx->inflight_sends, 0);
    atomic_init(&ctx->downlink_eos_pending, false);
    atomic_init(&ctx->downlink_error_logged, false);

    ctx->chat_mutex = xSemaphoreCreateMutex();
    if (ctx->chat_mutex == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for chat mutex");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ctx->event_mutex = xSemaphoreCreateRecursiveMutex();
    if (ctx->event_mutex == NULL) {
        ESP_LOGE(TAG, "Create failed: no memory for event mutex");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    ret = xz_adapter_audio_init(ctx);
    if (ret != ESP_OK) {
        goto fail;
    }
    *out_ctx = ctx;
    return ESP_OK;

fail:
    if (ctx->event_mutex != NULL) {
        vSemaphoreDelete(ctx->event_mutex);
    }
    if (ctx->chat_mutex != NULL) {
        vSemaphoreDelete(ctx->chat_mutex);
    }
    free(ctx);
    atomic_store(&s_xz_instance_active, false);
    return ret;
}

static esp_err_t unregister_transport(esp_llm_xiaozhi_ctx_t *ctx)
{
    if (ctx->transport_event_inst == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = esp_event_handler_instance_unregister(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID,
                                                          ctx->transport_event_inst);
    if (ret == ESP_OK) {
        ctx->transport_event_inst = NULL;
    }
    return ret;
}

static esp_err_t teardown_chat(esp_llm_xiaozhi_ctx_t *ctx, bool emit_eos)
{
    atomic_store(&ctx->stopping, true);
    esp_err_t first_err = ESP_OK;
    if (emit_eos) {
        record_err(&first_err, xz_adapter_feed_downlink(ctx, NULL, 0, true));
    } else {
        xz_adapter_audio_clear(ctx);
    }

    esp_err_t unreg_ret = unregister_transport(ctx);
    record_err(&first_err, unreg_ret);

    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    esp_xiaozhi_chat_handle_t chat = ctx->chat;
    ctx->chat = 0;
    atomic_store(&ctx->audio_channel_open, false);
    atomic_fetch_add(&ctx->channel_gen, 1);
    atomic_store(&ctx->media_ready, false);
    atomic_store(&ctx->closing_channel, false);
    xSemaphoreGive(ctx->chat_mutex);

    esp_err_t deinit_ret = ESP_OK;
    if (chat != 0) {
        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(XZ_SEND_DRAIN_TIMEOUT_MS);
        while (atomic_load(&ctx->inflight_sends) > 0 &&
               (int32_t)(deadline - xTaskGetTickCount()) > 0) {
            vTaskDelay(1);
        }
        if (atomic_load(&ctx->inflight_sends) > 0) {
            deinit_ret = ESP_ERR_TIMEOUT;
            xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
            ctx->chat = chat;
            xSemaphoreGive(ctx->chat_mutex);
            record_err(&first_err, deinit_ret);
            ESP_LOGE(TAG, "Teardown failed: uplink send still active");
        } else {
            deinit_ret = esp_xiaozhi_chat_deinit(chat);
            if (deinit_ret != ESP_OK) {
                xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
                ctx->chat = chat;
                xSemaphoreGive(ctx->chat_mutex);
                record_err(&first_err, deinit_ret);
            }
        }
    }
    ctx->teardown_failed = (unreg_ret != ESP_OK || deinit_ret != ESP_OK);
    return first_err;
}

static esp_err_t adapter_destroy(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Destroy failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = teardown_chat(ctx, false);
    if (ctx->teardown_failed) {
        ESP_LOGE(TAG, "Destroy failed: chat teardown returned %s; retaining adapter context",
                 esp_err_to_name(ret));
        return ret != ESP_OK ? ret : ESP_FAIL;
    }
    xz_adapter_audio_deinit(ctx);
    if (ctx->event_mutex != NULL) {
        vSemaphoreDelete(ctx->event_mutex);
        ctx->event_mutex = NULL;
    }
    if (ctx->chat_mutex != NULL) {
        vSemaphoreDelete(ctx->chat_mutex);
        ctx->chat_mutex = NULL;
    }
    free(ctx);
    atomic_store(&s_xz_instance_active, false);
    return ret;
}

static esp_err_t adapter_start(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Start failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->teardown_failed) {
        ESP_LOGE(TAG, "Start failed: previous chat cleanup did not complete");
        return ESP_ERR_INVALID_STATE;
    }
    if (ctx->chat != 0) {
        ESP_LOGE(TAG, "Start failed: chat is already initialized");
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&ctx->stopping, false);
    atomic_store(&ctx->closing_channel, false);

    esp_xiaozhi_protocol_capabilities_t caps = {
        .mcp = (ctx->cfg.mcp_engine != NULL),
        .mcp_20260728 = (ctx->cfg.mcp_engine != NULL),
        .udp_probe = !ctx->cfg.disable_udp_probe,
        .aec = ctx->cfg.enable_server_aec,
    };
    esp_err_t ret = esp_xiaozhi_protocol_set_capabilities(&caps);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: set capabilities returned %s", esp_err_to_name(ret));
        return ret;
    }

    bool has_mqtt = false;
    bool has_websocket = false;
    if (ctx->cfg.transport == ESP_LLM_XIAOZHI_TRANSPORT_MQTT) {
        has_mqtt = true;
    } else if (ctx->cfg.transport == ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET) {
        has_websocket = true;
    } else {
        esp_xiaozhi_chat_info_t info = {0};
        ret = esp_xiaozhi_chat_get_info(&info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Get chat info failed: %s", esp_err_to_name(ret));
            esp_xiaozhi_chat_free_info(&info);
            return ret;
        }
        has_mqtt = info.has_mqtt_config;
        has_websocket = !info.has_mqtt_config && info.has_websocket_config;
        esp_xiaozhi_chat_free_info(&info);
        if (!has_mqtt && !has_websocket) {
            ESP_LOGE(TAG, "Start failed: server returned neither MQTT nor WebSocket config");
            return ESP_ERR_NOT_FOUND;
        }
    }

    ctx->using_mqtt = has_mqtt;
    esp_xiaozhi_chat_config_t chat_cfg = ESP_XIAOZHI_CHAT_DEFAULT_CONFIG();
    chat_cfg.audio_type = ESP_XIAOZHI_CHAT_AUDIO_TYPE_OPUS;
    chat_cfg.packet_callback = xz_adapter_on_packet;
    chat_cfg.packet_callback_ctx = ctx;
    chat_cfg.event_callback = xz_adapter_on_chat_event;
    chat_cfg.event_callback_ctx = ctx;
    chat_cfg.mcp_engine = ctx->cfg.mcp_engine;
    chat_cfg.owns_mcp_engine = false;
    chat_cfg.has_mqtt_config = has_mqtt;
    chat_cfg.has_websocket_config = has_websocket;

    ret = esp_event_handler_instance_register(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID,
                                              xz_adapter_on_transport_event, ctx, &ctx->transport_event_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: transport event registration returned %s", esp_err_to_name(ret));
        return ret;
    }
    esp_xiaozhi_chat_handle_t chat = 0;
    ret = esp_xiaozhi_chat_init(&chat_cfg, &chat);
    if (ret != ESP_OK) {
        if (unregister_transport(ctx) != ESP_OK) {
            ctx->teardown_failed = true;
        }
        ESP_LOGE(TAG, "Start failed: chat initialization returned %s", esp_err_to_name(ret));
        return ret;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    ctx->chat = chat;
    xSemaphoreGive(ctx->chat_mutex);

    ret = esp_xiaozhi_chat_start(chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: Xiaozhi chat start returned %s", esp_err_to_name(ret));
        (void)teardown_chat(ctx, false);
    }
    return ret;
}

static esp_err_t adapter_stop(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Stop failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = teardown_chat(ctx, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: chat teardown returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL || frame == NULL || frame->data == NULL || frame->size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    esp_xiaozhi_chat_handle_t chat = ctx->chat;
    bool ready = (chat != 0) && atomic_load(&ctx->media_ready) && !atomic_load(&ctx->stopping);
    if (!ready) {
        xSemaphoreGive(ctx->chat_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    atomic_fetch_add(&ctx->inflight_sends, 1);
    xSemaphoreGive(ctx->chat_mutex);

    esp_err_t ret = esp_xiaozhi_chat_send_audio_data(chat, (const char *)frame->data, frame->size);
    atomic_fetch_sub(&ctx->inflight_sends, 1);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Send audio failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(ctx->chat_mutex, pdMS_TO_TICKS(XZ_CANCEL_LOCK_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "Cancel response: chat mutex busy");
        return ESP_ERR_TIMEOUT;
    }
    if (ctx->chat == 0) {
        xSemaphoreGive(ctx->chat_mutex);
        ESP_LOGE(TAG, "Cancel response failed: chat is unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_xiaozhi_chat_send_abort_speaking(
        ctx->chat, ESP_XIAOZHI_CHAT_ABORT_SPEAKING_REASON_WAKE_WORD_DETECTED);
    xSemaphoreGive(ctx->chat_mutex);

    esp_err_t eos_ret = xz_adapter_feed_downlink(ctx, NULL, 0, true);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Cancel response: abort request returned %s", esp_err_to_name(ret));
    }
    return ret != ESP_OK ? ret : eos_ret;
}

static esp_xiaozhi_chat_listening_mode_t listening_mode(const esp_llm_xiaozhi_ctx_t *ctx)
{
    esp_xiaozhi_chat_listening_mode_t mode = ctx->cfg.listening_mode;
    if (mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO_STOP ||
        mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_UNKNOWN) {
        return ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO;
    }
    if (mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL_STOP) {
        return ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL;
    }
    return mode;
}

static bool channel_epoch_valid(esp_llm_xiaozhi_ctx_t *ctx, unsigned int gen)
{
    return !atomic_load(&ctx->stopping) &&
           atomic_load(&ctx->audio_channel_open) &&
           atomic_load(&ctx->channel_gen) == gen;
}

static esp_err_t start_listening_locked(esp_llm_xiaozhi_ctx_t *ctx, bool *emit_ready, unsigned int *out_gen)
{
    *emit_ready = false;
    *out_gen = atomic_load(&ctx->channel_gen);
    if (ctx->chat == 0 || !channel_epoch_valid(ctx, *out_gen)) {
        ESP_LOGE(TAG, "Start listening failed: chat audio channel is unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_xiaozhi_chat_send_start_listening(ctx->chat, listening_mode(ctx));
    if (ret != ESP_OK || !channel_epoch_valid(ctx, *out_gen)) {
        ESP_LOGE(TAG, "Start listening failed: %s",
                 ret != ESP_OK ? esp_err_to_name(ret) : "audio channel closed");
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
    }
    bool was_ready = atomic_exchange(&ctx->media_ready, true);
    if (!channel_epoch_valid(ctx, *out_gen)) {
        atomic_store(&ctx->media_ready, false);
        ESP_LOGW(TAG, "Start listening aborted: audio channel closed concurrently");
        return ESP_ERR_INVALID_STATE;
    }
    if (!was_ready) {
        *emit_ready = true;
    }
    return ESP_OK;
}

static esp_err_t finish_start_listening(esp_llm_xiaozhi_ctx_t *ctx, esp_err_t ret, bool emit_ready,
                                        unsigned int gen)
{
    if (ret != ESP_OK || !emit_ready) {
        return ret;
    }
    xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
    if (!channel_epoch_valid(ctx, gen)) {
        atomic_store(&ctx->media_ready, false);
        xSemaphoreGiveRecursive(ctx->event_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    ret = xz_adapter_emit_event(ctx, ESP_LLM_EVENT_MEDIA_READY, "MEDIA_READY",
                                ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                true, NULL, 0);
    if (ret != ESP_OK) {
        atomic_store(&ctx->media_ready, false);
    }
    xSemaphoreGiveRecursive(ctx->event_mutex);
    return ret;
}

#define ESP_LLM_XIAOZHI_CAPABILITIES  \
    ((esp_llm_capability_t)(ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_TEXT_OUTPUT | ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_CANCEL_RESPONSE))

static const esp_llm_adapter_ops_t s_xz_ops = {
    .create          = adapter_create,
    .destroy         = adapter_destroy,
    .start           = adapter_start,
    .stop            = adapter_stop,
    .send_frame      = adapter_send_frame,
    .cancel_response = adapter_cancel_response,
};

static const esp_llm_adapter_desc_t s_xz_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_XIAOZHI,
    .capabilities = ESP_LLM_XIAOZHI_CAPABILITIES,
    .ops          = &s_xz_ops,
};

esp_err_t esp_llm_xiaozhi_create(const esp_llm_xiaozhi_cfg_t *cfg, esp_llm_service_t **out_service)
{
    if (out_service == NULL) {
        ESP_LOGE(TAG, "Create failed: output service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_service = NULL;
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: configuration is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_llm_xiaozhi_cfg_t normalized = *cfg;
    normalize_audio_defaults(&normalized);
    esp_llm_service_cfg_t service_cfg = normalized.service;
    return esp_llm_service_create(&s_xz_desc, &normalized, sizeof(normalized), &service_cfg, out_service);
}

esp_err_t esp_llm_xiaozhi_begin_voice_session(esp_llm_service_t *service, const char *wake_word)
{
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Open voice session", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    if (wake_word == NULL || wake_word[0] == '\0') {
        ESP_LOGE(TAG, "Open voice session failed: wake word is empty");
        return ESP_ERR_INVALID_ARG;
    }

    bool emit_ready = false;
    unsigned int gen = 0;
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    if (ctx->chat == 0) {
        xSemaphoreGive(ctx->chat_mutex);
        ESP_LOGE(TAG, "Open voice session failed: chat is not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    if (!atomic_load(&ctx->audio_channel_open)) {
        xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
        unsigned int open_gen = atomic_load(&ctx->channel_gen);
        xSemaphoreGiveRecursive(ctx->event_mutex);

        esp_xiaozhi_chat_audio_t hello = {
            .sample_rate = ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE,
            .frame_duration = ESP_LLM_XIAOZHI_DEFAULT_DOWNLINK_FRAME_SIZE_MS,
        };
        ret = esp_xiaozhi_chat_open_audio_channel(ctx->chat, &hello, NULL, 0);
        if (ret != ESP_OK) {
            xSemaphoreGive(ctx->chat_mutex);
            ESP_LOGE(TAG, "Open voice session failed: audio channel open returned %s", esp_err_to_name(ret));
            return ret;
        }
        esp_xiaozhi_chat_audio_t negotiated = {0};
        ret = esp_xiaozhi_chat_get_audio_params(ctx->chat, &negotiated);
        if (ret != ESP_OK ||
            negotiated.sample_rate != ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE ||
            (negotiated.channels != 0 && negotiated.channels != 1) ||
            (negotiated.format != NULL && strcmp(negotiated.format, "opus") != 0)) {
            ESP_LOGE(TAG, "Open voice session failed: server negotiated unsupported audio (%s, %d Hz, %d ch)",
                     negotiated.format != NULL ? negotiated.format : "null",
                     negotiated.sample_rate, negotiated.channels);
            atomic_store(&ctx->audio_channel_open, false);
            atomic_fetch_add(&ctx->channel_gen, 1);
            atomic_store(&ctx->media_ready, false);
            if (!ctx->using_mqtt) {
                atomic_store(&ctx->closing_channel, true);
            }
            if (esp_xiaozhi_chat_close_audio_channel(ctx->chat) != ESP_OK && !ctx->using_mqtt) {
                atomic_store(&ctx->closing_channel, false);
            }
            xSemaphoreGive(ctx->chat_mutex);
            return ret != ESP_OK ? ret : ESP_ERR_NOT_SUPPORTED;
        }
        xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
        bool still_open = !atomic_load(&ctx->stopping) &&
                          atomic_load(&ctx->channel_gen) == open_gen &&
                          esp_xiaozhi_chat_is_audio_channel_opened(ctx->chat);
        if (still_open) {
            atomic_store(&ctx->audio_channel_open, true);
        } else {
            atomic_store(&ctx->audio_channel_open, false);
            atomic_store(&ctx->media_ready, false);
        }
        xSemaphoreGiveRecursive(ctx->event_mutex);
        if (!still_open) {
            if (esp_xiaozhi_chat_is_audio_channel_opened(ctx->chat)) {
                if (!ctx->using_mqtt) {
                    atomic_store(&ctx->closing_channel, true);
                }
                if (esp_xiaozhi_chat_close_audio_channel(ctx->chat) != ESP_OK && !ctx->using_mqtt) {
                    atomic_store(&ctx->closing_channel, false);
                }
            }
            xSemaphoreGive(ctx->chat_mutex);
            ESP_LOGW(TAG, "Open voice session aborted: audio channel closed concurrently");
            return ESP_ERR_INVALID_STATE;
        }
    }
    ret = esp_xiaozhi_chat_send_wake_word(ctx->chat, wake_word);
    if (ret == ESP_OK) {
        ret = start_listening_locked(ctx, &emit_ready, &gen);
    } else {
        ESP_LOGE(TAG, "Open voice session failed: wake word request returned %s", esp_err_to_name(ret));
    }
    xSemaphoreGive(ctx->chat_mutex);
    return finish_start_listening(ctx, ret, emit_ready, gen);
}

esp_err_t esp_llm_xiaozhi_start_listening(esp_llm_service_t *service)
{
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Start listening", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    bool emit_ready = false;
    unsigned int gen = 0;
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    ret = start_listening_locked(ctx, &emit_ready, &gen);
    xSemaphoreGive(ctx->chat_mutex);
    return finish_start_listening(ctx, ret, emit_ready, gen);
}

esp_err_t esp_llm_xiaozhi_stop_listening(esp_llm_service_t *service)
{
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Stop listening", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    unsigned int gen = atomic_load(&ctx->channel_gen);
    if (ctx->chat == 0 || !channel_epoch_valid(ctx, gen)) {
        xSemaphoreGive(ctx->chat_mutex);
        ESP_LOGE(TAG, "Stop listening failed: chat audio channel is unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&ctx->media_ready, false);
    ret = esp_xiaozhi_chat_send_stop_listening(ctx->chat);
    xSemaphoreGive(ctx->chat_mutex);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop listening failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_llm_xiaozhi_close_audio_channel(esp_llm_service_t *service)
{
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Close audio channel", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }

    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    if (ctx->chat == 0) {
        xSemaphoreGive(ctx->chat_mutex);
        ESP_LOGE(TAG, "Close audio channel failed: chat is not created");
        return ESP_ERR_INVALID_STATE;
    }
    bool was_open = atomic_exchange(&ctx->audio_channel_open, false);
    atomic_fetch_add(&ctx->channel_gen, 1);
    atomic_store(&ctx->media_ready, false);
    bool suppress_disconnect = !ctx->using_mqtt && was_open;
    if (suppress_disconnect) {
        atomic_store(&ctx->closing_channel, true);
    }
    esp_err_t close_ret = esp_xiaozhi_chat_close_audio_channel(ctx->chat);
    if (close_ret != ESP_OK && suppress_disconnect) {
        atomic_store(&ctx->closing_channel, false);
    }
    xSemaphoreGive(ctx->chat_mutex);
    if (close_ret != ESP_OK) {
        ESP_LOGE(TAG, "Close audio channel failed: %s", esp_err_to_name(close_ret));
    }

    esp_err_t eos_ret = xz_adapter_feed_downlink(ctx, NULL, 0, true);
    return close_ret != ESP_OK ? close_ret : eos_ret;
}

esp_err_t esp_llm_xiaozhi_get_chat(esp_llm_service_t *service, esp_xiaozhi_chat_handle_t *out_chat)
{
    if (out_chat == NULL) {
        ESP_LOGE(TAG, "Get chat failed: output chat is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_chat = 0;
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Get chat", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    esp_xiaozhi_chat_handle_t chat = ctx->chat;
    xSemaphoreGive(ctx->chat_mutex);
    if (chat == 0) {
        ESP_LOGE(TAG, "Get chat failed: chat is not created");
        return ESP_ERR_INVALID_STATE;
    }
    *out_chat = chat;
    return ESP_OK;
}

esp_err_t esp_llm_xiaozhi_flush_downlink_eos(esp_llm_service_t *service)
{
    esp_llm_xiaozhi_ctx_t *ctx = NULL;
    esp_err_t ret = get_ctx(service, "Flush downlink EOS", &ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    return xz_adapter_flush_downlink_eos(ctx);
}
