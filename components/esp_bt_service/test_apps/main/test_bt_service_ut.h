/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "sdkconfig.h"

#include "unity.h"

#include "esp_bt_service.h"
#include "esp_bt_service_ops.h"

#include "esp_bt_service_priv.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/* The fake stack can discover with both technologies, so both GAP domains are subscribed. */
#define UT_GAP_SUBSCRIBE    "gap_subscribe_cls,gap_subscribe_le"
#define UT_GAP_UNSUBSCRIBE  "gap_unsubscribe_le,gap_unsubscribe_cls,"

/**
 * @brief  Last payload of each service event, kept by the shared subscriber of the tests
 */
typedef struct {
    volatile int                                    count;          /*!< Events received so far */
    volatile uint32_t                               stream_errors;  /*!< ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR received so far */
    esp_bt_service_audio_profile_state_payload_t    profile;        /*!< ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE */
    esp_bt_service_audio_le_peer_payload_t          le_peer;        /*!< ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE */
    uint16_t                                        stream_event;   /*!< Last stream event id (STARTED or STOPPED) */
    esp_bt_service_audio_stream_payload_t           stream;         /*!< Stream started and stopped */
    esp_bt_service_audio_stream_error_payload_t     stream_error;   /*!< ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR */
    esp_bt_service_device_found_payload_t           found;          /*!< ESP_BT_SERVICE_EVENT_DEVICE_FOUND */
    esp_bt_service_discovery_stopped_payload_t      stopped;        /*!< ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED */
    esp_bt_service_peer_payload_t                   peer;           /*!< Peer connected and disconnected */
    esp_bt_service_audio_media_cmd_payload_t        media_cmd;      /*!< ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD */
    esp_bt_service_audio_playback_payload_t         playback;       /*!< ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS */
    esp_bt_service_audio_metadata_payload_t         metadata;       /*!< ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA */
    esp_bt_service_audio_volume_payload_t           volume;         /*!< ESP_BT_SERVICE_EVENT_AUDIO_VOLUME */
    esp_bt_service_audio_volume_step_payload_t      volume_step;    /*!< ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP */
    esp_bt_service_audio_call_payload_t             call;           /*!< ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE */
    esp_bt_service_audio_tel_status_payload_t       tel;            /*!< ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS */
    esp_bt_service_audio_phonebook_count_payload_t             pb_count;          /*!< ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT */
    esp_bt_service_audio_phonebook_entry_payload_t             pb_entry;          /*!< ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY */
    esp_bt_service_audio_le_service_discovery_payload_t        le_disc;           /*!< ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY */
    esp_bt_service_audio_le_remote_capability_payload_t        le_cap;            /*!< ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY */
    esp_bt_service_audio_le_remote_capabilities_payload_t      le_caps_complete;  /*!< ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE */
    esp_bt_service_audio_le_unicast_rejected_payload_t         le_uc_rejected;    /*!< ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED */
    esp_bt_service_audio_mic_mute_payload_t                    mic_mute;          /*!< ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE */
    uint32_t                                                   big_sync_lost;     /*!< Count of ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST */
    uint32_t                                                   pa_sync_lost;      /*!< Count of ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    esp_bt_service_pan_state_payload_t       pan_state;       /*!< ESP_BT_SERVICE_EVENT_PAN_STATE */
    esp_bt_service_pan_link_payload_t        pan_link;        /*!< ESP_BT_SERVICE_EVENT_PAN_LINK */
    esp_bt_service_pan_congestion_payload_t  pan_congestion;  /*!< ESP_BT_SERVICE_EVENT_PAN_CONGESTION */
    esp_bt_service_pan_rx_dropped_payload_t  pan_rx_dropped;  /*!< ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED */
#endif                                                        /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
} ut_events_t;

/**
 * @brief  Service of the running test
 *
 * @return
 *       - Handle  NULL when the test has not created one or has destroyed it
 */
esp_bt_service_t *ut_service(void);

/**
 * @brief  Payloads received by the shared subscriber
 *
 * @return
 *       - Event  store, never NULL
 */
ut_events_t *ut_events(void);

/**
 * @brief  Setup scratch buffer of the running test
 *
 *         Edit it and pass it to the service with ut_apply().
 *
 * @return
 *       - Setup  never NULL
 */
esp_bt_service_setup_t *ut_setup(void);

/**
 * @brief  Start every test from a stopped fake stack
 *
 *         Called from setUp().
 */
void ut_prepare(void);

/**
 * @brief  Create a service with the fake backends and the default name
 *
 * @param[in]  mode  Owner of the hub lifecycle
 */
void ut_create(esp_bt_service_host_mode_t mode);

/**
 * @brief  Destroy the service of the running test
 */
void ut_destroy(void);

/**
 * @brief  Pass ut_setup() to the service
 */
void ut_apply(void);

/**
 * @brief  Select the audio roles and the visibility, and pass them to the service
 *
 * @param[in]  classic_roles  ESP_BT_AUDIO_CLASSIC_ROLE_* bits, 0 for none
 * @param[in]  le_roles       ESP_BT_AUDIO_LE_ROLE_* bits, 0 for none
 * @param[in]  connectable    Accept incoming connections
 * @param[in]  discoverable   Be discoverable
 */
void ut_set_roles(uint32_t classic_roles, uint32_t le_roles, bool connectable, bool discoverable);

/**
 * @brief  Start the service and expect success
 */
void ut_start(void);

/**
 * @brief  Stop the service and expect success
 */
void ut_stop(void);

/**
 * @brief  Subscribe the shared event subscriber
 */
void ut_subscribe(void);

/**
 * @brief  Wait for the shared subscriber to receive an event count
 *
 * @param[in]  count  Events to wait for; the test fails on timeout
 */
void ut_wait_events(int count);

/**
 * @brief  Compare the recorded backend calls with a comma separated list
 *
 * @param[in]  expected  Expected sequence, "" for none
 */
void ut_expect_calls(const char *expected);

/**
 * @brief  Check that the recorded backend calls contain a comma separated sequence
 *
 * @param[in]  expected  Sequence that must appear
 */
void ut_expect_calls_contain(const char *expected);

/**
 * @brief  Compare a status snapshot with the expected lifecycle state
 *
 * @param[in]  state       Service state
 * @param[in]  host_state  Hub state
 * @param[in]  modules_up  esp_bt_service_module_t bits of the started modules
 */
void ut_expect_state(esp_service_state_t state, esp_bt_hub_state_t host_state, uint32_t modules_up);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
