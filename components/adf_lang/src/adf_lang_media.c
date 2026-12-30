/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>

#include "esp_check.h"

#include "adf_event_hub_port.h"
#include "esp_media_service.h"
#if CONFIG_ADF_LANG_CAPTURE
#include "esp_capture_service_ops.h"
#endif  /* CONFIG_ADF_LANG_CAPTURE */
#include "esp_service.h"

#include "adf_lang_core.h"

#define ADF_LANG_MAX_LINKS  8

/** @brief  Native connection plus the language owners used for detach notifications. */
typedef struct {
    adf_lang_media_connection_t  link;  /*!< Provider endpoints */
    adf_lang_node_handle_t       src;   /*!< Source owner */
    adf_lang_node_handle_t       sink;  /*!< Destination owner */
} media_link_slot_t;

static const char *TAG = "ADF_LANG_LINK";

/* Writers run on the application thread. Never hold the table lock across a service call. */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static media_link_slot_t s_links[ADF_LANG_MAX_LINKS];

static media_link_slot_t *find_sink_locked(adf_lang_node_handle_t sink, uint16_t stream)
{
    for (size_t i = 0; i < ADF_LANG_MAX_LINKS; i++) {
        if (s_links[i].sink == sink && s_links[i].link.sink_stream == stream) {
            return &s_links[i];
        }
    }
    return NULL;
}

static void restore_source_after_unlink(adf_lang_node_handle_t src, uint16_t src_stream)
{
    if (src == NULL || src->closing || src->src != ADF_LANG_EVENT_SRC_CAPTURE ||
        src_stream >= sizeof(src->disabled_streams) * CHAR_BIT || (src->disabled_streams & (1U << src_stream)) != 0U ||
        adf_lang_media_is_src_linked(src, src_stream)) {
        return;
    }
#if CONFIG_ADF_LANG_CAPTURE
    esp_service_state_t st = ESP_SERVICE_STATE_UNINITIALIZED;
    if (esp_service_get_state(src->svc, &st) == ESP_OK &&
        (st == ESP_SERVICE_STATE_RUNNING || st == ESP_SERVICE_STATE_INITIALIZED)) {
        esp_err_t ret = esp_capture_service_enable_stream((esp_capture_service_t *)src->svc, src_stream, true);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Restore capture stream %u failed: %s", (unsigned)src_stream, esp_err_to_name(ret));
        }
    }
#endif  /* CONFIG_ADF_LANG_CAPTURE */
}

static esp_err_t detach(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink,
                        uint16_t sink_stream, bool provider_cleared)
{
    if (!sink) {
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&s_lock);
    media_link_slot_t *slot = find_sink_locked(sink, sink_stream);
    media_link_slot_t current = slot ? *slot : (media_link_slot_t) {0};
    pthread_mutex_unlock(&s_lock);
    if (!slot || (src && (current.src != src || current.link.source_stream != src_stream))) {
        return ESP_ERR_NOT_FOUND;
    }
    adf_lang_media_connection_t connection = current.link;
    if (!provider_cleared) {
        ESP_RETURN_ON_ERROR(adf_lang_media_disconnect(&connection), TAG, "Disconnect media streams");
    }
    pthread_mutex_lock(&s_lock);
    *slot = (media_link_slot_t) {0};
    pthread_mutex_unlock(&s_lock);
    restore_source_after_unlink(current.src, current.link.source_stream);
    if (sink->on_sink_detached) {
        sink->on_sink_detached(sink, sink_stream);
    }
    return ESP_OK;
}

esp_err_t adf_lang_media_connect(adf_lang_media_connection_t *link, esp_service_t *source, uint16_t source_stream,
                                 esp_service_t *sink, uint16_t sink_stream)
{
    ESP_RETURN_ON_FALSE(link && source && sink && source != sink, ESP_ERR_INVALID_ARG, TAG, "Invalid connection");
    ESP_RETURN_ON_FALSE(link->source == NULL, ESP_ERR_INVALID_STATE, TAG, "Connection already in use");
    ESP_RETURN_ON_ERROR(esp_media_service_link(source, source_stream, sink, sink_stream), TAG, "Connect provider");
    *link = (adf_lang_media_connection_t) {
        .source = source,
        .sink = sink,
        .source_stream = source_stream,
        .sink_stream = sink_stream,
    };
    return ESP_OK;
}

