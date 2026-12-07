/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_bt_audio_defs.h"
#include "esp_bt_audio_event.h"
#include "esp_bt_audio_mic.h"
#include "esp_bt_audio_pb.h"
#include "esp_bt_audio_playback.h"
#include "esp_bt_audio_stream.h"
#include "esp_bt_audio_tel.h"
#include "esp_bt_audio_vol.h"

#include "esp_bt_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Media streams of the audio module
 *
 *         An audio stream of esp_bt_audio maps to one of these by direction and audio
 *         context, and is reported as ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and
 *         ..._STOPPED. The two source streams deliver 16-bit interleaved PCM received
 *         from the peer, and the two sink streams take 16-bit interleaved PCM to send.
 *         Classic SBC/AAC and LE Audio LC3 streams are transcoded to and from 16-bit
 *         interleaved PCM. Dual mono LE Audio media streams (Front Left and Front Right)
 *         are merged into one stereo PCM stream on downlink and split from one stereo
 *         PCM stream on uplink.
 */
#define ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA  ((esp_media_stream_id_t)0)  /*!< Source: received media, 48 kHz stereo */
#define ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE  ((esp_media_stream_id_t)1)  /*!< Source: received call audio, 16 kHz mono */
#define ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE  ((esp_media_stream_id_t)2)  /*!< Sink: call audio to send, 16 kHz mono */
#define ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA  ((esp_media_stream_id_t)3)  /*!< Sink: media to send, 48 kHz stereo */

/**
 * @brief  Audio module setup applied before start
 *
 *         `classic` selects the Classic roles and `le` the LE Audio configuration.
 *         A zero `roles` field leaves that technology out; nothing is enabled by default.
 */
typedef struct {
    esp_bt_audio_classic_cfg_t  classic;  /*!< Classic roles: ESP_BT_AUDIO_CLASSIC_ROLE_* bits */
    esp_bt_audio_le_cfg_t       le;       /*!< LE Audio configuration */
} esp_bt_service_audio_setup_t;

/**
 * @brief  Default initializer for esp_bt_service_audio_setup_t
 */
#define ESP_BT_SERVICE_AUDIO_SETUP_DEFAULT()  {  \
    .classic = {0},                              \
    .le      = {0},                              \
}

/**
 * @brief  LE Audio Broadcast Sink sync configuration
 */
typedef struct {
    const char  *broadcast_name;      /*!< Target broadcast name, or NULL to sync by discovered broadcast ID */
    uint8_t      broadcast_code[16];  /*!< 16-byte broadcast code for encrypted BIG */
    bool         encrypted;           /*!< True when `broadcast_code` should be supplied for decryption */
    uint32_t     bis_sync;            /*!< BIS sync bitfield; 0 uses no preference (sync all matching BIS) */
    uint32_t     timeout_ms;          /*!< Scan and sync timeout in ms; 0 uses esp_bt_audio default */
} esp_bt_service_audio_le_broadcast_sync_cfg_t;

/**
 * @brief  Default initializer for esp_bt_service_audio_le_broadcast_sync_cfg_t
 */
#define ESP_BT_SERVICE_AUDIO_LE_BROADCAST_SYNC_CFG_DEFAULT()  {  \
    .broadcast_name = NULL,                                      \
    .broadcast_code = {0},                                       \
    .encrypted      = false,                                     \
    .bis_sync       = 0,                                         \
    .timeout_ms     = 0,                                         \
}

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE
 */
typedef struct {
    uint32_t                              role;                           /*!< Local profile: ESP_BT_AUDIO_CLASSIC_ROLE_* */
    esp_bt_audio_classic_profile_state_t  state;                          /*!< Profile connection state */
    char                                  addr[ESP_BT_SERVICE_ADDR_LEN];  /*!< Remote address */
    uint32_t                              reason;                         /*!< Backend status or disconnection reason, zero when unavailable */
} esp_bt_service_audio_profile_state_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE
 */
