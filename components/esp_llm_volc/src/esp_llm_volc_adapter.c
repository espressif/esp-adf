/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"

#include "esp_llm_adapter_utils.h"
#include "esp_llm_volc.h"
#include "volc_conv_ai.h"

#if !defined(CONFIG_VOLC_RTC_MODE) || !CONFIG_VOLC_RTC_MODE
#error "esp_llm_volc requires CONFIG_VOLC_RTC_MODE=y (Enable Volc RTC transport)"
#endif  /* !defined(CONFIG_VOLC_RTC_MODE) || !CONFIG_VOLC_RTC_MODE */

static const char *TAG = "ESP_LLM_VOLC";

#define VOLC_EVT_CONNECTED           BIT0
#define VOLC_EVT_DISCONNECTED        BIT1
#define VOLC_JSON_BUF_SIZE           (1024)
#define VOLC_INTERRUPT_INTERVAL_US   (400 * 1000)
#define VOLC_INTERRUPT_RETRY_US      (50 * 1000)
#define VOLC_INTERRUPT_MAX_COUNT     (5)
#define VOLC_CANCEL_LOCK_TIMEOUT_MS  (50)
/* InterruptMode sent with text: 1 stops the current answer before speaking. */
#define VOLC_TEXT_INTERRUPT_MODE     (1)

#define VOLC_HAS_TIMER_STOP_BLOCKING  \
    ((ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)) || \
     (ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 6) && ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)))

typedef struct {
    esp_llm_event_dispatch_cb_t  event_cb;
    void                        *event_ctx;
    esp_llm_downlink_frame_cb_t  downlink_frame;
    void                        *downlink_frame_ctx;
    esp_llm_volc_cfg_t           cfg;
    char                        *instance_id;
    char                        *product_key;
    char                        *product_secret;
    char                        *device_name;
    char                        *bot_id;
    char                        *config_json_raw;
    volc_audio_codec_type_e      audio_codec;
    volc_video_codec_type_e      video_codec;
    volc_engine_t                engine;
    volc_event_handler_t         event_handler;
    EventGroupHandle_t           evt_group;
    SemaphoreHandle_t            engine_mux;
    SemaphoreHandle_t            tts_mux;
    esp_timer_handle_t           intr_timer;
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    SemaphoreHandle_t            intr_drain_sem;
    esp_timer_handle_t           intr_barrier_timer;
    atomic_bool                  intr_cb_running;
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */
    uint8_t                      intr_count;
    atomic_bool                  intr_active;
    atomic_bool                  tts_stream_start;
    bool                         tts_active;
    atomic_bool                  connected;
    atomic_bool                  session_active;
    bool                         started;
    _Atomic(TaskHandle_t)        borrow_owner;
    uint16_t                     downlink_fps;
    uint64_t                     pcm_bytes;
    uint64_t                     opus_pts_us;
    uint64_t                     video_frames;
} esp_llm_volc_ctx_t;

static void volc_engine_lock(esp_llm_volc_ctx_t *ctx)
{
    (void)xSemaphoreTakeRecursive(ctx->engine_mux, portMAX_DELAY);
}

static bool volc_engine_lock_timeout(esp_llm_volc_ctx_t *ctx, TickType_t ticks)
{
    return xSemaphoreTakeRecursive(ctx->engine_mux, ticks) == pdTRUE;
}

static void volc_engine_unlock(esp_llm_volc_ctx_t *ctx)
{
    (void)xSemaphoreGiveRecursive(ctx->engine_mux);
}

static esp_err_t volc_enter_control(esp_llm_service_t *service, esp_llm_volc_ctx_t **out_ctx)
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

    esp_llm_volc_ctx_t *ctx = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_VOLC, (void **)&ctx);
    if (ret != ESP_OK) {
        return ret;
    }
    volc_engine_lock(ctx);
    if (!ctx->connected || ctx->engine == NULL) {
        volc_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    *out_ctx = ctx;
    return ESP_OK;
}

static void volc_free_secret(char *secret)
{
    if (secret != NULL) {
        mbedtls_platform_zeroize(secret, strlen(secret));
        free(secret);
    }
}

static void volc_free_strings(esp_llm_volc_ctx_t *ctx)
{
    free(ctx->instance_id);
    volc_free_secret(ctx->product_key);
    volc_free_secret(ctx->product_secret);
    free(ctx->device_name);
    free(ctx->bot_id);
    volc_free_secret(ctx->config_json_raw);
    ctx->instance_id = NULL;
    ctx->product_key = NULL;
    ctx->product_secret = NULL;
    ctx->device_name = NULL;
    ctx->bot_id = NULL;
    ctx->config_json_raw = NULL;
}

