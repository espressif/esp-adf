/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "esp_llm_coze_defaults.h"
#include "esp_llm_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Built-in Coze adapter identifier
 */
#define ESP_LLM_ADAPTER_COZE  "coze"

/**
 * @brief  Coze conversation mode
 */
typedef enum {
    ESP_LLM_COZE_MODE_SPEECH_INTERRUPT = 0,  /*!< Voice-interruptible conversation */
    ESP_LLM_COZE_MODE_NORMAL           = 1,  /*!< Button-triggered conversation */
} esp_llm_coze_mode_t;

/**
 * @brief  Coze VAD silence mode
 */
typedef enum {
    ESP_LLM_COZE_VAD_SILENCE_FAST   = 0,  /*!< Fast server-side silence detection */
    ESP_LLM_COZE_VAD_SILENCE_NORMAL = 1,  /*!< Normal server-side silence detection */
} esp_llm_coze_vad_mode_t;

#if defined(CONFIG_ESP_LLM_COZE_VAD_SILENCE_NORMAL) && CONFIG_ESP_LLM_COZE_VAD_SILENCE_NORMAL
#define ESP_LLM_COZE_DEFAULT_VAD_MODE  ESP_LLM_COZE_VAD_SILENCE_NORMAL
#else
#define ESP_LLM_COZE_DEFAULT_VAD_MODE  ESP_LLM_COZE_VAD_SILENCE_FAST
#endif

/**
 * @brief  Accepted range of esp_llm_coze_cfg_t::downlink_speech_rate
 */
#define ESP_LLM_COZE_SPEECH_RATE_MIN  (-50)
#define ESP_LLM_COZE_SPEECH_RATE_MAX  (100)

/**
 * @brief  Coze adapter configuration
 *
 *         Zero initialization is valid for optional fields: NULL or empty
 *         optional strings select defaults (user_id is passed through as NULL
 *         to esp_coze), zero downlink_frame_size_ms / downlink_limit_period /
 *         downlink_max_frame_num select defaults, and a zero
 *         downlink_speech_rate is normal speed. The WebSocket connect timeout
 *         is governed by Kconfig CONFIG_ESP_COZE_WS_CONNECT_TIMEOUT_MS
 *         (esp_coze_chat_init() overrides websocket_connect_timeout). The bot
 *         ID and access token are required by esp_llm_coze_create() and must
 *         be non-empty. String fields are read during creation and copied by
 *         the adapter. Fill the minimal service settings on `service`.
 */
typedef struct {
    esp_llm_service_cfg_t    service;                    /*!< Streams, name, output callbacks, and audio_ai_cfg */
    const char              *ws_base_url;                /*!< Coze streaming WebSocket URL; NULL/empty uses default */
    const char              *conv_create_base_url;       /*!< Coze conversation-create URL; NULL/empty uses default */
    const char              *bot_id;                     /*!< Coze bot identifier */
    const char              *access_token;               /*!< Coze access token */
    const char              *user_id;                    /*!< User identifier; NULL/empty passed through to esp_coze */
    const char              *voice_id;                   /*!< Voice identifier; NULL/empty uses adapter default */
    esp_llm_coze_mode_t      mode;                       /*!< Conversation mode */
    esp_llm_coze_vad_mode_t  vad_mode;                   /*!< Server-side VAD silence mode */
    int                      downlink_frame_size_ms;     /*!< Downlink frame size in ms, or 0 for default
                                                              (ESP_LLM_COZE_DEFAULT_DOWNLINK_FRAME_SIZE_MS) */
    int                      downlink_limit_period;      /*!< Rate-limit period in seconds, or 0 for SDK default */
    int                      downlink_max_frame_num;     /*!< Max downlink frames per period, or 0 for SDK default */
    int                      downlink_speech_rate;       /*!< TTS speech speed in -50..100: 0 is normal, 100 is 2x,
                                                              -50 is 0.5x. ESP_LLM_COZE_CFG_DEFAULT() uses 20 */
    int                      websocket_connect_timeout;  /*!< Reserved; overridden by Kconfig
                                                              CONFIG_ESP_COZE_WS_CONNECT_TIMEOUT_MS in
                                                              esp_coze_chat_init() */
    bool                     enable_subtitle;            /*!< True to subscribe to subtitle delta events */
} esp_llm_coze_cfg_t;