typedef struct {
    esp_bt_audio_le_peer_state_t  state;                          /*!< LE peer connection state */
    char                          addr[ESP_BT_SERVICE_ADDR_LEN];  /*!< Remote address */
    uint16_t                      conn_handle;                    /*!< LE ACL handle, UINT16_MAX before the ACL is up */
    int32_t                       reason;                         /*!< Host, controller or security status, zero on success */
} esp_bt_service_audio_le_peer_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY
 */
typedef struct {
    uint16_t                                   conn_handle;  /*!< LE ACL handle */
    esp_bt_audio_le_service_discovery_state_t  state;        /*!< Current GATT service discovery state */
    int32_t                                    status;       /*!< Backend status, zero on success */
} esp_bt_service_audio_le_service_discovery_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY
 */
typedef struct {
    uint16_t                                  conn_handle;  /*!< LE ACL handle */
    esp_bt_audio_le_remote_capability_t       capability;   /*!< Remote capability whose state changed */
    esp_bt_audio_le_capability_state_t        state;        /*!< Capability discovery state */
    int32_t                                   status;       /*!< Backend status; zero for available, unavailable or skipped */
    esp_bt_audio_le_remote_capability_data_t  data;         /*!< Capability-specific data; valid when state is available */
} esp_bt_service_audio_le_remote_capability_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE
 */
typedef esp_bt_audio_le_remote_capability_snapshot_t esp_bt_service_audio_le_remote_capabilities_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED
 */
typedef struct {
    uint16_t                              conn_handle;  /*!< LE ACL handle of the rejected acceptor */
    esp_bt_audio_unicast_reject_reason_t  reason;       /*!< Why this acceptor was rejected */
} esp_bt_service_audio_le_unicast_rejected_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE
 */
typedef struct {
    esp_bt_audio_mic_mute_state_t  mute;  /*!< Current microphone mute state */
} esp_bt_service_audio_mic_mute_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED
 */
typedef struct {
    esp_media_stream_id_t          stream;       /*!< Service media stream this stream is attached to */
    esp_bt_audio_stream_profile_t  profile;      /*!< Bluetooth profile carrying the stream */
    esp_bt_audio_stream_dir_t      direction;    /*!< SINK when the device receives, SOURCE when it sends */
    uint32_t                       context;      /*!< esp_bt_audio_stream_context_t bits */
    uint32_t                       codec;        /*!< ESP_FOURCC_* of the negotiated codec, 0 when unknown */
    uint32_t                       sample_rate;  /*!< Sample rate in Hz */
    uint8_t                        channels;     /*!< Channel count */
    uint8_t                        bits;         /*!< Bits per sample */
    uint32_t                       locations;    /*!< Audio channel location bitmask (ESP_BT_AUDIO_AUDIO_LOC_*) */
} esp_bt_service_audio_stream_payload_t;

/**
 * @brief  Why audio to send is not encoded and sent
 */
typedef enum {
    ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE = 0,  /*!< A stream to send started while no PCM source is linked */
    ESP_BT_SERVICE_AUDIO_STREAM_ERROR_FORMAT,         /*!< The linked source does not deliver the PCM of the stream */
    ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE,         /*!< The negotiated codec is not supported or its encoder failed */
    ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND,           /*!< esp_bt_audio refused the encoded audio */
} esp_bt_service_audio_stream_error_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR
 *
 *         Published once per stream while a failure cause lasts, and published again
 *         if the stream recovers and the same cause recurs. Call audio is sent without
 *         this audio; media to send is silent at the peer.
 */
typedef struct {
    esp_media_stream_id_t                stream;  /*!< Service media stream that is not fed: UL_VOICE or UL_MEDIA */
    esp_bt_service_audio_stream_error_t  error;   /*!< What went wrong */
} esp_bt_service_audio_stream_error_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD
 */
typedef struct {
    esp_bt_audio_media_ctrl_cmd_t  cmd;  /*!< Command the peer sent */
} esp_bt_service_audio_media_cmd_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS
 */
