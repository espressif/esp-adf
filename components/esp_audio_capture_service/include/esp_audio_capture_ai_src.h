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

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_AEC  (1 << 0)
#define ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_NS   (1 << 1)
#define ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD  (1 << 2)
#define ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN   (1 << 3)
#define ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA  (1 << 4)

/**
 * @brief  Compact AFE scenario values for `esp_capture_service_ai_audio_src_afe_cfg_t::afe_type`.
 *
 *         These match esp-sr `afe_type_t`. Zero keeps speech recognition.
 */
#define ESP_CAPTURE_SERVICE_AI_AFE_TYPE_SR     0  /*!< AFE_TYPE_SR, linear AEC, no nonlinear suppression */
#define ESP_CAPTURE_SERVICE_AI_AFE_TYPE_VC     1  /*!< AFE_TYPE_VC, 16 kHz voice communication */
#define ESP_CAPTURE_SERVICE_AI_AFE_TYPE_VC_8K  2  /*!< AFE_TYPE_VC_8K, 8 kHz voice communication */
#define ESP_CAPTURE_SERVICE_AI_AFE_TYPE_FD     3  /*!< AFE_TYPE_FD, full duplex */

/**
 * @brief  Receive a voice activity detection state change.
 *
 * @param[in]  state  Voice activity state.
 * @param[in]  ctx    User context supplied when registering the callback.
 */
typedef void (*esp_capture_service_ai_audio_src_vad_cb_t)(int state, void *ctx);

/**
 * @brief  Receive a wakeup state change.
 *
 * @param[in]  state       1 on wakeup start, 0 on wakeup end.
 * @param[in]  trigger_ch  Wake-word index on start; 0 when not applicable.
 * @param[in]  ctx         User context supplied when registering the callback.
 */
typedef void (*esp_capture_service_ai_audio_src_wn_cb_t)(int state, int trigger_ch, void *ctx);

/**
 * @brief  Receive a direction-of-arrival result.
 *
 * @param[in]  doa_result  Detected angle in degrees.
 * @param[in]  ctx         User context supplied when registering the callback.
 */
typedef void (*esp_capture_service_ai_audio_src_doa_cb_t)(float doa_result, void *ctx);

/**
 * @brief  Read input data for the AI audio source.
 *
 *         The callback fills `buffer` with source input data and returns bytes
 *         read. It is mainly for tests or custom input paths that bypass the
 *         board codec device.
 *
 * @param[out]  buffer  Buffer to fill with audio data.
 * @param[in]   size    Buffer size in bytes.
 * @param[in]   ctx     User context supplied when registering the callback.
 *
 * @return
 *       - Number  of bytes read, or a negative value on error.
 */
typedef int (*esp_capture_service_ai_audio_src_read_cb_t)(uint8_t *buffer, uint32_t size, void *ctx);

/**
 * @brief  Acoustic echo cancellation configuration.
 */
typedef struct {
    int      mode;           /*!< AEC mode, 0 uses default */
    uint8_t  filter_length;  /*!< AEC filter length, 0 uses default */
} esp_capture_service_ai_audio_src_aec_cfg_t;

/**
 * @brief  Voice activity detection configuration.
 */
typedef struct {
    int       mode;           /*!< VAD mode, 0 uses default */
    uint16_t  min_speech_ms;  /*!< VAD minimum speech duration, 0 uses default */
    uint16_t  min_noise_ms;   /*!< VAD minimum noise duration, 0 uses default */
    uint16_t  delay_ms;       /*!< VAD delay, 0 uses default */
} esp_capture_service_ai_audio_src_vad_cfg_t;

/**
 * @brief  Direction-of-arrival configuration.
 */
typedef struct {
    float     resolution;      /*!< DOA resolution, 0 uses default */
    float     mic_distance;    /*!< DOA mic distance in meters, 0 uses default */
    uint16_t  frame_ms;        /*!< DOA frame duration, 0 uses default */
    float     callback_delta;  /*!< Minimum angle delta for DOA callback, 0 uses default */
} esp_capture_service_ai_audio_src_doa_cfg_t;

/**
 * @brief  Audio front-end configuration.
 */
typedef struct {
    const char *model_partition;  /*!< Model partition label, NULL uses "model".
                                       Must be a const or global string; it is not copied. */
    void       *models;           /*!< Optional preloaded model list */
    void       *afe_manager;      /*!< Optional esp_gmf_afe_manager_handle_t */
    void       *pool;             /*!< Optional GMF pool. NULL creates an internal pool and this
                                       source registers elements into it. A caller-provided pool is
                                       never modified; it must already contain the elements. */
    int         afe_type;         /*!< Compact AFE scenario (ESP_CAPTURE_SERVICE_AI_AFE_TYPE_*).
                                       0 or ESP_CAPTURE_SERVICE_AI_AFE_TYPE_SR keeps speech recognition.
                                       Set VC, VC_8K, or FD for voice communication or full duplex.
                                       Only valid when `afe_manager` is not provided. */
} esp_capture_service_ai_audio_src_afe_cfg_t;

/**
 * @brief  AI audio feature configuration.
 *
 *         This config is cached by the audio capture service and forwarded to the
 *         internal AI source. It may be set or reset while the capture service
 *         is not running, including before the first start and again after stop.
 *
 * @note  `models`, `afe_manager`, and `pool` are caller-owned when provided.
 *         A caller-provided pool is never given new elements. Register the
 *         elements the enabled features need before start. A create-time
 *         `esp_audio_capture_service_cfg_t::pool` (or video
 *         `esp_video_capture_service_cfg_t::pool`) is reused when `afe.pool` is
 *         NULL. The audio capture service / AI source only releases resources it
 *         creates internally. Low-level source open/close is paired by the
 *         capture pipeline; destroying the audio capture service only frees the
 *         source objects it owns.
 */
