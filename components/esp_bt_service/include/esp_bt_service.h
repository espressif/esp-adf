/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_bt_hub.h"
#include "esp_err.h"
#include "esp_media_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default service name for esp_bt_service_create()
 */
#define ESP_BT_SERVICE_NAME  "bt"

/**
 * @brief  Length of a Bluetooth address written as "AA:BB:CC:DD:EE:FF", including the terminator
 *
 *         Every address in the public API and in event payloads uses this form.
 */
#define ESP_BT_SERVICE_ADDR_LEN  18

/**
 * @brief  Owner of the esp_bt_hub lifecycle
 */
typedef enum {
    ESP_BT_SERVICE_HOST_OWNED = 0,  /*!< start() initializes and starts the hub as needed, stop() reverses only what it did */
    ESP_BT_SERVICE_HOST_EXTERNAL,   /*!< The application owns the hub; start() requires it to be running */
} esp_bt_service_host_mode_t;

/**
 * @brief  Service create configuration
 *
 *         `host_config` is read only in ESP_BT_SERVICE_HOST_OWNED mode.
 *         Initialize NVS before creating the service in that mode.
 */
typedef struct {
    const char                 *name;         /*!< Service / event domain name; NULL uses ESP_BT_SERVICE_NAME */
    esp_bt_service_host_mode_t  host_mode;    /*!< Owner of the hub lifecycle */
    esp_bt_hub_config_t         host_config;  /*!< Device name, pairing policy and PIN passed to esp_bt_hub_init() */
} esp_bt_service_cfg_t;

/**
 * @brief  Default initializer for esp_bt_service_cfg_t
 */
#define ESP_BT_SERVICE_CFG_DEFAULT()  {          \
    .name        = ESP_BT_SERVICE_NAME,          \
    .host_mode   = ESP_BT_SERVICE_HOST_OWNED,    \
    .host_config = ESP_BT_HUB_CONFIG_DEFAULT(),  \
}

/**
 * @brief  Modules of the service, as reported in esp_bt_service_status_t
 */
typedef enum {
    ESP_BT_SERVICE_MODULE_AUDIO = 1UL << 0,  /*!< Bluetooth audio through esp_bt_audio */
    ESP_BT_SERVICE_MODULE_PAN   = 1UL << 1,  /*!< Bluetooth PAN through esp_bt_pan */
} esp_bt_service_module_t;

/**
 * @brief  Longest device name the service reports, including the terminator
 */
#define ESP_BT_SERVICE_MAX_DEV_NAME_LEN  ESP_BT_HUB_MAX_DEV_NAME_LEN

/**
 * @brief  Longest LE Audio broadcast name the service reports, including the terminator
 */
#define ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN  30

/**
 * @brief  Sentinel value for esp_bt_service_le_audio_info_t::broadcast_id when absent
 */
#define ESP_BT_SERVICE_BROADCAST_ID_INVALID  0xFFFFFFFFU

/**
 * @brief  Devices the service keeps in its device table, ESP_BT_SERVICE_MAX_DEVICES of Kconfig
 */
#define ESP_BT_SERVICE_MAX_DEVICES  CONFIG_ESP_BT_SERVICE_MAX_DEVICES

/**
 * @brief  Bluetooth technologies of a device, an event or a discovery
 */
typedef enum {
    ESP_BT_SERVICE_TECH_CLASSIC = 1UL << 0,  /*!< Classic Bluetooth */
    ESP_BT_SERVICE_TECH_LE      = 1UL << 1,  /*!< Low Energy */
    ESP_BT_SERVICE_TECH_ALL     = 3UL,       /*!< Both technologies */
} esp_bt_service_tech_t;

/**
 * @brief  LE Audio metadata learned from extended advertising reports
 */
typedef struct {
    bool      is_le_audio;                                            /*!< True when the advertisement carries LE Audio data */
    bool      pacs_included;                                          /*!< True when PACS UUID is advertised */
    bool      bass_included;                                          /*!< True when BASS UUID or service data is advertised */
    uint16_t  tmap_role;                                              /*!< Advertised TMAP role bits, 0 when absent */
    uint32_t  broadcast_id;                                           /*!< 24-bit Broadcast ID, or ESP_BT_SERVICE_BROADCAST_ID_INVALID when absent */
    char      broadcast_name[ESP_BT_SERVICE_BROADCAST_NAME_MAX_LEN];  /*!< Broadcast name, empty when absent */
} esp_bt_service_le_audio_info_t;

