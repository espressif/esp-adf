/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_service_scheduler.h"
#include "esp_timer.h"

#include "esp_bt_service_scheduler.h"
#include "esp_bt_service_priv.h"

static const char *TAG = "BT_SVC_EVT";

#define QUEUE_LENGTH        24
#define DEFAULT_STACK_SIZE  4096
#define DEFAULT_PRIORITY    8
#define QUIT                0xFF  /* Module field of the message that ends the task */

/**
 * @brief  Launch context passed through task_entry() so tasks self-delete with matching API
 */
typedef struct {
    void  (*fn)(void *);  /*!< Task body function */
    void  *arg;           /*!< Argument forwarded to fn */
    bool  is_ext;         /*!< True when task stack was allocated with external memory caps */
} bt_service_task_ctx_t;

bool bt_service_post(esp_bt_service_t *service, uint8_t module, uint8_t event, const void *data, size_t size)
{
    if (size > ESP_BT_SERVICE_MSG_DATA_MAX || (size != 0 && data == NULL)) {
        atomic_fetch_add_explicit(&service->dropped_events, 1, memory_order_relaxed);
        return false;
    }

    bt_service_msg_t msg = {.module = module, .event = event, .size = (uint16_t)size};
    if (size != 0) {
        memcpy(msg.data, data, size);
    }
    if (xQueueSend(service->queue, &msg, 0) != pdTRUE) {
        atomic_fetch_add_explicit(&service->dropped_events, 1, memory_order_relaxed);
        return false;
    }
    return true;
}

