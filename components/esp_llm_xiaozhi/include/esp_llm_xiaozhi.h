/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_llm_service.h"
#include "esp_mcp_engine.h"
#include "esp_xiaozhi_chat.h"

#include "esp_llm_xiaozhi_defaults.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Built-in Xiaozhi adapter identifier
 */
#define ESP_LLM_ADAPTER_XIAOZHI  "xiaozhi"

/**
 * @brief  Xiaozhi transport selection
 */
typedef enum {
    ESP_LLM_XIAOZHI_TRANSPORT_AUTO = 0,   /*!< Query server config during start() */
    ESP_LLM_XIAOZHI_TRANSPORT_MQTT,       /*!< Use saved MQTT config without querying server info */
    ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET,  /*!< Use saved WebSocket config without querying server info */
} esp_llm_xiaozhi_transport_t;

/**
 * @brief  Xiaozhi adapter configuration
 *
 *         The MCP engine is optional and owned by the application when provided.
 *         Keep it alive until the Xiaozhi service is stopped and destroyed; a
 *         service may be stopped and started again without recreating its MCP tools.
 */
typedef struct {
    esp_llm_service_cfg_t              service;            /*!< Streams, name, callbacks, and audio AI config */
    esp_mcp_t                         *mcp_engine;         /*!< Optional app-owned MCP engine (NULL disables MCP) */
    esp_xiaozhi_chat_listening_mode_t  listening_mode;     /*!< Chat listening mode; AUTO_STOP is the default */
    esp_llm_xiaozhi_transport_t        transport;          /*!< Transport mode (0 = AUTO queries server on start) */
    bool                               enable_server_aec;  /*!< Advertise server-side AEC in hello/bootstrap */
    bool                               disable_udp_probe;  /*!< When false (default), runs UDP PING/PONG probes in
                                                                MQTT+UDP mode to detect link loss and keep NAT alive;
                                                                set true for legacy servers */
} esp_llm_xiaozhi_cfg_t;

/**
 * @brief  Initialize a Xiaozhi Opus audio stream configuration
 */
#define ESP_LLM_XIAOZHI_AUDIO_STREAM_CFG(en)                             \
    ESP_LLM_STREAM_CFG_AUDIO((en), ESP_LLM_XIAOZHI_DEFAULT_AUDIO_CODEC,  \
                             ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE,        \
                             ESP_LLM_XIAOZHI_DEFAULT_AUDIO_BITS, 1, 0)

/**
 * @brief  Initialize a default Xiaozhi adapter configuration
 *
 *         Enables 16 kHz mono Opus uplink and downlink. Set mcp_engine before
 *         calling esp_llm_xiaozhi_create().
 */
/* clang-format off */
#define ESP_LLM_XIAOZHI_CFG_DEFAULT()  ((esp_llm_xiaozhi_cfg_t) {                      \
    .mcp_engine     = NULL,                                                            \
    .listening_mode = ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO_STOP,                       \
    .service        = {                                                                \
        .streams = {                                                                   \
            [ESP_LLM_MEDIA_STREAM_AUDIO_UP] = ESP_LLM_XIAOZHI_AUDIO_STREAM_CFG(true),  \
            [ESP_LLM_MEDIA_STREAM_AUDIO_DN] = ESP_LLM_XIAOZHI_AUDIO_STREAM_CFG(true),  \
        },                                                                             \
    },                                                                                 \
})
/* clang-format on */

/**
 * @brief  Create a Xiaozhi adapter-backed LLM service instance
 *
 *         Only one active Xiaozhi adapter is supported because transport
 *         events do not identify their originating chat instance.
 *
 * @note  Not thread-safe or ISR-safe. Serialize this call with service
 *         lifecycle operations. The application retains ownership of
 *         cfg->mcp_engine and must keep it alive until the service is destroyed.
 *         This call may allocate memory; destroy the returned service with
 *         esp_llm_service_destroy().
 *
 * @param[in]   cfg          Adapter and service configuration
 * @param[out]  out_service  Created LLM service on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If cfg or out_service is NULL
 *       - ESP_ERR_NO_MEM         If allocation fails
 *       - ESP_ERR_NOT_SUPPORTED  If the streams request an unsupported format
 *       - ESP_ERR_INVALID_STATE  If another Xiaozhi adapter is active
 *       - Others                 Error returned by esp_llm_service_create()
 */
esp_err_t esp_llm_xiaozhi_create(const esp_llm_xiaozhi_cfg_t *cfg, esp_llm_service_t **out_service);