/**
 * @brief  One device the service found or is connected to
 */
typedef struct {
    char                            addr[ESP_BT_SERVICE_ADDR_LEN];          /*!< Device address as "AA:BB:CC:DD:EE:FF" */
    char                            name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];  /*!< Device name, empty when none was received */
    int8_t                          rssi;                                   /*!< RSSI in dBm, INT8_MIN when unknown */
    uint8_t                         addr_type;                              /*!< LE address type: 0 public, 1 random; 0 for Classic */
    uint32_t                        cod;                                    /*!< Classic class of device, 0 when unknown */
    esp_bt_service_tech_t           tech;                                   /*!< Technologies the device was seen with */
    bool                            connected;                              /*!< A profile or an LE link of this device is connected */
    esp_bt_service_le_audio_info_t  le_audio;                               /*!< LE Audio metadata from advertising */
} esp_bt_service_device_info_t;

/**
 * @brief  Service event identifiers
 *
 *         Base lifecycle changes are published separately as ESP_SERVICE_EVENT_STATE_CHANGED.
 *         Identifiers are never reused; new events take the next free value.
 *         Which module raised an event is part of its name; the payload type is listed per event.
 */
typedef enum {
    ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE = 1,            /*!< A Classic profile changed its connection state; payload: esp_bt_service_audio_profile_state_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE,                /*!< An LE peer changed its connection state; payload: esp_bt_service_audio_le_peer_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED,               /*!< A Bluetooth audio stream started; payload: esp_bt_service_audio_stream_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED,               /*!< A Bluetooth audio stream stopped; payload: esp_bt_service_audio_stream_payload_t */
    ESP_BT_SERVICE_EVENT_PAN_STATE,                          /*!< PAN became ready, stopped or failed; payload: esp_bt_service_pan_state_payload_t */
    ESP_BT_SERVICE_EVENT_PAN_LINK,                           /*!< A PAN link opened, closed or was rejected; payload: esp_bt_service_pan_link_payload_t */
    ESP_BT_SERVICE_EVENT_PAN_CONGESTION,                     /*!< A PAN link changed its congestion state; payload: esp_bt_service_pan_congestion_payload_t */
    ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED,                     /*!< PAN dropped a received packet; payload: esp_bt_service_pan_rx_dropped_payload_t */
    ESP_BT_SERVICE_EVENT_DEVICE_FOUND,                       /*!< Discovery learned the name of a device in this run; payload: esp_bt_service_device_found_payload_t */
    ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED,                  /*!< A discovery ended; payload: esp_bt_service_discovery_stopped_payload_t */
    ESP_BT_SERVICE_EVENT_PEER_CONNECTED,                     /*!< A peer connected; payload: esp_bt_service_peer_payload_t */
    ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED,                  /*!< A peer disconnected; payload: esp_bt_service_peer_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD,                    /*!< The peer sent a playback command; payload: esp_bt_service_audio_media_cmd_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS,              /*!< Playback status or position changed; payload: esp_bt_service_audio_playback_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA,            /*!< Text metadata of the current track; payload: esp_bt_service_audio_metadata_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_VOLUME,                       /*!< The peer set the absolute volume; payload: esp_bt_service_audio_volume_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP,                  /*!< The peer asked for a volume step; payload: esp_bt_service_audio_volume_step_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE,                   /*!< A call changed state; payload: esp_bt_service_audio_call_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS,                   /*!< Battery, signal, roaming, network or operator changed; payload: esp_bt_service_audio_tel_status_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT,              /*!< Number of phonebook entries about to arrive; payload: esp_bt_service_audio_phonebook_count_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY,              /*!< One phonebook or call history entry; payload: esp_bt_service_audio_phonebook_entry_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR,                 /*!< Audio to send cannot be encoded or sent; payload: esp_bt_service_audio_stream_error_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY,         /*!< LE GATT audio service discovery state changed; payload: esp_bt_service_audio_le_service_discovery_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY,         /*!< One remote LE Audio capability changed state; payload: esp_bt_service_audio_le_remote_capability_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE, /*!< Remote LE Audio capability discovery finished; payload: esp_bt_service_audio_le_remote_capabilities_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST,             /*!< Broadcast Isochronous Group sync was lost; no payload */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST,              /*!< Periodic Advertising sync was lost; no payload */
    ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED,          /*!< Unicast start rejected a connected acceptor; payload: esp_bt_service_audio_le_unicast_rejected_payload_t */
    ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE,                     /*!< Local MICP microphone mute state changed; payload: esp_bt_service_audio_mic_mute_payload_t */
} esp_bt_service_event_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_DEVICE_FOUND
 */
