/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stddef.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_bt_hub.h"
#include "esp_bt_hub_classic.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "esp_pan_api.h"

#include "esp_bt_pan.h"
#include "esp_bt_pan_netif.h"

#define RX_FRAME_MAX_LEN      (ESP_BT_PAN_ETH_HEADER_LEN + ESP_PAN_MAX_WRITE_LEN)
#define PAN_WORKER_TASK_NAME  "pan_worker"
#define PAN_HUB_CLIENT_NAME   "esp_bt_pan"

/**
 * @brief  Control event kinds routed from the BTC callback to the PAN worker
 */
typedef enum {
    PAN_MESSAGE_INIT = 0,      /*!< Profile init result */
    PAN_MESSAGE_DEINIT,        /*!< Profile deinit result */
    PAN_MESSAGE_SET_ROLE,      /*!< Set-role result */
    PAN_MESSAGE_OPEN,          /*!< Link open result */
    PAN_MESSAGE_CLOSE,         /*!< Link close notification */
    PAN_MESSAGE_CONGESTION,    /*!< Link congestion change */
    PAN_MESSAGE_UPLINK_READY,  /*!< NAP uplink gained an IPv4 address */
    PAN_MESSAGE_UPLINK_LOST,   /*!< NAP uplink lost its IPv4 address */
} pan_message_type_t;

/**
 * @brief  Control event queued from the BTC callback to the PAN worker
 */
typedef struct {
    pan_message_type_t   type;        /*!< Control event kind */
    esp_pan_status_t     pan_status;  /*!< PAN stack status for this event */
    esp_pan_role_mask_t  role;        /*!< Roles reported by set-role */
    uint16_t             handle;      /*!< Link handle, or `ESP_PAN_INVALID_HANDLE` */
    esp_bd_addr_t        remote_bda;  /*!< Peer address for a link event */
    esp_pan_role_t       local_role;  /*!< Local role for an open event */
    esp_pan_role_t       peer_role;   /*!< Peer role for an open event */
    bool                 congested;   /*!< Congestion state for a congestion event */
} pan_control_message_t;

/**
 * @brief  RX frame queued from the BTC callback to the PAN worker
 */
typedef struct {
    uint8_t   slot;       /*!< RX pool slot that owns the frame */
    uint16_t  handle;     /*!< Link handle that received the frame */
    uint16_t  frame_len;  /*!< Ethernet frame length in bytes */
} pan_rx_message_t;

/**
 * @brief  One slot in the bounded RX frame pool
 */
typedef struct {
    uint8_t *frame;   /*!< Ethernet frame storage */
    bool     in_use;  /*!< True while the slot is owned by the worker or esp-netif */
} pan_rx_slot_t;

/**
 * @brief  One PAN netif lease slot
 */
typedef struct {
    uint32_t  token;       /*!< Lease token copied to the caller */
    uint32_t  generation;  /*!< Lifecycle generation that issued the lease */
    bool      in_use;      /*!< True while the lease is held */
} pan_netif_lease_slot_t;

/**
 * @brief  Active PAN link metadata retained until close
 */
typedef struct {
    uint16_t        handle;      /*!< Connection handle */
    esp_pan_role_t  local_role;  /*!< Active local role */
    esp_pan_role_t  peer_role;   /*!< Active peer role */
    esp_bd_addr_t   remote_bda;  /*!< Peer Bluetooth address */
} pan_link_entry_t;

/**
 * @brief  PAN profile runtime context
 */
typedef struct {
    esp_bt_pan_state_t          state;                                     /*!< Lifecycle state */
    esp_bt_pan_event_cb_t       event_cb;                                  /*!< Application event callback */
    void                       *event_user_ctx;                            /*!< Application callback context */
    esp_bt_hub_client_handle_t  client;                                    /*!< Hub client that pins the hub */
    QueueHandle_t               control_queue;                             /*!< Control events for the worker */
    QueueHandle_t               rx_queue;                                  /*!< RX frames for the worker */
    SemaphoreHandle_t           lifecycle_sem;                             /*!< Init completion wake-up */
    SemaphoreHandle_t           deinit_sem;                                /*!< Deinit completion wake-up */
    TaskHandle_t                worker;                                    /*!< PAN worker task */
    TaskHandle_t                callback_task;                             /*!< BTC task inside the callback */
    pan_rx_slot_t               rx_slots[ESP_BT_PAN_RX_POOL_SIZE];         /*!< RX frame pool */
    uint8_t                    *rx_storage;                                /*!< Storage backing `rx_slots` */
    pan_link_entry_t            links[ESP_BT_PAN_MAX_LINKS];               /*!< Open links and active metadata */
    uint16_t                    active_operations;                         /*!< Connect or disconnect in flight */
    uint16_t                    active_leases;                             /*!< Held netif leases */
    uint8_t                     link_count;                                /*!< Number of open links */
    esp_pan_role_mask_t         local_roles;                               /*!< Roles requested at init */
    uint32_t                    deinit_timeout_ms;                         /*!< Deinit wait copied from config */
    esp_err_t                   lifecycle_result;                          /*!< Result of init or deinit */
    esp_bt_pan_stats_t          stats;                                     /*!< Drop and reject counters */
    pan_control_message_t       emergency_message;                         /*!< Kept for a full control queue */
    pan_control_message_t       deinit_message;                            /*!< Deinit event kept off the queue */
    pan_netif_lease_slot_t      lease_slots[ESP_BT_PAN_MAX_NETIF_LEASES];  /*!< Netif lease table */
    uint32_t                    generation;                                /*!< Current lifecycle generation */
    uint32_t                    producers_in_flight;                       /*!< Producers in enqueue window */
    bool                        profile_active;                            /*!< PAN profile init completed */
    bool                        profile_release_required;                  /*!< Accepted init needs release */
    bool                        init_request_submitted;                    /*!< Init submitted, result pending */
    bool                        deinit_requested;                          /*!< Deinit submitted to the stack */
    bool                        deinit_finished;                           /*!< Deinit attempt has completed */
    bool                        emergency_pending;                         /*!< `emergency_message` is waiting */
    bool                        deinit_message_pending;                    /*!< `deinit_message` is waiting */
    bool                        control_overflow;                          /*!< A control event was dropped */
    bool                        rx_drop_pending;                           /*!< An RX drop still needs an event */
    bool                        lifecycle_finished;                        /*!< STOPPED reported, delivery off */
    bool                        cleanup_finished;                          /*!< Owned resources released this lifecycle */
    bool                        worker_cleanup_pending;                    /*!< Caller deferred local cleanup to the worker */
    bool                        worker_parked;                             /*!< Worker idle at its notify take */
    portMUX_TYPE                lock;                                      /*!< Protects this context */
} esp_bt_pan_context_t;

_Static_assert(offsetof(esp_bt_pan_context_t, lock) + sizeof(portMUX_TYPE) == sizeof(esp_bt_pan_context_t),
               "lock must remain the last member of esp_bt_pan_context_t");

static const char *TAG = "BT_PAN";
static esp_bt_pan_context_t s_context = {
    .state = ESP_BT_PAN_STATE_UNINITIALIZED,
    .lock  = portMUX_INITIALIZER_UNLOCKED,
};
static uint32_t s_generation_counter;
static uint32_t s_lease_token_counter;

static esp_err_t profile_deinit(void);
static esp_err_t profile_disconnect(uint16_t handle);

static bool role_is_single(esp_pan_role_mask_t roles)
{
    return roles == ESP_PAN_ROLE_PANU || roles == ESP_PAN_ROLE_GN || roles == ESP_PAN_ROLE_NAP;
}

static bool role_is_valid(esp_pan_role_t role)
{
    return role == ESP_PAN_ROLE_PANU || role == ESP_PAN_ROLE_GN || role == ESP_PAN_ROLE_NAP;
}

static bool role_pair_is_supported(esp_pan_role_t local_role, esp_pan_role_t peer_role)
{
    if (local_role == ESP_PAN_ROLE_PANU) {
        return peer_role == ESP_PAN_ROLE_PANU || peer_role == ESP_PAN_ROLE_GN || peer_role == ESP_PAN_ROLE_NAP;
    }
    return peer_role == ESP_PAN_ROLE_PANU && (local_role == ESP_PAN_ROLE_GN || local_role == ESP_PAN_ROLE_NAP);
}

