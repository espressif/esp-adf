/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

typedef struct adf_lang_agent *adf_lang_agent_handle_t;

/**
 * @brief  Duplex session state reported by the agent
 */
typedef enum {
    ADF_LANG_AGENT_IDLE,          /*!< Session has not started */
    ADF_LANG_AGENT_CONNECTING,    /*!< Establishing a connection */
    ADF_LANG_AGENT_READY,         /*!< Ready for interaction */
    ADF_LANG_AGENT_DISCONNECTED,  /*!< Connection closed */
    ADF_LANG_AGENT_ERROR,         /*!< Session failed */
    ADF_LANG_AGENT_CONNECTED,     /*!< Signalling connected, media not yet ready */
} adf_lang_agent_state_t;

/**
 * @brief  Session events. Text uses stream for the role and value for the final fragment.
 */
typedef enum {
    ADF_LANG_AGENT_EVT_WAKEUP       = 1,   /*!< Wakeup */
    ADF_LANG_AGENT_EVT_VAD          = 2,   /*!< Voice activity */
    ADF_LANG_AGENT_EVT_CONNECTED    = 3,   /*!< Connected */
    ADF_LANG_AGENT_EVT_DISCONNECTED = 4,   /*!< Disconnected */
    ADF_LANG_AGENT_EVT_MEDIA_READY  = 5,   /*!< Media Ready */
    ADF_LANG_AGENT_EVT_TEXT         = 6,   /*!< Text */
    ADF_LANG_AGENT_EVT_ERROR        = 7,   /*!< Error */
    ADF_LANG_AGENT_EVT_FINISHED     = 8,   /*!< Response finished */
    ADF_LANG_AGENT_EVT_VOLUME       = 9,   /*!< Xiaozhi MCP volume accepted, value is the requested percent */
    ADF_LANG_AGENT_EVT_SPEAKING     = 10,  /*!< Xiaozhi started a spoken response */
} adf_lang_agent_event_t;

/**
 * @brief  Capabilities reported by the selected backend
 */
typedef enum {
    ADF_LANG_AGENT_CAP_TEXT_INPUT      = 1U << 0,  /*!< Text Input */
    ADF_LANG_AGENT_CAP_AUDIO_INPUT     = 1U << 1,  /*!< Audio Input */
    ADF_LANG_AGENT_CAP_VIDEO_INPUT     = 1U << 2,  /*!< Video Input */
    ADF_LANG_AGENT_CAP_TEXT_OUTPUT     = 1U << 3,  /*!< Text Output */
    ADF_LANG_AGENT_CAP_AUDIO_OUTPUT    = 1U << 4,  /*!< Audio Output */
    ADF_LANG_AGENT_CAP_VIDEO_OUTPUT    = 1U << 5,  /*!< Video Output */
    ADF_LANG_AGENT_CAP_CANCEL_RESPONSE = 1U << 6,  /*!< Cancel Response */
    ADF_LANG_AGENT_CAP_FUNCTION_CALL   = 1U << 7,  /*!< Function Call */
    ADF_LANG_AGENT_CAP_VISION          = 1U << 8,  /*!< Vision */
    ADF_LANG_AGENT_CAP_CUSTOM_DATA     = 1U << 9,  /*!< Custom Data */
} adf_lang_agent_cap_t;

/**
 * @brief  Session provider
 */
typedef enum {
    ADF_LANG_AGENT_TONGYI,   /*!< Tongyi */
    ADF_LANG_AGENT_XIAOZHI,  /*!< Xiaozhi, automatic transport */
    ADF_LANG_AGENT_COZE,     /*!< Coze */
} adf_lang_agent_backend_t;

/**
 * @brief  Optional audio levels applied when opening the microphone and speaker
 */
typedef struct {
    uint8_t  volume;       /*!< Initial speaker volume (0..100) */
    int8_t   mic_gain_db;  /*!< ADC gain (0..60 dB), -1 keeps the board setting */
} adf_lang_agent_audio_cfg_t;

/**
 * @brief  Session options. Zero initialization selects normal Tongyi audio.
 */
