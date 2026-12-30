/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "adf_lang_stream.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/* Streams of the SIP node */
#define ADF_LANG_SIP_STREAM_UPLINK    0  /*!< Sink: link the capture stream here */
#define ADF_LANG_SIP_STREAM_DOWNLINK  1  /*!< Source: link it into a player stream */

/**
 * @brief  Default SIP configuration: register with the server
 */
#define ADF_LANG_SIP_CFG_DEFAULT()  {  \
    .p2p = false,                      \
}

typedef adf_lang_stream_handle_t adf_lang_sip_handle_t;

/**
 * @brief  SIP events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_SIP)
 */
typedef enum {
    ADF_LANG_SIP_EVT_REGISTERED   = 1,   /*!< Registered with the server */
    ADF_LANG_SIP_EVT_UNREGISTERED = 2,   /*!< Registration lost or removed */
    ADF_LANG_SIP_EVT_INCOMING     = 3,   /*!< Incoming call, repeats while ringing; `text` is the peer */
    ADF_LANG_SIP_EVT_CALLING      = 4,   /*!< Outgoing call ringing; `text` is the peer */
    ADF_LANG_SIP_EVT_ANSWERED     = 5,   /*!< Call established; `text` is the peer, `value` 1 when SRTP is on */
    ADF_LANG_SIP_EVT_HANGUP       = 6,   /*!< Call ended; `text` is the reason */
    ADF_LANG_SIP_EVT_ERROR        = 7,   /*!< Session error; `text` is the reason, `value` the reject cause */
    ADF_LANG_SIP_EVT_MESSAGE      = 8,   /*!< SIP MESSAGE received; `text` is the body, truncated */
    ADF_LANG_SIP_EVT_MESSAGE_SENT = 9,   /*!< SIP MESSAGE delivered */
    ADF_LANG_SIP_EVT_AUDIO_BEGIN  = 10,  /*!< Audio RTP session started */
    ADF_LANG_SIP_EVT_AUDIO_END    = 11,  /*!< Audio RTP session stopped */
    ADF_LANG_SIP_EVT_VIDEO_BEGIN  = 12,  /*!< Video RTP session started */
    ADF_LANG_SIP_EVT_VIDEO_END    = 13,  /*!< Video RTP session stopped */
    ADF_LANG_SIP_EVT_KEEPALIVE    = 14,  /*!< Keep-alive completed */
    ADF_LANG_SIP_EVT_DTMF         = 15,  /*!< DTMF received; `text` holds the digits */
} adf_lang_sip_evt_t;

/**
 * @brief  SIP create configuration
 */
typedef struct {
    bool  p2p;  /*!< Call the peer directly instead of registering with the server in the URI */
} adf_lang_sip_cfg_t;

/**
 * @brief  Create a SIP user agent; the network must already be up before start
 *
 * @note  Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Output is NULL
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - Others                 Error from the SIP service
 */
esp_err_t adf_lang_sip_create(const adf_lang_sip_cfg_t *cfg, adf_lang_sip_handle_t *out);

/**
 * @brief  Set the account URI, e.g. "udp://1001:secret@192.168.1.10:5060"; only while stopped
 *
 * @param[in]  handle  SIP handle
 * @param[in]  uri     SIP URI
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle or uri is NULL, or uri is empty
 *       - ESP_ERR_INVALID_STATE  The agent is running
 */
esp_err_t adf_lang_sip_set_uri(adf_lang_sip_handle_t handle, const char *uri);

/**
 * @brief  Start the agent; ADF_LANG_SIP_EVT_REGISTERED follows when registration succeeds
 *
 * @param[in]  handle  SIP handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Already running or no URI set
 *       - Others                 Error from the SIP service
 */
esp_err_t adf_lang_sip_start(adf_lang_sip_handle_t handle);

/**
 * @brief  Start SIP with managed G.711 A-law audio and optional H.264 video
 *
 *         Opens the microphone. Stop or destroy the endpoint to release both devices.
 *         Use adf_lang_sip_start() for manually linked media.
 *
 * @param[in]  handle  Idle SIP endpoint without external links
 * @param[in]  volume  Initial playback volume, 0 to 100
 * @param[in]  video   Enable camera and display
 *
 * @return
 *       - ESP_OK                 Audio and SIP started
 *       - ESP_ERR_INVALID_ARG    Invalid endpoint or volume
 *       - ESP_ERR_INVALID_STATE  Endpoint busy or network unavailable
 *       - ESP_ERR_NOT_SUPPORTED  Required media support disabled
 *       - Others                 Device or service failure
 */
esp_err_t adf_lang_sip_start_audio(adf_lang_sip_handle_t handle, uint8_t volume, bool video);

/**
 * @brief  Call a remote user, e.g. "1002"
 *
 * @param[in]  handle  SIP handle
 * @param[in]  user    SIP user to call
 *
 * @return
 *       - ESP_OK                 Call placed; ADF_LANG_SIP_EVT_CALLING follows
 *       - ESP_ERR_INVALID_ARG    handle or user is NULL
 *       - ESP_ERR_INVALID_STATE  The agent is not running, or a call is already active
 */
esp_err_t adf_lang_sip_call(adf_lang_sip_handle_t handle, const char *user);

/**
 * @brief  Answer the ringing call
 *
 * @param[in]  handle  SIP handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Nothing is ringing
 */
esp_err_t adf_lang_sip_answer(adf_lang_sip_handle_t handle);

/**
 * @brief  Hang up the active call, or cancel the call being placed
 *
 * @param[in]  handle  SIP handle
 *
 * @return
 *       - ESP_OK                 On success (no-op when no call is active)
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  The agent is not running
 */
esp_err_t adf_lang_sip_hangup(adf_lang_sip_handle_t handle);

/**
 * @brief  Send one DTMF digit during a call: 0-9, *, # or A-D
 *
 * @param[in]  handle  SIP handle
 * @param[in]  digit   DTMF digit
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL or digit is not a DTMF digit
 *       - ESP_ERR_INVALID_STATE  No active call
 */
esp_err_t adf_lang_sip_send_dtmf(adf_lang_sip_handle_t handle, char digit);

/**
 * @brief  Send a text SIP MESSAGE through the server
 *
 * @param[in]  handle  SIP handle
 * @param[in]  text    Text of the outgoing SIP message
 *
 * @return
 *       - ESP_OK                 Queued; ADF_LANG_SIP_EVT_MESSAGE_SENT follows
 *       - ESP_ERR_INVALID_ARG    handle or text is NULL
 *       - ESP_ERR_INVALID_STATE  The agent is not running
 */
esp_err_t adf_lang_sip_send_message(adf_lang_sip_handle_t handle, const char *text);

/* Source compatibility for applications using the protocol-specific lifecycle names. */
#define adf_lang_sip_destroy           adf_lang_stream_destroy
#define adf_lang_sip_defer_destroy     adf_lang_stream_defer_destroy
#define adf_lang_sip_stop              adf_lang_stream_stop
#define adf_lang_sip_node              adf_lang_stream_node
#define adf_lang_sip_get_instance_gen  adf_lang_stream_get_instance_gen
#define adf_lang_sip_native            adf_lang_stream_native

#ifdef __cplusplus
}
#endif  /* __cplusplus */
