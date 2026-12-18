/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"

#include "esp_llm_baidu_internal.h"

static const char *TAG = "ESP_LLM_BAIDU_INTERCOM";
static atomic_uint_fast32_t s_intercom_session_seq;

static uint32_t next_intercom_session(void)
{
    uint32_t next;
    do {
        next = (uint32_t)atomic_fetch_add(&s_intercom_session_seq, 1U) + 1U;
    } while (next == 0);
    return next;
}

static esp_err_t intercom_mode_stop(esp_llm_baidu_ctx_t *ctx);

static void intercom_emit(esp_llm_baidu_ctx_t *ctx, esp_llm_event_common_id_t id, const char *name)
{
    (void)baidu_emit(ctx, id, name, ESP_LLM_EVENT_PAYLOAD_TYPE_TEXT, ESP_LLM_ROLE_NONE, NULL, 0);
}

static void fill_intercom_defaults(esp_llm_baidu_ctx_t *ctx)
{
    esp_llm_baidu_intercom_cfg_t *ic = &ctx->cfg.intercom;
    ic->display_name = baidu_str_or(ic->display_name, "espcall");
    ic->token = baidu_str_or(ic->token, "no_token");

    if (ic->user_id == ctx->intercom_user_id) {
        return;
    }
    if (ic->user_id != NULL && ic->user_id[0] != '\0') {
        snprintf(ctx->intercom_user_id, sizeof(ctx->intercom_user_id), "%s", ic->user_id);
    } else {
        snprintf(ctx->intercom_user_id, sizeof(ctx->intercom_user_id), "600%04d",
                 (int)(esp_random() % 10000 + 3));
    }
    ic->user_id = ctx->intercom_user_id;
}

static void intercom_auto_reconnect(void *h)
{
    uint32_t session = (uint32_t)(uintptr_t)h;
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    baidu_engine_lock(ctx);
    if (ctx->rtc_client != NULL && ctx->intercom_session == session) {
        ctx->connected = false;
        (void)brtc_logout_room(ctx->rtc_client);
        if (brtc_login_room(ctx->rtc_client,
                            ctx->cfg.intercom.room_name,
                            ctx->intercom_user_id,
                            ctx->cfg.intercom.display_name,
                            ctx->cfg.intercom.token) == 1) {
            ESP_LOGI(TAG, "Intercom re-login requested");
        } else {
            ESP_LOGW(TAG, "Intercom re-login request failed");
        }
    }
    baidu_engine_unlock(ctx);
    baidu_callback_exit(ctx);
}

static void on_rtc_message(RtcMessage *msg)
{
    if (msg == NULL) {
        return;
    }
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    switch (msg->msgType) {
        case RTC_MESSAGE_ROOM_EVENT_LOGIN_OK: {
            bool was_connected = true;
            bool active = false;
            baidu_engine_lock(ctx);
            if (ctx->rtc_client != NULL) {
                was_connected = ctx->connected;
                ctx->connected = true;
                active = true;
            }
            baidu_engine_unlock(ctx);
            if (active) {
                xEventGroupSetBits(ctx->evt_group, BAIDU_JOIN_EVENT_BIT);
                if (!was_connected) {
                    intercom_emit(ctx, ESP_LLM_EVENT_CONNECTED, "INTERCOM_LOGIN_OK");
                }
            }
            break;
        }
        case RTC_MESSAGE_ROOM_EVENT_LOGIN_ERROR:
        case RTC_MESSAGE_ROOM_EVENT_LOGIN_TIMEOUT:
            baidu_engine_lock(ctx);
            ctx->connected = false;
            baidu_engine_unlock(ctx);
            xEventGroupSetBits(ctx->evt_group, BAIDU_JOIN_FAIL_BIT);
            intercom_emit(ctx, ESP_LLM_EVENT_ERROR,
                          msg->msgType == RTC_MESSAGE_ROOM_EVENT_LOGIN_ERROR ?
                          "INTERCOM_LOGIN_ERROR" : "INTERCOM_LOGIN_TIMEOUT");
            break;
        case RTC_MESSAGE_ROOM_EVENT_CONNECTION_LOST: {
            bool was_connected = false;
            uint32_t session = 0;
            baidu_engine_lock(ctx);
            was_connected = ctx->connected;
            ctx->connected = false;
            if (ctx->rtc_client != NULL) {
                session = ctx->intercom_session;
            }
            baidu_engine_unlock(ctx);
            if (was_connected) {
                intercom_emit(ctx, ESP_LLM_EVENT_DISCONNECTED, "INTERCOM_CONNECTION_LOST");
            }
            if (session != 0) {
                brtc_sdk_do_async(intercom_auto_reconnect,
                                  (void *)(uintptr_t)session, 50);
            }
            break;
        }
        case RTC_MESSAGE_ROOM_EVENT_SERVER_ERROR:
            intercom_emit(ctx, ESP_LLM_EVENT_ERROR, "INTERCOM_SERVER_ERROR");
            break;
        case RTC_MESSAGE_STATE_STREAM_UP:
            intercom_emit(ctx, ESP_LLM_EVENT_MEDIA_READY, "INTERCOM_STREAM_UP");
            break;
        case RTC_MESSAGE_STATE_STREAM_DOWN:
            intercom_emit(ctx, ESP_LLM_EVENT_NONE, "INTERCOM_STREAM_DOWN");
            break;
        default:
            ESP_LOGD(TAG, "Intercom message %d ignored", (int)msg->msgType);
            break;
    }
    baidu_callback_exit(ctx);
}

