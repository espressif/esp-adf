/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "sdkconfig.h"

#include "esp_bt_audio.h"
#include "esp_bt_audio_pb.h"
#include "esp_bt_audio_playback.h"
#include "esp_bt_audio_tel.h"
#include "esp_bt_hub.h"
#include "esp_bt_hub_le.h"

#include "esp_bt_service_priv.h"
#include "esp_bt_service_audio_priv.h"
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
#include "esp_bt_service_pan_priv.h"
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define FAKE_CALLS_MAX  96

#define FAKE_STREAMS_MAX             12    /*!< Streams the fake package owns at the same time */
#define FAKE_STREAM_QUEUE_LEN        24    /*!< Packets and end markers a fake stream queues */
#define FAKE_STREAM_DATA_MAX         1024  /*!< Bytes of one packet a test queues on a fake stream */
#define FAKE_STREAM_WRITTEN_MAX      256   /*!< Packets the service wrote that wait for the test */
#define FAKE_STREAM_WRITTEN_MAX_LEN  2048  /*!< Bytes of one packet the service writes; an encoder asks for room */

/* Native event numbers of the fake stack; only its own backend reads them. */
#define FAKE_GAP_CLASSIC_RESULT_EVT  1  /*!< One Classic inquiry result */
#define FAKE_GAP_CLASSIC_ENDED_EVT   2  /*!< The Classic inquiry of the stack ended */
#define FAKE_GAP_BLE_REPORT_EVT      3  /*!< One LE advertising report */

/**
 * @brief  Lifecycle phase to retry when the fake hub is in FAULT
 */
typedef enum {
    FAKE_HUB_FAULT_NONE   = 0,  /*!< Hub is not in FAULT */
    FAKE_HUB_FAULT_STOP,        /*!< Fault occurred during start or stop; hub_stop retries it */
    FAKE_HUB_FAULT_DEINIT,      /*!< Fault occurred during init or deinit; hub_deinit retries it */
} fake_hub_fault_phase_t;

/**
 * @brief  Stream of the fake package: the packets a test queued and the references the service holds
 */
typedef struct {
    bool                       used;                                   /*!< Opened by a test and not closed by fake_bt_reset() */
    int                        service_refs;                           /*!< References the service holds */
    bt_service_audio_stream_t  props;                                  /*!< What stream_snapshot() reports for this stream */
    uint8_t                   *data;                                   /*!< Queue storage, FAKE_STREAM_QUEUE_LEN packets */
    uint16_t                   size[FAKE_STREAM_QUEUE_LEN];            /*!< Bytes of each queued packet */
    bool                       bad[FAKE_STREAM_QUEUE_LEN];             /*!< Queued packet is a lost frame */
    bool                       done[FAKE_STREAM_QUEUE_LEN];            /*!< Queued packet is the end marker */
    int                        head;                                   /*!< Queue slot the reader takes next */
    int                        count;                                  /*!< Queued packets, the end marker included */
    int                        overflows;                              /*!< Packets dropped because the queue was full */
    int                        read_timeouts;                          /*!< acquire_read() calls that found nothing */
    int                        read_release_fails;                     /*!< release_read() calls that fail from now on */
    _Atomic bool               hold_reads;                             /*!< Keep queued packets unread until released */
    uint8_t                   *written;                                /*!< Packets the service wrote; storage is taken on the first write */
    uint16_t                   written_size[FAKE_STREAM_WRITTEN_MAX];  /*!< Bytes of each written packet; at most FAKE_STREAM_WRITTEN_MAX_LEN */
    int                        written_head;                           /*!< Slot the test takes next */
    int                        written_count;                          /*!< Written packets that wait for the test */
    int                        written_total;                          /*!< Packets the stream took since it opened */
    int                        write_fails;                            /*!< acquire_write() calls that fail from now on */
} fake_stream_t;

/**
 * @brief  State of the fake Bluetooth stack behind the three fake backends
 *
 *         A test sets the failure knobs before a lifecycle call and reads the
 *         recorded call sequence afterwards. `fake_bt_reset()` clears everything.
 */
