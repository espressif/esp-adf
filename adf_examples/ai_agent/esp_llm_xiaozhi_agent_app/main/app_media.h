/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_capture_service.h"
#include "esp_err.h"
#include "esp_llm_xiaozhi.h"
#include "esp_player_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/* Stream 0 is the LLM downlink. Stream 1 is the local prompt. */
#define APP_MEDIA_TTS_STREAM     ((esp_media_stream_id_t)0)
#define APP_MEDIA_PROMPT_STREAM  ((esp_media_stream_id_t)1)

/* Korvo-2 ES7210. 0xff uses the last ADC slot as the AEC reference. */
#define APP_MEDIA_MIC_GAIN_DB  32.0f
#define APP_MEDIA_REF_GAIN_DB  20.0f
#define APP_MEDIA_REF_CHANNEL  0xff

/**
 * @brief  Board audio owned by the agent
 *
 *         Zero this before app_media_open(). Capture and the player are owned
 *         here. The LLM pointer is only borrowed while the graph is linked.
 */
typedef struct {
    esp_capture_service_t *capture;
    esp_player_service_t  *player;
    esp_llm_service_t     *llm;
    bool                   player_on;
    bool                   scheduler_on;
    bool                   board_on;
} app_media_t;

/**
 * @brief  Open the ADC, DAC, capture, and 2-stream player and start the player
 *
 *         Keeps capture and the LLM unlinked and stopped while allowing local
 *         prompts to play. Not thread-safe. Not ISR-safe.
 *
 * @param[in,out]  media   Zeroed media owned by the caller
 * @param[in]      xz_cfg  Xiaozhi stream configuration; caller retains ownership
 * @param[in]      volume  Initial output volume, 0 through 100
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If media or xz_cfg is NULL, or volume is above 100
 *       - ESP_ERR_INVALID_STATE  If media was already opened
 *       - Others                 Error returned by the board or a media service
 */
esp_err_t app_media_open(app_media_t *media, const esp_llm_xiaozhi_cfg_t *xz_cfg, uint8_t volume);

/**
 * @brief  Link capture to the LLM to the player, then start capture and the LLM
 *
 *         The player is started here when it is not already running. On failure
 *         the graph is stopped. Not thread-safe. Not ISR-safe.
 *
 * @param[in,out]  media  Media from app_media_open()
 * @param[in]      llm    Caller-owned LLM; this function does not destroy it
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If media or llm is NULL
 *       - ESP_ERR_INVALID_STATE  If the graph is already linked
 *       - Others                 Error returned by link or service startup
 */
esp_err_t app_media_start(app_media_t *media, esp_llm_service_t *llm);

/**
 * @brief  Stop capture, the LLM, and the player, then unlink them
 *
 *         A NULL media pointer is already stopped. Not thread-safe. Not ISR-safe.
 *
 * @param[in,out]  media  Media from app_media_open()
 *
 * @return
 *       - ESP_OK  On success, including when nothing was started
 *       - Others  First error returned while stopping or unlinking
 */
esp_err_t app_media_stop(app_media_t *media);

/**
 * @brief  Stop the graph and release the board, capture, and player
 *
 *         The borrowed LLM is not destroyed. Safe to call on a zeroed struct.
 *         Not thread-safe. Not ISR-safe.
 *
 * @param[in,out]  media  Media from app_media_open(); cleared on return
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If media is NULL
 *       - Others               First error returned while stopping or destroying
 */
esp_err_t app_media_close(app_media_t *media);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