esp_err_t adf_lang_media_disconnect(adf_lang_media_connection_t *link)
{
    ESP_RETURN_ON_FALSE(link != NULL, ESP_ERR_INVALID_ARG, TAG, "Missing connection");
    if (link->source != NULL) {
        ESP_RETURN_ON_ERROR(esp_media_service_unlink(link->source, link->source_stream, link->sink, link->sink_stream),
                            TAG, "Disconnect provider");
        *link = (adf_lang_media_connection_t) {0};
    }
    return ESP_OK;
}

esp_err_t adf_lang_media_link(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink,
                              uint16_t sink_stream)
{
    ESP_RETURN_ON_FALSE(src && sink && !src->closing && !sink->closing && src != sink && src->svc && sink->svc,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid media endpoints");
    pthread_mutex_lock(&s_lock);
    bool busy = find_sink_locked(sink, sink_stream) != NULL;
    media_link_slot_t *slot = find_sink_locked(NULL, 0);
    pthread_mutex_unlock(&s_lock);
    ESP_RETURN_ON_FALSE(!busy, ESP_ERR_INVALID_STATE, TAG, "Sink already connected");
    ESP_RETURN_ON_FALSE(slot, ESP_ERR_NO_MEM, TAG, "Link table full");

    media_link_slot_t next = {.src = src, .sink = sink};
    ESP_RETURN_ON_ERROR(adf_lang_media_connect(&next.link, src->svc, src_stream, sink->svc, sink_stream),
                        TAG, "Link media streams");
    pthread_mutex_lock(&s_lock);
    *slot = next;
    pthread_mutex_unlock(&s_lock);
    return ESP_OK;
}

esp_err_t adf_lang_media_unlink(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink,
                                uint16_t sink_stream)
{
    ESP_RETURN_ON_FALSE(src && sink && src->svc && sink->svc, ESP_ERR_INVALID_ARG, TAG, "Invalid media endpoints");
    return detach(src, src_stream, sink, sink_stream, false);
}

bool adf_lang_media_is_sink_linked(adf_lang_node_handle_t sink, uint16_t sink_stream)
{
    pthread_mutex_lock(&s_lock);
    bool linked = sink && find_sink_locked(sink, sink_stream);
    pthread_mutex_unlock(&s_lock);
    return linked;
}

bool adf_lang_media_is_src_linked(adf_lang_node_handle_t src, uint16_t src_stream)
{
    bool linked = false;
    pthread_mutex_lock(&s_lock);
    for (size_t i = 0; src && i < ADF_LANG_MAX_LINKS; i++) {
        if (s_links[i].src == src && s_links[i].link.source_stream == src_stream) {
            linked = true;
            break;
        }
    }
    pthread_mutex_unlock(&s_lock);
    return linked;
}

esp_err_t adf_lang_media_finish_sink_detach(adf_lang_node_handle_t sink, uint16_t sink_stream)
{
    return detach(NULL, 0, sink, sink_stream, true);
}

esp_err_t adf_lang_media_unlink_sink(adf_lang_node_handle_t sink, uint16_t sink_stream)
{
    return detach(NULL, 0, sink, sink_stream, false);
}

esp_err_t adf_lang_media_unlink_node(adf_lang_node_handle_t node)
{
    ESP_RETURN_ON_FALSE(node, ESP_ERR_INVALID_ARG, TAG, "Missing media node");
    for (size_t i = 0; i < ADF_LANG_MAX_LINKS; i++) {
        pthread_mutex_lock(&s_lock);
        media_link_slot_t slot = s_links[i];
        pthread_mutex_unlock(&s_lock);
        if (slot.src == node || slot.sink == node) {
            ESP_RETURN_ON_ERROR(detach(slot.src, slot.link.source_stream, slot.sink, slot.link.sink_stream, false),
                                TAG, "Disconnect node");
        }
    }
    return ESP_OK;
}
