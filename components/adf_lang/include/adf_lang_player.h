/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Maximum number of player streams sharing one output
 */
#define ADF_LANG_PLAYER_MAX_STREAMS  4

#define ADF_LANG_PLAYER_MIX_DEFAULT()  {                 \
    .priority        = ADF_LANG_PLAYER_PRIO_BACKGROUND,  \
    .exclusive       = false,                            \
    .drop_on_preempt = false,                            \
    .gain            = 100,                              \
    .duck_gain       = 30,                               \
    .transition_ms   = 200,                              \
}

#define ADF_LANG_PLAYER_CFG_DEFAULT()  {  \
    .stream_num      = 1,                 \
    .volume          = 80,                \
    .open_sdcard     = true,              \
    .video           = false,             \
    .out_sample_rate = 0,                 \
}

typedef struct adf_lang_player *adf_lang_player_handle_t;

/**
 * @brief  Player events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_PLAYER, `stream` and `op_id` are set)
 */
typedef enum {
    ADF_LANG_PLAYER_EVT_TRACK_INFO      = 1,   /*!< Container track list parsed */
    ADF_LANG_PLAYER_EVT_AUDIO_INFO      = 2,   /*!< Audio decoder reported its format */
    ADF_LANG_PLAYER_EVT_VIDEO_INFO      = 3,   /*!< Video decoder reported its format */
    ADF_LANG_PLAYER_EVT_PLAYED          = 4,   /*!< Playback started or resumed */
    ADF_LANG_PLAYER_EVT_PAUSED          = 5,   /*!< Playback paused */
    ADF_LANG_PLAYER_EVT_SEEK_DONE       = 6,   /*!< Seek completed */
    ADF_LANG_PLAYER_EVT_STOPPED         = 7,   /*!< Playback stopped by request */
    ADF_LANG_PLAYER_EVT_FINISHED        = 8,   /*!< Reached end of source */
    ADF_LANG_PLAYER_EVT_BUFFERING       = 9,   /*!< Underrun, buffering */
    ADF_LANG_PLAYER_EVT_BUFFERED        = 10,  /*!< Buffering done */
    ADF_LANG_PLAYER_EVT_TRACK_CHANGED   = 11,  /*!< Attached playlist advanced */
    ADF_LANG_PLAYER_EVT_ERROR           = 12,  /*!< Runtime error; `err` is ESP_FAIL, `value` is the failing stage */
    ADF_LANG_PLAYER_EVT_BT_CONNECTED    = 13,  /*!< Bluetooth source connected */
    ADF_LANG_PLAYER_EVT_BT_DISCONNECTED = 14,  /*!< Bluetooth source disconnected */
} adf_lang_player_evt_t;

/**
 * @brief  Stage reported in `value` of ADF_LANG_PLAYER_EVT_ERROR
 */
typedef enum {
    ADF_LANG_PLAYER_ERR_STAGE_UNKNOWN       = 0,  /*!< Not reported */
    ADF_LANG_PLAYER_ERR_STAGE_EXTRACTOR     = 1,  /*!< Container parsing or IO */
    ADF_LANG_PLAYER_ERR_STAGE_AUDIO_DECODER = 2,  /*!< Audio decoder */
    ADF_LANG_PLAYER_ERR_STAGE_AUDIO_RENDER  = 3,  /*!< Audio output */
    ADF_LANG_PLAYER_ERR_STAGE_VIDEO_DECODER = 4,  /*!< Video decoder */
    ADF_LANG_PLAYER_ERR_STAGE_VIDEO_RENDER  = 5,  /*!< Video output */
} adf_lang_player_err_stage_t;

/**
 * @brief  Playback state of one stream
 */
typedef enum {
    ADF_LANG_PLAYER_STATE_IDLE      = 0,  /*!< Nothing loaded */
    ADF_LANG_PLAYER_STATE_PREPARING = 1,  /*!< Opening the source */
    ADF_LANG_PLAYER_STATE_PLAYING   = 2,  /*!< Rendering */
    ADF_LANG_PLAYER_STATE_PAUSED    = 3,  /*!< Paused */
    ADF_LANG_PLAYER_STATE_STOPPED   = 4,  /*!< Stopped by request */
    ADF_LANG_PLAYER_STATE_FINISHED  = 5,  /*!< Reached end of source */
    ADF_LANG_PLAYER_STATE_ERROR     = 6,  /*!< Failed */
} adf_lang_player_state_t;

/**
 * @brief  Source input category of a player stream
 */
