/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "adf_lang_stream.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default RTSP configuration: client player over UDP
 */
#define ADF_LANG_RTSP_CFG_DEFAULT()  {     \
    .role       = ADF_LANG_RTSP_ROLE_SRC,  \
    .tcp        = false,                   \
    .video_only = false,                   \
    .local_port = 0,                       \
}

typedef adf_lang_stream_handle_t adf_lang_rtsp_handle_t;

/**
 * @brief  RTSP role
 */
typedef enum {
    ADF_LANG_RTSP_ROLE_SERVER = 0,  /*!< Local RTSP server fed by a link; one remote client pulls (sink) */
    ADF_LANG_RTSP_ROLE_SRC    = 1,  /*!< Client that plays a remote stream into a link (source) */
    ADF_LANG_RTSP_ROLE_SINK   = 2,  /*!< Client that pushes a linked stream to a remote server (sink) */
} adf_lang_rtsp_role_t;

/**
 * @brief  RTSP events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_RTSP, `value` is the native RTSP state)
 */
typedef enum {
    ADF_LANG_RTSP_EVT_OPTIONS    = 1,  /*!< OPTIONS completed */
    ADF_LANG_RTSP_EVT_ANNOUNCE   = 2,  /*!< ANNOUNCE completed (SINK) */
    ADF_LANG_RTSP_EVT_DESCRIBING = 3,  /*!< DESCRIBE sent (SRC) */
    ADF_LANG_RTSP_EVT_DESCRIBE   = 4,  /*!< DESCRIBE completed (SRC) */
    ADF_LANG_RTSP_EVT_SETUP      = 5,  /*!< Media SETUP completed */
    ADF_LANG_RTSP_EVT_PLAY       = 6,  /*!< Playing (SRC, or a client of SERVER) */
    ADF_LANG_RTSP_EVT_RECORD     = 7,  /*!< Recording (SINK) */
    ADF_LANG_RTSP_EVT_TEARDOWN   = 8,  /*!< Session ended */
} adf_lang_rtsp_evt_t;

/**
 * @brief  RTSP create configuration
 */
typedef struct {
    adf_lang_rtsp_role_t  role;        /*!< Role */
    bool                  tcp;         /*!< Use TCP for RTP when true, UDP otherwise */
    bool                  video_only;  /*!< SRC only. Do not negotiate an audio track */
    uint16_t              local_port;  /*!< SERVER port, 0 uses 554 */
} adf_lang_rtsp_cfg_t;

/**
 * @brief  Create an RTSP endpoint; the network must already be up before start
 *
 * @note  Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Output is NULL or cfg has an invalid role
 *       - ESP_ERR_NOT_SUPPORTED  The role is disabled in the RTSP service Kconfig
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - ESP_FAIL               Endpoint setup failed
 *       - Others                 Error from the RTSP service
 */
esp_err_t adf_lang_rtsp_create(const adf_lang_rtsp_cfg_t *cfg, adf_lang_rtsp_handle_t *out);

/* Source compatibility for applications using the protocol-specific lifecycle names. */
#define adf_lang_rtsp_destroy           adf_lang_stream_destroy
#define adf_lang_rtsp_defer_destroy     adf_lang_stream_defer_destroy
#define adf_lang_rtsp_stop              adf_lang_stream_stop
#define adf_lang_rtsp_node              adf_lang_stream_node
#define adf_lang_rtsp_get_instance_gen  adf_lang_stream_get_instance_gen
#define adf_lang_rtsp_native            adf_lang_stream_native
#define adf_lang_rtsp_start             adf_lang_stream_start
#define adf_lang_rtsp_set_url           adf_lang_stream_set_url

#ifdef __cplusplus
}
#endif  /* __cplusplus */
