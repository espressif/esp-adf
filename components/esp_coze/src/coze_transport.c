/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_websocket_client.h"
#include "mbedtls/platform_util.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif  /* CONFIG_MBEDTLS_CERTIFICATE_BUNDLE */

#include "coze_transport.h"

static const char *TAG = "COZE_TRANSPORT";

#define MAX_AUTH_HEADER_LEN  (1024)
#define WS_CONNECTED_BIT     (1u << 0)

/** Upper bound for one reassembled text message (all fragments); larger messages are dropped. */
#define COZE_TRANSPORT_MAX_TEXT_MSG_LEN  (256 * 1024)

#define WS_OPCODE_CONT    (0x00)
#define WS_OPCODE_TEXT    (0x01)
#define WS_OPCODE_BINARY  (0x02)
#define WS_OPCODE_CLOSE   (0x08)

struct coze_transport {
    esp_websocket_client_handle_t  client;
    EventGroupHandle_t             event_group;
    coze_router_t                 *router;
    coze_transport_observer_cb_t   observer;
    void                          *observer_ctx;
    char                          *recv_buf;             /*!< Text message being reassembled */
    size_t                         recv_buf_len;         /*!< Bytes of completed frames in recv_buf */
    size_t                         recv_cap;             /*!< Allocated bytes in recv_buf, excluding the NUL slot */
    bool                           recv_active;          /*!< A text message is in progress (until FIN) */
    bool                           recv_drop;            /*!< Current message is discarded until FIN */
    atomic_bool                    link_connected;       /*!< True from CONNECTED (after session_seq++) until drop/finish */
    atomic_bool                    disconnect_eligible;  /*!< True from CONNECTED until DISCONNECTED/CLOSED emitted */
    atomic_uint_least32_t          session_seq;          /*!< Incremented on every CONNECTED (initial and auto-reconnect) */
    _Atomic(TaskHandle_t)          ws_task;              /*!< WebSocket client task of the current run (set on BEGIN) */
    char                          *cert_pem;             /*!< Owned copy of the optional CA certificate */
    atomic_bool                    started;
};

static void log_error_if_nonzero(const char *what, int code)
{
    if (code != 0) {
        ESP_LOGE(TAG, "Last error %s: 0x%x", what, (unsigned)code);
    }
}

static void emit(coze_transport_t *t, coze_transport_event_t evt, int32_t raw, void *data)
{
    if (t->observer) {
        t->observer(t->observer_ctx, evt, raw, data);
    }
}

static void recv_reset(coze_transport_t *t)
{
    free(t->recv_buf);
    t->recv_buf = NULL;
    t->recv_buf_len = 0;
    t->recv_cap = 0;
    t->recv_active = false;
    t->recv_drop = false;
}

/* Drop the connected flag and any partial text message once the link is gone. */
static void mark_link_down(coze_transport_t *t)
{
    recv_reset(t);
    xEventGroupClearBits(t->event_group, WS_CONNECTED_BIT);
}

/* Emit COZE_TRANSPORT_EVENT_DISCONNECTED at most once per CONNECTED transition
 * so CLOSED and DISCONNECTED for the same drop do not duplicate callbacks. */
static void emit_disconnected_once(coze_transport_t *t, int32_t event_id, void *data)
{
    if (atomic_exchange(&t->disconnect_eligible, false)) {
        emit(t, COZE_TRANSPORT_EVENT_DISCONNECTED, event_id, data);
    }
}

static void process_text_frame(coze_transport_t *t)
{
    if (t->recv_buf == NULL) {
        return;
    }
    if (t->router) {
        coze_router_dispatch_text(t->router, t->recv_buf);
    }
}

/**
 * Reassemble one text message. The client posts each frame as one or more DATA
 * events (payload_len/payload_offset are per frame, fin is the frame's FIN flag);
 * a fragmented message is a text frame followed by continuation frames.
 */
