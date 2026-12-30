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
 * @brief  Maximum number of concurrent capture output streams
 */
#define ADF_LANG_CAPTURE_MAX_STREAMS  2

/* AI front-end features, OR them into adf_lang_capture_cfg_t::ai_features */
#define ADF_LANG_CAPTURE_AI_AEC      (1U << 0)  /*!< Acoustic echo cancellation against the board playback */
#define ADF_LANG_CAPTURE_AI_NS       (1U << 1)  /*!< Noise suppression */
#define ADF_LANG_CAPTURE_AI_VAD      (1U << 2)  /*!< Voice activity detection, raises ADF_LANG_CAPTURE_EVT_VAD */
#define ADF_LANG_CAPTURE_AI_WAKENET  (1U << 3)  /*!< Wake word, raises ADF_LANG_CAPTURE_EVT_WAKEUP */
#define ADF_LANG_CAPTURE_AI_DOA      (1U << 4)  /*!< Direction of arrival, raises ADF_LANG_CAPTURE_EVT_DOA */

/**
 * @brief  Default configuration, 16 kHz / mono / 16-bit PCM WAV, raw mode
 */
#define ADF_LANG_CAPTURE_CFG_DEFAULT()  {            \
    /* Common control */                             \
    .open_sdcard     = true,                         \
    .link_output     = false,                        \
    .stream_num      = 1,                            \
    .max_duration_ms = 0,                            \
    .slice_ms        = 0,                            \
    /* Audio */                                      \
    .format          = ADF_LANG_CAPTURE_FMT_PCM,     \
    .sample_rate     = 16000,                        \
    .channels        = 1,                            \
    .bits            = 16,                           \
    .bitrate         = 64000,                        \
    .mic_gain_db     = 36.0f,                        \
    .ai_features     = 0,                            \
    /* Video */                                      \
    .video           = ADF_LANG_CAPTURE_VIDEO_NONE,  \
    .width           = 320,                          \
    .height          = 240,                          \
    .fps             = 10,                           \
    .overlay_enable  = false,                        \
}

#define ADF_LANG_RECORDER_CFG_DEFAULT()  ADF_LANG_CAPTURE_CFG_DEFAULT()

typedef struct adf_lang_capture *adf_lang_capture_handle_t;
typedef adf_lang_capture_handle_t adf_lang_recorder_handle_t;
typedef adf_lang_capture_handle_t adf_lang_voice_handle_t;

/**
 * @brief  Capture / Recorder / Voice events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_CAPTURE)
 */
typedef enum {
    ADF_LANG_CAPTURE_EVT_VAD        = 1,  /*!< `value` is 1 when speech starts, 0 when it ends */
    ADF_LANG_CAPTURE_EVT_WAKEUP     = 2,  /*!< Wake word detected; `value` is the triggering channel */
    ADF_LANG_CAPTURE_EVT_DOA        = 3,  /*!< Sound direction; `value` is the angle in degrees */
    ADF_LANG_CAPTURE_EVT_STARTED    = 4,  /*!< Recording started */
    ADF_LANG_CAPTURE_EVT_FINALIZING = 5,  /*!< Recording stop requested; finalizing WAV header and closing file */
    ADF_LANG_CAPTURE_EVT_COMPLETED  = 6,  /*!< File finalized and closed; `value` is bytes, `text` is path */
    ADF_LANG_CAPTURE_EVT_ERROR      = 7,  /*!< Recording or finalization error; `err` is set, `text` is path */
} adf_lang_capture_evt_t;

/**
 * @brief  Recorder state
 */
typedef enum {
    ADF_LANG_RECORDER_STATE_IDLE       = 0,  /*!< Idle */
    ADF_LANG_RECORDER_STATE_RECORDING  = 1,  /*!< Writing media to storage */
    ADF_LANG_RECORDER_STATE_FINALIZING = 2,  /*!< Flushing and finalizing header */
    ADF_LANG_RECORDER_STATE_COMPLETED  = 3,  /*!< File finalized and closed */
    ADF_LANG_RECORDER_STATE_ERROR      = 4,  /*!< Recording or I/O error */
    ADF_LANG_RECORDER_STATE_PAUSED     = 5,  /*!< Recording paused */
} adf_lang_recorder_state_t;

/**
 * @brief  Encoded audio format of the capture stream
 */