static void on_intercom_audio(int64_t feedid, const char *audio, int len, int samplerate, int channels)
{
    (void)feedid;
    (void)channels;
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    if (audio != NULL && len > 0) {
        baidu_tts_lock(ctx);
        if (samplerate > 0) {
            ctx->downlink_rate = (uint32_t)samplerate;
        }
        esp_err_t ret = baidu_feed_tts_locked(ctx, (const uint8_t *)audio, (size_t)len, false);
        baidu_tts_unlock(ctx);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Intercom audio output failed: %s", esp_err_to_name(ret));
        }
    }
    baidu_callback_exit(ctx);
}

static void on_intercom_video(int64_t feedid, const char *img, int len, RtcImageType imgtype, int width, int height)
{
    (void)feedid;
    esp_llm_baidu_ctx_t *ctx = baidu_callback_enter();
    if (ctx == NULL) {
        return;
    }
    if (img != NULL && len > 0) {
        baidu_on_video_data(ctx, (const uint8_t *)img, (size_t)len, (int)imgtype, width, height);
    }
    baidu_callback_exit(ctx);
}

static esp_err_t intercom_mode_start(esp_llm_baidu_ctx_t *ctx)
{
    fill_intercom_defaults(ctx);
    baidu_apply_downlink_audio_profile(ctx);
    if (!ctx->sdk_inited) {
        brtc_sdk_enable_inner_av_devices(0);
        brtc_sdk_enable_log(ctx->cfg.intercom.enable_log ? 1 : 0);
        brtc_sdk_enable_nack(ctx->cfg.intercom.disable_nack ? 0 : 1);
        int init_ret = brtc_sdk_init();
        if (init_ret != 0 && init_ret != 1) {
            ESP_LOGE(TAG, "Intercom start failed: SDK init returned %d", init_ret);
            return ESP_FAIL;
        }
        ctx->sdk_inited = true;
    }

    void *client = brtc_create_client();
    if (client == NULL) {
        ESP_LOGE(TAG, "Intercom start failed: create client returned NULL");
        return ESP_FAIL;
    }
    baidu_engine_lock(ctx);
    ctx->intercom_session = next_intercom_session();
    ctx->rtc_client = client;
    baidu_engine_unlock(ctx);

    brtc_register_message_listener(client, on_rtc_message);
    brtc_register_audio_frame_observer(client, on_intercom_audio);
    brtc_register_video_frame_observer(client, on_intercom_video);
    brtc_set_cer(client, ctx->cfg.intercom.cer);
    brtc_set_server_url(client, ctx->cfg.intercom.server_url);
    brtc_set_appid(client, ctx->cfg.intercom.app_id);
    brtc_set_auto_publish(client, 1);
    brtc_set_auto_subscribe(client, 1);
    brtc_set_audiocodec(client, BAIDU_INTERCOM_AUDIO_CODEC);

    bool v_up = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_UP) != NULL;
    bool v_dn = esp_llm_stream_info(&ctx->cfg.service, ESP_LLM_MEDIA_STREAM_VIDEO_DN) != NULL;
    if (v_up || v_dn) {
        brtc_set_videocodec(client, baidu_sdk_video_codec(&ctx->cfg));
    }
    brtc_set_usingvideo(client, v_up ? 1 : 0);
    brtc_set_receivingvideo(client, v_dn ? 1 : 0);

    xEventGroupClearBits(ctx->evt_group, BAIDU_JOIN_EVENT_BIT | BAIDU_JOIN_FAIL_BIT);
    if (brtc_login_room(client,
                        ctx->cfg.intercom.room_name,
                        ctx->intercom_user_id,
                        ctx->cfg.intercom.display_name,
                        ctx->cfg.intercom.token) != 1) {
        ESP_LOGE(TAG, "Intercom login failed");
        intercom_mode_stop(ctx);
        return ESP_FAIL;
    }
    EventBits_t bits = xEventGroupWaitBits(ctx->evt_group,
                                           BAIDU_JOIN_EVENT_BIT | BAIDU_JOIN_FAIL_BIT,
                                           pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(ctx->cfg.connect_timeout_ms));
    if ((bits & BAIDU_JOIN_EVENT_BIT) == 0) {
        bool timed_out = (bits & BAIDU_JOIN_FAIL_BIT) == 0;
        ESP_LOGE(TAG, "Intercom login %s", timed_out ? "timed out" : "rejected");
        intercom_mode_stop(ctx);
        return timed_out ? ESP_ERR_TIMEOUT : ESP_FAIL;
    }

    ESP_LOGI(TAG, "Intercom client started room=%s user=%s", ctx->cfg.intercom.room_name,
             ctx->intercom_user_id);
    return ESP_OK;
}