static void handle_text_data(coze_transport_t *t, const esp_websocket_event_data_t *data)
{
    bool is_start = (data->op_code == WS_OPCODE_TEXT);
    if (!is_start && !(data->op_code == WS_OPCODE_CONT && t->recv_active)) {
        return;  /* binary continuation or stray continuation frame */
    }
    if (data->payload_len < 0 || data->payload_offset < 0 || data->data_len < 0 ||
        data->payload_offset > data->payload_len - data->data_len ||
        (data->data_len > 0 && data->data_ptr == NULL)) {
        ESP_LOGE(TAG, "Malformed text frame chunk, message dropped");
        recv_reset(t);
        return;
    }
    if (data->payload_offset == 0) {
        if (is_start) {
            /* A new message replaces any unfinished one. */
            recv_reset(t);
            t->recv_active = true;
        }
        if (!t->recv_drop) {
            size_t need = t->recv_buf_len + (size_t)data->payload_len;
            char *grown = NULL;
            if (need > COZE_TRANSPORT_MAX_TEXT_MSG_LEN) {
                ESP_LOGE(TAG, "Text message exceeds %d bytes, dropped", COZE_TRANSPORT_MAX_TEXT_MSG_LEN);
            } else {
                grown = (char *)realloc(t->recv_buf, need + 1);
                if (grown == NULL) {
                    ESP_LOGE(TAG, "No memory for %u-byte text message, dropped", (unsigned)need);
                }
            }
            if (grown == NULL) {
                free(t->recv_buf);
                t->recv_buf = NULL;
                t->recv_buf_len = 0;
                t->recv_cap = 0;
                t->recv_drop = true;
            } else {
                t->recv_buf = grown;
                t->recv_cap = need;
            }
        }
    }
    bool frame_done = (data->payload_offset + data->data_len == data->payload_len);
    if (!t->recv_drop && t->recv_buf != NULL) {
        if (t->recv_buf_len + (size_t)data->payload_offset + (size_t)data->data_len > t->recv_cap) {
            ESP_LOGE(TAG, "Text frame chunk out of bounds, message dropped");
            recv_reset(t);
            return;
        }
        if (data->data_len > 0) {
            memcpy(t->recv_buf + t->recv_buf_len + data->payload_offset, data->data_ptr,
                   (size_t)data->data_len);
        }
        if (frame_done) {
            t->recv_buf_len += (size_t)data->payload_len;
        }
    }
    if (frame_done && data->fin) {
        if (!t->recv_drop && t->recv_buf != NULL) {
            t->recv_buf[t->recv_buf_len] = '\0';
            process_text_frame(t);
        }
        recv_reset(t);
    }
}

static void on_ws_event(void *handler_args, esp_event_base_t base,
                        int32_t event_id, void *event_data)
{
    (void)base;
    coze_transport_t *t = (coze_transport_t *)handler_args;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    if (t == NULL) {
        return;
    }

    if (event_id == WEBSOCKET_EVENT_BEGIN) {
        /* Record before any observer runs so callbacks are recognised as WS-task context. */
        atomic_store(&t->ws_task, xTaskGetCurrentTaskHandle());
        atomic_store(&t->link_connected, false);
        atomic_store(&t->disconnect_eligible, false);
    } else if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "WS connected");
        /* Advance session_seq before marking the link ready so senders cannot pass
         * coze_transport_is_connected() and transmit on a new session before chat.update. */
        atomic_fetch_add(&t->session_seq, 1U);
        atomic_store(&t->disconnect_eligible, true);
        atomic_store(&t->link_connected, true);
        xEventGroupSetBits(t->event_group, WS_CONNECTED_BIT);
    } else if (event_id == WEBSOCKET_EVENT_DISCONNECTED ||
               event_id == WEBSOCKET_EVENT_CLOSED ||
               event_id == WEBSOCKET_EVENT_FINISH) {
        /* Drop link_connected immediately before observers run so concurrent senders
         * stop using the closing generation right away. */
        atomic_store(&t->link_connected, false);
    }

    /* Relay connection-level events raw so chat-style observers can keep emitting
     * WS_EVENT. DATA (every received frame) is not relayed: the payload is consumed
     * by the router, and relaying it would cost an observer call (and an
     * application event) per audio frame. */
    if (event_id != WEBSOCKET_EVENT_DATA) {
        emit(t, COZE_TRANSPORT_EVENT_RAW_WS, event_id, data);
    }

    switch (event_id) {
        case WEBSOCKET_EVENT_BEGIN:
            ESP_LOGI(TAG, "WS begin");
            emit(t, COZE_TRANSPORT_EVENT_BEGIN, event_id, data);
            break;

        case WEBSOCKET_EVENT_CONNECTED:
            emit(t, COZE_TRANSPORT_EVENT_CONNECTED, event_id, data);
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "WS disconnected");
            if (data && data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                log_error_if_nonzero("esp-tls", data->error_handle.esp_tls_last_esp_err);
                log_error_if_nonzero("tls stack", data->error_handle.esp_tls_stack_err);
                log_error_if_nonzero("transport sock", data->error_handle.esp_transport_sock_errno);
            }
            mark_link_down(t);
            emit_disconnected_once(t, event_id, data);
            break;

        case WEBSOCKET_EVENT_CLOSED:
            /* Server-initiated close: notify disconnect (deduplicated against DISCONNECTED). */
            ESP_LOGI(TAG, "WS closed");
            mark_link_down(t);
            emit_disconnected_once(t, event_id, data);
            break;

        case WEBSOCKET_EVENT_DATA:
            if (data == NULL) {
                break;
            }
            ESP_LOGD(TAG, "WS data opcode=%d total=%d len=%d offset=%d",
                     data->op_code, data->payload_len, data->data_len, data->payload_offset);
            if (data->op_code == WS_OPCODE_BINARY) {
                ESP_LOG_BUFFER_HEXDUMP("ESP_COZE_BIN", data->data_ptr, data->data_len, ESP_LOG_DEBUG);
            } else if (data->op_code == WS_OPCODE_CLOSE && data->data_len == 2 && data->data_ptr) {
                unsigned code = ((unsigned)(unsigned char)data->data_ptr[0] << 8) |
                                (unsigned)(unsigned char)data->data_ptr[1];
                ESP_LOGD(TAG, "WS close code=%u", code);
            } else if (data->op_code == WS_OPCODE_TEXT || data->op_code == WS_OPCODE_CONT) {
                handle_text_data(t, data);
            }
            break;

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG, "WS error");
            if (data) {
                log_error_if_nonzero("HTTP status", data->error_handle.esp_ws_handshake_status_code);
                if (data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                    log_error_if_nonzero("esp-tls", data->error_handle.esp_tls_last_esp_err);
                    log_error_if_nonzero("tls stack", data->error_handle.esp_tls_stack_err);
                    log_error_if_nonzero("transport sock", data->error_handle.esp_transport_sock_errno);
                }
            }
            emit(t, COZE_TRANSPORT_EVENT_ERROR, event_id, data);
            break;

        case WEBSOCKET_EVENT_FINISH:
            ESP_LOGD(TAG, "WS finish");
            /* A normal client stop ends the task with FINISH only (no DISCONNECTED). */
            mark_link_down(t);
            atomic_store(&t->link_connected, false);
            emit(t, COZE_TRANSPORT_EVENT_FINISH, event_id, data);
            /* Clear after observer callbacks so coze_transport_in_ws_task() works during FINISH. */
            atomic_store(&t->started, false);
            atomic_store(&t->ws_task, NULL);
            break;

        default:
            break;
    }
}

