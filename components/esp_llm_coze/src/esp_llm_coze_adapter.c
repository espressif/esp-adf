/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_log.h"
#include "mbedtls/platform_util.h"

#include "esp_coze_chat.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_coze.h"

static const char *TAG = "ESP_LLM_COZE";

static const char *COZE_DEFAULT_WS_URL = "wss://ws.coze.cn/v1/chat";
static const char *COZE_DEFAULT_CONVERSATION_URL = "https://api.coze.cn/v1/conversation/create";
static const char *COZE_DEFAULT_VOICE_ID = "7426720361733144585";

/* Extra server events the adapter needs on top of the esp_coze defaults. esp_coze
   forwards event types it does not handle as CUSTOMER_DATA (raw JSON). */
static const char *COZE_EVENT_CHAT_CREATED = "conversation.chat.created";
static const char *COZE_EVENT_CHAT_CANCELED = "conversation.chat.canceled";
static const char *s_coze_extra_events[] = {
    "conversation.chat.created",
    "conversation.chat.canceled",
    NULL,
};

typedef struct {
    esp_llm_event_dispatch_cb_t  event_cb;              /*!< Service event dispatch callback */
    void                        *event_ctx;             /*!< Service event callback context */
    esp_llm_downlink_frame_cb_t  downlink_frame;        /*!< Service downlink callback */
    void                        *downlink_frame_ctx;    /*!< Service downlink context */
    esp_llm_coze_cfg_t           cfg;                   /*!< Copied adapter configuration */
    char                        *ws_base_url;           /*!< Owned WebSocket URL */
    char                        *conv_create_base_url;  /*!< Owned REST URL */
    char                        *bot_id;                /*!< Owned bot ID */
    char                        *access_token;          /*!< Owned access token */
    char                        *user_id;               /*!< Owned user ID */
    char                        *voice_id;              /*!< Owned voice ID */
    esp_coze_chat_handle_t       chat;                  /*!< Native Coze chat handle, guarded by chat_lock */
    portMUX_TYPE                 chat_lock;             /*!< Guards chat, chat_users, and initial MEDIA_READY ordering */
    uint32_t                     chat_users;            /*!< In-flight calls that use chat */
    bool                         initial_connected;     /*!< Initial CONNECTED event dispatched (guarded by chat_lock) */
    bool                         media_ready_pending;   /*!< Initial chat.update succeeded (guarded by chat_lock) */
    bool                         media_ready_emitted;   /*!< Initial MEDIA_READY emitted once (guarded by chat_lock) */
    TaskHandle_t volatile ws_task;                      /*!< WebSocket task delivering callbacks, or NULL */
    volatile bool      stopping;                        /*!< stop() is tearing the session down */
    bool               connected;                       /*!< Connection reported up (WebSocket task only) */
    uint32_t           text_sequence;                   /*!< Outbound text event sequence */
    SemaphoreHandle_t  dl_mux;                          /*!< Serializes downlink writes and the TTS state below */
    bool               tts_stream_start;                /*!< True until the first TTS frame of an utterance */
    bool               tts_active;                      /*!< TTS frames written since the last EOS */
    bool               reply_in_flight;                 /*!< A reply turn has started and has not ended yet */
    bool               tts_discard;                     /*!< Drop late TTS of a canceled or interrupted reply */
    bool               downlink_enabled;                /*!< AUDIO_DN stream is enabled */
    bool               downlink_opus;                   /*!< Downlink frames are Opus packets */
    uint32_t           downlink_frame_ms;               /*!< Opus downlink frame duration */
    uint32_t           downlink_rate;
    uint8_t            downlink_channel;
    uint8_t            downlink_bits;
    uint64_t           pcm_bytes;    /*!< PCM/G.711 PTS cursor */
    uint64_t           opus_frames;  /*!< Opus PTS cursor */
} esp_llm_coze_ctx_t;

static const char *coze_optional_str(const char *value, const char *fallback)
{
    return (value != NULL && value[0] != '\0') ? value : fallback;
}

static char *coze_strdup(const char *value)
{
    return value == NULL ? NULL : strdup(value);
}

static void coze_free_config(esp_llm_coze_ctx_t *ctx)
{
    free(ctx->ws_base_url);
    free(ctx->conv_create_base_url);
    free(ctx->bot_id);
    if (ctx->access_token != NULL) {
        mbedtls_platform_zeroize(ctx->access_token, strlen(ctx->access_token));
        free(ctx->access_token);
    }
    free(ctx->user_id);
    free(ctx->voice_id);
    ctx->ws_base_url = NULL;
    ctx->conv_create_base_url = NULL;
    ctx->bot_id = NULL;
    ctx->access_token = NULL;
    ctx->user_id = NULL;
    ctx->voice_id = NULL;
}

/* Take a reference on the chat handle so stop() cannot free it while in use. */
static esp_coze_chat_handle_t coze_chat_acquire(esp_llm_coze_ctx_t *ctx)
{
    portENTER_CRITICAL(&ctx->chat_lock);
    esp_coze_chat_handle_t chat = ctx->chat;
    if (chat != NULL) {
        ctx->chat_users++;
    }
    portEXIT_CRITICAL(&ctx->chat_lock);
    return chat;
}