static esp_err_t volc_validate_audio(const esp_media_audio_info_t *audio,
                                     volc_audio_codec_type_e *out_codec)
{
    volc_audio_codec_type_e codec;
    uint32_t expected_rate;
    switch (audio->codec) {
        case ESP_FOURCC_OPUS:
            codec = VOLC_AUDIO_CODEC_TYPE_OPUS;
            expected_rate = 16000U;
            break;
        case ESP_FOURCC_ALAW:
            codec = VOLC_AUDIO_CODEC_TYPE_G711A;
            expected_rate = 8000U;
            break;
        case ESP_FOURCC_ULAW:
            codec = VOLC_AUDIO_CODEC_TYPE_G711U;
            expected_rate = 8000U;
            break;
        default:
            return ESP_ERR_NOT_SUPPORTED;
    }
    if (audio->channel != 1U || audio->sample_rate != expected_rate) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    *out_codec = codec;
    return ESP_OK;
}

static esp_err_t volc_validate_video(const esp_media_video_info_t *video,
                                     volc_video_codec_type_e *out_codec)
{
    if (video->codec == ESP_FOURCC_H264) {
        *out_codec = VOLC_VIDEO_CODEC_TYPE_H264;
    } else if (video->codec == ESP_FOURCC_MJPG) {
        *out_codec = VOLC_VIDEO_CODEC_TYPE_JPEG;
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return (video->width == 0 || video->height == 0) ? ESP_ERR_INVALID_ARG : ESP_OK;
}

static esp_err_t volc_validate_streams(const esp_llm_volc_cfg_t *cfg,
                                       volc_audio_codec_type_e *out_audio,
                                       volc_video_codec_type_e *out_video)
{
    const esp_media_track_info_t *au_up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_UP);
    const esp_media_track_info_t *au_dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_AUDIO_DN);
    const esp_media_track_info_t *vi_up = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_UP);
    const esp_media_track_info_t *vi_dn = esp_llm_stream_info(&cfg->service, ESP_LLM_MEDIA_STREAM_VIDEO_DN);

    *out_audio = VOLC_AUDIO_CODEC_TYPE_OPUS;
    *out_video = VOLC_VIDEO_CODEC_TYPE_JPEG;

    if (au_up != NULL && volc_validate_audio(&au_up->info.audio, out_audio) != ESP_OK) {
        ESP_LOGE(TAG, "AUDIO_UP format is not supported");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (au_dn != NULL && volc_validate_audio(&au_dn->info.audio, out_audio) != ESP_OK) {
        ESP_LOGE(TAG, "AUDIO_DN format is not supported");
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (au_up != NULL && au_dn != NULL && au_up->info.audio.codec != au_dn->info.audio.codec) {
        ESP_LOGE(TAG, "Volc audio uplink and downlink codecs must match");
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret;
    if (vi_up != NULL && (ret = volc_validate_video(&vi_up->info.video, out_video)) != ESP_OK) {
        ESP_LOGE(TAG, "VIDEO_UP format is not supported");
        return ret;
    }
    if (vi_dn != NULL && (ret = volc_validate_video(&vi_dn->info.video, out_video)) != ESP_OK) {
        ESP_LOGE(TAG, "VIDEO_DN format is not supported");
        return ret;
    }
    if (vi_up != NULL && vi_dn != NULL && vi_up->info.video.codec != vi_dn->info.video.codec) {
        ESP_LOGE(TAG, "Volc video uplink and downlink codecs must match");
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

static volc_audio_data_type_e volc_codec_to_data_type(volc_audio_codec_type_e codec)
{
    if (codec == VOLC_AUDIO_CODEC_TYPE_G711A) {
        return VOLC_AUDIO_DATA_TYPE_G711A;
    }
    if (codec == VOLC_AUDIO_CODEC_TYPE_G711U) {
        return VOLC_AUDIO_DATA_TYPE_G711U;
    }
    return VOLC_AUDIO_DATA_TYPE_OPUS;
}

static esp_err_t volc_emit(esp_llm_volc_ctx_t *ctx,
                           esp_llm_event_common_id_t common_id,
                           const char *backend_event_name,
                           esp_llm_event_payload_type_t payload_type,
                           const void *payload,
                           size_t payload_len)
{
    esp_llm_event_t event = {
        .common_id = common_id,
        .backend_event_name = backend_event_name,
        .payload_type = payload_type,
        .role = ESP_LLM_ROLE_NONE,
        .last_payload = true,
        .payload = payload,
        .payload_len = payload_len,
    };
    return ctx->event_cb(ctx->event_ctx, &event);
}

static esp_err_t volc_feed_tts_locked(esp_llm_volc_ctx_t *ctx, const void *data, size_t len, bool eos)
{
    if (ctx->downlink_frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .data = eos ? NULL : (void *)data,
        .size = eos ? 0 : len,
        .flags = eos ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        .dts = ESP_LLM_PTS_ABSENT,
    };
    if (atomic_exchange(&ctx->tts_stream_start, false)) {
        frame.flags |= ESP_MEDIA_FRAME_FLAG_KEY;
        ctx->pcm_bytes = 0;
        ctx->opus_pts_us = 0;
    }
    if (ctx->audio_codec == VOLC_AUDIO_CODEC_TYPE_OPUS) {
        frame.pts = (int64_t)(ctx->opus_pts_us / 1000ULL);
        if (!eos) {
            uint32_t dur_us = esp_llm_opus_packet_duration_us((const uint8_t *)data, len);
            ctx->opus_pts_us += (dur_us > 0 && dur_us <= 120000U) ? dur_us : 20000U;
        }
    } else {
        /* G.711A/U is always 8 kHz, mono, 8 bits per sample on the wire. */
        frame.pts = esp_llm_pts_from_pcm(8000U, 1U, 8U, &ctx->pcm_bytes, frame.size);
    }
    return ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
}

static void volc_tts_finish(esp_llm_volc_ctx_t *ctx)
{
    xSemaphoreTake(ctx->tts_mux, portMAX_DELAY);
    if (ctx->tts_active) {
        (void)volc_feed_tts_locked(ctx, NULL, 0, true);
        ctx->tts_active = false;
    }
    xSemaphoreGive(ctx->tts_mux);
}

static void volc_stop_interrupt_locked(esp_llm_volc_ctx_t *ctx)
{
    ctx->intr_count = 0;
    atomic_store(&ctx->intr_active, false);
    if (ctx->intr_timer != NULL) {
        (void)esp_timer_stop(ctx->intr_timer);
    }
}

static void interrupt_timer_cb(void *arg)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)arg;
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    atomic_store(&ctx->intr_cb_running, true);
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */
    if (volc_engine_lock_timeout(ctx, 0)) {
        if (!atomic_load(&ctx->intr_active) || ctx->engine == NULL ||
            ctx->intr_count == 0 || ctx->intr_count >= VOLC_INTERRUPT_MAX_COUNT) {
            volc_stop_interrupt_locked(ctx);
        } else {
            (void)volc_interrupt(ctx->engine);
            if (++ctx->intr_count >= VOLC_INTERRUPT_MAX_COUNT) {
                volc_stop_interrupt_locked(ctx);
            } else if (esp_timer_start_once(ctx->intr_timer, VOLC_INTERRUPT_INTERVAL_US) != ESP_OK) {
                volc_stop_interrupt_locked(ctx);
            }
        }
        volc_engine_unlock(ctx);
    } else if (atomic_load(&ctx->intr_active) && atomic_load(&ctx->session_active)) {
        if (esp_timer_start_once(ctx->intr_timer, VOLC_INTERRUPT_RETRY_US) == ESP_OK &&
            (!atomic_load(&ctx->intr_active) || !atomic_load(&ctx->session_active))) {
            (void)esp_timer_stop(ctx->intr_timer);
        }
    }
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    atomic_store(&ctx->intr_cb_running, false);
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */
}

static void volc_start_interrupt_locked(esp_llm_volc_ctx_t *ctx)
{
    (void)esp_timer_stop(ctx->intr_timer);
    (void)volc_interrupt(ctx->engine);
    ctx->intr_count = 1;
    atomic_store(&ctx->intr_active, true);
    if (esp_timer_start_once(ctx->intr_timer, VOLC_INTERRUPT_INTERVAL_US) != ESP_OK) {
        ctx->intr_count = 0;
        atomic_store(&ctx->intr_active, false);
    }
}

static void on_engine_event(volc_engine_t handle, volc_event_t *event, void *user_data)
{
    (void)handle;
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)user_data;
    if (ctx == NULL || event == NULL || !atomic_load(&ctx->session_active)) {
        return;
    }

    switch (event->code) {
        case VOLC_EV_CONNECTED:
            ctx->connected = true;
            xEventGroupSetBits(ctx->evt_group, VOLC_EVT_CONNECTED);
            (void)volc_emit(ctx, ESP_LLM_EVENT_CONNECTED, NULL,
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, NULL, 0);
            (void)volc_emit(ctx, ESP_LLM_EVENT_MEDIA_READY, NULL,
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, NULL, 0);
            break;
        case VOLC_EV_DISCONNECTED:
            ctx->connected = false;
            volc_tts_finish(ctx);
            xEventGroupSetBits(ctx->evt_group, VOLC_EVT_DISCONNECTED);
            (void)volc_emit(ctx, ESP_LLM_EVENT_DISCONNECTED, NULL,
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, NULL, 0);
            break;
        case VOLC_EV_USER_OFFLINE: {
            static const char reason[] = "AGENT_OFFLINE";
            ctx->connected = false;
            volc_tts_finish(ctx);
            (void)volc_emit(ctx, ESP_LLM_EVENT_DISCONNECTED, NULL,
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, reason, sizeof(reason) - 1);
            break;
        }
        case VOLC_EV_QUOTA_EXCEEDED: {
            static const char reason[] = "QUOTA_EXCEEDED";
            (void)volc_emit(ctx, ESP_LLM_EVENT_ERROR, NULL,
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, reason, sizeof(reason) - 1);
            break;
        }
        case VOLC_EV_TOKEN_WILL_EXPIRE:
            (void)volc_emit(ctx, ESP_LLM_EVENT_NONE, "TOKEN_WILL_EXPIRE",
                            ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, NULL, 0);
            break;
        default:
            break;
    }
}

static const char *volc_conv_status_name(volc_conv_status_e status)
{
    switch (status) {
        case VOLC_CONV_STATUS_LISTENING:
            return "Listening";
        case VOLC_CONV_STATUS_THINKING:
            return "Thinking";
        case VOLC_CONV_STATUS_ANSWERING:
            return "Answering";
        case VOLC_CONV_STATUS_INTERRUPTED:
            return "Interrupted";
        case VOLC_CONV_STATUS_ANSWER_FINISH:
            return "AnswerFinish";
        default:
            return "Unknown";
    }
}

static void on_conversation_status(volc_engine_t handle, volc_conv_status_e status, void *user_data)
{
    (void)handle;
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)user_data;
    if (ctx == NULL || !atomic_load(&ctx->session_active)) {
        return;
    }

    bool finished = false;
    if (status == VOLC_CONV_STATUS_ANSWERING) {
        ctx->tts_stream_start = true;
    } else if (status == VOLC_CONV_STATUS_ANSWER_FINISH ||
               status == VOLC_CONV_STATUS_INTERRUPTED) {
        if (status == VOLC_CONV_STATUS_INTERRUPTED) {
            atomic_store(&ctx->intr_active, false);
            if (volc_engine_lock_timeout(ctx, 0)) {
                volc_stop_interrupt_locked(ctx);
                volc_engine_unlock(ctx);
            }
        }
        volc_tts_finish(ctx);
        ctx->tts_stream_start = true;
        finished = true;
    }

    const char *name = volc_conv_status_name(status);
    (void)volc_emit(ctx, ESP_LLM_EVENT_NONE, "CONV_STATUS",
                    ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, name, strlen(name));
    if (finished) {
        (void)volc_emit(ctx, ESP_LLM_EVENT_FINISHED, NULL,
                        ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, NULL, 0);
    }
}