typedef struct {
    esp_bt_hub_state_t              hub_state;
    fake_hub_fault_phase_t          hub_fault_phase;         /*!< Lifecycle phase to retry when hub_state is FAULT */
    bool                            hub_init_fail;
    bool                            hub_init_fault;          /*!< Leave hub_state in FAULT when hub_init fails */
    bool                            hub_start_fail;
    bool                            hub_start_fault;
    bool                            hub_deinit_fail;
    int                             hub_deinit_fails;        /*!< Upcoming hub_deinit calls that fail */
    int                             hub_stop_fails;
    int                             client_close_fails;
    int                             clients;
    bool                            classic_supported;
    bool                            le_supported;
    bool                            classic_gap_subscribed;
    bool                            le_gap_subscribed;
    esp_bt_hub_gap_cb_t             classic_gap_cb;
    void                           *classic_gap_ctx;
    esp_bt_hub_gap_cb_t             le_gap_cb;
    void                           *le_gap_ctx;
    bool                            inquiry_active;
    bool                            le_scan_active;
    int                             leases;
    int                             inquiry_start_fails;
    int                             inquiry_stop_fails;
    int                             le_acquire_fails;
    int                             le_start_fails;
    int                             le_scan_stop_fails;
    int                             le_release_fails;
    uint8_t                         inquiry_len;
    uint32_t                        scan_duration_ms;
    bool                            connectable;
    bool                            discoverable;
    int                             scan_mode_calls;
    int                             scan_mode_fails;         /*!< Upcoming scan_mode calls that fail */
    int                             scan_mode_fail_after;    /*!< scan_mode calls that pass before failing */
    int                             audio_init_fails;
    int                             audio_deinit_fails;
    bool                            audio_inited;
    esp_bt_audio_config_t          *audio_cfg;
    bt_service_audio_stream_t       stream;  /*!< Reported for handles that are no fake stream */
    fake_stream_t                   streams[FAKE_STREAMS_MAX];
    int                             streams_held_at_deinit;  /* Fake streams the service still referenced at audio deinit */
    SemaphoreHandle_t               release_entered;            /*!< Signaled on fake_stream_release() entry */
    SemaphoreHandle_t               release_allow;              /*!< Waited on before releasing stream reference */
    SemaphoreHandle_t               classic_disc_stop_entered;  /*!< Signaled on fake_classic_discovery_stop() entry */
    SemaphoreHandle_t               classic_disc_stop_allow;    /*!< Waited on before stopping Classic discovery */
    int                             ctrl_fails;              /* Upcoming control calls that fail */
    int                             ctrl_fail_after;         /* Control calls that pass before the failing ones */
    uint8_t                         classic_addr[6];         /* Address of the last Classic control call */
    uint8_t                         le_addr[6];              /* On-air address of the last LE control call */
    uint8_t                         le_addr_type;
    uint32_t                        le_timeout_ms;
    esp_bt_audio_media_ctrl_cmd_t   playback_cmd;  /* Last playback command */
    uint32_t                        metadata_mask;
    uint32_t                        volume;
    bool                            volume_up;
    uint8_t                         call_index;
    char                            dial_number[24];
    esp_bt_audio_pb_fetch_target_t  pb_target;
    uint16_t                        pb_start;
    uint16_t                        pb_count;
    uint16_t                                      remote_cap_conn_handle;
    esp_bt_audio_le_remote_capability_snapshot_t  remote_cap_snapshot;
    int                                           remote_cap_not_found;
    char                                          bcast_sync_name[32];
    bool                                          bcast_sync_encrypted;
    uint8_t                                       bcast_sync_code[16];
    uint32_t                                      bcast_sync_bis;
    uint32_t                                      bcast_sync_timeout_ms;
    bool                                          mic_muted;
    esp_bt_audio_mic_mute_state_t                 mic_state;
    uint32_t                                      playback_notify_mask;
    bool                            adv_enabled;
    int                             adv_calls;
    int                             adv_fails;               /*!< Upcoming le_adv calls that fail */
    int                             adv_fail_after;          /*!< le_adv calls that pass before failing */
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
    int                        pan_init_fails;
    int                        pan_deinit_fails;
    bool                       pan_init_fault;
    esp_bt_pan_state_t         pan_state;
    const esp_bt_pan_config_t *pan_cfg;
    esp_bd_addr_t              last_bda;
    esp_pan_role_t             last_local_role;
    esp_pan_role_t             last_peer_role;
    uint16_t                   last_handle;
    esp_bt_pan_stats_t         stats;
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
    char  calls[FAKE_CALLS_MAX][20];
    int   call_count;
} fake_bt_t;

/**
 * @brief  Put the fake stack back to its stopped state
 */
void fake_bt_reset(void);

