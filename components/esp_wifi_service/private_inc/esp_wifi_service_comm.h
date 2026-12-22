/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "esp_service_scheduler.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_WIFI_SERVICE_INTERNAL_CAPS       (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define ESP_WIFI_SERVICE_EXTERNAL_CAPS       (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define ESP_WIFI_SERVICE_TIMER_IDLE_WAIT_MS  (1000U)

#if CONFIG_SPIRAM
#define ESP_WIFI_SERVICE_CAPS  ESP_WIFI_SERVICE_EXTERNAL_CAPS
#else
#define ESP_WIFI_SERVICE_CAPS  ESP_WIFI_SERVICE_INTERNAL_CAPS
#endif  /* CONFIG_SPIRAM */

#if CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
#define ESP_WIFI_SERVICE_TASK_STACK_CAPS  ESP_WIFI_SERVICE_EXTERNAL_CAPS
#else
#define ESP_WIFI_SERVICE_TASK_STACK_CAPS  ESP_WIFI_SERVICE_INTERNAL_CAPS
#endif  /* CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM */

struct netif;
struct tcp_pcb;

/**
 * @brief  Tell whether a TCP connection of the station still owes the peer its FIN
 *
 * @note  Inspect the PCB list in the TCP/IP context only. A connection in TIME-WAIT or FIN-WAIT-2
 *         has delivered its FIN and does not count.
 *
 * @param[in]  sta  Station netif of the lwIP stack
 * @param[in]  pcb  Connection to inspect
 *
 * @return
 *       - True  if the station owns @p pcb and its FIN is not acknowledged yet
 */
bool esp_wifi_service_tcp_fin_pending(struct netif *sta, const struct tcp_pcb *pcb);

/**
 * @brief  Copy a C string into a fixed-length wifi_sta_config_t field (ssid or password)
 *
 *         Zero-fills the field, then copies strnlen(src, dst_size) bytes without appending a NUL
 *         terminator, so a 32-byte SSID or a 64-character PSK reaches esp_wifi_set_config() intact.
 *
 * @note   The field is not NUL-terminated when src is dst_size long; never read it back as a C string.
 *
 * @param[out]  dst       Fixed-length destination field
 * @param[in]   dst_size  Size of dst in bytes
 * @param[in]   src       Source string; NULL leaves dst zero-filled
 */
static inline void esp_wifi_service_copy_sta_field(uint8_t *dst, size_t dst_size, const char *src)
{
    memset(dst, 0, dst_size);
    if (src) {
        memcpy(dst, src, strnlen(src, dst_size));
    }
}

/**
 * @brief  Duplicate a C string with the component's preferred memory capabilities
 *
 * @param[in]  src  Source string; NULL yields NULL
 *
 * @return
 *       - non-NULL  On success: heap copy of @p src owned by the caller
 *       - NULL      If @p src is NULL or out of memory
 */
static inline char *esp_wifi_service_strdup(const char *src)
{
    if (!src) {
        return NULL;
    }
    const size_t len = strlen(src) + 1;
    char *copy = heap_caps_malloc_prefer(len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT);
    if (copy) {
        memcpy(copy, src, len);
    }
    return copy;
}

/**
 * @brief  Give the barrier semaphore of esp_wifi_service_timer_wait_idle()
 *
 * @param[in]  arg  Semaphore handle passed as the timer argument
 */
static inline void esp_wifi_service_timer_barrier_give(void *arg)
{
    xSemaphoreGive((SemaphoreHandle_t)arg);
}

/**
 * @brief  Wait until every esp_timer task callback that was already dequeued has returned
 *
 *         Schedules a zero-delay one-shot timer on the task dispatch method and waits for its callback.
 *         esp_timer runs its task callbacks one at a time, so the barrier firing proves that a callback
 *         dequeued before this call has returned.
 *
 * @note   Must not be called from an esp_timer callback or while holding a lock that a timer callback takes.
 *         The first wait is bounded; when the barrier has already fired the function still waits for its
 *         callback, because that callback gives the stack semaphore.
 */
static inline void esp_wifi_service_timer_wait_idle(void)
{
    StaticSemaphore_t sem_storage;
    SemaphoreHandle_t sem = xSemaphoreCreateBinaryStatic(&sem_storage);
    esp_timer_handle_t barrier = NULL;
    const esp_timer_create_args_t barrier_args = {
        .callback = esp_wifi_service_timer_barrier_give,
        .arg = sem,
        .name = "wifi_svc_tmr_idle",
    };
    esp_err_t err = esp_timer_create(&barrier_args, &barrier);
    if (err != ESP_OK) {
        ESP_LOGW("WIFI_SERVICE", "Timer idle wait skipped: create barrier timer failed (%s)", esp_err_to_name(err));
        return;
    }

    err = esp_timer_start_once(barrier, 0);
    if (err == ESP_OK && xSemaphoreTake(sem, pdMS_TO_TICKS(ESP_WIFI_SERVICE_TIMER_IDLE_WAIT_MS)) != pdTRUE) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err != ESP_OK) {
        ESP_LOGW("WIFI_SERVICE", "Timer idle wait failed: barrier did not fire (%s)", esp_err_to_name(err));
        /* The barrier already fired: its callback still gives the semaphore, so wait for that before freeing it */
        if (err == ESP_ERR_TIMEOUT && esp_timer_stop(barrier) == ESP_ERR_INVALID_STATE) {
            xSemaphoreTake(sem, portMAX_DELAY);
        }
    }
    esp_timer_delete(barrier);
    vSemaphoreDelete(sem);
}

/**
 * @brief  Resolve the settings of a thread the component creates
 *
 *         Lets the service scheduler copy defaults into cfg and override them. The result keeps
 *         defaults when the scheduler reports an error, including an invalid request that leaves
 *         cfg untouched; callback failures are already logged by the scheduler.
 *
 * @param[in]   owner_name   Service or agent name the scheduler matches
 * @param[in]   thread_name  Thread name the scheduler matches
 * @param[in]   defaults     Settings kept unless a scheduler callback overrides them
 * @param[out]  cfg          Resolved settings, equal to defaults when none are overridden
 */
static inline void esp_wifi_service_thread_cfg_get(const char *owner_name, const char *thread_name,
                                                   const esp_service_thread_cfg_t *defaults,
                                                   esp_service_thread_cfg_t *cfg)
{
    const esp_service_thread_request_t request = {
        .service_name = owner_name,
        .thread_name = thread_name,
    };
    if (esp_service_scheduler_get_thread_cfg(&request, defaults, cfg) != ESP_OK) {
        *cfg = *defaults;
    }
}

#ifdef __cplusplus
}
#endif  /* __cplusplus */