static void on_audio_data(volc_engine_t handle, const void *data, size_t len,
                          volc_audio_frame_info_t *info, void *user_data)
{
    (void)handle;
    (void)info;
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)user_data;
    if (ctx == NULL || data == NULL || len == 0 || !atomic_load(&ctx->session_active)) {
        return;
    }
    xSemaphoreTake(ctx->tts_mux, portMAX_DELAY);
    if (atomic_load(&ctx->session_active)) {
        ctx->tts_active = true;
        (void)volc_feed_tts_locked(ctx, data, len, false);
    }
    xSemaphoreGive(ctx->tts_mux);
}

static void on_video_data(volc_engine_t handle, const void *data, size_t len,
                          volc_video_frame_info_t *info, void *user_data)
{
    (void)handle;
    (void)info;
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)user_data;
    if (ctx == NULL || data == NULL || len == 0 || !atomic_load(&ctx->session_active) ||
        esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) == NULL ||
        ctx->downlink_frame == NULL) {
        return;
    }

    esp_media_frame_t frame = {
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .data = (void *)data,
        .size = len,
        .pts = esp_llm_pts_from_video_fps(ctx->downlink_fps, &ctx->video_frames),
        .dts = ESP_LLM_PTS_ABSENT,
    };
    esp_err_t ret = ctx->downlink_frame(ctx->downlink_frame_ctx, &frame);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Video output failed: %s", esp_err_to_name(ret));
    }
}

