/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifndef __cplusplus
#error "ADFRecorder.h is a C++ header"
#endif  /* __cplusplus */

#include "AdfObject.h"
#include "adf_lang_capture.h"

/**
 * @brief  Default-initialized Arduino recorder and capture configuration
 */
struct ADFRecorderCfg : adf_lang_recorder_cfg_t {
    ADFRecorderCfg()
        : adf_lang_recorder_cfg_t  ADF_LANG_RECORDER_CFG_DEFAULT()
    {
    }
    ADFRecorderCfg(const adf_lang_recorder_cfg_t &cfg)
        : adf_lang_recorder_cfg_t(cfg)
    {
    }
};

using ADFCaptureCfg = ADFRecorderCfg;

/** @brief  Shared microphone stream for recording and voice processing. */
class AdfCaptureStream : public AdfService<adf_lang_capture_handle_t, adf_lang_capture_destroy,
                                           adf_lang_capture_defer_destroy, adf_lang_capture_get_instance_gen> {
public:
    /**
     * @brief  Start the recorder
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  start()
    {
        return check(adf_lang_capture_start(handle_));
    }

    /**
     * @brief  Read PCM samples from a started capture with link output enabled
     *
     * @param[out]  buffer      Caller-owned destination
     * @param[in]   size        Buffer capacity in bytes
     * @param[in]   timeout_ms  Wait in milliseconds, or ADF_LANG_WAIT_FOREVER
     *
     * @return
     *       - size_t  Bytes copied, or zero if no data was read. Check lastError() for failures
     */
    size_t read(void *buffer, size_t size, uint32_t timeout_ms = 100)
    {
        size_t bytes = 0;
        last_ = adf_lang_capture_read_pcm(handle_, buffer, size, &bytes, timeout_ms);
        return bytes;
    }

    /**
     * @brief  Read the latest signal levels
     *
     * @param[out]  out_level  Receives the signal levels
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool level(adf_lang_capture_pcm_level_t &out_level)
    {
        return check(adf_lang_capture_get_level(handle_, &out_level));
    }

    /**
     * @brief  Get the endpoint used by ADF.link()
     *
     * @return
     *       - Pointer  Borrowed endpoint or nullptr when unavailable or closing
     */
    adf_lang_node_handle_t node() const
    {
        return adf_lang_capture_node(handle_);
    }

protected:
    bool openCapture(const adf_lang_capture_cfg_t &cfg, bool start_service)
    {
        if (handle_) {
            return check(ESP_ERR_INVALID_STATE);
        }
        if (!check(adf_lang_capture_create(&cfg, &handle_))) {
            return false;
        }
        if (start_service && !start()) {
            return rollbackBegin(*this);
        }
        return true;
    }
};

/**
 * @brief  Arduino Recorder / Capture object
 *
 *         Default constructor does not touch hardware. Call begin() to acquire
 *         board ADC / SD resources, then start(uri, durationMs, &op) to record
 *         16 kHz / mono / 16-bit PCM WAV.
 */
class AdfRecorder : public AdfCaptureStream {
public:
    using AdfCaptureStream::start;

