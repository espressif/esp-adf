/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_log.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_tongyi.h"

static const char *TAG = "ESP_LLM_TONGYI";

typedef struct {
    esp_llm_event_dispatch_cb_t  event_cb;
    void                        *event_ctx;
    esp_llm_downlink_frame_cb_t  downlink_frame;
    void                        *downlink_frame_ctx;
    esp_tongyi_handle_t          tongyi;
    bool                         started;
    atomic_bool                  callbacks_enabled;
    bool                         video_channel;
    SemaphoreHandle_t            tts_lock;
    bool                         tts_stream_start;
    bool                         tts_active;
    bool                         tts_drop;
    uint32_t                     downlink_rate;
    uint8_t                      downlink_channel;
    uint8_t                      downlink_bits;
    bool                         downlink_opus;
    uint32_t                     downlink_frame_ms;
    uint64_t                     pcm_bytes;
    uint64_t                     opus_pts_us;
} esp_llm_tongyi_ctx_t;

static void tongyi_emit(esp_llm_tongyi_ctx_t *ctx,
                        esp_llm_event_common_id_t common_id,
                        const char *backend_event_name,
                        esp_llm_event_payload_type_t payload_type,
                        esp_llm_role_t role,
                        const void *payload,
                        size_t payload_len)
{
    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = backend_event_name,
        .payload_type = payload_type,
        .role = role,
        .last_payload = true,
        .payload = payload,
        .payload_len = payload_len,
    };
    (void)ctx->event_cb(ctx->event_ctx, &event);
}

static const char *tongyi_fourcc_to_format(esp_media_codec_fourcc_t codec)
{
    if (codec == ESP_FOURCC_OPUS) {
        return "raw-opus";
    }
    return codec == ESP_FOURCC_PCM ? "pcm" : NULL;
}