static void on_message_data(volc_engine_t handle, const void *message, size_t size,
                            volc_message_info_t *info, void *user_data)
{
    (void)handle;
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)user_data;
    if (ctx == NULL || message == NULL || size == 0 || !atomic_load(&ctx->session_active)) {
        return;
    }
    esp_llm_event_payload_type_t type = (info != NULL && info->is_binary) ?
                                        ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY : ESP_LLM_EVENT_PAYLOAD_TYPE_JSON;
    (void)volc_emit(ctx, ESP_LLM_EVENT_NONE, "MESSAGE", type, message, size);
}

static bool volc_json_plain_str(const char *value)
{
    for (const unsigned char *p = (const unsigned char *)value; *p != '\0'; p++) {
        if (*p == '"' || *p == '\\' || *p < 0x20U) {
            return false;
        }
    }
    return true;
}

static esp_err_t build_engine_json(esp_llm_volc_ctx_t *ctx, char **out_json)
{
    char *json = malloc(VOLC_JSON_BUF_SIZE);
    if (json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const char *fmt = ESP_LLM_VOLC_CONFIG_JSON_TEMPLATE_DEFAULT;
    int n = snprintf(json, VOLC_JSON_BUF_SIZE, fmt,
                     ctx->instance_id, ctx->product_key, ctx->product_secret, ctx->device_name,
                     (int)ctx->cfg.engine.log_level,
                     esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_AUDIO_UP) != NULL ? "true" : "false",
                     esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_AUDIO_DN) != NULL ? "true" : "false",
                     (int)ctx->audio_codec,
                     esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL ? "true" : "false",
                     esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) != NULL ? "true" : "false",
                     (int)ctx->video_codec);
    if (n < 0 || n >= VOLC_JSON_BUF_SIZE) {
        json[VOLC_JSON_BUF_SIZE - 1] = '\0';
        volc_free_secret(json);
        return ESP_FAIL;
    }
    *out_json = json;
    return ESP_OK;
}