typedef struct {
    esp_bt_service_tech_t           tech;                                   /*!< Technology that reported the device */
    char                            addr[ESP_BT_SERVICE_ADDR_LEN];          /*!< Device address */
    char                            name[ESP_BT_SERVICE_MAX_DEV_NAME_LEN];  /*!< Device name, empty when none was received */
    int8_t                          rssi;                                   /*!< RSSI in dBm, INT8_MIN when unknown */
    uint8_t                         addr_type;                              /*!< LE address type: 0 public, 1 random; 0 for Classic */
    uint32_t                        cod;                                    /*!< Classic class of device, 0 when unknown */
    esp_bt_service_le_audio_info_t  le_audio;                               /*!< LE Audio metadata from advertising */
} esp_bt_service_device_found_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED
 */
typedef struct {
    esp_bt_service_tech_t  tech;    /*!< Technology whose discovery ended */
    esp_err_t              reason;  /*!< ESP_OK when the discovery ran to its end or was stopped on request, else the error of the stack */
} esp_bt_service_discovery_stopped_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_PEER_CONNECTED and ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED
 */
typedef struct {
    esp_bt_service_tech_t  tech;                           /*!< Technology of the peer */
    char                   addr[ESP_BT_SERVICE_ADDR_LEN];  /*!< Peer address */
    uint32_t               roles;                          /*!< Classic roles involved: ESP_BT_AUDIO_CLASSIC_ROLE_* bits; 0 for LE */
    esp_err_t              reason;                         /*!< Disconnection reason, zero when unavailable */
} esp_bt_service_peer_payload_t;

/**
 * @brief  Bluetooth service handle
 *
 *         One process hosts one instance: the modules wrap process-wide singletons.
 */
typedef struct esp_bt_service esp_bt_service_t;

/**
 * @brief  Create a Bluetooth service
 *
 *         The service is created in the INITIALIZED state without touching Bluetooth.
 *         Call esp_bt_service_apply_setup() and esp_service_start() to bring the stack up.
 *
 * @note  Modules and visibility are configured with esp_bt_service_apply_setup().
 *        Destroy with esp_bt_service_destroy().
 *
 * @param[in]   cfg          Optional configuration; NULL uses ESP_BT_SERVICE_CFG_DEFAULT()
 * @param[out]  out_service  Receives the created service handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    out_service is NULL
 *       - ESP_ERR_INVALID_STATE  Another instance already exists
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - Others                 Error returned by esp_media_service_init()
 */
esp_err_t esp_bt_service_create(const esp_bt_service_cfg_t *cfg, esp_bt_service_t **out_service);

/**
 * @brief  Destroy the service
 *
 *         Stops the service if needed, releases every resource and frees the object.
 *
 * @note  Single-owner operation after unlinking media endpoints and stopping
 *        external callers. Not for event or lifecycle callbacks. Only ESP_OK
 *        invalidates the handle; on error retain it for a destroy retry and never
 *        free it manually.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK               On success; the handle is invalid afterwards
 *       - ESP_ERR_INVALID_ARG  service is NULL
 *       - Others               Teardown failed; the instance is retained for retry
 */
esp_err_t esp_bt_service_destroy(esp_bt_service_t *service);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
