/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_xiaozhi_info.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_xiaozhi_priv.h"

static const char *TAG = "ESP_LLM_XIAOZHI";
static atomic_bool s_xz_instance_active;

#define XZ_CANCEL_LOCK_TIMEOUT_MS  (50)
#define XZ_SEND_DRAIN_TIMEOUT_MS   (500)

static void normalize_audio_defaults(esp_llm_xiaozhi_cfg_t *cfg)
{
    static const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP,
        ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < 2; i++) {
        esp_llm_stream_cfg_t *s = &cfg->service.streams[audio_streams[i]];
        if (s->enabled && s->info.info.audio.sample_rate == 0) {
            s->info.info.audio.sample_rate = ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE;
        }
    }
}

static esp_err_t validate_streams(const esp_llm_xiaozhi_cfg_t *cfg)
{
    const esp_media_track_info_t *up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    const esp_media_track_info_t *dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    if (esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL ||
        esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) != NULL ||
        up == NULL || dn == NULL) {
        ESP_LOGE(TAG, "Create failed: Xiaozhi requires two Opus audio streams and no video streams");
        return ESP_ERR_NOT_SUPPORTED;
    }
    const esp_media_track_info_t *tracks[2] = {up, dn};
    for (size_t i = 0; i < 2; i++) {
        const esp_media_audio_info_t *audio = &tracks[i]->info.audio;
        if (audio->codec != ESP_FOURCC_OPUS || audio->channel != 1 ||
            audio->sample_rate != ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE) {
            ESP_LOGE(TAG, "Create failed: %s must be Opus mono 16 kHz", i == 0 ? "AUDIO_UP" : "AUDIO_DN");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    return ESP_OK;
}

static bool valid_opus_rate(int sample_rate)
{
    return sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
           sample_rate == 24000 || sample_rate == 48000;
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
        ESP_LOGE(TAG, "%s failed: %s", op, esp_err_to_name(ret));
        return ret;
    }
    *out_ctx = raw;
    return ESP_OK;
}

static esp_err_t close_channel_locked(esp_llm_xiaozhi_ctx_t *ctx)
{
    bool opened = esp_xiaozhi_chat_is_audio_channel_opened(ctx->chat);
    atomic_fetch_add(&ctx->channel_gen, 1);
    atomic_store(&ctx->audio_channel_open, false);
    atomic_store(&ctx->media_ready, false);
    if (!opened) {
        return ESP_OK;
    }
    bool suppress = !ctx->using_mqtt;
    if (suppress) {
        atomic_store(&ctx->closing_channel, true);
    }
    esp_err_t ret = esp_xiaozhi_chat_close_audio_channel(ctx->chat);
    if (ret != ESP_OK && suppress) {
        atomic_store(&ctx->closing_channel, false);
    }
    return ret;
}

