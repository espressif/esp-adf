/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif  /* ESP_PLATFORM */

#include "adf_event_hub_port.h"
#include "adf_lang_core.h"
#include "adf_lang_event.h"
#include "adf_lang_types.h"

#define ADF_LANG_OP_MAX_WAITERS  4

/**
 * @brief  Waiter retained until both blocking and notification finish
 */
typedef struct {
    SemaphoreHandle_t  sem;            /*!< Semaphore used to signal completion */
    uint32_t           notifier_refs;  /*!< Pending notifications holding this waiter */
    bool               waiter_done;    /*!< Caller finished waiting */
} adf_lang_op_waiter_t;

/**
 * @brief  Operation result and waiters protected by the operation table lock
 */
typedef struct {
    bool                  in_use;                            /*!< Slot allocated */
    bool                  retained;                          /*!< Result retained for the caller */
    void                 *owner_handle;                      /*!< Handle that started the operation */
    adf_lang_op_result_t  result;                            /*!< Current progress or final result */
    adf_lang_op_waiter_t *waiters[ADF_LANG_OP_MAX_WAITERS];  /*!< Registered blocking callers */
} adf_lang_op_slot_t;

/**
 * @brief  Operations and their waiters share one lock across all bindings.
 */
typedef struct {
    pthread_mutex_t     lock;               /*!< Protects slot contents and sequence allocation */
    uint32_t            next_instance_gen;  /*!< Generation assigned to the next handle */
    uint32_t            next_op_seq;        /*!< Low word of the next operation ID */
    adf_lang_op_slot_t *slots;              /*!< Heap-allocated on first operation; prefers PSRAM */
} adf_lang_ops_t;

static const char *TAG = "ADF_LANG_OP";

static adf_lang_ops_t *operation_table(void)
{
    static adf_lang_ops_t table = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .next_instance_gen = 1U,
        .next_op_seq = 1U,
        .slots = NULL,
    };
    return &table;
}

static adf_lang_op_slot_t *find_slot_locked(adf_lang_ops_t *ops, adf_lang_op_id_t op_id)
{
    if (ops->slots == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
        if (ops->slots[i].in_use && ops->slots[i].result.op_id == op_id) {
            return &ops->slots[i];
        }
    }
    return NULL;
}

static adf_lang_op_slot_t *lock_slot(adf_lang_ops_t *ops, adf_lang_op_id_t op_id)
{
    pthread_mutex_lock(&ops->lock);
    adf_lang_op_slot_t *slot = find_slot_locked(ops, op_id);
    if (slot == NULL) {
        pthread_mutex_unlock(&ops->lock);
    }
    return slot;
}

static bool slot_has_waiters_locked(const adf_lang_op_slot_t *slot)
{
    for (size_t i = 0; i < ADF_LANG_OP_MAX_WAITERS; i++) {
        if (slot->waiters[i] != NULL) {
            return true;
        }
    }
    return false;
}

static void maybe_reclaim_slot_locked(adf_lang_op_slot_t *slot)
{
    if (slot->in_use && !slot->retained &&
        adf_lang_op_state_is_terminal(slot->result.state) &&
        !slot_has_waiters_locked(slot)) {
        memset(slot, 0, sizeof(*slot));
    }
}

static size_t retain_slot_waiters_locked(adf_lang_op_slot_t *slot,
                                         adf_lang_op_waiter_t **out_waiters,
                                         size_t capacity)
{
    size_t count = 0;
    for (size_t i = 0; i < ADF_LANG_OP_MAX_WAITERS && count < capacity; i++) {
        adf_lang_op_waiter_t *waiter = slot->waiters[i];
        if (waiter != NULL) {
            waiter->notifier_refs++;
            out_waiters[count++] = waiter;
        }
    }
    return count;
}

