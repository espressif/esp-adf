/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sys/lock.h"

#include "esp_log.h"
#include "mbedtls/platform_util.h"

#include "esp_llm_baidu_internal.h"

static const char *TAG = "ESP_LLM_BAIDU_AGENT";

#define BAIDU_RECONNECT_TASK_STACK  (8192U)

static _lock_t s_reconnect_lock;

static bool jpeg_is_complete(const uint8_t *data, size_t size)
{
    return data != NULL && size >= 4 && data[0] == 0xFF && data[1] == 0xD8 &&
           data[size - 2] == 0xFF && data[size - 1] == 0xD9;
}

static int vision_mode_to_sdk(esp_llm_baidu_vision_mode_t mode)
{
    switch (mode) {
        case ESP_LLM_BAIDU_VISION_MODE_IMAGE:
            return VISION_MODE_IMAGE;
        case ESP_LLM_BAIDU_VISION_MODE_STREAM:
            return VISION_MODE_STREAM;
        default:
            return -1;
    }
}

static int effective_vision_sdk_mode(const esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->cfg.agent.scene.scene_type == ESP_LLM_BAIDU_SCENE_VOICE_CHAT) {
        return -1;
    }
    return vision_mode_to_sdk(ctx->cfg.vision.vision_mode);
}

static int effective_vision_expire_sec(const esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || effective_vision_sdk_mode(ctx) < 0) {
        return 0;
    }
    return ctx->cfg.vision.vision_expire_sec;
}

static Region region_to_sdk(esp_llm_baidu_region_t region)
{
    switch (region) {
        case ESP_LLM_BAIDU_REGION_BD_DEV:
            return REGION_BD_DEV;
        case ESP_LLM_BAIDU_REGION_EUROPE:
            return REGION_EUROPE;
        case ESP_LLM_BAIDU_REGION_AMERICA:
            return REGION_AMERICA;
        case ESP_LLM_BAIDU_REGION_OVERSEAS:
            return REGION_OVERSEAS;
        case ESP_LLM_BAIDU_REGION_GLOBAL:
            return REGION_GLOBAL;
        default:
            return REGION_MAINLAND;
    }
}

static void send_agent_event(esp_llm_baidu_ctx_t *ctx, const char *event)
{
    if (ctx == NULL || event == NULL || !baidu_engine_lock(ctx)) {
        return;
    }
    if (ctx->engine != NULL) {
        baidu_chat_agent_engine_send_event_to_agent(ctx->engine, event);
    }
    baidu_engine_unlock(ctx);
}

static bool json_token_is_safe(const char *value)
{
    /* Values spliced into the engine JSON templates are identifiers (app id, model,
       language, dfda). Quotes, backslashes and control characters would break the
       nested JSON or inject fields, so they are rejected instead of escaped. */
    for (const unsigned char *p = (const unsigned char *)value; p != NULL && *p != '\0'; p++) {
        if (*p == '"' || *p == '\\' || *p < 0x20) {
            return false;
        }
    }
    return true;
}

