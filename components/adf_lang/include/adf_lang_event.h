/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Create the process-wide event queue
 *
 *         Every binding create call does this on demand, so scripts only need it
 *         when they want to post their own events before creating any binding.
 *
 * @note  Not ISR-safe. Queue depth is CONFIG_ADF_LANG_EVENT_QUEUE_LEN.
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_NO_MEM         Queue allocation failed
 *       - ESP_ERR_INVALID_STATE  The queue already exists or is closing
 */
esp_err_t adf_lang_event_init(void);

/**
 * @brief  Create the process-wide event inbox if necessary
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_STATE  The event inbox is closing
 *       - ESP_ERR_NO_MEM         Wake semaphore allocation failed
 */
esp_err_t adf_lang_event_ensure_init(void);

/**
 * @brief  Delete the process-wide event queue
 *
 * @note  Pending events are discarded and operation retention is released on success. The wait for pollers is
 *         bounded. If deferred cleanup fails, the inbox remains available for retry.
 *
 * @return
 *       - ESP_OK                 On success, or when the queue does not exist
 *       - ESP_ERR_INVALID_STATE  A binding handle is still alive and may post events
 *       - ESP_ERR_TIMEOUT        Pollers or deferred cleanup timed out, retry with the inbox intact
 *       - Others                 Error from a pending cleanup callback
 */
esp_err_t adf_lang_event_deinit(void);

/**
 * @brief  Post a copy of an event without coalescing or waiting for queue space
 *
 * @note  Task context only. Use adf_lang_event_post_ex() to enable coalescing.
 *
 * @param[in]  event  Event to copy into the queue
 *
 * @return
 *       - ESP_OK                 Event enqueued
 *       - ESP_ERR_INVALID_ARG    event is NULL
 *       - ESP_ERR_INVALID_STATE  Queue does not exist
 *       - ESP_ERR_TIMEOUT        Queue full, event dropped
 */
esp_err_t adf_lang_event_post(const adf_lang_event_t *event);

/**
 * @brief  Post an event with an explicit coalescing policy
 *
 * @note  Task context only. Matching coalescible entries share source, handle, type, stream and operation ID. A full
 *         queue drops any event that cannot replace an entry.
 *
 * @param[in]  event        Event copied into the inbox
 * @param[in]  coalescible  Allow replacement of an existing matching coalescible event
 *
 * @return
 *       - ESP_OK                 Event enqueued or coalesced
 *       - ESP_ERR_INVALID_ARG    Event pointer is NULL
 *       - ESP_ERR_INVALID_STATE  The inbox is unavailable or closing
 *       - ESP_ERR_TIMEOUT        The queue is full and the event could not be coalesced
 */
esp_err_t adf_lang_event_post_ex(const adf_lang_event_t *event, bool coalescible);

/**
 * @brief  Take the oldest event, waiting up to wait_ms
 *
 * @note  Call from the script thread (Arduino loop() or the MicroPython task).
 *
 * @param[out]  out      Receives the event on success; untouched otherwise
 * @param[in]   wait_ms  Milliseconds to wait; 0 returns immediately, ADF_LANG_WAIT_FOREVER blocks
 *
 * @return
 *       - ESP_OK                 Event returned
 *       - ESP_ERR_INVALID_ARG    out is NULL
 *       - ESP_ERR_INVALID_STATE  Queue does not exist
 *       - ESP_ERR_TIMEOUT        No event arrived within wait_ms
 */
esp_err_t adf_lang_event_poll(adf_lang_event_t *out, uint32_t wait_ms);

/**
 * @brief  Register, replace or remove an event callback
 *
 * @note  Registering the same handle replaces its callback. Keep user_ctx alive until any in-flight dispatch
 *         finishes. The callback must copy any event data needed after it returns.
 *
 * @param[in]  handle        Source handle, or NULL for a global listener
 * @param[in]  instance_gen  Filter by generation, or 0 for any generation
 * @param[in]  cb            Callback to install, or NULL to remove the registration
 * @param[in]  user_ctx      Application context passed to the callback
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_NO_MEM         No free callback slot or inbox allocation failed
 *       - ESP_ERR_INVALID_STATE  The event inbox is closing
 */
esp_err_t adf_lang_event_set_callback(void *handle,
                                      uint32_t instance_gen,
                                      adf_lang_event_cb_t cb,
                                      void *user_ctx);

/**
 * @brief  Dispatch queued events and run their callbacks on the calling task
 *
 * @note  Callbacks run synchronously. A positive budget is checked between events and cannot interrupt a callback.
 *         Zero disables the elapsed-time check.
 *
 * @param[in]   max_events     Maximum events to process (0 = default 8)
 * @param[in]   budget_ms      Soft time limit in milliseconds, 0 disables time checks
 * @param[out]  out_processed  Optional count of events processed
 *
 * @return
 *       - ESP_OK                 On success (including 0 events processed)
 *       - ESP_ERR_INVALID_STATE  Event inbox not initialised
 */
esp_err_t adf_lang_event_dispatch(uint32_t max_events, uint32_t budget_ms, uint32_t *out_processed);

/**
 * @brief  Remove pending events and the callback for a handle generation
 *
 * @param[in]  handle        Source handle to purge
 * @param[in]  instance_gen  Generation assigned to the owning handle
 */
void adf_lang_event_purge_handle(void *handle, uint32_t instance_gen);

/**
 * @brief  Retrieve event inbox and operation table statistics
 *
 * @param[out]  out_stats  Receives queue and operation statistics
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Output pointer is NULL
 */
esp_err_t adf_lang_event_get_stats(adf_lang_event_stats_t *out_stats);

/**
 * @brief  Reset delivery counters and set the high watermark to the current queue depth
 */
void adf_lang_event_reset_stats(void);

/**
 * @brief  Check whether the event queue exists
 *
 * @return
 *       - true   Queue exists
 *       - false  Queue not created yet or deleted
 */
bool adf_lang_event_ready(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
