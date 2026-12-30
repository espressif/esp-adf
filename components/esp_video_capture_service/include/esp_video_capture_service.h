/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_capture_service.h"
#include "esp_capture_service_ops.h"
#include "esp_capture_types.h"
#include "esp_err.h"
#include "esp_video_capture_scheduler.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_VIDEO_CAPTURE_SERVICE_SRC_V4L2  "v4l2_src"

/**
 * @brief  Video capture service configuration
 */
typedef struct {
    const char *service_name;    /*!< Service name for scheduler / manager; NULL uses ESP_VIDEO_CAPTURE_SERVICE_NAME */
    const char *audio_dev_name;  /*!< Board manager audio ADC device name; NULL uses default audio ADC */
    const char *video_dev_name;  /*!< Board manager camera device name; NULL uses default camera */
    void       *pool;            /*!< Optional GMF pool forwarded to AI audio. NULL creates an
                                      internal pool. A caller-provided pool is never modified. */
    uint16_t    max_stream_num;  /*!< Maximum output streams, at most ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM (2); 0 uses 1.
                                      Set 2 for dual-stream setups */
    bool        video_only;      /*!< Skip audio ADC discovery and attachment for camera-only applications */
} esp_video_capture_service_cfg_t;

#define ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT()  {     \
    .service_name   = ESP_VIDEO_CAPTURE_SERVICE_NAME,  \
    .audio_dev_name = NULL,                            \
    .video_dev_name = NULL,                            \
    .pool           = NULL,                            \
    .max_stream_num = 1,                               \
    .video_only     = false,                           \
}

/**
 * @brief  Create a video capture service.
 *
 *         Creates the underlying capture service and attaches an audio capture
 *         context unless video_only is set. Missing audio ADC is not
 *         fatal (video-only). The board camera is not opened here: the default
 *         V4L2 video source is created lazily by the first
 *         esp_video_capture_service_apply_setup() that needs it (or temporarily
 *         by esp_video_capture_service_get_default_format()), so camera errors
 *         are reported by those calls. No capture setup is applied; call
 *         esp_video_capture_service_apply_setup() before streaming.
 *
 *         Recommended flow:
 *         create -> optional esp_capture_service_ai_audio_src_set_*()
 *         -> apply_setup -> esp_service_start() -> ops -> esp_service_stop()
 *         -> esp_capture_service_destroy().
 *
 * @note  Create/destroy/setup APIs are not thread-safe and must be serialized
 *        by the application.
 *
 * @param[in]   cfg          Video capture service configuration; NULL uses defaults
 * @param[out]  out_capture  Output capture service handle
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  out_capture is NULL, or max_stream_num exceeds ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM
 *       - ESP_ERR_NO_MEM       Failed to allocate the service context
 *       - Others               Error returned by the capture or audio service
 */
esp_err_t esp_video_capture_service_create(const esp_video_capture_service_cfg_t *cfg,
                                           esp_capture_service_t **out_capture);

/**
 * @brief  Get the default video format of the camera source
 *
 *         Safe after create and before apply_setup. Before apply_setup, a
 *         temporary V4L2 source is queried and released, so a later
 *         apply_setup still uses its own fb_num. After apply_setup, queries
 *         the source that was bound by that call.
 *
 * @note  Create/destroy/setup APIs are not thread-safe and must be serialized
 *        by the application.
 *
 * @param[in]   capture      Handle from esp_video_capture_service_create()
 * @param[out]  default_fmt  Filled on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    capture or default_fmt is NULL
 *       - ESP_ERR_NOT_FOUND      No video capture context, or the board camera has no device path
 *       - ESP_ERR_NOT_SUPPORTED  CONFIG_ESP_BOARD_DEV_CAMERA_SUPPORT is disabled, or the source does not
 *                                implement get_default_format()
 *       - Others                 Error returned by the board manager, or while creating or querying the source
 */
esp_err_t esp_video_capture_service_get_default_format(esp_capture_service_t *capture,
                                                       esp_capture_video_info_t *default_fmt);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