typedef struct {
    adf_lang_agent_backend_t          backend;              /*!< Session provider */
    const char                       *key;                  /*!< Tongyi key or Coze access token */
    const char                       *workspace;            /*!< Tongyi workspace */
    const char                       *app;                  /*!< Tongyi application or Coze bot ID */
    bool                              vision;               /*!< Allow Tongyi snapshots */
    bool                              lite;                 /*!< Use the shared Lite Audio codec worker */
    bool                              vad;                  /*!< Report voice activity */
    bool                              wakeword;             /*!< Enable WakeNet and interrupt on wake */
    bool                              volume_tool;          /*!< Allow Xiaozhi MCP to set local speaker volume */
    bool                              subtitles;            /*!< Opt in to transcript events */
    uint32_t                          downlink_cache_size;  /*!< Audio cache in bytes, zero for the service default */
    const adf_lang_agent_audio_cfg_t *audio;                /*!< Borrowed during open, NULL selects provider defaults */
} adf_lang_agent_cfg_t;

/**
 * @brief  Audio format of a prepared agent stream
 */
typedef struct {
    uint32_t  codec;            /*!< Codec FourCC */
    uint32_t  sample_rate;      /*!< Sample rate in Hz */
    uint32_t  bitrate;          /*!< Bit rate in bit/s, zero if unknown */
    uint8_t   channels;         /*!< Channel count */
    uint8_t   bits_per_sample;  /*!< Bits per sample */
} adf_lang_agent_stream_info_t;

/**
 * @brief  Session controls
 */
typedef enum {
    ADF_LANG_AGENT_TEXT,        /*!< Send text */
    ADF_LANG_AGENT_CUSTOM,      /*!< Send backend data */
    ADF_LANG_AGENT_VOICE,       /*!< Open a Xiaozhi channel with a wake phrase */
    ADF_LANG_AGENT_LISTEN,      /*!< Resume or pause Xiaozhi listening */
    ADF_LANG_AGENT_HANGUP,      /*!< Close the Xiaozhi audio channel */
    ADF_LANG_AGENT_UPLINK,      /*!< Enable microphone upload */
    ADF_LANG_AGENT_WAKE,        /*!< Trigger wake or sleep */
    ADF_LANG_AGENT_KEEP_AWAKE,  /*!< Hold the wake state */
    ADF_LANG_AGENT_TONE,        /*!< Play a local Lite Audio prompt */
    ADF_LANG_AGENT_PLAYBACK,    /*!< Enable Lite Audio playback */
} adf_lang_agent_command_t;

/**
 * @brief  Get the initial speaker volume and microphone gain for an agent
 *
 * @param[in]  backend  Session provider
 * @param[in]  lite     Use Lite Audio
 *
 * @return
 *       - Initial  Audio levels, suitable for overriding either field before open
 */
adf_lang_agent_audio_cfg_t adf_lang_agent_audio_defaults(adf_lang_agent_backend_t backend, bool lite);

/**
 * @brief  Prepare a session without starting capture or connecting
 *
 * @note  Poll on the application thread. Xiaozhi pauses uplink during playback and resumes
 *        listening on the next poll after playback unless the application stopped listening.
 *
 * @param[in]   cfg  Session configuration, keep strings valid until destroy
 * @param[out]  out  Prepared session
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_agent_open(const adf_lang_agent_cfg_t *cfg, adf_lang_agent_handle_t *out);

/**
 * @brief  Check Xiaozhi activation once over HTTPS before starting the session
 *
 * @param[in]   handle  Prepared Xiaozhi session
 * @param[out]  code    Private console code, empty if no code was issued
 * @param[in]   size    Output capacity including the terminator
 *
 * @return
 *       - ESP_OK                Ready to start
 *       - ESP_ERR_NOT_FINISHED  Pending user activation, retry later
 *       - Others                Invalid state, short buffer or transport failure
 */
esp_err_t adf_lang_agent_activate(adf_lang_agent_handle_t handle, char *code, size_t size);

/**
 * @brief  Read the event generation
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - Instance  Generation, or zero for a closed session
 */
uint32_t adf_lang_agent_get_instance_gen(adf_lang_agent_handle_t handle);

/**
 * @brief  Read effective ADF_LANG_AGENT_CAP_* bits
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - Capability  Mask, or zero if unavailable
 */
uint32_t adf_lang_agent_capabilities(adf_lang_agent_handle_t handle);

/**
 * @brief  Read the configured audio format before or during a conversation
 *
 * @param[in]   handle  Prepared agent
 * @param[in]   uplink  True for microphone upload, false for speaker playback
 * @param[out]  out     Receives the audio format on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing output
 *       - ESP_ERR_INVALID_STATE  Agent is closed
 *       - ESP_ERR_NOT_FOUND      Stream is disabled
 */