typedef enum {
    ADF_LANG_PLAYER_INPUT_NONE        = 0,  /*!< No source configured */
    ADF_LANG_PLAYER_INPUT_LOCAL_FILE  = 1,  /*!< Local VFS / SD card file (file://) */
    ADF_LANG_PLAYER_INPUT_HTTP_VOD    = 2,  /*!< HTTP / HTTPS on-demand resource */
    ADF_LANG_PLAYER_INPUT_LIVE_STREAM = 3,  /*!< Live stream (HLS .m3u8 or non-seekable stream) */
    ADF_LANG_PLAYER_INPUT_FEED        = 4,  /*!< Application PCM or encoded frame feed */
    ADF_LANG_PLAYER_INPUT_LINK        = 5,  /*!< Native MediaLink provider */
} adf_lang_player_input_t;

/**
 * @brief  Audio codec identifier for adf_lang_player_write_frame()
 */
typedef enum {
    ADF_LANG_PLAYER_CODEC_PCM   = 0,  /*!< Raw PCM audio */
    ADF_LANG_PLAYER_CODEC_MP3   = 1,  /*!< MP3 audio */
    ADF_LANG_PLAYER_CODEC_AAC   = 2,  /*!< AAC audio */
    ADF_LANG_PLAYER_CODEC_OPUS  = 3,  /*!< Opus audio */
    ADF_LANG_PLAYER_CODEC_FLAC  = 4,  /*!< FLAC audio */
    ADF_LANG_PLAYER_CODEC_G711A = 5,  /*!< G.711 A-law audio */
    ADF_LANG_PLAYER_CODEC_G711U = 6,  /*!< G.711 mu-law audio */
} adf_lang_player_codec_t;

/**
 * @brief  Video codec identifier for adf_lang_player_write_video_frame()
 */
typedef enum {
    ADF_LANG_PLAYER_VCODEC_H264  = 0,  /*!< H.264 video */
    ADF_LANG_PLAYER_VCODEC_MJPEG = 1,  /*!< Motion JPEG video */
} adf_lang_player_vcodec_t;

/**
 * @brief  Container track type for multi-track inspection and enable/disable
 */
typedef enum {
    ADF_LANG_PLAYER_TRACK_AUDIO = 1,  /*!< Audio track */
    ADF_LANG_PLAYER_TRACK_VIDEO = 2,  /*!< Video track */
} adf_lang_player_track_t;

/**
 * @brief  Audio/video clock synchronization mode
 */
typedef enum {
    ADF_LANG_PLAYER_SYNC_SYSTEM = 0,  /*!< System clock as reference */
    ADF_LANG_PLAYER_SYNC_AUDIO  = 1,  /*!< Audio clock as reference (default) */
    ADF_LANG_PLAYER_SYNC_VIDEO  = 2,  /*!< Video clock as reference */
    ADF_LANG_PLAYER_SYNC_NONE   = 3,  /*!< Freerun without A/V sync */
} adf_lang_player_sync_t;

/**
 * @brief  Static priority of a stream when several share the output
 */
typedef enum {
    ADF_LANG_PLAYER_PRIO_BACKGROUND = 0,  /*!< Music, background audio */
    ADF_LANG_PLAYER_PRIO_NOTIFY     = 1,  /*!< Prompt, TTS */
    ADF_LANG_PLAYER_PRIO_URGENT     = 2,  /*!< Alarm */
} adf_lang_player_prio_t;

/**
 * @brief  Playlist repeat mode of a stream
 */
typedef enum {
    ADF_LANG_PLAYER_REPEAT_NONE    = 0,  /*!< Stop after the last item */
    ADF_LANG_PLAYER_REPEAT_ONE     = 1,  /*!< Repeat the current item */
    ADF_LANG_PLAYER_REPEAT_ALL     = 2,  /*!< Wrap around the list */
    ADF_LANG_PLAYER_REPEAT_SHUFFLE = 3,  /*!< Random item */
} adf_lang_player_repeat_t;

/**
 * @brief  Mixing and preemption policy of one stream
 */
typedef struct {
    adf_lang_player_prio_t  priority;         /*!< Static priority */
    bool                    exclusive;        /*!< Lower streams yield if true, duck otherwise */
    bool                    drop_on_preempt;  /*!< When suppressed exclusively: true discards, false pauses */
    uint8_t                 gain;             /*!< Level while not suppressed, 1-100 percent */
    uint8_t                 duck_gain;        /*!< Level while ducked, 0-100 percent */
    uint16_t                transition_ms;    /*!< Gain ramp duration */
} adf_lang_player_mix_t;

/**
 * @brief  Stream playback status, audio/video format, and input capability snapshot
 */