static bool is_hex_digit(unsigned char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool vision_prompt_is_safe(const char *prompt)
{
    /* The prompt keeps its pre-escaped convention (the built-in prompt carries
       escaped newlines), so it is validated rather than re-escaped: no raw control
       characters, no unescaped quotes, and only valid JSON escape sequences
       (\", \\, \/, \b, \f, \n, \r, \t, \uXXXX). */
    if (prompt == NULL) {
        return true;
    }
    const unsigned char *p = (const unsigned char *)prompt;
    for (size_t i = 0; p[i] != '\0'; i++) {
        if (p[i] < 0x20 || p[i] == '"') {
            return false;
        }
        if (p[i] == '\\') {
            unsigned char esc = p[++i];
            switch (esc) {
                case '"':
                case '\\':
                case '/':
                case 'b':
                case 'f':
                case 'n':
                case 'r':
                case 't':
                    break;
                case 'u':
                    for (int k = 0; k < 4; k++) {
                        if (!is_hex_digit(p[++i])) {
                            return false;
                        }
                    }
                    break;
                default:
                    return false;
            }
        }
    }
    return true;
}

static bool vision_cmd_is_valid(const char *fmt)
{
    /* The command template is a printf format fed with exactly three strings
       (prefix, model type, prompt); anything else would be undefined behaviour. */
    int strings = 0;
    for (const char *p = fmt; *p != '\0'; p++) {
        if (*p != '%') {
            continue;
        }
        p++;
        if (*p == '%') {
            continue;
        }
        if (*p != 's') {
            return false;
        }
        strings++;
    }
    return strings == 3;
}

static esp_err_t check_vision_prompt_cfg(const esp_llm_baidu_ctx_t *ctx)
{
    const char *cmd = ctx->cfg.agent.prompt.vision_prompt_cmd;
    if (cmd != NULL && !vision_cmd_is_valid(cmd)) {
        ESP_LOGE(TAG, "Vision prompt: vision_prompt_cmd must contain exactly three %%s and no other conversion");
        return ESP_ERR_INVALID_ARG;
    }
    const char *model = ctx->cfg.agent.prompt.vision_model_type;
    if (model != NULL && !json_token_is_safe(model)) {
        ESP_LOGE(TAG, "Vision prompt: vision_model_type contains a quote, backslash or control character");
        return ESP_ERR_INVALID_ARG;
    }
    const char *prompt = ctx->cfg.agent.prompt.vision_prompt;
    if (prompt != NULL && !vision_prompt_is_safe(prompt)) {
        ESP_LOGE(TAG, "Vision prompt: vision_prompt contains an unescaped quote, trailing backslash, or control character");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t update_vision_prompt(esp_llm_baidu_ctx_t *ctx, const char *prompt)
{
    if (ctx == NULL || ctx->query_text == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const char *cmd = ctx->cfg.agent.prompt.vision_prompt_cmd != NULL ? ctx->cfg.agent.prompt.vision_prompt_cmd : ESP_LLM_BAIDU_VISION_PROMPT_CMD;
    const char *model = ctx->cfg.agent.prompt.vision_model_type != NULL ? ctx->cfg.agent.prompt.vision_model_type : ESP_LLM_BAIDU_DEFAULT_VISION_MODEL_TYPE;
    const char *prompt_str = prompt != NULL ? prompt : "";
    esp_err_t check = check_vision_prompt_cfg(ctx);
    if (check != ESP_OK) {
        return check;
    }
    if (!vision_prompt_is_safe(prompt_str)) {
        ESP_LOGE(TAG, "Vision prompt: prompt contains an unescaped quote, trailing backslash, or control character");
        return ESP_ERR_INVALID_ARG;
    }

    /* cmd is either the built-in template or a user template checked by
       vision_cmd_is_valid() to take exactly three strings. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    int written = snprintf(ctx->query_text, (size_t)ctx->cfg.agent.prompt.query_buf_size, cmd,
                           AGENT_EVENT_UPDATE_SYSTEM_PROMPT, model, prompt_str);
#pragma GCC diagnostic pop
    if (written < 0 || written >= ctx->cfg.agent.prompt.query_buf_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    send_agent_event(ctx, ctx->query_text);
    return ESP_OK;
}

static esp_err_t setup_scene(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL || ctx->engine == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const esp_llm_baidu_resolved_scene_t *scene = &ctx->resolved_scene;
    int sdk_mode = effective_vision_sdk_mode(ctx);
    int expire_sec = effective_vision_expire_sec(ctx);

    switch (ctx->cfg.agent.scene.scene_type) {
        case ESP_LLM_BAIDU_SCENE_IMAGE_UNDERSTANDING: {
            const char *prompt = ctx->cfg.agent.prompt.vision_prompt != NULL ?
                                 ctx->cfg.agent.prompt.vision_prompt : ESP_LLM_BAIDU_OBJECT_VISION_PROMPT;
            esp_err_t ret = update_vision_prompt(ctx, prompt);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Scene setup failed: vision prompt update returned %s", esp_err_to_name(ret));
                return ret;
            }
            send_agent_event(ctx, AGENT_EVENT_DISABLE_MEDIA_GENERATE);
            if (!baidu_engine_lock(ctx)) {
                return ESP_ERR_INVALID_STATE;
            }
            if (ctx->engine == NULL) {
                baidu_engine_unlock(ctx);
                return ESP_ERR_INVALID_STATE;
            }
            baidu_chat_agent_engine_update_visual_mode(ctx->engine, sdk_mode, expire_sec);
            baidu_engine_unlock(ctx);
            break;
        }
        case ESP_LLM_BAIDU_SCENE_IMAGE_GENERATION:
            if (!baidu_engine_lock(ctx)) {
                return ESP_ERR_INVALID_STATE;
            }
            if (ctx->engine == NULL) {
                baidu_engine_unlock(ctx);
                return ESP_ERR_INVALID_STATE;
            }
            baidu_chat_agent_engine_update_visual_mode(ctx->engine, sdk_mode, expire_sec);
            baidu_engine_unlock(ctx);
            send_agent_event(ctx, AGENT_EVENT_ENABLE_MEDIA_GENERATE);
            ESP_LOGI(TAG, "[SCENE] Image generation: ENABLE_MEDIA_GENERATE");
            break;
        case ESP_LLM_BAIDU_SCENE_MULTI_MODAL:
            if (!baidu_engine_lock(ctx)) {
                return ESP_ERR_INVALID_STATE;
            }
            if (ctx->engine == NULL) {
                baidu_engine_unlock(ctx);
                return ESP_ERR_INVALID_STATE;
            }
            baidu_chat_agent_engine_update_visual_mode(ctx->engine, sdk_mode, expire_sec);
            baidu_engine_unlock(ctx);
            if (scene->enable_image_generate) {
                send_agent_event(ctx, AGENT_EVENT_ENABLE_MEDIA_GENERATE);
            }
            break;
        case ESP_LLM_BAIDU_SCENE_VOICE_CHAT:
        default:
            send_agent_event(ctx, AGENT_EVENT_DISABLE_MEDIA_GENERATE);
            if (!baidu_engine_lock(ctx)) {
                return ESP_ERR_INVALID_STATE;
            }
            if (ctx->engine == NULL) {
                baidu_engine_unlock(ctx);
                return ESP_ERR_INVALID_STATE;
            }
            baidu_chat_agent_engine_update_visual_mode(ctx->engine, sdk_mode, expire_sec);
            baidu_engine_unlock(ctx);
            break;
    }
    return ESP_OK;
}

#define BAIDU_ENGINE_CONFIG_UNSAFE  (-2)

static int build_engine_config(char *buf, size_t buf_size, const esp_llm_baidu_ctx_t *ctx, bool enable_visual)
{
    const esp_llm_baidu_engine_cfg_t *eng = &ctx->cfg.agent.engine;
    const esp_llm_baidu_account_cfg_t *acc = &ctx->cfg.agent.account;

    if (eng->config_json_raw != NULL && eng->config_json_raw[0] != '\0') {
        return snprintf(buf, buf_size, "%s", eng->config_json_raw);
    }

    int width = ESP_LLM_BAIDU_DEFAULT_VIDEO_WIDTH;
    int height = ESP_LLM_BAIDU_DEFAULT_VIDEO_HEIGHT;
    if (baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP)) {
        width = (int)baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP)->info.video.width;
        height = (int)baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP)->info.video.height;
    } else if (baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN)) {
        width = (int)baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN)->info.video.width;
        height = (int)baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_DN)->info.video.height;
    }
    const char *rtc_ac = baidu_agent_sdk_rtc_ac(&ctx->cfg);
    const char *fmt = baidu_rtc_ac_is_opus(rtc_ac) ? ESP_LLM_BAIDU_ENGINE_CONFIG_FORMAT_OPUS
                                                    : ESP_LLM_BAIDU_ENGINE_CONFIG_FORMAT;

    const char *tokens[] = {
        baidu_str_or(acc->app_id, ""), baidu_str_or(acc->llm, ESP_LLM_BAIDU_DEFAULT_LLM), rtc_ac,
        baidu_str_or(acc->lang, ESP_LLM_BAIDU_DEFAULT_LANG), baidu_str_or(eng->dfda, ESP_LLM_BAIDU_DEFAULT_DFDA),
    };
    for (size_t i = 0; i < sizeof(tokens) / sizeof(tokens[0]); i++) {
        if (!json_token_is_safe(tokens[i])) {
            ESP_LOGE(TAG, "Engine config: app_id, llm, lang or dfda contains a quote, backslash or control character");
            return BAIDU_ENGINE_CONFIG_UNSAFE;
        }
    }

    /* fmt is one of the two literal templates selected above. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
    return snprintf(buf, buf_size, fmt,
                    baidu_str_or(acc->app_id, ""),
                    baidu_str_or(acc->llm, ESP_LLM_BAIDU_DEFAULT_LLM),
                    rtc_ac,
                    baidu_str_or(acc->lang, ESP_LLM_BAIDU_DEFAULT_LANG),
                    enable_visual ? "true" : "false",
                    baidu_str_or(eng->dfda, ESP_LLM_BAIDU_DEFAULT_DFDA),
                    width, height);
#pragma GCC diagnostic pop
}

static esp_err_t copy_engine_param(char *dst, size_t dst_size, const char *src, const char *name)
{
    /* SDK fields are fixed-size; a truncated URL, id or license key would only show
       up later as an opaque login failure. Never log the value itself. */
    int n = snprintf(dst, dst_size, "%s", src != NULL ? src : "");
    if (n < 0 || (size_t)n >= dst_size) {
        ESP_LOGE(TAG, "Engine params: %s is longer than %u characters", name,
                 (unsigned)(dst_size - 1));
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

#define BAIDU_COPY_PARAM(field, src, name)  do {                                   \
    esp_err_t _copy_ret = copy_engine_param(params->field, sizeof(params->field),  \
                                            (src),                                 \
                                            (name));                               \
    if (_copy_ret != ESP_OK) {                                                     \
        return _copy_ret;                                                          \
    }                                                                              \
} while (0)

static esp_err_t fill_engine_params(esp_llm_baidu_ctx_t *ctx, AgentEngineParams *params)
{
    const esp_llm_baidu_account_cfg_t *acc = &ctx->cfg.agent.account;
    const esp_llm_baidu_engine_cfg_t *eng = &ctx->cfg.agent.engine;
    /* Official 文生图 config sets enable_visual true so the cloud opens the
       picture downlink. ImageGeneration has enable_visual=false (no camera)
       but still needs this JSON flag, same as params->enable_video. */
    bool enable_visual = ctx->resolved_scene.enable_visual ||
                         ctx->resolved_scene.enable_image_generate;

    memset(params, 0, sizeof(*params));
    BAIDU_COPY_PARAM(agent_platform_url, baidu_str_or(acc->server_url, ""), "server_url");
    BAIDU_COPY_PARAM(appid, baidu_str_or(acc->app_id, ""), "app_id");
    BAIDU_COPY_PARAM(userId, baidu_str_or(acc->user_id, ""), "user_id");
    BAIDU_COPY_PARAM(workflow, baidu_str_or(acc->workflow, ESP_LLM_BAIDU_DEFAULT_WORKFLOW), "workflow");
    BAIDU_COPY_PARAM(llm, baidu_str_or(acc->llm, ESP_LLM_BAIDU_DEFAULT_LLM), "llm");
    BAIDU_COPY_PARAM(lang, baidu_str_or(acc->lang, ESP_LLM_BAIDU_DEFAULT_LANG), "lang");
    BAIDU_COPY_PARAM(AudioOutcodecType, baidu_agent_sdk_rtc_ac(&ctx->cfg), "audio out codec");
    /* AudioIn is the send_audio payload. rtc_ac / AudioOut is the wire codec:
       opus+opus passthrough, or pcm+g722 with G.722 inside the Baidu lib. */
    BAIDU_COPY_PARAM(AudioIncodecType, baidu_agent_sdk_uplink_codec(&ctx->cfg), "audio in codec");
    BAIDU_COPY_PARAM(cer, baidu_str_or(eng->cer, ESP_LLM_BAIDU_DEFAULT_CER), "cer");
    BAIDU_COPY_PARAM(license_key, acc->license_key != NULL ? acc->license_key : "", "license_key");

    int needed = build_engine_config(params->config, sizeof(params->config), ctx, enable_visual);
    if (needed == BAIDU_ENGINE_CONFIG_UNSAFE) {
        return ESP_ERR_INVALID_ARG;
    }
    if (needed < 0 || (size_t)needed >= sizeof(params->config)) {
        ESP_LOGE(TAG, "Engine params: config JSON is longer than %u characters",
                 (unsigned)(sizeof(params->config) - 1));
        return ESP_ERR_INVALID_SIZE;
    }

    params->instance_id = acc->instance_id;
    params->verbose = eng->verbose;
    params->enable_local_agent = eng->enable_local_agent;
    params->enable_voice_interrupt = eng->enable_voice_interrupt;
    params->disable_send_mute_data = eng->disable_send_mute_data;
    params->level_voice_interrupt = eng->level_voice_interrupt;
    params->AudioInChannel = 1;
    params->AudioInFrequency = BAIDU_TTS_PCM_RATE;
    if (baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP)) {
        params->AudioInFrequency =
            (int)baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP)->info.audio.sample_rate;
    }
    params->region = region_to_sdk(eng->region);
    params->enable_video = enable_visual;
    params->enable_internal_device = false;
    return ESP_OK;
}

#undef BAIDU_COPY_PARAM

static void release_engine_params(AgentEngineParams *params)
{
    if (params != NULL) {
        /* The struct holds app_id and license_key copies. */
        mbedtls_platform_zeroize(params, sizeof(*params));
        free(params);
    }
}

esp_err_t baidu_agent_check_params(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    AgentEngineParams *params = calloc(1, sizeof(*params));
    if (params == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = fill_engine_params(ctx, params);
    release_engine_params(params);
    if (ret == ESP_OK) {
        ret = check_vision_prompt_cfg(ctx);
    }
    return ret;
}

static void on_error(int err_code, const char *err_msg)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx != NULL) {
        ESP_LOGE(TAG, "Engine failed: code %d, %s", err_code, err_msg ? err_msg : "");
        (void)baidu_emit(ctx, ESP_LLM_EVENT_ERROR, "ERROR",
                         ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                         err_msg, err_msg != NULL ? strlen(err_msg) : 0);
        baidu_callback_exit(ctx);
    }
}

static void agent_request_reconnect(esp_llm_baidu_ctx_t *ctx, const char *reason);

static void on_call_state(AGentCallState state)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Call state changed: %d", state);
    if (state == AGENT_LOGIN_SUCCESS) {
        /* LOGIN_SUCCESS and CONNECTION_STATE_CONNECTED both mark the session up;
           ESP_LLM_EVENT_CONNECTED is emitted only on the down -> up transition. */
        bool emit_connected = false;
        if (baidu_engine_lock(ctx)) {
            if (ctx->engine != NULL) {
                emit_connected = !ctx->connected;
                ctx->connected = true;
            }
            baidu_engine_unlock(ctx);
        }
        if (ctx->evt_group != NULL) {
            xEventGroupSetBits(ctx->evt_group, BAIDU_JOIN_EVENT_BIT);
        }
        ESP_LOGI(TAG, "Login succeeded: uplink enabled when media is ready");
        if (emit_connected) {
            (void)baidu_emit(ctx, ESP_LLM_EVENT_CONNECTED,
                             "CALL_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_NONE,
                             &state, sizeof(state));
        }
    } else if (state == AGENT_LOGIN_FAIL) {
        if (baidu_engine_lock(ctx)) {
            ctx->connected = false;
            ctx->media_ready = false;
            baidu_engine_unlock(ctx);
        }
        if (ctx->evt_group != NULL) {
            xEventGroupSetBits(ctx->evt_group, BAIDU_JOIN_FAIL_BIT);
        }
        ESP_LOGE(TAG, "Login failed");
        (void)baidu_emit(ctx, ESP_LLM_EVENT_ERROR,
                         "CALL_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_NONE,
                         &state, sizeof(state));
        agent_request_reconnect(ctx, "login_fail");
    } else if (state == AGENT_CALL_FAIL) {
        if (baidu_engine_lock(ctx)) {
            ctx->connected = false;
            ctx->media_ready = false;
            baidu_engine_unlock(ctx);
        }
        if (ctx->evt_group != NULL) {
            xEventGroupSetBits(ctx->evt_group, BAIDU_JOIN_FAIL_BIT);
        }
        (void)baidu_emit(ctx, ESP_LLM_EVENT_ERROR,
                         "CALL_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_NONE,
                         &state, sizeof(state));
        agent_request_reconnect(ctx, "call_fail");
    }
    baidu_callback_exit(ctx);
}

static void on_conn_state(AGentConnectState state)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Connection state changed: %d", state);
    if (state == AGENT_CONNECTION_STATE_CONNECTED) {
        bool emit_connected = false;
        if (baidu_engine_lock(ctx)) {
            if (ctx->engine != NULL) {
                emit_connected = !ctx->connected;
                /* A scheduled reconnect sees connected == true after its delay and skips
                   the teardown, so an SDK self-recovery is not destroyed. */
                ctx->connected = true;
            }
            baidu_engine_unlock(ctx);
        }
        _lock_acquire(&s_reconnect_lock);
        ctx->reconnect_attempts = 0;
        ctx->reconnect_pending = false;
        _lock_release(&s_reconnect_lock);
        ESP_LOGI(TAG, "Connected");
        if (emit_connected) {
            (void)baidu_emit(ctx, ESP_LLM_EVENT_CONNECTED,
                             "CONNECTION_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY,
                             ESP_LLM_ROLE_NONE, &state, sizeof(state));
        }
    } else if (state == AGENT_CONNECTION_STATE_RECONNECTING) {
        ESP_LOGI(TAG, "SDK reconnecting");
    } else if (state == AGENT_CONNECTION_STATE_DISCONNECTED) {
        if (baidu_engine_lock(ctx)) {
            ctx->connected = false;
            ctx->media_ready = false;
            baidu_engine_unlock(ctx);
        }
        ESP_LOGE(TAG, "Disconnect: session closed");
        (void)baidu_emit(ctx, ESP_LLM_EVENT_DISCONNECTED,
                         "CONNECTION_STATE", ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY,
                         ESP_LLM_ROLE_NONE, &state, sizeof(state));
        agent_request_reconnect(ctx, "disconnected");
    }
    baidu_callback_exit(ctx);
}