typedef struct {
    uint32_t  event;        /*!< esp_bt_audio_playback_event_mask_t bits */
    uint32_t  status;       /*!< esp_bt_audio_playback_status_t; valid with ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_STATUS_CHANGE */
    uint32_t  position_ms;  /*!< Track position; valid with ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_POS_CHANGED */
} esp_bt_service_audio_playback_payload_t;

/**
 * @brief  Longest metadata text the service reports, including the terminator
 */
#define ESP_BT_SERVICE_AUDIO_METADATA_MAX_LEN  128

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA
 */
typedef struct {
    uint32_t  type;                                          /*!< esp_bt_audio_playback_metadata_mask_t */
    char      value[ESP_BT_SERVICE_AUDIO_METADATA_MAX_LEN];  /*!< Text, truncated to fit */
} esp_bt_service_audio_metadata_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_VOLUME
 */
typedef struct {
    esp_bt_audio_stream_context_t  context;  /*!< Audio context the volume applies to */
    bool                           mute;     /*!< True when the peer muted the output */
    uint8_t                        volume;   /*!< Absolute volume level, 0 to 100 */
} esp_bt_service_audio_volume_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP
 */
typedef struct {
    esp_bt_audio_stream_context_t  context;  /*!< Audio context the step applies to */
    bool                           up;       /*!< True for one step up, false for one step down */
} esp_bt_service_audio_volume_step_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE
 */
typedef struct {
    esp_bt_audio_tech_t        tech;                                    /*!< Technology that carries the call */
    esp_bt_audio_call_dir_t    direction;                               /*!< Call direction */
    esp_bt_audio_call_state_t  state;                                   /*!< Call state */
    uint8_t                    index;                                   /*!< Call index; 0 for Classic */
    char                       uri[ESP_BT_AUDIO_CALL_URI_MAX_LEN + 1];  /*!< Number or URI, empty when none */
} esp_bt_service_audio_call_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS
 *
 *         Only the field that belongs to `type` is set; the others are zero.
 */
typedef struct {
    esp_bt_audio_tech_t       tech;                                          /*!< Technology that reported the status */
    esp_bt_audio_tel_event_t  type;                                          /*!< Which status changed */
    int8_t                    signal;                                        /*!< Signal strength, for ESP_BT_AUDIO_TEL_STATUS_SIGNAL_STRENGTH */
    uint8_t                   battery;                                       /*!< Battery level 0..100, for ESP_BT_AUDIO_TEL_STATUS_BATTERY */
    bool                      active;                                        /*!< Roaming active or network available, for ..._ROAMING and ..._NETWORK */
    char                      operator[ESP_BT_AUDIO_TEL_OPERATOR_NAME_LEN];  /*!< Operator name, for ESP_BT_AUDIO_TEL_STATUS_OPERATOR */
} esp_bt_service_audio_tel_status_payload_t;

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT
 */
typedef struct {
    uint16_t  count;  /*!< Entries about to arrive as ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY */
} esp_bt_service_audio_phonebook_count_payload_t;

/**
 * @brief  List a phonebook entry belongs to
 */
typedef enum {
    ESP_BT_SERVICE_AUDIO_PHONEBOOK = 0,  /*!< Phonebook */
    ESP_BT_SERVICE_AUDIO_CALL_INCOMING,  /*!< Received calls */
    ESP_BT_SERVICE_AUDIO_CALL_OUTGOING,  /*!< Dialled calls */
    ESP_BT_SERVICE_AUDIO_CALL_MISSED,    /*!< Missed calls */
    ESP_BT_SERVICE_AUDIO_CALL_OTHER,     /*!< Call history of another kind */
} esp_bt_service_audio_pb_kind_t;

/**
 * @brief  Longest entry name the service reports, including the terminator
 */
#define ESP_BT_SERVICE_AUDIO_PB_NAME_MAX_LEN  64

/**
 * @brief  Longest number the service reports, including the terminator
 */
#define ESP_BT_SERVICE_AUDIO_PB_NUMBER_MAX_LEN  32

/**
 * @brief  Length of a call time "YYYYMMDDTHHMMSSZ", including the terminator
 */
#define ESP_BT_SERVICE_AUDIO_PB_TIME_LEN  17

