/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifndef __cplusplus
#error "ESPADF.h is the Arduino C++ interface; C code includes adf_lang.h"
#endif  /* __cplusplus */

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_log.h>
#endif  /* ARDUINO */

#include "esp_board_manager.h"
#include "adf_lang.h"
#include "ADFPlayer.h"
#include "ADFRecorder.h"

/**
 * @brief  Global ADF runtime and board controller (`ADF.begin()`, `ADF.poll()`, `ADF.end()`)
 */
class EspAdfRuntime {
public:
#ifdef  ARDUINO
    /**
     * @brief  Set the global log threshold within the firmware build limits
     *
     * @param[in]  enabled  True for informational logging, false for warnings and errors
     */
    void  setVerbose(bool  enabled)
    {
        esp_log_level_set("*", enabled ? ESP_LOG_INFO : ESP_LOG_WARN);
    }
#endif  /* ARDUINO */

    /**
     * @brief  Initialize the shared event inbox if needed
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool begin()
    {
        return check(adf_lang_event_ensure_init());
    }

    /**
     * @brief  Release the shared inbox after closing all services
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool end()
    {
#if CONFIG_ADF_LANG_BUTTON
        if (!onButton(nullptr)) {
            return false;
        }
#endif  /* CONFIG_ADF_LANG_BUTTON */
        return check(adf_lang_event_deinit());
    }

    /**
     * @brief  Dispatch queued events to registered callbacks on the calling thread
     *
     * @param[in]  max_events  Maximum events to process, zero selects the runtime default
     * @param[in]  budget_ms   Milliseconds checked between events, zero disables the time limit
     *
     * @return
     *       - Count  Number of events processed, including events without a registered callback
     */
    uint32_t poll(uint32_t max_events = 8, uint32_t budget_ms = 10)
    {
        uint32_t processed = 0;
        last_ = adf_lang_event_dispatch(max_events, budget_ms, &processed);
        return processed;
    }

    /**
     * @brief  Pop a single event without invoking callbacks
     *
     * @param[out]  event    Receives the next event on success
     * @param[in]   wait_ms  Wait in milliseconds, zero for a nonblocking poll
     *
     * @return
     *       - true   If an event was copied
     *       - false  On timeout or error
     */
    bool poll(adf_lang_event_t &event, uint32_t wait_ms)
    {
        return check(adf_lang_event_poll(&event, wait_ms));
    }

    /**
     * @brief  Read queue depth, delivery counters and operation usage
     *
     * @param[out]  out  Receives event statistics
     *
     * @return
     *       - true   Statistics available
     *       - false  Check lastError()
     */
    bool eventStats(adf_lang_event_stats_t &out)
    {
        return check(adf_lang_event_get_stats(&out));
    }

    /**
     * @brief  Reset event counters without discarding pending events
     */
    void resetEventStats()
    {
        adf_lang_event_reset_stats();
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

    /**
     * @brief  Release the retained result without cancelling the operation
     *
     * @param[in]  op  Retained operation ID
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool releaseOp(adf_lang_op_id_t op)
    {
        return check(adf_lang_op_release(op));
    }

    /**
     * @brief  Read the board and firmware identity selected at build time
     *
     * @return
     *       - Reference  Reference to immutable firmware data valid for the program lifetime
     */
    const adf_lang_build_info_t &boardInfo() const  {  return *adf_lang_board_build_info();  }

    /**
     * @brief  Check a configured device or peripheral name without opening it
     *
     * @param[in]  name  Board Manager name, such as "audio_dac"
     *
     * @return
     *       - true   Name found in the board configuration
     *       - false  Invalid or unknown name, or configuration unavailable
     */
    bool hasDevice(const char *name) const
    {
        return name && *name && esp_board_manager_check_name(name);
    }

    /**
     * @brief  Show live camera frames on the board LCD and close the preview
     *
     * @note  This call blocks until preview finishes or a device operation fails.
     *
     * @param[in]  frames  Positive number of frames to display before returning
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool cameraPreview(uint16_t frames = 100)
    {
        return check(adf_lang_camera_preview(frames));
    }

    /**
     * @brief  Change the board DAC volume
     *
     * @param[in]  volume  Volume in percent from 0 to 100
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setMasterVolume(uint8_t volume)
    {
        return check(adf_lang_board_set_dac_volume(volume));
    }

    /**
     * @brief  Read the DAC volume, or the last known value when unavailable
     *
     * @return
     *       - Percent  Volume in percent, or zero on failure
     */
    uint8_t masterVolume()
    {
        uint8_t vol = 0;
        last_ = adf_lang_board_get_dac_volume(&vol);
        return vol;
    }

    /**
     * @brief  Connect a source output to a sink input
     *
     * @param[in]  src          Source node
     * @param[in]  src_stream   Output stream index
     * @param[in]  sink         Destination node
     * @param[in]  sink_stream  Input stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool link(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink, uint16_t sink_stream)
    {
        return check(adf_lang_media_link(src, src_stream, sink, sink_stream));
    }

    /**
     * @brief  Remove the specified media connection
     *
     * @param[in]  src          Source node
     * @param[in]  src_stream   Output stream index
     * @param[in]  sink         Destination node
     * @param[in]  sink_stream  Input stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool unlink(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink, uint16_t sink_stream)
    {
        return check(adf_lang_media_unlink(src, src_stream, sink, sink_stream));
    }

    /**
     * @brief  Acquire a shared board device reference
     *
     * @param[in]  name  Board manager device name
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool openDevice(const char *name)
    {
        return check(adf_lang_board_open(name));
    }

    /**
     * @brief  Release a reference acquired by openDevice()
     *
     * @param[in]  name  Board manager device name
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool closeDevice(const char *name)
    {
        return check(adf_lang_board_close(name));
    }

    /**
     * @brief  Declare whether an external application manages a board device
     *
     * @param[in]  name      Board manager device name
     * @param[in]  borrowed  True if the device is already managed outside ADF
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool markBorrowed(const char *name, bool borrowed = true)
    {
        return check(adf_lang_board_mark_borrowed(name, borrowed));
    }

    /**
     * @brief  Read the most recently stored status
     *
     * @return
     *       - esp_err_t  Stored ESP-IDF error code, initially ESP_OK
     */
    esp_err_t lastError() const
    {
        return last_;
    }

    /**
     * @brief  Link two media objects directly
     *
     * @param[in]  src          Producer
     * @param[in]  sink         Consumer
     * @param[in]  src_stream   Output stream
     * @param[in]  sink_stream  Input stream
     *
     * @return
     *       - true   Connected
     *       - false  See lastError()
     */
    template <class Source, class Sink>
    bool link(Source &src, Sink &sink, uint16_t src_stream = 0, uint16_t sink_stream = 0)
    {
        return link(src.node(), src_stream, sink.node(), sink_stream);
    }

    /**
     * @brief  Disconnect two media objects
     *
     * @param[in]  src          Producer
     * @param[in]  sink         Consumer
     * @param[in]  src_stream   Output stream
     * @param[in]  sink_stream  Input stream
     *
     * @return
     *       - true   Disconnected
     *       - false  The connection is unchanged
     */
    template <class Source, class Sink>
    bool unlink(Source &src, Sink &sink, uint16_t src_stream = 0, uint16_t sink_stream = 0)
    {
        return unlink(src.node(), src_stream, sink.node(), sink_stream);
    }

#if CONFIG_ADF_LANG_BUTTON
    /**
     * @brief  Replace the board button listener dispatched by poll()
     *
     * @param[in]  cb        Callback or nullptr to unregister
     * @param[in]  events    Event mask or zero for the board defaults
     * @param[in]  user_ctx  Borrowed callback context
     *
     * @return
     *       - true   Listener updated
     *       - false  Check lastError() and retry teardown before registering again
     */
    bool onButton(adf_lang_event_cb_t cb, uint32_t events = 0, void *user_ctx = nullptr)
    {
        if (buttons_) {
            if (!check(adf_lang_button_destroy(buttons_))) {
                return false;
            }
            buttons_ = nullptr;
        }
        if (!cb) {
            return check(ESP_OK);
        }
        adf_lang_button_cfg_t cfg = ADF_LANG_BUTTON_CFG_DEFAULT();
        cfg.events = events;
        last_ = adf_lang_button_create(&cfg, &buttons_);
        if (last_ == ESP_OK) {
            last_ = adf_lang_button_start(buttons_);
        }
        if (last_ == ESP_OK) {
            last_ = adf_lang_event_set_callback(buttons_, adf_lang_button_get_instance_gen(buttons_), cb, user_ctx);
        }
        if (last_ != ESP_OK && buttons_ && adf_lang_button_destroy(buttons_) == ESP_OK) {
            buttons_ = nullptr;
        }
        return last_ == ESP_OK;
    }
#endif  /* CONFIG_ADF_LANG_BUTTON */

private:
    bool check(esp_err_t err)
    {
        last_ = err;
        return err == ESP_OK;
    }

#if CONFIG_ADF_LANG_BUTTON
    inline static adf_lang_button_handle_t buttons_ = nullptr;
#endif  /* CONFIG_ADF_LANG_BUTTON */
    esp_err_t last_ = ESP_OK;
};

