/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_audio_capture_ai_src.h"
#include "esp_capture_audio_src_if.h"
#include "esp_capture_video_src_if.h"
#include "esp_capture_service_setup.h"
#include "esp_media_service.h"
#include "esp_muxer.h"
#include "esp_video_capture_service.h"
#include "esp_video_capture_scheduler.h"

/* Include esp_audio_capture_ai_src.h so AI feature/callback setup can be used
 * directly on the video capture handle. Do not include audio apply_setup. */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Maximum number of output streams
 */
#define ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM  (2)

/**
 * @brief  Output stream configuration
 *
 * @note  A video track is added when video_info.codec is non-zero. width, height and fps
 *        must be non-zero. bitrate has no upper limit; 0 selects the encoder auto bitrate.
 *        GOP is not a setup field and has no upper limit; 0 selects the esp_video_codec
 *        auto GOP of 2 seconds times fps.
 */
typedef struct {
    bool                             enabled;     /*!< Stream run-state after setup; tracks are still added when disabled */
    esp_media_audio_info_t           audio_info;  /*!< Add audio track when codec is non-zero */
    esp_media_video_info_t           video_info;  /*!< Add video track when codec, width, height and fps are non-zero */
    esp_capture_service_muxer_cfg_t  muxer_info;  /*!< Muxer configuration */
} esp_video_capture_service_stream_cfg_t;

/**
 * @brief  Video text overlay configuration
 *
 *         Template overlay for a capture created by esp_video_capture_service_create().
 *         The overlay nodes are stored on that video-capture instance. For a custom
 *         overlay, take the capture handle and call the esp_capture sink overlay APIs
 *         directly. This module does not attach the template to a capture it did not create.
 */
typedef struct {
    bool        enabled;           /*!< Enable text overlay on video source path */
    bool        show_camera_type;  /*!< Draw camera type text */
    bool        show_datetime;     /*!< Draw build/current date-time text */
    const char *camera_type;       /*!< NULL uses default "Espressif"; copied, may be freed once apply returns */
} esp_video_capture_service_overlay_cfg_t;

/**
 * @brief  Video capture service setup configuration
 */
typedef struct {
    uint16_t                                 stream_num;                                         /*!< Number of configured output streams */
    esp_video_capture_service_stream_cfg_t   streams[ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM];  /*!< Output stream configurations */
    uint8_t                                  fb_num;                                             /*!< Default-source buffer count; 0 uses 2, max 4. A changed count rebuilds it */
    esp_video_capture_service_overlay_cfg_t  overlay;                                            /*!< Text overlay configuration */
    uint32_t                                 fixed_src_sample_rate;                              /*!< Optional source audio rate pin */
    esp_capture_audio_src_if_t              *audio_src;                                          /*!< Caller-owned source; NULL selects attached codec/AI source */
    esp_capture_video_src_if_t              *video_src;                                          /*!< Caller-owned source; NULL selects default V4L2 source */

    /**
     * @brief  Optional. Share one overlay mixer on the video source path.
     *
     *         When true, a single `vid_overlay` runs before the share copier so
     *         all sinks get the same overlaid frames.
     *
     * @note  Only takes effect with more than one video stream; a single video
     *        stream always mixes the overlay in its own sink pipeline.
     * @note  A shared overlay is mixed at the source resolution, so its text is
     *        sized for the largest video stream (per-axis maximum of all streams).
     * @note  Requires `CONFIG_ESP_CAPTURE_ENABLE_VIDEO_OVERLAY=y` and at least
     *        one painter font (for example `CONFIG_ESP_PAINTER_BASIC_FONT_24`).
     */
    bool                                     share_overlay;

    /**
     * @brief  Optional. Decode ahead of re-encode on the source path.
     *
     *         Enables high-speed parallel decode/encode for compressed camera
     *         input that sinks re-encode (for example UVC MJPEG/H.264 → H.264/MJPEG).
     *
     * @note  Requires `CONFIG_ESP_CAPTURE_ENABLE_VIDEO_DECODER=y`; when it is
     *        disabled the flag is silently ignored (apply_setup does not fail).
     *        Prefer
     *        `CONFIG_ESP_CAPTURE_VIDEO_DEC_OUT_POOL_SIZE=3` for decoder output depth.
     */
    bool                                     full_speed_decode;
} esp_video_capture_service_setup_t;

/**
 * @brief  Apply setup to a video capture service.
 *
 *         May be called multiple times before the capture service is started.
 *         Existing capture state is torn down and recreated with the new settings.
 *
 * @note  Overlay options are validated before the capture is touched. If a later step fails
 *        (fixed audio caps, overlay allocation, disabling a stream), the capture keeps the new
 *        stream settings without the failed part; apply a setup again before starting.
 *
 * @param[in]  capture  Video capture service handle
 * @param[in]  cfg      Setup configuration
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    capture or cfg is NULL, stream_num is invalid or exceeds
 *                                the create max_stream_num, or no media track is configured
 *       - ESP_ERR_NO_MEM         Failed to allocate setup resources
 *       - ESP_ERR_NOT_FOUND      Required source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  Requested overlay feature is unavailable
 *       - Others                 Error returned by the capture or source service
 */
esp_err_t esp_video_capture_service_apply_setup(esp_capture_service_t *capture,
                                                const esp_video_capture_service_setup_t *cfg);

/**
 * @brief  Enable or disable periodic overlay redraw.
 *
 *         When enabled and timestamp overlay is configured, a redraw task is
 *         created to update changed text every 900 ms while the capture service
 *         is running. Disabling waits for the redraw task to quit.
 *
 * @param[in]  capture  Handle from esp_video_capture_service_create()
 * @param[in]  enable   True to enable periodic redraw; false to disable it
 *
 * @note  Template overlay only. A capture this module did not create has no overlay
 *        list here; draw a custom overlay through the esp_capture sink APIs.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    capture is NULL
 *       - ESP_ERR_NOT_FOUND      No overlay is configured for capture
 *       - ESP_ERR_NO_MEM         Failed to create the redraw control queue
 *       - ESP_ERR_TIMEOUT        Redraw task did not stop in time
 *       - ESP_ERR_NOT_SUPPORTED  Overlay support is disabled
 *       - Others                 Error returned by the service scheduler
 */
esp_err_t esp_video_capture_service_overlay_enable_redraw(esp_capture_service_t *capture, bool enable);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