/**
 * @brief  Payload for ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY
 */
typedef struct {
    esp_bt_service_audio_pb_kind_t  kind;                                            /*!< List the entry belongs to */
    char                            name[ESP_BT_SERVICE_AUDIO_PB_NAME_MAX_LEN];      /*!< Full name, empty when none */
    char                            number[ESP_BT_SERVICE_AUDIO_PB_NUMBER_MAX_LEN];  /*!< First number, empty when none */
    char                            time[ESP_BT_SERVICE_AUDIO_PB_TIME_LEN];          /*!< Call time, empty for phonebook entries */
} esp_bt_service_audio_phonebook_entry_payload_t;

/**
 * @brief  Connect Classic profiles to a device
 *
 *         Connects every given role, one after the other, and stops at the first
 *         role that fails. The result of each attempt is reported as
 *         ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  addr     Device address as "AA:BB:CC:DD:EE:FF"
 * @param[in]  roles    ESP_BT_AUDIO_CLASSIC_ROLE_* bits of the profiles to connect
 *
 * @return
 *       - ESP_OK                 Every role started connecting
 *       - ESP_ERR_INVALID_ARG    service is NULL, `addr` is not an address, or `roles` is 0
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_SUPPORTED  A role is not built into esp_bt_audio
 *       - Others                 Error returned by the first role that failed
 */
esp_err_t esp_bt_service_audio_connect_classic(esp_bt_service_t *service, const char *addr, uint32_t roles);

/**
 * @brief  Disconnect Classic profiles from a device
 *
 *         Disconnects every given role, one after the other, and stops at the first
 *         role that fails.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  addr     Device address as "AA:BB:CC:DD:EE:FF"
 * @param[in]  roles    ESP_BT_AUDIO_CLASSIC_ROLE_* bits of the profiles to disconnect
 *
 * @return
 *       - ESP_OK                 Every role started disconnecting
 *       - ESP_ERR_INVALID_ARG    service is NULL, `addr` is not an address, or `roles` is 0
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_SUPPORTED  A role is not built into esp_bt_audio
 *       - Others                 Error returned by the first role that failed
 */
esp_err_t esp_bt_service_audio_disconnect_classic(esp_bt_service_t *service, const char *addr, uint32_t roles);

