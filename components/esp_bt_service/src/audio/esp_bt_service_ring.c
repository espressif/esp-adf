/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"

#include "esp_bt_service_ring.h"

esp_err_t bt_service_ring_alloc(bt_service_ring_t *ring, size_t cap, uint32_t sample_bytes, uint32_t bytes_per_ms,
                                size_t drop_min)
{
    if (ring == NULL || sample_bytes == 0 || cap == 0 || (cap % sample_bytes) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    void *data = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (data == NULL) {
        data = malloc(cap);
    }
    if (data == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ring->data = data;
    ring->cap = cap;
    ring->len = 0;
    ring->pos = 0;
    ring->sample_bytes = sample_bytes;
    ring->bytes_per_ms = bytes_per_ms;
    ring->drop_min = drop_min;
    ring->overflows = 0;
    return ESP_OK;
}

void bt_service_ring_free(bt_service_ring_t *ring)
{
    free(ring->data);
    ring->data = NULL;
    ring->cap = 0;
    ring->len = 0;
    ring->pos = 0;
}

void bt_service_ring_drop(bt_service_ring_t *ring, size_t len)
{
    if (ring->cap == 0 || ring->sample_bytes == 0) {
        return;
    }
    if (len > ring->len) {
        len = ring->len;
    }
    len = (len / ring->sample_bytes) * ring->sample_bytes;
    ring->pos = (ring->pos + len) % ring->cap;
    ring->len -= len;
}

void bt_service_ring_reserve(bt_service_ring_t *ring, size_t len)
{
    if (ring->cap == 0) {
        return;
    }
    if (len > ring->cap) {
        len = ring->cap;
    }
    size_t over = (ring->len + len > ring->cap) ? ring->len + len - ring->cap : 0;
    if (over == 0) {
        return;
    }
    uint32_t sample_bytes = (ring->sample_bytes != 0) ? ring->sample_bytes : 1;
    if (over < ring->drop_min) {
        over = ring->drop_min;
    }
    over = ((over + sample_bytes - 1) / sample_bytes) * sample_bytes;
    if (over > ring->len) {
        over = ring->len;
    }
    ring->pos = (ring->pos + over) % ring->cap;
    ring->len -= over;
    ring->overflows += over;
}

void bt_service_ring_commit(bt_service_ring_t *ring, size_t len)
{
    ring->len += len;
}

esp_err_t bt_service_ring_write(bt_service_ring_t *ring, const uint8_t *data, size_t len)
{
    if (ring == NULL || ring->data == NULL || ring->cap == 0 || ring->sample_bytes == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len == 0) {
        return ESP_OK;
    }
    if (data == NULL || (len % ring->sample_bytes) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t usable = (ring->cap / ring->sample_bytes) * ring->sample_bytes;
    if (usable == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > usable) {
        size_t skip = len - usable;
        ring->overflows += skip;
        data += skip;
        len = usable;
    }
    bt_service_ring_reserve(ring, len);
    size_t end = (ring->pos + ring->len) % ring->cap;
    size_t first = ring->cap - end;
    if (first > len) {
        first = len;
    }
    memcpy(&ring->data[end], data, first);
    memcpy(ring->data, &data[first], len - first);
    ring->len += len;
    return ESP_OK;
}

size_t bt_service_ring_read(bt_service_ring_t *ring, uint8_t *out, size_t len)
{
    if (ring->cap == 0 || len > ring->len) {
        len = ring->len;
    }
    size_t first = ring->cap - ring->pos;
    if (first > len) {
        first = len;
    }
    memcpy(out, &ring->data[ring->pos], first);
    memcpy(&out[first], ring->data, len - first);
    ring->pos = (ring->pos + len) % ring->cap;
    ring->len -= len;
    return len;
}

uint32_t bt_service_ring_ms(const bt_service_ring_t *ring)
{
    return (ring->bytes_per_ms != 0) ? (uint32_t)(ring->len / ring->bytes_per_ms) : 0;
}
