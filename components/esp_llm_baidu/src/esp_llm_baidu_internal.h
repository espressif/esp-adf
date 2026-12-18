/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "esp_gmf_oal_thread.h"
#include "esp_llm_adapter_utils.h"
#include "esp_llm_baidu.h"

#include "baidu_chat_agents_engine.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define BAIDU_JOIN_EVENT_BIT         BIT0
#define BAIDU_ENGINE_DONE_BIT        BIT1
#define BAIDU_CALLBACK_DONE_BIT      BIT2
#define BAIDU_RECONNECT_CANCEL_BIT   BIT3
#define BAIDU_RECONNECT_DONE_BIT     BIT4
#define BAIDU_JOIN_FAIL_BIT          BIT5
#define BAIDU_ENGINE_START_EXTRA_MS  (5000U)
#define BAIDU_ENGINE_STACK_IN_EXT    (true)
#define BAIDU_ENGINE_CORE_ID         (0)
#define BAIDU_SNAPSHOT_LOCK_MS       50
#define BAIDU_INTERCOM_AUDIO_CODEC   "pcmu"
#define BAIDU_FUNCTION_CALL_ID_LEN   64
#define BAIDU_INTERCOM_BROADCAST_ID  "0"

/**
 * @brief  Scene attributes derived from esp_llm_baidu_scene_type_t
 */
typedef struct {
    const char *scene_name;             /*!< SDK workflow / scene name */
    bool        enable_visual;          /*!< True when camera uplink is required */
    bool        enable_image_generate;  /*!< True when generated-image downlink is required */
} esp_llm_baidu_resolved_scene_t;

typedef struct esp_llm_baidu_ctx esp_llm_baidu_ctx_t;

typedef struct {
    esp_err_t (*start)(esp_llm_baidu_ctx_t *ctx);
    esp_err_t (*stop)(esp_llm_baidu_ctx_t *ctx);
    esp_err_t (*send_text)(esp_llm_baidu_ctx_t *ctx, const char *text);
    esp_err_t (*send_frame)(esp_llm_baidu_ctx_t *ctx, const esp_media_frame_t *frame);
    esp_err_t (*send_custom_data)(esp_llm_baidu_ctx_t *ctx, const char *data);
    esp_err_t (*cancel_response)(esp_llm_baidu_ctx_t *ctx);
} esp_llm_baidu_mode_ops_t;

/** @brief  Static capability superset for Baidu agent mode */
#define ESP_LLM_BAIDU_AGENT_CAPABILITIES  ((esp_llm_capability_t)(ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_TEXT_INPUT | ESP_LLM_CAP_TEXT_OUTPUT | ESP_LLM_CAP_CANCEL_RESPONSE | ESP_LLM_CAP_VISION | ESP_LLM_CAP_FUNCTION_CALL | ESP_LLM_CAP_CUSTOM_DATA | ESP_LLM_CAP_VIDEO_INPUT | ESP_LLM_CAP_VIDEO_OUTPUT))

/** @brief  Static capability superset for Baidu intercom mode */
#define ESP_LLM_BAIDU_INTERCOM_CAPABILITIES  ((esp_llm_capability_t)(ESP_LLM_CAP_AUDIO_INPUT | ESP_LLM_CAP_AUDIO_OUTPUT | ESP_LLM_CAP_VIDEO_INPUT | ESP_LLM_CAP_VIDEO_OUTPUT | ESP_LLM_CAP_CUSTOM_DATA))