/* Caller holds engine_mux. */
static void volc_stop_engine_locked(esp_llm_volc_ctx_t *ctx)
{
    ctx->session_active = false;
    volc_stop_interrupt_locked(ctx);
    if (ctx->started && ctx->engine != NULL) {
        (void)volc_stop(ctx->engine);
        volc_tts_finish(ctx);
        ctx->started = false;
    }
    if (ctx->engine != NULL) {
        volc_destroy(ctx->engine);
        ctx->engine = NULL;
    }
    if (ctx->evt_group != NULL) {
        vEventGroupDelete(ctx->evt_group);
        ctx->evt_group = NULL;
    }
    ctx->connected = false;
}

#if !VOLC_HAS_TIMER_STOP_BLOCKING
static void intr_barrier_cb(void *arg)
{
    xSemaphoreGive((SemaphoreHandle_t)arg);
}
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */

static esp_err_t volc_adapter_create(const void *adapter_cfg, size_t adapter_cfg_size,
                                     const esp_llm_adapter_cbs_t *cbs, void **out_ctx)
{
    if (adapter_cfg == NULL || adapter_cfg_size < sizeof(esp_llm_volc_cfg_t) ||
        cbs == NULL || out_ctx == NULL || cbs->event_cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_volc_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ctx->event_cb = cbs->event_cb;
    ctx->event_ctx = cbs->event_ctx;
    ctx->downlink_frame = cbs->downlink_frame;
    ctx->downlink_frame_ctx = cbs->downlink_frame_ctx;
    memcpy(&ctx->cfg, adapter_cfg, sizeof(ctx->cfg));
    ctx->cfg.service.name = NULL;
    ctx->cfg.service.audio_ai_cfg = (esp_llm_audio_ai_cfg_t){0};
    ctx->cfg.service.downlink_cb = NULL;
    ctx->cfg.service.downlink_cb_ctx = NULL;

    esp_err_t ret = volc_validate_streams(&ctx->cfg, &ctx->audio_codec, &ctx->video_codec);
    if (ret != ESP_OK) {
        goto fail;
    }
    const esp_media_track_info_t *vi_dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN);
    if (vi_dn != NULL) {
        ctx->downlink_fps = vi_dn->info.video.fps;
    }

    if (ctx->cfg.iot.instance_id == NULL || ctx->cfg.iot.product_key == NULL ||
        ctx->cfg.iot.product_secret == NULL || ctx->cfg.iot.device_name == NULL) {
        ret = ESP_ERR_INVALID_ARG;
        goto fail;
    }
    if (ctx->cfg.engine.config_json_raw == NULL &&
        (!volc_json_plain_str(ctx->cfg.iot.instance_id) || !volc_json_plain_str(ctx->cfg.iot.product_key) ||
         !volc_json_plain_str(ctx->cfg.iot.product_secret) || !volc_json_plain_str(ctx->cfg.iot.device_name))) {
        ESP_LOGE(TAG, "Create failed: iot strings must not contain quotes, backslashes or control characters");
        ret = ESP_ERR_INVALID_ARG;
        goto fail;
    }

    ctx->instance_id = strdup(ctx->cfg.iot.instance_id);
    ctx->product_key = strdup(ctx->cfg.iot.product_key);
    ctx->product_secret = strdup(ctx->cfg.iot.product_secret);
    ctx->device_name = strdup(ctx->cfg.iot.device_name);
    ctx->bot_id = ctx->cfg.iot.bot_id != NULL ? strdup(ctx->cfg.iot.bot_id) : NULL;
    ctx->config_json_raw = ctx->cfg.engine.config_json_raw != NULL ? strdup(ctx->cfg.engine.config_json_raw) : NULL;
    bool has_bot_id = (ctx->cfg.iot.bot_id != NULL);
    bool has_cfg_json = (ctx->cfg.engine.config_json_raw != NULL);
    ctx->cfg.iot.instance_id = NULL;
    ctx->cfg.iot.product_key = NULL;
    ctx->cfg.iot.product_secret = NULL;
    ctx->cfg.iot.device_name = NULL;
    ctx->cfg.iot.bot_id = NULL;
    ctx->cfg.engine.config_json_raw = NULL;
    if (ctx->instance_id == NULL || ctx->product_key == NULL ||
        ctx->product_secret == NULL || ctx->device_name == NULL ||
        (has_bot_id && ctx->bot_id == NULL) ||
        (has_cfg_json && ctx->config_json_raw == NULL)) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
    if (ctx->cfg.connect_timeout_ms == 0) {
        ctx->cfg.connect_timeout_ms = ESP_LLM_VOLC_DEFAULT_CONNECT_TIMEOUT_MS;
    }

    ctx->engine_mux = xSemaphoreCreateRecursiveMutex();
    ctx->tts_mux = xSemaphoreCreateMutex();
    esp_timer_create_args_t tmr = {
        .callback = interrupt_timer_cb,
        .arg = ctx,
        .name = "llm_volc_intr",
    };
    if (ctx->engine_mux == NULL || ctx->tts_mux == NULL ||
        esp_timer_create(&tmr, &ctx->intr_timer) != ESP_OK) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    ctx->intr_drain_sem = xSemaphoreCreateBinary();
    esp_timer_create_args_t barrier_args = {
        .callback = intr_barrier_cb,
        .arg = ctx->intr_drain_sem,
        .name = "llm_volc_drain",
    };
    if (ctx->intr_drain_sem == NULL ||
        esp_timer_create(&barrier_args, &ctx->intr_barrier_timer) != ESP_OK) {
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */

    *out_ctx = ctx;
    return ESP_OK;

fail:
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    if (ctx->intr_barrier_timer != NULL) {
        (void)esp_timer_delete(ctx->intr_barrier_timer);
    }
    if (ctx->intr_drain_sem != NULL) {
        vSemaphoreDelete(ctx->intr_drain_sem);
    }
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */
    if (ctx->intr_timer != NULL) {
        (void)esp_timer_delete(ctx->intr_timer);
    }
    if (ctx->tts_mux != NULL) {
        vSemaphoreDelete(ctx->tts_mux);
    }
    if (ctx->engine_mux != NULL) {
        vSemaphoreDelete(ctx->engine_mux);
    }
    volc_free_strings(ctx);
    free(ctx);
    return ret;
}

static esp_err_t volc_drain_interrupt_timer(esp_llm_volc_ctx_t *ctx)
{
    if (ctx->intr_timer == NULL) {
        return ESP_OK;
    }
    /* Stop blocking outside engine_mux so an in-flight callback can exit cleanly. */
#if VOLC_HAS_TIMER_STOP_BLOCKING
    (void)esp_timer_stop_blocking(ctx->intr_timer, portMAX_DELAY);
#else
    (void)esp_timer_stop(ctx->intr_timer);
    (void)xSemaphoreTake(ctx->intr_drain_sem, 0);
    esp_err_t barrier_ret = esp_timer_start_once(ctx->intr_barrier_timer, 0);
    if (barrier_ret != ESP_OK) {
        return barrier_ret;
    }
    (void)xSemaphoreTake(ctx->intr_drain_sem, portMAX_DELAY);
    while (atomic_load(&ctx->intr_cb_running)) {
        vTaskDelay(1);
    }
    (void)esp_timer_stop(ctx->intr_timer);
#endif  /* VOLC_HAS_TIMER_STOP_BLOCKING */
    return ESP_OK;
}

static esp_err_t volc_adapter_destroy(void *adapter_ctx)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    volc_engine_lock(ctx);
    if (atomic_load(&ctx->borrow_owner) != NULL) {
        ESP_LOGE(TAG, "Destroy failed: backend handle is still borrowed");
        volc_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    volc_stop_engine_locked(ctx);
    volc_engine_unlock(ctx);

    esp_err_t drain_ret = volc_drain_interrupt_timer(ctx);
    if (drain_ret != ESP_OK) {
        ESP_LOGE(TAG, "Destroy failed: drain barrier timer start returned %s", esp_err_to_name(drain_ret));
        return drain_ret;
    }
#if !VOLC_HAS_TIMER_STOP_BLOCKING
    (void)esp_timer_delete(ctx->intr_barrier_timer);
    vSemaphoreDelete(ctx->intr_drain_sem);
#endif  /* !VOLC_HAS_TIMER_STOP_BLOCKING */
    (void)esp_timer_delete(ctx->intr_timer);
    vSemaphoreDelete(ctx->tts_mux);
    vSemaphoreDelete(ctx->engine_mux);
    volc_free_strings(ctx);
    free(ctx);
    return ESP_OK;
}

static esp_err_t volc_start_locked(esp_llm_volc_ctx_t *ctx)
{
    if (ctx->started) {
        return ESP_OK;
    }
    if (ctx->bot_id == NULL || ctx->bot_id[0] == '\0') {
        ESP_LOGE(TAG, "Start failed: iot.bot_id is NULL or empty");
        return ESP_ERR_INVALID_ARG;
    }

    ctx->evt_group = xEventGroupCreate();
    if (ctx->evt_group == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char *generated = NULL;
    const char *json = ctx->config_json_raw;
    if (json == NULL) {
        esp_err_t err = build_engine_json(ctx, &generated);
        if (err != ESP_OK) {
            volc_stop_engine_locked(ctx);
            return err;
        }
        json = generated;
    }

    ctx->event_handler = (volc_event_handler_t) {
        .on_volc_event = on_engine_event,
        .on_volc_conversation_status = on_conversation_status,
        .on_volc_audio_data = on_audio_data,
        .on_volc_video_data = on_video_data,
        .on_volc_message_data = on_message_data,
    };

    int created = volc_create(&ctx->engine, json, &ctx->event_handler, ctx);
    volc_free_secret(generated);
    if (created != 0 || ctx->engine == NULL) {
        volc_stop_engine_locked(ctx);
        ESP_LOGE(TAG, "Create engine failed: volc_create returned %d", created);
        return ESP_FAIL;
    }

    xSemaphoreTake(ctx->tts_mux, portMAX_DELAY);
    ctx->tts_active = false;
    ctx->tts_stream_start = true;
    ctx->pcm_bytes = 0;
    ctx->opus_pts_us = 0;
    xSemaphoreGive(ctx->tts_mux);

    volc_opt_t opt = {
        .mode = VOLC_MODE_RTC,
        .bot_id = ctx->bot_id,
    };
    ctx->session_active = true;
    if (volc_start(ctx->engine, &opt) != 0) {
        volc_stop_engine_locked(ctx);
        ESP_LOGE(TAG, "Start engine failed: volc_start returned non-zero");
        return ESP_FAIL;
    }
    ctx->started = true;

    EventBits_t bits = xEventGroupWaitBits(ctx->evt_group,
                                           VOLC_EVT_CONNECTED | VOLC_EVT_DISCONNECTED,
                                           pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(ctx->cfg.connect_timeout_ms));
    if (bits & VOLC_EVT_DISCONNECTED) {
        volc_stop_engine_locked(ctx);
        return ESP_FAIL;
    }
    if (!(bits & VOLC_EVT_CONNECTED)) {
        volc_stop_engine_locked(ctx);
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

static esp_err_t volc_adapter_start(void *adapter_ctx)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    volc_engine_lock(ctx);
    esp_err_t ret = volc_start_locked(ctx);
    volc_engine_unlock(ctx);
    return ret;
}

static esp_err_t volc_adapter_stop(void *adapter_ctx)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    volc_engine_lock(ctx);
    if (atomic_load(&ctx->borrow_owner) != NULL) {
        ESP_LOGE(TAG, "Stop failed: backend handle is still borrowed");
        volc_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    bool was_started = ctx->started;
    if (was_started) {
        volc_stop_engine_locked(ctx);
    }
    volc_engine_unlock(ctx);
    if (was_started) {
        esp_err_t drain_ret = volc_drain_interrupt_timer(ctx);
        if (drain_ret != ESP_OK) {
            ESP_LOGE(TAG, "Stop failed: drain barrier timer start returned %s", esp_err_to_name(drain_ret));
            return drain_ret;
        }
    }
    return ESP_OK;
}

static esp_err_t volc_adapter_send_frame(void *adapter_ctx, const esp_media_frame_t *frame)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    if (!volc_engine_lock_timeout(ctx, 0)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
            volc_audio_frame_info_t info = {
                .data_type = volc_codec_to_data_type(ctx->audio_codec),
                .commit = false,
            };
            ret = volc_send_audio_data(ctx->engine, frame->data, frame->size, &info) == 0 ? ESP_OK : ESP_FAIL;
        } else if (frame->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
            if (esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL) {
                volc_video_frame_info_t info = {
                    .data_type = ctx->video_codec == VOLC_VIDEO_CODEC_TYPE_H264 ?
                                 VOLC_VIDEO_DATA_TYPE_H264 : VOLC_VIDEO_DATA_TYPE_JPEG,
                };
                ret = volc_send_video_data(ctx->engine, frame->data, frame->size, &info) == 0 ? ESP_OK : ESP_FAIL;
            }
        } else {
            ret = ESP_ERR_NOT_SUPPORTED;
        }
    }
    volc_engine_unlock(ctx);
    return ret;
}

static esp_err_t volc_adapter_send_text(void *adapter_ctx, const char *text)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    volc_engine_lock(ctx);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        volc_stop_interrupt_locked(ctx);
        ret = volc_send_text_to_agent(ctx->engine, text, VOLC_AGENT_TYPE_LLM,
                                      VOLC_TEXT_INTERRUPT_MODE) == 0 ? ESP_OK : ESP_FAIL;
    }
    volc_engine_unlock(ctx);
    return ret;
}