static esp_err_t adapter_create(const void *adapter_cfg, size_t adapter_cfg_size,
                                const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_xiaozhi_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL || cbs->downlink_frame == NULL) {
        ESP_LOGE(TAG, "Create failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    const esp_llm_xiaozhi_cfg_t *cfg = (const esp_llm_xiaozhi_cfg_t *)adapter_cfg;
    if (!valid_listening_mode(cfg->listening_mode) ||
        cfg->transport < ESP_LLM_XIAOZHI_TRANSPORT_AUTO ||
        cfg->transport > ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET) {
        ESP_LOGE(TAG, "Create failed: unsupported listening mode or transport");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = validate_streams(cfg);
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
        return ESP_ERR_NO_MEM;
    }
    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    ctx->mcp_engine = cfg->mcp_engine;
    ctx->listening_mode = cfg->listening_mode;
    ctx->transport = cfg->transport;
    ctx->enable_server_aec = cfg->enable_server_aec;
    ctx->disable_udp_probe = cfg->disable_udp_probe;
    atomic_init(&ctx->channel_gen, 0);
    atomic_init(&ctx->audio_channel_open, false);
    atomic_init(&ctx->media_ready, false);
    atomic_init(&ctx->closing_channel, false);
    atomic_init(&ctx->stopping, false);
    atomic_init(&ctx->downlink_eos_pending, false);
    atomic_init(&ctx->downlink_error_logged, false);

    ctx->chat_mutex = xSemaphoreCreateMutex();
    ctx->event_mutex = xSemaphoreCreateRecursiveMutex();
    if (ctx->chat_mutex == NULL || ctx->event_mutex == NULL) {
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

static esp_err_t teardown_chat(esp_llm_xiaozhi_ctx_t *ctx, bool emit_eos)
{
    atomic_store(&ctx->stopping, true);
    esp_err_t first_err = ESP_OK;

    if (ctx->transport_event_inst != NULL) {
        esp_err_t ret = esp_event_handler_instance_unregister(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID,
                                                              ctx->transport_event_inst);
        if (ret == ESP_OK) {
            ctx->transport_event_inst = NULL;
        } else if (first_err == ESP_OK) {
            first_err = ret;
        }
    }

    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    esp_xiaozhi_chat_handle_t chat = ctx->chat;
    ctx->chat = 0;
    atomic_fetch_add(&ctx->channel_gen, 1);
    atomic_store(&ctx->audio_channel_open, false);
    atomic_store(&ctx->media_ready, false);
    atomic_store(&ctx->closing_channel, false);
    TickType_t start_tick = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(XZ_SEND_DRAIN_TIMEOUT_MS);
    while (ctx->inflight_sends > 0 && (xTaskGetTickCount() - start_tick) < timeout_ticks) {
        xSemaphoreGive(ctx->chat_mutex);
        vTaskDelay(1);
        xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    }
    if (ctx->inflight_sends > 0) {
        uint32_t inflight = ctx->inflight_sends;
        ctx->chat = chat;
        xSemaphoreGive(ctx->chat_mutex);
        ESP_LOGE(TAG, "Teardown timed out waiting for %" PRIu32 " inflight uplink send(s)", inflight);
        return first_err != ESP_OK ? first_err : ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(ctx->chat_mutex);

    if (chat != 0) {
        esp_err_t ret = esp_xiaozhi_chat_deinit(chat);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Chat deinit failed: %s", esp_err_to_name(ret));
            xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
            ctx->chat = chat;
            xSemaphoreGive(ctx->chat_mutex);
            return first_err != ESP_OK ? first_err : ret;
        }
    }
    if (emit_eos) {
        (void)xz_adapter_feed_downlink(ctx, NULL, 0, true);
    }
    xz_adapter_audio_clear(ctx);
    return first_err;
}

static esp_err_t adapter_destroy(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = teardown_chat(ctx, false);
    if (ret != ESP_OK || ctx->chat != 0 || ctx->transport_event_inst != NULL) {
        return ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
    }
    xz_adapter_audio_deinit(ctx);
    if (ctx->event_mutex != NULL) {
        vSemaphoreDelete(ctx->event_mutex);
    }
    if (ctx->chat_mutex != NULL) {
        vSemaphoreDelete(ctx->chat_mutex);
    }
    free(ctx);
    atomic_store(&s_xz_instance_active, false);
    return ESP_OK;
}

static esp_err_t adapter_start(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (ctx->chat != 0 || ctx->transport_event_inst != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xz_adapter_audio_clear(ctx);
    atomic_store(&ctx->stopping, false);
    atomic_store(&ctx->closing_channel, false);

    esp_xiaozhi_protocol_capabilities_t caps = {
        .mcp = (ctx->mcp_engine != NULL),
        .mcp_20260728 = (ctx->mcp_engine != NULL),
        .udp_probe = !ctx->disable_udp_probe,
        .aec = ctx->enable_server_aec,
    };
    esp_err_t ret = esp_xiaozhi_protocol_set_capabilities(&caps);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: set capabilities returned %s", esp_err_to_name(ret));
        return ret;
    }

    bool has_mqtt = (ctx->transport == ESP_LLM_XIAOZHI_TRANSPORT_MQTT);
    bool has_websocket = (ctx->transport == ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET);
    if (ctx->transport == ESP_LLM_XIAOZHI_TRANSPORT_AUTO) {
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
    chat_cfg.mcp_engine = ctx->mcp_engine;
    chat_cfg.owns_mcp_engine = false;
    chat_cfg.has_mqtt_config = has_mqtt;
    chat_cfg.has_websocket_config = has_websocket;

    ret = esp_event_handler_instance_register(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID,
                                              xz_adapter_on_transport_event, ctx, &ctx->transport_event_inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: transport event register returned %s", esp_err_to_name(ret));
        return ret;
    }
    esp_xiaozhi_chat_handle_t chat = 0;
    ret = esp_xiaozhi_chat_init(&chat_cfg, &chat);
    if (ret != ESP_OK) {
        (void)teardown_chat(ctx, false);
        ESP_LOGE(TAG, "Start failed: chat init returned %s", esp_err_to_name(ret));
        return ret;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    ctx->chat = chat;
    xSemaphoreGive(ctx->chat_mutex);

    ret = esp_xiaozhi_chat_start(chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: chat start returned %s", esp_err_to_name(ret));
        (void)teardown_chat(ctx, false);
    }
    return ret;
}

static esp_err_t adapter_stop(void *adapter_ctx)
{
    esp_err_t ret = teardown_chat((esp_llm_xiaozhi_ctx_t *)adapter_ctx, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: chat teardown returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    esp_xiaozhi_chat_handle_t chat = 0;
    if (ctx->chat != 0 && atomic_load(&ctx->media_ready) && !atomic_load(&ctx->stopping)) {
        chat = ctx->chat;
        ctx->inflight_sends++;
    }
    xSemaphoreGive(ctx->chat_mutex);
    if (chat == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_xiaozhi_chat_send_audio_data(chat, (const char *)frame->data, frame->size);
    xSemaphoreTake(ctx->chat_mutex, portMAX_DELAY);
    ctx->inflight_sends--;
    xSemaphoreGive(ctx->chat_mutex);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Send audio failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_xiaozhi_ctx_t *ctx = adapter_ctx;
    if (xSemaphoreTake(ctx->chat_mutex, pdMS_TO_TICKS(XZ_CANCEL_LOCK_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "Cancel response: chat mutex busy");
        return ESP_ERR_TIMEOUT;
    }
    if (ctx->chat == 0) {
        xSemaphoreGive(ctx->chat_mutex);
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
    if (ctx->listening_mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO_STOP ||
        ctx->listening_mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_UNKNOWN) {
        return ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO;
    }
    if (ctx->listening_mode == ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL_STOP) {
        return ESP_XIAOZHI_CHAT_LISTENING_MODE_MANUAL;
    }
    return ctx->listening_mode;
}

static esp_err_t start_listening_locked(esp_llm_xiaozhi_ctx_t *ctx, bool *emit_ready, unsigned int *out_gen)
{
    *emit_ready = false;
    *out_gen = atomic_load(&ctx->channel_gen);
    if (ctx->chat == 0 || atomic_load(&ctx->stopping) || !atomic_load(&ctx->audio_channel_open)) {
        ESP_LOGE(TAG, "Start listening failed: chat audio channel is unavailable");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_xiaozhi_chat_send_start_listening(ctx->chat, listening_mode(ctx));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start listening failed: %s", esp_err_to_name(ret));
        return ret;
    }
    xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
    if (atomic_load(&ctx->stopping) || !atomic_load(&ctx->audio_channel_open) ||
        atomic_load(&ctx->channel_gen) != *out_gen) {
        xSemaphoreGiveRecursive(ctx->event_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (!atomic_exchange(&ctx->media_ready, true)) {
        *emit_ready = true;
    }
    xSemaphoreGiveRecursive(ctx->event_mutex);
    return ESP_OK;
}

static esp_err_t finish_start_listening(esp_llm_xiaozhi_ctx_t *ctx, esp_err_t ret,
                                        bool emit_ready, unsigned int gen)
{
    if (ret != ESP_OK || !emit_ready) {
        return ret;
    }
    xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
    bool valid = !atomic_load(&ctx->stopping) &&
                 atomic_load(&ctx->audio_channel_open) &&
                 atomic_load(&ctx->channel_gen) == gen;
    if (!valid) {
        atomic_store(&ctx->media_ready, false);
        xSemaphoreGiveRecursive(ctx->event_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    ret = xz_adapter_emit_event(ctx, ESP_LLM_EVENT_MEDIA_READY, "MEDIA_READY",
                                ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                true, NULL, 0);
    if (ret != ESP_OK && atomic_load(&ctx->channel_gen) == gen) {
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
    if (cfg == NULL || out_service == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg or out_service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_service = NULL;
    esp_llm_xiaozhi_cfg_t normalized = *cfg;
    normalize_audio_defaults(&normalized);
    return esp_llm_service_create(&s_xz_desc, &normalized, sizeof(normalized), &normalized.service, out_service);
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
        return ESP_ERR_INVALID_STATE;
    }
    if (!atomic_load(&ctx->audio_channel_open)) {
        unsigned int open_gen = atomic_load(&ctx->channel_gen);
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
            !valid_opus_rate(negotiated.sample_rate) ||
            (negotiated.channels != 0 && negotiated.channels != 1) ||
            (negotiated.format != NULL && strcmp(negotiated.format, "opus") != 0)) {
            ESP_LOGE(TAG, "Open voice session failed: unsupported audio (%s, %d Hz, %d ch)",
                     negotiated.format != NULL ? negotiated.format : "null",
                     negotiated.sample_rate, negotiated.channels);
            (void)close_channel_locked(ctx);
            xSemaphoreGive(ctx->chat_mutex);
            return ret != ESP_OK ? ret : ESP_ERR_NOT_SUPPORTED;
        }
        xSemaphoreTakeRecursive(ctx->event_mutex, portMAX_DELAY);
        bool still_open = !atomic_load(&ctx->stopping) &&
                          atomic_load(&ctx->channel_gen) == open_gen &&
                          esp_xiaozhi_chat_is_audio_channel_opened(ctx->chat);
        if (still_open) {
            atomic_store(&ctx->audio_channel_open, true);
        }
        xSemaphoreGiveRecursive(ctx->event_mutex);
        if (!still_open) {
            (void)close_channel_locked(ctx);
            xSemaphoreGive(ctx->chat_mutex);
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
    if (ctx->chat == 0 || atomic_load(&ctx->stopping) || !atomic_load(&ctx->audio_channel_open)) {
        xSemaphoreGive(ctx->chat_mutex);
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
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t close_ret = close_channel_locked(ctx);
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