static void notify_waiters(adf_lang_op_waiter_t *const *waiters, size_t count)
{
    adf_lang_ops_t *ops = operation_table();
    for (size_t i = 0; i < count; i++) {
        xSemaphoreGive(waiters[i]->sem);
    }
    for (size_t i = 0; i < count; i++) {
        adf_lang_op_waiter_t *waiter = waiters[i];
        bool free_waiter = false;
        pthread_mutex_lock(&ops->lock);
        if (waiter->notifier_refs > 0) {
            waiter->notifier_refs--;
        }
        free_waiter = waiter->waiter_done && waiter->notifier_refs == 0;
        pthread_mutex_unlock(&ops->lock);
        if (free_waiter) {
            vSemaphoreDelete(waiter->sem);
            free(waiter);
        }
    }
}

static esp_err_t op_complete_internal(adf_lang_op_id_t op_id,
                                      adf_lang_op_state_t terminal_state,
                                      esp_err_t err,
                                      uint32_t bytes,
                                      uint32_t duration_ms,
                                      const char *text,
                                      const adf_lang_event_t *notify_ev)
{
    adf_lang_ops_t *ops = operation_table();
    if (op_id == ADF_LANG_OP_INVALID || !adf_lang_op_state_is_terminal(terminal_state)) {
        return ESP_ERR_INVALID_ARG;
    }

    adf_lang_op_waiter_t *to_wake[ADF_LANG_OP_MAX_WAITERS] = {0};
    size_t wake_count = 0;
    adf_lang_op_slot_t *slot = lock_slot(ops, op_id);
    if (slot == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (adf_lang_op_state_is_terminal(slot->result.state)) {
        pthread_mutex_unlock(&ops->lock);
        return ESP_OK;
    }

    slot->result.state = terminal_state;
    slot->result.err = err;
    if (bytes != 0 || terminal_state == ADF_LANG_OP_STATE_COMPLETED) {
        slot->result.bytes = bytes;
    }
    if (duration_ms != ADF_LANG_UNKNOWN_U32 || terminal_state == ADF_LANG_OP_STATE_COMPLETED) {
        slot->result.duration_ms = duration_ms;
    }
    if (text != NULL && text[0] != '\0') {
        strncpy(slot->result.text, text, sizeof(slot->result.text) - 1);
        slot->result.text[sizeof(slot->result.text) - 1] = '\0';
    }

    wake_count = retain_slot_waiters_locked(slot, to_wake, ADF_LANG_OP_MAX_WAITERS);
    maybe_reclaim_slot_locked(slot);
    pthread_mutex_unlock(&ops->lock);

    /* Post notification event after committing result and before waking op_waiters */
    if (notify_ev != NULL) {
        (void)adf_lang_event_post_ex(notify_ev, false);
    }

    notify_waiters(to_wake, wake_count);
    return ESP_OK;
}

static void cancel_operations(void *handle, uint32_t instance_gen, bool release_slots)
{
    adf_lang_ops_t *ops = operation_table();
    adf_lang_op_waiter_t *to_wake[CONFIG_ADF_LANG_OP_TABLE_LEN * ADF_LANG_OP_MAX_WAITERS] = {0};
    size_t wake_count = 0;
    pthread_mutex_lock(&ops->lock);
    if (ops->slots == NULL) {
        pthread_mutex_unlock(&ops->lock);
        return;
    }
    bool any_in_use = false;
    for (size_t i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
        adf_lang_op_slot_t *slot = &ops->slots[i];
        if (!slot->in_use) {
            continue;
        }
        if (handle != NULL && (slot->owner_handle != handle ||
                               (instance_gen != 0 && slot->result.instance_gen != instance_gen))) {
            any_in_use = true;
            continue;
        }
        bool terminal = adf_lang_op_state_is_terminal(slot->result.state);
        if (!terminal) {
            slot->result.state = ADF_LANG_OP_STATE_CANCELLED;
            slot->result.err = ESP_ERR_INVALID_STATE;
        }
        /* A full reset also wakes callers still returning from a completed operation. */
        if (!terminal || handle == NULL) {
            wake_count += retain_slot_waiters_locked(
                slot, &to_wake[wake_count],
                (CONFIG_ADF_LANG_OP_TABLE_LEN * ADF_LANG_OP_MAX_WAITERS) - wake_count);
        }
        if (release_slots) {
            slot->retained = false;
            maybe_reclaim_slot_locked(slot);
        }
        if (slot->in_use) {
            any_in_use = true;
        }
    }
    if (handle == NULL && release_slots && !any_in_use) {
        free(ops->slots);
        ops->slots = NULL;
    }
    pthread_mutex_unlock(&ops->lock);
    notify_waiters(to_wake, wake_count);
}

static void init_event(adf_lang_event_t *event, adf_lang_event_src_t src, void *handle, uint32_t instance_gen,
                       adf_lang_op_id_t op_id, int32_t type, int32_t stream, esp_err_t err, uint32_t value,
                       const char *text)
{
    memset(event, 0, sizeof(*event));
    event->src = src;
    event->type = type;
    event->stream = stream;
    event->err = err;
    event->value = value;
    event->op_id = op_id;
    event->instance_gen = instance_gen;
    event->handle = handle;
    if (text != NULL) {
        strncpy(event->text, text, sizeof(event->text) - 1);
    }
}

uint32_t adf_lang_instance_next_gen(void)
{
    adf_lang_ops_t *ops = operation_table();
    pthread_mutex_lock(&ops->lock);
    uint32_t gen = ops->next_instance_gen++;
    pthread_mutex_unlock(&ops->lock);
    return gen;
}

esp_err_t adf_lang_op_start(adf_lang_event_src_t src,
                            void *handle,
                            uint32_t instance_gen,
                            const char *text,
                            adf_lang_op_id_t *out_op)
{
    adf_lang_ops_t *ops = operation_table();
    if (out_op == NULL || instance_gen == 0U) {
        ESP_LOGE(TAG, "Start op failed: invalid arg (has_out=%d, gen=%u)", out_op != NULL, (unsigned)instance_gen);
        return ESP_ERR_INVALID_ARG;
    }

    pthread_mutex_lock(&ops->lock);
    if (ops->slots == NULL) {
#ifdef ESP_PLATFORM
        ops->slots = heap_caps_calloc(CONFIG_ADF_LANG_OP_TABLE_LEN, sizeof(*ops->slots),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif  /* ESP_PLATFORM */
        if (ops->slots == NULL) {
            ops->slots = calloc(CONFIG_ADF_LANG_OP_TABLE_LEN, sizeof(*ops->slots));
        }
        if (ops->slots == NULL) {
            pthread_mutex_unlock(&ops->lock);
            ESP_LOGE(TAG, "Start op failed: no memory for operation table");
            return ESP_ERR_NO_MEM;
        }
    }
    adf_lang_op_slot_t *free_slot = NULL;
    for (size_t i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
        if (!ops->slots[i].in_use) {
            free_slot = &ops->slots[i];
            break;
        }
    }
    if (free_slot == NULL) {
        /* MicroPython never runs a user-class __del__, so a fire-and-forget
         * Operation can leave a terminal slot retained forever. Reclaim the
         * oldest finished slot that has no waiters before failing. */
        for (size_t i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
            adf_lang_op_slot_t *slot = &ops->slots[i];
            if (slot->in_use && slot->retained &&
                adf_lang_op_state_is_terminal(slot->result.state) &&
                !slot_has_waiters_locked(slot)) {
                if (free_slot == NULL ||
                    (uint32_t)slot->result.op_id < (uint32_t)free_slot->result.op_id) {
                    free_slot = slot;
                }
            }
        }
        if (free_slot != NULL) {
            ESP_LOGW(TAG, "Start op: reclaiming terminal op %llu that was never released",
                     (unsigned long long)free_slot->result.op_id);
        }
    }
    if (free_slot == NULL) {
        pthread_mutex_unlock(&ops->lock);
        ESP_LOGE(TAG, "Start op failed: operation table full (%d retained slots)", CONFIG_ADF_LANG_OP_TABLE_LEN);
        return ESP_ERR_NO_MEM;
    }

    uint32_t seq = ops->next_op_seq++;
    adf_lang_op_id_t op_id = ((uint64_t)instance_gen << 32u) | (uint64_t)seq;

    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->in_use = true;
    free_slot->retained = true;
    free_slot->owner_handle = handle;
    free_slot->result.op_id = op_id;
    free_slot->result.instance_gen = instance_gen;
    free_slot->result.src = src;
    free_slot->result.state = ADF_LANG_OP_STATE_RUNNING;
    free_slot->result.err = ESP_OK;
    free_slot->result.duration_ms = ADF_LANG_UNKNOWN_U32;
    if (text != NULL) {
        strncpy(free_slot->result.text, text, sizeof(free_slot->result.text) - 1);
        free_slot->result.text[sizeof(free_slot->result.text) - 1] = '\0';
    }

    *out_op = op_id;
    pthread_mutex_unlock(&ops->lock);
    return ESP_OK;
}

esp_err_t adf_lang_op_update(adf_lang_op_id_t op_id,
                             adf_lang_op_state_t state,
                             uint32_t bytes,
                             uint32_t duration_ms)
{
    adf_lang_ops_t *ops = operation_table();
    if (op_id == ADF_LANG_OP_INVALID || adf_lang_op_state_is_terminal(state)) {
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_op_slot_t *slot = lock_slot(ops, op_id);
    if (slot == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (adf_lang_op_state_is_terminal(slot->result.state)) {
        pthread_mutex_unlock(&ops->lock);
        return ESP_ERR_INVALID_STATE;
    }
    slot->result.state = state;
    slot->result.bytes = bytes;
    slot->result.duration_ms = duration_ms;
    pthread_mutex_unlock(&ops->lock);
    return ESP_OK;
}

esp_err_t adf_lang_op_complete(adf_lang_op_id_t op_id,
                               adf_lang_op_state_t terminal_state,
                               esp_err_t err,
                               uint32_t bytes,
                               uint32_t duration_ms,
                               const char *text)
{
    return op_complete_internal(op_id, terminal_state, err, bytes, duration_ms, text, NULL);
}

void adf_lang_core_emit_op(adf_lang_event_src_t src, void *handle, uint32_t instance_gen, adf_lang_op_id_t op_id,
                           int32_t type, int32_t stream, esp_err_t err, uint32_t value, const char *text,
                           bool coalescible)
{
    adf_lang_event_t ev;
    init_event(&ev, src, handle, instance_gen, op_id, type, stream, err, value, text);
    (void)adf_lang_event_post_ex(&ev, coalescible);
}

esp_err_t adf_lang_core_complete_op(adf_lang_op_id_t op_id,
                                    adf_lang_op_state_t terminal_state,
                                    esp_err_t op_err,
                                    uint32_t bytes,
                                    uint32_t duration_ms,
                                    const char *text,
                                    adf_lang_event_src_t ev_src,
                                    void *handle,
                                    uint32_t instance_gen,
                                    int32_t ev_type,
                                    int32_t stream,
                                    esp_err_t ev_err,
                                    uint32_t ev_value)
{
    adf_lang_event_t ev;
    init_event(&ev, ev_src, handle, instance_gen, op_id, ev_type, stream, ev_err, ev_value, text);
    if (op_id == ADF_LANG_OP_INVALID) {
        (void)adf_lang_event_post_ex(&ev, false);
        return ESP_OK;
    }
    return op_complete_internal(op_id, terminal_state, op_err, bytes, duration_ms, text, &ev);
}

esp_err_t adf_lang_op_get_result(adf_lang_op_id_t op_id, adf_lang_op_result_t *out_result)
{
    adf_lang_ops_t *ops = operation_table();
    if (op_id == ADF_LANG_OP_INVALID || out_result == NULL) {
        ESP_LOGE(TAG, "Get result failed: invalid operation or output");
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_op_slot_t *slot = lock_slot(ops, op_id);
    if (slot == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    *out_result = slot->result;
    pthread_mutex_unlock(&ops->lock);
    return ESP_OK;
}

esp_err_t adf_lang_op_wait(adf_lang_op_id_t op_id, uint32_t timeout_ms, adf_lang_op_result_t *out_result)
{
    adf_lang_ops_t *ops = operation_table();
    if (op_id == ADF_LANG_OP_INVALID) {
        ESP_LOGE(TAG, "Wait failed: invalid operation");
        return ESP_ERR_INVALID_ARG;
    }

    adf_lang_op_slot_t *slot = lock_slot(ops, op_id);
    if (slot == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    bool terminal = adf_lang_op_state_is_terminal(slot->result.state);
    if (terminal || timeout_ms == 0) {
        if (out_result != NULL) {
            *out_result = slot->result;
        }
        pthread_mutex_unlock(&ops->lock);
        return terminal ? ESP_OK : ESP_ERR_TIMEOUT;
    }

    int waiter_idx = -1;
    for (int i = 0; i < ADF_LANG_OP_MAX_WAITERS; i++) {
        if (slot->waiters[i] == NULL) {
            waiter_idx = i;
            break;
        }
    }
    if (waiter_idx < 0) {
        pthread_mutex_unlock(&ops->lock);
        ESP_LOGE(TAG, "Wait failed: no free waiter slot");
        return ESP_ERR_NO_MEM;
    }

    adf_lang_op_waiter_t *waiter = calloc(1, sizeof(*waiter));
    if (waiter == NULL) {
        pthread_mutex_unlock(&ops->lock);
        ESP_LOGE(TAG, "Wait failed: no memory for waiter");
        return ESP_ERR_NO_MEM;
    }
    waiter->sem = xSemaphoreCreateBinary();
    if (waiter->sem == NULL) {
        free(waiter);
        pthread_mutex_unlock(&ops->lock);
        ESP_LOGE(TAG, "Wait failed: semaphore not allocated");
        return ESP_ERR_NO_MEM;
    }
    slot->waiters[waiter_idx] = waiter;
    pthread_mutex_unlock(&ops->lock);

    TickType_t ticks = (timeout_ms == ADF_LANG_WAIT_FOREVER) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    (void)xSemaphoreTake(waiter->sem, ticks ? ticks : 1);

    pthread_mutex_lock(&ops->lock);
    slot = find_slot_locked(ops, op_id);
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    if (slot != NULL) {
        if (slot->waiters[waiter_idx] == waiter) {
            slot->waiters[waiter_idx] = NULL;
        }
        if (out_result != NULL) {
            *out_result = slot->result;
        }
        ret = adf_lang_op_state_is_terminal(slot->result.state) ? ESP_OK : ESP_ERR_TIMEOUT;
        maybe_reclaim_slot_locked(slot);
    }
    waiter->waiter_done = true;
    bool free_waiter = waiter->notifier_refs == 0;
    pthread_mutex_unlock(&ops->lock);

    if (free_waiter) {
        vSemaphoreDelete(waiter->sem);
        free(waiter);
    }
    return ret;
}

esp_err_t adf_lang_op_release(adf_lang_op_id_t op_id)
{
    adf_lang_ops_t *ops = operation_table();
    if (op_id == ADF_LANG_OP_INVALID) {
        ESP_LOGE(TAG, "Release failed: invalid operation");
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_op_slot_t *slot = lock_slot(ops, op_id);
    if (slot == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    slot->retained = false;
    maybe_reclaim_slot_locked(slot);
    pthread_mutex_unlock(&ops->lock);
    return ESP_OK;
}

void adf_lang_op_cancel_by_owner(void *handle, uint32_t instance_gen, bool release_slots)
{
    if (handle != NULL) {
        cancel_operations(handle, instance_gen, release_slots);
    }
}

uint32_t adf_lang_op_retained_count(void)
{
    adf_lang_ops_t *ops = operation_table();
    uint32_t count = 0;
    pthread_mutex_lock(&ops->lock);
    if (ops->slots != NULL) {
        for (size_t i = 0; i < CONFIG_ADF_LANG_OP_TABLE_LEN; i++) {
            if (ops->slots[i].in_use) {
                count++;
            }
        }
    }
    pthread_mutex_unlock(&ops->lock);
    return count;
}

void adf_lang_op_reset_all(void)
{
    cancel_operations(NULL, 0, true);
}
