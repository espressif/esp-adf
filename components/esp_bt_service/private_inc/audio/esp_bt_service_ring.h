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

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Byte ring that holds PCM of one format between two steps of an audio path
 *
 *         Not guarded by a lock: the task that owns it is its only user.
 */
typedef struct {
    uint8_t  *data;          /*!< Storage */
    size_t    cap;           /*!< Bytes of storage */
    size_t    len;           /*!< Bytes stored */
    size_t    pos;           /*!< Offset of the oldest byte into data */
    uint32_t  sample_bytes;  /*!< Bytes of one sample of every channel */
    uint32_t  bytes_per_ms;  /*!< Bytes of one millisecond */
    size_t    drop_min;      /*!< Oldest audio dropped at once when the ring is full */
    uint32_t  overflows;     /*!< Bytes dropped so far */
} bt_service_ring_t;

/**
 * @brief  Allocate the storage of a ring, preferably in PSRAM
 *
 * @param[out]  ring          Ring to fill; its counters start at zero
 * @param[in]   cap           Bytes of storage; must be nonzero and a multiple of `sample_bytes`
 * @param[in]   sample_bytes  Bytes of one sample of every channel; must be nonzero; audio is dropped in whole samples
 * @param[in]   bytes_per_ms  Bytes of one millisecond of the format
 * @param[in]   drop_min      Oldest audio dropped at once when the ring is full; a jump in the waveform
 *                            is heard as one click
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  `ring == NULL`, `sample_bytes == 0`, `cap == 0`, or `cap % sample_bytes != 0`
 *       - ESP_ERR_NO_MEM       Storage could not be allocated
 */
esp_err_t bt_service_ring_alloc(bt_service_ring_t *ring, size_t cap, uint32_t sample_bytes, uint32_t bytes_per_ms,
                                size_t drop_min);

/**
 * @brief  Release the storage of a ring
 *
 * @param[in]  ring  Ring allocated with bt_service_ring_alloc(); a ring without storage is fine
 */
void bt_service_ring_free(bt_service_ring_t *ring);

/**
 * @brief  Drop the oldest audio
 *
 * @param[in]  ring  Ring
 * @param[in]  len   Bytes to drop, rounded down to whole samples; less when the ring holds less
 */
void bt_service_ring_drop(bt_service_ring_t *ring, size_t len);

/**
 * @brief  Make room for `len` bytes by dropping the oldest audio
 *
 *         What does not fit even then is dropped by the caller or by
 *         bt_service_ring_write(). Follow with bt_service_ring_commit() once the
 *         bytes are in place.
 *
 * @param[in]  ring  Ring
 * @param[in]  len   Bytes that are about to be appended; at most the capacity
 */
void bt_service_ring_reserve(bt_service_ring_t *ring, size_t len);

/**
 * @brief  Account for `len` bytes appended after bt_service_ring_reserve()
 *
 * @param[in]  ring  Ring
 * @param[in]  len   Bytes appended, at most what was reserved
 */
void bt_service_ring_commit(bt_service_ring_t *ring, size_t len);

/**
 * @brief  Append audio, dropping the oldest audio when the ring is full
 *
 *         Audio that does not fit into an empty ring is dropped from its start.
 *
 * @param[in]  ring  Ring
 * @param[in]  data  PCM
 * @param[in]  len   Bytes to append
 *
 * @return
 *       - ESP_OK               Audio written (or `len == 0`)
 *       - ESP_ERR_INVALID_ARG  `ring` is NULL or uninitialized, `data` is NULL for nonzero `len`, or `len` is not a
 *                              multiple of `sample_bytes`
 */
esp_err_t bt_service_ring_write(bt_service_ring_t *ring, const uint8_t *data, size_t len);

/**
 * @brief  Copy the oldest audio out of the ring
 *
 * @param[in]   ring  Ring
 * @param[out]  out   Receives the audio
 * @param[in]   len   Bytes to copy; at most what the ring holds
 *
 * @return
 *       - Bytes  copied
 */
size_t bt_service_ring_read(bt_service_ring_t *ring, uint8_t *out, size_t len);

/**
 * @brief  How long the audio in the ring plays
 *
 * @param[in]  ring  Ring
 *
 * @return
 *       - Milliseconds  of audio stored
 */
uint32_t bt_service_ring_ms(const bt_service_ring_t *ring);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
