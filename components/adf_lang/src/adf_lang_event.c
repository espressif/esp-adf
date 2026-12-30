/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <pthread.h>
#include <stdbool.h>
#include <string.h>

#include "esp_timer.h"

#include "adf_event_hub_port.h"
#include "adf_lang_core.h"
#include "adf_lang_event.h"

#define ADF_LANG_MAX_CALLBACKS       16
#define ADF_LANG_DEFAULT_MAX_EVENTS  8U

/**
 * @brief  Pending event and its delivery metadata
 */
typedef struct {
    adf_lang_event_t  ev;           /*!< Copied event payload */
    int64_t           enqueue_us;   /*!< Enqueue timestamp in microseconds */
    bool              coalescible;  /*!< Whether a later update can replace this event */
} adf_lang_inbox_item_t;

/**
 * @brief  Callback registration matched by handle and generation
 */
typedef struct {
    bool                 in_use;        /*!< Slot allocated */
    void                *handle;        /*!< NULL means global listener */
    uint32_t             instance_gen;  /*!< 0 matches any gen for global listener */
    adf_lang_event_cb_t  cb;            /*!< Application callback */
    void                *user_ctx;      /*!< Borrowed callback context */
} adf_lang_cb_entry_t;

/**
 * @brief  Shared event queue, consumers and delivery statistics
 */
typedef struct {
    pthread_mutex_t        lock;                                   /*!< Protects shared state */
    bool                   initialized;                            /*!< Inbox ready to accept events */
    bool                   closing;                                /*!< Teardown has begun */
    uint32_t               active_pollers;                         /*!< Consumers currently polling */
    SemaphoreHandle_t      wake_sem;                               /*!< Signals queued events or shutdown */
    adf_lang_inbox_item_t  ring[CONFIG_ADF_LANG_EVENT_QUEUE_LEN];  /*!< Bounded FIFO storage */
    uint32_t               head;                                   /*!< Index of the oldest event */
    uint32_t               count;                                  /*!< Events currently queued */
    uint32_t               high_watermark;                         /*!< Peak occupancy */
    uint32_t               delivered_count;                        /*!< Events removed for delivery */
    uint32_t               dropped_count;                          /*!< Events lost when full */
    uint32_t               coalesced_count;                        /*!< Updates merged into pending events */
    uint32_t               max_latency_us;                         /*!< Longest queue delay in microseconds */
    adf_lang_cb_entry_t    callbacks[ADF_LANG_MAX_CALLBACKS];      /*!< Per-handle and global listeners */
} adf_lang_inbox_t;

static const char *TAG = "ADF_LANG_EVT";

static adf_lang_inbox_t *event_inbox(void)
{
    static adf_lang_inbox_t inbox = {.lock = PTHREAD_MUTEX_INITIALIZER};
    return &inbox;
}

static bool generation_matches(uint32_t registered, uint32_t incoming)
{
    return registered == 0U || incoming == 0U || registered == incoming;
}

static esp_err_t inbox_init_locked(bool fail_if_exists)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (inbox->closing) {
        return ESP_ERR_INVALID_STATE;
    }
    if (inbox->initialized) {
        return fail_if_exists ? ESP_ERR_INVALID_STATE : ESP_OK;
    }
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    if (sem == NULL) {
        ESP_LOGE(TAG, "Event init failed: semaphore not allocated");
        return ESP_ERR_NO_MEM;
    }
    inbox->wake_sem = sem;
    inbox->closing = false;
    inbox->active_pollers = 0;
    inbox->head = 0;
    inbox->count = 0;
    inbox->high_watermark = 0;
    inbox->delivered_count = 0;
    inbox->dropped_count = 0;
    inbox->coalesced_count = 0;
    inbox->max_latency_us = 0;
    memset(inbox->ring, 0, sizeof(inbox->ring));
    memset(inbox->callbacks, 0, sizeof(inbox->callbacks));
    inbox->initialized = true;
    return ESP_OK;
}

static bool pop_one_locked(adf_lang_event_t *out, int64_t now_us)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (!inbox->initialized || inbox->count == 0) {
        return false;
    }
    adf_lang_inbox_item_t *item = &inbox->ring[inbox->head];
    *out = item->ev;
    int64_t lat = now_us - item->enqueue_us;
    if (lat > 0 && (uint32_t)lat > inbox->max_latency_us) {
        inbox->max_latency_us = (uint32_t)lat;
    }
    inbox->head = (inbox->head + 1U) % CONFIG_ADF_LANG_EVENT_QUEUE_LEN;
    inbox->count--;
    inbox->delivered_count++;
    return true;
}