static void coze_chat_release(esp_llm_coze_ctx_t *ctx)
{
    portENTER_CRITICAL(&ctx->chat_lock);
    if (ctx->chat_users > 0) {
        ctx->chat_users--;
    }
    portEXIT_CRITICAL(&ctx->chat_lock);
}

static void coze_chat_publish(esp_llm_coze_ctx_t *ctx, esp_coze_chat_handle_t chat)
{
    portENTER_CRITICAL(&ctx->chat_lock);
    ctx->chat = chat;
    portEXIT_CRITICAL(&ctx->chat_lock);
}

/* Unpublish the chat handle so no new send or cancel call can acquire it. */
static esp_coze_chat_handle_t coze_chat_detach(esp_llm_coze_ctx_t *ctx)
{
    portENTER_CRITICAL(&ctx->chat_lock);
    esp_coze_chat_handle_t chat = ctx->chat;
    ctx->chat = NULL;
    portEXIT_CRITICAL(&ctx->chat_lock);
    return chat;
}

/* Wait until all in-flight send or cancel calls have released the chat handle. */
static void coze_chat_wait_idle(esp_llm_coze_ctx_t *ctx)
{
    while (true) {
        portENTER_CRITICAL(&ctx->chat_lock);
        uint32_t users = ctx->chat_users;
        portEXIT_CRITICAL(&ctx->chat_lock);
        if (users == 0) {
            break;
        }
        vTaskDelay(1);
    }
}

/* esp_websocket_client cannot stop or destroy itself from its own task. */
static bool coze_on_ws_task(const esp_llm_coze_ctx_t *ctx)
{
    TaskHandle_t ws_task = ctx->ws_task;
    return ws_task != NULL && ws_task == xTaskGetCurrentTaskHandle();
}

static bool coze_dl_lock(esp_llm_coze_ctx_t *ctx)
{
    return ctx->dl_mux != NULL && xSemaphoreTakeRecursive(ctx->dl_mux, portMAX_DELAY) == pdTRUE;
}

static void coze_dl_unlock(esp_llm_coze_ctx_t *ctx)
{
    (void)xSemaphoreGiveRecursive(ctx->dl_mux);
}

static esp_err_t coze_emit_event(esp_llm_coze_ctx_t *ctx,
                                 esp_llm_event_common_id_t common_id,
                                 const char *backend_event_name,
                                 esp_llm_event_payload_type_t payload_type,
                                 esp_llm_role_t role,
                                 bool final,
                                 const void *payload,
                                 size_t payload_len)
{
    if (ctx == NULL || ctx->event_cb == NULL) {
        ESP_LOGE(TAG, "Emit event failed: context or event callback is NULL");
        return ESP_ERR_INVALID_STATE;
    }

    if (payload_len == 0) {
        payload = NULL;
    }

    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = common_id == ESP_LLM_EVENT_NONE ? backend_event_name : NULL,
        .payload_type = payload_type,
        .role = role,
        .last_payload = final,
        .payload = payload,
        .payload_len = payload_len,
    };
    esp_err_t ret = ctx->event_cb(ctx->event_ctx, &event);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Emit event '%s' failed: callback returned %s",
                 backend_event_name != NULL ? backend_event_name : "unknown",
                 esp_err_to_name(ret));
    }
    return ret;
}

static esp_coze_chat_audio_type_t coze_codec_to_native(esp_media_codec_fourcc_t codec)
{
    switch (codec) {
        case ESP_FOURCC_OPUS:
            return ESP_COZE_CHAT_AUDIO_TYPE_OPUS;
        case ESP_FOURCC_ALAW:
            return ESP_COZE_CHAT_AUDIO_TYPE_G711A;
        case ESP_FOURCC_ULAW:
            return ESP_COZE_CHAT_AUDIO_TYPE_G711U;
        case ESP_FOURCC_PCM:
        default:
            return ESP_COZE_CHAT_AUDIO_TYPE_PCM;
    }
}

static uint8_t coze_pcm_bits(esp_media_codec_fourcc_t codec, uint8_t bits_per_sample)
{
    if (codec == ESP_FOURCC_ALAW || codec == ESP_FOURCC_ULAW) {
        return 8U;
    }
    if (bits_per_sample >= 8U) {
        return bits_per_sample;
    }
    return 16U;
}

static uint32_t coze_expected_sample_rate(esp_media_codec_fourcc_t codec)
{
    return (codec == ESP_FOURCC_ALAW || codec == ESP_FOURCC_ULAW) ? 8000U : 16000U;
}

static bool coze_stream_on(const esp_llm_coze_cfg_t *cfg, esp_llm_media_stream_t stream)
{
    return cfg != NULL && stream < ESP_LLM_MEDIA_STREAM_COUNT &&
           cfg->service.streams[stream].enabled;
}

static const esp_media_track_info_t *coze_stream_info(const esp_llm_coze_cfg_t *cfg,
                                                      esp_llm_media_stream_t stream)
{
    return &cfg->service.streams[stream].info;
}