static void free_secret(char *buf, size_t len)
{
    if (buf != NULL) {
        mbedtls_platform_zeroize(buf, len);
        free(buf);
    }
}

esp_err_t coze_transport_create(const coze_transport_cfg_t *cfg, coze_transport_t **out)
{
    ESP_RETURN_ON_FALSE(cfg != NULL && out != NULL && cfg->uri != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid args");

    esp_err_t ret = ESP_OK;
    char *auth = NULL;
    size_t auth_size = 0;
    coze_transport_t *t = (coze_transport_t *)calloc(1, sizeof(coze_transport_t));
    ESP_RETURN_ON_FALSE(t != NULL, ESP_ERR_NO_MEM, TAG, "no mem");

    t->event_group = xEventGroupCreate();
    ESP_GOTO_ON_FALSE(t->event_group != NULL, ESP_ERR_NO_MEM, fail, TAG, "no mem for event group");

    if (cfg->cert_pem != NULL && cfg->cert_pem[0] != '\0') {
        /* esp-tls keeps a pointer to the CA, so own a copy for the client's lifetime. */
        t->cert_pem = strdup(cfg->cert_pem);
        ESP_GOTO_ON_FALSE(t->cert_pem != NULL, ESP_ERR_NO_MEM, fail, TAG, "no mem for CA certificate");
    }

    if (cfg->bearer_token && cfg->bearer_token[0] != '\0') {
        auth_size = strlen("Bearer ") + strlen(cfg->bearer_token) + 1;
        ESP_GOTO_ON_FALSE(auth_size <= MAX_AUTH_HEADER_LEN, ESP_ERR_INVALID_SIZE, fail, TAG,
                          "Bearer token too long");
        auth = (char *)malloc(auth_size);
        ESP_GOTO_ON_FALSE(auth != NULL, ESP_ERR_NO_MEM, fail, TAG, "no mem for Authorization header");
        snprintf(auth, auth_size, "Bearer %s", cfg->bearer_token);
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri = cfg->uri,
        .enable_close_reconnect = true,
        .task_core_id_set = cfg->task_core_id_set,
        .task_core_id = cfg->task_core_id,
        .buffer_size = cfg->buffer_size,
        .reconnect_timeout_ms = cfg->reconnect_timeout_ms,
        .network_timeout_ms = cfg->network_timeout_ms,
        .task_prio = cfg->task_prio,
        .task_name = (cfg->task_name && cfg->task_name[0] != '\0') ? cfg->task_name : NULL,
        .task_stack = cfg->task_stack,
    };
    if (t->cert_pem != NULL) {
        /* An explicit CA replaces the bundle (esp-tls prefers the bundle when both are set). */
        ws_cfg.cert_pem = t->cert_pem;
    } else {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        if (cfg->use_crt_bundle) {
            ws_cfg.crt_bundle_attach = esp_crt_bundle_attach;
        }
#endif  /* CONFIG_MBEDTLS_CERTIFICATE_BUNDLE */
    }

    t->client = esp_websocket_client_init(&ws_cfg);
    ESP_GOTO_ON_FALSE(t->client != NULL, ESP_FAIL, fail, TAG, "esp_websocket_client_init failed");

    ESP_GOTO_ON_ERROR(esp_websocket_register_events(t->client, WEBSOCKET_EVENT_ANY, on_ws_event, (void *)t),
                      fail, TAG, "register WebSocket events failed");
    if (auth) {
        /* Without this header every connect fails with 401 and auto-reconnect loops forever. */
        ESP_GOTO_ON_ERROR(esp_websocket_client_append_header(t->client, "Authorization", auth),
                          fail, TAG, "append Authorization header failed");
        free_secret(auth, auth_size);
        auth = NULL;
    }

    *out = t;
    return ESP_OK;

fail:
    free_secret(auth, auth_size);
    if (t->client) {
        esp_websocket_client_destroy(t->client);
    }
    if (t->event_group) {
        vEventGroupDelete(t->event_group);
    }
    free(t->cert_pem);
    free(t);
    return ret;
}

void coze_transport_destroy(coze_transport_t *t)
{
    if (t == NULL) {
        return;
    }
    if (t->client) {
        if (atomic_load(&t->started)) {
            esp_websocket_client_stop(t->client);
            atomic_store(&t->started, false);
            atomic_store(&t->ws_task, NULL);
        }
        esp_websocket_client_destroy(t->client);
    }
    if (t->event_group) {
        vEventGroupDelete(t->event_group);
    }
    if (t->recv_buf) {
        free(t->recv_buf);
    }
    free(t->cert_pem);
    free(t);
}

void coze_transport_set_router(coze_transport_t *t, coze_router_t *r)
{
    if (t) {
        t->router = r;
    }
}

void coze_transport_set_observer(coze_transport_t *t,
                                 coze_transport_observer_cb_t cb,
                                 void *ctx)
{
    if (t == NULL) {
        return;
    }
    t->observer = cb;
    t->observer_ctx = ctx;
}

esp_err_t coze_transport_start(coze_transport_t *t)
{
    ESP_RETURN_ON_FALSE(t != NULL && t->client != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid handle");
    bool expected = false;
    if (!atomic_compare_exchange_strong(&t->started, &expected, true)) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Never let a previous session's CONNECTED state satisfy wait_connected. */
    xEventGroupClearBits(t->event_group, WS_CONNECTED_BIT);
    atomic_store(&t->ws_task, NULL);  /* Set again by WEBSOCKET_EVENT_BEGIN on the new task */
    atomic_store(&t->link_connected, false);
    esp_err_t err = esp_websocket_client_start(t->client);
    if (err != ESP_OK) {
        atomic_store(&t->started, false);
    }
    return err;
}

esp_err_t coze_transport_stop(coze_transport_t *t)
{
    if (t == NULL || t->client == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (coze_transport_in_ws_task(t)) {
        /* esp_websocket_client_stop() refuses this too; report it instead of
         * pretending the client stopped while its task keeps running. */
        ESP_LOGE(TAG, "Stop must not be called from a WebSocket event callback");
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_load(&t->started)) {
        esp_err_t err = esp_websocket_client_stop(t->client);
        if (err != ESP_OK) {
            /* Outside the WS task the only failure is "not running": the task
             * already exited on its own (for example after a server close). */
            ESP_LOGD(TAG, "esp_websocket_client_stop: %s (client already stopped)", esp_err_to_name(err));
        }
        atomic_store(&t->started, false);
        atomic_store(&t->ws_task, NULL);
    }
    xEventGroupClearBits(t->event_group, WS_CONNECTED_BIT);
    return ESP_OK;
}

esp_err_t coze_transport_wait_connected(coze_transport_t *t, int timeout_ms)
{
    ESP_RETURN_ON_FALSE(t != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid handle");
    EventBits_t bits = xEventGroupWaitBits(t->event_group,
                                           WS_CONNECTED_BIT,
                                           pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & WS_CONNECTED_BIT) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool coze_transport_is_connected(coze_transport_t *t)
{
    if (t == NULL || t->client == NULL) {
        return false;
    }
    return atomic_load(&t->link_connected) && esp_websocket_client_is_connected(t->client);
}

bool coze_transport_in_ws_task(coze_transport_t *t)
{
    if (t == NULL) {
        return false;
    }
    TaskHandle_t ws_task = atomic_load(&t->ws_task);
    return ws_task != NULL && ws_task == xTaskGetCurrentTaskHandle();
}

uint32_t coze_transport_get_session_seq(coze_transport_t *t)
{
    return t ? (uint32_t)atomic_load(&t->session_seq) : 0U;
}

esp_websocket_client_handle_t coze_transport_get_client(coze_transport_t *t)
{
    return t ? t->client : NULL;
}