/**
 * @brief  Start sending media to the connected A2DP headset
 *
 *         Needs the A2DP source role and a headset that is connected with it. The
 *         stream is reported as ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and is fed
 *         from ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA from then on.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Stream is starting
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or the A2DP source role is not set up
 *       - ESP_ERR_NOT_SUPPORTED  The A2DP source is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_media_start(esp_bt_service_t *service);

/**
 * @brief  Stop sending media to the A2DP headset
 *
 *         The stream is reported as ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Stream is stopping
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, the A2DP source role is not set up,
 *                                or no stream is being sent
 *       - ESP_ERR_NOT_SUPPORTED  The A2DP source is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_media_stop(esp_bt_service_t *service);

/**
 * @brief  Connect to an LE Audio device
 *
 *         The result is reported as ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service     Service handle
 * @param[in]  addr        Device address as "AA:BB:CC:DD:EE:FF"
 * @param[in]  addr_type   LE address type: 0 public, 1 random
 * @param[in]  timeout_ms  Connection timeout; 0 uses the default of esp_bt_audio
 *
 * @return
 *       - ESP_OK                 Connection attempt started
 *       - ESP_ERR_INVALID_ARG    service is NULL, `addr` is not an address, or `addr_type` is greater than 1
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_SUPPORTED  LE Audio is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_connect_le(esp_bt_service_t *service, const char *addr, uint8_t addr_type,
                                          uint32_t timeout_ms);

/**
 * @brief  Cancel a pending LE Audio connection attempt
 *
 *         Has no effect when the ACL link is already established.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Cancellation succeeded or ACL is already established
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_SUPPORTED  LE Audio is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_connect_cancel(esp_bt_service_t *service);

/**
 * @brief  Disconnect an LE Audio device
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  addr     Device address as "AA:BB:CC:DD:EE:FF"
 *
 * @return
 *       - ESP_OK                 Disconnection started
 *       - ESP_ERR_INVALID_ARG    service is NULL or `addr` is not an address
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_SUPPORTED  LE Audio is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_disconnect_le(esp_bt_service_t *service, const char *addr);

/**
 * @brief  Get the remote capability discovery snapshot for a connected LE peer
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]   service       Service handle
 * @param[in]   conn_handle   LE ACL connection handle
 * @param[out]  out_snapshot  Receives the capability snapshot on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service or out_snapshot is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - ESP_ERR_NOT_FOUND      conn_handle is not connected
 *       - ESP_ERR_NOT_SUPPORTED  LE Audio is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_get_remote_capabilities(esp_bt_service_t *service, uint16_t conn_handle,
                                                          esp_bt_audio_le_remote_capability_snapshot_t *out_snapshot);

/**
 * @brief  Start sending media via LE Audio Unicast Client
 *
 *         Needs the LE Unicast Client role and a GATT-ready peer. Streams are
 *         reported as ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and fed from
 *         ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Unicast start request accepted
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or peer is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Unicast Client is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_unicast_start(esp_bt_service_t *service);

/**
 * @brief  Stop LE Audio Unicast Client streaming and release ASEs
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Unicast stopped
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or unicast client is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Unicast Client is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_unicast_stop(esp_bt_service_t *service);

/**
 * @brief  Start LE Audio Broadcast Source streaming
 *
 *         Needs the LE Broadcast Source role. BIS streams are reported as
 *         ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and fed from
 *         ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Broadcast source started
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or broadcast source is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Broadcast Source is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_broadcast_source_start(esp_bt_service_t *service);

/**
 * @brief  Stop LE Audio Broadcast Source streaming
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Broadcast source stopped
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or broadcast source is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Broadcast Source is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_broadcast_source_stop(esp_bt_service_t *service);

/**
 * @brief  Start syncing to an LE Audio broadcast as Broadcast Sink
 *
 *         Stops any active service LE discovery first so esp_bt_audio can hold
 *         the LE scan lease. Received BIS streams are reported as
 *         ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and delivered through
 *         ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  cfg      Optional sync configuration; NULL uses ESP_BT_SERVICE_AUDIO_LE_BROADCAST_SYNC_CFG_DEFAULT()
 *
 * @return
 *       - ESP_OK                 Broadcast sync started
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or broadcast sink is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Broadcast Sink is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_broadcast_sync(esp_bt_service_t *service,
                                                 const esp_bt_service_audio_le_broadcast_sync_cfg_t *cfg);

/**
 * @brief  Terminate LE Audio Periodic Advertising and BIG sync
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 *
 * @return
 *       - ESP_OK                 Broadcast sync terminated
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or broadcast sink is not ready
 *       - ESP_ERR_NOT_SUPPORTED  LE Broadcast Sink is not built into esp_bt_audio
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_le_broadcast_sync_stop(esp_bt_service_t *service);

/**
 * @brief  Mute or unmute the local LE Audio MICP microphone device
 *
 *         The resulting mute state is reported as ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  mute     True to mute, false to unmute
 *
 * @return
 *       - ESP_OK                 Mute request sent
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or MICP is not ready
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_mic_set_mute(esp_bt_service_t *service, bool mute);

/**
 * @brief  Read the last reported local LE Audio MICP microphone mute state
 *
 * @param[in]   service   Service handle
 * @param[out]  out_mute  Receives the cached mute state on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    service or out_mute is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or no state has been reported
 */
esp_err_t esp_bt_service_audio_mic_get_mute(esp_bt_service_t *service, esp_bt_audio_mic_mute_state_t *out_mute);