static void event_task(void *arg)
{
    esp_bt_service_t *service = arg;

    while (true) {
        bt_service_msg_t msg;
        if (xQueueReceive(service->queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (msg.module == QUIT) {
            break;
        }
        if (msg.module == BT_SERVICE_MSG_CORE) {
            bt_service_core_dispatch(service, msg.event, msg.data, msg.size);
        } else if (msg.module == BT_SERVICE_MSG_FLUSH) {
            if (msg.size == sizeof(uint32_t)) {
                uint32_t seq = 0;
                memcpy(&seq, msg.data, sizeof(seq));
                atomic_store_explicit(&service->flush_ack, seq, memory_order_release);
                xSemaphoreGive(service->flush_done);
            }
        } else if (msg.module < BT_SERVICE_MODULE_COUNT) {
            const bt_service_module_slot_t *slot = &service->module[msg.module];
            if (slot->ops != NULL && slot->ops->dispatch != NULL) {
                slot->ops->dispatch(service, slot->ctx, msg.event, msg.data, msg.size);
            }
        }
        bt_service_core_drain(service);
    }
    xSemaphoreGive(service->evt_done);
}

static void task_entry(void *raw)
{
    bt_service_task_ctx_t *ctx = raw;
    void (*fn)(void *) = ctx->fn;
    void *arg = ctx->arg;
    bool is_ext = ctx->is_ext;

    free(ctx);
    fn(arg);
    if (is_ext) {
        vTaskDeleteWithCaps(NULL);
    } else {
        vTaskDelete(NULL);
    }
}

esp_err_t bt_service_event_init(esp_bt_service_t *service)
{
    service->queue = xQueueCreate(QUEUE_LENGTH, sizeof(bt_service_msg_t));
    service->evt_done = xSemaphoreCreateBinary();
    service->flush_done = xSemaphoreCreateBinary();
    service->flush_lock = xSemaphoreCreateMutex();
    if (service->queue == NULL || service->evt_done == NULL || service->flush_done == NULL
        || service->flush_lock == NULL) {
        bt_service_event_deinit(service);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t bt_service_task_start(esp_bt_service_t *service, const char *thread_name, void (*fn)(void *), void *arg,
                                uint32_t default_stack, uint8_t default_priority, bool is_ext,
                                TaskHandle_t *out_task)
{
    esp_service_thread_cfg_t defaults = {
        .stack_size = default_stack,
        .priority = default_priority,
        .core_id = ESP_SERVICE_THREAD_CORE_NO_AFFINITY,
        .is_ext = is_ext,
    };
    esp_service_thread_cfg_t cfg = defaults;
    esp_service_thread_request_t request = {
        .service_name = bt_service_name(service),
        .thread_name = thread_name,
    };
    esp_service_scheduler_get_thread_cfg(&request, &defaults, &cfg);
    if (cfg.stack_size == 0) {
        cfg.stack_size = defaults.stack_size;
    }

#if CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    bool use_ext = cfg.is_ext && (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0);
#else
    bool use_ext = false;
#endif  /* CONFIG_SPIRAM && CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM */

    bt_service_task_ctx_t *ctx = heap_caps_malloc_prefer(sizeof(*ctx), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                         MALLOC_CAP_DEFAULT);
    if (ctx == NULL) {
        *out_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    ctx->fn = fn;
    ctx->arg = arg;
    ctx->is_ext = use_ext;

    BaseType_t core = (cfg.core_id < 0) ? tskNO_AFFINITY : cfg.core_id;
    BaseType_t ret = pdFAIL;
    if (use_ext) {
        ret = xTaskCreatePinnedToCoreWithCaps(task_entry, thread_name, cfg.stack_size, ctx, cfg.priority, out_task,
                                              core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (ret != pdPASS) {
        ctx->is_ext = false;
        ret = xTaskCreatePinnedToCore(task_entry, thread_name, cfg.stack_size / sizeof(StackType_t), ctx,
                                      cfg.priority, out_task, core);
    }
    if (ret != pdPASS) {
        free(ctx);
        *out_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t bt_service_event_start(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service->queue != NULL && service->evt_done != NULL && service->evt_task == NULL,
                        ESP_ERR_INVALID_STATE, TAG, "Start failed: not initialized or already running");

    bt_service_msg_t msg;
    while (xQueueReceive(service->queue, &msg, 0) == pdTRUE) {
    }
    xSemaphoreTake(service->evt_done, 0);
    xSemaphoreTake(service->flush_done, 0);
    atomic_store(&service->flush_seq, 0);
    atomic_store(&service->flush_ack, 0);
    atomic_store(&service->core_signals, 0);
    bt_service_modules_reset(service);
    bt_service_discovery_reset(service);

    return bt_service_task_start(service, ESP_BT_SERVICE_SCHED_TASK_EVENT, event_task, service, DEFAULT_STACK_SIZE,
                                 DEFAULT_PRIORITY, false, &service->evt_task);
}

void bt_service_event_stop(esp_bt_service_t *service)
{
    if (service->evt_task == NULL) {
        return;
    }
    /* To the back of the queue: events already queued are still delivered. */
    bt_service_msg_t quit = {.module = QUIT};
    for (unsigned retries = 0; xQueueSend(service->queue, &quit, pdMS_TO_TICKS(100)) != pdTRUE; retries++) {
        if (retries % 50 == 49) {
            ESP_LOGW(TAG, "Still waiting for a slot in the event queue");
        }
    }
    xSemaphoreTake(service->evt_done, portMAX_DELAY);
    service->evt_task = NULL;
}

static TickType_t remaining_ticks(int64_t deadline_us, uint32_t timeout_ms)
{
    if (timeout_ms == 0) {
        return 0;
    }
    int64_t left_us = deadline_us - esp_timer_get_time();
    if (left_us <= 0) {
        return 0;
    }
    uint64_t ms = ((uint64_t)left_us + 999) / 1000;
    uint64_t ticks = (ms * (uint64_t)configTICK_RATE_HZ + 999) / 1000;
    if (ticks == 0) {
        return 1;
    }
    if (ticks >= (uint64_t)portMAX_DELAY) {
        return portMAX_DELAY - 1;
    }
    return (TickType_t)ticks;
}

esp_err_t bt_service_event_flush(esp_bt_service_t *service, uint32_t timeout_ms)
{
    if (service->evt_task == NULL) {
        return ESP_OK;
    }
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    if (xSemaphoreTake(service->flush_lock, remaining_ticks(deadline_us, timeout_ms)) != pdTRUE) {
        ESP_LOGW(TAG, "Flush failed: another flush timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (service->evt_task == NULL) {
        xSemaphoreGive(service->flush_lock);
        return ESP_OK;
    }

    uint32_t seq = atomic_fetch_add_explicit(&service->flush_seq, 1, memory_order_relaxed) + 1;
    bt_service_msg_t flush = {.module = BT_SERVICE_MSG_FLUSH, .size = sizeof(seq)};
    memcpy(flush.data, &seq, sizeof(seq));
    xSemaphoreTake(service->flush_done, 0);

    bool queued = false;
    if (timeout_ms == 0) {
        queued = (xQueueSend(service->queue, &flush, 0) == pdTRUE);
    } else {
        while (true) {
            TickType_t wait_ticks = remaining_ticks(deadline_us, timeout_ms);
            if (wait_ticks == 0) {
                break;
            }
            if (xQueueSend(service->queue, &flush, wait_ticks) == pdTRUE) {
                queued = true;
                break;
            }
        }
    }
    if (!queued) {
        xSemaphoreGive(service->flush_lock);
        ESP_LOGW(TAG, "Flush failed: the event queue remained full");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = ESP_OK;
    while ((int32_t)(atomic_load_explicit(&service->flush_ack, memory_order_acquire) - seq) < 0) {
        TickType_t wait_ticks = remaining_ticks(deadline_us, timeout_ms);
        if (wait_ticks == 0) {
            if (timeout_ms != 0 || xSemaphoreTake(service->flush_done, 0) != pdTRUE) {
                ret = ESP_ERR_TIMEOUT;
                break;
            }
            continue;
        }
        xSemaphoreTake(service->flush_done, wait_ticks);
    }
    xSemaphoreGive(service->flush_lock);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Flush failed: the event task did not reach the flush message");
    }
    return ret;
}

void bt_service_event_deinit(esp_bt_service_t *service)
{
    if (service->queue != NULL) {
        vQueueDelete(service->queue);
        service->queue = NULL;
    }
    if (service->evt_done != NULL) {
        vSemaphoreDelete(service->evt_done);
        service->evt_done = NULL;
    }
    if (service->flush_done != NULL) {
        vSemaphoreDelete(service->flush_done);
        service->flush_done = NULL;
    }
    if (service->flush_lock != NULL) {
        vSemaphoreDelete(service->flush_lock);
        service->flush_lock = NULL;
    }
}