struct esp_llm_baidu_ctx {
    esp_llm_event_dispatch_cb_t     event_cb;
    void                           *event_ctx;
    esp_llm_downlink_frame_cb_t     downlink_frame;
    void                           *downlink_frame_ctx;
    esp_llm_baidu_cfg_t             cfg;
    char                           *config_strings;
    size_t                          config_strings_size;
    esp_llm_baidu_resolved_scene_t  resolved_scene;
    const esp_llm_baidu_mode_ops_t *mode_ops;
    char                           *query_text;
    char                            intercom_user_id[20];
    char                            fc_id[BAIDU_FUNCTION_CALL_ID_LEN];
    BaiduChatAgentEngine           *engine;
    void                           *rtc_client;
    EventGroupHandle_t              evt_group;
    /* True from the moment a start task is created until a control-plane caller has
       observed BAIDU_ENGINE_DONE_BIT. Written only by start/stop/reconnect, never by
       the start task, so it cannot race with task creation. */
    volatile bool                   engine_task_running;
    /* Protected by engine_mux. Set while start_agent_engine() still waits for the start
       task; whoever clears it first decides whether the joined engine is kept (task
       first) or abandoned and destroyed by the task itself (start timed out first). */
    bool                            engine_start_waiting;
    SemaphoreHandle_t               engine_mux;
    SemaphoreHandle_t               snap_mux;
    SemaphoreHandle_t               tts_mux;
    uint8_t                        *uplink_jpeg;
    size_t                          uplink_jpeg_size;
    volatile bool                   connected;
    volatile bool                   started;
    volatile bool                   engine_start_ok;
    volatile bool                   pending_snapshot;
    volatile bool                   sdk_inited;
    uint32_t                        intercom_session;
    volatile bool                   media_ready;
    bool                            tts_stream_start;
    bool                            tts_session_open;
    volatile bool                   reconnect_pending;
    volatile bool                   reconnect_in_progress;
    volatile bool                   reconnect_cancel;
    uint32_t                        reconnect_attempts;
    uint32_t                        callback_refs;
    bool                            callbacks_enabled;
    esp_media_codec_fourcc_t        downlink_codec;
    uint32_t                        downlink_rate;
    uint8_t                         downlink_channel;
    uint8_t                         downlink_bits;
    uint16_t                        downlink_fps;
    uint64_t                        pcm_bytes;
    uint64_t                        opus_pts_us;
    uint64_t                        video_frames;
    uint32_t                        uplink_send_log_count;
};

static inline const char *baidu_str_or(const char *value, const char *fallback)
{
    /* Pointer select only; no static buffer, so concurrent callers are safe. */
    return (value != NULL && value[0] != '\0') ? value : fallback;
}

esp_llm_baidu_ctx_t *baidu_callback_enter(void);
void baidu_callback_exit(esp_llm_baidu_ctx_t *ctx);
void baidu_callbacks_quiesce(esp_llm_baidu_ctx_t *ctx);
void baidu_callbacks_resume(esp_llm_baidu_ctx_t *ctx);

void baidu_resolve_scene(esp_llm_baidu_scene_type_t scene_type,
                         esp_llm_baidu_resolved_scene_t *out);

esp_err_t baidu_emit(esp_llm_baidu_ctx_t *ctx,
                     esp_llm_event_common_id_t common_id,
                     const char *backend_event_name,
                     esp_llm_event_payload_type_t payload_type,
                     esp_llm_role_t role,
                     const void *payload,
                     size_t payload_len);

esp_err_t baidu_emit_chunk(esp_llm_baidu_ctx_t *ctx,
                           esp_llm_event_common_id_t common_id,
                           const char *backend_event_name,
                           esp_llm_event_payload_type_t payload_type,
                           esp_llm_role_t role,
                           const void *payload,
                           size_t payload_len,
                           bool last_payload);

void baidu_tts_lock(esp_llm_baidu_ctx_t *ctx);
void baidu_tts_unlock(esp_llm_baidu_ctx_t *ctx);
void baidu_tts_reset(esp_llm_baidu_ctx_t *ctx);
esp_err_t baidu_feed_tts_locked(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len, bool eos);

void baidu_snapshot_reset_locked(esp_llm_baidu_ctx_t *ctx);
void baidu_snapshot_release(esp_llm_baidu_ctx_t *ctx);

void baidu_engine_lock(esp_llm_baidu_ctx_t *ctx);
bool baidu_engine_trylock(esp_llm_baidu_ctx_t *ctx);
void baidu_engine_unlock(esp_llm_baidu_ctx_t *ctx);

void baidu_apply_downlink_audio_profile(esp_llm_baidu_ctx_t *ctx);

esp_err_t baidu_validate_streams(const esp_llm_baidu_cfg_t *cfg,
                                 const esp_llm_baidu_resolved_scene_t *scene);
const char *baidu_agent_sdk_uplink_codec(const esp_llm_baidu_cfg_t *cfg);
const char *baidu_agent_sdk_rtc_ac(const esp_llm_baidu_cfg_t *cfg);
const char *baidu_sdk_video_codec(const esp_llm_baidu_cfg_t *cfg);

esp_err_t baidu_agent_check_params(esp_llm_baidu_ctx_t *ctx);
void baidu_intercom_release_sdk(esp_llm_baidu_ctx_t *ctx);

void baidu_on_video_data(esp_llm_baidu_ctx_t *ctx, const uint8_t *data, size_t len,
                         int img_type, int width, int height);

extern const esp_llm_baidu_mode_ops_t baidu_agent_mode_ops;
extern const esp_llm_baidu_mode_ops_t baidu_intercom_mode_ops;

#ifdef __cplusplus
}
#endif  /* __cplusplus */