static bool coze_audio_codec_ok(esp_media_codec_fourcc_t codec)
{
    return codec == ESP_FOURCC_OPUS || codec == ESP_FOURCC_ALAW ||
           codec == ESP_FOURCC_ULAW || codec == ESP_FOURCC_PCM;
}

static esp_err_t coze_validate_audio(const esp_media_audio_info_t *audio)
{
    if (!coze_audio_codec_ok(audio->codec) || audio->channel != 1U) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (audio->sample_rate != coze_expected_sample_rate(audio->codec)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (audio->codec == ESP_FOURCC_PCM && audio->bits_per_sample != 16) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t coze_validate_streams(const esp_llm_coze_cfg_t *cfg)
{
    if (coze_stream_on(cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP) ||
        coze_stream_on(cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN)) {
        ESP_LOGE(TAG, "Coze does not support video streams");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (coze_stream_on(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP)) {
        esp_err_t ret = coze_validate_audio(&coze_stream_info(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP)->info.audio);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "AUDIO_UP format is not supported");
            return ret;
        }
    }
    if (coze_stream_on(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN)) {
        esp_err_t ret = coze_validate_audio(&coze_stream_info(cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN)->info.audio);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "AUDIO_DN format is not supported");
            return ret;
        }
    }
    return ESP_OK;
}

static esp_media_codec_fourcc_t coze_stream_codec(const esp_llm_coze_cfg_t *cfg,
                                                  esp_llm_media_stream_t stream,
                                                  esp_media_codec_fourcc_t fallback)
{
    if (coze_stream_on(cfg, stream)) {
        return coze_stream_info(cfg, stream)->info.audio.codec;
    }
    return fallback;
}

static void coze_apply_downlink_profile(esp_llm_coze_ctx_t *ctx)
{
    ctx->downlink_enabled = coze_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    ctx->downlink_opus = false;
    ctx->downlink_frame_ms = ctx->cfg.downlink_frame_size_ms > 0 ? (uint32_t)ctx->cfg.downlink_frame_size_ms : (uint32_t)ESP_LLM_COZE_DEFAULT_DOWNLINK_FRAME_SIZE_MS;
    if (ctx->downlink_enabled) {
        const esp_media_audio_info_t *audio =
            &coze_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN)->info.audio;
        ctx->downlink_opus = audio->codec == ESP_FOURCC_OPUS;
        ctx->downlink_rate = audio->sample_rate;
        ctx->downlink_channel = audio->channel != 0 ? audio->channel : 1U;
        ctx->downlink_bits = coze_pcm_bits(audio->codec, (uint8_t)audio->bits_per_sample);
    } else {
        ctx->downlink_rate = 16000;
        ctx->downlink_channel = 1U;
        ctx->downlink_bits = 16U;
    }
}

/* Caller holds dl_mux. */
static esp_err_t coze_feed_tts(esp_llm_coze_ctx_t *ctx, const void *data, size_t len, bool eos)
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
        ctx->opus_frames = 0;
    }
    if (ctx->downlink_opus) {
        /* Opus payload size says nothing about duration: one callback carries one
           packet of downlink_frame_size_ms, so advance the PTS by frame count. */
        frame.pts = (int64_t)(ctx->opus_frames * ctx->downlink_frame_ms);
        if (frame.size > 0) {
            ctx->opus_frames++;
        }
    } else {
        uint8_t channel = ctx->downlink_channel != 0 ? ctx->downlink_channel : 1U;
        uint8_t bits = ctx->downlink_bits >= 8U ? ctx->downlink_bits : 16U;
        uint32_t rate = ctx->downlink_rate != 0 ? ctx->downlink_rate : 16000U;
        frame.pts = esp_llm_pts_from_pcm(rate, channel, bits, &ctx->pcm_bytes, frame.size);
    }
    ctx->tts_active = !eos;
    return ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

/* Reset the TTS state so the next reply starts with KEY and PTS 0. Writes EOS
   only when a reply is actually playing. With discard, late audio is dropped
   when a reply turn is in flight (even before its first audio packet arrives),
   while a cancel with no reply in flight (e.g. wake-up cancel when idle) does
   not leave tts_discard set for the next turn. Without discard, the turn ends
   and clears both reply_in_flight and tts_discard. */
static bool coze_tts_close(esp_llm_coze_ctx_t *ctx, bool discard)
{
    if (!coze_dl_lock(ctx)) {
        return false;
    }
    bool was_active = ctx->tts_active;
    bool was_in_flight = ctx->reply_in_flight || was_active;
    if (was_active) {
        (void)coze_feed_tts(ctx, NULL, 0, true);
    }
    ctx->tts_active = false;
    ctx->tts_stream_start = true;
    ctx->pcm_bytes = 0;
    ctx->opus_frames = 0;
    if (discard) {
        if (was_in_flight) {
            ctx->tts_discard = true;
        }
    } else {
        ctx->reply_in_flight = false;
        ctx->tts_discard = false;
    }
    coze_dl_unlock(ctx);
    return was_active;
}

/* Start a new reply turn (user utterance/text submitted): allow its audio to play
   and mark a reply as in flight so an early cancel drops late audio. */