typedef enum {
    ADF_LANG_CAPTURE_FMT_AAC   = 0,  /*!< AAC-LC in .mp4/.m4a/.ts; raw ADTS .aac is not supported */
    ADF_LANG_CAPTURE_FMT_OPUS  = 1,  /*!< Opus; records into .ogg */
    ADF_LANG_CAPTURE_FMT_PCM   = 2,  /*!< Raw PCM; records into .wav (default: 16 kHz mono 16-bit WAV) */
    ADF_LANG_CAPTURE_FMT_G711A = 3,  /*!< G.711 A-law; records into .wav */
    ADF_LANG_CAPTURE_FMT_G711U = 4,  /*!< G.711 mu-law; records into .wav */
} adf_lang_capture_fmt_t;

/**
 * @brief  Encoded video format of the capture stream
 */
typedef enum {
    ADF_LANG_CAPTURE_VIDEO_NONE  = 0,  /*!< Audio only */
    ADF_LANG_CAPTURE_VIDEO_MJPEG = 1,  /*!< Motion JPEG */
    ADF_LANG_CAPTURE_VIDEO_H264  = 2,  /*!< H.264 */
} adf_lang_capture_video_t;

/**
 * @brief  Audio signal level snapshot (16-bit full-scale 0..32767)
 */
typedef struct {
    uint16_t  peak;      /*!< Peak absolute sample amplitude (0..32767) */
    uint16_t  rms;       /*!< Root-mean-square sample amplitude (0..32767) */
    bool      clipping;  /*!< True when peak reached near full-scale (>= 32760) */
} adf_lang_capture_pcm_level_t;

/**
 * @brief  Metadata of the most recently recorded storage file
 */
typedef struct {
    char      path[ADF_LANG_EVENT_TEXT_LEN];  /*!< File path on VFS */
    uint32_t  size;                           /*!< File size in bytes */
    int64_t   mtime;                          /*!< Last modification timestamp (seconds since epoch) */
} adf_lang_capture_file_info_t;

/**
 * @brief  Capture / Recorder create configuration
 */
typedef struct {
    /* Common control */
    bool      open_sdcard;      /*!< Also open the board SD card for recording */
    bool      link_output;      /*!< True when the stream feeds a link or manual PCM read */
    uint8_t   stream_num;       /*!< Concurrent output streams, 1..ADF_LANG_CAPTURE_MAX_STREAMS */
    uint32_t  max_duration_ms;  /*!< Native auto-stop duration in ms (0 = manual stop) */
    uint32_t  slice_ms;         /*!< Segment duration in ms; 0 uses default (10 min) */

    /* Audio */
    adf_lang_capture_fmt_t  format;       /*!< Audio encoding; default is ADF_LANG_CAPTURE_FMT_PCM */
    uint32_t                sample_rate;  /*!< Stream sample rate in Hz (default 16000) */
    uint8_t                 channels;     /*!< Audio channels, 1 or 2 (default 1) */
    uint8_t                 bits;         /*!< Bits per sample, 16 (default 16) */
    uint32_t                bitrate;      /*!< AAC / Opus bit rate in bit/s */
    float                   mic_gain_db;  /*!< Mic gain in dB (-1 uses the board default, 0..60 applies gain) */
    uint32_t                ai_features;  /*!< OR of ADF_LANG_CAPTURE_AI_*, 0 for raw mode */

    /* Video */
    adf_lang_capture_video_t  video;           /*!< Add a camera track; needs CONFIG_ADF_LANG_CAPTURE_VIDEO */
    uint16_t                  width;           /*!< Video width in pixels */
    uint16_t                  height;          /*!< Video height in pixels */
    uint8_t                   fps;             /*!< Video frame rate */
    bool                      overlay_enable;  /*!< Enable OSD camera/datetime text overlay on video capture */
} adf_lang_capture_cfg_t;

typedef adf_lang_capture_cfg_t adf_lang_recorder_cfg_t;

/**
 * @brief  Display a finite number of live camera frames on the board LCD
 *
 *         Requires camera capture and video playback. Blocks until completion or a frame error.
 *
 * @param[in]  frames  Number of frames to display, greater than zero
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Zero frames requested
 *       - ESP_ERR_NO_MEM       Insufficient memory or no free resource slot
 *       - ESP_ERR_TIMEOUT      Timed out waiting for a camera frame
 *       - ESP_FAIL             Display or frame transfer failed
 *       - Others               Error propagated from the camera or display service
 */