/**
 * @brief  Open a stream of the fake package
 *
 * @param[in]  props  Stream properties; handle and retained are overwritten
 *
 * @return
 *       - Handle  NULL when every fake stream is in use or memory is missing
 */
esp_bt_audio_stream_handle_t fake_bt_stream_open(const bt_service_audio_stream_t *props);

/**
 * @brief  Queue one packet of a fake stream; the oldest packet makes way when the queue is full
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 * @param[in]  data    Packet bytes, copied
 * @param[in]  size    Bytes to copy, at most FAKE_STREAM_DATA_MAX
 */
void fake_bt_stream_push(esp_bt_audio_stream_handle_t handle, const void *data, uint32_t size);

/**
 * @brief  Queue one lost frame of a fake stream
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 */
void fake_bt_stream_push_bad(esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Queue the end marker of a fake stream, as the package does before it reports STOPPED
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 */
void fake_bt_stream_finish(esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Close a fake stream as the package does when it freed it
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 */
void fake_bt_stream_close(esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Packets the service wrote to a fake stream that the test did not take yet
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 *
 * @return
 *       - Packets  waiting
 */
int fake_bt_stream_written(esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Take the oldest packet the service wrote to a fake stream
 *
 * @param[in]   handle  Stream from fake_bt_stream_open()
 * @param[out]  out     Receives the packet bytes, cut to `size` when it is shorter than the packet
 * @param[in]   size    Bytes `out` holds
 *
 * @return
 *       - Bytes  of the packet, 0 when none is waiting
 */
int fake_bt_stream_take(esp_bt_audio_stream_handle_t handle, uint8_t *out, uint32_t size);

/**
 * @brief  Let the next writes of a fake stream fail, as the package does when it takes no audio
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 * @param[in]  writes  acquire_write() calls that fail
 */
void fake_bt_stream_refuse(esp_bt_audio_stream_handle_t handle, int writes);

/**
 * @brief  Let the next read releases of a fake stream fail
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 * @param[in]  fails   release_read() calls that fail
 */
void fake_bt_stream_fail_read_release(esp_bt_audio_stream_handle_t handle, int fails);

/**
 * @brief  Hold or resume packet reads on a fake stream without dropping queued packets
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 * @param[in]  hold    true to report timeout on acquire_read(), false to resume reading
 */
void fake_bt_stream_hold_reads(esp_bt_audio_stream_handle_t handle, bool hold);

/**
 * @brief  References the service holds on a fake stream
 *
 * @param[in]  handle  Stream from fake_bt_stream_open()
 *
 * @return
 *       - References  0 once the service gave the stream back
 */
int fake_bt_stream_refs(esp_bt_audio_stream_handle_t handle);

/**
 * @brief  Install the fake hub, audio and PAN backends in place of the real ones
 */
void fake_bt_install(void);

/**
 * @brief  Restore the real hub, audio and PAN backends
 */
void fake_bt_uninstall(void);

/**
 * @brief  State of the fake stack
 *
 * @return
 *       - Fake  stack state, never NULL
 */
fake_bt_t *fake_bt_state(void);

/**
 * @brief  Write the recorded call sequence as a comma separated list
 *
 * @param[out]  out   Receives the list
 * @param[in]   size  Size of out
 */
void fake_bt_calls(char *out, size_t size);

/**
 * @brief  Raise a package event as esp_bt_audio would
 *
 *         No-op until the fake audio init received a configuration.
 *
 * @param[in]  event  Package event
 * @param[in]  data   Package event data
 */
void fake_bt_emit(esp_bt_audio_event_t event, void *data);

/**
 * @brief  Deliver one Classic inquiry result to the service
 *
 * @param[in]  result  Inquiry result
 */
void fake_bt_emit_classic_result(const bt_service_inquiry_result_t *result);

/**
 * @brief  Report that the stack ended its inquiry
 *
 *         The real host sends this for a finished inquiry and for a cancelled one.
 */
void fake_bt_emit_classic_done(void);

/**
 * @brief  Deliver one LE advertising report to the service
 *
 * @param[in]  report  Parsed advertising report; its data is read before this call returns
 */
void fake_bt_emit_le_report(const esp_bt_hub_le_adv_report_t *report);

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
/**
 * @brief  Raise a PAN event as esp_bt_pan would
 *
 *         No-op until the fake PAN init received a configuration.
 *
 * @param[in]  event  PAN event
 * @param[in]  data   PAN event data
 */
void fake_bt_pan_emit(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data);
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

#ifdef __cplusplus
}
#endif  /* __cplusplus */
