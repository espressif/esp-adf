/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_rtsp_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Apply optional stream/session setup before start
 *
 *         May be called while stopped (INITIALIZED), or in ERROR after a failed
 *         start/stop. If never called, defaults are used.
 *         For SINK/SERVER, A/V enable and codecs are taken from linked
 *         provider tracks at start; setup.audio/video_enable apply to SRC.
 *         aud_frame_size and vid_frame_size of 0 keep the default RTP buffers.
 *         Frame sizes must not exceed INT32_MAX. For SRC, the audio and video
 *         cache sizes, after 0 is replaced by the default, must also sum to
 *         at most INT32_MAX.
 *         SRC cache sizes (0 restores the default) are applied when the SRC
 *         creates its tracks, which happens on the first session after create
 *         and persists across stop/start, and to the shared cache on the next
 *         esp_media_service_link(); set them before the first link/start.
 *
 * @param[in]  service  RTSP service handle
 * @param[in]  setup    Setup to apply; NULL restores defaults
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service is NULL, a frame size exceeds INT32_MAX, or the
 *                                SRC cache sizes sum to more than INT32_MAX
 *       - ESP_ERR_INVALID_STATE  Service is running or paused (call esp_service_stop() first)
 */
esp_err_t esp_rtsp_service_setup(esp_rtsp_service_t *service, const esp_rtsp_service_setup_t *setup);

/**
 * @brief  Set RTSP URL before start
 *
 *         Server: rtsp://host:port/live
 *         Src/Sink: rtsp://host:port/live
 *
 *         The URL must use the rtsp:// scheme and name a host. SERVER listens on
 *         esp_rtsp_service_setup_t.local_port; the port in its URL is ignored.
 *
 *         Credentials are only accepted as URL userinfo (rtsp://user:pass@host/...).
 *         The prebuilt protocol stack prints the client URL at INFO level when a
 *         SRC/SINK session starts, so lower the stack log level (or avoid
 *         credentials in the URL) when device logs may be collected. This
 *         component never logs the URL itself and wipes a replaced URL copy.
 *
 * @param[in]  service  RTSP service handle
 * @param[in]  url      RTSP URL
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service or url is NULL, or url is not rtsp://host...
 *       - ESP_ERR_INVALID_STATE  Service is running or paused (call esp_service_stop() first)
 *       - ESP_ERR_NO_MEM         Failed to copy url
 */
esp_err_t esp_rtsp_service_set_url(esp_rtsp_service_t *service, const char *url);

/**
 * @brief  Set local IP advertised/bound by the protocol stack
 *
 *         Must be called while stopped, before start. Not taken from set_url.
 *         Pass NULL to clear: SINK and SERVER then pass 0.0.0.0 to the stack,
 *         SRC passes no local address and the stack uses its own default.
 *
 * @param[in]  service  RTSP service handle
 * @param[in]  ip       IPv4 string (e.g. "192.168.1.10"); NULL clears
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service is NULL, or ip is empty
 *       - ESP_ERR_INVALID_STATE  Service is running or paused (call esp_service_stop() first)
 *       - ESP_ERR_NO_MEM         Failed to copy ip
 */
esp_err_t esp_rtsp_service_set_ip(esp_rtsp_service_t *service, const char *ip);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