static esp_err_t intercom_mode_stop(esp_llm_baidu_ctx_t *ctx)
{
    baidu_callbacks_quiesce(ctx);

    baidu_engine_lock(ctx);
    void *client = ctx->rtc_client;
    ctx->rtc_client = NULL;
    ctx->connected = false;
    baidu_engine_unlock(ctx);
    if (client != NULL) {
        (void)brtc_logout_room(client);
        brtc_destroy_client(client);
    }
    return ESP_OK;
}

void baidu_intercom_release_sdk(esp_llm_baidu_ctx_t *ctx)
{
    if (ctx->sdk_inited) {
        (void)brtc_sdk_deinit();
        ctx->sdk_inited = false;
    }
}

static esp_err_t intercom_mode_send_frame(esp_llm_baidu_ctx_t *ctx, const esp_media_frame_t *frame)
{
    if (frame->type != ESP_MEDIA_TRACK_TYPE_AUDIO && frame->type != ESP_MEDIA_TRACK_TYPE_VIDEO) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_llm_media_stream_t stream = frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO ?
                                    ESP_LLM_MEDIA_STREAM_AUDIO_UP : ESP_LLM_MEDIA_STREAM_VIDEO_UP;
    if (esp_llm_stream_info(&ctx->cfg.service, stream) == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!baidu_engine_trylock(ctx)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->rtc_client != NULL) {
        if (frame->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
            brtc_send_audio(ctx->rtc_client, frame->data, (int)frame->size);
        } else {
            brtc_send_image(ctx->rtc_client, frame->data, (int)frame->size);
        }
        ret = ESP_OK;
    }
    baidu_engine_unlock(ctx);
    return ret;
}

static esp_err_t intercom_mode_send_custom_data(esp_llm_baidu_ctx_t *ctx, const char *data)
{
    baidu_engine_lock(ctx);
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (ctx->connected && ctx->rtc_client != NULL) {
        /* Broadcast to the room; BRTC treats user id "0" as everyone. */
        brtc_send_message_to_user(ctx->rtc_client, data, BAIDU_INTERCOM_BROADCAST_ID);
        ret = ESP_OK;
    }
    baidu_engine_unlock(ctx);
    return ret;
}

const esp_llm_baidu_mode_ops_t baidu_intercom_mode_ops = {
    .start            = intercom_mode_start,
    .stop             = intercom_mode_stop,
    .send_frame       = intercom_mode_send_frame,
    .send_custom_data = intercom_mode_send_custom_data,
};
