/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_event.h"

#include "esp_llm_xiaozhi.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Runtime state for the single Xiaozhi adapter
 *
 *         Transport events do not carry a chat handle, so only one instance
 *         is active. chat_mutex guards chat. downlink_mutex guards the
 *         downlink flags and timestamps.
 */
typedef struct {
    esp_llm_event_dispatch_cb_t   event_cb;                /*!< Application event callback */
    void                         *event_ctx;               /*!< Context borrowed by event_cb */
    esp_llm_downlink_frame_cb_t   downlink_frame;          /*!< Downlink media frame callback */
    void                         *downlink_frame_ctx;      /*!< Context borrowed by downlink_frame */
    esp_llm_xiaozhi_cfg_t         cfg;                     /*!< Copied adapter configuration */
    esp_xiaozhi_chat_handle_t     chat;                    /*!< Chat handle guarded by chat_mutex */
    esp_event_handler_instance_t  transport_event_inst;    /*!< Registered transport event instance */
    SemaphoreHandle_t             chat_mutex;              /*!< Protects chat across stop and control */
    SemaphoreHandle_t             downlink_mutex;          /*!< Protects downlink stream state */
    SemaphoreHandle_t             event_mutex;             /*!< Serializes readiness and transport state events */
    atomic_bool                   audio_channel_open;      /*!< Audio channel is open */
    atomic_uint                   channel_gen;             /*!< Bumped on channel close/disconnect/teardown */
    atomic_bool                   media_ready;             /*!< Listen request succeeded */
    atomic_bool                   closing_channel;         /*!< Local close suppresses disconnect */
    atomic_bool                   stopping;                /*!< Stop is in progress */
    atomic_int                    inflight_sends;          /*!< Active unlocked send_audio_data() calls */
    bool                          using_mqtt;              /*!< MQTT transport, otherwise WebSocket */
    bool                          tts_stream_start;        /*!< Next downlink frame starts a TTS stream */
    bool                          downlink_stream_active;  /*!< A non-EOS downlink frame was accepted */
    atomic_bool                   downlink_eos_pending;    /*!< EOS write exhausted retries and remains pending */
    atomic_bool                   downlink_error_logged;   /*!< One write failure was already logged */
    bool                          teardown_failed;         /*!< Chat deinit failed; retain this context */
    int64_t                       downlink_start_time_us;  /*!< Monotonic start of the current TTS stream */
    int64_t                       downlink_last_pts;       /*!< Last downlink PTS in milliseconds */
} esp_llm_xiaozhi_ctx_t;

/**
 * @brief  Create the downlink mutex
 *
 * @param[in]  ctx  Adapter context
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If ctx is NULL
 *       - ESP_ERR_NO_MEM       If the mutex allocation fails
 */
esp_err_t xz_adapter_audio_init(esp_llm_xiaozhi_ctx_t *ctx);

/**
 * @brief  Delete the downlink mutex
 *
 * @param[in]  ctx  Adapter context; NULL is ignored
 */
void xz_adapter_audio_deinit(esp_llm_xiaozhi_ctx_t *ctx);

/**
 * @brief  Reset downlink stream state at the start of a new TTS response
 *
 * @param[in]  ctx  Adapter context; NULL is ignored
 */
void xz_adapter_audio_reset(esp_llm_xiaozhi_ctx_t *ctx);

/**
 * @brief  Clear downlink stream state silently without invoking downlink_frame
 *
 * @param[in]  ctx  Adapter context; NULL is ignored
 */
void xz_adapter_audio_clear(esp_llm_xiaozhi_ctx_t *ctx);

/**
 * @brief  Forward one downlink Opus frame or an end-of-stream marker
 *
 * @param[in]  ctx   Adapter context
 * @param[in]  data  Opus payload; NULL only when eos is true
 * @param[in]  len   Payload length; zero only when eos is true
 * @param[in]  eos   True to close the current downlink stream
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If a non-EOS frame has no payload
 *       - ESP_ERR_INVALID_STATE  If ctx or the downlink callback is missing, or stop is in progress
 *       - Others                 Error returned by the downlink callback
 */
esp_err_t xz_adapter_feed_downlink(esp_llm_xiaozhi_ctx_t *ctx, const void *data, size_t len, bool eos);

/**
 * @brief  Retry a pending downlink EOS marker once if an earlier EOS timed out
 *
 * @param[in]  ctx  Adapter context
 *
 * @return
 *       - ESP_OK                 No EOS was pending, or the deferred EOS succeeded
 *       - ESP_ERR_INVALID_STATE  If ctx or the downlink callback is missing
 *       - Others                 Error returned by the downlink callback
 */
esp_err_t xz_adapter_flush_downlink_eos(esp_llm_xiaozhi_ctx_t *ctx);

/**
 * @brief  Accept one chat audio packet and feed it downlink
 *
 * @param[in]  packet  Packet from the Xiaozhi chat callback
 * @param[in]  ctx     Adapter context
 */
void xz_adapter_on_packet(const esp_xiaozhi_chat_audio_t *packet, void *ctx);

/**
 * @brief  Deliver one adapter event through the application callback
 *
 * @param[in]  ctx                 Adapter context
 * @param[in]  common_id           Mapped LLM event identifier
 * @param[in]  backend_event_name  Xiaozhi event name
 * @param[in]  payload_type        Payload kind
 * @param[in]  role                Speaker role
 * @param[in]  final               True when this payload completes the event
 * @param[in]  payload             Borrowed payload; NULL when empty
 * @param[in]  payload_len         Payload length
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If ctx or the event callback is NULL
 *       - Others                 Error returned by the application callback
 */
esp_err_t xz_adapter_emit_event(esp_llm_xiaozhi_ctx_t *ctx, esp_llm_event_common_id_t common_id,
                                const char *backend_event_name, esp_llm_event_payload_type_t payload_type,
                                esp_llm_role_t role, bool final, const void *payload, size_t payload_len);

/**
 * @brief  Map one Xiaozhi chat event onto an adapter event
 *
 * @param[in]  event       Chat event identifier
 * @param[in]  event_data  Event-specific payload; NULL when the event has none
 * @param[in]  ctx         Adapter context
 */
void xz_adapter_on_chat_event(esp_xiaozhi_chat_event_t event, void *event_data, void *ctx);

/**
 * @brief  Map one Xiaozhi transport event onto adapter state
 *
 * @param[in]  arg   Adapter context
 * @param[in]  base  Event base; unused
 * @param[in]  id    Transport event identifier
 * @param[in]  data  Event payload; unused
 */
void xz_adapter_on_transport_event(void *arg, esp_event_base_t base, int32_t id, void *data);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