esp_err_t adf_lang_camera_preview(uint16_t frames);

/**
 * @brief  Create a capture service and acquire its configured board devices
 *
 * @note  The caller owns the handle on success. Serialize lifecycle calls and release it with
 *         adf_lang_capture_destroy(). The runtime retries incomplete rollback internally.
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
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_create(const adf_lang_capture_cfg_t *cfg, adf_lang_capture_handle_t *out);

/**
 * @brief  Destroy the capture and release its device leases
 *
 * @note  Waits for active calls to finish. If a device release fails after service teardown, the handle
 *         can only be used to retry destruction.
 *
 * @param[in]  handle  Capture handle, invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing capture handle
 *       - ESP_ERR_INVALID_STATE  Another destroy call is already active
 *       - ESP_ERR_TIMEOUT        Shutdown timed out, retain the object for retry
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_destroy(adf_lang_capture_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(capture);

/**
 * @brief  Destroy a capture handle after its reader task was deleted
 *
 *         Soft-reset path only. Clears a stuck `active_calls` count left by a
 *         MicroPython thread that `mp_thread_deinit()` already deleted, then
 *         runs the normal destroy sequence.
 *
 * @param[in]  handle  Capture handle, invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 Handle destroyed
 *       - ESP_ERR_INVALID_ARG    Missing handle
 *       - ESP_ERR_INVALID_STATE  Teardown cannot complete yet
 *       - Others                 Error from adf_lang_capture_destroy(), retry without freeing the handle
 */
esp_err_t adf_lang_capture_destroy_abandoned(adf_lang_capture_handle_t handle);

/**
 * @brief  Start capture, deferring file-only input until recording is armed
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  Service already started or lifecycle transition in progress
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_start(adf_lang_capture_handle_t handle);

/**
 * @brief  Stop capture and finish any active recording
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing or closing capture handle
 *       - Others               Error propagated from the capture service
 */
esp_err_t adf_lang_capture_stop(adf_lang_capture_handle_t handle);

/**
 * @brief  Stop a recording or stop idle capture for a language binding
 *
 *         @internal
 * @param[in]   handle         Recorder handle
 * @param[out]  was_recording  Optional flag for selecting the binding's error message
 *
 * @return
 *       - ESP_OK               Stopped or completed by the recording timer
 *       - ESP_ERR_INVALID_ARG  Invalid capture handle
 *       - Others               Native stop failure
 */
esp_err_t adf_lang_capture_stop_active(adf_lang_capture_handle_t handle, bool *was_recording);

/**
 * @brief  Start recording to a file-backed container
 *
 * @note  Use a supported container extension. A non-NULL out_op transfers the operation ID to the caller. Release it
 *         with adf_lang_op_release() even if a wait times out.
 *
 * @param[in]   handle       Capture handle
 * @param[in]   path         File path including the container extension
 * @param[in]   duration_ms  Auto-stop delay in ms, 0 uses max_duration_ms (0 there disables auto-stop)
 * @param[out]  out_op       Optional retained ID, set to ADF_LANG_OP_INVALID on failure
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing handle, or missing or empty path
 *       - ESP_ERR_INVALID_SIZE   URL or path including its terminator exceeds ADF_LANG_EVENT_TEXT_LEN
 *       - ESP_ERR_INVALID_STATE  A recording is already active or the service cannot start
 *       - ESP_ERR_NOT_SUPPORTED  File extension is incompatible with the recording format
 *       - ESP_ERR_NO_MEM         No operation slot or insufficient memory
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_record_start_op(adf_lang_capture_handle_t handle,
                                           const char *path,
                                           uint32_t duration_ms,
                                           adf_lang_op_id_t *out_op);

/**
 * @brief  Start a recording using the configured maximum duration
 *
 * @note  Use a supported container extension. The capture service manages the operation ID.
 *
 * @param[in]  handle  Capture handle
 * @param[in]  path    File path including the container extension
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing handle, or missing or empty path
 *       - ESP_ERR_INVALID_SIZE   URL or path including its terminator exceeds ADF_LANG_EVENT_TEXT_LEN
 *       - ESP_ERR_NO_MEM         No operation slot or insufficient memory
 *       - ESP_ERR_INVALID_STATE  A recording is already active or the service cannot start
 *       - ESP_ERR_NOT_SUPPORTED  File extension is incompatible with the recording format
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_record_start(adf_lang_capture_handle_t handle, const char *path);

/**
 * @brief  Pause recording on the primary stream
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  No active recording to pause
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_record_pause(adf_lang_capture_handle_t handle);

/**
 * @brief  Resume a paused recording, respecting explicitly disabled streams
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  No paused recording to resume
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_record_resume(adf_lang_capture_handle_t handle);

/**
 * @brief  Stop the current recording and finalize its container
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing or closing capture handle
 *       - Others               Error propagated from the capture service
 */