typedef struct {
    adf_lang_player_state_t  state;         /*!< Current stream state */
    adf_lang_player_input_t  input_type;    /*!< Active input source category */
    bool                     seekable;      /*!< True when seek is supported on current source */
    bool                     preempted;     /*!< True when stream is suppressed by higher priority stream */
    uint32_t                 position_ms;   /*!< Current position in ms, or ADF_LANG_UNKNOWN_U32 */
    uint32_t                 duration_ms;   /*!< Total duration in ms, or ADF_LANG_UNKNOWN_U32 */
    uint32_t                 sample_rate;   /*!< Audio sample rate in Hz, or 0 when unknown */
    uint8_t                  channels;      /*!< Audio channel count, or 0 when unknown */
    uint8_t                  bits;          /*!< Audio bits per sample, or 0 when unknown */
    uint16_t                 video_width;   /*!< Video width in pixels, or 0 when audio-only */
    uint16_t                 video_height;  /*!< Video height in pixels, or 0 when audio-only */
    uint8_t                  video_fps;     /*!< Video frame rate, or 0 when audio-only */
    uint8_t                  audio_tracks;  /*!< Container audio track count */
    uint8_t                  video_tracks;  /*!< Container video track count */
} adf_lang_player_info_t;

/**
 * @brief  Parsed ID3 metadata for MP3 streams
 */
typedef struct {
    char  title[64];   /*!< Song title (UTF-8) */
    char  artist[64];  /*!< Artist / author (UTF-8) */
    char  album[64];   /*!< Album (UTF-8) */
} adf_lang_player_id3_t;

/**
 * @brief  Demux pool and network buffering threshold configuration
 */
typedef struct {
    uint32_t  extractor_pool_size;        /*!< Demux pool bytes (0 = built-in default) */
    uint32_t  http_read_buf_size;         /*!< HTTP/HLS read-ahead bytes (0 = built-in default) */
    uint32_t  prebuffer_resume_ms;        /*!< Startup buffering threshold in ms (0 = default) */
    uint32_t  rebuffer_enter_ms;          /*!< Rebuffer enter threshold in ms (0 = default) */
    uint32_t  rebuffer_resume_ms;         /*!< Rebuffer resume threshold in ms (0 = default) */
    uint32_t  rebuffer_grace_ms;          /*!< Rebuffer grace period in ms (0 = default) */
    bool      disable_network_buffering;  /*!< True to skip network buffering gate on live streams */
} adf_lang_player_buf_cfg_t;

/**
 * @brief  Player create configuration
 */
typedef struct {
    uint8_t   stream_num;       /*!< Streams sharing the output, 1 to ADF_LANG_PLAYER_MAX_STREAMS */
    uint8_t   volume;           /*!< Initial stream and DAC volume, 0-100 */
    bool      open_sdcard;      /*!< Also open the board SD card so file:// URLs work */
    bool      video;            /*!< Render video on the board LCD; needs CONFIG_ADF_LANG_PLAYER_VIDEO */
    uint32_t  out_sample_rate;  /*!< DAC rate in Hz, 0 uses 48000 */
} adf_lang_player_cfg_t;

/**
 * @brief  Allocate a player and acquire the configured output devices
 *
 * @note  The caller owns the handle on success. Serialize lifecycle calls and release it with
 *         adf_lang_player_destroy(). The runtime retries incomplete rollback internally.
 *
 * @param[in]   cfg  Creation settings, or NULL for defaults
 * @param[out]  out  Receives the new handle on success only
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing output or invalid configuration settings
 *       - ESP_ERR_NOT_SUPPORTED  Video requested without the required video support
 *       - ESP_ERR_NO_MEM         Allocation or synchronization resources exhausted
 *       - ESP_FAIL               Synchronization or service initialization failed
 *       - ESP_ERR_NOT_FOUND      A required device is absent from the board configuration
 *       - ESP_ERR_INVALID_STATE  Device is busy or incompatible with the requested lease
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_create(const adf_lang_player_cfg_t *cfg, adf_lang_player_handle_t *out);

/**
 * @brief  Destroy the player and release its device leases
 *
 * @note  On failure, the caller retains the handle for destroy retry. Playback
 *         may already be torn down; the handle is freed only on ESP_OK.
 *
 * @param[in]  handle  Player handle, invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing player handle
 *       - ESP_ERR_TIMEOUT      Shutdown timed out, retain the object for retry
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_destroy(adf_lang_player_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(player);

/**
 * @brief  Configure the mixer before starting the player
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  mix     Stream mix settings, gain 1 to 100 and duck gain 0 to 100
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream, mixing policy or gain
 *       - ESP_ERR_INVALID_STATE  Service already started or lifecycle transition in progress
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_set_mix(adf_lang_player_handle_t handle, uint16_t stream, const adf_lang_player_mix_t *mix);

/**
 * @brief  Start the playback service
 *
 * @param[in]  handle  Player handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable player
 *       - ESP_ERR_INVALID_STATE  Service already started or lifecycle transition in progress
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_start(adf_lang_player_handle_t handle);

/**
 * @brief  Start or release a discoverable A2DP speaker on stream zero
 *
 * @param[in]  handle  Running player
 * @param[in]  name    Advertised name, NULL to stop
 *
 * @return
 *       - ESP_OK  On success
 *       - Others  Invalid input, unavailable capability or service error
 */
