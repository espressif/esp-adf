/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_check.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "esp_coze_chat_priv.h"

static const char *TAG = ESP_COZE_TAG;

#define WS_SEND_RETRY_DEFAULT   3
#define WS_SEND_RETRY_DELAY_MS  50
#define WS_SEND_TIMEOUT_MS      (5 * 1000)

#define COZE_DOWNLINK_MAX_FRAME_NUM_OPUS_DEFAULT  18
#define COZE_DOWNLINK_MAX_FRAME_NUM_PCM_DEFAULT   25

static inline const char *codec_name(esp_coze_chat_audio_type_t t)
{
    switch (t) {
        case ESP_COZE_CHAT_AUDIO_TYPE_OPUS:
            return "opus";
        case ESP_COZE_CHAT_AUDIO_TYPE_G711A:
            return "g711a";
        case ESP_COZE_CHAT_AUDIO_TYPE_G711U:
            return "g711u";
        case ESP_COZE_CHAT_AUDIO_TYPE_PCM:  /* fallthrough */
        default:
            return "pcm";
    }
}

static inline int audio_sample_rate(esp_coze_chat_audio_type_t t)
{
    return (t == ESP_COZE_CHAT_AUDIO_TYPE_G711A ||
            t == ESP_COZE_CHAT_AUDIO_TYPE_G711U)
               ? 8000
               : 16000;
}

static esp_err_t chat_send_text(coze_chat_t *chat, uint32_t expected_seq,
                                const char *json, int len,
                                int retries, int delay_ms, int timeout_ms,
                                const char *op)
{
    esp_err_t err = coze_env_ws_send_text_retry(chat->transport, expected_seq, json, len,
                                                retries, delay_ms, timeout_ms, op);
    if (err == ESP_OK) {
        esp_coze_dbg_ws_tx(op, json, len);
    }
    return err;
}

/* ---- chat.update payload builders (chat-only) ----------------------------- */