/**
 * @brief  Open the voice session after wake-up (audio channel + wake word + listen)
 *
 * @note  Not thread-safe or ISR-safe. Serialize with service lifecycle and
 *         other Xiaozhi control calls.
 *
 * @param[in]  service    LLM service from esp_llm_xiaozhi_create()
 * @param[in]  wake_word  Non-empty NUL-terminated UTF-8 wake phrase reported to the server
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service or wake_word is invalid
 *       - ESP_ERR_NOT_SUPPORTED  If service uses another adapter
 *       - ESP_ERR_INVALID_STATE  If the service is not running or channel is unavailable
 *       - Others                 Error returned by the Xiaozhi chat API
 */
esp_err_t esp_llm_xiaozhi_begin_voice_session(esp_llm_service_t *service, const char *wake_word);

/**
 * @brief  Send listen/start on an already open channel
 *
 *         Xiaozhi uses this when a wake word arrives during speaking or
 *         listening. It does not open a new channel or send the wake phrase.
 *
 * @note  Not thread-safe or ISR-safe. Serialize with service lifecycle and
 *         other Xiaozhi control calls.
 *
 * @param[in]  service  LLM service from esp_llm_xiaozhi_create()
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_NOT_SUPPORTED  If service uses another adapter
 *       - ESP_ERR_INVALID_STATE  If the service is not running or channel is unavailable
 *       - Others                 Error returned by the Xiaozhi chat API
 */
esp_err_t esp_llm_xiaozhi_start_listening(esp_llm_service_t *service);

/**
 * @brief  Send listen/stop on an open voice channel
 *
 *         Clears local uplink media readiness without closing the audio
 *         channel. Call esp_llm_xiaozhi_start_listening() to resume audio
 *         uplink on the same channel.
 *
 * @note  Not thread-safe or ISR-safe. Serialize with service lifecycle and
 *         other Xiaozhi control calls.
 *
 * @param[in]  service  LLM service from esp_llm_xiaozhi_create()
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_NOT_SUPPORTED  If service uses another adapter
 *       - ESP_ERR_INVALID_STATE  If the service is not running or channel is unavailable
 *       - Others                 Error returned by the Xiaozhi chat API
 */
esp_err_t esp_llm_xiaozhi_stop_listening(esp_llm_service_t *service);

/**
 * @brief  Close the active voice audio channel and flush downlink EOS
 *
 * @note  Not thread-safe or ISR-safe. Serialize with service lifecycle and
 *         other Xiaozhi control calls.
 *
 * @param[in]  service  LLM service from esp_llm_xiaozhi_create()
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_NOT_SUPPORTED  If service uses another adapter
 *       - ESP_ERR_INVALID_STATE  If the service is not running or chat is unavailable
 *       - Others                 Error returned by the Xiaozhi chat API
 */
esp_err_t esp_llm_xiaozhi_close_audio_channel(esp_llm_service_t *service);

/**
 * @brief  Return the chat handle owned by a Xiaozhi service
 *
 *         The handle is valid only while the service is running. Stop deinitializes
 *         the chat instance; fetch the handle again after the service is started.
 *
 * @note  Not thread-safe or ISR-safe. Do not call concurrently with service
 *         start, stop, or destroy operations.
 *
 * @param[in]   service   LLM service from esp_llm_xiaozhi_create()
 * @param[out]  out_chat  Chat handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service or out_chat is NULL
 *       - ESP_ERR_NOT_SUPPORTED  If service is not a Xiaozhi adapter
 *       - ESP_ERR_INVALID_STATE  If the service is stopped or the chat is not created
 */
esp_err_t esp_llm_xiaozhi_get_chat(esp_llm_service_t *service, esp_xiaozhi_chat_handle_t *out_chat);

/**
 * @brief  Retry a pending downlink EOS after an earlier timeout
 *
 *         When EOS delivery exhausts its bounded retries on a full player
 *         track, the adapter keeps the stream active and marks EOS pending so
 *         control loops can poll for deferred delivery or observe the timeout
 *         without relying on heap-allocated error events.
 *
 * @note  Thread-safe with respect to adapter downlink callbacks, but not
 *         ISR-safe. Do not call concurrently with service destroy.
 *
 * @param[in]  service  LLM service from esp_llm_xiaozhi_create()
 *
 * @return
 *       - ESP_OK                 No EOS is pending, or the deferred EOS succeeded
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_NOT_SUPPORTED  If service uses another adapter
 *       - ESP_ERR_INVALID_STATE  If the service is not created or context is unavailable
 *       - Others                 Error returned by the downlink frame callback
 */
esp_err_t esp_llm_xiaozhi_flush_downlink_eos(esp_llm_service_t *service);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