esp_err_t adf_lang_player_bluetooth(adf_lang_player_handle_t handle, const char *name);

/**
 * @brief  Stop the player and cancel outstanding stream operations
 *
 * @param[in]  handle  Player handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_stop(adf_lang_player_handle_t handle);

/**
 * @brief  Start URL playback and optionally retain the operation result
 *
 * @note  Starts the player if necessary and replaces the previous stream operation. A non-NULL out_op transfers the
 *         ID to the caller. Release it with adf_lang_op_release() even after a wait timeout.
 *         With protocol support enabled, RTSP (TCP) and RTMP URLs reserve their respective
 *         source until replacement, stop or destroy. Connect the network before playback.
 *         The URL buffer holds ADF_LANG_EVENT_TEXT_LEN bytes or the playlist URL capacity, whichever is larger.
 *
 * @param[in]   handle  Player handle
 * @param[in]   stream  Zero-based stream index
 * @param[in]   url     Media URL
 * @param[out]  out_op  Optional retained ID, set to ADF_LANG_OP_INVALID on failure
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   Invalid handle, stream or empty URL
 *       - ESP_ERR_INVALID_SIZE  URL including its terminator exceeds the player URL buffer
 *       - ESP_ERR_NO_MEM        No operation slot or insufficient memory
 *       - Others                Error propagated from the player service
 */
esp_err_t adf_lang_player_play_url_op(adf_lang_player_handle_t handle,
                                      uint16_t stream,
                                      const char *url,
                                      adf_lang_op_id_t *out_op);

/**
 * @brief  Start URL playback with automatic operation cleanup
 *
 * @note  Starts the player if necessary and replaces the previous stream operation. Use
 *         adf_lang_player_play_url_op() to retain its result.
 *         The URL buffer holds ADF_LANG_EVENT_TEXT_LEN bytes or the playlist URL capacity, whichever is larger.
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  url     Media URL
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_SIZE  URL including its terminator exceeds the player URL buffer
 *       - ESP_ERR_NO_MEM        No operation slot or insufficient memory
 *       - ESP_ERR_INVALID_ARG   Invalid handle, stream or empty URL
 *       - Others                Error propagated from the player service
 */
esp_err_t adf_lang_player_play_url(adf_lang_player_handle_t handle, uint16_t stream, const char *url);

/**
 * @brief  Restart playback of the last URL selected for a stream
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable player or invalid stream
 *       - ESP_ERR_INVALID_STATE  No previous URL or unable to start playback
 *       - ESP_ERR_INVALID_SIZE   URL or path including its terminator exceeds ADF_LANG_EVENT_TEXT_LEN
 *       - ESP_ERR_NO_MEM         No operation slot or insufficient memory
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_play(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Pause a stream
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid handle or stream index
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_pause(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Resume a paused stream
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid handle or stream index
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_resume(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Stop one stream or detach its incoming media link
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid handle or stream index
 */