#define ESP_LLM_COZE_AUDIO_STREAM_CFG(en, bitrate)                                              \
    ESP_LLM_STREAM_CFG_AUDIO((en), ESP_LLM_COZE_DEFAULT_AUDIO_CODEC,                            \
                             ESP_LLM_COZE_DEFAULT_SAMPLE_RATE, ESP_LLM_COZE_DEFAULT_AUDIO_BITS, \
                             1, (bitrate))

/**
 * @brief  Default Coze adapter configuration
 */
/* clang-format off */
#define ESP_LLM_COZE_CFG_DEFAULT()                                                              \
    ((esp_llm_coze_cfg_t) {                                                                     \
        .ws_base_url = NULL,                                                                    \
        .conv_create_base_url = NULL,                                                           \
        .bot_id = NULL,                                                                         \
        .access_token = NULL,                                                                   \
        .user_id = NULL,                                                                        \
        .voice_id = NULL,                                                                       \
        .mode = ESP_LLM_COZE_MODE_SPEECH_INTERRUPT,                                             \
        .vad_mode = ESP_LLM_COZE_DEFAULT_VAD_MODE,                                              \
        .downlink_frame_size_ms = ESP_LLM_COZE_DEFAULT_DOWNLINK_FRAME_SIZE_MS,                  \
        .downlink_limit_period = 1,                                                             \
        .downlink_max_frame_num = 0,                                                            \
        .downlink_speech_rate = 20,                                                             \
        .websocket_connect_timeout = 0,                                                         \
        .enable_subtitle = true,                                                                \
        .service = {                                                                            \
            .streams = {                                                                        \
                [ESP_LLM_MEDIA_STREAM_AUDIO_UP] = ESP_LLM_COZE_AUDIO_STREAM_CFG(true, 0),       \
                [ESP_LLM_MEDIA_STREAM_AUDIO_DN] =                                               \
                    ESP_LLM_COZE_AUDIO_STREAM_CFG(true, ESP_LLM_COZE_DEFAULT_DOWNLINK_BITRATE), \
            },                                                                                  \
        },                                                                                      \
    })
/* clang-format on */

/**
 * @brief  Create a Coze adapter-backed LLM service instance
 *
 * @note  Adapter events (connection, subtitles, server VAD, FINISHED) are produced
 *        on the Coze WebSocket task and, with callback subscribers, handled
 *        synchronously there. Such handlers must not block and must not stop or
 *        destroy the service; adapter stop/destroy called from that task returns
 *        ESP_ERR_INVALID_STATE. MEDIA_READY is published once both the initial
 *        CONNECTED callback and chat.update have completed, so CONNECTED always
 *        precedes MEDIA_READY. On WebSocket reconnect the adapter reports
 *        CONNECTED without re-emitting MEDIA_READY; whether chat.update is
 *        resent automatically on reconnect is handled by esp_coze (stop and
 *        start the service if session configuration must be explicitly restored).
 *
 * @param[in]   cfg          Coze adapter configuration (backend + `service`)
 * @param[out]  out_service  Created service handle on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    cfg or out_service is NULL, bot_id or access_token is NULL or empty,
 *                                or a downlink or timeout setting is negative or out of range
 *       - ESP_ERR_NOT_SUPPORTED  A video stream is enabled, or an audio stream format is not supported
 *       - ESP_ERR_NO_MEM         Memory allocation failed
 *       - Others                 Error returned by esp_llm_service_create()
 */
esp_err_t esp_llm_coze_create(const esp_llm_coze_cfg_t *cfg,
                              esp_llm_service_t **out_service);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