    /**
     * @brief  Create a recorder and optionally start capture
     *
     * @param[in]  cfg            Service configuration
     * @param[in]  start_service  Start capture immediately after creation
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(const adf_lang_recorder_cfg_t &cfg, bool  start_service = false)
    {
        return openCapture(cfg, start_service);
    }

    /**
     * @brief  Create a recorder and optionally start capture
     *
     * @param[in]  start_service  Start capture immediately after creation
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool begin(bool start_service = false)
    {
        adf_lang_recorder_cfg_t cfg = ADF_LANG_RECORDER_CFG_DEFAULT();
        return begin(cfg, start_service);
    }

    /**
     * @brief  Begin a file recording
     *
     * @param[in]   uri          Destination file path
     * @param[in]   duration_ms  Recording length in milliseconds, zero uses the configured limit
     * @param[out]  out_op       Optional operation ID to release with ADF.releaseOp() even after timeout
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start(const char *uri, uint32_t duration_ms = 0, adf_lang_op_id_t *out_op = nullptr)
    {
        return check(adf_lang_capture_record_start_op(handle_, uri, duration_ms, out_op));
    }

    /**
     * @brief  Begin a file recording
     *
     * @param[in]   uri     Destination file path
     * @param[in]   cfg     Settings for first use, only the duration limit is used if already open
     * @param[out]  out_op  Optional operation ID to release with ADF.releaseOp() even after timeout
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start(const char *uri, const adf_lang_recorder_cfg_t &cfg, adf_lang_op_id_t *out_op = nullptr)
    {
        if (handle_ == nullptr && !begin(cfg, false)) {
            return false;
        }
        return check(adf_lang_capture_record_start_op(handle_, uri, cfg.max_duration_ms, out_op));
    }

    /**
     * @brief  Finish an active recording or stop the capture service if idle
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool stop()
    {
        if (handle_ == nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        return check(adf_lang_capture_stop_active(handle_, nullptr));
    }

    /**
     * @brief  Begin writing a recording with the current capture configuration
     *
     * @param[in]   path         File path
     * @param[in]   duration_ms  Recording length in milliseconds, zero uses the configured limit
     * @param[out]  out_op       Optional operation ID to release with ADF.releaseOp() even after timeout
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool recordStart(const char *path, uint32_t duration_ms = 0, adf_lang_op_id_t *out_op = nullptr)
    {
        return check(adf_lang_capture_record_start_op(handle_, path, duration_ms, out_op));
    }

    /**
     * @brief  Record for a fixed duration and wait for file finalization
     *
     * @note  On first use this opens a default 16 kHz mono WAV recorder and closes it before returning.
     *
     * @param[in]  path         File path
     * @param[in]  duration_ms  Positive recording duration in milliseconds
     * @param[in]  timeout_ms   Wait in milliseconds, or ADF_LANG_WAIT_FOREVER
     *
     * @return
     *       - true  If recording completed successfully and cleanup succeeded
     */
    bool recordAndWait(const char *path, uint32_t duration_ms, uint32_t timeout_ms = ADF_LANG_WAIT_FOREVER)
    {
        if (path == nullptr || *path == '\0' || duration_ms == 0) {
            return check(ESP_ERR_INVALID_ARG);
        }
        const bool owned = handle_ == nullptr;
        if (owned && !begin()) {
            return false;
        }
        adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
        esp_err_t err;
        if (recordStart(path, duration_ms, &op)) {
            err = adf_lang_arduino_detail::wait_media(op, timeout_ms);
        } else {
            err = last_;
        }
        return (!owned || end()) && check(err);
    }

    /**
     * @brief  Pause the current recording
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool pause()
    {
        return check(adf_lang_capture_record_pause(handle_));
    }

    /**
     * @brief  Resume the current recording
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool resume()
    {
        return check(adf_lang_capture_record_resume(handle_));
    }

    /**
     * @brief  Finish writing the current file
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool recordStop()
    {
        return check(adf_lang_capture_record_stop(handle_));
    }

    /**
     * @brief  Read the number of recorded bytes
     *
     * @return
     *       - Bytes  Recorded bytes, or zero on failure
     */
    uint32_t recordSize()
    {
        uint32_t size = 0;
        (void)check(adf_lang_capture_get_record_size(handle_, &size));
        return size;
    }

    /**
     * @brief  Read metadata for the most recent recorded file
     *
     * @param[out]  out_info  Receives metadata for the last file
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool lastFileInfo(adf_lang_capture_file_info_t &out_info)
    {
        return check(adf_lang_capture_get_last_file_info(handle_, &out_info));
    }

    /**
     * @brief  Query the current state
     *
     * @return
     *       - State  Recorder state or ADF_LANG_RECORDER_STATE_ERROR on failure
     */
    adf_lang_recorder_state_t state()
    {
        adf_lang_recorder_state_t st = ADF_LANG_RECORDER_STATE_ERROR;
        (void)check(adf_lang_capture_get_state(handle_, &st));
        return st;
    }

    /**
     * @brief  Adjust microphone gain
     *
     * @param[in]  gain_db  Microphone gain in dB
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setGain(float gain_db)
    {
        return check(adf_lang_capture_set_gain(handle_, gain_db));
    }

    /**
     * @brief  Enable or disable an output stream
     *
     * @param[in]  stream  Zero-based stream index
     * @param[in]  enable  True to enable, false to disable
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool enableStream(uint16_t stream, bool enable)
    {
        return check(adf_lang_capture_enable_stream(handle_, stream, enable));
    }

    /**
     * @brief  Request one frame from a capture stream
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool oneShot(uint16_t stream = 0)
    {
        return check(adf_lang_capture_one_shot(handle_, stream));
    }

    /**
     * @brief  Read one video frame from a started video capture
     *
     * @param[out]  buffer      Caller-owned destination
     * @param[in]   size        Buffer capacity in bytes
     * @param[out]  out_pts_ms  Optional destination for the presentation timestamp in milliseconds
     * @param[in]   timeout_ms  Wait in milliseconds, or ADF_LANG_WAIT_FOREVER
     *
     * @return
     *       - size_t  Bytes copied, or zero if no data was read. Check lastError() for failures
     */
    size_t readVideo(void *buffer, size_t size, uint32_t *out_pts_ms = nullptr, uint32_t timeout_ms = 200)
    {
        size_t bytes_read = 0;
        (void)check(adf_lang_capture_read_video(handle_, buffer, size, &bytes_read, out_pts_ms, timeout_ms));
        return bytes_read;
    }