inline EspAdfRuntime ADF;

namespace Adf {

/**
 * @brief  Initialize the shared event inbox if needed
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool begin()
{
    return ADF.begin();
}

/**
 * @brief  Release the shared inbox after closing all services
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool end()
{
    return ADF.end();
}

/**
 * @brief  Pop a single event without invoking callbacks
 *
 * @param[out]  event    Receives the next event on success
 * @param[in]   wait_ms  Wait in milliseconds, zero for a nonblocking poll
 *
 * @return
 *       - true   If an event was copied
 *       - false  On timeout or error
 */
inline bool poll(adf_lang_event_t &event, uint32_t wait_ms = 0)
{
    return adf_lang_event_poll(&event, wait_ms) == ESP_OK;
}

/**
 * @brief  Dispatch queued events to registered callbacks on the calling thread
 *
 * @param[in]  max_events  Maximum events to process, zero selects the runtime default
 * @param[in]  budget_ms   Milliseconds checked between events, zero disables the time limit
 *
 * @return
 *       - Count  Number of events processed, including events without a registered callback
 */
inline uint32_t dispatch(uint32_t max_events = 8, uint32_t budget_ms = 10)
{
    return ADF.poll(max_events, budget_ms);
}

/**
 * @brief  Connect a source output to a sink input
 *
 * @param[in]  src          Source node
 * @param[in]  src_stream   Output stream index
 * @param[in]  sink         Destination node
 * @param[in]  sink_stream  Input stream index
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool link(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink, uint16_t sink_stream)
{
    return adf_lang_media_link(src, src_stream, sink, sink_stream) == ESP_OK;
}

/**
 * @brief  Remove the specified media connection
 *
 * @param[in]  src          Source node
 * @param[in]  src_stream   Output stream index
 * @param[in]  sink         Destination node
 * @param[in]  sink_stream  Input stream index
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool unlink(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink, uint16_t sink_stream)
{
    return adf_lang_media_unlink(src, src_stream, sink, sink_stream) == ESP_OK;
}

/**
 * @brief  Acquire a shared board device reference
 *
 * @param[in]  name  Board manager device name
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool openDevice(const char *name)
{
    return adf_lang_board_open(name) == ESP_OK;
}

/**
 * @brief  Release a reference acquired by openDevice()
 *
 * @param[in]  name  Board manager device name
 *
 * @return
 *       - true   On success
 *       - false  On failure
 */
inline bool closeDevice(const char *name)
{
    return adf_lang_board_close(name) == ESP_OK;
}

#ifdef ARDUINO
/**
 * @brief  Copy the current SD mount point
 *
 * @return
 *       - String  Mount point or an empty string if unavailable
 */
inline String sdcardPath()
{
    char buf[32];
    return adf_lang_board_get_mount_point(buf, sizeof(buf)) == ESP_OK ? String(buf) : String();
}
#endif  /* ARDUINO */

}  // namespace Adf

