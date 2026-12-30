/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "esp_audio_types.h"
#include "esp_media_service.h"
#include "esp_service_scheduler.h"

#include "esp_lite_audio_scheduler.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_LITE_AUDIO_STREAM_RECORD    ((esp_media_stream_id_t)0)
#define ESP_LITE_AUDIO_STREAM_PLAYBACK  ((esp_media_stream_id_t)1)

#define ESP_LITE_AUDIO_AFE_NONE      (0U)
#define ESP_LITE_AUDIO_AFE_WAKEWORD  (1U << 0)

typedef struct esp_lite_audio_service esp_lite_audio_service_t;

/**
 * @brief  Domain events published via the service event hub
 */
typedef enum {
    ESP_LITE_AUDIO_EVENT_WAKEUP          = 1,  /*!< Wake word detected (no payload) */
    ESP_LITE_AUDIO_EVENT_STREAM_FINISHED = 2,  /*!< Downlink stream reached EOS (no payload) */
    ESP_LITE_AUDIO_EVENT_ERROR           = 3,  /*!< Asynchronous failure (payload: esp_err_t) */
} esp_lite_audio_event_id_t;

/**
 * @brief  Wake-word detection configuration
 */
typedef struct {
    const char *model_partition;  /*!< SR model partition label; NULL defaults to "model" */
} esp_lite_audio_wake_cfg_t;

/**
 * @brief  Audio front-end configuration
 */
typedef struct {
    uint32_t                   mask;  /*!< Bitwise OR of ESP_LITE_AUDIO_AFE_* flags */
    esp_lite_audio_wake_cfg_t  wake;  /*!< Wake-word configuration (for ESP_LITE_AUDIO_AFE_WAKEWORD) */
} esp_lite_audio_afe_cfg_t;

/**
 * @brief  Record path configuration
 */
typedef struct {
    bool                      enable;       /*!< Enable record path */
    esp_media_audio_info_t    audio_info;   /*!< Record track format (0 fields inherit top-level audio_info) */
    uint16_t                  frame_ms;     /*!< Capture and encoder frame duration in ms (5..120; 0 = 20) */
    esp_lite_audio_afe_cfg_t  afe;          /*!< Audio front-end configuration */
    int8_t                    mic_gain_db;  /*!< ADC gain in dB (0..60), -1 keeps the board setting */
} esp_lite_audio_record_cfg_t;

/**
 * @brief  Playback path configuration
 */
typedef struct {
    bool                    enable;      /*!< Enable playback and play_tone path */
    esp_media_audio_info_t  audio_info;  /*!< Optional downlink filter (0 fields auto-adapt to linked provider) */
    uint8_t                 volume;      /*!< Initial output volume (0..100) */
} esp_lite_audio_playback_cfg_t;

/**
 * @brief  Duplex lite audio service configuration
 *
 *         Initialize with ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT(). Register required
 *         codecs and extractors before start and keep them registered until destroy.
 */
typedef struct {
    const char                    *name;             /*!< Service and event domain name (NULL uses default) */
    esp_media_audio_info_t         audio_info;       /*!< Hardware ADC/DAC PCM format (rate, channel, bits) */
    esp_lite_audio_record_cfg_t    record;           /*!< Record path configuration */
    esp_lite_audio_playback_cfg_t  playback;         /*!< Playback path configuration */
    esp_service_thread_cfg_t       codec_task;       /*!< Codec and DAC output task (stack_size 0 = auto) */
    esp_service_thread_cfg_t       record_task;      /*!< Record I/O and AFE task (stack_size 0 = auto) */
    uint32_t                       queue_bytes;      /*!< Internal queue capacity in bytes (0 = 8192) */
    uint32_t                       max_frame_bytes;  /*!< Max encoded/decoded frame size in bytes (0 = 16384) */
} esp_lite_audio_service_cfg_t;