static void on_asr(const char *text, size_t text_len, bool final, const ASRExtInfo *info)
{
    (void)info;
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    if (text != NULL && text_len > 0) {
        /* User speech stays out of INFO logs; only its size is reported. */
        ESP_LOGI(TAG, "[UPLINK] ASR text %u bytes (final=%d)", (unsigned)text_len, final);
        ESP_LOGD(TAG, "[UPLINK] ASR: %.*s", (int)text_len, text);
        /* Partial and final transcripts are both plain text; partial ones are
           intermediate chunks of the same utterance. */
        (void)baidu_emit_chunk(ctx, ESP_LLM_EVENT_TEXT, "ASR", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                               ESP_LLM_ROLE_USER, text, text_len, final);
    } else {
        ESP_LOGD(TAG, "[UPLINK] ASR callback (final=%d, empty text)", final);
    }
    baidu_callback_exit(ctx);
}

static void on_subtitle(const char *text, bool final)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL || text == NULL) {
        if (ctx != NULL) {
            baidu_callback_exit(ctx);
        }
        return;
    }
    ESP_LOGD(TAG, "AI agent subtitle: %s (final=%d)", text, final);
    (void)baidu_emit_chunk(ctx, ESP_LLM_EVENT_TEXT, "AGENT_SUBTITLE", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                           ESP_LLM_ROLE_ASSISTANT, text, strlen(text), final);
    baidu_callback_exit(ctx);
}