#ifdef ARDUINO
/* Explicit end() retains ownership on failure. Scope exit hands cleanup to the runtime. */

/** @brief  Common controls for native media endpoints. */
class AdfEndpoint : public AdfService<adf_lang_stream_handle_t, adf_lang_stream_destroy,
                                      adf_lang_stream_defer_destroy, adf_lang_stream_get_instance_gen> {
public:
    /**
     * @brief  Stop the media service
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  stop()  {  return check(adf_lang_stream_stop(handle_));  }

    /**
     * @brief  Get the endpoint used by ADF.link()
     *
     * @return
     *       - Pointer  Borrowed endpoint or nullptr when unavailable or closing
     */
    adf_lang_node_handle_t node() const  {  return adf_lang_stream_node(handle_);  }
};

/** @brief  Common URL controls for RTSP and RTMP. */
class AdfStream : public AdfEndpoint {
public:
    /**
     * @brief  Set the URL for the next start
     *
     * @param[in]  url  Media URL
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  setUrl(const char *url)  {  return check(adf_lang_stream_set_url(handle_, url));  }

    /**
     * @brief  Start the streaming service
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start()  {  return check(adf_lang_stream_start(handle_));  }
};

#if CONFIG_ADF_LANG_AGENT
/**
 * @brief  Default-initialized Arduino voice agent configuration
 */
struct ADFAgentCfg : adf_lang_agent_cfg_t {
    ADFAgentCfg()
        : adf_lang_agent_cfg_t {}
    {
    }
    ADFAgentCfg(const adf_lang_agent_cfg_t &cfg)
        : adf_lang_agent_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Voice agent with optional text and image input
 */
class ADFAgent : public AdfService<adf_lang_agent_handle_t, adf_lang_agent_destroy,
                                   adf_lang_agent_defer_destroy, adf_lang_agent_get_instance_gen> {
public:
    /**
     * @brief  Prepare a local session without opening the microphone stream
     *
     * @param[in]  key        API key for the session
     * @param[in]  workspace  Workspace ID
     * @param[in]  app        Application ID
     * @param[in]  vision     Allow image input through snap()
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(const char *key, const char *workspace, const char *app, bool  vision = false)
    {
        if (handle_) {
            return check(ESP_ERR_INVALID_STATE);
        }
        return check(adf_lang_agent_create(key, workspace, app, vision, &handle_));
    }

    /**
     * @brief  Prepare a configured session
     *
     * @param[in]  cfg  Session options
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool begin(const adf_lang_agent_cfg_t &cfg)
    {
        return check(handle_ ? ESP_ERR_INVALID_STATE : adf_lang_agent_open(&cfg, &handle_));
    }

    /**
     * @brief  Prepare a Xiaozhi session without opening the microphone
     *
     * @param[in]  lite         Use the shared Lite Audio worker
     * @param[in]  volume_tool  Allow the assistant to change speaker volume
     *
     * @return
     *       - true   Session ready for activation
     *       - false  Preparation failed
     */
    bool beginXiaozhi(bool lite = false, bool volume_tool = false)
    {
        adf_lang_agent_cfg_t cfg = {};
        cfg.backend = ADF_LANG_AGENT_XIAOZHI;
        cfg.lite = lite;
        cfg.volume_tool = volume_tool;
        return begin(cfg);
    }

    /**
     * @brief  Check Xiaozhi activation once before start()
     *
     * @param[out]  code  Activation code for a private console
     * @param[in]   size  Buffer capacity including the terminator
     *
     * @return
     *       - true   Ready to start
     *       - false  Retry only if lastError() is ESP_ERR_NOT_FINISHED
     */
    bool activate(char *code, size_t size)
    {
        return check(adf_lang_agent_activate(handle_, code, size));
    }

    /**
     * @brief  Read effective session capabilities
     *
     * @return
     *       - Mask  of ADF_LANG_AGENT_CAP_* bits
     */
    uint32_t capabilities() const  {  return adf_lang_agent_capabilities(handle_);  }

    /**
     * @brief  Read the configured audio format after begin()
     *
     * @param[in]   uplink  True for microphone upload, false for speaker playback
     * @param[out]  out     Receives the format on success
     *
     * @return
     *       - true   Format available
     *       - false  Check lastError()
     */
    bool streamInfo(bool uplink, adf_lang_agent_stream_info_t &out)
    {
        return check(adf_lang_agent_get_stream_info(handle_, uplink, &out));
    }

    /**
     * @brief  Register local session tools
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool registerTools()  {  return check(adf_lang_agent_register_tools(handle_));  }

    /**
     * @brief  Invoke a registered tool
     *
     * @param[in]   name    Tool name
     * @param[in]   args    JSON arguments
     * @param[out]  result  JSON response
     * @param[in]   size    Buffer capacity
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool invokeTool(const char *name, const char *args, char *result, size_t size)
    {
        return check(adf_lang_agent_invoke(handle_, name, args, result, size));
    }

    /**
     * @brief  Send a text question
     *
     * @param[in]  text  Nonempty message
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool sendText(const char *text)
    {
        return command(ADF_LANG_AGENT_TEXT, text);
    }

    /**
     * @brief  Send a backend message
     *
     * @param[in]  text  Nonempty message
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool sendCustomData(const char *text)
    {
        return command(ADF_LANG_AGENT_CUSTOM, text);
    }

    /**
     * @brief  Open the Xiaozhi voice channel
     *
     * @param[in]  phrase  Wake phrase
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool beginVoice(const char *phrase)
    {
        return command(ADF_LANG_AGENT_VOICE, phrase);
    }

    /**
     * @brief  Resume or pause Xiaozhi listening
     *
     * @param[in]  enable  Requested state
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool listen(bool enable)
    {
        return command(ADF_LANG_AGENT_LISTEN, nullptr, enable);
    }

    /**
     * @brief  Close the Xiaozhi audio channel
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool hangup()
    {
        return command(ADF_LANG_AGENT_HANGUP);
    }

    /**
     * @brief  Enable microphone upload
     *
     * @param[in]  enable  Requested state
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool enableUplink(bool enable)
    {
        return command(ADF_LANG_AGENT_UPLINK, nullptr, enable);
    }

    /**
     * @brief  Trigger wake or sleep
     *
     * @param[in]  enable  Requested state
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool wake(bool enable)
    {
        return command(ADF_LANG_AGENT_WAKE, nullptr, enable);
    }

    /**
     * @brief  Hold the wake state
     *
     * @param[in]  enable  Requested state
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool keepAwake(bool enable)
    {
        return command(ADF_LANG_AGENT_KEEP_AWAKE, nullptr, enable);
    }

    /**
     * @brief  Play a local prompt in Lite mode
     *
     * @param[in]  path  Local file path
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool playTone(const char *path)
    {
        return command(ADF_LANG_AGENT_TONE, path);
    }

    /**
     * @brief  Enable Lite Audio playback
     *
     * @param[in]  enable  Requested state
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool enablePlayback(bool enable)
    {
        return command(ADF_LANG_AGENT_PLAYBACK, nullptr, enable);
    }

    /**
     * @brief  Connect the session and start sending microphone audio
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start()  {  return check(adf_lang_agent_start(handle_));  }

    /**
     * @brief  Cancel the current response in a ready session
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool cancel()  {  return check(adf_lang_agent_cancel(handle_));  }

    /**
     * @brief  Capture and send one image with a prompt in a ready vision session
     *
     * @param[in]  prompt  Text prompt to send with the image
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool snap(const char *prompt)  {  return check(adf_lang_agent_snap(handle_, prompt));  }

    /**
     * @brief  Query the current state
     *
     * @return
     *       - State  Session state, or ADF_LANG_AGENT_IDLE for an empty handle
     */
    adf_lang_agent_state_t state() const  {  return adf_lang_agent_state(handle_);  }

    /**
     * @brief  Check the current Xiaozhi turn after ADF.poll()
     *
     * @return
     *       - True  while listening, false during playback or without a ready channel
     */
    bool isListening() const  {  return adf_lang_agent_is_listening(handle_);  }

private:
    bool command(adf_lang_agent_command_t cmd, const char *text = nullptr, bool enable = false)
    {
        return check(adf_lang_agent_command(handle_, cmd, text, enable));
    }
};
#endif  /* CONFIG_ADF_LANG_AGENT */

/**
 * @brief  Default-initialized Arduino RTSP configuration
 */
struct ADFRtspCfg : adf_lang_rtsp_cfg_t {
    ADFRtspCfg()
        : adf_lang_rtsp_cfg_t  ADF_LANG_RTSP_CFG_DEFAULT()
    {
    }
    ADFRtspCfg(const adf_lang_rtsp_cfg_t &cfg)
        : adf_lang_rtsp_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino interface to the RTSP service
 */
class AdfRtsp : public AdfStream {
public:
    /**
     * @brief  Configure an RTSP client or server using named fields
     *
     * @param[in]  cfg  Start with ADF_LANG_RTSP_CFG_DEFAULT() and set role, local_port and transport
     *
     * @return
     *       - True  on success, otherwise check lastError()
     */
    bool  begin(const adf_lang_rtsp_cfg_t &cfg)
    {
        return check(handle_ ? ESP_ERR_INVALID_STATE : adf_lang_rtsp_create(&cfg, &handle_));
    }