esp_err_t adf_lang_player_stop_stream(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Seek a local file or on-demand stream to an absolute position
 *
 * @param[in]  handle       Player handle
 * @param[in]  stream       Zero-based stream index
 * @param[in]  position_ms  Absolute position in milliseconds
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable player or invalid stream
 *       - ESP_ERR_NOT_SUPPORTED  Linked, live or externally fed stream
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_seek(adf_lang_player_handle_t handle, uint16_t stream, uint32_t position_ms);

/**
 * @brief  Change the playback speed of a stream
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  speed   Positive speed multiplier, 1.0 for normal playback
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid stream or nonpositive playback rate
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_speed(adf_lang_player_handle_t handle, uint16_t stream, float speed);

/**
 * @brief  Query the current playback state
 *
 * @param[in]   handle     Player handle
 * @param[in]   stream     Zero-based stream index
 * @param[out]  out_state  Receives the current state
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_get_state(adf_lang_player_handle_t handle, uint16_t stream,
                                    adf_lang_player_state_t *out_state);

/**
 * @brief  Get the current playback position
 *
 * @param[in]   handle  Player handle
 * @param[in]   stream  Zero-based stream index
 * @param[out]  out_ms  Position in ms, set to ADF_LANG_UNKNOWN_U32 on a service error
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_get_position(adf_lang_player_handle_t handle, uint16_t stream, uint32_t *out_ms);

/**
 * @brief  Get the duration reported by the player
 *
 * @param[in]   handle  Player handle
 * @param[in]   stream  Zero-based stream index
 * @param[out]  out_ms  Duration in ms, or ADF_LANG_UNKNOWN_U32 for an unknown duration
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_get_duration(adf_lang_player_handle_t handle, uint16_t stream, uint32_t *out_ms);

/**
 * @brief  Get a snapshot of stream metadata, input type and playback state
 *
 * @param[in]   handle    Player handle
 * @param[in]   stream    Zero-based stream index
 * @param[out]  out_info  Receives a snapshot of the requested metadata
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 */
esp_err_t adf_lang_player_get_info(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_info_t *out_info);

/**
 * @brief  Count the available tracks of a given media type
 *
 * @param[in]   handle   Player handle
 * @param[in]   stream   Zero-based stream index
 * @param[in]   type     Audio or video track type
 * @param[out]  out_num  Receives the number of matching tracks
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream, track type or output
 *       - ESP_ERR_INVALID_STATE  Track metadata is not available yet
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_get_track_num(adf_lang_player_handle_t handle, uint16_t stream,
                                        adf_lang_player_track_t type, uint16_t *out_num);

/**
 * @brief  Enable or disable a track on the video-capable player
 *
 * @param[in]  handle     Player handle
 * @param[in]  stream     Zero-based stream index
 * @param[in]  type       Audio or video track type
 * @param[in]  track_idx  Zero-based track index
 * @param[in]  enable     True to enable, false to disable
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream or track type
 *       - ESP_ERR_NOT_SUPPORTED  The requested feature is unavailable in this configuration
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_enable_track(adf_lang_player_handle_t handle, uint16_t stream,
                                       adf_lang_player_track_t type, uint16_t track_idx, bool enable);

/**
 * @brief  Enable or disable ID3 metadata parsing
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  enable  True to enable, false to disable
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player or invalid stream
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_enable_id3(adf_lang_player_handle_t handle, uint16_t stream, bool enable);

/**
 * @brief  Copy the current ID3 metadata into caller storage
 *
 * @param[in]   handle   Player handle
 * @param[in]   stream   Zero-based stream index
 * @param[out]  out_id3  Receives a copy of the parsed metadata
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 *       - ESP_ERR_NOT_FOUND    No ID3 metadata is available
 */
esp_err_t adf_lang_player_get_id3(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_id3_t *out_id3);

/**
 * @brief  Select the playback synchronization mode
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  mode    Clock synchronization policy
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid stream or synchronization mode
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_sync_mode(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_sync_t mode);

/**
 * @brief  Configure extractor and network buffering for a stream
 *
 * @note  Pass NULL to use the underlying service defaults. The service receives a copy of non-NULL settings.
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  cfg     Buffer settings, or NULL for service defaults
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player or invalid stream
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_buffer_config(adf_lang_player_handle_t handle, uint16_t stream,
                                            const adf_lang_player_buf_cfg_t *cfg);

/**
 * @brief  Set stream volume, preserving the mute state
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  volume  Volume percentage from 0 to 100
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid stream or volume above 100
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_volume(adf_lang_player_handle_t handle, uint16_t stream, uint8_t volume);

/**
 * @brief  Read the saved stream volume independently of mute
 *
 * @param[in]   handle      Player handle
 * @param[in]   stream      Zero-based stream index
 * @param[out]  out_volume  Saved volume in percent
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 */
esp_err_t adf_lang_player_get_volume(adf_lang_player_handle_t handle, uint16_t stream, uint8_t *out_volume);

/**
 * @brief  Mute a stream or restore its saved volume
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  mute    True to silence the stream, false to restore its saved volume
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player or invalid stream
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_mute(adf_lang_player_handle_t handle, uint16_t stream, bool mute);

/**
 * @brief  Query whether the stream is muted
 *
 * @param[in]   handle    Player handle
 * @param[in]   stream    Zero-based stream index
 * @param[out]  out_mute  Receives true for a muted stream
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle, invalid stream or missing output
 */
esp_err_t adf_lang_player_get_mute(adf_lang_player_handle_t handle, uint16_t stream, bool *out_mute);

/**
 * @brief  Set the master volume for the player output
 *
 * @param[in]  handle  Player handle
 * @param[in]  volume  Volume percentage from 0 to 100
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player or volume above 100
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_set_output_volume(adf_lang_player_handle_t handle, uint8_t volume);

/**
 * @brief  Read the master volume of the player output
 *
 * @param[in]   handle      Player handle
 * @param[out]  out_volume  Receives the volume percentage
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable player or missing output
 *       - Others               Error propagated from the player service
 */
esp_err_t adf_lang_player_get_output_volume(adf_lang_player_handle_t handle, uint8_t *out_volume);

/**
 * @brief  Feed one audio frame to a started player
 *
 * @note  Supply complete PCM format information for raw audio. Disconnect any incoming link before feeding this
 *         stream.
 *
 * @param[in]  handle       Player handle
 * @param[in]  stream       Zero-based stream index
 * @param[in]  codec        Codec of the supplied frame
 * @param[in]  data         Frame payload owned by the caller
 * @param[in]  bytes        Number of bytes in the input buffer
 * @param[in]  pts_ms       Frame presentation timestamp in milliseconds
 * @param[in]  sample_rate  Audio sample rate in Hz
 * @param[in]  channels     PCM channel count
 * @param[in]  bits         PCM sample width in bits
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream, buffer length, codec or frame format
 *       - ESP_ERR_INVALID_STATE  Player not started or stream already fed by a media link
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_write_frame(adf_lang_player_handle_t handle,
                                      uint16_t stream,
                                      adf_lang_player_codec_t codec,
                                      const void *data,
                                      size_t bytes,
                                      uint32_t pts_ms,
                                      uint32_t sample_rate,
                                      uint8_t channels,
                                      uint8_t bits);

/**
 * @brief  Feed one video frame to a started video player
 *
 * @note  Enable video during creation and disconnect any incoming link before feeding this stream.
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  codec   Codec of the supplied frame
 * @param[in]  data    Frame payload owned by the caller
 * @param[in]  bytes   Number of bytes in the input buffer
 * @param[in]  pts_ms  Frame presentation timestamp in milliseconds
 * @param[in]  width   Video width in pixels
 * @param[in]  height  Video height in pixels
 * @param[in]  fps     Video frame rate in frames per second
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream, buffer length, codec or frame format
 *       - ESP_ERR_INVALID_STATE  Player not started or stream already fed by a media link
 *       - ESP_ERR_NOT_SUPPORTED  The requested feature is unavailable in this configuration
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_write_video_frame(adf_lang_player_handle_t handle,
                                            uint16_t stream,
                                            adf_lang_player_vcodec_t codec,
                                            const void *data,
                                            size_t bytes,
                                            uint32_t pts_ms,
                                            uint16_t width,
                                            uint16_t height,
                                            uint8_t fps);

/**
 * @brief  Feed a PCM buffer with a zero presentation timestamp
 *
 * @note  Start the player and disconnect any incoming link before feeding PCM data.
 *
 * @param[in]  handle       Player handle
 * @param[in]  stream       Zero-based stream index
 * @param[in]  pcm          PCM sample data owned by the caller
 * @param[in]  bytes        Number of bytes in the input buffer
 * @param[in]  sample_rate  Audio sample rate in Hz
 * @param[in]  channels     PCM channel count
 * @param[in]  bits         PCM sample width in bits
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  Player not started or stream already fed by a media link
 *       - ESP_ERR_INVALID_ARG    Invalid stream, buffer length, codec or frame format
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_write_pcm(adf_lang_player_handle_t handle,
                                    uint16_t stream,
                                    const void *pcm,
                                    size_t bytes,
                                    uint32_t sample_rate,
                                    uint8_t channels,
                                    uint8_t bits);

#ifndef CONFIG_ESP_PLAYLIST_MEDIA_NAME_MAX
#define CONFIG_ESP_PLAYLIST_MEDIA_NAME_MAX  128
#endif  /* CONFIG_ESP_PLAYLIST_MEDIA_NAME_MAX */

#ifndef CONFIG_ESP_PLAYLIST_URL_MAX
#define CONFIG_ESP_PLAYLIST_URL_MAX  128
#endif  /* CONFIG_ESP_PLAYLIST_URL_MAX */

/** @brief  Display-name buffer size, including NUL, configured for the native playlist. */
#define ADF_LANG_PLAYLIST_MEDIA_NAME_MAX  CONFIG_ESP_PLAYLIST_MEDIA_NAME_MAX

/** @brief  URL buffer size, including NUL, configured for the native playlist. */
#define ADF_LANG_PLAYLIST_URL_MAX  CONFIG_ESP_PLAYLIST_URL_MAX

/**
 * @brief  Default playlist configuration
 */
#define ADF_LANG_PLAYLIST_CFG_DEFAULT()  {  \
    .name = NULL,                           \
}