static void on_speaking(bool speaking)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "AI agent speaking: %s", speaking ? "Start" : "Stop");
    if (baidu_tts_lock(ctx)) {
        if (speaking) {
            ctx->tts_session_open = true;
            ctx->tts_stream_start = true;
        } else {
            ctx->tts_session_open = false;
            (void)baidu_feed_tts_locked(ctx, NULL, 0, true);
        }
        baidu_tts_unlock(ctx);
    }
    (void)baidu_emit(ctx, ESP_LLM_EVENT_NONE, "SPEAKING",
                     ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_ASSISTANT,
                     &speaking, sizeof(speaking));
    baidu_callback_exit(ctx);
}

static void on_function_call(const char *id, const char *params)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Function call received (params %u bytes)",
             (unsigned)(params != NULL ? strlen(params) : 0));
    ESP_LOGD(TAG, "Function call, id: %s, params: %s", id ? id : "", params ? params : "");
    /* Cache the id so the application can answer with
       esp_llm_baidu_send_function_call_result(service, NULL, result). */
    if (baidu_engine_lock(ctx)) {
        int n = snprintf(ctx->fc_id, sizeof(ctx->fc_id), "%s", id != NULL ? id : "");
        if (n < 0 || (size_t)n >= sizeof(ctx->fc_id)) {
            /* A truncated id would make the cloud reject or misroute the result. */
            ESP_LOGE(TAG, "Function call id longer than %u characters, not cached",
                     (unsigned)(sizeof(ctx->fc_id) - 1));
            ctx->fc_id[0] = '\0';
        }
        baidu_engine_unlock(ctx);
    }
    (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE, "FUNCTION_CALL",
                     ESP_LLM_EVENT_PAYLOAD_TYPE_JSON, ESP_LLM_ROLE_NONE, params,
                     params != NULL ? strlen(params) : 0);
    baidu_callback_exit(ctx);
}

static void on_audio_player_op(const char *path, bool start)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "Audio player op. path: %s, start: %d", path ? path : "", start);

    (void)baidu_emit(ctx, ESP_LLM_EVENT_NONE,
                     start ? "AUDIO_PLAYER_START" : "AUDIO_PLAYER_STOP",
                     ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE,
                     path, path != NULL ? strlen(path) : 0);
    baidu_callback_exit(ctx);
}

static void on_media_setup(void)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    if (!baidu_engine_lock(ctx)) {
        baidu_callback_exit(ctx);
        return;
    }
    if (ctx->engine == NULL) {
        baidu_engine_unlock(ctx);
        baidu_callback_exit(ctx);
        return;
    }
    ESP_LOGI(TAG, "[MEDIA] Setup completed");
    if (ctx->cfg.agent.greeting_text != NULL && ctx->cfg.agent.greeting_text[0] != '\0') {
        baidu_chat_agent_engine_send_text_to_TTS(ctx->engine, ctx->cfg.agent.greeting_text);
    }
    baidu_engine_unlock(ctx);
    esp_err_t ret = setup_scene(ctx);
    ESP_LOGI(TAG, "[MEDIA] Scene setup result: %s, scene=%s",
             esp_err_to_name(ret),
             ctx->resolved_scene.scene_name != NULL ? ctx->resolved_scene.scene_name : "?");
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Agent media setup failed: scene setup returned %s", esp_err_to_name(ret));
        (void)baidu_emit(ctx, ESP_LLM_EVENT_ERROR, "MEDIA_SETUP",
                         ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_SYSTEM,
                         esp_err_to_name(ret), strlen(esp_err_to_name(ret)));
        baidu_callback_exit(ctx);
        return;
    }
    bool media_ready = false;
    if (baidu_engine_lock(ctx)) {
        if (ctx->engine != NULL && ctx->connected) {
            ctx->media_ready = true;
            media_ready = true;
        }
        baidu_engine_unlock(ctx);
    }
    if (media_ready) {
        ESP_LOGI(TAG, "Agent media ready, uplink ASR path open");
        (void)baidu_emit(ctx, ESP_LLM_EVENT_MEDIA_READY, "MEDIA_SETUP",
                         ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE, NULL, 0);
    }
    baidu_callback_exit(ctx);
}

static void on_audio_data(const uint8_t *data, size_t len)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL || data == NULL || len == 0) {
        if (ctx != NULL) {
            baidu_callback_exit(ctx);
        }
        return;
    }
    esp_err_t ret = ESP_OK;
    if (baidu_tts_lock(ctx)) {
        if (ctx->tts_session_open) {
            ret = baidu_feed_tts_locked(ctx, data, len, false);
        }
        baidu_tts_unlock(ctx);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Agent audio output failed: %s", esp_err_to_name(ret));
    }
    baidu_callback_exit(ctx);
}

static void on_video_data_cb(const uint8_t *data, size_t len, RtcImageType img_type, int width, int height)
{
    if (img_type != RTC_IMAGE_TYPE_JPEG) {
        return;
    }
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        ESP_LOGW(TAG, "[VIDEO] Dropped: adapter callback not active");
        return;
    }
    baidu_on_video_data(ctx, data, len, (int)img_type, width, height);
    baidu_callback_exit(ctx);
}

