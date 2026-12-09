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
 * @brief  Scheduler task names for esp_wifi_service
 *
 *         Threads the HTTP provisioning agent creates request their settings from
 *         esp_service_scheduler_get_thread_cfg() under these names and the agent
 *         name from create ("http" by default).
 *         httpd            8K, prio 5, no affinity. Serves the provisioning pages. The RTOS
 *                          task name is fixed by ESP-IDF, and a stack size above 64K is clamped.
 *         wifi_http_stop   5K, prio 1, no affinity. Runs the deferred stop of POST /prov/stop.
 *         wifi_softap_dns  4K, prio 5, no affinity. Answers captive-portal DNS on the SoftAP.
 */
#define ESP_WIFI_SERVICE_SCHED_TASK_HTTPD       "httpd"
#define ESP_WIFI_SERVICE_SCHED_TASK_HTTP_STOP   "wifi_http_stop"
#define ESP_WIFI_SERVICE_SCHED_TASK_SOFTAP_DNS  "wifi_softap_dns"

#ifdef __cplusplus
}
#endif  /* __cplusplus */
