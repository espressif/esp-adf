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
 * @brief  Private Xiaozhi adapter context
 *
 *         Lock hierarchy: chat_mutex -> event_mutex (never inverted); downlink_mutex
 *         is independent of chat_mutex and event_mutex.
 */
typedef struct {
    esp_llm_event_dispatch_cb_t        event_cb;                /*!< Service event dispatcher */
    void                              *event_ctx;               /*!< Context for event_cb */
    esp_llm_downlink_frame_cb_t        downlink_frame;          /*!< Service downlink frame sink */
    void                              *downlink_frame_ctx;      /*!< Context for downlink_frame */
    esp_mcp_t                         *mcp_engine;              /*!< Borrowed MCP engine */
    esp_xiaozhi_chat_listening_mode_t  listening_mode;          /*!< Requested listening mode */
    esp_llm_xiaozhi_transport_t        transport;               /*!< MQTT or WebSocket transport */
    bool                               enable_server_aec;       /*!< Forward server AEC feature flag */
    bool                               disable_udp_probe;       /*!< Disable MQTT UDP path probe */
    esp_xiaozhi_chat_handle_t          chat;                    /*!< Guarded by chat_mutex */
    esp_event_handler_instance_t       transport_event_inst;    /*!< Registered on ESP_XIAOZHI_CHAT_EVENTS */
    SemaphoreHandle_t                  chat_mutex;              /*!< Guards chat, inflight_sends, and lifecycle */
    SemaphoreHandle_t                  downlink_mutex;          /*!< Guards all downlink_* stream state */
    SemaphoreHandle_t                  event_mutex;             /*!< Recursive mutex serializing channel state & events */
    uint32_t                           inflight_sends;          /*!< Active uplink sends; guarded by chat_mutex */
    atomic_uint                        channel_gen;             /*!< Monotonic generation; bumped under chat_mutex/event_mutex on close */
    atomic_bool                        audio_channel_open;      /*!< Updated under chat_mutex / event_mutex */
    atomic_bool                        media_ready;             /*!< Updated under event_mutex */
    atomic_bool                        closing_channel;         /*!< Suppresses duplicate DISCONNECTED during close */
    atomic_bool                        stopping;                /*!< Set during stop/destroy to silence callbacks and retries */
    bool                               using_mqtt;              /*!< True when MQTT transport is active */
    bool                               tts_stream_start;        /*!< Next packet starts a new TTS stream; guarded by downlink_mutex */
    bool                               downlink_stream_active;  /*!< Active downlink stream awaiting EOS; guarded by downlink_mutex */
    atomic_bool                        downlink_eos_pending;    /*!< Deferred EOS flush pending on downlink_mutex */
    atomic_bool                        downlink_error_logged;   /*!< Throttle repeated downlink write error logs */
    int64_t                            downlink_start_time_us;  /*!< Base timestamp for downlink PTS; guarded by downlink_mutex */
    int64_t                            downlink_last_pts;       /*!< Monotonic PTS cursor; guarded by downlink_mutex */
} esp_llm_xiaozhi_ctx_t;

/** @brief  Initialize downlink audio state and downlink_mutex */
esp_err_t xz_adapter_audio_init(esp_llm_xiaozhi_ctx_t *ctx);

/** @brief  Destroy downlink_mutex */
void xz_adapter_audio_deinit(esp_llm_xiaozhi_ctx_t *ctx);

/** @brief  Flush any pending EOS and reset downlink PTS cursor for a new TTS turn */
void xz_adapter_audio_reset(esp_llm_xiaozhi_ctx_t *ctx);

/** @brief  Clear active downlink stream flags without emitting EOS */
void xz_adapter_audio_clear(esp_llm_xiaozhi_ctx_t *ctx);

/** @brief  Feed an audio payload or EOS marker into the service downlink sink */
esp_err_t xz_adapter_feed_downlink(esp_llm_xiaozhi_ctx_t *ctx, const void *data, size_t len, bool eos);

/** @brief  Retry any deferred downlink EOS frame outside audio callbacks */
esp_err_t xz_adapter_flush_downlink_eos(esp_llm_xiaozhi_ctx_t *ctx);

/** @brief  Xiaozhi SDK audio packet callback */
void xz_adapter_on_packet(const esp_xiaozhi_chat_audio_t *packet, void *ctx);

/** @brief  Emit an adapter event through the service dispatcher */
esp_err_t xz_adapter_emit_event(esp_llm_xiaozhi_ctx_t *ctx, esp_llm_event_common_id_t common_id,
                                const char *backend_event_name, esp_llm_event_payload_type_t payload_type,
                                esp_llm_role_t role, bool final, const void *payload, size_t payload_len);

/** @brief  Xiaozhi SDK chat event callback */
void xz_adapter_on_chat_event(esp_xiaozhi_chat_event_t event, void *event_data, void *ctx);

/** @brief  ESP-IDF event-loop handler for ESP_XIAOZHI_CHAT_EVENTS */
void xz_adapter_on_transport_event(void *arg, esp_event_base_t base, int32_t id, void *data);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
