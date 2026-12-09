/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Scheduler task names for esp_bt_service
 *
 *         Tasks the service creates request their settings from
 *         esp_service_scheduler_get_thread_cfg() under these names and the
 *         service name from create. Stack size 0 keeps the defaults:
 *         bt_evt  4K, prio 8, no affinity. The task turns the events of every
 *         module into service events, so subscribers run on it.
 *         bt_dl   8K, prio 10, no affinity. One task per downlink that
 *         decodes the received audio while a stream is active.
 *         bt_ul_v 8K, prio 10, no affinity. Reads the call audio to send while
 *         a source is linked and encodes one frame per received call packet.
 *         bt_ul_m 8K, prio 10, no affinity. Reads the media to send, encodes it
 *         and hands it to esp_bt_audio, which sets the pace.
 */
#define ESP_BT_SERVICE_SCHED_TASK_EVENT         "bt_evt"
#define ESP_BT_SERVICE_SCHED_TASK_DOWNLINK      "bt_dl"
#define ESP_BT_SERVICE_SCHED_TASK_UPLINK_VOICE  "bt_ul_v"
#define ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA  "bt_ul_m"

#ifdef __cplusplus
}
#endif  /* __cplusplus */