    /**
     * @brief  Query the active camera format
     *
     * @param[out]  out_width   Receives the width in pixels
     * @param[out]  out_height  Receives the height in pixels
     * @param[out]  out_fps     Receives the frame rate in frames per second
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool cameraFormat(uint16_t &out_width, uint16_t &out_height, uint8_t &out_fps)
    {
        return check(adf_lang_capture_get_camera_format(handle_, &out_width, &out_height, &out_fps));
    }

    /**
     * @brief  Toggle overlay redraw
     *
     * @param[in]  enable  True to enable, false to disable
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setOverlayRedraw(bool enable)
    {
        return check(adf_lang_capture_set_overlay_redraw(handle_, enable));
    }

    /**
     * @brief  Wait for an operation to reach a terminal state
     *
     * @note  Inspect the result state and error. Release the ID with ADF.releaseOp() even after timeout.
     *
     * @param[in]   op          Retained operation ID
     * @param[in]   timeout_ms  Wait in milliseconds, or ADF_LANG_WAIT_FOREVER
     * @param[out]  out_result  Optional destination for the terminal state and error
     *
     * @return
     *       - true   For any terminal result, including failure or cancellation
     *       - false  On timeout or wait error
     */
    bool waitFinished(adf_lang_op_id_t op, uint32_t timeout_ms = ADF_LANG_WAIT_FOREVER,
                      adf_lang_op_result_t *out_result = nullptr)
    {
        return check(adf_lang_op_wait(op, timeout_ms, out_result));
    }
};

using AdfCapture  = AdfRecorder;
using ADFRecorder = AdfRecorder;

/**
 * @brief  Arduino Voice / AI Audio object (Wake word, VAD, DOA, AEC, NS)
 */
class AdfVoice : public AdfCaptureStream {
public:
    /**
     * @brief  Configure microphone processing and optionally start listening
     *
     * @param[in]  ai_features    Capture feature mask, zero selects VAD
     * @param[in]  sample_rate    Audio sample rate in Hz
     * @param[in]  link_output    Enable processed PCM output for reading or linking
     * @param[in]  mic_gain_db    Microphone gain in dB, -1 for the board default or 0 to 60
     * @param[in]  start_service  Start capture immediately after creation
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(uint32_t  ai_features = ADF_LANG_CAPTURE_AI_VAD | ADF_LANG_CAPTURE_AI_WAKENET,
                uint32_t  sample_rate = 16000,
                bool  link_output     = false,
                float  mic_gain_db    = 36.0f,
                bool  start_service   = true)
    {
        adf_lang_capture_cfg_t  cfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
        cfg.ai_features = ai_features != 0 ? ai_features : ADF_LANG_CAPTURE_AI_VAD;
        cfg.sample_rate = sample_rate;
        cfg.link_output = link_output;
        cfg.open_sdcard = false;
        cfg.mic_gain_db = mic_gain_db;
        return openCapture(cfg, start_service);
    }

    /**
     * @brief  Stop the voice processor
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool stop()
    {
        return check(adf_lang_capture_stop(handle_));
    }

    /**
     * @brief  Request a wakeup without the wake word
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool triggerWakeup()
    {
        return check(adf_lang_capture_trigger_wakeup(handle_));
    }

    /**
     * @brief  Return the voice processor to sleep
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool triggerSleep()
    {
        return check(adf_lang_capture_trigger_sleep(handle_));
    }

    /**
     * @brief  Control automatic return to sleep
     *
     * @param[in]  enable  True to enable, false to disable
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool keepAwake(bool enable)
    {
        return check(adf_lang_capture_keep_awake(handle_, enable));
    }
};

using ADFVoice = AdfVoice;
