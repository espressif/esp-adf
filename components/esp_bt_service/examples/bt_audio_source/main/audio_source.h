/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_service.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/**
 * @brief  Configuration of the audio source service
 */
typedef struct {
    const char *name; /*!< Service name; NULL uses "audio_source" */
} audio_source_cfg_t;

typedef struct audio_source audio_source_t;

#define AUDIO_SOURCE_STREAM_MEDIA 0 /*!< 48 kHz stereo media uplink */

/**
 * @brief  Create the audio source in its stopped state
 *
 * @param[in]   cfg         Optional configuration; NULL uses the default name
 * @param[out]  out_source  Receives the source
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  out_source is NULL
 *       - ESP_ERR_NO_MEM       Allocation failed
 *       - Others               Error returned by esp_media_service_init()
 */
esp_err_t audio_source_create(const audio_source_cfg_t *cfg, audio_source_t **out_source);

/**
 * @brief  Stop and free the source
 *
 * @param[in]  source  Source from audio_source_create()
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  source is NULL
 *       - Others               Error returned by esp_media_service_deinit()
 */
esp_err_t audio_source_destroy(audio_source_t *source);

/**
 * @brief  Service base of the source, for esp_service_start() and
 * esp_media_service_link()
 *
 * @param[in]  source  Source from audio_source_create()
 *
 * @return
 *       - Handle of the service, never NULL
 */
esp_service_t *audio_source_base(audio_source_t *source);

/**
 * @brief  Stream a media file over AUDIO_SOURCE_STREAM_MEDIA, or stop playback
 *
 *         Decodes the file into 48 kHz stereo 16-bit PCM using
 *         esp_player_service and loops continuously until stopped. Passing NULL or an
 *         empty path stops file playback; no fallback source is generated.
 *
 * @param[in]  source  Source from audio_source_create()
 * @param[in]  path    File path (e.g. "/sdcard/test.mp3") or URI, or NULL to
 *                     stop
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  source is NULL or path is too long
 *       - ESP_ERR_NOT_FOUND    Local file does not exist
 *       - Others               Player setup or playback failure
 */
esp_err_t audio_source_set_media_file(audio_source_t *source, const char *path);

/**
 * @brief  Query SD media playback status and counters
 *
 * @param[in]   source      Source from audio_source_create()
 * @param[out]  out_active  True while streaming a media file (may be NULL)
 * @param[out]  out_frames  10 ms media frames delivered from the file (may be
 * NULL)
 * @param[out]  out_peak    Peak PCM amplitude observed from decoded file (may
 * be NULL)
 */
void audio_source_get_sd_stats(audio_source_t *source, bool *out_active, uint32_t *out_frames, int32_t *out_peak);

#ifdef __cplusplus
}
#endif /* __cplusplus */
