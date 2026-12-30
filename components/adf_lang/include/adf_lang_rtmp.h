/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdint.h>

#include "adf_lang_stream.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default RTMP configuration: pusher
 */
#define ADF_LANG_RTMP_CFG_DEFAULT()  {  \
    .role = ADF_LANG_RTMP_ROLE_SINK,    \
}

typedef adf_lang_stream_handle_t adf_lang_rtmp_handle_t;

/**
 * @brief  RTMP role
 */
typedef enum {
    ADF_LANG_RTMP_ROLE_SERVER = 0,  /*!< Local RTMP server relaying remote clients; not linkable */
    ADF_LANG_RTMP_ROLE_SRC    = 1,  /*!< Client that pulls a remote stream into a link (source) */
    ADF_LANG_RTMP_ROLE_SINK   = 2,  /*!< Client that pushes a linked stream to a remote server (sink) */
} adf_lang_rtmp_role_t;

/**
 * @brief  RTMP events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_RTMP)
 */
typedef enum {
    ADF_LANG_RTMP_EVT_PEER_CLOSED      = 1,  /*!< SRC / SINK: the remote side closed the connection */
    ADF_LANG_RTMP_EVT_CLIENT_CONNECTED = 2,  /*!< SERVER: a client connected */
    ADF_LANG_RTMP_EVT_PULLER_STARTED   = 3,  /*!< SERVER: a puller became active; `text` is the stream name */
    ADF_LANG_RTMP_EVT_PULLER_STOPPED   = 4,  /*!< SERVER: a puller went away; `text` is the stream name */
} adf_lang_rtmp_evt_t;

/**
 * @brief  RTMP create configuration
 */
typedef struct {
    adf_lang_rtmp_role_t  role;  /*!< Role */
} adf_lang_rtmp_cfg_t;

/**
 * @brief  Create an RTMP endpoint; the network must already be up before start
 *
 * @note  Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Output is NULL or cfg has an invalid role
 *       - ESP_ERR_NOT_SUPPORTED  The role is disabled in the RTMP service Kconfig
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - Others                 Error from the RTMP service
 */
esp_err_t adf_lang_rtmp_create(const adf_lang_rtmp_cfg_t *cfg, adf_lang_rtmp_handle_t *out);

/* Source compatibility for applications using the protocol-specific lifecycle names. */
#define adf_lang_rtmp_destroy           adf_lang_stream_destroy
#define adf_lang_rtmp_defer_destroy     adf_lang_stream_defer_destroy
#define adf_lang_rtmp_stop              adf_lang_stream_stop
#define adf_lang_rtmp_node              adf_lang_stream_node
#define adf_lang_rtmp_get_instance_gen  adf_lang_stream_get_instance_gen
#define adf_lang_rtmp_native            adf_lang_stream_native
#define adf_lang_rtmp_start             adf_lang_stream_start
#define adf_lang_rtmp_set_url           adf_lang_stream_set_url

#ifdef __cplusplus
}
#endif  /* __cplusplus */