static void on_vision_request(void)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    ESP_LOGI(TAG, "[VISION] Image request, scene=%s vision_mode=%d",
             ctx->resolved_scene.scene_name != NULL ? ctx->resolved_scene.scene_name : "?",
             (int)ctx->cfg.vision.vision_mode);
    if (ctx->cfg.vision.vision_mode != ESP_LLM_BAIDU_VISION_MODE_IMAGE ||
        !baidu_scene_needs_camera(&ctx->resolved_scene)) {
        (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE,
                         "VISION_IMAGE_REQUEST", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                         ESP_LLM_ROLE_NONE, NULL, 0);
        baidu_callback_exit(ctx);
        return;
    }
    if (ctx->cfg.agent.scene.scene_type == ESP_LLM_BAIDU_SCENE_MULTI_MODAL &&
        ctx->resolved_scene.enable_image_generate) {
        send_agent_event(ctx, AGENT_EVENT_DISABLE_MEDIA_GENERATE);
        ESP_LOGI(TAG, "[VISION] Disable media generate for snapshot upload");
    }
    ctx->pending_snapshot = true;
    ESP_LOGI(TAG, "[VISION] Waiting capture frame to upload");
    (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE,
                     "VISION_IMAGE_REQUEST", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                     ESP_LLM_ROLE_NONE, NULL, 0);
    baidu_callback_exit(ctx);
}

static void on_vision_ack(const char *name)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx != NULL) {
        ESP_LOGI(TAG, "[VISION] Image uploaded ack: %s", name ? name : "");
        baidu_snapshot_release(ctx);
        if (ctx->cfg.agent.scene.scene_type == ESP_LLM_BAIDU_SCENE_MULTI_MODAL &&
            ctx->resolved_scene.enable_image_generate) {
            send_agent_event(ctx, AGENT_EVENT_ENABLE_MEDIA_GENERATE);
            ESP_LOGI(TAG, "[VISION] Re-enable media generate after snapshot ack");
        }
        (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE,
                         "VISION_IMAGE_ACK", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                         ESP_LLM_ROLE_NONE, name, name != NULL ? strlen(name) : 0);
        baidu_callback_exit(ctx);
    }
}

static void on_license(bool result)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx != NULL) {
        ESP_LOGI(TAG, "License result: %d", result);
        if (!result) {
            ESP_LOGE(TAG, "License validation failed");
        }
        (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE, "LICENSE",
                         ESP_LLM_EVENT_PAYLOAD_TYPE_BINARY, ESP_LLM_ROLE_NONE, &result, sizeof(result));
        baidu_callback_exit(ctx);
    }
}

static bool mem_contains(const char *buf, size_t len, const char *needle)
{
    /* Bounded search: SDK buffers described by (ptr, len) need not be NUL-terminated. */
    size_t n = strlen(needle);
    if (buf == NULL || n == 0 || len < n) {
        return false;
    }
    for (size_t i = 0; i + n <= len; i++) {
        if (memcmp(buf + i, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

static void on_media_generate_result(const char *result)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    size_t result_len = result != NULL ? strlen(result) : 0;
    if (result_len > 0) {
        ESP_LOGI(TAG, "[MEDIA-GEN] Result received (%u bytes)", (unsigned)result_len);
        ESP_LOGD(TAG, "[MEDIA-GEN] Result: %s", result);
        if (strstr(result, "\"error\":0") == NULL && strstr(result, "\"error\": 0") == NULL) {
            ESP_LOGW(TAG, "[MEDIA-GEN] Cloud generate failed; no JPEG/TTS until error is 0");
        }
    }
    /* Same as multimodal_assistant_app: JPEG arrives on onVideoData, not here. Forward
       the cloud result text so the application can see success or the error code. */
    (void)baidu_emit(ctx, ESP_LLM_EVENT_NONE,
                     "MEDIA_GENERATE_RESULT", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                     ESP_LLM_ROLE_NONE, result_len > 0 ? result : NULL, result_len);
    baidu_callback_exit(ctx);
}

static void on_media_generate_ack(const char *name)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx != NULL) {
        ESP_LOGD(TAG, "[MEDIA-GEN] Image uploaded ack: %s", name ? name : "");
        (void)baidu_emit(ctx, ESP_LLM_EVENT_NONE,
                         "MEDIA_GENERATE_ACK", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                         ESP_LLM_ROLE_NONE, name, name != NULL ? strlen(name) : 0);
        baidu_callback_exit(ctx);
    }
}

static void on_agent_event(const char *event_msg, size_t len)
{
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    if (event_msg != NULL && len > 0) {
        ESP_LOGI(TAG, "[AGENT] Event updated (%u bytes)", (unsigned)len);
        ESP_LOGD(TAG, "[AGENT] Event: %.*s", (int)len, event_msg);
        if (mem_contains(event_msg, len, "MEDIA_GENERATE_START")) {
            ESP_LOGI(TAG, "[VIDEO] Media generate started");
        }
    }
    (void)baidu_emit(ctx,  ESP_LLM_EVENT_NONE, "AGENT_EVENT",
                     ESP_LLM_EVENT_PAYLOAD_TYPE_JSON, ESP_LLM_ROLE_NONE, event_msg, len);
    baidu_callback_exit(ctx);
}

static const BaiduChatAgentEvent s_agent_events = {
    .onError                 = on_error,
    .onCallStateChange       = on_call_state,
    .onConnectionStateChange = on_conn_state,
    .onUserAsrSubtitle       = on_asr,
    .onAIAgentSubtitle       = on_subtitle,
    .onAIAgentSpeaking       = on_speaking,
    .onFunctionCall          = on_function_call,
    .onAudioPlayerOp         = on_audio_player_op,
    .onMediaSetup            = on_media_setup,
    .onAudioData             = on_audio_data,
    .onVideoData             = on_video_data_cb,
    .onLicenseResult         = on_license,
    .onAgentEventUpdated     = on_agent_event,
    .onVisionImageRequest    = on_vision_request,
    .onVisionImageAck        = on_vision_ack,
    .onMediaGenerateResult   = on_media_generate_result,
    .onMediaGenerateAck      = on_media_generate_ack,
};

static esp_err_t start_agent_engine(esp_llm_baidu_ctx_t *ctx);

static void wait_engine_task_done(esp_llm_baidu_ctx_t *ctx)
{
    if (!ctx->engine_task_running || ctx->evt_group == NULL) {
        return;
    }
    /* The start task owns its engine until it exits, and its last access to ctx is
       setting BAIDU_ENGINE_DONE_BIT. Wait without a bound so that stop/destroy never
       destroy the engine or free ctx while the task is still inside an SDK call. */
    (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_ENGINE_DONE_BIT, pdFALSE, pdTRUE,
                              portMAX_DELAY);
    ctx->engine_task_running = false;
}

static BaiduChatAgentEngine *agent_take_engine(esp_llm_baidu_ctx_t *ctx)
{
    /* Take ownership under engine_mux so that no uplink, control or callback path can
       still be using the pointer. The caller destroys it outside the lock because SDK
       callbacks also take engine_mux and destroy may wait for the callback thread. */
    bool locked = baidu_engine_lock(ctx);
    BaiduChatAgentEngine *engine = ctx->engine;
    ctx->engine = NULL;
    ctx->connected = false;
    ctx->media_ready = false;
    ctx->engine_start_ok = false;
    if (locked) {
        baidu_engine_unlock(ctx);
    }
    return engine;
}

static void engine_start_task(void *arg)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)arg;
    bool joined = false;

    BaiduChatAgentEngine *engine = baidu_create_chat_agent_engine(&s_agent_events);
    if (engine == NULL) {
        ESP_LOGE(TAG, "Create engine failed");
        goto done;
    }
    /* Publish early: SDK callbacks (media setup, scene setup) use ctx->engine while
       the call is being set up. Only this task destroys it until DONE is signalled. */
    (void)baidu_engine_lock(ctx);
    ctx->engine = engine;
    baidu_engine_unlock(ctx);

    AgentEngineParams *params = calloc(1, sizeof(*params));
    if (params == NULL) {
        ESP_LOGE(TAG, "Engine start failed: params allocation failed");
        goto done;
    }
    if (fill_engine_params(ctx, params) != ESP_OK) {
        release_engine_params(params);
        goto done;
    }
    ESP_LOGI(TAG, "Engine audio in=%s@%dHz rtc_ac/out=%s player_downlink=%d video=%d",
             params->AudioIncodecType[0] != '\0' ? params->AudioIncodecType
                                                 : ESP_LLM_BAIDU_DEFAULT_AUDIO_IN_CODEC,
             params->AudioInFrequency,
             params->AudioOutcodecType, (int)ctx->downlink_codec, params->enable_video);

    int ret = baidu_chat_agent_engine_init(engine, params);
    release_engine_params(params);
    if (ret != 200) {
        ESP_LOGE(TAG, "Engine init failed: code %d", ret);
        goto done;
    }

    baidu_chat_agent_engine_call(engine);
    EventBits_t bits = xEventGroupWaitBits(ctx->evt_group,
                                           BAIDU_JOIN_EVENT_BIT | BAIDU_JOIN_FAIL_BIT,
                                           pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(ctx->cfg.connect_timeout_ms));
    if ((bits & BAIDU_JOIN_EVENT_BIT) == 0) {
        if ((bits & BAIDU_JOIN_FAIL_BIT) != 0) {
            ESP_LOGE(TAG, "Agent join failed");
        } else {
            ESP_LOGE(TAG, "Agent join timeout after %u ms", (unsigned)ctx->cfg.connect_timeout_ms);
        }
        goto done;
    }
    joined = true;