typedef struct adf_lang_playlist *adf_lang_playlist_handle_t;

/**
 * @brief  Playlist create configuration
 */
typedef struct {
    const char *name;  /*!< Playlist name, copied; NULL uses "playlist" */
} adf_lang_playlist_cfg_t;

/**
 * @brief  Create an empty in-RAM playlist
 *
 * @note  Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Output is NULL
 *       - ESP_ERR_NO_MEM       Allocation failed
 */
esp_err_t adf_lang_playlist_create(const adf_lang_playlist_cfg_t *cfg, adf_lang_playlist_handle_t *out);

/**
 * @brief  Release an unattached list created by adf_lang_playlist_create()
 *
 * @param[in]  handle  Owned list. Never release a borrowed player list.
 *
 * @return
 *       - ESP_OK               Released
 *       - ESP_ERR_INVALID_ARG  Missing list
 *       - Others               Native cleanup failed, retain for retry
 */
esp_err_t adf_lang_playlist_destroy(adf_lang_playlist_handle_t handle);

/**
 * @brief  Replace the playlist with the media files found under a directory
 *
 * @note  Blocks while the directory is read. Open the SD card first.
 *
 * @param[in]  handle      Playlist handle
 * @param[in]  dir         VFS directory, e.g. "/sdcard/music"
 * @param[in]  extensions  Comma-separated extensions without dots, e.g. "mp3,aac,wav"; NULL keeps every file
 * @param[in]  depth       Sub-directory levels to enter, 0 for `dir` only
 *
 * @return
 *       - ESP_OK               On success; ESP_OK with an empty list when nothing matched
 *       - ESP_ERR_INVALID_ARG  NULL handle or dir, or more than 8 extensions
 *       - ESP_ERR_NO_MEM       Allocation failed
 *       - ESP_FAIL             The directory could not be read
 */