/**
 * @brief  Register playback notifications with the connected peer
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  mask     esp_bt_audio_playback_event_mask_t bits to subscribe to
 *
 * @return
 *       - ESP_OK                 Registration succeeded
 *       - ESP_ERR_INVALID_ARG    service is NULL or `mask` is 0
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_reg_playback_notifications(esp_bt_service_t *service, uint32_t mask);

/**
 * @brief  Send a playback command to the peer
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  cmd      One of the esp_bt_audio_media_ctrl_cmd_t commands
 *
 * @return
 *       - ESP_OK                 Command sent
 *       - ESP_ERR_INVALID_ARG    service is NULL or `cmd` is not a command
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_playback_cmd(esp_bt_service_t *service, esp_bt_audio_media_ctrl_cmd_t cmd);

/**
 * @brief  Ask the peer for track metadata
 *
 *         Every text field arrives as ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA.
 *         Cover art is not reported.
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  mask     esp_bt_audio_playback_metadata_mask_t bits of the fields to request
 *
 * @return
 *       - ESP_OK                 Request sent
 *       - ESP_ERR_INVALID_ARG    service is NULL or `mask` is 0
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_request_metadata(esp_bt_service_t *service, uint32_t mask);

/**
 * @brief  Set the absolute volume on the peer
 *
 * @note  Not for event callbacks. May block. Needs the AVRCP controller role.
 *
 * @param[in]  service  Service handle
 * @param[in]  volume   Volume level, 0 to 100
 *
 * @return
 *       - ESP_OK                 Volume set
 *       - ESP_ERR_INVALID_ARG    service is NULL or `volume` is greater than 100
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_set_volume(esp_bt_service_t *service, uint32_t volume);

/**
 * @brief  Ask the peer for one volume step
 *
 * @note  Not for event callbacks. May block. Needs the AVRCP controller role.
 *
 * @param[in]  service  Service handle
 * @param[in]  up       True for one step up, false for one step down
 *
 * @return
 *       - ESP_OK                 Step sent
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_step_volume(esp_bt_service_t *service, bool up);

/**
 * @brief  Report the local volume to the peer
 *
 * @note  Not for event callbacks. May block. Needs the AVRCP target role.
 *
 * @param[in]  service  Service handle
 * @param[in]  volume   Volume level, 0 to 100
 *
 * @return
 *       - ESP_OK                 Volume reported
 *       - ESP_ERR_INVALID_ARG    service is NULL or `volume` is greater than 100
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_notify_volume(esp_bt_service_t *service, uint32_t volume);

/**
 * @brief  Answer a call
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  index    Call index of ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE; ignored for Classic
 *
 * @return
 *       - ESP_OK                 Call answered
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_answer_call(esp_bt_service_t *service, uint8_t index);

/**
 * @brief  Reject an incoming call or hang up an active call
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  index    Call index of ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE; ignored for Classic
 *
 * @return
 *       - ESP_OK                 Call rejected
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_reject_call(esp_bt_service_t *service, uint8_t index);

/**
 * @brief  Place a call
 *
 * @note  Not for event callbacks. May block.
 *
 * @param[in]  service  Service handle
 * @param[in]  number   Number or URI; NULL or "" redials the last number
 *
 * @return
 *       - ESP_OK                 Call placed
 *       - ESP_ERR_INVALID_ARG    service is NULL
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running, or there is no number to redial
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_dial(esp_bt_service_t *service, const char *number);

/**
 * @brief  Fetch entries of the phonebook or of a call history
 *
 *         The count arrives as ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT and
 *         every entry as ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY.
 *
 * @note  Not for event callbacks. May block. Needs the PBAP client role.
 *
 * @param[in]  service      Service handle
 * @param[in]  target       List to fetch
 * @param[in]  start_index  Index of the first entry
 * @param[in]  count        Entries to fetch; 0 fetches the whole list
 *
 * @return
 *       - ESP_OK                 Fetch started
 *       - ESP_ERR_INVALID_ARG    service is NULL or `target` is not a list
 *       - ESP_ERR_INVALID_STATE  Service or the audio module is not running
 *       - Others                 Error returned by esp_bt_audio
 */
esp_err_t esp_bt_service_audio_fetch_phonebook(esp_bt_service_t *service, esp_bt_audio_pb_fetch_target_t target,
                                               uint16_t start_index, uint16_t count);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