done:;
    /* Decide under engine_mux whether the engine is kept. If start_agent_engine()
       already gave up waiting, it no longer owns the result, so a late join is
       destroyed here instead of leaving a connected engine in a stopped service. */
    BaiduChatAgentEngine *drop = NULL;
    (void)baidu_engine_lock(ctx);
    bool keep = joined && ctx->engine_start_waiting;
    ctx->engine_start_waiting = false;
    ctx->engine_start_ok = keep;
    if (!keep && engine != NULL) {
        drop = engine;
        if (ctx->engine == engine) {
            ctx->engine = NULL;
        }
        ctx->connected = false;
        ctx->media_ready = false;
    }
    baidu_engine_unlock(ctx);
    if (drop != NULL) {
        if (joined) {
            ESP_LOGW(TAG, "Engine joined after start gave up, destroying it");
        }
        baidu_callbacks_quiesce(ctx);
        baidu_chat_agent_engine_destroy(drop);
    }
    if (keep) {
        ESP_LOGI(TAG, "Baidu agent engine joined");
    }
    /* Last access to ctx: waiters may free it as soon as this bit is set. */
    if (ctx->evt_group != NULL) {
        xEventGroupSetBits(ctx->evt_group, BAIDU_ENGINE_DONE_BIT);
    }
    esp_gmf_oal_thread_delete(NULL);
}