static esp_bt_pan_netif_mode_t mode_from_role(esp_pan_role_mask_t roles)
{
    if (roles == ESP_PAN_ROLE_PANU) {
        return ESP_BT_PAN_NETIF_PANU;
    }
    if (roles == ESP_PAN_ROLE_GN) {
        return ESP_BT_PAN_NETIF_GN;
    }
    if (roles == ESP_PAN_ROLE_NAP) {
        return ESP_BT_PAN_NETIF_NAP;
    }
    return ESP_BT_PAN_NETIF_NONE;
}

static bool netif_matches_role(esp_bt_pan_netif_mode_t mode, esp_pan_role_mask_t roles)
{
    switch (mode) {
        case ESP_BT_PAN_NETIF_AUTO:
        case ESP_BT_PAN_NETIF_NONE:
            return true;
        case ESP_BT_PAN_NETIF_PANU:
            return (roles & ESP_PAN_ROLE_PANU) != 0;
        case ESP_BT_PAN_NETIF_GN:
            return (roles & ESP_PAN_ROLE_GN) != 0;
        case ESP_BT_PAN_NETIF_NAP:
            return (roles & ESP_PAN_ROLE_NAP) != 0;
        default:
            return false;
    }
}

static esp_err_t pan_status_to_err(esp_pan_status_t status)
{
    switch (status) {
        case ESP_PAN_SUCCESS:
            return ESP_OK;
        case ESP_PAN_BUSY:
            return ESP_ERR_INVALID_STATE;
        case ESP_PAN_NO_RESOURCE:
            return ESP_ERR_NO_MEM;
        case ESP_PAN_NEED_INIT:
        case ESP_PAN_NEED_DEINIT:
            return ESP_ERR_INVALID_STATE;
        case ESP_PAN_NO_CONNECTION:
            return ESP_ERR_NOT_FOUND;
        default:
            return ESP_FAIL;
    }
}

static bool lifecycle_context_is_forbidden(void)
{
    TaskHandle_t current = xTaskGetCurrentTaskHandle();
    bool forbidden;
    portENTER_CRITICAL(&s_context.lock);
    forbidden = current != NULL && (current == s_context.worker || current == s_context.callback_task);
    portEXIT_CRITICAL(&s_context.lock);
    return forbidden;
}

static void set_state(esp_bt_pan_state_t state)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.state = state;
    portEXIT_CRITICAL(&s_context.lock);
}

static esp_bt_pan_state_t state_get(void)
{
    esp_bt_pan_state_t state;
    portENTER_CRITICAL(&s_context.lock);
    state = s_context.state;
    portEXIT_CRITICAL(&s_context.lock);
    return state;
}

static bool operation_enter(void)
{
    bool ready;
    portENTER_CRITICAL(&s_context.lock);
    ready = s_context.state == ESP_BT_PAN_STATE_ROLE_READY;
    if (ready) {
        s_context.active_operations++;
    }
    portEXIT_CRITICAL(&s_context.lock);
    return ready;
}

static void operation_exit(void)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.active_operations--;
    portEXIT_CRITICAL(&s_context.lock);
}

static void emit_event(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data)
{
    if (s_context.event_cb != NULL) {
        s_context.event_cb(event, data, s_context.event_user_ctx);
    }
}

static bool link_add(uint16_t handle, esp_pan_role_t local_role, esp_pan_role_t peer_role,
                     const esp_bd_addr_t remote_bda)
{
    for (uint8_t i = 0; i < s_context.link_count; i++) {
        if (s_context.links[i].handle == handle) {
            s_context.links[i].local_role = local_role;
            s_context.links[i].peer_role = peer_role;
            memcpy(s_context.links[i].remote_bda, remote_bda, sizeof(s_context.links[i].remote_bda));
            return true;
        }
    }
    if (s_context.link_count == ESP_BT_PAN_MAX_LINKS) {
        return false;
    }
    pan_link_entry_t *entry = &s_context.links[s_context.link_count++];
    entry->handle = handle;
    entry->local_role = local_role;
    entry->peer_role = peer_role;
    memcpy(entry->remote_bda, remote_bda, sizeof(entry->remote_bda));
    return true;
}

static bool link_remove(uint16_t handle, pan_link_entry_t *out_entry)
{
    for (uint8_t i = 0; i < s_context.link_count; i++) {
        if (s_context.links[i].handle == handle) {
            if (out_entry != NULL) {
                *out_entry = s_context.links[i];
            }
            s_context.link_count--;
            if (i < s_context.link_count) {
                s_context.links[i] = s_context.links[s_context.link_count];
            }
            memset(&s_context.links[s_context.link_count], 0, sizeof(s_context.links[0]));
            return true;
        }
    }
    return false;
}

static bool link_exists(uint16_t handle)
{
    for (uint8_t i = 0; i < s_context.link_count; i++) {
        if (s_context.links[i].handle == handle) {
            return true;
        }
    }
    return false;
}

