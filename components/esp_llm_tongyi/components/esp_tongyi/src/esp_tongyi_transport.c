/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include "esp_tongyi_internal.h"

static const char *TAG = "TONGYI_TX";

void esp_tongyi_rx_reset(esp_tongyi_rx_assembler_t *rx)
{
    if (rx == NULL) {
        return;
    }
    rx->received = 0;
    rx->frame_expected = 0;
    rx->frame_received = 0;
    rx->opcode = 0;
    rx->frame_opcode = 0;
    rx->frame_fin = false;
    rx->frame_in_progress = false;
    rx->in_progress = false;
}

void esp_tongyi_rx_deinit(esp_tongyi_rx_assembler_t *rx)
{
    if (rx == NULL) {
        return;
    }
    free(rx->buf);
    rx->buf = NULL;
    rx->cap = 0;
    esp_tongyi_rx_reset(rx);
}

void esp_tongyi_rx_shrink(esp_tongyi_rx_assembler_t *rx)
{
    if (rx == NULL || rx->in_progress) {
        return;
    }
    if (rx->buf != NULL && rx->cap > ESP_TONGYI_RX_SHRINK_THRESHOLD) {
        free(rx->buf);
        rx->buf = NULL;
        rx->cap = 0;
    }
}

static esp_err_t rx_grow(esp_tongyi_rx_assembler_t *rx, size_t need)
{
    if (rx->cap >= need) {
        return ESP_OK;
    }
    uint8_t *ptr = (uint8_t *)realloc(rx->buf, need);
    if (ptr == NULL) {
        ESP_LOGE(TAG, "Grow buffer failed: allocation failed, size=%zu", need);
        esp_tongyi_rx_deinit(rx);
        return ESP_ERR_NO_MEM;
    }
    rx->buf = ptr;
    rx->cap = need;
    return ESP_OK;
}