esp_err_t adf_lang_playlist_scan(adf_lang_playlist_handle_t handle, const char *dir, const char *extensions,
                                 uint8_t depth);

/**
 * @brief  Append one item
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  url     Item URL, copied
 * @param[in]  name    Display name, copied; NULL uses the URL
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   handle or url is NULL
 *       - ESP_ERR_INVALID_SIZE  url or name exceeds its configured native limit
 *       - ESP_ERR_NO_MEM        Allocation failed
 */
esp_err_t adf_lang_playlist_add(adf_lang_playlist_handle_t handle, const char *url, const char *name);

/**
 * @brief  Remove every item
 *
 * @param[in]  handle  Playlist handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  handle is NULL
 */
esp_err_t adf_lang_playlist_clear(adf_lang_playlist_handle_t handle);

/**
 * @brief  Replace the playlist from a JSON file written by adf_lang_playlist_save()
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  path    Path of the JSON file to read
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   handle or path is NULL
 *       - ESP_ERR_NO_MEM        Allocation failed
 *       - ESP_FAIL              File missing or not a playlist
 *       - ESP_ERR_INVALID_SIZE  A playlist item exceeds the configured storage limits
 */
esp_err_t adf_lang_playlist_load(adf_lang_playlist_handle_t handle, const char *path);

/**
 * @brief  Write the playlist as JSON to a file
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  path    Destination path for the JSON file
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  handle or path is NULL
 *       - ESP_FAIL             The file could not be written
 */
esp_err_t adf_lang_playlist_save(adf_lang_playlist_handle_t handle, const char *path);

/**
 * @brief  Replace the playlist from JSON text
 *
 *         Format: {"playlist_name":"...","items":[{"name":"...","url":"..."}]}
 *
 * @param[in]  handle  Playlist handle
 * @param[in]  json    NUL-terminated playlist JSON document
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   handle or json is NULL
 *       - ESP_ERR_NO_MEM        Allocation failed
 *       - ESP_FAIL              Not a playlist document
 *       - ESP_ERR_INVALID_SIZE  A playlist item exceeds the configured storage limits
 */
esp_err_t adf_lang_playlist_import_json(adf_lang_playlist_handle_t handle, const char *json);

/**
 * @brief  Render the playlist as JSON text
 *
 * @param[in]   handle    Playlist handle
 * @param[out]  out_json  Receives a NUL-terminated heap string; release it with free()
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  handle or out_json is NULL
 *       - ESP_ERR_NO_MEM       Allocation failed
 */
esp_err_t adf_lang_playlist_export_json(adf_lang_playlist_handle_t handle, char **out_json);

/**
 * @brief  Get the number of items
 *
 * @param[in]   handle     Playlist handle
 * @param[out]  out_count  Receives the number of items
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  handle or out_count is NULL
 */
esp_err_t adf_lang_playlist_get_count(adf_lang_playlist_handle_t handle, int *out_count);