esp_err_t adf_lang_capture_record_stop(adf_lang_capture_handle_t handle);

/**
 * @brief  Query the current file size or the last completed recording size
 *
 * @param[in]   handle    Capture handle
 * @param[out]  out_size  Receives the size in bytes
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle or missing output
 *       - ESP_ERR_NOT_FOUND    No recorded file is available
 */
esp_err_t adf_lang_capture_get_record_size(adf_lang_capture_handle_t handle, uint32_t *out_size);

/**
 * @brief  Query storage metadata for the most recent recording
 *
 * @param[in]   handle    Capture handle
 * @param[out]  out_info  Receives a snapshot of the requested metadata
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle or missing output
 *       - ESP_ERR_NOT_FOUND    No recorded file is available
 */
esp_err_t adf_lang_capture_get_last_file_info(adf_lang_capture_handle_t handle,
                                              adf_lang_capture_file_info_t *out_info);

/**
 * @brief  Read the recording state
 *
 * @param[in]   handle     Capture handle
 * @param[out]  out_state  Receives the current state
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle or missing output
 */
esp_err_t adf_lang_capture_get_state(adf_lang_capture_handle_t handle, adf_lang_recorder_state_t *out_state);

/**
 * @brief  Set microphone input gain
 *
 * @param[in]  handle   Capture handle
 * @param[in]  gain_db  Microphone gain in dB, from 0 to 60
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid handle or gain outside 0 to 60 dB
 */
esp_err_t adf_lang_capture_set_gain(adf_lang_capture_handle_t handle, float gain_db);

/**
 * @brief  Read the most recent PCM level measurement
 *
 * @param[in]   handle     Capture handle
 * @param[out]  out_level  Receives the latest measured audio level
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable handle or missing output
 */
esp_err_t adf_lang_capture_get_level(adf_lang_capture_handle_t handle, adf_lang_capture_pcm_level_t *out_level);

/**
 * @brief  Enable or disable an output stream
 *
 * @param[in]  handle  Capture handle
 * @param[in]  stream  Zero-based stream index
 * @param[in]  enable  True to enable, false to disable
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Unavailable capture or invalid stream
 *       - Others               Error propagated from the capture service
 */
esp_err_t adf_lang_capture_enable_stream(adf_lang_capture_handle_t handle, uint16_t stream, bool enable);