static int rx_slot_acquire(void)
{
    int slot = -1;
    portENTER_CRITICAL(&s_context.lock);
    for (int i = 0; i < ESP_BT_PAN_RX_POOL_SIZE; i++) {
        if (!s_context.rx_slots[i].in_use) {
            s_context.rx_slots[i].in_use = true;
            slot = i;
            break;
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
    return slot;
}

static void rx_slot_release(void *buffer, void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_context.lock);
    for (int i = 0; i < ESP_BT_PAN_RX_POOL_SIZE; i++) {
        if (s_context.rx_slots[i].frame == buffer) {
            s_context.rx_slots[i].in_use = false;
            break;
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
}

static void record_rx_drop(void)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.stats.dropped_rx_packets++;
    portEXIT_CRITICAL(&s_context.lock);
}

static uint32_t dropped_rx_count_get(void)
{
    uint32_t count;
    portENTER_CRITICAL(&s_context.lock);
    count = s_context.stats.dropped_rx_packets;
    portEXIT_CRITICAL(&s_context.lock);
    return count;
}

static void producer_exit(void)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.producers_in_flight--;
    portEXIT_CRITICAL(&s_context.lock);
}

static void queue_rx_drop_notification(bool notify_worker)
{
    TaskHandle_t worker = NULL;
    portENTER_CRITICAL(&s_context.lock);
    s_context.stats.dropped_rx_packets++;
    s_context.rx_drop_pending = true;
    if (notify_worker && s_context.worker != NULL) {
        worker = s_context.worker;
        s_context.producers_in_flight++;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (worker != NULL) {
        xTaskNotifyGive(worker);
        producer_exit();
    }
}

static bool rx_slots_all_free(void)
{
    bool all_free = true;
    portENTER_CRITICAL(&s_context.lock);
    for (int i = 0; i < ESP_BT_PAN_RX_POOL_SIZE; i++) {
        if (s_context.rx_slots[i].in_use) {
            all_free = false;
            break;
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
    return all_free;
}

/* Dequeues RX messages and returns their slots without delivering the frames. Teardown callers drop
 * them silently on purpose: no drop counter, no event. */
static void pan_rx_queue_drain_releasing(QueueHandle_t rx_queue)
{
    pan_rx_message_t rx_message;
    while (rx_queue != NULL && xQueueReceive(rx_queue, &rx_message, 0) == pdTRUE) {
        rx_slot_release(s_context.rx_slots[rx_message.slot].frame, NULL);
    }
}

static esp_err_t cleanup_owned_resources(void)
{
    portENTER_CRITICAL(&s_context.lock);
    bool lease_active = s_context.active_leases != 0;
    portEXIT_CRITICAL(&s_context.lock);
    if (lease_active) {
        ESP_LOGE(TAG, "Cleanup failed: a netif lease is still held");
        return ESP_ERR_INVALID_STATE;
    }
    pan_rx_queue_drain_releasing(s_context.rx_queue);
    esp_err_t ret = esp_bt_pan_netif_deinit();
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(ESP_BT_PAN_RX_DRAIN_TIMEOUT_MS);
    while (!rx_slots_all_free() && xTaskGetTickCount() - start < timeout) {
        vTaskDelay(1);
        /* The worker is the only RX consumer and is parked here, so a straggler DATA_IND accepted
         * while the netif was being torn down would hold its slot forever; keep draining so the
         * wait converges. */
        pan_rx_queue_drain_releasing(s_context.rx_queue);
    }
    if (!rx_slots_all_free()) {
        ESP_LOGW(TAG, "Cleanup deferred: RX buffers did not drain after %u ms", ESP_BT_PAN_RX_DRAIN_TIMEOUT_MS);
        return ESP_ERR_TIMEOUT;
    }
    esp_bt_pan_netif_disarm_rx_release();
    if (s_context.client != NULL) {
        ret = esp_bt_hub_client_close(s_context.client);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Cleanup client: close returned %s", esp_err_to_name(ret));
            return ret;
        } else {
            s_context.client = NULL;
        }
    }
    s_context.link_count = 0;
    memset(s_context.links, 0, sizeof(s_context.links));
    return ESP_OK;
}

static void finish_local_cleanup(esp_err_t result)
{
    /* Worker-only and serialized per lifecycle; a retry may reach this after an earlier pass
     * already released everything, so cleanup and the STOPPED report both run only once. */
    portENTER_CRITICAL(&s_context.lock);
    bool cleanup_finished = s_context.cleanup_finished;
    portEXIT_CRITICAL(&s_context.lock);
    esp_err_t cleanup_result = cleanup_finished ? ESP_OK : cleanup_owned_resources();
    if (result == ESP_OK && cleanup_result != ESP_OK) {
        result = cleanup_result;
    }
    portENTER_CRITICAL(&s_context.lock);
    if (cleanup_result == ESP_OK) {
        s_context.cleanup_finished = true;
        s_context.lifecycle_finished = true;
    }
    bool fault = s_context.state == ESP_BT_PAN_STATE_FAULT || result != ESP_OK || cleanup_result != ESP_OK;
    if (fault) {
        s_context.state = ESP_BT_PAN_STATE_FAULT;
    }
    s_context.lifecycle_result = result;
    if (!s_context.profile_active) {
        s_context.callback_task = NULL;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (!cleanup_finished) {
        esp_bt_pan_event_data_t data = {
            .status = result,
            .handle = ESP_PAN_INVALID_HANDLE,
            .dropped_rx_packets = dropped_rx_count_get(),
        };
        emit_event(cleanup_result == ESP_OK ? ESP_BT_PAN_EVENT_STOPPED : ESP_BT_PAN_EVENT_FAULT, &data);
    }
    if (s_context.lifecycle_sem != NULL) {
        xSemaphoreGive(s_context.lifecycle_sem);
    }
}

static void complete_deinit_wait(void)
{
    portENTER_CRITICAL(&s_context.lock);
    /* Cleared only after the cleanup pass: an early clear would let a retrying caller run a
     * second concurrent cleanup while the worker is still finishing the first one. */
    s_context.deinit_requested = false;
    s_context.deinit_finished = true;
    portEXIT_CRITICAL(&s_context.lock);
    if (s_context.deinit_sem != NULL) {
        xSemaphoreGive(s_context.deinit_sem);
    }
}

static bool deinit_wait_finished(void)
{
    bool finished;
    portENTER_CRITICAL(&s_context.lock);
    finished = s_context.deinit_finished;
    portEXIT_CRITICAL(&s_context.lock);
    return finished;
}

static esp_err_t wait_deinit_finished(uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
    while (!deinit_wait_finished()) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) {
            return ESP_ERR_TIMEOUT;
        }
        xSemaphoreTake(s_context.deinit_sem, timeout - elapsed);
    }
    return ESP_OK;
}

static void request_fault_cleanup(esp_err_t reason)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.state = ESP_BT_PAN_STATE_FAULT;
    s_context.lifecycle_result = reason;
    bool profile_active = s_context.profile_active;
    bool release_required = s_context.profile_release_required;
    portEXIT_CRITICAL(&s_context.lock);
    esp_bt_pan_event_data_t data = {
        .status = reason,
        .handle = ESP_PAN_INVALID_HANDLE,
        .dropped_rx_packets = dropped_rx_count_get(),
    };
    emit_event(ESP_BT_PAN_EVENT_FAULT, &data);
    if (profile_active) {
        bool submit = false;
        portENTER_CRITICAL(&s_context.lock);
        if (!s_context.deinit_requested) {
            s_context.deinit_requested = true;
            s_context.deinit_finished = false;
            submit = true;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (submit) {
            esp_err_t ret = profile_deinit();
            if (ret != ESP_OK) {
                portENTER_CRITICAL(&s_context.lock);
                s_context.deinit_requested = false;
                portEXIT_CRITICAL(&s_context.lock);
                ESP_LOGE(TAG, "Fault cleanup failed: PAN deinit returned %s", esp_err_to_name(ret));
                xSemaphoreGive(s_context.lifecycle_sem);
                complete_deinit_wait();
            }
        }
        return;
    }
    if (release_required) {
        xSemaphoreGive(s_context.lifecycle_sem);
        return;
    }
    finish_local_cleanup(reason);
}

/* Runtime fault: the application releases the kept resources through esp_bt_pan_deinit(). */
static void report_runtime_fault(esp_err_t reason)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.state = ESP_BT_PAN_STATE_FAULT;
    s_context.lifecycle_result = reason;
    portEXIT_CRITICAL(&s_context.lock);
    esp_bt_pan_event_data_t data = {
        .status = reason,
        .handle = ESP_PAN_INVALID_HANDLE,
        .dropped_rx_packets = dropped_rx_count_get(),
    };
    emit_event(ESP_BT_PAN_EVENT_FAULT, &data);
}

static void process_control_message(const pan_control_message_t *message)
{
    esp_bt_pan_event_data_t data = {
        .status = pan_status_to_err(message->pan_status),
        .handle = message->handle,
        .local_role = message->local_role,
        .peer_role = message->peer_role,
        .congested = message->congested,
        .dropped_rx_packets = dropped_rx_count_get(),
    };
    memcpy(data.remote_bda, message->remote_bda, sizeof(data.remote_bda));

    switch (message->type) {
        case PAN_MESSAGE_INIT: {
            portENTER_CRITICAL(&s_context.lock);
            s_context.init_request_submitted = false;
            esp_bt_pan_state_t state = s_context.state;
            portEXIT_CRITICAL(&s_context.lock);
            if (state != ESP_BT_PAN_STATE_INIT_SUBMITTED) {
                break;
            }
            if (message->pan_status != ESP_PAN_SUCCESS) {
                ESP_LOGE(TAG, "Initialize failed: profile status %d", message->pan_status);
                request_fault_cleanup(data.status);
                break;
            }
            portENTER_CRITICAL(&s_context.lock);
            if (s_context.state != ESP_BT_PAN_STATE_INIT_SUBMITTED) {
                portEXIT_CRITICAL(&s_context.lock);
                break;
            }
            s_context.profile_active = true;
            s_context.state = ESP_BT_PAN_STATE_PROFILE_READY;
            portEXIT_CRITICAL(&s_context.lock);
            break;
        }
        case PAN_MESSAGE_SET_ROLE:
            if (state_get() != ESP_BT_PAN_STATE_PROFILE_READY) {
                break;
            }
            if (message->pan_status != ESP_PAN_SUCCESS) {
                ESP_LOGE(TAG, "Initialize failed: role status %d", message->pan_status);
                if (state_get() == ESP_BT_PAN_STATE_PROFILE_READY) {
                    request_fault_cleanup(data.status);
                }
                break;
            }
            if ((message->role & s_context.local_roles) != s_context.local_roles) {
                ESP_LOGE(TAG,
                         "Initialize failed: registered roles 0x%x do not match "
                         "requested roles 0x%x",
                         message->role, s_context.local_roles);
                if (state_get() == ESP_BT_PAN_STATE_PROFILE_READY) {
                    request_fault_cleanup(ESP_FAIL);
                }
                break;
            }
            {
                esp_bt_cod_t cod = {
                    .service = ESP_BT_COD_SRVC_NETWORKING,
                };
                esp_err_t ret = esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_SERVICE_CLASS);

                if (ret != ESP_OK) {
                    ESP_LOGE(TAG, "Initialize failed: Networking service class returned %s", esp_err_to_name(ret));
                    if (state_get() == ESP_BT_PAN_STATE_PROFILE_READY) {
                        request_fault_cleanup(ret);
                    }
                    break;
                }
                if ((s_context.local_roles & (ESP_PAN_ROLE_GN | ESP_PAN_ROLE_NAP)) != 0) {
                    ret = esp_bt_hub_classic_scan_mode_set(s_context.client, true, ESP_BT_HUB_DISCOVERABLE_GENERAL);
                    if (ret != ESP_OK) {
                        ESP_LOGE(TAG, "Initialize failed: scan mode returned %s", esp_err_to_name(ret));
                        if (state_get() == ESP_BT_PAN_STATE_PROFILE_READY) {
                            request_fault_cleanup(ret);
                        }
                        break;
                    }
                }
            }
            portENTER_CRITICAL(&s_context.lock);
            if (s_context.state != ESP_BT_PAN_STATE_PROFILE_READY) {
                portEXIT_CRITICAL(&s_context.lock);
                break;
            }
            s_context.state = ESP_BT_PAN_STATE_ROLE_READY;
            s_context.lifecycle_result = ESP_OK;
            portEXIT_CRITICAL(&s_context.lock);
            emit_event(ESP_BT_PAN_EVENT_READY, &data);
            xSemaphoreGive(s_context.lifecycle_sem);
            break;
        case PAN_MESSAGE_DEINIT: {
            bool released = message->pan_status == ESP_PAN_SUCCESS || message->pan_status == ESP_PAN_NEED_INIT;
            portENTER_CRITICAL(&s_context.lock);
            s_context.init_request_submitted = false;
            if (released) {
                s_context.profile_active = false;
                s_context.profile_release_required = false;
            }
            esp_err_t lifecycle_result = s_context.lifecycle_result;
            portEXIT_CRITICAL(&s_context.lock);
            if (!released) {
                ESP_LOGE(TAG, "Deinitialize failed: profile status %d", message->pan_status);
                portENTER_CRITICAL(&s_context.lock);
                s_context.state = ESP_BT_PAN_STATE_FAULT;
                s_context.lifecycle_result = data.status;
                portEXIT_CRITICAL(&s_context.lock);
                xSemaphoreGive(s_context.lifecycle_sem);
                complete_deinit_wait();
                break;
            }
            finish_local_cleanup(state_get() == ESP_BT_PAN_STATE_FAULT ? lifecycle_result : ESP_OK);
            complete_deinit_wait();
            break;
        }
        case PAN_MESSAGE_OPEN: {
            if (message->pan_status != ESP_PAN_SUCCESS) {
                emit_event(ESP_BT_PAN_EVENT_LINK_OPEN_FAILED, &data);
                break;
            }
            bool was_existing = link_exists(message->handle);
            if (!link_add(message->handle, message->local_role, message->peer_role, message->remote_bda)) {
                portENTER_CRITICAL(&s_context.lock);
                s_context.stats.rejected_links++;
                portEXIT_CRITICAL(&s_context.lock);
                data.status = ESP_ERR_NO_MEM;
                emit_event(ESP_BT_PAN_EVENT_LINK_REJECTED, &data);
                esp_err_t ret = profile_disconnect(message->handle);
                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "Reject link %u: disconnect returned %s", message->handle, esp_err_to_name(ret));
                }
                break;
            }
            if (!was_existing && esp_bt_pan_netif_get() != NULL &&
                !esp_bt_pan_netif_on_open(message->handle, message->remote_bda)) {
                link_remove(message->handle, NULL);
                portENTER_CRITICAL(&s_context.lock);
                s_context.stats.rejected_links++;
                portEXIT_CRITICAL(&s_context.lock);
                data.status = ESP_ERR_NO_MEM;
                emit_event(ESP_BT_PAN_EVENT_LINK_REJECTED, &data);
                esp_err_t ret = profile_disconnect(message->handle);
                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "Reject link %u: disconnect returned %s", message->handle, esp_err_to_name(ret));
                }
                break;
            }
            emit_event(ESP_BT_PAN_EVENT_LINK_OPENED, &data);
            break;
        }
        case PAN_MESSAGE_CLOSE: {
            pan_link_entry_t closed = {0};
            if (!link_remove(message->handle, &closed)) {
                /* Echoed for a rejected link, or a straggler from before a re-init. */
                break;
            }
            data.local_role = closed.local_role;
            data.peer_role = closed.peer_role;
            memcpy(data.remote_bda, closed.remote_bda, sizeof(data.remote_bda));
            esp_bt_pan_netif_on_close(message->handle);
            emit_event(ESP_BT_PAN_EVENT_LINK_CLOSED, &data);
            break;
        }
        case PAN_MESSAGE_CONGESTION:
            if (!link_exists(message->handle)) {
                break;
            }
            esp_bt_pan_netif_on_congestion(message->handle, message->congested);
            emit_event(ESP_BT_PAN_EVENT_CONGESTION, &data);
            break;
        case PAN_MESSAGE_UPLINK_READY:
        case PAN_MESSAGE_UPLINK_LOST: {
            esp_err_t ret = esp_bt_pan_netif_on_uplink_changed(message->type == PAN_MESSAGE_UPLINK_READY);
            if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "Update uplink forwarding: %s", esp_err_to_name(ret));
            }
            break;
        }
        default:
            break;
    }
}