esp_err_t adf_lang_event_ensure_init(void)
{
    adf_lang_inbox_t *inbox = event_inbox();
    pthread_mutex_lock(&inbox->lock);
    esp_err_t ret = inbox_init_locked(false);
    pthread_mutex_unlock(&inbox->lock);
    return ret;
}

esp_err_t adf_lang_event_init(void)
{
    adf_lang_inbox_t *inbox = event_inbox();
    pthread_mutex_lock(&inbox->lock);
    esp_err_t ret = inbox_init_locked(true);
    pthread_mutex_unlock(&inbox->lock);
    if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Event init failed: queue already exists or is closing");
    }
    return ret;
}

esp_err_t adf_lang_event_deinit(void)
{
    adf_lang_inbox_t *inbox = event_inbox();
    esp_err_t cleanup_ret = adf_lang_core_reap_cleanup();
    if (cleanup_ret != ESP_OK) {
        return cleanup_ret;
    }
    uint32_t handles = adf_lang_core_handle_count();
    if (handles > 0) {
        ESP_LOGE(TAG, "Event deinit failed: %u binding handles still alive", (unsigned)handles);
        return ESP_ERR_INVALID_STATE;
    }

    SemaphoreHandle_t sem_to_delete = NULL;
    pthread_mutex_lock(&inbox->lock);
    if (inbox->closing) {
        pthread_mutex_unlock(&inbox->lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (inbox->initialized) {
        inbox->closing = true;
        SemaphoreHandle_t sem = inbox->wake_sem;
        for (int spin = 0; inbox->active_pollers > 0 && spin < 100; spin++) {
            uint32_t waiters = inbox->active_pollers;
            pthread_mutex_unlock(&inbox->lock);
            if (sem != NULL) {
                for (uint32_t i = 0; i < waiters; i++) {
                    xSemaphoreGive(sem);
                }
            }
            vTaskDelay(1);
            pthread_mutex_lock(&inbox->lock);
        }
        if (inbox->active_pollers > 0) {
            inbox->closing = false;
            pthread_mutex_unlock(&inbox->lock);
            ESP_LOGW(TAG, "Event deinit timed out waiting for semaphore users");
            return ESP_ERR_TIMEOUT;
        }
        sem_to_delete = inbox->wake_sem;
        inbox->wake_sem = NULL;
        inbox->head = 0;
        inbox->count = 0;
        memset(inbox->callbacks, 0, sizeof(inbox->callbacks));
        inbox->closing = false;
        inbox->initialized = false;
    }
    pthread_mutex_unlock(&inbox->lock);
    if (sem_to_delete != NULL) {
        vSemaphoreDelete(sem_to_delete);
    }
    adf_lang_op_reset_all();
    return ESP_OK;
}

esp_err_t adf_lang_event_post_ex(const adf_lang_event_t *event, bool coalescible)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (event == NULL) {
        ESP_LOGE(TAG, "Post failed: event is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    int64_t now_us = esp_timer_get_time();

    pthread_mutex_lock(&inbox->lock);
    if (!inbox->initialized || inbox->closing) {
        pthread_mutex_unlock(&inbox->lock);
        ESP_LOGE(TAG, "Post failed: event queue not created");
        return ESP_ERR_INVALID_STATE;
    }

    /* Coalesce progress / level events matching (src, handle, type, stream, op_id) in place */
    if (coalescible && inbox->count > 0) {
        for (uint32_t i = 0; i < inbox->count; i++) {
            uint32_t idx = (inbox->head + i) % CONFIG_ADF_LANG_EVENT_QUEUE_LEN;
            adf_lang_inbox_item_t *item = &inbox->ring[idx];
            if (item->coalescible &&
                item->ev.src == event->src &&
                item->ev.handle == event->handle &&
                item->ev.type == event->type &&
                item->ev.stream == event->stream &&
                item->ev.op_id == event->op_id) {
                item->ev = *event;
                item->enqueue_us = now_us;
                inbox->coalesced_count++;
                goto post_done;
            }
        }
    }

    if (inbox->count >= CONFIG_ADF_LANG_EVENT_QUEUE_LEN) {
        inbox->dropped_count++;
        pthread_mutex_unlock(&inbox->lock);
        ESP_LOGW(TAG, "Post src %d type %d: event queue full, event dropped", (int)event->src, (int)event->type);
        return ESP_ERR_TIMEOUT;
    }

    uint32_t tail = (inbox->head + inbox->count) % CONFIG_ADF_LANG_EVENT_QUEUE_LEN;
    inbox->ring[tail].ev = *event;
    inbox->ring[tail].enqueue_us = now_us;
    inbox->ring[tail].coalescible = coalescible;
    inbox->count++;
    if (inbox->count > inbox->high_watermark) {
        inbox->high_watermark = inbox->count;
    }

post_done:;
    SemaphoreHandle_t sem_to_give = inbox->wake_sem;
    if (sem_to_give != NULL) {
        inbox->active_pollers++;
    }
    pthread_mutex_unlock(&inbox->lock);
    if (sem_to_give != NULL) {
        xSemaphoreGive(sem_to_give);
        pthread_mutex_lock(&inbox->lock);
        if (inbox->active_pollers > 0) {
            inbox->active_pollers--;
        }
        pthread_mutex_unlock(&inbox->lock);
    }
    return ESP_OK;
}

esp_err_t adf_lang_event_post(const adf_lang_event_t *event)
{
    return adf_lang_event_post_ex(event, false);
}

esp_err_t adf_lang_event_poll(adf_lang_event_t *out, uint32_t wait_ms)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (out == NULL) {
        ESP_LOGE(TAG, "Poll failed: out is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    (void)adf_lang_core_reap_cleanup();

    int64_t deadline = (wait_ms == ADF_LANG_WAIT_FOREVER)
                           ? INT64_MAX
                           : esp_timer_get_time() + (int64_t)wait_ms * 1000LL;
    for (;;) {
        pthread_mutex_lock(&inbox->lock);
        if (!inbox->initialized || inbox->closing) {
            pthread_mutex_unlock(&inbox->lock);
            ESP_LOGE(TAG, "Poll failed: event queue not created");
            return ESP_ERR_INVALID_STATE;
        }
        int64_t now = esp_timer_get_time();
        if (pop_one_locked(out, now)) {
            pthread_mutex_unlock(&inbox->lock);
#if CONFIG_ADF_LANG_AGENT
            adf_lang_agent_poll(out);
#endif  /* CONFIG_ADF_LANG_AGENT */
            return ESP_OK;
        }
        if (wait_ms == 0 || now >= deadline) {
            pthread_mutex_unlock(&inbox->lock);
            return ESP_ERR_TIMEOUT;
        }
        SemaphoreHandle_t sem = inbox->wake_sem;
        inbox->active_pollers++;
        pthread_mutex_unlock(&inbox->lock);

        TickType_t ticks = (wait_ms == ADF_LANG_WAIT_FOREVER)
                               ? portMAX_DELAY
                               : pdMS_TO_TICKS((deadline - now + 999LL) / 1000LL);
        (void)xSemaphoreTake(sem, ticks ? ticks : 1);

        pthread_mutex_lock(&inbox->lock);
        if (inbox->active_pollers > 0) {
            inbox->active_pollers--;
        }
        pthread_mutex_unlock(&inbox->lock);
    }
}

esp_err_t adf_lang_event_set_callback(void *handle,
                                      uint32_t instance_gen,
                                      adf_lang_event_cb_t cb,
                                      void *user_ctx)
{
    adf_lang_inbox_t *inbox = event_inbox();
    pthread_mutex_lock(&inbox->lock);
    if (!inbox->initialized) {
        esp_err_t ret = inbox_init_locked(false);
        if (ret != ESP_OK) {
            pthread_mutex_unlock(&inbox->lock);
            return ret;
        }
    }

    adf_lang_cb_entry_t *entry = NULL;
    for (size_t i = 0; i < ADF_LANG_MAX_CALLBACKS; i++) {
        adf_lang_cb_entry_t *candidate = &inbox->callbacks[i];
        if (candidate->in_use && candidate->handle == handle) {
            entry = candidate;
            break;
        }
        if (!candidate->in_use && entry == NULL) {
            entry = candidate;
        }
    }

    esp_err_t ret = ESP_OK;
    if (cb == NULL) {
        if (entry != NULL && entry->in_use) {
            memset(entry, 0, sizeof(*entry));
        }
    } else if (entry == NULL) {
        ret = ESP_ERR_NO_MEM;
    } else {
        *entry = (adf_lang_cb_entry_t) {
            .in_use = true,
            .handle = handle,
            .instance_gen = instance_gen,
            .cb = cb,
            .user_ctx = user_ctx,
        };
    }
    pthread_mutex_unlock(&inbox->lock);
    return ret;
}

esp_err_t adf_lang_event_dispatch(uint32_t max_events, uint32_t budget_ms, uint32_t *out_processed)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (out_processed != NULL) {
        *out_processed = 0;
    }
    (void)adf_lang_core_reap_cleanup();
    uint32_t limit = (max_events == 0U) ? ADF_LANG_DEFAULT_MAX_EVENTS : max_events;
    int64_t start_us = esp_timer_get_time();
    int64_t budget_us = (int64_t)budget_ms * 1000LL;
    uint32_t processed = 0;

    for (uint32_t n = 0; n < limit; n++) {
        if (budget_ms > 0U && n > 0U) {
            if (esp_timer_get_time() - start_us >= budget_us) {
                break;
            }
        }
        adf_lang_event_t ev;
        adf_lang_cb_entry_t matched[ADF_LANG_MAX_CALLBACKS];
        size_t match_count = 0;

        pthread_mutex_lock(&inbox->lock);
        if (!inbox->initialized || inbox->closing) {
            pthread_mutex_unlock(&inbox->lock);
            ESP_LOGE(TAG, "Dispatch failed: inbox is not initialized");
            return ESP_ERR_INVALID_STATE;
        }
        if (!pop_one_locked(&ev, esp_timer_get_time())) {
            pthread_mutex_unlock(&inbox->lock);
            break;
        }
        for (size_t i = 0; i < ADF_LANG_MAX_CALLBACKS; i++) {
            const adf_lang_cb_entry_t *entry = &inbox->callbacks[i];
            if (!entry->in_use || entry->cb == NULL) {
                continue;
            }
            if (entry->handle == NULL ||
                (entry->handle == ev.handle && generation_matches(entry->instance_gen, ev.instance_gen))) {
                matched[match_count++] = *entry;
            }
        }
        pthread_mutex_unlock(&inbox->lock);

#if CONFIG_ADF_LANG_AGENT
        adf_lang_agent_poll(&ev);
#endif  /* CONFIG_ADF_LANG_AGENT */
        for (size_t i = 0; i < match_count; i++) {
            matched[i].cb(&ev, matched[i].user_ctx);
        }
        processed++;
    }

    if (out_processed != NULL) {
        *out_processed = processed;
    }
    return ESP_OK;
}

void adf_lang_event_purge_handle(void *handle, uint32_t instance_gen)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (handle == NULL) {
        return;
    }
    pthread_mutex_lock(&inbox->lock);
    if (!inbox->initialized) {
        pthread_mutex_unlock(&inbox->lock);
        return;
    }
    for (size_t i = 0; i < ADF_LANG_MAX_CALLBACKS; i++) {
        if (inbox->callbacks[i].in_use && inbox->callbacks[i].handle == handle) {
            memset(&inbox->callbacks[i], 0, sizeof(inbox->callbacks[i]));
        }
    }
    uint32_t kept_count = 0;
    uint32_t total = inbox->count;
    uint32_t head = inbox->head;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t idx = (head + i) % CONFIG_ADF_LANG_EVENT_QUEUE_LEN;
        adf_lang_inbox_item_t item = inbox->ring[idx];
        bool drop = item.ev.handle == handle && generation_matches(instance_gen, item.ev.instance_gen);
        if (!drop) {
            uint32_t dst = (head + kept_count) % CONFIG_ADF_LANG_EVENT_QUEUE_LEN;
            if (dst != idx) {
                inbox->ring[dst] = item;
            }
            kept_count++;
        }
    }
    inbox->count = kept_count;
    pthread_mutex_unlock(&inbox->lock);
}

esp_err_t adf_lang_event_get_stats(adf_lang_event_stats_t *out_stats)
{
    adf_lang_inbox_t *inbox = event_inbox();
    if (out_stats == NULL) {
        ESP_LOGE(TAG, "Get statistics failed: null output");
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&inbox->lock);
    out_stats->queued = inbox->initialized ? inbox->count : 0;
    out_stats->high_watermark = inbox->high_watermark;
    out_stats->delivered_count = inbox->delivered_count;
    out_stats->dropped_count = inbox->dropped_count;
    out_stats->coalesced_count = inbox->coalesced_count;
    out_stats->max_latency_us = inbox->max_latency_us;
    pthread_mutex_unlock(&inbox->lock);
    out_stats->active_handles = adf_lang_core_handle_count();
    out_stats->retained_ops = adf_lang_op_retained_count();
    return ESP_OK;
}

void adf_lang_event_reset_stats(void)
{
    adf_lang_inbox_t *inbox = event_inbox();
    pthread_mutex_lock(&inbox->lock);
    inbox->high_watermark = inbox->count;
    inbox->delivered_count = 0;
    inbox->dropped_count = 0;
    inbox->coalesced_count = 0;
    inbox->max_latency_us = 0;
    pthread_mutex_unlock(&inbox->lock);
}

bool adf_lang_event_ready(void)
{
    adf_lang_inbox_t *inbox = event_inbox();
    pthread_mutex_lock(&inbox->lock);
    bool ready = inbox->initialized;
    pthread_mutex_unlock(&inbox->lock);
    return ready;
}