static esp_err_t tongyi_validate_audio(const esp_media_audio_info_t *audio)
{
    if (tongyi_fourcc_to_format(audio->codec) == NULL || audio->channel != 1U ||
        audio->sample_rate == 0 ||
        (audio->codec == ESP_FOURCC_PCM && audio->bits_per_sample != 16)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static esp_err_t tongyi_validate_streams(const esp_llm_tongyi_cfg_t *cfg)
{
    if (esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) != NULL ||
        esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL) {
        ESP_LOGE(TAG, "Create failed: video streams are not supported; use send_frame(VIDEO)");
        return ESP_ERR_NOT_SUPPORTED;
    }
    static const esp_llm_media_stream_t audio_streams[] = {
        ESP_LLM_MEDIA_STREAM_AUDIO_UP, ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    };
    for (size_t i = 0; i < 2; i++) {
        const esp_media_track_info_t *info = esp_llm_stream_info(&cfg->service, audio_streams[i]);
        if (info != NULL && tongyi_validate_audio(&info->info.audio) != ESP_OK) {
            ESP_LOGE(TAG, "Create failed: %s format is not supported", i == 0 ? "AUDIO_UP" : "AUDIO_DN");
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    return ESP_OK;
}

static void tongyi_apply_streams_to_sdk(esp_llm_tongyi_cfg_t *cfg, esp_llm_tongyi_ctx_t *ctx)
{
    const esp_media_track_info_t *up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    if (up != NULL) {
        cfg->upstream.audio_format = tongyi_fourcc_to_format(up->info.audio.codec);
        cfg->upstream.sample_rate = (int)up->info.audio.sample_rate;
    }
    const esp_media_track_info_t *dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    if (dn != NULL) {
        const esp_media_audio_info_t *audio = &dn->info.audio;
        cfg->downstream.audio_format = tongyi_fourcc_to_format(audio->codec);
        cfg->downstream.sample_rate = (int)audio->sample_rate;
        if (audio->bitrate >= 1000U) {
            cfg->downstream.bit_rate = (int)(audio->bitrate / 1000U);
        }
        ctx->downlink_rate = audio->sample_rate;
        ctx->downlink_channel = audio->channel;
        ctx->downlink_bits = audio->bits_per_sample >= 8U ? (uint8_t)audio->bits_per_sample : 16U;
        ctx->downlink_opus = (audio->codec == ESP_FOURCC_OPUS);
    } else {
        ctx->downlink_rate = 16000U;
        ctx->downlink_channel = 1U;
        ctx->downlink_bits = 16U;
    }
    ctx->downlink_frame_ms = cfg->downstream.frame_size > 0 ?
                             (uint32_t)cfg->downstream.frame_size :
                             (uint32_t)ESP_TONGYI_DEFAULT_FRAME_SIZE_MS;
}

static void tongyi_feed_tts(esp_llm_tongyi_ctx_t *ctx, const void *data, size_t len, bool eos)
{
    if (ctx->downlink_frame == NULL) {
        return;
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
    if (ctx->downlink_opus) {
        frame.pts = (int64_t)(ctx->opus_pts_us / 1000ULL);
        if (!eos) {
            uint32_t dur_us = esp_llm_opus_packet_duration_us((const uint8_t *)data, len);
            ctx->opus_pts_us += dur_us > 0 ? dur_us : (ctx->downlink_frame_ms * 1000U);
        }
    } else {
        frame.pts = esp_llm_pts_from_pcm(ctx->downlink_rate, ctx->downlink_channel,
                                         ctx->downlink_bits, &ctx->pcm_bytes, frame.size);
    }
    (void)ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

static void tongyi_tts_set_state(esp_llm_tongyi_ctx_t *ctx, bool active)
{
    xSemaphoreTake(ctx->tts_lock, portMAX_DELAY);
    ctx->tts_stream_start = active;
    ctx->tts_active = active;
    ctx->tts_drop = false;
    xSemaphoreGive(ctx->tts_lock);
}

static void tongyi_tts_finish(esp_llm_tongyi_ctx_t *ctx, bool drop_rest)
{
    xSemaphoreTake(ctx->tts_lock, portMAX_DELAY);
    if (ctx->tts_active) {
        tongyi_feed_tts(ctx, NULL, 0, true);
        ctx->tts_active = false;
    }
    if (drop_rest) {
        ctx->tts_drop = true;
    }
    xSemaphoreGive(ctx->tts_lock);
}

static esp_llm_event_payload_type_t tongyi_error_payload_type(const char *text, size_t len)
{
    size_t start = 0;
    while (start < len && isspace((unsigned char)text[start])) {
        start++;
    }
    size_t end = len;
    while (end > start && isspace((unsigned char)text[end - 1U])) {
        end--;
    }
    if (end > start &&
        ((text[start] == '{' && text[end - 1U] == '}') ||
         (text[start] == '[' && text[end - 1U] == ']'))) {
        return ESP_LLM_EVENT_PAYLOAD_TYPE_JSON;
    }
    return ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT;
}

static const char *tongyi_dialog_state_name(esp_tongyi_dialog_state_t state)
{
    static const char *const s_names[] = {
        [ESP_TONGYI_DIALOG_STATE_IDLE]       = "Idle",
        [ESP_TONGYI_DIALOG_STATE_LISTENING]  = "Listening",
        [ESP_TONGYI_DIALOG_STATE_THINKING]   = "Thinking",
        [ESP_TONGYI_DIALOG_STATE_RESPONDING] = "Responding",
    };
    return (unsigned)state < sizeof(s_names) / sizeof(s_names[0]) ? s_names[state] : "Idle";
}

static void tongyi_sdk_event_cb(esp_tongyi_handle_t handle,
                                esp_tongyi_event_t event,
                                const esp_tongyi_event_data_t *event_data,
                                void *user_ctx)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)user_ctx;
    if (ctx == NULL || !atomic_load(&ctx->callbacks_enabled)) {
        return;
    }

    switch (event) {
        case ESP_TONGYI_EVENT_AUDIO:
            if (event_data != NULL && event_data->audio != NULL && event_data->audio_len > 0) {
                xSemaphoreTake(ctx->tts_lock, portMAX_DELAY);
                if (!ctx->tts_drop) {
                    ctx->tts_active = true;
                    tongyi_feed_tts(ctx, event_data->audio, event_data->audio_len, false);
                }
                xSemaphoreGive(ctx->tts_lock);
            }
            break;
        case ESP_TONGYI_EVENT_DIALOG_STATE:
            if (event_data != NULL) {
                tongyi_emit(ctx, ESP_LLM_EVENT_NONE, "DIALOG_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY,
                            ESP_LLM_ROLE_NONE, &event_data->dialog_state, sizeof(event_data->dialog_state));
                ESP_LOGI(TAG, "Dialog: %s", tongyi_dialog_state_name(event_data->dialog_state));
            }
            break;
        case ESP_TONGYI_EVENT_RESPONDING_STARTED:
            tongyi_tts_set_state(ctx, true);
            (void)esp_tongyi_post_directive(handle, ESP_TONGYI_SPEECH_ACTION_LOCAL_RESPONDING_STARTED);
            tongyi_emit(ctx, ESP_LLM_EVENT_NONE, "RESPONDING_STARTED",
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT, NULL, 0);
            break;
        case ESP_TONGYI_EVENT_RESPONDING_ENDED:
            tongyi_tts_finish(ctx, false);
            (void)esp_tongyi_post_directive(handle, ESP_TONGYI_SPEECH_ACTION_LOCAL_RESPONDING_ENDED);
            tongyi_emit(ctx, ESP_LLM_EVENT_NONE, "RESPONDING_ENDED",
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_ASSISTANT, NULL, 0);
            break;
        case ESP_TONGYI_EVENT_SPEECH_CONTENT:
            if (event_data != NULL && event_data->text != NULL) {
                tongyi_emit(ctx, ESP_LLM_EVENT_TEXT, "SPEECH_CONTENT", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                            ESP_LLM_ROLE_USER, event_data->text, event_data->text_len);
                ESP_LOGI(TAG, "ASR: len=%u", (unsigned)event_data->text_len);
            }
            break;
        case ESP_TONGYI_EVENT_RESPONDING_CONTENT:
            if (event_data != NULL && event_data->text != NULL) {
                tongyi_emit(ctx, ESP_LLM_EVENT_TEXT, "RESPONDING_CONTENT", ESP_LLM_EVENT_PAYLOAD_TYPE_JSON,
                            ESP_LLM_ROLE_ASSISTANT, event_data->text, event_data->text_len);
                ESP_LOGI(TAG, "Reply: len=%u", (unsigned)event_data->text_len);
            }
            break;
        case ESP_TONGYI_EVENT_ERROR:
            if (event_data != NULL && event_data->text != NULL) {
                tongyi_emit(ctx, ESP_LLM_EVENT_ERROR, "ERROR",
                            tongyi_error_payload_type(event_data->text, event_data->text_len),
                            ESP_LLM_ROLE_SYSTEM, event_data->text, event_data->text_len);
                ESP_LOGW(TAG, "Error event: len=%u", (unsigned)event_data->text_len);
            }
            break;
        case ESP_TONGYI_EVENT_CONNECTED:
            tongyi_emit(ctx, ESP_LLM_EVENT_CONNECTED, "CONNECTED",
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE, NULL, 0);
            break;
        case ESP_TONGYI_EVENT_DISCONNECTED:
            tongyi_tts_finish(ctx, false);
            tongyi_emit(ctx, ESP_LLM_EVENT_DISCONNECTED, "DISCONNECTED",
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE, NULL, 0);
            break;
        case ESP_TONGYI_EVENT_SESSION_READY:
            tongyi_emit(ctx, ESP_LLM_EVENT_MEDIA_READY, "SESSION_READY",
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE, NULL, 0);
            break;
        default:
            break;
    }
}

static esp_err_t tongyi_adapter_create(const void *adapter_cfg, size_t adapter_cfg_size,
                                       const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_tongyi_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_tongyi_cfg_t cfg;
    memcpy(&cfg, adapter_cfg, sizeof(cfg));
    esp_err_t ret = tongyi_validate_streams(&cfg);
    if (ret != ESP_OK) {
        return ret;
    }
    if (cfg.api_key == NULL || cfg.workspace_id == NULL || cfg.app_id == NULL) {
        ESP_LOGE(TAG, "Create failed: api_key, workspace_id and app_id are required");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_tongyi_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    atomic_init(&ctx->callbacks_enabled, false);
    tongyi_apply_streams_to_sdk(&cfg, ctx);
    ctx->video_channel = cfg.upstream.type != NULL &&
                         strcmp(cfg.upstream.type, ESP_TONGYI_UPSTREAM_TYPE_AUDIO_VIDEO) == 0;

    ctx->tts_lock = xSemaphoreCreateMutex();
    if (ctx->tts_lock == NULL) {
        free(ctx);
        return ESP_ERR_NO_MEM;
    }

    esp_tongyi_cfg_t tongyi_cfg = ESP_TONGYI_CFG_DEFAULT();
    tongyi_cfg.api_key = cfg.api_key;
    tongyi_cfg.workspace_id = cfg.workspace_id;
    tongyi_cfg.app_id = cfg.app_id;
    tongyi_cfg.task_id = cfg.task_id;
    tongyi_cfg.event_cb = tongyi_sdk_event_cb;
    tongyi_cfg.event_ctx = ctx;
    tongyi_cfg.upstream = cfg.upstream;
    tongyi_cfg.downstream = cfg.downstream;
    tongyi_cfg.client = cfg.client;
    tongyi_cfg.reconnect = cfg.reconnect;
    if (cfg.connect_timeout_ms > 0) {
        tongyi_cfg.transport.connect_timeout_ms = (int)cfg.connect_timeout_ms;
    }

    ret = esp_tongyi_create(&tongyi_cfg, &ctx->tongyi);
    if (ret != ESP_OK) {
        vSemaphoreDelete(ctx->tts_lock);
        free(ctx);
        return ret;
    }

    *out_ctx = ctx;
    return ESP_OK;
}

static esp_err_t tongyi_adapter_destroy(void *adapter_ctx)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&ctx->callbacks_enabled, false);
    if (ctx->tongyi != NULL) {
        (void)esp_tongyi_destroy(ctx->tongyi);
    }
    vSemaphoreDelete(ctx->tts_lock);
    free(ctx);
    return ESP_OK;
}

static esp_err_t tongyi_adapter_start(void *adapter_ctx)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)adapter_ctx;
    if (ctx->started) {
        return ESP_OK;
    }

    tongyi_tts_set_state(ctx, false);
    atomic_store(&ctx->callbacks_enabled, true);
    esp_err_t ret = esp_tongyi_start(ctx->tongyi);
    if (ret != ESP_OK) {
        atomic_store(&ctx->callbacks_enabled, false);
        (void)esp_tongyi_stop(ctx->tongyi);
        return ret;
    }

    ctx->started = true;
    if (ctx->video_channel) {
        ret = esp_tongyi_connect_video_channel(ctx->tongyi);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Open LiveAI video channel failed: %s", esp_err_to_name(ret));
        } else {
            ESP_LOGI(TAG, "Open LiveAI video channel");
        }
    }
    return ESP_OK;
}