static void process_rx_message(const pan_rx_message_t *message)
{
    uint8_t *frame = s_context.rx_slots[message->slot].frame;
    if (!link_exists(message->handle) || esp_bt_pan_netif_get() == NULL) {
        rx_slot_release(frame, NULL);
        return;
    }
    esp_err_t ret = esp_bt_pan_netif_receive_frame(message->handle, frame, message->frame_len);
    if (ret != ESP_OK) {
        /* Only ESP_ERR_INVALID_ARG leaves the frame rejected and still owned here; every other
         * failure already handed it to esp_netif_receive(), which returned it through the RX
         * release callback. Releasing again would free a slot the BTC task may have re-acquired
         * and queued in between, leaving two queued messages sharing one buffer. */
        if (ret == ESP_ERR_INVALID_ARG) {
            rx_slot_release(frame, NULL);
        }
        record_rx_drop();
        ESP_LOGW(TAG, "Receive frame: esp-netif returned %s", esp_err_to_name(ret));
        esp_bt_pan_event_data_t data = {
            .status = ret,
            .handle = message->handle,
            .dropped_rx_packets = dropped_rx_count_get(),
        };
        emit_event(ESP_BT_PAN_EVENT_RX_DROPPED, &data);
    }
}

/* Takes a caller-deferred cleanup request; true when one was pending. */
static bool take_worker_cleanup_pending(void)
{
    portENTER_CRITICAL(&s_context.lock);
    bool pending = s_context.worker_cleanup_pending;
    if (pending) {
        s_context.worker_cleanup_pending = false;
    }
    portEXIT_CRITICAL(&s_context.lock);
    return pending;
}

/* Reports the deferred local cleanup and wakes the deinit waiter. */
static void run_deferred_cleanup(void)
{
    esp_bt_pan_state_t state;
    esp_err_t lifecycle_result;
    portENTER_CRITICAL(&s_context.lock);
    state = s_context.state;
    lifecycle_result = s_context.lifecycle_result;
    portEXIT_CRITICAL(&s_context.lock);
    finish_local_cleanup(state == ESP_BT_PAN_STATE_FAULT ? lifecycle_result : ESP_OK);
    complete_deinit_wait();
}