static void coze_tts_begin_turn(esp_llm_coze_ctx_t *ctx)
{
    if (coze_dl_lock(ctx)) {
        ctx->reply_in_flight = true;
        ctx->tts_discard = false;
        coze_dl_unlock(ctx);
    }
}

/* Mark that the server is producing a reply without clearing an existing cancel. */
static void coze_tts_mark_in_flight(esp_llm_coze_ctx_t *ctx)
{
    if (coze_dl_lock(ctx)) {
        ctx->reply_in_flight = true;
        coze_dl_unlock(ctx);
    }
}

static void coze_on_audio(const uint8_t *data, int len, void *user_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)user_ctx;
    if (ctx == NULL || data == NULL || len <= 0) {
        ESP_LOGW(TAG, "Audio callback: empty payload ignored");
        return;
    }

    if (!ctx->downlink_enabled || ctx->downlink_frame == NULL) {
        /* AUDIO_DN is disabled: drop TTS silently instead of failing every frame. */
        return;
    }
    if (!coze_dl_lock(ctx)) {
        return;
    }
    ctx->reply_in_flight = true;
    esp_err_t ret = ESP_OK;
    if (!ctx->tts_discard) {
        ret = coze_feed_tts(ctx, data, (size_t)len, false);
    }
    coze_dl_unlock(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Write audio failed: %s", esp_err_to_name(ret));
    }
}

/* Returns true if raw JSON from esp_coze has the requested event_type. */
static bool coze_is_raw_event(const char *raw, const char *event_name)
{
    if (raw == NULL || event_name == NULL || strstr(raw, event_name) == NULL) {
        return false;
    }
    cJSON *root = cJSON_Parse(raw);
    if (root == NULL) {
        return false;
    }
    cJSON *type = cJSON_GetObjectItem(root, "event_type");
    bool matched = cJSON_IsString(type) && type->valuestring != NULL && strcmp(type->valuestring, event_name) == 0;
    cJSON_Delete(root);
    return matched;
}

/* Emit MEDIA_READY once both the initial CONNECTED callback and chat.update have
   completed so subscribers always observe CONNECTED before MEDIA_READY. */
static void coze_try_emit_media_ready(esp_llm_coze_ctx_t *ctx, bool from_connected)
{
    bool should_emit = false;
    portENTER_CRITICAL(&ctx->chat_lock);
    if (from_connected) {
        ctx->initial_connected = true;
    } else {
        ctx->media_ready_pending = true;
    }
    if (ctx->initial_connected && ctx->media_ready_pending &&
        !ctx->media_ready_emitted && !ctx->stopping) {
        ctx->media_ready_emitted = true;
        should_emit = true;
    }
    portEXIT_CRITICAL(&ctx->chat_lock);

    if (should_emit) {
        (void)coze_emit_event(ctx, ESP_LLM_EVENT_MEDIA_READY, "MEDIA_READY",
                              ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                              true, NULL, 0);
    }
}

static void coze_on_ws_event(esp_llm_coze_ctx_t *ctx, const esp_coze_ws_event_t *ws_event)
{
    /* Record the WebSocket task on the earliest callback (WEBSOCKET_EVENT_BEGIN
       or any early error/disconnect) so coze_on_ws_task() works before CONNECTED. */
    ctx->ws_task = xTaskGetCurrentTaskHandle();

    switch (ws_event->event_id) {
        case WEBSOCKET_EVENT_BEGIN:
            break;
        case WEBSOCKET_EVENT_CONNECTED:
            ctx->connected = true;
            (void)coze_tts_close(ctx, false);
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_CONNECTED, "CONNECTED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                  true, NULL, 0);
            /* If start() already finished chat.update before CONNECTED ran here,
               publish MEDIA_READY now so CONNECTED always precedes MEDIA_READY.
               A later reconnect sees media_ready_emitted == true and skips it. */
            coze_try_emit_media_ready(ctx, true);
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
        case WEBSOCKET_EVENT_FINISH:
            /* A server CLOSE ends the client task with CLOSED and FINISH, never
               DISCONNECTED. FINISH during stop() is the requested teardown. */
            if (ctx->connected &&
                (ws_event->event_id == WEBSOCKET_EVENT_DISCONNECTED || !ctx->stopping)) {
                ctx->connected = false;
                (void)coze_tts_close(ctx, false);
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_DISCONNECTED, "DISCONNECTED",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                                      true, NULL, 0);
            }
            if (ws_event->event_id == WEBSOCKET_EVENT_FINISH) {
                /* Last callback from this task. */
                ctx->ws_task = NULL;
            }
            break;
        case WEBSOCKET_EVENT_ERROR: {
            /* Only the event id: the client handle in the SDK payload may be freed
               before a queued subscriber reads it. */
            const int event_id = (int)ws_event->event_id;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "WS_EVENT",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_SYSTEM,
                                  true, &event_id, sizeof(event_id));
            break;
        }
        default:
            /* DATA, BEFORE_CONNECT: one per received frame or attempt; not
               forwarded, so they do not flood the event path. */
            break;
    }
}