static esp_err_t tongyi_adapter_stop(void *adapter_ctx)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)adapter_ctx;
    atomic_store(&ctx->callbacks_enabled, false);
    (void)esp_tongyi_stop(ctx->tongyi);
    tongyi_tts_finish(ctx, true);
    ctx->started = false;
    return ESP_OK;
}

static esp_err_t tongyi_adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)adapter_ctx;
    bool ready = false;
    if (esp_tongyi_is_ready(ctx->tongyi, &ready) != ESP_OK || !ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        return esp_tongyi_send_audio(ctx->tongyi, frame->data, frame->size);
    }
    if (frame->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        const char *prompt = (const char *)frame->user_data;
        esp_tongyi_image_req_t req = {
            .action = prompt != NULL ? ESP_TONGYI_IMAGE_REQUEST_RESPONSE : ESP_TONGYI_IMAGE_UPDATE_INFO,
            .data = frame->data,
            .data_len = frame->size,
            .prompt = prompt,
        };
        return esp_tongyi_send_image(ctx->tongyi, &req);
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t tongyi_adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_tongyi_ctx_t *ctx = (esp_llm_tongyi_ctx_t *)adapter_ctx;
    tongyi_tts_finish(ctx, true);
    esp_err_t ret = esp_tongyi_send_directive(ctx->tongyi, ESP_TONGYI_SPEECH_ACTION_REQUEST_TO_SPEAK);
    return ret == ESP_ERR_NOT_ALLOWED ? ESP_OK : ret;
}

#define ESP_LLM_TONGYI_CAPABILITIES  ((esp_llm_capability_t)(ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_AUDIO_OUTPUT       \
                                                             | ESP_LLM_CAP_TEXT_OUTPUT | ESP_LLM_CAP_CANCEL_RESPONSE  \
                                                             | ESP_LLM_CAP_VISION))

static const esp_llm_adapter_ops_t s_tongyi_ops = {
    .create           = tongyi_adapter_create,
    .destroy          = tongyi_adapter_destroy,
    .start            = tongyi_adapter_start,
    .stop             = tongyi_adapter_stop,
    .send_text        = NULL,
    .send_frame       = tongyi_adapter_send_frame,
    .send_custom_data = NULL,
    .cancel_response  = tongyi_adapter_cancel_response,
};

static const esp_llm_adapter_desc_t s_tongyi_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_TONGYI,
    .capabilities = ESP_LLM_TONGYI_CAPABILITIES,
    .ops          = &s_tongyi_ops,
};

esp_err_t esp_llm_tongyi_create(const esp_llm_tongyi_cfg_t *cfg,
                                esp_llm_service_t **out_service)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    return esp_llm_service_create(&s_tongyi_desc, cfg, sizeof(*cfg), &cfg->service, out_service);
}