typedef struct {
    esp_capture_service_ai_audio_src_aec_cfg_t  aec;  /*!< AEC configuration */
    esp_capture_service_ai_audio_src_vad_cfg_t  vad;  /*!< VAD configuration */
    esp_capture_service_ai_audio_src_doa_cfg_t  doa;  /*!< DOA configuration */
    esp_capture_service_ai_audio_src_afe_cfg_t  afe;  /*!< Audio front-end configuration */
} esp_capture_service_ai_audio_src_feature_cfg_t;

/**
 * @brief  Set enabled AI audio features and their configuration.
 *
 *         Allowed while the service is not running. A feature_mask of 0 clears
 *         the AI features. apply_setup then selects the AI source when the mask
 *         is non-zero and the codec source when the mask is 0, unless it was
 *         given an explicit audio source. Call apply_setup again after changing
 *         the mask.
 *
 * @param[in]  capture       Audio capture service handle.
 * @param[in]  feature_mask  Bitwise OR of ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_* values.
 *                           0 resets the features.
 * @param[in]  feature_cfg   Optional AI feature configuration.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If AI source configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_feature(esp_capture_service_t *capture,
                                                       uint32_t feature_mask,
                                                       const esp_capture_service_ai_audio_src_feature_cfg_t *feature_cfg);

/**
 * @brief  Set the voice activity detection callback.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  cb       Callback to invoke; NULL clears it.
 * @param[in]  ctx      User context passed to cb.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If callback configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_vad_cb(esp_capture_service_t *capture,
                                                      esp_capture_service_ai_audio_src_vad_cb_t cb,
                                                      void *ctx);

/**
 * @brief  Set the wake-word detection callback.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  cb       Callback to invoke; NULL clears it.
 * @param[in]  ctx      User context passed to cb.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If callback configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_wn_cb(esp_capture_service_t *capture,
                                                     esp_capture_service_ai_audio_src_wn_cb_t cb,
                                                     void *ctx);

/**
 * @brief  Set the direction-of-arrival callback.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  cb       Callback to invoke; NULL clears it.
 * @param[in]  ctx      User context passed to cb.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If callback configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_doa_cb(esp_capture_service_t *capture,
                                                      esp_capture_service_ai_audio_src_doa_cb_t cb,
                                                      void *ctx);

/**
 * @brief  Set the custom AI audio input callback.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  cb       Callback to invoke; NULL clears it.
 * @param[in]  ctx      User context passed to cb.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If callback configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_read_cb(esp_capture_service_t *capture,
                                                       esp_capture_service_ai_audio_src_read_cb_t cb,
                                                       void *ctx);

/**
 * @brief  Enable dumping original AI source PCM data.
 *
 *         The source opens `DIR/src.pcm` when it is opened and closes the file
 *         when the source is closed. The directory must already exist.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  dir      Existing output directory.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If dir is invalid or overly long
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If dump configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_enable_dump(esp_capture_service_t *capture,
                                                       const char *dir);

/**
 * @brief  Set ALC channel gain on the AI audio source.
 *
 *         Call this before the capture service is started. The gain is cached
 *         and applied every time the AI source starts, so it persists across
 *         stop/start cycles. Setting the same channel again overwrites the
 *         cached value.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  channel  Target channel index.
 * @param[in]  gain     ALC gain in dB.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If AI source support is disabled
 *       - Others                 If ALC gain configuration fails
 */
esp_err_t esp_capture_service_ai_audio_src_set_alc_gain(esp_capture_service_t *capture,
                                                        int channel,
                                                        float gain);

/**
 * @brief  Manually enter the AFE wakeup state.
 *
 *         Equivalent to a wake-word detection. Call after the capture service
 *         has started. Requires the compact AFE element (`ai_afe`).
 *
 * @note  Not ISR-safe.
 *
 * @param[in]  capture  Audio capture service handle.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is not running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If the AFE element is not present
 *       - ESP_ERR_TIMEOUT        If the AFE command timed out
 *       - Others                 If the AFE command failed
 */
esp_err_t esp_capture_service_ai_audio_src_trigger_wakeup(esp_capture_service_t *capture);

/**
 * @brief  Manually leave the AFE wakeup state.
 *
 *         Call after the capture service has started. Requires the compact AFE
 *         element (`ai_afe`).
 *
 * @note  Not ISR-safe.
 *
 * @param[in]  capture  Audio capture service handle.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is not running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If the AFE element is not present
 *       - ESP_ERR_TIMEOUT        If the AFE command timed out
 *       - Others                 If the AFE command failed
 */
esp_err_t esp_capture_service_ai_audio_src_trigger_sleep(esp_capture_service_t *capture);

/**
 * @brief  Keep the AFE in wakeup state without automatic timeout.
 *
 *         Use with a hold-to-talk button: enable on press after
 *         `trigger_wakeup`, disable on release before `trigger_sleep`.
 *         Call after the capture service has started.
 *
 * @note  Not ISR-safe.
 *
 * @param[in]  capture  Audio capture service handle.
 * @param[in]  enable   True to stay awake, false to allow wakeup timeout.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  If the capture service is not running
 *       - ESP_ERR_NOT_FOUND      If the AI source is unavailable
 *       - ESP_ERR_NOT_SUPPORTED  If the AFE element is not present
 *       - ESP_ERR_TIMEOUT        If the AFE command timed out
 *       - Others                 If the AFE command failed
 */
esp_err_t esp_capture_service_ai_audio_src_keep_awake(esp_capture_service_t *capture, bool enable);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