static esp_err_t volc_adapter_send_custom_data(void *adapter_ctx, const char *data)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    volc_engine_lock(ctx);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        volc_message_info_t info = {.is_binary = false};
        ret = volc_send_message(ctx->engine, data, strlen(data), &info) == 0 ? ESP_OK : ESP_FAIL;
    }
    volc_engine_unlock(ctx);
    return ret;
}

static esp_err_t volc_adapter_cancel_response(void *adapter_ctx)
{
    esp_llm_volc_ctx_t *ctx = (esp_llm_volc_ctx_t *)adapter_ctx;
    if (!volc_engine_lock_timeout(ctx, pdMS_TO_TICKS(VOLC_CANCEL_LOCK_TIMEOUT_MS))) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        volc_start_interrupt_locked(ctx);
        ret = ESP_OK;
    }
    volc_engine_unlock(ctx);
    return ret;
}

#define ESP_LLM_VOLC_CAPABILITIES  ((esp_llm_capability_t)(                              \
                                    ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_AUDIO_OUTPUT   \
                                    | ESP_LLM_CAP_VIDEO_INPUT | ESP_LLM_CAP_VIDEO_OUTPUT \
                                    | ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_CUSTOM_DATA   \
                                    | ESP_LLM_CAP_CANCEL_RESPONSE))

