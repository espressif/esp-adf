/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_bt_audio.h"
#include "esp_bt_audio_event.h"
#include "esp_bt_audio_mic.h"
#include "esp_bt_audio_pb.h"
#include "esp_bt_audio_playback.h"
#include "esp_bt_audio_stream.h"
#include "esp_bt_audio_tel.h"
#include "esp_bt_audio_vol.h"

#include "esp_bt_service_priv.h"

#include "esp_bt_service_downlink.h"
#include "esp_bt_service_stream.h"
#include "esp_bt_service_uplink.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define BT_SERVICE_AUDIO_EVENT_STREAM_ERROR  UINT8_MAX  /*!< Internal event routing uplink stream errors to event task */

/**
 * @brief  Tracked started-stream node
 */
typedef struct bt_service_audio_tracked bt_service_audio_tracked_t;

/**
 * @brief  Operations backed by esp_bt_audio
 */
typedef struct {
    esp_err_t (*init)(esp_bt_audio_config_t *config);
    esp_err_t (*deinit)(void);
    esp_err_t (*stream_snapshot)(esp_bt_audio_stream_handle_t handle, bt_service_audio_stream_t *out);
    esp_err_t (*stream_retain)(esp_bt_audio_stream_handle_t handle);
    esp_err_t (*stream_release)(esp_bt_audio_stream_handle_t handle);
    esp_err_t (*stream_acquire_read)(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                     uint32_t wait_ms);
    esp_err_t (*stream_release_read)(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet);
    esp_err_t (*stream_acquire_write)(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                      uint32_t wanted_size);
    esp_err_t (*stream_release_write)(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                      uint32_t wait_ms);
    esp_err_t (*media_start)(void);
    esp_err_t (*media_stop)(void);
    esp_err_t (*le_set_advertising)(bool enable);
    esp_err_t (*classic_connect)(uint32_t role, uint8_t addr[6]);
    esp_err_t (*classic_disconnect)(uint32_t role, uint8_t addr[6]);
    esp_err_t (*le_connect)(uint8_t addr_type, const uint8_t addr[6], uint32_t timeout_ms);
    esp_err_t (*le_connect_cancel)(void);
    esp_err_t (*le_disconnect)(const uint8_t addr[6]);
    esp_err_t (*le_get_remote_capabilities)(uint16_t conn_handle,
                                          esp_bt_audio_le_remote_capability_snapshot_t *snapshot);
    esp_err_t (*le_unicast_start)(void);
    esp_err_t (*le_unicast_stop)(void);
    esp_err_t (*le_broadcast_source_start)(void);
    esp_err_t (*le_broadcast_source_stop)(void);
    esp_err_t (*le_broadcast_sync)(const uint8_t *broadcast_name, const uint8_t *broadcast_code,
                                   uint32_t bit_field, uint32_t timeout_ms);
    esp_err_t (*le_pa_sync_terminate)(void);
    esp_err_t (*mic_set_mute)(bool mute);
    esp_err_t (*mic_get_mute)(esp_bt_audio_mic_mute_state_t *mute);
    esp_err_t (*playback_cmd)(esp_bt_audio_media_ctrl_cmd_t cmd);
    esp_err_t (*playback_request_metadata)(uint32_t mask);
    esp_err_t (*playback_reg_notifications)(uint32_t mask);
    esp_err_t (*vol_set_absolute)(uint32_t vol);
    esp_err_t (*vol_set_relative)(bool up_down);
    esp_err_t (*vol_notify)(uint32_t vol);
    esp_err_t (*call_answer)(uint8_t idx);
    esp_err_t (*call_reject)(uint8_t idx);
    esp_err_t (*call_dial)(const char *number);
    esp_err_t (*pb_fetch)(esp_bt_audio_pb_fetch_target_t target, uint16_t start_idx, uint16_t count);
} bt_service_audio_backend_t;

/**
 * @brief  Audio module state
 */
typedef struct bt_service_audio {
    esp_bt_audio_config_t             cfg;  /*!< Roles in effect; lives until esp_bt_audio is deinitialized */
    const bt_service_audio_backend_t *backend;
    esp_bt_service_t                 *service;
    _Atomic bool                      up;                                       /*!< esp_bt_audio is initialized */
    _Atomic bool                      stopping;                                 /*!< Stop began: stream handles are no longer retained */
    bt_service_downlink_t            *downlink[BT_SERVICE_AUDIO_DOWNLINK_MAX];  /*!< One downlink per source stream */
    bt_service_uplink_t              *uplink[BT_SERVICE_AUDIO_UPLINK_MAX];      /*!< One uplink per sink stream */
    bt_service_audio_tracked_t       *tracked;                                  /*!< Streams seen STARTED and not yet reported ended */
} bt_service_audio_t;

/**
 * @brief  Package event callback; snapshots what the event carries and queues it
 *
 *         Runs on the task that reports the event and never blocks.
 *
 * @param[in]  event  Package event
 * @param[in]  data   Package event data, valid until the callback returns
 * @param[in]  ctx    Audio module state
 */
void bt_service_audio_event_cb(esp_bt_audio_event_t event, void *data, void *ctx);

/**
 * @brief  Real esp_bt_audio backend
 */
const bt_service_audio_backend_t *bt_service_audio_backend_default(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