static esp_err_t start_agent_engine(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx->engine_task_running) {
        /* A previous start timed out; its task destroys its own engine on exit. */
        if ((xEventGroupGetBits(ctx->evt_group) & BAIDU_ENGINE_DONE_BIT) == 0) {
            ESP_LOGE(TAG, "Engine start rejected: a previous start is still running");
            return ESP_ERR_INVALID_STATE;
        }
        ctx->engine_task_running = false;
    }
    xEventGroupClearBits(ctx->evt_group,
                         BAIDU_JOIN_EVENT_BIT | BAIDU_JOIN_FAIL_BIT | BAIDU_ENGINE_DONE_BIT);
    baidu_callbacks_resume(ctx);
    (void)baidu_engine_lock(ctx);
    ctx->engine_start_ok = false;
    ctx->engine_start_waiting = true;
    baidu_engine_unlock(ctx);

    /* Mark the task as running before it exists: it runs at a higher priority and may
       finish before thread_create returns, so no handle is published back. */
    ctx->engine_task_running = true;
    if (esp_gmf_oal_thread_create(NULL, "brtc_engine", engine_start_task, ctx,
                                  ctx->cfg.agent.engine_stack_size, ctx->cfg.agent.engine_priority,
                                  BAIDU_ENGINE_STACK_IN_EXT, BAIDU_ENGINE_CORE_ID) != ESP_GMF_ERR_OK) {
        ESP_LOGE(TAG, "Engine start failed: GMF thread create failed");
        (void)baidu_engine_lock(ctx);
        ctx->engine_start_waiting = false;
        baidu_engine_unlock(ctx);
        ctx->engine_task_running = false;
        return ESP_ERR_NO_MEM;
    }

    EventBits_t bits = xEventGroupWaitBits(ctx->evt_group, BAIDU_ENGINE_DONE_BIT,
                                           pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS((uint32_t)ctx->cfg.connect_timeout_ms + BAIDU_ENGINE_START_EXTRA_MS));
    (void)baidu_engine_lock(ctx);
    bool abandoned = ctx->engine_start_waiting;
    ctx->engine_start_waiting = false;
    bool ok = !abandoned && ctx->engine_start_ok && ctx->engine != NULL;
    baidu_engine_unlock(ctx);

    if (abandoned) {
        /* The task keeps running; it destroys whatever it built when the SDK returns.
           Later start/stop/destroy wait for BAIDU_ENGINE_DONE_BIT before reusing ctx. */
        ESP_LOGE(TAG, "Engine start timed out, start task will discard its engine");
        return ESP_FAIL;
    }
    if (!ok && (bits & BAIDU_ENGINE_DONE_BIT) == 0) {
        /* The task already decided to fail and is releasing its engine. */
        bits = xEventGroupWaitBits(ctx->evt_group, BAIDU_ENGINE_DONE_BIT, pdFALSE, pdTRUE,
                                   pdMS_TO_TICKS(BAIDU_ENGINE_START_EXTRA_MS));
    }
    if ((bits & BAIDU_ENGINE_DONE_BIT) != 0) {
        ctx->engine_task_running = false;
    }
    if (!ok) {
        ESP_LOGE(TAG, "Engine start failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static bool reconnect_stop_requested(esp_llm_baidu_ctx_t *ctx)
{
    bool stop;

    _lock_acquire(&s_reconnect_lock);
    stop = ctx->reconnect_cancel || !ctx->started || !ctx->cfg.agent.auto_reconnect;
    _lock_release(&s_reconnect_lock);
    return stop;
}

static void reconnect_mark_done_locked(esp_llm_baidu_ctx_t *ctx)
{
    /* Publish DONE before clearing the flag under s_reconnect_lock so a retiring
       worker cannot be observed as inactive before signalling DONE. */
    if (ctx->evt_group != NULL) {
        xEventGroupSetBits(ctx->evt_group, BAIDU_RECONNECT_DONE_BIT);
    }
    ctx->reconnect_in_progress = false;
}

static void reconnect_mark_done(esp_llm_baidu_ctx_t *ctx)
{
    _lock_acquire(&s_reconnect_lock);
    reconnect_mark_done_locked(ctx);
    _lock_release(&s_reconnect_lock);
}

static bool reconnect_should_retry_or_retire(esp_llm_baidu_ctx_t *ctx,
                                             bool force_retry,
                                             bool check_max,
                                             bool reset_attempts)
{
    bool retry = false;

    _lock_acquire(&s_reconnect_lock);
    if (reset_attempts) {
        ctx->reconnect_attempts = 0;
    }
    if (!ctx->reconnect_cancel && ctx->started && ctx->cfg.agent.auto_reconnect) {
        if (ctx->reconnect_pending) {
            ctx->reconnect_pending = false;
            retry = true;
        } else {
            retry = force_retry;
        }
        if (retry && check_max) {
            uint32_t max = ctx->cfg.agent.reconnect_max_attempts;
            if (max > 0 && ctx->reconnect_attempts >= max) {
                retry = false;
            }
        }
    }
    if (!retry) {
        reconnect_mark_done_locked(ctx);
    }
    _lock_release(&s_reconnect_lock);
    return retry;
}

void baidu_agent_cancel_reconnect(esp_llm_baidu_ctx_t *ctx)
{
    bool wait = false;

    if (ctx == NULL) {
        return;
    }

    _lock_acquire(&s_reconnect_lock);
    ctx->reconnect_cancel = true;
    ctx->reconnect_pending = false;
    wait = ctx->reconnect_in_progress;
    _lock_release(&s_reconnect_lock);

    if (ctx->evt_group != NULL) {
        xEventGroupSetBits(ctx->evt_group, BAIDU_RECONNECT_CANCEL_BIT);
    }
    if (!wait) {
        return;
    }
    if (ctx->evt_group != NULL) {
        (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_RECONNECT_DONE_BIT,
                                  pdTRUE, pdTRUE, portMAX_DELAY);
    }
    while (true) {
        bool alive;

        _lock_acquire(&s_reconnect_lock);
        alive = ctx->reconnect_in_progress;
        _lock_release(&s_reconnect_lock);
        if (!alive) {
            break;
        }
        vTaskDelay(1);
    }
}

static void agent_reconnect_task(void *arg)
{
    esp_llm_baidu_ctx_t *ctx = (esp_llm_baidu_ctx_t *)arg;
    bool retired = false;

    while (ctx != NULL && !reconnect_stop_requested(ctx)) {
        uint32_t delay_ms = ctx->cfg.agent.reconnect_delay_ms;
        bool retry = false;
        uint32_t max;
        esp_err_t ret;

        if (delay_ms == 0) {
            delay_ms = ESP_LLM_BAIDU_DEFAULT_RECONNECT_DELAY_MS;
        }
        if (ctx->evt_group == NULL) {
            break;
        }
        (void)xEventGroupWaitBits(ctx->evt_group, BAIDU_RECONNECT_CANCEL_BIT,
                                  pdFALSE, pdTRUE, pdMS_TO_TICKS(delay_ms));
        if (reconnect_stop_requested(ctx)) {
            break;
        }

        wait_engine_task_done(ctx);
        /* The SDK may recover by itself during the delay (DISCONNECTED -> RECONNECTING
           -> CONNECTED). Check and take ownership under engine_mux so that a healthy
           session is not torn down and no user still holds the old engine pointer. */
        BaiduChatAgentEngine *old_engine = NULL;
        bool locked = baidu_engine_lock(ctx);
        bool healed = ctx->connected && ctx->engine != NULL;
        if (!healed) {
            old_engine = agent_take_engine(ctx);
        }
        if (locked) {
            baidu_engine_unlock(ctx);
        }
        if (healed) {
            ESP_LOGI(TAG, "Agent reconnect skipped: session recovered");
            if (!reconnect_should_retry_or_retire(ctx, false, false, true)) {
                retired = true;
                break;
            }
            continue;
        }
        if (baidu_tts_lock(ctx)) {
            ctx->tts_session_open = true;
            ctx->tts_stream_start = false;
            ctx->pcm_bytes = 0;
            ctx->opus_pts_us = 0;
            baidu_tts_unlock(ctx);
        }
        ctx->uplink_send_log_count = 0;
        if (old_engine != NULL) {
            ESP_LOGW(TAG, "Agent reconnect: destroy engine");
            /* Quiesce callbacks so disconnect/fail callbacks fired during destroy do not
               re-arm reconnect_pending; start_agent_engine() resumes callbacks before init. */
            baidu_callbacks_quiesce(ctx);
            baidu_chat_agent_engine_destroy(old_engine);
        }

        _lock_acquire(&s_reconnect_lock);
        uint32_t attempt = ctx->reconnect_attempts + 1;
        _lock_release(&s_reconnect_lock);
        ESP_LOGI(TAG, "Agent reconnect: restart engine (attempt %u)", (unsigned)attempt);
        ret = start_agent_engine(ctx);

        bool gave_up = false;
        _lock_acquire(&s_reconnect_lock);
        if (ret == ESP_OK) {
            ctx->reconnect_attempts = 0;
        } else {
            ctx->reconnect_attempts++;
            max = ctx->cfg.agent.reconnect_max_attempts;
            if (max == 0 || ctx->reconnect_attempts < max) {
                retry = true;
            } else {
                gave_up = true;
            }
        }
        attempt = ctx->reconnect_attempts;
        _lock_release(&s_reconnect_lock);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Agent reconnect succeeded");
        } else {
            ESP_LOGE(TAG, "Agent reconnect failed (attempt %u)", (unsigned)attempt);
        }
        if (gave_up) {
            ESP_LOGE(TAG, "Agent reconnect gave up after %u attempts",
                     (unsigned)ctx->cfg.agent.reconnect_max_attempts);
            (void)baidu_emit(ctx, ESP_LLM_EVENT_ERROR,
                             "RECONNECT_FAILED", ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT,
                             ESP_LLM_ROLE_SYSTEM, NULL, 0);
        }

        if (!reconnect_should_retry_or_retire(ctx, retry, true, false)) {
            retired = true;
            break;
        }
    }

    if (ctx != NULL && !retired) {
        reconnect_mark_done(ctx);
    }
    esp_gmf_oal_thread_delete(NULL);
}

static void agent_request_reconnect(esp_llm_baidu_ctx_t *ctx, const char *reason)
{
    uint32_t max;
    uint32_t stack;
    uint8_t prio;
    bool skipped_max = false;
    bool already = false;

    if (ctx == NULL) {
        return;
    }
    max = ctx->cfg.agent.reconnect_max_attempts;

    _lock_acquire(&s_reconnect_lock);
    if (!ctx->started || ctx->reconnect_cancel || !ctx->cfg.agent.auto_reconnect) {
        _lock_release(&s_reconnect_lock);
        return;
    }
    if (max > 0 && ctx->reconnect_attempts >= max) {
        skipped_max = true;
    } else if (ctx->reconnect_in_progress) {
        ctx->reconnect_pending = true;
        already = true;
    } else {
        ctx->reconnect_in_progress = true;
    }
    _lock_release(&s_reconnect_lock);

    if (skipped_max) {
        ESP_LOGW(TAG, "Reconnect skipped: max attempts (%u) reached", (unsigned)max);
        return;
    }
    if (already) {
        ESP_LOGD(TAG, "Reconnect already in progress (%s)", reason ? reason : "");
        return;
    }

    ESP_LOGW(TAG, "Agent reconnect scheduled (%s)", reason ? reason : "unknown");
    if (ctx->evt_group != NULL) {
        xEventGroupClearBits(ctx->evt_group, BAIDU_RECONNECT_DONE_BIT);
    }

    stack = ctx->cfg.agent.engine_stack_size;
    if (stack < BAIDU_RECONNECT_TASK_STACK) {
        stack = BAIDU_RECONNECT_TASK_STACK;
    }
    prio = ctx->cfg.agent.engine_priority > 0 ? (uint8_t)(ctx->cfg.agent.engine_priority - 1) : 5U;
    if (prio < 1U) {
        prio = 1U;
    }
    if (esp_gmf_oal_thread_create(NULL, "baidu_reconn", agent_reconnect_task, ctx,
                                  stack, prio, true, 0) != ESP_GMF_ERR_OK) {
        reconnect_mark_done(ctx);
        ESP_LOGE(TAG, "Create reconnect task failed: GMF thread create failed");
    }
}

static esp_err_t agent_mode_start(esp_llm_baidu_ctx_t *ctx)
{
    _lock_acquire(&s_reconnect_lock);
    ctx->reconnect_cancel = false;
    ctx->reconnect_pending = false;
    _lock_release(&s_reconnect_lock);
    if (ctx->evt_group != NULL) {
        xEventGroupClearBits(ctx->evt_group,
                             BAIDU_RECONNECT_CANCEL_BIT | BAIDU_RECONNECT_DONE_BIT);
    }
    return start_agent_engine(ctx);
}

static esp_err_t agent_mode_stop(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    baidu_agent_cancel_reconnect(ctx);
    wait_engine_task_done(ctx);
    /* Silence SDK callbacks before the engine goes away (adapter contract); callbacks
       fired by destroy itself are dropped and cannot schedule a reconnect. */
    baidu_callbacks_quiesce(ctx);
    /* Blocks while a backend borrow or an uplink/control call holds engine_mux. */
    BaiduChatAgentEngine *engine = agent_take_engine(ctx);
    if (engine != NULL) {
        baidu_chat_agent_engine_destroy(engine);
    }
    _lock_acquire(&s_reconnect_lock);
    ctx->reconnect_attempts = 0;
    _lock_release(&s_reconnect_lock);
    return ESP_OK;
}

static esp_err_t agent_mode_send_text(esp_llm_baidu_ctx_t *ctx, const char *text)
{
    if (ctx == NULL || text == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!baidu_engine_lock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        baidu_chat_agent_engine_send_text(ctx->engine, text);
        ret = ESP_OK;
    }
    baidu_engine_unlock(ctx);
    return ret;
}

static esp_err_t agent_send_video_locked(esp_llm_baidu_ctx_t *ctx, const esp_media_frame_t *frame)
{
    /* DVP JPEG is often truncated (NO-EOI). Seedream needs complete JPEGs.
       Skip the check for H.264 so NAL units are not dropped as incomplete JPEG. */
    if (baidu_stream_info(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP)->info.video.codec == ESP_FOURCC_MJPG &&
        !jpeg_is_complete(frame->data, frame->size)) {
        return ESP_OK;
    }

    if (ctx->cfg.vision.vision_mode == ESP_LLM_BAIDU_VISION_MODE_IMAGE) {
        /* Image mode uploads one snapshot per cloud request; frames sent before the
           request are dropped (README: send_frame() still returns ESP_OK). */
        if (!ctx->pending_snapshot) {
            return ESP_OK;
        }
        if (ctx->snap_mux == NULL ||
            xSemaphoreTake(ctx->snap_mux, pdMS_TO_TICKS(BAIDU_SNAPSHOT_LOCK_MS)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        esp_err_t ret = ESP_ERR_NO_MEM;
        uint8_t *copy = malloc(frame->size);
        if (copy != NULL) {
            memcpy(copy, frame->data, frame->size);
            baidu_snapshot_reset_locked(ctx);
            ctx->uplink_jpeg = copy;
            ctx->uplink_jpeg_size = frame->size;
            baidu_chat_agent_engine_send_video(ctx->engine, ctx->uplink_jpeg, ctx->uplink_jpeg_size);
            ctx->pending_snapshot = false;
            ret = ESP_OK;
        }
        xSemaphoreGive(ctx->snap_mux);
        return ret;
    }

    if (ctx->cfg.vision.vision_mode == ESP_LLM_BAIDU_VISION_MODE_STREAM) {
        baidu_chat_agent_engine_send_video(ctx->engine, frame->data, frame->size);
        return ESP_OK;
    }

    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t agent_mode_send_frame(esp_llm_baidu_ctx_t *ctx, const esp_media_frame_t *frame)
{
    if (ctx == NULL || frame == NULL || frame->data == NULL || frame->size == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        if (!baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_AUDIO_UP)) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    } else if (frame->type == ESP_MEDIA_TRACK_TYPE_VIDEO) {
        if (!baidu_stream_on(&ctx->cfg, ESP_LLM_MEDIA_STREAM_VIDEO_UP) ||
            !baidu_scene_needs_camera(&ctx->resolved_scene) ||
            ctx->cfg.vision.vision_mode == ESP_LLM_BAIDU_VISION_MODE_NONE) {
            return ESP_ERR_NOT_SUPPORTED;
        }
    } else {
        return ESP_ERR_NOT_SUPPORTED;
    }
    /* Never block the uplink path; a frame dropped while stop, reconnect or a
       control call holds engine_mux is a tolerated outcome. Checking and using
       ctx->engine under the lock keeps stop/reconnect from destroying it mid-call. */
    if (!baidu_engine_trylock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        if (ctx->connected && ctx->media_ready && ctx->engine != NULL) {
            baidu_chat_agent_engine_send_audio(ctx->engine, frame->data, frame->size);
            if (ctx->uplink_send_log_count < 3) {
                ESP_LOGI(TAG, "Uplink frame #%u size=%u in=%s",
                         (unsigned)(ctx->uplink_send_log_count + 1),
                         (unsigned)frame->size,
                         baidu_agent_sdk_uplink_codec(&ctx->cfg));
                ctx->uplink_send_log_count++;
            }
            ret = ESP_OK;
        }
    } else if (ctx->connected && ctx->engine != NULL) {
        ret = agent_send_video_locked(ctx, frame);
    }
    baidu_engine_unlock(ctx);
    return ret;
}

static esp_err_t agent_mode_send_custom_data(esp_llm_baidu_ctx_t *ctx, const char *data)
{
    if (ctx == NULL || data == NULL || data[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!baidu_engine_lock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->engine != NULL) {
        baidu_chat_agent_engine_send_event_to_agent(ctx->engine, data);
        ret = ESP_OK;
    }
    baidu_engine_unlock(ctx);
    return ret;
}

static esp_err_t agent_mode_cancel_response(esp_llm_baidu_ctx_t *ctx)
{
    /* May run from the AFE wake-up callback path: use trylock so we never
       deadlock if engine_mux is held during teardown or a backend borrow. */
    if (ctx == NULL || !baidu_engine_trylock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ctx->connected || ctx->engine == NULL) {
        baidu_engine_unlock(ctx);
        return ESP_ERR_INVALID_STATE;
    }
    const char *cmd = baidu_str_or(ctx->cfg.agent.wakeup_interrupt_cmd, ESP_LLM_BAIDU_WAKEUP_INTERRUPT_CMD);
    if (cmd[0] != '\0') {
        baidu_chat_agent_engine_send_event_to_agent(ctx->engine, (char *)cmd);
        ESP_LOGI(TAG, "Wakeup interrupt: event=%s", cmd);
    }
    baidu_chat_agent_engine_interrupt(ctx->engine);
    baidu_engine_unlock(ctx);
    return ESP_OK;
}

const esp_llm_baidu_mode_ops_t baidu_agent_mode_ops = {
    .start            = agent_mode_start,
    .stop             = agent_mode_stop,
    .send_text        = agent_mode_send_text,
    .send_frame       = agent_mode_send_frame,
    .send_custom_data = agent_mode_send_custom_data,
    .cancel_response  = agent_mode_cancel_response,
};