static void pan_worker(void *arg)
{
    (void)arg;
    for (;;) {
        portENTER_CRITICAL(&s_context.lock);
        s_context.worker_parked = true;
        portEXIT_CRITICAL(&s_context.lock);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        portENTER_CRITICAL(&s_context.lock);
        s_context.worker_parked = false;
        bool lifecycle_finished = s_context.lifecycle_finished;
        QueueHandle_t control_queue = s_context.control_queue;
        QueueHandle_t rx_queue = s_context.rx_queue;
        portEXIT_CRITICAL(&s_context.lock);
        if (control_queue == NULL || rx_queue == NULL) {
            /* A teardown withdrew the runtime: touch nothing it is about to free. */
            continue;
        }
        if (lifecycle_finished) {
            /* Terminal STOPPED was reported: drain stragglers silently so the application callback
             * is never re-entered, but still return RX slots to keep the teardown accounting. */
            pan_control_message_t control_message;
            while (xQueueReceive(control_queue, &control_message, 0) == pdTRUE) {
            }
            portENTER_CRITICAL(&s_context.lock);
            s_context.control_overflow = false;
            s_context.rx_drop_pending = false;
            portEXIT_CRITICAL(&s_context.lock);
            pan_rx_queue_drain_releasing(rx_queue);
            if (take_worker_cleanup_pending()) {
                /* A deinit retry after a teardown-timeout FAULT waits on it: re-report so its
                 * second destroy can proceed, without re-running the finished cleanup. */
                run_deferred_cleanup();
            }
            continue;
        }
        pan_control_message_t control_message;
        while (xQueueReceive(control_queue, &control_message, 0) == pdTRUE) {
            esp_bt_pan_state_t state = state_get();
            if (state == ESP_BT_PAN_STATE_FAULT && control_message.type != PAN_MESSAGE_INIT &&
                control_message.type != PAN_MESSAGE_SET_ROLE && control_message.type != PAN_MESSAGE_DEINIT &&
                control_message.type != PAN_MESSAGE_CLOSE) {
                continue;
            }
            if (state == ESP_BT_PAN_STATE_DEINIT_SUBMITTED && control_message.type != PAN_MESSAGE_CLOSE &&
                control_message.type != PAN_MESSAGE_DEINIT && control_message.type != PAN_MESSAGE_INIT &&
                control_message.type != PAN_MESSAGE_SET_ROLE) {
                continue;
            }
            process_control_message(&control_message);
        }
        bool cleanup_pending = take_worker_cleanup_pending();
        if (cleanup_pending) {
            /* A caller deferred its local cleanup here; run it after the queued events were
             * drained, so a straggler can never reach the netif mid-cleanup. finish_local_cleanup
             * flips the state and reports STOPPED, and stays a no-op if it already ran. */
            run_deferred_cleanup();
            continue;
        }
        pan_control_message_t deinit_message;
        bool deinit_message_pending;
        portENTER_CRITICAL(&s_context.lock);
        deinit_message_pending = s_context.deinit_message_pending;
        if (deinit_message_pending) {
            deinit_message = s_context.deinit_message;
            s_context.deinit_message_pending = false;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (deinit_message_pending) {
            process_control_message(&deinit_message);
            continue;
        }
        pan_control_message_t emergency_message;
        bool emergency_pending;
        portENTER_CRITICAL(&s_context.lock);
        emergency_pending = s_context.emergency_pending;
        if (emergency_pending) {
            emergency_message = s_context.emergency_message;
            s_context.emergency_pending = false;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (emergency_pending) {
            process_control_message(&emergency_message);
        }
        portENTER_CRITICAL(&s_context.lock);
        bool control_overflow = s_context.control_overflow;
        s_context.control_overflow = false;
        esp_bt_pan_state_t overflow_state = s_context.state;
        portEXIT_CRITICAL(&s_context.lock);
        if (control_overflow) {
            ESP_LOGE(TAG, "Worker failed: control queue overflow");
            if (overflow_state == ESP_BT_PAN_STATE_ROLE_READY) {
                report_runtime_fault(ESP_ERR_NO_MEM);
            } else if (overflow_state != ESP_BT_PAN_STATE_FAULT) {
                request_fault_cleanup(ESP_ERR_NO_MEM);
            }
        }
        portENTER_CRITICAL(&s_context.lock);
        bool rx_drop_pending = s_context.rx_drop_pending;
        s_context.rx_drop_pending = false;
        uint32_t dropped_rx_packets = s_context.stats.dropped_rx_packets;
        portEXIT_CRITICAL(&s_context.lock);
        if (rx_drop_pending) {
            esp_bt_pan_event_data_t data = {
                .status = ESP_ERR_NO_MEM,
                .handle = ESP_PAN_INVALID_HANDLE,
                .dropped_rx_packets = dropped_rx_packets,
            };
            emit_event(ESP_BT_PAN_EVENT_RX_DROPPED, &data);
        }
        pan_rx_message_t rx_message;
        while (xQueueReceive(rx_queue, &rx_message, 0) == pdTRUE) {
            process_rx_message(&rx_message);
        }
    }
}

static void enqueue_control(const pan_control_message_t *message)
{
    portENTER_CRITICAL(&s_context.lock);
    QueueHandle_t control_queue = s_context.control_queue;
    TaskHandle_t worker = s_context.worker;
    if (control_queue != NULL) {
        s_context.producers_in_flight++;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (control_queue == NULL) {
        return;
    }
    if (message->type == PAN_MESSAGE_DEINIT) {
        portENTER_CRITICAL(&s_context.lock);
        s_context.deinit_message = *message;
        s_context.deinit_message_pending = true;
        portEXIT_CRITICAL(&s_context.lock);
    } else if (xQueueSend(control_queue, message, 0) != pdTRUE) {
        bool lifecycle_event = message->type == PAN_MESSAGE_INIT || message->type == PAN_MESSAGE_SET_ROLE ||
                               message->type == PAN_MESSAGE_DEINIT;
        portENTER_CRITICAL(&s_context.lock);
        if (lifecycle_event && !s_context.emergency_pending) {
            s_context.emergency_message = *message;
            s_context.emergency_pending = true;
        } else {
            s_context.stats.dropped_control_events++;
            s_context.control_overflow = true;
        }
        portEXIT_CRITICAL(&s_context.lock);
    }
    if (worker != NULL) {
        xTaskNotifyGive(worker);
    }
    producer_exit();
}

static void uplink_event_callback(bool available, void *ctx)
{
    (void)ctx;
    pan_control_message_t message = {
        .type = available ? PAN_MESSAGE_UPLINK_READY : PAN_MESSAGE_UPLINK_LOST,
        .handle = ESP_PAN_INVALID_HANDLE,
    };
    enqueue_control(&message);
}

static void enqueue_rx(const esp_pan_cb_param_t *param, bool notify_worker)
{
    portENTER_CRITICAL(&s_context.lock);
    QueueHandle_t rx_queue = s_context.rx_queue;
    TaskHandle_t worker = s_context.worker;
    if (rx_queue != NULL) {
        s_context.producers_in_flight++;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (rx_queue == NULL) {
        return;
    }
    int slot = -1;
    if (param->data_ind.len != 0 && param->data_ind.len <= ESP_PAN_MAX_WRITE_LEN && param->data_ind.data != NULL) {
        slot = rx_slot_acquire();
    }
    if (slot < 0) {
        queue_rx_drop_notification(notify_worker);
        producer_exit();
        return;
    }
    uint8_t *frame = s_context.rx_slots[slot].frame;
    memcpy(frame, param->data_ind.dst, ESP_BD_ADDR_LEN);
    memcpy(frame + ESP_BD_ADDR_LEN, param->data_ind.src, ESP_BD_ADDR_LEN);
    frame[ESP_BT_PAN_ETH_TYPE_OFFSET] = (uint8_t)(param->data_ind.protocol >> 8);
    frame[ESP_BT_PAN_ETH_TYPE_OFFSET + 1] = (uint8_t)param->data_ind.protocol;
    memcpy(frame + ESP_BT_PAN_ETH_HEADER_LEN, param->data_ind.data, param->data_ind.len);
    pan_rx_message_t message = {
        .slot = slot,
        .handle = param->data_ind.handle,
        .frame_len = ESP_BT_PAN_ETH_HEADER_LEN + param->data_ind.len,
    };
    if (xQueueSend(rx_queue, &message, 0) != pdTRUE) {
        rx_slot_release(frame, NULL);
        queue_rx_drop_notification(notify_worker);
    } else if (notify_worker && worker != NULL) {
        xTaskNotifyGive(worker);
    }
    producer_exit();
}

static void pan_callback(esp_pan_cb_event_t event, esp_pan_cb_param_t *param)
{
    portENTER_CRITICAL(&s_context.lock);
    s_context.callback_task = xTaskGetCurrentTaskHandle();
    portEXIT_CRITICAL(&s_context.lock);
    if (param == NULL) {
        ESP_LOGE(TAG, "Process PAN callback failed: param is NULL");
        return;
    }
    pan_control_message_t message = {
        .handle = ESP_PAN_INVALID_HANDLE,
    };
    switch (event) {
        case ESP_PAN_INIT_EVT:
            message.type = PAN_MESSAGE_INIT;
            message.pan_status = param->init.status;
            break;
        case ESP_PAN_DEINIT_EVT:
            message.type = PAN_MESSAGE_DEINIT;
            message.pan_status = param->deinit.status;
            break;
        case ESP_PAN_SET_ROLE_EVT:
            message.type = PAN_MESSAGE_SET_ROLE;
            message.pan_status = param->set_role.status;
            message.role = param->set_role.role;
            break;
        case ESP_PAN_OPEN_EVT:
            message.type = PAN_MESSAGE_OPEN;
            message.pan_status = param->open.status;
            message.handle = param->open.handle;
            message.local_role = param->open.local_role;
            message.peer_role = param->open.peer_role;
            memcpy(message.remote_bda, param->open.remote_bda, sizeof(message.remote_bda));
            break;
        case ESP_PAN_CLOSE_EVT:
            message.type = PAN_MESSAGE_CLOSE;
            message.handle = param->close.handle;
            break;
        case ESP_PAN_CONG_EVT:
            message.type = PAN_MESSAGE_CONGESTION;
            message.handle = param->cong.handle;
            message.congested = param->cong.cong;
            break;
        case ESP_PAN_DATA_IND_EVT:
            enqueue_rx(param, true);
            return;
        default:
            return;
    }
    enqueue_control(&message);
}

static esp_err_t profile_deinit(void)
{
    return esp_pan_deinit();
}

static esp_err_t profile_disconnect(uint16_t handle)
{
    return esp_pan_disconnect(handle);
}

static esp_err_t create_runtime(void)
{
    /* The worker is only created below; never let a stale park let a later teardown skip its wait. */
    s_context.worker_parked = false;
    s_context.control_queue = xQueueCreate(ESP_BT_PAN_EVENT_QUEUE_SIZE, sizeof(pan_control_message_t));
    s_context.rx_queue = xQueueCreate(ESP_BT_PAN_RX_POOL_SIZE, sizeof(pan_rx_message_t));
    s_context.lifecycle_sem = xSemaphoreCreateBinary();
    s_context.deinit_sem = xSemaphoreCreateBinary();
    s_context.rx_storage = malloc(ESP_BT_PAN_RX_POOL_SIZE * RX_FRAME_MAX_LEN);
    if (s_context.control_queue == NULL || s_context.rx_queue == NULL || s_context.lifecycle_sem == NULL ||
        s_context.deinit_sem == NULL || s_context.rx_storage == NULL) {
        ESP_LOGE(TAG, "Initialize failed: unable to allocate worker resources");
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < ESP_BT_PAN_RX_POOL_SIZE; i++) {
        s_context.rx_slots[i].frame = s_context.rx_storage + (i * RX_FRAME_MAX_LEN);
    }
    BaseType_t created = xTaskCreate(pan_worker, PAN_WORKER_TASK_NAME, ESP_BT_PAN_WORKER_STACK_SIZE, NULL,
                                     ESP_BT_PAN_WORKER_PRIORITY, &s_context.worker);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Initialize failed: unable to create PAN worker");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t wait_for_producers(void)
{
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(ESP_BT_PAN_PRODUCER_DRAIN_TIMEOUT_MS);
    for (;;) {
        portENTER_CRITICAL(&s_context.lock);
        bool producers_drained = s_context.producers_in_flight == 0;
        portEXIT_CRITICAL(&s_context.lock);
        if (producers_drained) {
            return ESP_OK;
        }
        if (xTaskGetTickCount() - start >= timeout) {
            ESP_LOGW(TAG, "Teardown deferred: enqueue producers did not drain after %u ms",
                     ESP_BT_PAN_PRODUCER_DRAIN_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

static esp_err_t destroy_runtime(void)
{
    /* The completion signal is given from inside a cleanup pass, and the worker may still owe a
     * deferred pass or a straggler drain afterwards, so nothing may be freed until it is parked
     * at its notify take. Withdrawing the handles in the same critical section that observes the
     * park keeps the worker from starting another iteration in between. */
    TaskHandle_t worker;
    QueueHandle_t control_queue;
    QueueHandle_t rx_queue;
    SemaphoreHandle_t lifecycle_sem;
    SemaphoreHandle_t deinit_sem;
    uint8_t *rx_storage;
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(ESP_BT_PAN_PRODUCER_DRAIN_TIMEOUT_MS);
    for (;;) {
        portENTER_CRITICAL(&s_context.lock);
        bool worker_idle = s_context.worker == NULL || s_context.worker_parked;
        if (worker_idle) {
            worker = s_context.worker;
            control_queue = s_context.control_queue;
            rx_queue = s_context.rx_queue;
            lifecycle_sem = s_context.lifecycle_sem;
            deinit_sem = s_context.deinit_sem;
            rx_storage = s_context.rx_storage;
            s_context.worker = NULL;
            s_context.control_queue = NULL;
            s_context.rx_queue = NULL;
            s_context.lifecycle_sem = NULL;
            s_context.deinit_sem = NULL;
            s_context.rx_storage = NULL;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (worker_idle) {
            break;
        }
        if (xTaskGetTickCount() - start >= timeout) {
            ESP_LOGW(TAG, "Teardown deferred: PAN worker did not park after %u ms",
                     ESP_BT_PAN_PRODUCER_DRAIN_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    /* New producers see NULL handles and drop silently; let the in-flight ones finish with the
     * old handles before the worker, queues, and RX storage are freed. On a drain timeout the
     * handles are restored instead, so a deinit retry tears the same runtime down. */
    if (wait_for_producers() != ESP_OK) {
        portENTER_CRITICAL(&s_context.lock);
        s_context.worker = worker;
        s_context.control_queue = control_queue;
        s_context.rx_queue = rx_queue;
        s_context.lifecycle_sem = lifecycle_sem;
        s_context.deinit_sem = deinit_sem;
        s_context.rx_storage = rx_storage;
        portEXIT_CRITICAL(&s_context.lock);
        return ESP_ERR_TIMEOUT;
    }
    if (worker != NULL) {
        vTaskDelete(worker);
    }
    if (control_queue != NULL) {
        vQueueDelete(control_queue);
    }
    if (rx_queue != NULL) {
        vQueueDelete(rx_queue);
    }
    if (lifecycle_sem != NULL) {
        vSemaphoreDelete(lifecycle_sem);
    }
    if (deinit_sem != NULL) {
        vSemaphoreDelete(deinit_sem);
    }
    free(rx_storage);
    memset(s_context.rx_slots, 0, sizeof(s_context.rx_slots));
    return ESP_OK;
}

static void reset_context(void)
{
    /* Clear everything except the lock, which must stay the last member. */
    portENTER_CRITICAL(&s_context.lock);
    memset(&s_context, 0, offsetof(esp_bt_pan_context_t, lock));
    s_context.state = ESP_BT_PAN_STATE_UNINITIALIZED;
    portEXIT_CRITICAL(&s_context.lock);
}

/* destroy_runtime deferred the teardown: park the lifecycle in FAULT so a deinit retry can finish it. */
static void defer_teardown(esp_err_t result)
{
    set_state(ESP_BT_PAN_STATE_FAULT);
    portENTER_CRITICAL(&s_context.lock);
    s_context.lifecycle_result = result;
    portEXIT_CRITICAL(&s_context.lock);
}

static esp_err_t validate_config(const esp_bt_pan_config_t *config)
{
    const esp_pan_role_mask_t valid_roles = ESP_PAN_ROLE_PANU | ESP_PAN_ROLE_GN | ESP_PAN_ROLE_NAP;
    if (config == NULL || config->pan_cfg.role == 0 || (config->pan_cfg.role & ~valid_roles) != 0 ||
        config->init_timeout_ms == 0 || config->deinit_timeout_ms == 0) {
        ESP_LOGE(TAG, "Initialize failed: config, role, or timeout is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    if (!netif_matches_role(config->netif.mode, config->pan_cfg.role)) {
        ESP_LOGE(TAG, "Initialize failed: network mode does not match an enabled PAN role");
        return ESP_ERR_INVALID_ARG;
    }
    esp_bt_pan_netif_mode_t mode = config->netif.mode;
    if (mode == ESP_BT_PAN_NETIF_AUTO && role_is_single(config->pan_cfg.role)) {
        mode = mode_from_role(config->pan_cfg.role);
    }
    if ((mode == ESP_BT_PAN_NETIF_GN || mode == ESP_BT_PAN_NETIF_NAP) && config->netif.ip_info.ip.addr != 0 &&
        config->netif.ip_info.netmask.addr == 0) {
        ESP_LOGE(TAG, "Initialize failed: GN or NAP custom IP requires a non-zero netmask");
        return ESP_ERR_INVALID_ARG;
    }
    if (mode == ESP_BT_PAN_NETIF_NAP && config->netif.uplink_netif == NULL &&
        config->netif.fallback_dns.addr == 0) {
        ESP_LOGW(TAG, "Initialize: NAP has no uplink and no fallback DNS, so NAPT stays off");
    }
    return ESP_OK;
}

esp_err_t esp_bt_pan_init(const esp_bt_pan_config_t *config)
{
    esp_err_t ret = validate_config(config);
    if (ret != ESP_OK) {
        /* helper already logged */
        return ret;
    }
    if (lifecycle_context_is_forbidden()) {
        ESP_LOGE(TAG, "Initialize failed: lifecycle call from PAN worker or BTC callback");
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_context.lock);
    if (s_context.state != ESP_BT_PAN_STATE_UNINITIALIZED) {
        portEXIT_CRITICAL(&s_context.lock);
        ESP_LOGE(TAG, "Initialize failed: lifecycle state is not UNINITIALIZED");
        return ESP_ERR_INVALID_STATE;
    }
    s_context.state = ESP_BT_PAN_STATE_INIT_SUBMITTED;
    s_context.generation = ++s_generation_counter;
    if (s_context.generation == 0) {
        s_context.generation = ++s_generation_counter;
    }
    portEXIT_CRITICAL(&s_context.lock);
    esp_bt_hub_state_t hub_state = ESP_BT_HUB_STATE_STOPPED;
    esp_bt_hub_state_get(&hub_state);
    if (hub_state != ESP_BT_HUB_STATE_RUNNING) {
        ESP_LOGE(TAG, "Initialize failed: Bluetooth hub is not running");
        set_state(ESP_BT_PAN_STATE_UNINITIALIZED);
        return ESP_ERR_INVALID_STATE;
    }

    s_context.event_cb = config->event_cb;
    s_context.event_user_ctx = config->event_user_ctx;
    s_context.local_roles = config->pan_cfg.role;
    s_context.deinit_timeout_ms = config->deinit_timeout_ms;
    ret = create_runtime();
    if (ret != ESP_OK) {
        esp_err_t destroy_result = destroy_runtime();
        if (destroy_result != ESP_OK) {
            defer_teardown(destroy_result);
            return ret;
        }
        reset_context();
        /* helper already logged */
        return ret;
    }
    ret = esp_bt_hub_client_open(PAN_HUB_CLIENT_NAME, &s_context.client);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Initialize failed: open client returned %s", esp_err_to_name(ret));
        goto error;
    }
    ret = esp_pan_register_callback(pan_callback);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Initialize failed: register PAN callback returned %s", esp_err_to_name(ret));
        goto error;
    }
    esp_bt_pan_netif_config_t netif_config = config->netif;
    if (netif_config.mode == ESP_BT_PAN_NETIF_AUTO) {
        netif_config.mode =
            role_is_single(config->pan_cfg.role) ? mode_from_role(config->pan_cfg.role) : ESP_BT_PAN_NETIF_NONE;
    }
    if (netif_config.mode != ESP_BT_PAN_NETIF_NONE) {
        uint8_t bda[ESP_BD_ADDR_LEN] = {0};
        ret = esp_bt_hub_local_address_get(bda);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Initialize failed: local Bluetooth address returned %s", esp_err_to_name(ret));
            goto error;
        }
        ret = esp_bt_pan_netif_init(&netif_config, bda, rx_slot_release, NULL, uplink_event_callback, NULL);
        if (ret != ESP_OK) {
            /* helper already logged */
            goto error;
        }
    }
    portENTER_CRITICAL(&s_context.lock);
    s_context.init_request_submitted = true;
    s_context.profile_release_required = true;
    portEXIT_CRITICAL(&s_context.lock);
    ret = esp_pan_init(&config->pan_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Initialize failed: PAN init returned %s", esp_err_to_name(ret));
        portENTER_CRITICAL(&s_context.lock);
        s_context.init_request_submitted = false;
        s_context.profile_release_required = false;
        portEXIT_CRITICAL(&s_context.lock);
        goto error;
    }
    if (xSemaphoreTake(s_context.lifecycle_sem, pdMS_TO_TICKS(config->init_timeout_ms)) != pdTRUE) {
        esp_err_t result = ESP_ERR_TIMEOUT;
        bool timed_out = false;
        portENTER_CRITICAL(&s_context.lock);
        if (s_context.state == ESP_BT_PAN_STATE_INIT_SUBMITTED ||
            s_context.state == ESP_BT_PAN_STATE_PROFILE_READY) {
            s_context.state = ESP_BT_PAN_STATE_FAULT;
            s_context.lifecycle_result = ESP_ERR_TIMEOUT;
            timed_out = true;
        } else {
            result = s_context.lifecycle_result;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (timed_out) {
            ESP_LOGE(TAG, "Initialize failed: profile readiness timed out after %" PRIu32 " ms", config->init_timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        return result;
    }
    return s_context.lifecycle_result;

error: {
    TaskHandle_t worker;
    portENTER_CRITICAL(&s_context.lock);
    worker = s_context.worker;
    if (worker != NULL) {
        /* The worker drains pending events first and then releases the resources itself. */
        s_context.worker_cleanup_pending = true;
        s_context.deinit_finished = false;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (worker == NULL) {
        esp_err_t cleanup_result = cleanup_owned_resources();
        if (cleanup_result == ESP_OK) {
            cleanup_result = destroy_runtime();
        }
        if (cleanup_result == ESP_OK) {
            reset_context();
        } else {
            defer_teardown(cleanup_result);
        }
        return ret;
    }
    xTaskNotifyGive(worker);
    if (wait_deinit_finished(s_context.deinit_timeout_ms) != ESP_OK) {
        ESP_LOGE(TAG, "Initialize failed: resource cleanup timed out after %" PRIu32 " ms", s_context.deinit_timeout_ms);
        set_state(ESP_BT_PAN_STATE_FAULT);
        return ret;
    }
    portENTER_CRITICAL(&s_context.lock);
    esp_err_t cleanup_result = s_context.lifecycle_result;
    portEXIT_CRITICAL(&s_context.lock);
    if (cleanup_result != ESP_OK) {
        set_state(ESP_BT_PAN_STATE_FAULT);
        return ret;
    }
    esp_err_t destroy_result = destroy_runtime();
    if (destroy_result != ESP_OK) {
        defer_teardown(destroy_result);
        return ret;
    }
    reset_context();
    return ret;
}
}

esp_err_t esp_bt_pan_deinit(void)
{
    if (lifecycle_context_is_forbidden()) {
        ESP_LOGE(TAG, "Deinitialize failed: lifecycle call from PAN worker or BTC callback");
        return ESP_ERR_INVALID_STATE;
    }
    bool submit_deinit = false;
    bool local_cleanup = false;
    portENTER_CRITICAL(&s_context.lock);
    esp_bt_pan_state_t state = s_context.state;
    bool operation_active = s_context.active_operations != 0;
    bool lease_active = s_context.active_leases != 0;
    bool release_required = s_context.profile_release_required;
    bool deinit_requested = s_context.deinit_requested;
    bool accept = (state == ESP_BT_PAN_STATE_ROLE_READY || state == ESP_BT_PAN_STATE_FAULT) && !operation_active && !lease_active;
    if (accept) {
        s_context.state = ESP_BT_PAN_STATE_DEINIT_SUBMITTED;
        if (release_required && !deinit_requested) {
            s_context.deinit_requested = true;
            s_context.deinit_finished = false;
            submit_deinit = true;
        } else if (!release_required && !deinit_requested) {
            local_cleanup = true;
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (!accept) {
        if (state != ESP_BT_PAN_STATE_ROLE_READY && state != ESP_BT_PAN_STATE_FAULT) {
            ESP_LOGE(TAG, "Deinitialize failed: lifecycle state %d is invalid", state);
        } else if (lease_active) {
            ESP_LOGE(TAG, "Deinitialize failed: a netif lease is still held");
        } else {
            ESP_LOGE(TAG, "Deinitialize failed: an operation is still active");
        }
        return ESP_ERR_INVALID_STATE;
    }
    if (local_cleanup) {
        esp_err_t result = ESP_OK;
        uint32_t timeout_ms = s_context.deinit_timeout_ms;
        portENTER_CRITICAL(&s_context.lock);
        TaskHandle_t worker = s_context.worker;
        if (worker != NULL) {
            /* The worker owns the cleanup pass so a straggler event can never interleave with it. */
            s_context.worker_cleanup_pending = true;
            s_context.deinit_finished = false;
        }
        portEXIT_CRITICAL(&s_context.lock);
        if (worker == NULL) {
            esp_err_t cleanup_result = cleanup_owned_resources();
            if (cleanup_result != ESP_OK) {
                /* helper already logged */
                set_state(ESP_BT_PAN_STATE_FAULT);
                return cleanup_result;
            }
            cleanup_result = destroy_runtime();
            if (cleanup_result != ESP_OK) {
                defer_teardown(cleanup_result);
                return cleanup_result;
            }
            reset_context();
            return ESP_OK;
        }
        xTaskNotifyGive(worker);
        if (wait_deinit_finished(timeout_ms) != ESP_OK) {
            ESP_LOGE(TAG, "Deinitialize failed: local cleanup timed out after %" PRIu32 " ms", timeout_ms);
            set_state(ESP_BT_PAN_STATE_FAULT);
            return ESP_ERR_TIMEOUT;
        }
        portENTER_CRITICAL(&s_context.lock);
        result = s_context.lifecycle_result;
        portEXIT_CRITICAL(&s_context.lock);
        if (result != ESP_OK) {
            set_state(ESP_BT_PAN_STATE_FAULT);
            return result;
        }
        result = destroy_runtime();
        if (result != ESP_OK) {
            defer_teardown(result);
            return result;
        }
        reset_context();
        return ESP_OK;
    }

    esp_err_t ret = ESP_OK;
    if (submit_deinit) {
        ret = profile_deinit();
        if (ret != ESP_OK) {
            portENTER_CRITICAL(&s_context.lock);
            s_context.deinit_requested = false;
            s_context.state = ESP_BT_PAN_STATE_FAULT;
            portEXIT_CRITICAL(&s_context.lock);
            ESP_LOGE(TAG, "Deinitialize failed: PAN deinit returned %s", esp_err_to_name(ret));
            return ret;
        }
    }
    uint32_t timeout_ms = s_context.deinit_timeout_ms;
    if (wait_deinit_finished(timeout_ms) != ESP_OK) {
        ESP_LOGE(TAG, "Deinitialize failed: completion timed out after %" PRIu32 " ms", timeout_ms);
        set_state(ESP_BT_PAN_STATE_FAULT);
        return ESP_ERR_TIMEOUT;
    }
    portENTER_CRITICAL(&s_context.lock);
    ret = s_context.lifecycle_result;
    portEXIT_CRITICAL(&s_context.lock);
    if (ret != ESP_OK) {
        set_state(ESP_BT_PAN_STATE_FAULT);
        return ret;
    }
    esp_err_t destroy_result = destroy_runtime();
    if (destroy_result != ESP_OK) {
        defer_teardown(destroy_result);
        return destroy_result;
    }
    reset_context();
    return ret;
}

esp_err_t esp_bt_pan_connect(const esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role)
{
    if (!operation_enter()) {
        ESP_LOGE(TAG, "Connect failed: lifecycle state is not ROLE_READY");
        return ESP_ERR_INVALID_STATE;
    }
    if (remote_bda == NULL || !role_is_valid(local_role) || !role_is_valid(peer_role) ||
        (s_context.local_roles & local_role) == 0 || !role_pair_is_supported(local_role, peer_role)) {
        operation_exit();
        ESP_LOGE(TAG, "Connect failed: address, role, or role pair is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_pan_connect((uint8_t *)remote_bda, local_role, peer_role);
    operation_exit();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Connect failed: PAN stack returned %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_bt_pan_disconnect(uint16_t handle)
{
    if (!operation_enter()) {
        ESP_LOGE(TAG, "Disconnect failed: lifecycle state is not ROLE_READY");
        return ESP_ERR_INVALID_STATE;
    }
    if (handle == ESP_PAN_INVALID_HANDLE) {
        operation_exit();
        ESP_LOGE(TAG, "Disconnect failed: handle is invalid");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = profile_disconnect(handle);
    operation_exit();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Disconnect failed: PAN stack returned %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_bt_pan_get_state(esp_bt_pan_state_t *out_state)
{
    if (out_state == NULL) {
        ESP_LOGE(TAG, "Get state failed: out_state is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_state = state_get();
    return ESP_OK;
}

esp_err_t esp_bt_pan_netif_lease_acquire(esp_bt_pan_netif_lease_t *lease)
{
    if (lease == NULL) {
        ESP_LOGE(TAG, "Acquire netif lease failed: lease is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_ERR_NO_MEM;
    portENTER_CRITICAL(&s_context.lock);
    if (s_context.state != ESP_BT_PAN_STATE_ROLE_READY || esp_bt_pan_netif_get() == NULL) {
        result = ESP_ERR_INVALID_STATE;
    } else {
        for (size_t i = 0; i < ESP_BT_PAN_MAX_NETIF_LEASES; i++) {
            if (!s_context.lease_slots[i].in_use) {
                uint32_t token = ++s_lease_token_counter;
                if (token == 0) {
                    token = ++s_lease_token_counter;
                }
                s_context.lease_slots[i] = (pan_netif_lease_slot_t) {
                    .token = token,
                    .generation = s_context.generation,
                    .in_use = true,
                };
                s_context.active_leases++;
                *lease = (esp_bt_pan_netif_lease_t) {
                    .generation = s_context.generation,
                    .token = token,
                };
                result = ESP_OK;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (result == ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Acquire netif lease failed: PAN is not ready or no netif exists");
    } else if (result == ESP_ERR_NO_MEM) {
        ESP_LOGE(TAG, "Acquire netif lease failed: all lease slots are in use");
    }
    return result;
}

static pan_netif_lease_slot_t *find_lease_slot(const esp_bt_pan_netif_lease_t *lease)
{
    for (size_t i = 0; i < ESP_BT_PAN_MAX_NETIF_LEASES; i++) {
        pan_netif_lease_slot_t *slot = &s_context.lease_slots[i];
        if (slot->in_use && slot->generation == lease->generation && slot->token == lease->token) {
            return slot;
        }
    }
    return NULL;
}

esp_err_t esp_bt_pan_netif_lease_get(const esp_bt_pan_netif_lease_t *lease, esp_netif_t **out_netif)
{
    if (lease == NULL || out_netif == NULL) {
        ESP_LOGE(TAG, "Get netif lease failed: lease or output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_ERR_INVALID_STATE;
    *out_netif = NULL;
    portENTER_CRITICAL(&s_context.lock);
    if (lease->generation == s_context.generation && find_lease_slot(lease) != NULL) {
        *out_netif = esp_bt_pan_netif_get();
        if (*out_netif != NULL) {
            result = ESP_OK;
        }
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Get netif lease failed: lease is stale or no longer held");
    }
    return result;
}

esp_err_t esp_bt_pan_netif_lease_release(esp_bt_pan_netif_lease_t *lease)
{
    if (lease == NULL) {
        ESP_LOGE(TAG, "Release netif lease failed: lease is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_ERR_INVALID_STATE;
    portENTER_CRITICAL(&s_context.lock);
    pan_netif_lease_slot_t *slot = find_lease_slot(lease);
    if (slot != NULL && lease->generation == s_context.generation) {
        memset(slot, 0, sizeof(*slot));
        s_context.active_leases--;
        memset(lease, 0, sizeof(*lease));
        result = ESP_OK;
    }
    portEXIT_CRITICAL(&s_context.lock);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Release netif lease failed: lease is stale or no longer held");
    }
    return result;
}

esp_err_t esp_bt_pan_get_stats(esp_bt_pan_stats_t *stats)
{
    if (stats == NULL) {
        ESP_LOGE(TAG, "Get statistics failed: output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_context.lock);
    *stats = s_context.stats;
    portEXIT_CRITICAL(&s_context.lock);
    return ESP_OK;
}