static void coze_on_event(esp_coze_chat_event_t event, void *event_data, void *user_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)user_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Event callback failed: context is NULL");
        return;
    }

    switch (event) {
        case ESP_COZE_CHAT_EVENT_WS_EVENT: {
            const esp_coze_ws_event_t *ws_event = (const esp_coze_ws_event_t *)event_data;
            if (ws_event == NULL) {
                ESP_LOGW(TAG, "Event callback: WebSocket event payload is NULL");
                return;
            }
            coze_on_ws_event(ctx, ws_event);
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_SPEECH_STARTED: {
            if (ctx->cfg.mode == ESP_LLM_COZE_MODE_SPEECH_INTERRUPT) {
                /* Server-side barge-in cancels the playing reply: flush it now and
                   drop its in-flight audio instead of waiting for chat.canceled. */
                (void)coze_tts_close(ctx, true);
            }
            const int speech_state = 1;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "SPEECH_STARTED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_USER,
                                  true, &speech_state, sizeof(speech_state));
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_SPEECH_STOPED: {
            /* The user finished a new utterance; its reply is now in flight and must play. */
            coze_tts_begin_turn(ctx);
            const int speech_state = 0;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "SPEECH_STOPPED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_USER,
                                  true, &speech_state, sizeof(speech_state));
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_SUBTITLE_EVENT: {
            coze_tts_mark_in_flight(ctx);
            const char *text = (const char *)event_data;
            if (text != NULL && text[0] != '\0') {
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_TEXT, "SUBTITLE", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                                      ESP_LLM_ROLE_ASSISTANT, false, text, strlen(text));
            }
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_ERROR: {
            const char *error_json = (const char *)event_data;
            const size_t error_len = error_json != NULL ? strlen(error_json) : 0;
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_ERROR, "ERROR", ESP_LLM_EVENT_PAYLOAD_TYPE_JSON,
                                  ESP_LLM_ROLE_SYSTEM, true,
                                  error_len > 0 ? error_json : NULL, error_len);
            break;
        }
        case ESP_COZE_CHAT_EVENT_CHAT_COMPLETED:
            (void)coze_tts_close(ctx, false);
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_FINISHED, "CHAT_COMPLETED",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT, true, NULL, 0);
            break;
        case ESP_COZE_CHAT_EVENT_CHAT_CREATE:
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "CHAT_CREATE",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                  true, NULL, 0);
            break;
        case ESP_COZE_CHAT_EVENT_CHAT_CUSTOMER_DATA: {
            const char *raw = (const char *)event_data;
            if (coze_is_raw_event(raw, COZE_EVENT_CHAT_CREATED)) {
                /* Server created a reply turn before any audio delta arrives. */
                coze_tts_mark_in_flight(ctx);
            } else if (coze_is_raw_event(raw, COZE_EVENT_CHAT_CANCELED)) {
                /* Reply canceled by barge-in or cancel_response(): same closing as
                   CHAT_COMPLETED. esp_llm_event_dispatch() clears backend_event_name
                   for common events, so carry "CHAT_CANCELED" in the text payload. */
                static const char canceled_reason[] = "CHAT_CANCELED";
                (void)coze_tts_close(ctx, false);
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_FINISHED, "CHAT_CANCELED",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT,
                                      true, canceled_reason, strlen(canceled_reason));
            } else if (raw != NULL && raw[0] != '\0') {
                (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "CUSTOMER_DATA",
                                      ESP_LLM_EVENT_PAYLOAD_TYPE_JSON, ESP_LLM_ROLE_SYSTEM,
                                      true, raw, strlen(raw));
            }
            break;
        }
        default:
            (void)coze_emit_event(ctx, ESP_LLM_EVENT_NONE, "COZE_EVENT",
                                  ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                                  true, NULL, 0);
            break;
    }
}