esp_err_t esp_tongyi_rx_feed(esp_tongyi_rx_assembler_t *rx,
                             uint8_t opcode,
                             bool fin,
                             int payload_len,
                             int payload_offset,
                             const char *data_ptr,
                             int data_len,
                             bool *complete)
{
    if (complete != NULL) {
        *complete = false;
    }
    if (rx == NULL || complete == NULL) {
        ESP_LOGE(TAG, "RX feed failed: assembler or complete flag is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    /* RFC 6455 section 5.4: control frames may interleave without disturbing fragmented messages */
    if (opcode >= ESP_TONGYI_WS_OPCODE_CONTROL_MIN) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (payload_len < 0 || payload_offset < 0 || data_len < 0) {
        ESP_LOGE(TAG, "RX feed failed: negative fragment field");
        ret = ESP_ERR_INVALID_SIZE;
        goto fail;
    }
    if (data_len > 0 && data_ptr == NULL) {
        ESP_LOGE(TAG, "RX feed failed: data pointer is NULL");
        ret = ESP_ERR_INVALID_ARG;
        goto fail;
    }

    size_t total = (size_t)payload_len;
    size_t offset = (size_t)payload_offset;
    size_t chunk = (size_t)data_len;

    if (offset == 0) {
        uint8_t msg_opcode = rx->opcode;
        size_t base_received = rx->received;
        if (opcode == ESP_TONGYI_WS_OPCODE_CONT) {
            if (!rx->in_progress || rx->frame_in_progress) {
                ESP_LOGE(TAG, "RX feed failed: unexpected continuation frame");
                goto fail;
            }
        } else if (opcode == ESP_TONGYI_WS_OPCODE_TEXT || opcode == ESP_TONGYI_WS_OPCODE_BIN) {
            if (rx->in_progress) {
                ESP_LOGE(TAG, "RX feed failed: new data frame while fragmented message is open");
                goto fail;
            }
            msg_opcode = opcode;
            base_received = 0;
        } else {
            ret = ESP_ERR_NOT_SUPPORTED;
            goto fail;
        }

        size_t max_allowed = (msg_opcode == ESP_TONGYI_WS_OPCODE_TEXT) ? rx->max_json_bytes : rx->max_binary_bytes;
        if (total > max_allowed || base_received > max_allowed - total ||
            base_received + total > SIZE_MAX - 1U) {
            ESP_LOGE(TAG, "RX feed failed: payload exceeds limit %zu", max_allowed);
            ret = ESP_ERR_INVALID_SIZE;
            goto fail;
        }
        ret = rx_grow(rx, base_received + total + 1U);
        if (ret != ESP_OK) {
            return ret;
        }
        rx->opcode = msg_opcode;
        rx->received = base_received;
        rx->in_progress = true;
        rx->frame_opcode = opcode;
        rx->frame_expected = total;
        rx->frame_received = 0;
        rx->frame_fin = fin;
        rx->frame_in_progress = true;
    } else {
        if (!rx->in_progress || !rx->frame_in_progress ||
            rx->frame_opcode != opcode || rx->frame_fin != fin ||
            offset != rx->frame_received) {
            ESP_LOGE(TAG, "RX feed failed: inconsistent continuation chunk");
            goto fail;
        }
        if (rx->frame_expected != total) {
            ESP_LOGE(TAG, "RX feed failed: total length changed (%zu -> %zu)", rx->frame_expected, total);
            ret = ESP_ERR_INVALID_SIZE;
            goto fail;
        }
    }

    if (chunk > rx->frame_expected - offset) {
        ESP_LOGE(TAG, "RX feed failed: fragment overruns payload");
        ret = ESP_ERR_INVALID_SIZE;
        goto fail;
    }
    if (chunk > 0) {
        memcpy(rx->buf + rx->received, data_ptr, chunk);
    }
    rx->frame_received = offset + chunk;
    rx->received += chunk;
    if (rx->frame_received == rx->frame_expected) {
        rx->frame_in_progress = false;
        if (rx->frame_fin) {
            rx->buf[rx->received] = '\0';
            rx->in_progress = false;
            *complete = true;
        }
    }
    return ESP_OK;

fail:
    esp_tongyi_rx_reset(rx);
    return ret;
}

bool esp_tongyi_transport_len_ok(size_t len)
{
    return len > 0 && len <= (size_t)INT_MAX;
}

esp_err_t esp_tongyi_transport_check_sent(size_t requested, int sent)
{
    if (!esp_tongyi_transport_len_ok(requested)) {
        ESP_LOGE(TAG, "Send failed: payload length %zu is invalid", requested);
        return ESP_ERR_INVALID_SIZE;
    }
    if (sent < 0 || (size_t)sent != requested) {
        ESP_LOGE(TAG, "Send failed: sent %d / %zu", sent, requested);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t transport_send(esp_tongyi_transport_t *t, const void *data, size_t len, bool is_bin)
{
    if (t == NULL || t->client == NULL || data == NULL) {
        ESP_LOGE(TAG, "Send failed: transport, client, or data is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_tongyi_transport_len_ok(len)) {
        ESP_LOGE(TAG, "Send failed: payload length %zu is invalid", len);
        return ESP_ERR_INVALID_SIZE;
    }
    if (t->send_lock == NULL) {
        ESP_LOGE(TAG, "Send failed: transport is not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(t->send_lock, portMAX_DELAY);
    if (t->client == NULL || !esp_websocket_client_is_connected(t->client)) {
        xSemaphoreGive(t->send_lock);
        ESP_LOGE(TAG, "Send failed: websocket is disconnected");
        return ESP_ERR_INVALID_STATE;
    }
    int ms = t->send_timeout_ms > 0 ? t->send_timeout_ms : CONFIG_ESP_TONGYI_WS_SEND_TIMEOUT_MS;
    TickType_t ticks = pdMS_TO_TICKS(ms);
    int sent = is_bin ?
               esp_websocket_client_send_bin(t->client, (const char *)data, (int)len, ticks) :
               esp_websocket_client_send_text(t->client, (const char *)data, (int)len, ticks);
    xSemaphoreGive(t->send_lock);
    return esp_tongyi_transport_check_sent(len, sent);
}

esp_err_t esp_tongyi_transport_send_text(esp_tongyi_transport_t *t, const char *data, size_t len)
{
    return transport_send(t, data, len, false);
}

esp_err_t esp_tongyi_transport_send_bin(esp_tongyi_transport_t *t, const uint8_t *data, size_t len)
{
    return transport_send(t, data, len, true);
}

esp_err_t esp_tongyi_transport_is_connected(const esp_tongyi_transport_t *t, bool *out_connected)
{
    if (t == NULL || out_connected == NULL) {
        ESP_LOGE(TAG, "Get connected failed: transport or output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *out_connected = (t->client != NULL && esp_websocket_client_is_connected(t->client));
    return ESP_OK;
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    esp_tongyi_t *inst = (esp_tongyi_t *)handler_args;
    if (inst == NULL || atomic_load(&inst->closing)) {
        return;
    }

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Connect 'websocket': connected");
            atomic_store(&inst->transport.disconnect_reported, false);
            esp_tongyi_session_on_connected(inst);
            break;

        case WEBSOCKET_EVENT_DATA: {
            esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
            if (data == NULL) {
                break;
            }
            bool complete = false;
            esp_err_t ret = esp_tongyi_rx_feed(&inst->transport.rx,
                                               (uint8_t)data->op_code,
                                               data->fin,
                                               data->payload_len,
                                               data->payload_offset,
                                               data->data_ptr,
                                               data->data_len,
                                               &complete);
            if (ret == ESP_ERR_NOT_SUPPORTED) {
                break;
            }
            if (ret != ESP_OK) {
                esp_tongyi_session_on_assembler_error(inst, ret);
                break;
            }
            if (complete) {
                if (inst->transport.rx.opcode == ESP_TONGYI_WS_OPCODE_TEXT) {
                    esp_tongyi_session_on_text(inst, (const char *)inst->transport.rx.buf);
                } else if (inst->transport.rx.opcode == ESP_TONGYI_WS_OPCODE_BIN &&
                           inst->transport.rx.received > 0) {
                    esp_tongyi_session_on_binary(inst, inst->transport.rx.buf, inst->transport.rx.received);
                }
                esp_tongyi_rx_shrink(&inst->transport.rx);
            }
            break;
        }

        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED: {
            bool expected = false;
            if (!atomic_compare_exchange_strong(&inst->transport.disconnect_reported, &expected, true)) {
                break;
            }
            ESP_LOGW(TAG, "Disconnect 'websocket': %s",
                     event_id == WEBSOCKET_EVENT_CLOSED ? "closed" : "disconnected");
            esp_tongyi_rx_reset(&inst->transport.rx);
            esp_tongyi_rx_shrink(&inst->transport.rx);
            esp_tongyi_session_on_disconnected(inst);
            break;
        }

        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGE(TAG, "WebSocket event failed: error reported");
            esp_tongyi_rx_reset(&inst->transport.rx);
            esp_tongyi_session_on_error(inst);
            break;

        default:
            break;
    }
}

esp_err_t esp_tongyi_transport_open(esp_tongyi_t *inst)
{
    if (inst == NULL) {
        ESP_LOGE(TAG, "Init failed: handle is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (inst->transport.client != NULL) {
        return ESP_OK;
    }

    inst->transport.send_lock = xSemaphoreCreateMutex();
    if (inst->transport.send_lock == NULL) {
        ESP_LOGE(TAG, "Init failed: send lock allocation failed");
        return ESP_ERR_NO_MEM;
    }

    inst->transport.send_timeout_ms = inst->cfg.send_timeout_ms;
    inst->transport.rx.max_json_bytes = inst->cfg.limits.max_json_bytes;
    inst->transport.rx.max_binary_bytes = inst->cfg.limits.max_binary_bytes;
    atomic_init(&inst->transport.disconnect_reported, false);

    size_t auth_len = sizeof("Bearer ") + strlen(inst->cfg.api_key);
    char *authorization = (char *)malloc(auth_len);
    esp_err_t ret = ESP_ERR_NO_MEM;
    if (authorization == NULL) {
        ESP_LOGE(TAG, "Init failed: Authorization buffer allocation failed");
        goto fail;
    }
    snprintf(authorization, auth_len, "Bearer %s", inst->cfg.api_key);

    esp_websocket_client_config_t ws_config = {
        .uri = inst->cfg.uri,
        .disable_auto_reconnect = true,
        .task_core_id_set = inst->cfg.task.core_id >= 0,
        .task_core_id = inst->cfg.task.core_id >= 0 ? inst->cfg.task.core_id : 0,
        .buffer_size = inst->cfg.buffer_size,
        .reconnect_timeout_ms = inst->cfg.reconnect_timeout_ms,
        .network_timeout_ms = inst->cfg.network_timeout_ms,
        .task_prio = inst->cfg.task.priority,
        .task_stack = inst->cfg.task.stack_size,
    };
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    ws_config.crt_bundle_attach = esp_crt_bundle_attach;
#endif

    inst->transport.client = esp_websocket_client_init(&ws_config);
    if (inst->transport.client == NULL) {
        ESP_LOGE(TAG, "Init failed: WebSocket client initialization failed");
        ret = ESP_FAIL;
        goto fail;
    }

    ret = esp_websocket_register_events(inst->transport.client, WEBSOCKET_EVENT_ANY,
                                        ws_event_handler, inst);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init failed: register events failed, err=%s", esp_err_to_name(ret));
        goto fail;
    }

    ret = esp_websocket_client_append_header(inst->transport.client, "Authorization", authorization);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init failed: append Authorization failed, err=%s", esp_err_to_name(ret));
        goto fail;
    }

    esp_tongyi_secure_zero(authorization, auth_len);
    free(authorization);
    return ESP_OK;

fail:
    if (authorization != NULL) {
        esp_tongyi_secure_zero(authorization, auth_len);
        free(authorization);
    }
    if (inst->transport.client != NULL) {
        esp_websocket_client_destroy(inst->transport.client);
        inst->transport.client = NULL;
    }
    vSemaphoreDelete(inst->transport.send_lock);
    inst->transport.send_lock = NULL;
    return ret;
}

void esp_tongyi_transport_abort_ws(esp_tongyi_t *inst)
{
    if (inst == NULL || inst->transport.client == NULL) {
        return;
    }
    if (inst->transport.send_lock != NULL) {
        xSemaphoreTake(inst->transport.send_lock, portMAX_DELAY);
    }
    (void)esp_websocket_client_stop(inst->transport.client);
    if (inst->transport.send_lock != NULL) {
        xSemaphoreGive(inst->transport.send_lock);
    }
}

void esp_tongyi_transport_destroy(esp_tongyi_t *inst)
{
    if (inst == NULL) {
        return;
    }
    if (inst->transport.client != NULL) {
        if (inst->transport.send_lock != NULL) {
            xSemaphoreTake(inst->transport.send_lock, portMAX_DELAY);
        }
        (void)esp_websocket_client_stop(inst->transport.client);
        esp_websocket_client_destroy(inst->transport.client);
        inst->transport.client = NULL;
        if (inst->transport.send_lock != NULL) {
            xSemaphoreGive(inst->transport.send_lock);
        }
    }
    if (inst->transport.send_lock != NULL) {
        vSemaphoreDelete(inst->transport.send_lock);
        inst->transport.send_lock = NULL;
    }
    esp_tongyi_rx_deinit(&inst->transport.rx);
}