esp_err_t adf_lang_agent_get_stream_info(adf_lang_agent_handle_t handle, bool uplink,
                                         adf_lang_agent_stream_info_t *out);

/**
 * @brief  Control an active conversation
 *
 * @param[in]  handle   Agent handle
 * @param[in]  command  Session control
 * @param[in]  text     Text, wake phrase or prompt path when required
 * @param[in]  enable   Value for boolean controls
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_agent_command(adf_lang_agent_handle_t handle, adf_lang_agent_command_t command,
                                 const char *text, bool enable);

/**
 * @brief  Register the local MCP session tools without opening a network listener
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_agent_register_tools(adf_lang_agent_handle_t handle);

/**
 * @brief  Invoke a registered session tool on the calling thread
 *
 * @param[in]   handle  Agent handle
 * @param[in]   name    MCP tool name
 * @param[in]   args    JSON object
 * @param[out]  result  JSON response buffer
 * @param[in]   size    Capacity including the terminator
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_agent_invoke(adf_lang_agent_handle_t handle, const char *name, const char *args,
                                char *result, size_t size);

/**
 * @brief  Prepare a single Tongyi duplex session without connecting or opening the microphone stream
 *
 * @note  Keep credentials valid for the session. Run all lifecycle calls on the same application thread. Destroy the
 *         returned handle when finished. The runtime retains any failed rollback for a later cleanup attempt.
 *
 * @param[in]   key        API key for the session
 * @param[in]   workspace  Workspace ID
 * @param[in]   app        Application ID
 * @param[in]   vision     Enable JPEG input for this session
 * @param[out]  out        Receives the new handle on success only
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing session credentials or output pointer
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - ESP_ERR_NOT_SUPPORTED  The requested feature is unavailable in this configuration
 *       - ESP_ERR_NO_MEM         Insufficient memory or no free resource slot
 *       - Others                 Error propagated from the session or media service
 */
esp_err_t adf_lang_agent_create(const char *key, const char *workspace, const char *app,
                                bool vision, adf_lang_agent_handle_t *out);

/**
 * @brief  Connect the session and start microphone streaming
 *
 * @note  Requires an idle session with a downlink and subscription. If startup enters the error state,
 *         destroy the session before trying again.
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  Session is not idle or has not been prepared
 *       - Others                 Error propagated from the session or media service
 */
esp_err_t adf_lang_agent_start(adf_lang_agent_handle_t handle);

/**
 * @brief  Cancel the current response in a ready session
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  Session is not ready or lacks the requested capability
 *       - Others                 Error propagated from the session or media service
 */
esp_err_t adf_lang_agent_cancel(adf_lang_agent_handle_t handle);

/**
 * @brief  Send a camera JPEG and a question to a ready vision session
 *
 * @note  Failure to send the image takes precedence over a subsequent camera cleanup error.
 *
 * @param[in]  handle  Agent handle
 * @param[in]  prompt  Nonempty question accompanying the image
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Question is NULL or empty
 *       - ESP_ERR_INVALID_STATE  Session is not ready or lacks the requested capability
 *       - ESP_ERR_NOT_SUPPORTED  The requested feature is unavailable in this configuration
 *       - Others                 Error propagated from the session or media service
 */
esp_err_t adf_lang_agent_snap(adf_lang_agent_handle_t handle, const char *prompt);

/**
 * @brief  Read the current session state
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - State  Current session state, or ADF_LANG_AGENT_IDLE for a NULL handle
 */
adf_lang_agent_state_t adf_lang_agent_state(adf_lang_agent_handle_t handle);

/**
 * @brief  Check the Xiaozhi conversation turn after polling local playback
 *
 * @param[in]  handle  Agent handle
 *
 * @return
 *       - True  While the voice channel is ready and the turn is listening
 */
bool adf_lang_agent_is_listening(adf_lang_agent_handle_t handle);

/**
 * @brief  Stop capture, disconnect and release the session
 *
 * @note  A failed step leaves the handle with the caller for another destroy attempt. A successful call invalidates
 *         it.
 *
 * @param[in]  handle  Agent handle, invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing agent handle
 *       - Others               Error propagated from the session or media service
 */
esp_err_t adf_lang_agent_destroy(adf_lang_agent_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(agent);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