/**
 * @brief  Copy the URL and name of one item
 *
 * @param[in]   handle     Playlist handle
 * @param[in]   index      Zero-based item index
 * @param[out]  url        Receives the URL, or NULL to skip
 * @param[in]   url_size   Size of url
 * @param[out]  name       Receives the display name, or NULL to skip
 * @param[in]   name_size  Size of name
 *
 * @return
 *       - ESP_OK                On success
 *       - ESP_ERR_INVALID_ARG   handle is NULL or index out of range
 *       - ESP_ERR_INVALID_SIZE  A buffer is too small; it holds a truncated copy
 */
esp_err_t adf_lang_playlist_get_item(adf_lang_playlist_handle_t handle, int index, char *url, size_t url_size,
                                     char *name, size_t name_size);

/**
 * @brief  Underlying esp_playlist_handle_t
 *
 * @note  Owned by adf_lang; valid until adf_lang_playlist_destroy().
 *
 * @param[in]  handle  Playlist handle
 *
 * @return
 *       - Pointer  Borrowed playlist pointer, or NULL if unavailable
 */
void *adf_lang_playlist_native(adf_lang_playlist_handle_t handle);

/**
 * @brief  Get a player-owned playlist without opening a speaker or a card
 *
 * @note  Serialize access from the application thread. Edit while playback is stopped.
 *        A new player has no service until adf_lang_player_open() succeeds.
 *
 * @param[in,out]  player  Player or NULL handle to allocate on demand
 * @param[in]      stream  Stream index
 * @param[out]     out     Borrowed list valid until the player closes
 *
 * @return
 *       - ESP_OK               List ready
 *       - ESP_ERR_INVALID_ARG  Invalid stream or pointer
 *       - ESP_ERR_NO_MEM       Allocation failed
 *       - Others               Native attach failed
 */
esp_err_t adf_lang_player_playlist(adf_lang_player_handle_t *player, uint16_t stream, adf_lang_playlist_handle_t *out);

/**
 * @brief  Open a new player or activate a player with previously prepared lists
 *
 * @param[in]      cfg     Creation settings or NULL for defaults
 * @param[in,out]  player  Initialized to NULL or a prepared player. Retained on failure.
 *
 * @return
 *       - ESP_OK                 Opened
 *       - ESP_ERR_INVALID_ARG    Invalid pointer or prepared stream exceeds the requested count
 *       - ESP_ERR_INVALID_STATE  Already open or closing
 *       - Others                 Creation or playlist attachment failed
 */
esp_err_t adf_lang_player_open(const adf_lang_player_cfg_t *cfg, adf_lang_player_handle_t *player);

/**
 * @brief  Select playlist repeat or shuffle behavior
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  mode    Playlist repeat or shuffle mode
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream or repeat mode
 *       - ESP_ERR_NOT_SUPPORTED  Playlist support is disabled
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_set_repeat(adf_lang_player_handle_t handle, uint16_t stream,
                                     adf_lang_player_repeat_t mode);

/**
 * @brief  Play the playlist item at the requested index
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  index   Zero-based playlist index
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid stream or negative playlist index
 *       - ESP_ERR_NOT_SUPPORTED  Playlist support is disabled
 *       - ESP_ERR_NOT_FOUND      No matching playlist item
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_play_index(adf_lang_player_handle_t handle, uint16_t stream, int index);

/**
 * @brief  Advance to the next playlist item
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable player or invalid stream
 *       - ESP_ERR_NOT_SUPPORTED  Playlist support is disabled
 *       - ESP_ERR_NOT_FOUND      No matching playlist item
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_next(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Return to the previous playlist item
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable player or invalid stream
 *       - ESP_ERR_NOT_SUPPORTED  Playlist support is disabled
 *       - ESP_ERR_NOT_FOUND      No matching playlist item
 *       - Others                 Error propagated from the player service
 */
esp_err_t adf_lang_player_prev(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Read the active stream operation ID without acquiring ownership
 *
 * @param[in]  handle  Player handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - Operation  Current ID, or ADF_LANG_OP_INVALID if unavailable
 */
adf_lang_op_id_t adf_lang_player_get_current_op(adf_lang_player_handle_t handle, uint16_t stream);

/**
 * @brief  Read the instance generation used to identify player events
 *
 * @param[in]  handle  Player handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_player_get_instance_gen(adf_lang_player_handle_t handle);

/**
 * @brief  Borrow the player media node for linking
 *
 * @param[in]  handle  Player handle
 *
 * @return
 *       - Pointer  Borrowed node valid until teardown, or NULL for a missing or closing handle
 */
adf_lang_node_handle_t adf_lang_player_node(adf_lang_player_handle_t handle);

/**
 * @brief  Borrow the underlying player service
 *
 * @param[in]  handle  Player handle
 *
 * @return
 *       - Pointer  Borrowed service pointer valid until teardown, or NULL if unavailable
 */
void *adf_lang_player_native(adf_lang_player_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
