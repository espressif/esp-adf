/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifndef __cplusplus
#error "ADFPlayer.h is a C++ header"
#endif  /* __cplusplus */

#include <cstring>
#include <strings.h>
#include <type_traits>

#include "AdfObject.h"
#include "adf_lang_player.h"

/**
 * @brief  Default-initialized Arduino player configuration
 */
struct ADFPlayerCfg : adf_lang_player_cfg_t {
    ADFPlayerCfg()
        : adf_lang_player_cfg_t  ADF_LANG_PLAYER_CFG_DEFAULT()
    {
    }
    ADFPlayerCfg(const adf_lang_player_cfg_t &cfg)
        : adf_lang_player_cfg_t(cfg)
    {
    }
};

/**
 * @brief  Arduino Player object
 *
 *         play(uri) starts a default player on first use. Call begin() first
 *         to supply an explicit configuration, or end() to change modes.
 */
class AdfPlayer : public AdfService<adf_lang_player_handle_t, adf_lang_player_destroy,
                                    adf_lang_player_defer_destroy, adf_lang_player_get_instance_gen> {
public:
    /**
     * @brief  Create and start playback services with per-stream mixing policies
     *
     * @note  Array bounds are checked before opening hardware. For legacy pointers the caller
     *         must supply one policy per stream. Prefer the counted overload for dynamic storage.
     *
     * @param[in]  cfg  Service configuration
     * @param[in]  mix  Optional array of one mixing policy per stream
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    template <class Mix, typename std::enable_if<!std::is_integral<Mix>::value, int>::type = 0>
    bool  begin(const adf_lang_player_cfg_t &cfg, const Mix &mix)
    {
        constexpr size_t  count = std::extent<Mix>::value;
        return begin(cfg, mix, count ? count : cfg.stream_num);
    }

    /** @overload  Use the default policy for each stream. */
    bool begin(const adf_lang_player_cfg_t &cfg, std::nullptr_t = nullptr)
    {
        return begin(cfg, nullptr, 0);
    }

    /**
     * @brief  Start playback with a bounded array of mixing policies
     *
     * @param[in]  cfg    Service configuration
     * @param[in]  mix    Policies read only during this call, or nullptr for defaults
     * @param[in]  count  Number of policies available, zero for defaults
     *
     * @return
     *       - true   Player started
     *       - false  Missing policies or setup failed, see lastError()
     */
    bool begin(const adf_lang_player_cfg_t &cfg, const adf_lang_player_mix_t *mix, size_t count)
    {
        if (mix && count < cfg.stream_num) {
            return check(ESP_ERR_INVALID_SIZE);
        }
        if (isClosing() || node() != nullptr) {
            return check(ESP_ERR_INVALID_STATE);
        }
        if (!check(adf_lang_player_open(&cfg, &handle_))) {
            return false;
        }
        for (uint8_t i = 0; mix && i < cfg.stream_num; ++i) {
            if (!setMix(mix[i], i)) {
                return rollbackBegin(*this);
            }
        }
        return start() || rollbackBegin(*this);
    }

    /**
     * @brief  Create and start playback services with the requested streams and outputs
     *
     * @param[in]  streams  Number of playback streams
     * @param[in]  volume   Initial stream and output volume, each from 0 to 100
     * @param[in]  sdcard   Open the SD card for local files
     * @param[in]  video    Enable video playback
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool begin(uint8_t streams = 1, uint8_t volume = 80, bool sdcard = true, bool video = false)
    {
        adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
        cfg.stream_num = streams;
        cfg.volume = volume;
        cfg.open_sdcard = sdcard;
        cfg.video = video;
        return begin(cfg);
    }

    /**
     * @brief  Start a URL on an initialized player and optionally retain its operation
     *
     * @param[in]   uri     File path or media URL
     * @param[out]  out_op  Optional operation ID to release with ADF.releaseOp() even after timeout
     * @param[in]   stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool playUrlOp(const char *uri, adf_lang_op_id_t *out_op, uint16_t stream = 0)
    {
        return check(adf_lang_player_play_url_op(handle_, stream, uri, out_op));
    }

    /**
     * @brief  Start a URL on an initialized player
     *
     * @param[in]  uri     File path or media URL
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool playUrl(const char *uri, uint16_t stream = 0)
    {
        return check(adf_lang_player_play_url(handle_, stream, uri));
    }

    /**
     * @brief  Play a file or URL, creating a default player for stream zero if needed
     *
     * @note  Automatic setup selects video for MP4 and opens the SD card for local paths and file URLs.
     *
     * @param[in]   uri     File path or media URL
     * @param[out]  out_op  Optional operation ID to release with ADF.releaseOp() even after timeout
     * @param[in]   stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool play(const char *uri, adf_lang_op_id_t *out_op, uint16_t stream = 0)
    {
        if (out_op != nullptr) {
            *out_op = ADF_LANG_OP_INVALID;
        }
        return prepareUri(uri, stream) && playUrlOp(uri, out_op, stream);
    }

    /**
     * @brief  Play a file or URL, creating a default player for stream zero if needed
     *
     * @note  Automatic setup selects video for MP4 and opens the SD card for local paths and file URLs.
     *
     * @param[in]  uri     File path or media URL
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    template <class Index = int, typename std::enable_if<std::is_convertible<Index, int>::value, int>::type = 0>
    bool play(const char *uri, Index stream = 0)
    {
        if (static_cast<uint64_t>(stream) > UINT16_MAX) {
            return check(ESP_ERR_INVALID_ARG);
        }
        return prepareUri(uri, stream) && playUrl(uri, static_cast<uint16_t>(stream));
    }

    /**
     * @brief  Play one item synchronously and release the operation even on timeout
     *
     * @note  A player created by this call is closed before return. A previously opened player remains open.
     *
     * @param[in]  uri         File path or media URL
     * @param[in]  timeout_ms  Wait in milliseconds, or ADF_LANG_WAIT_FOREVER
     *
     * @return
     *       - true  If playback completed successfully and cleanup succeeded
     */
    bool playAndWait(const char *uri, uint32_t timeout_ms = ADF_LANG_WAIT_FOREVER)
    {
        const bool owned = handle_ == nullptr;
        adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
        failure_stage_ = 0;
        esp_err_t err = play(uri, &op) ? adf_lang_arduino_detail::wait_media(op, timeout_ms, &failure_stage_) : last_;
        return (!owned || end()) && check(err);
    }

    /**
     * @brief  Diagnose the last playAndWait() failure before another call changes the status
     *
     * @param[in]  uri  File path or media URL
     *
     * @return
     *       - String  Static diagnostic text that the caller must not free
     */
    const char *playbackHint(const char *uri) const
    {
        if (!uri || !*uri) {
            return "Supply a file path or URL";
        }
        if (uri[0] != '/' && !std::strstr(uri, "://")) {
            return "Use an absolute path, e.g. /sdcard/tone.wav";
        }
        if (last_ == ESP_ERR_TIMEOUT) {
            return "Playback timed out. Check the media duration and timeout";
        }
        if (last_ == ESP_ERR_NOT_FOUND) {
            return failure_stage_ ? "File missing. Check the card root and exact filename"
                                  : "Check the file path and selected board devices";
        }
        if (last_ == ESP_ERR_INVALID_STATE) {
            return "Check busy devices. Close the previous player and retry";
        }
        switch (failure_stage_) {
            case ADF_LANG_PLAYER_ERR_STAGE_AUDIO_DECODER:
                return "Audio decode failed. Try tone.wav";
            case ADF_LANG_PLAYER_ERR_STAGE_VIDEO_DECODER:
                return "Video decode failed. Try clip.mp4";
            case ADF_LANG_PLAYER_ERR_STAGE_VIDEO_RENDER:
                return "Check LCD, power and backlight";
            case ADF_LANG_PLAYER_ERR_STAGE_AUDIO_RENDER:
                return "Check audio output and codec";
            case ADF_LANG_PLAYER_ERR_STAGE_EXTRACTOR:
                return "Check input, container and encoding";
            default:
                return "Check BoardInfo, SD mount, input and power";
        }
    }

    /**
     * @brief  Start the selected stream using its configured input
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool play(int stream = 0)
    {
        if (stream < 0 || stream > UINT16_MAX) {
            return check(ESP_ERR_INVALID_ARG);
        }
        return check(adf_lang_player_play(handle_, static_cast<uint16_t>(stream)));
    }

    /**
     * @brief  Pause the selected stream
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool pause(uint16_t stream = 0)
    {
        return check(adf_lang_player_pause(handle_, stream));
    }

    /**
     * @brief  Resume the selected stream
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool resume(uint16_t stream = 0)
    {
        return check(adf_lang_player_resume(handle_, stream));
    }

    /**
     * @brief  Stop only the selected stream
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool stop(uint16_t stream = 0)
    {
        return check(adf_lang_player_stop_stream(handle_, stream));
    }

    /**
     * @brief  Stop the player service and all streams
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool stopAll()
    {
        return check(adf_lang_player_stop(handle_));
    }

    /**
     * @brief  Start the player
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool start()
    {
        return check(adf_lang_player_start(handle_));
    }

    /**
     * @brief  Seek to a position measured from the start of the media
     *
     * @param[in]  position_ms  Target position in milliseconds
     * @param[in]  stream       Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool seek(uint32_t position_ms, uint16_t stream = 0)
    {
        return check(adf_lang_player_seek(handle_, stream, position_ms));
    }

    /**
     * @brief  Adjust the playback rate
     *
     * @param[in]  speed   Positive rate multiplier, 1.0 for normal playback
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setSpeed(float speed, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_speed(handle_, stream, speed));
    }

    /**
     * @brief  Query the current state
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - State  Playback state or ADF_LANG_PLAYER_STATE_ERROR on failure
     */
    adf_lang_player_state_t state(uint16_t stream = 0)
    {
        adf_lang_player_state_t st = ADF_LANG_PLAYER_STATE_ERROR;
        (void)check(adf_lang_player_get_state(handle_, stream, &st));
        return st;
    }

    /**
     * @brief  Read the current playback position
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Milliseconds  Playback position in milliseconds or ADF_LANG_UNKNOWN_U32 if unavailable
     */
    uint32_t positionMs(uint16_t stream = 0)
    {
        uint32_t ms = ADF_LANG_UNKNOWN_U32;
        (void)check(adf_lang_player_get_position(handle_, stream, &ms));
        return ms;
    }

    /**
     * @brief  Read the current playback position in milliseconds
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Milliseconds  Playback position in milliseconds or ADF_LANG_UNKNOWN_U32 if unavailable
     */
    uint32_t position(uint16_t stream = 0)
    {
        return positionMs(stream);
    }

    /**
     * @brief  Read the duration of the current item
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Milliseconds  Duration in milliseconds or ADF_LANG_UNKNOWN_U32 if unavailable
     */
    uint32_t durationMs(uint16_t stream = 0)
    {
        uint32_t ms = ADF_LANG_UNKNOWN_U32;
        (void)check(adf_lang_player_get_duration(handle_, stream, &ms));
        return ms;
    }

    /**
     * @brief  Read the duration of the current item in milliseconds
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Milliseconds  Duration in milliseconds or ADF_LANG_UNKNOWN_U32 if unavailable
     */
    uint32_t duration(uint16_t stream = 0)
    {
        return durationMs(stream);
    }

    /**
     * @brief  Read the latest audio and video information
     *
     * @param[out]  out_info  Receives the media information
     * @param[in]   stream    Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool info(adf_lang_player_info_t &out_info, uint16_t stream = 0)
    {
        return check(adf_lang_player_get_info(handle_, stream, &out_info));
    }

    /**
     * @brief  Check whether the current input supports seeking
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   For a seekable stream
     *       - false  On failure or for a nonseekable input
     */
    bool isSeekable(uint16_t stream = 0)
    {
        adf_lang_player_info_t inf = {};
        return info(inf, stream) && inf.seekable;
    }

    /**
     * @brief  Check whether a higher-priority stream has taken over
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   While preempted
     *       - false  On failure or during normal playback
     */
    bool isPreempted(uint16_t stream = 0)
    {
        adf_lang_player_info_t inf = {};
        return info(inf, stream) && inf.preempted;
    }

    /**
     * @brief  Count available tracks of one type
     *
     * @param[in]  type    Audio or video track type
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Count  Number of tracks, or zero on failure
     */
    uint16_t trackCount(adf_lang_player_track_t type, uint16_t stream = 0)
    {
        uint16_t num = 0;
        (void)check(adf_lang_player_get_track_num(handle_, stream, type, &num));
        return num;
    }

    /**
     * @brief  Select or disable a media track
     *
     * @param[in]  type       Audio or video track type
     * @param[in]  track_idx  Zero-based track index
     * @param[in]  enable     True to enable, false to disable
     * @param[in]  stream     Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool enableTrack(adf_lang_player_track_t type, uint16_t track_idx, bool enable = true, uint16_t stream = 0)
    {
        return check(adf_lang_player_enable_track(handle_, stream, type, track_idx, enable));
    }

    /**
     * @brief  Enable or disable ID3 metadata extraction
     *
     * @param[in]  enable  True to enable, false to disable
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool enableId3(bool enable = true, uint16_t stream = 0)
    {
        return check(adf_lang_player_enable_id3(handle_, stream, enable));
    }

    /**
     * @brief  Read the latest ID3 metadata
     *
     * @param[out]  out_id3  Receives the ID3 metadata
     * @param[in]   stream   Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool id3(adf_lang_player_id3_t &out_id3, uint16_t stream = 0)
    {
        return check(adf_lang_player_get_id3(handle_, stream, &out_id3));
    }

    /**
     * @brief  Select the clock for audio and video synchronization
     *
     * @param[in]  mode    Synchronization policy
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setSyncMode(adf_lang_player_sync_t mode, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_sync_mode(handle_, stream, mode));
    }

    /**
     * @brief  Set stream mixing policy
     *
     * @param[in]  mix     Priority, gain and preemption policy
     * @param[in]  stream  Stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool setMix(const adf_lang_player_mix_t &mix, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_mix(handle_, stream, &mix));
    }

    /**
     * @brief  Accept A2DP audio on stream zero
     *
     * @param[in]  name  Advertised name or nullptr to stop
     *
     * @return
     *       - true   On success
     *       - false  On failure, see lastError()
     */
    bool bluetooth(const char *name)  {  return check(adf_lang_player_bluetooth(handle_, name));  }

    /**
     * @brief  Configure buffering for the selected stream
     *
     * @param[in]  cfg     Buffer settings, or nullptr for service defaults
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setBufferConfig(const adf_lang_player_buf_cfg_t *cfg, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_buffer_config(handle_, stream, cfg));
    }

    /**
     * @brief  Set the volume of one stream
     *
     * @param[in]  volume  Stream volume in percent from 0 to 100
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setVolume(uint8_t volume, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_volume(handle_, stream, volume));
    }

    /**
     * @brief  Read the stream volume
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Percent  Volume in percent, or zero on failure
     */
    uint8_t volume(uint16_t stream = 0)
    {
        uint8_t vol = 0;
        (void)check(adf_lang_player_get_volume(handle_, stream, &vol));
        return vol;
    }

    /**
     * @brief  Mute a stream or restore its saved volume
     *
     * @param[in]  mute    True to mute, false to restore volume
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setMute(bool mute, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_mute(handle_, stream, mute));
    }

    /**
     * @brief  Query the mute flag for one stream
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   While muted
     *       - false  If audible or if the query fails
     */
    bool isMuted(uint16_t stream = 0)
    {
        bool muted = false;
        (void)check(adf_lang_player_get_mute(handle_, stream, &muted));
        return muted;
    }

    /**
     * @brief  Set the shared player output volume
     *
     * @param[in]  volume  Output volume in percent from 0 to 100
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setOutputVolume(uint8_t volume)
    {
        return check(adf_lang_player_set_output_volume(handle_, volume));
    }

    /**
     * @brief  Read the shared player output volume
     *
     * @return
     *       - Percent  Volume in percent, or zero on failure
     */
    uint8_t outputVolume()
    {
        uint8_t vol = 0;
        (void)check(adf_lang_player_get_output_volume(handle_, &vol));
        return vol;
    }

    /**
     * @brief  Feed interleaved PCM samples to the player
     *
     * @param[in]  pcm          PCM sample buffer
     * @param[in]  bytes        Payload size in bytes
     * @param[in]  sample_rate  Audio sample rate in Hz
     * @param[in]  channels     Audio channel count
     * @param[in]  bits         Bits per sample
     * @param[in]  stream       Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool writePcm(const void *pcm, size_t bytes, uint32_t sample_rate = 16000, uint8_t channels = 1, uint8_t bits = 16,
                  uint16_t stream = 0)
    {
        return check(adf_lang_player_write_pcm(handle_, stream, pcm, bytes, sample_rate, channels, bits));
    }

    /**
     * @brief  Submit an encoded audio frame
     *
     * @param[in]  codec        Codec of the supplied frame
     * @param[in]  data         Frame payload
     * @param[in]  bytes        Payload size in bytes
     * @param[in]  pts_ms       Presentation timestamp in milliseconds
     * @param[in]  sample_rate  Audio sample rate in Hz
     * @param[in]  channels     Audio channel count
     * @param[in]  bits         Bits per sample
     * @param[in]  stream       Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool writeFrame(adf_lang_player_codec_t codec, const void *data, size_t bytes, uint32_t pts_ms = 0,
                    uint32_t sample_rate = 0, uint8_t channels = 0, uint8_t bits = 0, uint16_t stream = 0)
    {
        return check(adf_lang_player_write_frame(handle_, stream, codec, data, bytes, pts_ms,
                                                 sample_rate, channels, bits));
    }

    /**
     * @brief  Submit an encoded video frame
     *
     * @param[in]  codec   Codec of the supplied frame
     * @param[in]  data    Frame payload
     * @param[in]  bytes   Payload size in bytes
     * @param[in]  pts_ms  Presentation timestamp in milliseconds
     * @param[in]  width   Frame width in pixels
     * @param[in]  height  Frame height in pixels
     * @param[in]  fps     Frame rate in frames per second
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool writeVideoFrame(adf_lang_player_vcodec_t codec, const void *data, size_t bytes, uint32_t pts_ms,
                         uint16_t width, uint16_t height, uint8_t fps = 25, uint16_t stream = 0)
    {
        return check(adf_lang_player_write_video_frame(handle_, stream, codec, data, bytes, pts_ms,
                                                       width, height, fps));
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
     * @brief  Populate the playlist from a directory
     *
     * @param[in]  dir         Directory to scan
     * @param[in]  extensions  Comma-separated filename extensions
     * @param[in]  depth       Subdirectory levels to visit, zero for the selected directory only
     * @param[in]  stream      Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool scanFolder(const char *dir, const char *extensions = "mp3,wav,aac,m4a,flac,opus,ogg",
                    uint8_t depth = 2, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        return list && check(adf_lang_playlist_scan(list, dir, extensions, depth));
    }

    /**
     * @brief  Append an item to the playlist
     *
     * @param[in]  url     Media URL
     * @param[in]  name    Optional display name
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool addTrack(const char *url, const char *name = nullptr, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        return list && check(adf_lang_playlist_add(list, url, name));
    }

    /**
     * @brief  Remove all playlist entries
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool clearPlaylist(uint16_t stream = 0)
    {
        auto list = playlist(stream);
        return list && check(adf_lang_playlist_clear(list));
    }

    /**
     * @brief  Load a saved playlist
     *
     * @param[in]  path    File path
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool loadPlaylist(const char *path, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        return list && check(adf_lang_playlist_load(list, path));
    }

    /**
     * @brief  Save the playlist to a file
     *
     * @param[in]  path    File path
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool savePlaylist(const char *path, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        return list && check(adf_lang_playlist_save(list, path));
    }

    /**
     * @brief  Count the entries in this playlist
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - Count  Number of entries, or zero on failure
     */
    int playlistSize(uint16_t stream = 0)
    {
        auto list = playlist(stream);
        if (!list) {
            return {};
        }
        int n = 0;
        (void)check(adf_lang_playlist_get_count(list, &n));
        return n;
    }

#ifdef ARDUINO
    /**
     * @brief  Copy a playlist URL into an Arduino string
     *
     * @param[in]  index   Zero-based playlist index
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - String  URL, possibly truncated, or an empty string on failure
     */
    String trackUrl(int index, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        if (!list) {
            return {};
        }
        char buf[ADF_LANG_PLAYLIST_URL_MAX] = {0};
        esp_err_t err = adf_lang_playlist_get_item(list, index, buf, sizeof(buf), nullptr, 0);
        check(err);
        return (err == ESP_OK || err == ESP_ERR_INVALID_SIZE) ? String(buf) : String();
    }

    /**
     * @brief  Copy a playlist display name into an Arduino string
     *
     * @param[in]  index   Zero-based playlist index
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - String  Display name, possibly truncated, or an empty string on failure
     */
    String trackName(int index, uint16_t stream = 0)
    {
        auto list = playlist(stream);
        if (!list) {
            return {};
        }
        char buf[ADF_LANG_PLAYLIST_MEDIA_NAME_MAX] = {0};
        esp_err_t err = adf_lang_playlist_get_item(list, index, nullptr, 0, buf, sizeof(buf));
        check(err);
        return (err == ESP_OK || err == ESP_ERR_INVALID_SIZE) ? String(buf) : String();
    }
#endif  /* ARDUINO */

    /**
     * @brief  Scan a directory and play its first track
     *
     * @param[in]  dir     Directory to scan
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   Playback started
     *       - false  Opening, scanning or starting playback failed
     */
    bool playFolder(const char *dir, uint16_t stream = 0)
    {
        if (isClosing()) {
            return check(ESP_ERR_INVALID_STATE);
        }
        return (node() || begin()) && scanFolder(dir, "mp3,wav,aac,m4a,flac,opus,ogg", 2, stream) &&
               playIndex(0, stream);
    }

    /**
     * @brief  Select the playlist repeat policy
     *
     * @param[in]  mode    Playlist repeat policy
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool setRepeat(adf_lang_player_repeat_t mode, uint16_t stream = 0)
    {
        return check(adf_lang_player_set_repeat(handle_, stream, mode));
    }

    /**
     * @brief  Play the item at the requested playlist index
     *
     * @param[in]  index   Zero-based playlist index
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool playIndex(int index, uint16_t stream = 0)
    {
        return check(adf_lang_player_play_index(handle_, stream, index));
    }

    /**
     * @brief  Advance to the next playlist item
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool next(uint16_t stream = 0)
    {
        return check(adf_lang_player_next(handle_, stream));
    }

    /**
     * @brief  Return to the preceding playlist item
     *
     * @param[in]  stream  Zero-based stream index
     *
     * @return
     *       - true   On success
     *       - false  On failure
     */
    bool prev(uint16_t stream = 0)
    {
        return check(adf_lang_player_prev(handle_, stream));
    }

    /**
     * @brief  Get the endpoint used by ADF.link()
     *
     * @return
     *       - Pointer  Borrowed endpoint or nullptr when unavailable or closing
     */
    adf_lang_node_handle_t node() const
    {
        return adf_lang_player_node(handle_);
    }

private:
    bool isClosing() const
    {
        /* Pre-begin playlist staging allocates handle_ with a live generation and no node;
           a failed end() leaves handle_ closing, where generation is zero. */
        return handle_ != nullptr && adf_lang_player_get_instance_gen(handle_) == 0;
    }

    adf_lang_playlist_handle_t playlist(uint16_t stream)
    {
        adf_lang_playlist_handle_t list = nullptr;
        return check(adf_lang_player_playlist(&handle_, stream, &list)) ? list : nullptr;
    }

    bool prepareUri(const char *uri, uint16_t stream)
    {
        if (!uri || !*uri) {
            return check(ESP_ERR_INVALID_ARG);
        }
        if (isClosing()) {
            return check(ESP_ERR_INVALID_STATE);
        }
        if (node() != nullptr) {
            return true;
        }
        if (stream != 0) {
            return check(ESP_ERR_INVALID_ARG);
        }
        adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
        size_t len = std::strcspn(uri, "?#");
        cfg.video = len >= 4 && strncasecmp(uri + len - 4, ".mp4", 4) == 0;
        cfg.open_sdcard = std::strstr(uri, "://") == nullptr || std::strncmp(uri, "file://", 7) == 0;
        return begin(cfg);
    }

    uint32_t failure_stage_ = 0;
};

using ADFPlayer = AdfPlayer;