#define ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT()  {             \
    .audio_info = {                                         \
        .sample_rate     = 16000U,                          \
        .bits_per_sample = 16,                              \
        .channel         = 1,                               \
    },                                                      \
    .record = {                                             \
        .enable     = true,                                 \
        .audio_info = {                                     \
            .codec = ESP_AUDIO_TYPE_PCM,                    \
        },                                                  \
        .mic_gain_db = -1,                                  \
        .frame_ms    = 20U,                                 \
    },                                                      \
    .playback = {                                           \
        .enable = true,                                     \
        .volume = 80U,                                      \
    },                                                      \
    .codec_task = {                                         \
        .stack_size = 0U,                                   \
        .priority   = 5,                                    \
        .core_id    = ESP_SERVICE_THREAD_CORE_NO_AFFINITY,  \
    },                                                      \
    .record_task = {                                        \
        .stack_size = 0U,                                   \
        .priority   = 6,                                    \
        .core_id    = ESP_SERVICE_THREAD_CORE_NO_AFFINITY,  \
    },                                                      \
    .queue_bytes     = 8192U,                               \
    .max_frame_bytes = 16384U,                              \
}

/**
 * @brief  Create a lite audio service instance
 *
 * @note  Not ISR-safe. Serialize control calls for one instance from a single task.
 *
 * @param[in]   cfg          Configuration (NULL uses ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT())
 * @param[out]  out_service  Pointer to receive the created handle (must point to NULL)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If cfg or out_service is invalid
 *       - ESP_ERR_NOT_SUPPORTED  If a requested feature is not enabled
 *       - ESP_ERR_NO_MEM         If memory allocation fails
 *       - Others                 Error returned by media/service initialization
 */
esp_err_t esp_lite_audio_service_create(const esp_lite_audio_service_cfg_t *cfg,
                                        esp_lite_audio_service_t **out_service);

/**
 * @brief  Destroy a stopped, unlinked lite audio service instance
 *
 * @note  Stop the service, unlink both streams, and release acquired record frames first.
 *
 * @param[in,out]  service  Address of the service handle; set to NULL on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service or *service is NULL
 *       - ESP_ERR_INVALID_STATE  If running, linked on playback, or a record frame is still acquired
 *       - ESP_ERR_TIMEOUT        If a provider is still busy
 *       - Others                 Error returned by media/service deinitialization
 */
esp_err_t esp_lite_audio_service_destroy(esp_lite_audio_service_t **service);

/**
 * @brief  Enable or disable record frame delivery while ADC and AFE keep running
 *
 * @param[in]  service  Running service handle with record enabled
 * @param[in]  enabled  True to deliver newly recorded frames
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_INVALID_STATE  If record is disabled or service is not running
 */
esp_err_t esp_lite_audio_service_enable_record(esp_lite_audio_service_t *service, bool enabled);

/**
 * @brief  Set output volume for both downlink stream and tone playback
 *
 * @param[in]  service  Service handle with playback enabled
 * @param[in]  volume   Output volume percent (0..100)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL or volume exceeds 100
 *       - ESP_ERR_INVALID_STATE  If playback is disabled
 */
esp_err_t esp_lite_audio_service_set_volume(esp_lite_audio_service_t *service, uint8_t volume);

/**
 * @brief  Enable or disable downlink stream playback
 *
 * @note  Disabling aborts any in-flight downlink frame and drains queued frames
 *         without decoding or emitting STREAM_FINISHED. Does not affect play_tone().
 *
 * @param[in]  service  Service handle with playback enabled
 * @param[in]  enable   True to play frames from the linked provider (default: true)
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If service is NULL
 *       - ESP_ERR_INVALID_STATE  If playback is disabled
 */
esp_err_t esp_lite_audio_service_enable_playback(esp_lite_audio_service_t *service, bool enable);

/**
 * @brief  Play a local audio file or file:// URI synchronously until completion
 *
 * @note  Blocks until all decoded PCM is written to the DAC (or stopped/failed).
 *        Concurrent calls are serialized in arrival order. Downlink stream playback
 *        is paused while a tone is playing.
 *
 * @param[in]  service  Running service handle with playback enabled
 * @param[in]  path     Absolute VFS path or file:// URI
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If arguments or path syntax are invalid
 *       - ESP_ERR_INVALID_STATE  If stopped, playback disabled, or stopped mid-play
 *       - ESP_ERR_NOT_FOUND      If the file cannot be opened
 *       - ESP_ERR_NOT_SUPPORTED  If the audio format or codec is not supported
 *       - ESP_ERR_NO_MEM         If memory allocation fails
 *       - ESP_ERR_INVALID_SIZE   If one frame exceeds max_frame_bytes
 *       - ESP_FAIL               If reading, decoding, or writing the audio file fails
 */
esp_err_t esp_lite_audio_service_play_tone(esp_lite_audio_service_t *service, const char *path);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