static const esp_llm_adapter_ops_t s_volc_ops = {
    .create           = volc_adapter_create,
    .destroy          = volc_adapter_destroy,
    .start            = volc_adapter_start,
    .stop             = volc_adapter_stop,
    .send_text        = volc_adapter_send_text,
    .send_frame       = volc_adapter_send_frame,
    .send_custom_data = volc_adapter_send_custom_data,
    .cancel_response  = volc_adapter_cancel_response,
};

static const esp_llm_adapter_desc_t s_volc_desc = {
    .api_version  = "1.0",
    .name         = ESP_LLM_ADAPTER_VOLC,
    .capabilities = ESP_LLM_VOLC_CAPABILITIES,
    .ops          = &s_volc_ops,
};

esp_err_t esp_llm_volc_create(const esp_llm_volc_cfg_t *cfg,
                              esp_llm_service_t **out_service)
{
    if (cfg == NULL) {
        ESP_LOGE(TAG, "Create failed: cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    return esp_llm_service_create(&s_volc_desc, cfg, sizeof(*cfg), &cfg->service, out_service);
}

esp_err_t esp_llm_volc_send_text_to_tts(esp_llm_service_t *service, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        ESP_LOGE(TAG, "Send TTS failed: text is empty");
        return ESP_ERR_INVALID_ARG;
    }

    esp_llm_volc_ctx_t *ctx = NULL;
    esp_err_t ret = volc_enter_control(service, &ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Send TTS failed: %s", esp_err_to_name(ret));
        return ret;
    }
    volc_stop_interrupt_locked(ctx);
    ret = volc_send_text_to_agent(ctx->engine, text, VOLC_AGENT_TYPE_TTS,
                                  VOLC_TEXT_INTERRUPT_MODE) == 0 ? ESP_OK : ESP_FAIL;
    volc_engine_unlock(ctx);
    return ret;
}

esp_err_t esp_llm_volc_backend_acquire(esp_llm_service_t *service,
                                       esp_llm_volc_backend_t *out_backend)
{
    if (out_backend == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_backend = (esp_llm_volc_backend_t){0};

    esp_llm_volc_ctx_t *ctx = NULL;
    esp_err_t ret = volc_enter_control(service, &ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Backend acquire failed: %s", esp_err_to_name(ret));
        return ret;
    }
    if (atomic_load(&ctx->borrow_owner) != NULL) {
        ESP_LOGE(TAG, "Backend acquire failed: a borrow is already outstanding");
        volc_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&ctx->borrow_owner, xTaskGetCurrentTaskHandle());
    out_backend->engine = ctx->engine;
    return ESP_OK;
}

esp_err_t esp_llm_volc_backend_release(esp_llm_service_t *service)
{
    esp_llm_volc_ctx_t *ctx = NULL;
    esp_err_t ret = esp_llm_adapter_ctx_get(service, ESP_LLM_ADAPTER_VOLC, (void **)&ctx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Backend release failed: %s", esp_err_to_name(ret));
        return ret;
    }
    TaskHandle_t owner = atomic_load(&ctx->borrow_owner);
    if (owner == NULL || owner != xTaskGetCurrentTaskHandle()) {
        ESP_LOGE(TAG, "Backend release failed: %s",
                 owner == NULL ? "no borrow is outstanding" : "caller does not own the borrow");
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&ctx->borrow_owner, NULL);
    volc_engine_unlock(ctx);
    return ESP_OK;
}