/**
 * @brief  Request a single capture on a running stream
 *
 * @param[in]  handle  Capture handle
 * @param[in]  stream  Zero-based stream index
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable capture or invalid stream
 *       - ESP_ERR_INVALID_STATE  Capture has not started
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_one_shot(adf_lang_capture_handle_t handle, uint16_t stream);

/**
 * @brief  Read one PCM frame into a caller-provided buffer
 *
 * @note  Start PCM capture with link_output enabled first. The caller owns the buffer. A read can block for the
 *         requested timeout.
 *
 * @param[in]   handle      Capture handle
 * @param[out]  buf         Caller-owned destination buffer
 * @param[in]   buf_size    Capacity in bytes
 * @param[out]  out_bytes   Optional byte count, cleared before reading
 * @param[in]   timeout_ms  Wait in milliseconds, 0 to poll or ADF_LANG_WAIT_FOREVER to block
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable capture or invalid PCM buffer
 *       - ESP_ERR_INVALID_STATE  Capture has not started or link_output is disabled
 *       - ESP_ERR_NOT_SUPPORTED  The configured audio format is not PCM
 *       - ESP_ERR_TIMEOUT        No frame arrived within the requested timeout
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_read_pcm(adf_lang_capture_handle_t handle,
                                    void *buf,
                                    size_t buf_size,
                                    size_t *out_bytes,
                                    uint32_t timeout_ms);

/**
 * @brief  Read one video frame into a caller-provided buffer
 *
 * @note  Enable video and start capture first. The caller owns the buffer. A read can block for the requested
 *         timeout.
 *
 * @param[in]   handle      Capture handle
 * @param[out]  buf         Caller-owned destination buffer
 * @param[in]   buf_size    Capacity in bytes
 * @param[out]  out_bytes   Optional byte count, cleared before reading
 * @param[out]  out_pts_ms  Optional presentation timestamp in milliseconds, cleared before reading
 * @param[in]   timeout_ms  Wait in milliseconds, 0 to poll or ADF_LANG_WAIT_FOREVER to block
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable capture or invalid frame buffer
 *       - ESP_ERR_INVALID_STATE  Capture has not started
 *       - ESP_ERR_NOT_SUPPORTED  Video capture is disabled
 *       - ESP_ERR_TIMEOUT        No frame arrived within the requested timeout
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_read_video(adf_lang_capture_handle_t handle,
                                      void *buf,
                                      size_t buf_size,
                                      size_t *out_bytes,
                                      uint32_t *out_pts_ms,
                                      uint32_t timeout_ms);

/**
 * @brief  Query the active camera dimensions and frame rate
 *
 * @param[in]   handle      Capture handle
 * @param[out]  out_width   Optional frame width in pixels
 * @param[out]  out_height  Optional frame height in pixels
 * @param[out]  out_fps     Optional frame rate in frames per second
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Unavailable handle or missing output
 *       - ESP_ERR_NOT_SUPPORTED  Video capture is disabled
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_get_camera_format(adf_lang_capture_handle_t handle,
                                             uint16_t *out_width,
                                             uint16_t *out_height,
                                             uint8_t *out_fps);

/**
 * @brief  Enable or disable redraw for the configured video overlay
 *
 * @param[in]  handle  Capture handle
 * @param[in]  enable  True to enable, false to disable
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_NOT_SUPPORTED  The requested feature is unavailable in this configuration
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_set_overlay_redraw(adf_lang_capture_handle_t handle, bool enable);

/**
 * @brief  Request a wake transition on a running voice pipeline
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  The operation is not valid in the current service state
 *       - ESP_ERR_NOT_SUPPORTED  Voice processing is disabled
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_trigger_wakeup(adf_lang_capture_handle_t handle);

/**
 * @brief  Request a sleep transition on a running voice pipeline
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  The operation is not valid in the current service state
 *       - ESP_ERR_NOT_SUPPORTED  Voice processing is disabled
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_trigger_sleep(adf_lang_capture_handle_t handle);

/**
 * @brief  Control automatic sleep on a running voice pipeline
 *
 * @param[in]  handle  Capture handle
 * @param[in]  enable  True to enable, false to disable
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or closing capture handle
 *       - ESP_ERR_INVALID_STATE  The operation is not valid in the current service state
 *       - ESP_ERR_NOT_SUPPORTED  Voice processing is disabled
 *       - Others                 Error propagated from the capture service
 */
esp_err_t adf_lang_capture_keep_awake(adf_lang_capture_handle_t handle, bool enable);

/**
 * @brief  Read the current recording operation ID without acquiring ownership
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - Operation  Current ID, or ADF_LANG_OP_INVALID if unavailable
 */
adf_lang_op_id_t adf_lang_capture_get_current_op(adf_lang_capture_handle_t handle);

/**
 * @brief  Read the instance generation used to identify capture events
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_capture_get_instance_gen(adf_lang_capture_handle_t handle);

/**
 * @brief  Borrow the capture media node for linking
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - Pointer  Borrowed node valid until teardown, or NULL for a missing or closing handle
 */
adf_lang_node_handle_t adf_lang_capture_node(adf_lang_capture_handle_t handle);

/**
 * @brief  Borrow the underlying capture service
 *
 * @param[in]  handle  Capture handle
 *
 * @return
 *       - Pointer  Borrowed service pointer valid until teardown, or NULL if unavailable
 */
void *adf_lang_capture_native(adf_lang_capture_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