    /**
     * @brief  Create the RTSP service
     *
     * @param[in]  role        Streaming role
     * @param[in]  tcp         Use RTP over TCP instead of UDP
     * @param[in]  video_only  Negotiate video without audio in source mode
     * @param[in]  local_port  Server port, zero selects the default
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool begin(adf_lang_rtsp_role_t role, bool tcp = false, bool video_only = false, uint16_t local_port = 0)
    {
        adf_lang_rtsp_cfg_t cfg = ADF_LANG_RTSP_CFG_DEFAULT();
        cfg.role = role;
        cfg.tcp = tcp;
        cfg.local_port = local_port;
        cfg.video_only = video_only;
        return begin(cfg);
    }
};

/**
 * @brief  Default-initialized Arduino RTMP configuration
 */
struct ADFRtmpCfg : adf_lang_rtmp_cfg_t {
    ADFRtmpCfg()
        : adf_lang_rtmp_cfg_t  ADF_LANG_RTMP_CFG_DEFAULT()
    {
    }
    ADFRtmpCfg(const adf_lang_rtmp_cfg_t &cfg)
        : adf_lang_rtmp_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino interface to the RTMP service
 */
class AdfRtmp : public AdfStream {
public:
    /**
     * @brief  Create the RTMP service
     *
     * @param[in]  role  Streaming role
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(adf_lang_rtmp_role_t  role)
    {
        if (handle_ != nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        adf_lang_rtmp_cfg_t  cfg = ADF_LANG_RTMP_CFG_DEFAULT();
        cfg.role = role;
        return check(adf_lang_rtmp_create(&cfg, &handle_));
    }
};

/**
 * @brief  Default-initialized Arduino SIP configuration
 */
struct ADFSipCfg : adf_lang_sip_cfg_t {
    ADFSipCfg()
        : adf_lang_sip_cfg_t  ADF_LANG_SIP_CFG_DEFAULT()
    {
    }
    ADFSipCfg(const adf_lang_sip_cfg_t &cfg)
        : adf_lang_sip_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino interface to the SIP service
 */
class AdfSip : public AdfEndpoint {
public:
    /**
     * @brief  Create a SIP endpoint and set its optional URI
     *
     * @param[in]  uri  Optional SIP endpoint URI
     * @param[in]  p2p  Use peer-to-peer mode
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(const char *uri, bool  p2p = false)
    {
        if (handle_ != nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        adf_lang_sip_cfg_t  cfg = ADF_LANG_SIP_CFG_DEFAULT();
        cfg.p2p = p2p;
        if (!check(adf_lang_sip_create(&cfg, &handle_))) {
            return false;
        }
        if (uri != nullptr && !check(adf_lang_sip_set_uri(handle_, uri))) {
            return rollbackBegin(*this);
        }
        return true;
    }

    /**
     * @brief  Set the SIP endpoint
     *
     * @param[in]  uri  SIP address
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool setUri(const char *uri)  {  return check(adf_lang_sip_set_uri(handle_, uri));  }

    /**
     * @brief  Start the SIP service
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start()  {  return check(adf_lang_sip_start(handle_));  }

    /**
     * @brief  Start SIP and open the microphone and speaker until stop or end
     *
     * @param[in]  volume  Initial volume, 0 to 100
     * @param[in]  video   Enable camera and display
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool startAudio(uint8_t volume = 80, bool video = false)
    {
        return check(adf_lang_sip_start_audio(handle_, volume, video));
    }

    /**
     * @brief  Place an outgoing call
     *
     * @param[in]  user  SIP destination
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool call(const char *user)  {  return check(adf_lang_sip_call(handle_, user));  }

    /**
     * @brief  Accept an incoming call
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool answer()  {  return check(adf_lang_sip_answer(handle_));  }

    /**
     * @brief  End the call
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool hangup()  {  return check(adf_lang_sip_hangup(handle_));  }

    /**
     * @brief  Send a single DTMF digit
     *
     * @param[in]  digit  DTMF digit
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool sendDtmf(char digit)  {  return check(adf_lang_sip_send_dtmf(handle_, digit));  }

    /**
     * @brief  Send a SIP text message
     *
     * @param[in]  text  Message body
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool sendMessage(const char *text)  {  return check(adf_lang_sip_send_message(handle_, text));  }
};

/**
 * @brief  Default-initialized Arduino Wi-Fi configuration
 */
struct ADFWifiCfg : adf_lang_wifi_cfg_t {
    ADFWifiCfg()
        : adf_lang_wifi_cfg_t  ADF_LANG_WIFI_CFG_DEFAULT()
    {
    }
    ADFWifiCfg(const adf_lang_wifi_cfg_t &cfg)
        : adf_lang_wifi_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino interface to the Wi-Fi service
 */
class AdfWifi : public AdfService<adf_lang_wifi_handle_t, adf_lang_wifi_destroy,
                                  adf_lang_wifi_defer_destroy, adf_lang_wifi_get_instance_gen> {
public:
    /**
     * @brief  Create Wi-Fi before connecting to a network
     *
     * @param[in]  max_profiles        Number of saved networks, 1 to 16
     * @param[in]  start_now           Start the station immediately
     * @param[in]  provision_password  Optional SoftAP password for provision()
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(uint8_t  max_profiles = 4, bool  start_now = true, const char *provision_password = nullptr)
    {
        if (handle_ != nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        adf_lang_wifi_cfg_t  cfg = ADF_LANG_WIFI_CFG_DEFAULT();
        cfg.max_profiles = max_profiles;
        cfg.provision_password = provision_password;
        if (!check(adf_lang_wifi_create(&cfg, &handle_))) {
            return false;
        }
        if (start_now && !start()) {
            return rollbackBegin(*this);
        }
        return true;
    }

    /**
     * @brief  Start the service
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool start()  {  return check(adf_lang_wifi_start(handle_));  }

    /**
     * @brief  Deliver scan results through onEvent
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool scan()
    {
        return check(adf_lang_wifi_scan(handle_));
    }

    /**
     * @brief  Read saved networks
     *
     * @param[out]  out       Network metadata
     * @param[in]   capacity  Array length
     * @param[out]  count     Entries copied
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool profiles(adf_lang_wifi_profile_t *out, size_t capacity, size_t *count)
    {
        return check(adf_lang_wifi_profiles(handle_, out, capacity, count));
    }

    /**
     * @brief  Change network eligibility
     *
     * @param[in]  ssid    Network name
     * @param[in]  enable  Allow selection
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool enableProfile(const char *ssid, bool enable)
    {
        return check(adf_lang_wifi_enable_profile(handle_, ssid, enable));
    }

    /**
     * @brief  Delete a saved network
     *
     * @param[in]  ssid  Network name
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool forget(const char *ssid)
    {
        return check(adf_lang_wifi_forget(handle_, ssid));
    }

    /**
     * @brief  Control HTTP provisioning
     *
     * @param[in]  enable  Start or stop the protected SoftAP
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool provision(bool enable)
    {
        return check(adf_lang_wifi_provision(handle_, enable));
    }

    /**
     * @brief  Request asynchronous network selection, which can stop provisioning
     *
     * @return
     *       - true   Request accepted
     *       - false  Check lastError()
     */
    bool requestReevaluation()
    {
        return check(adf_lang_wifi_request_reeval(handle_));
    }

    /**
     * @brief  Read current station and provisioning addresses
     *
     * @param[out]  out  Current snapshot
     *
     * @return
     *       - True  on success, otherwise check lastError()
     */
    bool info(adf_lang_wifi_info_t &out)  {  return check(adf_lang_wifi_get_info(handle_, &out));  }

    /**
     * @brief  Check whether the station has an IPv4 address
     *
     * @return
     *       - True  when connected, otherwise check lastError()
     */
    bool isConnected()
    {
        adf_lang_wifi_info_t current;
        return info(current) && current.ip[0];
    }

    /**
     * @brief  Check whether provisioning is running
     *
     * @return
     *       - true   Provisioning is active
     *       - false  Inactive or failed, check lastError()
     */
    bool isProvisioning()
    {
        bool running = false;
        return check(adf_lang_wifi_is_provisioning(handle_, &running)) && running;
    }

    /**
     * @brief  Stop the Wi-Fi service
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool stop()
    {
        return check(adf_lang_wifi_stop(handle_));
    }

    /**
     * @brief  Connect to a Wi-Fi network and optionally wait for an address
     *
     * @param[in]  ssid      Network name
     * @param[in]  password  Network password
     * @param[in]  wait_s    Seconds to wait for an address, zero returns immediately
     *
     * @return
     *       - true  If the requested connection step succeeded, including an asynchronous start with zero wait
     */
    bool connect(const char *ssid, const char *password, uint32_t wait_s = 15)
    {
        return check(adf_lang_wifi_connect(handle_, ssid, password, wait_s));
    }
};

/**
 * @brief  Default-initialized Arduino OTA configuration
 */
struct ADFOtaCfg : adf_lang_ota_cfg_t {
    ADFOtaCfg()
        : adf_lang_ota_cfg_t  ADF_LANG_OTA_CFG_DEFAULT()
    {
    }
    ADFOtaCfg(const adf_lang_ota_cfg_t &cfg)
        : adf_lang_ota_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino interface to the firmware update service
 */
class AdfOta : public AdfService<adf_lang_ota_handle_t, adf_lang_ota_destroy,
                                 adf_lang_ota_defer_destroy, adf_lang_ota_get_instance_gen> {
public:
    /**
     * @brief  Create the firmware update service
     *
     * @param[in]  check_version  Check the application version before upgrading
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool  begin(bool  check_version = true)
    {
        if (handle_ != nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        adf_lang_ota_cfg_t  cfg = ADF_LANG_OTA_CFG_DEFAULT();
        cfg.check_version = check_version;
        return check(adf_lang_ota_create(&cfg, &handle_));
    }

    /**
     * @brief  Start a firmware download from the supplied URL
     *
     * @param[in]  url       Firmware download URL
     * @param[in]  cert_pem  Optional PEM certificate for the update server
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool update(const char *url, const char *cert_pem = nullptr)
    {
        return check(available() ? ESP_OK : ESP_ERR_NOT_SUPPORTED) &&
               check(adf_lang_ota_set_url(handle_, url, cert_pem)) && check(adf_lang_ota_start(handle_));
    }

    /**
     * @brief  Read download progress and the terminal outcome independently of event delivery
     *
     * @param[out]  out  Current snapshot
     *
     * @return
     *       - True  on success, otherwise check lastError()
     */
    bool progress(adf_lang_ota_progress_t &out)  {  return check(adf_lang_ota_get_progress(handle_, &out));  }

    /**
     * @brief  Stop the current firmware update
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool abort()  {  return check(adf_lang_ota_stop(handle_));  }

    /**
     * @brief  Check for an inactive application slot
     *
     * @return
     *       - true   OTA is available
     *       - false  Install a dual-slot image first
     */
    static bool available()  {  return adf_lang_ota_has_update_slot();  }

    /**
     * @brief  Mark the running firmware valid
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    static bool confirm()  {  return adf_lang_ota_confirm() == ESP_OK;  }

    /**
     * @brief  Reject the running firmware and reboot into the previous image
     *
     * @return
     *       - false  On failure. Successful rollback reboots the board
     */
    static bool rollback()  {  return adf_lang_ota_rollback() == ESP_OK;  }

    /**
     * @brief  Check whether the running image still requires confirmation
     *
     * @return
     *       - true  Only for an image awaiting confirmation
     */
    static bool isPending()
    {
        bool pending = false;
        return adf_lang_ota_is_pending(&pending) == ESP_OK && pending;
    }
};
#endif  /* ARDUINO */