static esp_err_t coze_copy_config(esp_llm_coze_ctx_t *ctx, const esp_llm_coze_cfg_t *cfg)
{
    ctx->cfg = *cfg;
    ctx->cfg.ws_base_url = NULL;
    ctx->cfg.conv_create_base_url = NULL;
    ctx->cfg.bot_id = NULL;
    ctx->cfg.access_token = NULL;
    ctx->cfg.user_id = NULL;
    ctx->cfg.voice_id = NULL;

    const char *ws_url = coze_optional_str(cfg->ws_base_url, COZE_DEFAULT_WS_URL);
    const char *conv_url = coze_optional_str(cfg->conv_create_base_url, COZE_DEFAULT_CONVERSATION_URL);
    const char *user_id = coze_optional_str(cfg->user_id, NULL);
    const char *voice_id = coze_optional_str(cfg->voice_id, COZE_DEFAULT_VOICE_ID);

    ctx->ws_base_url = coze_strdup(ws_url);
    ctx->conv_create_base_url = coze_strdup(conv_url);
    ctx->bot_id = coze_strdup(cfg->bot_id);
    ctx->access_token = coze_strdup(cfg->access_token);
    ctx->user_id = coze_strdup(user_id);
    ctx->voice_id = coze_strdup(voice_id);
    if (ctx->ws_base_url == NULL || ctx->conv_create_base_url == NULL ||
        ctx->bot_id == NULL || ctx->access_token == NULL ||
        (user_id != NULL && ctx->user_id == NULL) || ctx->voice_id == NULL) {
        ESP_LOGE(TAG, "Create failed: Coze configuration string allocation failed");
        coze_free_config(ctx);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t coze_create(const void *adapter_cfg, size_t adapter_cfg_size,
                             const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_coze_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL) {
        ESP_LOGE(TAG, "Create failed: invalid adapter callbacks");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_coze_cfg_t cfg;
    memcpy(&cfg, adapter_cfg, sizeof(cfg));
    cfg.service.name = NULL;
    cfg.service.audio_ai_cfg = (esp_llm_audio_ai_cfg_t) {0};
    cfg.service.downlink_cb = NULL;
    cfg.service.downlink_cb_ctx = NULL;
    if (cfg.bot_id == NULL || cfg.bot_id[0] == '\0' ||
        cfg.access_token == NULL || cfg.access_token[0] == '\0') {
        ESP_LOGE(TAG, "Create failed: Coze bot_id or access_token is empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg.downlink_frame_size_ms < 0 || cfg.downlink_limit_period < 0 ||
        cfg.downlink_max_frame_num < 0 || cfg.websocket_connect_timeout < 0 ||
        cfg.downlink_speech_rate < ESP_LLM_COZE_SPEECH_RATE_MIN ||
        cfg.downlink_speech_rate > ESP_LLM_COZE_SPEECH_RATE_MAX) {
        ESP_LOGE(TAG, "Create failed: Coze downlink or timeout setting is out of range");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t valid = coze_validate_streams(&cfg);
    if (valid != ESP_OK) {
        return valid;
    }

    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Create failed: adapter context allocation failed");
        return ESP_ERR_NO_MEM;
    }
    ctx->dl_mux = xSemaphoreCreateRecursiveMutex();
    if (ctx->dl_mux == NULL) {
        ESP_LOGE(TAG, "Create failed: downlink mutex allocation failed");
        free(ctx);
        return ESP_ERR_NO_MEM;
    }
    portMUX_INITIALIZE(&ctx->chat_lock);
    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    ctx->text_sequence = 1;
    ctx->tts_stream_start = true;

    esp_err_t ret = coze_copy_config(ctx, &cfg);
    if (ret != ESP_OK) {
        vSemaphoreDelete(ctx->dl_mux);
        free(ctx);
        return ret;
    }
    coze_apply_downlink_profile(ctx);
    *out_ctx = ctx;
    return ESP_OK;
}

static esp_err_t coze_destroy(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Destroy failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (coze_on_ws_task(ctx)) {
        ESP_LOGE(TAG, "Destroy failed: called from the Coze WebSocket task (event handler)");
        return ESP_ERR_INVALID_STATE;
    }
    esp_coze_chat_handle_t chat = coze_chat_detach(ctx);
    if (chat != NULL) {
        ctx->stopping = true;
        esp_err_t stop_ret = esp_coze_chat_stop(chat);
        if (stop_ret != ESP_OK) {
            ESP_LOGW(TAG, "Destroy: Coze chat stop returned %s", esp_err_to_name(stop_ret));
        }
        coze_chat_wait_idle(ctx);
        (void)coze_tts_close(ctx, false);
        esp_err_t deinit_ret = esp_coze_chat_deinit(chat);
        if (deinit_ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy failed: Coze chat deinit returned %s", esp_err_to_name(deinit_ret));
            coze_chat_publish(ctx, chat);
            ctx->stopping = false;
            return deinit_ret;
        }
        ctx->stopping = false;
        ctx->connected = false;
        ctx->ws_task = NULL;
    } else {
        coze_chat_wait_idle(ctx);
    }
    coze_free_config(ctx);
    vSemaphoreDelete(ctx->dl_mux);
    free(ctx);
    return ESP_OK;
}

static esp_err_t coze_start(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Start failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (ctx->chat != NULL) {
        ESP_LOGE(TAG, "Start failed: Coze chat is already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_coze_chat_config_t cfg = ESP_COZE_CHAT_DEFAULT_CONFIG();
    cfg.ws_base_url = ctx->ws_base_url;
    cfg.conv_create_base_url = ctx->conv_create_base_url;
    cfg.bot_id = ctx->bot_id;
    cfg.access_token = ctx->access_token;
    cfg.user_id = ctx->user_id;
    cfg.voice_id = ctx->voice_id;
    cfg.mode = ctx->cfg.mode == ESP_LLM_COZE_MODE_NORMAL ? ESP_COZE_CHAT_NORMAL_MODE : ESP_COZE_CHAT_SPEECH_INTERRUPT_MODE;
    cfg.vad_silence_mode = ctx->cfg.vad_mode == ESP_LLM_COZE_VAD_SILENCE_NORMAL ? ESP_COZE_CHAT_VAD_SILENCE_NORMAL_MODE : ESP_COZE_CHAT_VAD_SILENCE_FAST_MODE;
    cfg.uplink_audio_type = coze_codec_to_native(
        coze_stream_codec(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP, ESP_LLM_COZE_DEFAULT_AUDIO_CODEC));
    cfg.downlink_audio_type = coze_codec_to_native(
        coze_stream_codec(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN, ESP_LLM_COZE_DEFAULT_AUDIO_CODEC));
    cfg.downlink_bitrate = (int)(coze_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN) ? coze_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_DN)->info.audio.bitrate : ESP_LLM_COZE_DEFAULT_DOWNLINK_BITRATE);
    if (cfg.downlink_bitrate <= 0) {
        cfg.downlink_bitrate = ESP_LLM_COZE_DEFAULT_DOWNLINK_BITRATE;
    }
    /* Use the same resolved downlink_frame_size_ms as Opus PTS calculation. */
    cfg.downlink_frame_size_ms = (int)ctx->downlink_frame_ms;
    /* Zero keeps the esp_coze default from ESP_COZE_CHAT_DEFAULT_CONFIG(). */
    if (ctx->cfg.downlink_limit_period > 0) {
        cfg.downlink_limit_period = ctx->cfg.downlink_limit_period;
    }
    cfg.downlink_max_frame_num = ctx->cfg.downlink_max_frame_num;
    cfg.downlink_speech_rate = ctx->cfg.downlink_speech_rate;
    /* esp_coze_chat_init() overrides this field with CONFIG_ESP_COZE_WS_CONNECT_TIMEOUT_MS. */
    cfg.websocket_connect_timeout = ctx->cfg.websocket_connect_timeout;
    cfg.enable_subtitle = ctx->cfg.enable_subtitle;
    cfg.subscribe_event = s_coze_extra_events;
    cfg.audio_callback = coze_on_audio;
    cfg.audio_callback_ctx = ctx;
    cfg.event_callback = coze_on_event;
    cfg.event_callback_ctx = ctx;

    /* A reply cut by a disconnect or an earlier stop() must not leak its KEY/PTS
       state into the first reply of this session. */
    if (coze_dl_lock(ctx)) {
        ctx->tts_stream_start = true;
        ctx->tts_active = false;
        ctx->reply_in_flight = false;
        ctx->tts_discard = false;
        ctx->pcm_bytes = 0;
        ctx->opus_frames = 0;
        coze_dl_unlock(ctx);
    }
    portENTER_CRITICAL(&ctx->chat_lock);
    ctx->initial_connected = false;
    ctx->media_ready_pending = false;
    ctx->media_ready_emitted = false;
    portEXIT_CRITICAL(&ctx->chat_lock);
    ctx->stopping = false;
    ctx->connected = false;
    ctx->ws_task = NULL;

    esp_coze_chat_handle_t chat = NULL;
    esp_err_t ret = esp_coze_chat_init(&cfg, &chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: Coze chat init returned %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_coze_chat_start(chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start failed: Coze chat start returned %s", esp_err_to_name(ret));
        ctx->stopping = true;
        (void)esp_coze_chat_stop(chat);
        (void)esp_coze_chat_deinit(chat);
        ctx->stopping = false;
        ctx->connected = false;
        ctx->ws_task = NULL;
        return ret;
    }
    coze_chat_publish(ctx, chat);
    /* chat.update has been sent: publish MEDIA_READY once CONNECTED has also been
       dispatched on the WebSocket task (either right here or from CONNECTED). */
    coze_try_emit_media_ready(ctx, false);
    return ESP_OK;
}

static esp_err_t coze_stop(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Stop failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (coze_on_ws_task(ctx)) {
        /* esp_websocket_client_stop() refuses to run on its own task and the
           following deinit would free the client under it. */
        ESP_LOGE(TAG, "Stop failed: called from the Coze WebSocket task (event handler)");
        return ESP_ERR_INVALID_STATE;
    }
    esp_coze_chat_handle_t chat = coze_chat_detach(ctx);
    if (chat == NULL) {
        return ESP_OK;
    }

    ctx->stopping = true;
    portENTER_CRITICAL(&ctx->chat_lock);
    ctx->media_ready_pending = false;
    portEXIT_CRITICAL(&ctx->chat_lock);
    /* Stop the transport before waiting for chat_users == 0 so any blocking
       send/cancel call unblocks immediately instead of waiting for timeout. */
    esp_err_t ret = esp_coze_chat_stop(chat);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: Coze chat stop returned %s", esp_err_to_name(ret));
    }
    coze_chat_wait_idle(ctx);
    /* Close an active TTS utterance with EOS while the service downlink is still alive. */
    (void)coze_tts_close(ctx, false);
    esp_err_t deinit_ret = esp_coze_chat_deinit(chat);
    if (deinit_ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: Coze chat deinit returned %s", esp_err_to_name(deinit_ret));
        coze_chat_publish(ctx, chat);
        ctx->stopping = false;
        if (ret == ESP_OK) {
            ctx->connected = false;
            ctx->ws_task = NULL;
            ret = deinit_ret;
        }
        return ret;
    }
    ctx->stopping = false;
    ctx->connected = false;
    ctx->ws_task = NULL;
    return ret;
}

static esp_err_t coze_send_text(void *adapter_ctx, const char *text)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL || text == NULL || text[0] == '\0') {
        ESP_LOGE(TAG, "Send text failed: context or text is empty");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *data = cJSON_CreateObject();
    if (root == NULL || data == NULL) {
        cJSON_Delete(root);
        cJSON_Delete(data);
        ESP_LOGE(TAG, "Send text failed: JSON allocation failed");
        return ESP_ERR_NO_MEM;
    }
    char event_id[32];
    int id_len = snprintf(event_id, sizeof(event_id), "llm-text-%lu",
                          (unsigned long)ctx->text_sequence);
    if (id_len <= 0 || (size_t)id_len >= sizeof(event_id) ||
        !cJSON_AddStringToObject(root, "id", event_id) ||
        !cJSON_AddStringToObject(root, "event_type", "conversation.message.create") ||
        !cJSON_AddStringToObject(data, "role", "user") ||
        !cJSON_AddStringToObject(data, "type", "question") ||
        !cJSON_AddStringToObject(data, "content_type", "text") ||
        !cJSON_AddStringToObject(data, "content", text) ||
        !cJSON_AddItemToObject(root, "data", data)) {
        /* data is not owned by root until cJSON_AddItemToObject() succeeds. */
        cJSON_Delete(root);
        cJSON_Delete(data);
        ESP_LOGE(TAG, "Send text failed: JSON construction failed");
        return ESP_ERR_NO_MEM;
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        ESP_LOGE(TAG, "Send text failed: JSON serialization failed");
        return ESP_ERR_NO_MEM;
    }
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        cJSON_free(json);
        ESP_LOGE(TAG, "Send text failed: Coze chat is not running");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_customer_data(chat, json);
    cJSON_free(json);
    if (ret == ESP_OK) {
        ctx->text_sequence++;
        /* A new question: its reply is now in flight and must play even after an earlier cancel. */
        coze_tts_begin_turn(ctx);
    } else {
        ESP_LOGE(TAG, "Send text failed: Coze returned %s", esp_err_to_name(ret));
    }
    coze_chat_release(ctx);
    return ret;
}

static esp_err_t coze_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL || frame == NULL || frame->data == NULL || frame->size == 0) {
        ESP_LOGE(TAG, "Send frame failed: invalid payload");
        return ESP_ERR_INVALID_ARG;
    }
    if (frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (frame->size > INT_MAX) {
        ESP_LOGE(TAG, "Send frame failed: payload is too large");
        return ESP_ERR_INVALID_SIZE;
    }
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        ESP_LOGE(TAG, "Send frame failed: Coze chat is not running");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_audio_data(chat, (char *)frame->data, (int)frame->size);
    coze_chat_release(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send frame failed: Coze returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t coze_send_custom_data(void *adapter_ctx, const char *data)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL || data == NULL || data[0] == '\0') {
        ESP_LOGE(TAG, "Send custom data failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        ESP_LOGE(TAG, "Send custom data failed: Coze chat is not running");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_customer_data(chat, data);
    coze_chat_release(ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send custom data failed: Coze returned %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t coze_cancel_response(void *adapter_ctx)
{
    esp_llm_coze_ctx_t *ctx = (esp_llm_coze_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Cancel response failed: adapter context is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_coze_chat_handle_t chat = coze_chat_acquire(ctx);
    if (chat == NULL) {
        ESP_LOGE(TAG, "Cancel response failed: Coze chat is not running");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_coze_chat_send_audio_cancel(chat);
    if (ret != ESP_OK) {
        coze_chat_release(ctx);
        ESP_LOGE(TAG, "Cancel response failed: Coze returned %s", esp_err_to_name(ret));
        return ret;
    }
    /* Mute now under dl_mux so this cannot interleave with a WebSocket-task write.
       Keep the chat reference until TTS close finishes so stop()/destroy() cannot
       tear down ctx concurrently. */
    (void)coze_tts_close(ctx, true);
    coze_chat_release(ctx);
    return ESP_OK;
}

#define ESP_LLM_COZE_CAPABILITIES  ((esp_llm_capability_t)(                                                    \
                                    ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_TEXT_OUTPUT \
                                    | ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_CANCEL_RESPONSE                   \
                                    | ESP_LLM_CAP_CUSTOM_DATA))

static const esp_llm_adapter_ops_t s_coze_ops = {
    .create           = coze_create,
    .destroy          = coze_destroy,
    .start            = coze_start,
    .stop             = coze_stop,
    .send_text        = coze_send_text,
    .send_frame       = coze_send_frame,
    .send_custom_data = coze_send_custom_data,
    .cancel_response  = coze_cancel_response,
};

static const esp_llm_adapter_desc_t s_coze_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_COZE,
    .capabilities = ESP_LLM_COZE_CAPABILITIES,
    .ops          = &s_coze_ops,
};

esp_err_t esp_llm_coze_create(const esp_llm_coze_cfg_t *cfg,
                              esp_llm_service_t **out_service)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_llm_service_cfg_t service_cfg = cfg->service;
    return esp_llm_service_create(&s_coze_desc, cfg, sizeof(*cfg),
                                  &service_cfg, out_service);
}