static cJSON *build_input_audio(coze_chat_t *chat)
{
    cJSON *input_audio = cJSON_CreateObject();
    if (input_audio == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(input_audio, "format", "pcm");
    cJSON_AddStringToObject(input_audio, "codec", codec_name(chat->config.uplink_audio_type));
    cJSON_AddNumberToObject(input_audio, "sample_rate", audio_sample_rate(chat->config.uplink_audio_type));
    cJSON_AddNumberToObject(input_audio, "channel", 1);
    cJSON_AddNumberToObject(input_audio, "bit_depth", 16);
    return input_audio;
}

static cJSON *build_output_audio(coze_chat_t *chat)
{
    const esp_coze_chat_config_t *cfg = &chat->config;
    bool is_opus = (cfg->downlink_audio_type == ESP_COZE_CHAT_AUDIO_TYPE_OPUS);

    int max_frame_num = cfg->downlink_max_frame_num > 0
                            ? cfg->downlink_max_frame_num
                            : (is_opus ? COZE_DOWNLINK_MAX_FRAME_NUM_OPUS_DEFAULT
                                       : COZE_DOWNLINK_MAX_FRAME_NUM_PCM_DEFAULT);

    cJSON *output_audio = cJSON_CreateObject();
    if (output_audio == NULL) {
        return NULL;
    }
    cJSON_AddStringToObject(output_audio, "codec", codec_name(cfg->downlink_audio_type));

    if (is_opus) {
        cJSON *opus_config = cJSON_CreateObject();
        if (opus_config == NULL) {
            cJSON_Delete(output_audio);
            return NULL;
        }
        cJSON_AddNumberToObject(opus_config, "bitrate", cfg->downlink_bitrate);
        cJSON_AddNumberToObject(opus_config, "frame_size_ms", cfg->downlink_frame_size_ms);
        cJSON *limit = cJSON_CreateObject();
        if (limit == NULL) {
            cJSON_Delete(opus_config);
            cJSON_Delete(output_audio);
            return NULL;
        }
        cJSON_AddNumberToObject(limit, "period", cfg->downlink_limit_period);
        cJSON_AddNumberToObject(limit, "max_frame_num", max_frame_num);
        cJSON_AddItemToObject(opus_config, "limit_config", limit);
        cJSON_AddItemToObject(output_audio, "opus_config", opus_config);
    } else {
        cJSON *pcm_config = cJSON_CreateObject();
        if (pcm_config == NULL) {
            cJSON_Delete(output_audio);
            return NULL;
        }
        cJSON_AddNumberToObject(pcm_config, "sample_rate",
                                cfg->downlink_audio_type == ESP_COZE_CHAT_AUDIO_TYPE_PCM ? 16000 : 8000);
        cJSON_AddNumberToObject(pcm_config, "frame_size_ms", cfg->downlink_frame_size_ms);
        cJSON *limit = cJSON_CreateObject();
        if (limit == NULL) {
            cJSON_Delete(pcm_config);
            cJSON_Delete(output_audio);
            return NULL;
        }
        cJSON_AddNumberToObject(limit, "period", cfg->downlink_limit_period);
        cJSON_AddNumberToObject(limit, "max_frame_num", max_frame_num);
        cJSON_AddItemToObject(pcm_config, "limit_config", limit);
        cJSON_AddItemToObject(output_audio, "pcm_config", pcm_config);
    }
    cJSON_AddNumberToObject(output_audio, "speech_rate", cfg->downlink_speech_rate);
    if (chat->voice_id) {
        cJSON_AddStringToObject(output_audio, "voice_id", chat->voice_id);
    }
    return output_audio;
}

static cJSON *build_event_subscriptions(coze_chat_t *chat)
{
    static const char *defaults[] = {
        "conversation.audio.delta",
        "conversation.chat.completed",
        "input_audio_buffer.speech_started",
        "input_audio_buffer.speech_stopped",
        "conversation.chat.requires_action",
        "chat.created",
        "error",
    };
    cJSON *arr = cJSON_CreateArray();
    if (arr == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        cJSON *s = cJSON_CreateString(defaults[i]);
        if (s == NULL) {
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, s);
    }
    if (chat->config.enable_subtitle) {
        cJSON *s = cJSON_CreateString("conversation.message.delta");
        if (s == NULL) {
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, s);
    }
    if (chat->subscribe_event) {
        for (int i = 0; chat->subscribe_event[i] != NULL; i++) {
            cJSON *s = cJSON_CreateString(chat->subscribe_event[i]);
            if (s == NULL) {
                cJSON_Delete(arr);
                return NULL;
            }
            cJSON_AddItemToArray(arr, s);
        }
    }
    return arr;
}

static cJSON *build_chat_config(coze_chat_t *chat)
{
    cJSON *chat_config = cJSON_CreateObject();
    if (chat_config == NULL) {
        return NULL;
    }
    cJSON_AddBoolToObject(chat_config, "auto_save_history", true);
    if (chat->conversation_id) {
        cJSON_AddStringToObject(chat_config, "conversation_id", chat->conversation_id);
    }
    if (chat->user_id) {
        cJSON_AddStringToObject(chat_config, "user_id", chat->user_id);
    }
    cJSON *meta = cJSON_CreateObject();
    cJSON *cvars = cJSON_CreateObject();
    cJSON *extra = cJSON_CreateObject();
    if (meta == NULL || cvars == NULL || extra == NULL) {
        cJSON_Delete(extra);
        cJSON_Delete(cvars);
        cJSON_Delete(meta);
        cJSON_Delete(chat_config);
        return NULL;
    }
    cJSON_AddItemToObject(chat_config, "meta_data", meta);
    cJSON_AddItemToObject(chat_config, "custom_variables", cvars);
    cJSON_AddItemToObject(chat_config, "extra_params", extra);
    if (chat->chat_parameters.count > 0) {
        cJSON *params = cJSON_CreateObject();
        if (params == NULL) {
            cJSON_Delete(chat_config);
            return NULL;
        }
        for (int i = 0; i < chat->chat_parameters.count; i++) {
            cJSON_AddStringToObject(params,
                                    chat->chat_parameters.items[i].key,
                                    chat->chat_parameters.items[i].value);
        }
        cJSON_AddItemToObject(chat_config, "parameters", params);
    }
    return chat_config;
}

static esp_err_t take_update_lock(coze_chat_t *chat)
{
    if (coze_transport_in_ws_task(chat->transport)) {
        /* Avoid AB-BA deadlock if another task holds update_lock while waiting
         * on the WebSocket client's internal mutex held by this callback. */
        if (xSemaphoreTake(chat->update_lock, 0) != pdTRUE) {
            return ESP_ERR_INVALID_STATE;
        }
    } else {
        xSemaphoreTake(chat->update_lock, portMAX_DELAY);
    }
    return ESP_OK;
}

/* Caller holds chat->update_lock so snapshotting under chat->lock and sending
 * over the WebSocket remain in the same order across explicit updates and
 * reconnect auto-resends without holding chat->lock across network I/O. */
static esp_err_t send_update_locked(coze_chat_t *chat)
{
    ESP_RETURN_ON_FALSE(coze_transport_is_connected(chat->transport),
                        ESP_ERR_INVALID_STATE, TAG, "ws not connected");

    char event_id[COZE_EVENT_ID_BUF_LEN];
    ESP_RETURN_ON_ERROR(coze_env_gen_event_id(event_id, sizeof(event_id)), TAG, "gen_event_id failed");
    /* Session this chat.update applies to; a later reconnect bumps the value. */
    uint32_t session_seq = coze_transport_get_session_seq(chat->transport);

    /* Snapshot the configuration into JSON under the chat lock, then release it
     * before any network I/O (see esp_coze_proto_send_audio). */
    ESP_COZE_LOCK(chat);
    esp_err_t ret = ESP_OK;
    char *json_str = NULL;
    cJSON *data = NULL;
    cJSON *chat_config = NULL;
    cJSON *input_audio = NULL;
    cJSON *output_audio = NULL;
    cJSON *subscriptions = NULL;
    cJSON *turn = NULL;

    data = cJSON_CreateObject();
    ESP_GOTO_ON_FALSE(data != NULL, ESP_ERR_NO_MEM, built, TAG, "no mem for chat.update data");

    chat_config = build_chat_config(chat);
    input_audio = build_input_audio(chat);
    output_audio = build_output_audio(chat);
    subscriptions = build_event_subscriptions(chat);
    if (chat_config == NULL || input_audio == NULL ||
        output_audio == NULL || subscriptions == NULL) {
        ESP_LOGE(TAG, "Build chat.update child object failed");
        ret = ESP_ERR_NO_MEM;
        goto built;
    }
    if (!cJSON_AddItemToObject(data, "chat_config", chat_config)) {
        ret = ESP_ERR_NO_MEM;
        goto built;
    }
    chat_config = NULL;
    if (!cJSON_AddItemToObject(data, "input_audio", input_audio)) {
        ret = ESP_ERR_NO_MEM;
        goto built;
    }
    input_audio = NULL;
    if (!cJSON_AddItemToObject(data, "output_audio", output_audio)) {
        ret = ESP_ERR_NO_MEM;
        goto built;
    }
    output_audio = NULL;

    if (chat->config.mode == ESP_COZE_CHAT_SPEECH_INTERRUPT_MODE) {
        turn = cJSON_CreateObject();
        if (turn == NULL ||
            cJSON_AddStringToObject(turn, "type", "server_vad") == NULL ||
            cJSON_AddNumberToObject(turn, "prefix_padding_ms", 600) == NULL ||
            cJSON_AddNumberToObject(turn, "silence_duration_ms",
                                    chat->config.vad_silence_mode == ESP_COZE_CHAT_VAD_SILENCE_NORMAL_MODE
                                        ? 1000 : 500) == NULL ||
            !cJSON_AddItemToObject(data, "turn_detection", turn)) {
            ESP_LOGE(TAG, "no mem for turn_detection");
            ret = ESP_ERR_NO_MEM;
            goto built;
        }
        turn = NULL;
    }
    if (!cJSON_AddItemToObject(data, "event_subscriptions", subscriptions)) {
        ret = ESP_ERR_NO_MEM;
        goto built;
    }
    subscriptions = NULL;

    json_str = coze_env_make_typed(event_id, "chat.update", data);
    data = NULL;
    ESP_GOTO_ON_FALSE(json_str != NULL, ESP_ERR_NO_MEM, built, TAG, "make_typed failed");

built:
    cJSON_Delete(turn);
    cJSON_Delete(subscriptions);
    cJSON_Delete(output_audio);
    cJSON_Delete(input_audio);
    cJSON_Delete(chat_config);
    cJSON_Delete(data);
    ESP_COZE_UNLOCK(chat);
    if (ret != ESP_OK) {
        return ret;
    }

#if CONFIG_ESP_COZE_DEBUG_TRACE_DATA
    ESP_LOGD(TAG, "Update chat: %s", json_str);
#else
    ESP_LOGI(TAG, "Send 'chat.update': %d bytes", (int)strlen(json_str));
#endif  /* CONFIG_ESP_COZE_DEBUG_TRACE_DATA */

    ret = chat_send_text(chat, session_seq, json_str, (int)strlen(json_str),
                         WS_SEND_RETRY_DEFAULT, WS_SEND_RETRY_DELAY_MS,
                         WS_SEND_TIMEOUT_MS, "chat.update");
    if (ret == ESP_OK) {
        uint32_t cur = (uint32_t)atomic_load(&chat->update_seq);
        while ((int32_t)(session_seq - cur) > 0 &&
               !atomic_compare_exchange_weak(&chat->update_seq, &cur, session_seq)) {
        }
    }
    free(json_str);
    return ret;
}

esp_err_t esp_coze_proto_send_update(coze_chat_t *chat)
{
    ESP_RETURN_ON_FALSE(chat != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid chat");
    ESP_RETURN_ON_FALSE(coze_transport_is_connected(chat->transport),
                        ESP_ERR_INVALID_STATE, TAG, "ws not connected");
    ESP_RETURN_ON_ERROR(take_update_lock(chat), TAG, "update lock busy in ws task");
    esp_err_t ret = send_update_locked(chat);
    xSemaphoreGive(chat->update_lock);
    return ret;
}

/* The server starts every WebSocket session (including an automatic reconnect)
 * with default settings, so re-send chat.update once per new session before
 * the next uplink message. Serialised via update_lock so concurrent senders
 * do not race to send duplicate chat.update frames. */
esp_err_t esp_coze_proto_ensure_session_config(coze_chat_t *chat)
{
    if (coze_transport_get_session_seq(chat->transport) == (uint32_t)atomic_load(&chat->update_seq)) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(take_update_lock(chat), TAG, "update lock busy in ws task");

    esp_err_t ret = ESP_OK;
    if (coze_transport_get_session_seq(chat->transport) != (uint32_t)atomic_load(&chat->update_seq)) {
        ESP_LOGI(TAG, "WebSocket session changed (reconnect), re-sending 'chat.update'");
        ret = send_update_locked(chat);
    }

    xSemaphoreGive(chat->update_lock);
    return ret;
}

/* Serialize reconnect chat.update re-sends and uplink frame writes under
 * update_lock, binding both to the same session_seq so an uplink frame cannot
 * overtake chat.update across a reconnect. */
static esp_err_t send_with_session_config(coze_chat_t *chat, const char *json, int len,
                                          int retries, int delay_ms, int timeout_ms,
                                          const char *op)
{
    ESP_RETURN_ON_ERROR(take_update_lock(chat), TAG, "update lock busy in ws task");
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    for (int pass = 0; pass < 2; pass++) {
        if (!coze_transport_is_connected(chat->transport)) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        uint32_t seq = coze_transport_get_session_seq(chat->transport);
        if (seq == 0U) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        if (seq != (uint32_t)atomic_load(&chat->update_seq)) {
            ESP_LOGI(TAG, "WebSocket session changed (reconnect), re-sending 'chat.update'");
            ret = send_update_locked(chat);
            if (ret != ESP_OK) {
                if (coze_transport_is_connected(chat->transport) &&
                    coze_transport_get_session_seq(chat->transport) != seq) {
                    continue;
                }
                break;
            }
            seq = coze_transport_get_session_seq(chat->transport);
            if (seq != (uint32_t)atomic_load(&chat->update_seq)) {
                ret = ESP_ERR_INVALID_STATE;
                continue;
            }
        }
        ret = chat_send_text(chat, seq, json, len, retries, delay_ms, timeout_ms, op);
        if (ret == ESP_OK) {
            break;
        }
        if (!coze_transport_is_connected(chat->transport) ||
            coze_transport_get_session_seq(chat->transport) == seq) {
            break;
        }
    }
    xSemaphoreGive(chat->update_lock);
    return ret;
}

esp_err_t esp_coze_proto_send_audio(coze_chat_t *chat, const char *data, int len)
{
    ESP_RETURN_ON_FALSE(chat != NULL && data != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG,
                        "invalid audio args");
    ESP_RETURN_ON_FALSE(len <= ESP_COZE_MAX_AUDIO_SIZE, ESP_ERR_INVALID_SIZE, TAG,
                        "Audio too large: %d (max %d)", len, ESP_COZE_MAX_AUDIO_SIZE);
    esp_coze_dbg_ws_audio_ul(len);
    ESP_RETURN_ON_FALSE(coze_transport_is_connected(chat->transport),
                        ESP_ERR_INVALID_STATE, TAG, "ws not connected");

    char event_id[COZE_EVENT_ID_BUF_LEN];
    ESP_RETURN_ON_ERROR(coze_env_gen_event_id(event_id, sizeof(event_id)), TAG, "gen_event_id failed");

    /* Encode payload. */
    size_t b64_cap = ((size_t)len + 2) / 3 * 4 + 1;
    unsigned char *b64 = (unsigned char *)malloc(b64_cap);
    ESP_RETURN_ON_FALSE(b64 != NULL, ESP_ERR_NO_MEM, TAG, "no mem for audio b64");
    size_t b64_len = 0;
    if (mbedtls_base64_encode(b64, b64_cap, &b64_len,
                              (const unsigned char *)data, (size_t)len) != 0) {
        ESP_LOGE(TAG, "Audio uplink base64 encode failed");
        free(b64);
        return ESP_FAIL;
    }

    esp_err_t ret = ESP_FAIL;
    /* Build envelope by hand: avoids one full cJSON parse/print cycle on every audio frame. */
    size_t envelope_cap = b64_len + 256;
    char *envelope = (char *)malloc(envelope_cap);
    ESP_GOTO_ON_FALSE(envelope != NULL, ESP_ERR_NO_MEM, out, TAG, "no mem for audio envelope");
    int n = snprintf(envelope, envelope_cap,
                     "{\"id\":\"%s\",\"event_type\":\"input_audio_buffer.append\",\"data\":{\"delta\":\"%.*s\"}}",
                     event_id, (int)b64_len, (const char *)b64);
    if (n <= 0 || (size_t)n >= envelope_cap) {
        free(envelope);
        ret = ESP_FAIL;
        ESP_LOGE(TAG, "Audio envelope snprintf failed");
        goto out;
    }
    /* Single-shot send with the long uplink-audio timeout (no retries). */
    ret = send_with_session_config(chat, envelope, n, 1, 0,
                                   ESP_COZE_AUDIO_SEND_TO_MS, "audio.append");
    free(envelope);

out:
    free(b64);
    return ret;
}

static esp_err_t send_simple(coze_chat_t *chat, const char *event_type, bool with_data,
                             int retries, int delay_ms, const char *op)
{
    ESP_RETURN_ON_FALSE(chat != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid chat");
    ESP_RETURN_ON_FALSE(coze_transport_is_connected(chat->transport),
                        ESP_ERR_INVALID_STATE, TAG, "ws not connected");

    char event_id[COZE_EVENT_ID_BUF_LEN];
    ESP_RETURN_ON_ERROR(coze_env_gen_event_id(event_id, sizeof(event_id)), TAG, "gen_event_id failed");

    char *json_str = coze_env_make_simple(event_id, event_type, with_data);
    ESP_RETURN_ON_FALSE(json_str != NULL, ESP_ERR_NO_MEM, TAG, "make_simple failed");

#if CONFIG_ESP_COZE_DEBUG_TRACE_DATA
    ESP_LOGD(TAG, "Send '%s': %s", event_type, json_str);
#else
    ESP_LOGI(TAG, "Send '%s': ok", event_type);
#endif  /* CONFIG_ESP_COZE_DEBUG_TRACE_DATA */

    esp_err_t ret = send_with_session_config(chat, json_str, (int)strlen(json_str),
                                             retries, delay_ms, WS_SEND_TIMEOUT_MS, op);
    free(json_str);
    return ret;
}

esp_err_t esp_coze_proto_send_audio_clear(coze_chat_t *chat)
{
    return send_simple(chat, "input_audio_buffer.clear", false,
                       WS_SEND_RETRY_DEFAULT, WS_SEND_RETRY_DELAY_MS, "audio.clear");
}

esp_err_t esp_coze_proto_send_audio_complete(coze_chat_t *chat)
{
    return send_simple(chat, "input_audio_buffer.complete", true,
                       WS_SEND_RETRY_DEFAULT, WS_SEND_RETRY_DELAY_MS, "audio.complete");
}

esp_err_t esp_coze_proto_send_audio_cancel(coze_chat_t *chat)
{
    return send_simple(chat, "conversation.chat.cancel", false, 5, 100, "audio.cancel");
}

esp_err_t esp_coze_proto_send_raw(coze_chat_t *chat, const char *data, int len)
{
    ESP_RETURN_ON_FALSE(chat != NULL && data != NULL && len > 0, ESP_ERR_INVALID_ARG, TAG,
                        "invalid raw args");
    ESP_RETURN_ON_FALSE(coze_transport_is_connected(chat->transport),
                        ESP_ERR_INVALID_STATE, TAG, "ws not connected");
    return send_with_session_config(chat, data, len,
                                    WS_SEND_RETRY_DEFAULT, WS_SEND_RETRY_DELAY_MS,
                                    WS_SEND_TIMEOUT_MS, "customer.data");
}
