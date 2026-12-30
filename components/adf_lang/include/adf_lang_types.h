/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(ESP_PLATFORM) || defined(CONFIG_IDF_TARGET)
#include "esp_err.h"
#include "sdkconfig.h"
#else
#include "adf_event_hub_port.h"
#endif  /* defined(ESP_PLATFORM) || defined(CONFIG_IDF_TARGET) */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#ifndef ESP_ERR_NOT_SUPPORTED
#define ESP_ERR_NOT_SUPPORTED  0x106
#endif  /* ESP_ERR_NOT_SUPPORTED */

/**
 * @brief  Declare the scope-exit hook for a native binding
 *
 *         After destroy fails, an owner going out of scope can transfer the live handle
 *         to the runtime for retry. The caller must never access it after transfer.
 *
 * @param[in]  name  Binding name matching its handle type
 */
#define ADF_LANG_DECLARE_DEFERRED_DESTROY(name)  \
    void adf_lang_##name##_defer_destroy(adf_lang_##name##_handle_t handle)

/**
 * @brief  Component-level C API version
 */
#define ADF_LANG_API_VERSION  1U

/**
 * @brief  Pass to adf_lang_event_poll() / adf_lang_op_wait() to block until completion
 */
#define ADF_LANG_WAIT_FOREVER  UINT32_MAX

/**
 * @brief  Explicit unknown sentinel for duration_ms / position_ms / size fields
 */
#define ADF_LANG_UNKNOWN_U32  UINT32_MAX

#ifndef CONFIG_ADF_LANG_EVENT_QUEUE_LEN
#define CONFIG_ADF_LANG_EVENT_QUEUE_LEN  16
#endif  /* CONFIG_ADF_LANG_EVENT_QUEUE_LEN */

#ifndef CONFIG_ADF_LANG_EVENT_TEXT_LEN
#define CONFIG_ADF_LANG_EVENT_TEXT_LEN  128
#endif  /* CONFIG_ADF_LANG_EVENT_TEXT_LEN */

#ifndef CONFIG_ADF_LANG_OP_TABLE_LEN
#define CONFIG_ADF_LANG_OP_TABLE_LEN  16
#endif  /* CONFIG_ADF_LANG_OP_TABLE_LEN */

/**
 * @brief  Size of adf_lang_event_t::text and adf_lang_op_result_t::text, including NUL
 */
#define ADF_LANG_EVENT_TEXT_LEN  CONFIG_ADF_LANG_EVENT_TEXT_LEN

/**
 * @brief  Invalid / uninitialised operation identifier
 */
#define ADF_LANG_OP_INVALID  ((adf_lang_op_id_t)0ULL)

/**
 * @brief  Operation identifier (upper 32 bits = service instance generation, lower 32 bits = sequence)
 */
typedef uint64_t adf_lang_op_id_t;
typedef struct adf_lang_stream *adf_lang_stream_handle_t;

/**
 * @brief  Binding / object category that produced an event or owns an operation
 */
typedef enum {
    ADF_LANG_EVENT_SRC_NONE     = 0,                           /*!< No source */
    ADF_LANG_EVENT_SRC_PLAYER   = 1,                           /*!< Player binding */
    ADF_LANG_EVENT_SRC_CAPTURE  = 2,                           /*!< Recorder / Capture binding */
    ADF_LANG_EVENT_SRC_RTSP     = 4,                           /*!< RTSP binding */
    ADF_LANG_EVENT_SRC_RTMP     = 5,                           /*!< RTMP binding */
    ADF_LANG_EVENT_SRC_SIP      = 6,                           /*!< SIP binding */
    ADF_LANG_EVENT_SRC_WIFI     = 7,                           /*!< Wi-Fi binding */
    ADF_LANG_EVENT_SRC_BUTTON   = 8,                           /*!< Button binding */
    ADF_LANG_EVENT_SRC_OTA      = 9,                           /*!< OTA binding */
    ADF_LANG_EVENT_SRC_AGENT    = 12,                          /*!< Agent session */
    ADF_LANG_EVENT_SRC_BT_AUDIO = 13,                          /*!< Bluetooth audio */
    ADF_LANG_EVENT_SRC_RECORDER = ADF_LANG_EVENT_SRC_CAPTURE,  /*!< Alias for Recorder */
} adf_lang_event_src_t;

/**
 * @brief  Operation lifecycle state (independent from service RUNNING state)
 */
typedef enum {
    ADF_LANG_OP_STATE_NONE       = 0,  /*!< Unknown / not found */
    ADF_LANG_OP_STATE_RUNNING    = 1,  /*!< Accepted and in progress */
    ADF_LANG_OP_STATE_FINALIZING = 2,  /*!< Draining / updating header / closing file */
    ADF_LANG_OP_STATE_COMPLETED  = 3,  /*!< Terminal: natural finish or normal Recorder stop */
    ADF_LANG_OP_STATE_CANCELLED  = 4,  /*!< Terminal: user stop on Player or replaced by new op */
    ADF_LANG_OP_STATE_FAILED     = 5,  /*!< Terminal: runtime or I/O error */
} adf_lang_op_state_t;

/**
 * @brief  Snapshot of an operation's state and result
 *
 *         Committed in the native layer before any notification event is posted,
 *         so waiting or querying always observes the terminal result even when
 *         the event inbox is full or not polled.
 */
typedef struct {
    adf_lang_op_id_t      op_id;                          /*!< Operation identifier */
    uint32_t              instance_gen;                   /*!< Owning service instance generation */
    adf_lang_event_src_t  src;                            /*!< Owning binding category */
    adf_lang_op_state_t   state;                          /*!< Current or terminal state */
    esp_err_t             err;                            /*!< ESP_OK, ESP_ERR_INVALID_STATE (cancelled), or error */
    uint32_t              bytes;                          /*!< Processed bytes, or Player error source on failure */
    uint32_t              duration_ms;                    /*!< Duration in ms, or ADF_LANG_UNKNOWN_U32 */
    char                  text[ADF_LANG_EVENT_TEXT_LEN];  /*!< File path, URI, or error detail */
} adf_lang_op_result_t;

/**
 * @brief  Event delivered to the script thread through adf_lang_event_poll()
 *
 *         Bindings copy everything the script may need into this struct, so it
 *         stays valid after the producing handle is destroyed. `handle` is only
 *         an identity tag and must not be dereferenced after destroy.
 */
typedef struct {
    adf_lang_event_src_t  src;                            /*!< Producing binding */
    int32_t               type;                           /*!< Source-specific event, see the binding header */
    int32_t               stream;                         /*!< Stream id when applicable, -1 otherwise */
    int32_t               err;                            /*!< Event error code or ESP_OK */
    uint32_t              value;                          /*!< Source-specific scalar, see the binding header */
    adf_lang_op_id_t      op_id;                          /*!< Associated operation ID, or ADF_LANG_OP_INVALID */
    uint32_t              instance_gen;                   /*!< Producing handle generation */
    void                 *handle;                         /*!< Binding handle that produced the event */
    char                  text[ADF_LANG_EVENT_TEXT_LEN];  /*!< NUL-terminated text payload, empty when unused */
} adf_lang_event_t;

/**
 * @brief  Application callback invoked from adf_lang_event_dispatch() on the poll task
 *
 * @param[in]  event     Borrowed event, valid only during this callback
 * @param[in]  user_ctx  Context registered with adf_lang_event_set_callback()
 */
typedef void (*adf_lang_event_cb_t)(const adf_lang_event_t *event, void *user_ctx);

/**
 * @brief  Event inbox and operation table statistics
 */
typedef struct {
    uint32_t  queued;           /*!< Events currently waiting in inbox */
    uint32_t  high_watermark;   /*!< Peak inbox occupancy */
    uint32_t  delivered_count;  /*!< Events popped via poll/dispatch */
    uint32_t  dropped_count;    /*!< Events dropped when no inbox slot could be used */
    uint32_t  coalesced_count;  /*!< Progress / level events merged in place */
    uint32_t  max_latency_us;   /*!< Maximum enqueue-to-poll latency in microseconds */
    uint32_t  active_handles;   /*!< Currently open binding handles */
    uint32_t  retained_ops;     /*!< Operations currently occupying result slots */
} adf_lang_event_stats_t;

/**
 * @brief  Media graph node of a binding that can be linked
 *
 *         Obtained from adf_lang_<binding>_node() and passed to adf_lang_media_link().
 *         Valid until the owning binding is destroyed.
 */
typedef struct adf_lang_node *adf_lang_node_handle_t;

/**
 * @brief  Allocate the next 32-bit service generation
 *
 *         Use a nonzero generation for adf_lang_op_start().
 *
 * @return
 *       - Generation  Next generation counter, starting at one and wrapping at 32 bits
 */
uint32_t adf_lang_instance_next_gen(void);

/**
 * @brief  Extract the 32-bit instance generation embedded in @p op_id
 *
 * @param[in]  op_id  Operation ID returned when starting the operation
 *
 * @return
 *       - Generation  Instance generation in the high 32 bits
 */
static inline uint32_t adf_lang_op_get_gen(adf_lang_op_id_t op_id)
{
    return (uint32_t)(op_id >> 32u);
}

/**
 * @brief  Check whether @p state is a terminal operation state
 *
 * @param[in]  state  Operation state to inspect
 *
 * @return
 *       - true  For completed, cancelled or failed operations
 */
static inline bool adf_lang_op_state_is_terminal(adf_lang_op_state_t state)
{
    return state == ADF_LANG_OP_STATE_COMPLETED ||
           state == ADF_LANG_OP_STATE_CANCELLED ||
           state == ADF_LANG_OP_STATE_FAILED;
}

/**
 * @brief  Create and register a new operation in RUNNING state
 *
 * @note  A full table can reclaim a retained terminal operation with no waiters. Lookups of its old ID then return
 *         ESP_ERR_NOT_FOUND. Release each ID once its result is no longer needed.
 *
 * @param[in]   src           Producing binding category
 * @param[in]   handle        Owning binding handle
 * @param[in]   instance_gen  Owning handle generation from adf_lang_instance_next_gen()
 * @param[in]   text          Optional URI or file path to record
 * @param[out]  out_op        Receives the new operation ID
 *
 * @return
 *       - ESP_OK               Operation allocated in RUNNING state
 *       - ESP_ERR_INVALID_ARG  out_op is NULL or instance_gen is 0
 *       - ESP_ERR_NO_MEM       No free or reclaimable operation slot
 */
esp_err_t adf_lang_op_start(adf_lang_event_src_t src,
                            void *handle,
                            uint32_t instance_gen,
                            const char *text,
                            adf_lang_op_id_t *out_op);

/**
 * @brief  Update a running operation's intermediate state / progress
 *
 * @param[in]  op_id        Operation ID returned when starting the operation
 * @param[in]  state        New nonterminal operation state
 * @param[in]  bytes        Number of bytes processed so far
 * @param[in]  duration_ms  Elapsed media time in milliseconds
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Invalid operation ID or terminal state supplied
 *       - ESP_ERR_INVALID_STATE  The operation has already reached a terminal state
 *       - ESP_ERR_NOT_FOUND      Unknown or reclaimed operation ID
 */
esp_err_t adf_lang_op_update(adf_lang_op_id_t op_id,
                             adf_lang_op_state_t state,
                             uint32_t bytes,
                             uint32_t duration_ms);

/**
 * @brief  Commit the terminal state and result of an operation
 *
 * @note  Commit the result before posting a completion event. Completing a retained terminal operation again leaves
 *         its original result unchanged.
 *
 * @param[in]  op_id           Operation ID returned when starting the operation
 * @param[in]  terminal_state  Completed, cancelled or failed state
 * @param[in]  err             Operation outcome stored in the terminal result
 * @param[in]  bytes           Final byte count, 0 preserves prior progress on cancellation or failure
 * @param[in]  duration_ms     Elapsed media time in milliseconds
 * @param[in]  text            Optional result text, copied into the operation slot
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_NOT_FOUND    Unknown or reclaimed operation ID
 *       - ESP_ERR_INVALID_ARG  Invalid operation ID or nonterminal state supplied
 */
esp_err_t adf_lang_op_complete(adf_lang_op_id_t op_id,
                               adf_lang_op_state_t terminal_state,
                               esp_err_t err,
                               uint32_t bytes,
                               uint32_t duration_ms,
                               const char *text);

/**
 * @brief  Query the current or terminal result of @p op_id
 *
 * @param[in]   op_id       Operation ID returned when starting the operation
 * @param[out]  out_result  Receives a copy of the operation result
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid operation ID or NULL result pointer
 *       - ESP_ERR_NOT_FOUND    Unknown or reclaimed operation ID
 */
esp_err_t adf_lang_op_get_result(adf_lang_op_id_t op_id, adf_lang_op_result_t *out_result);

/**
 * @brief  Wait for @p op_id to reach a terminal state without relying on event poll
 *
 * @note  Waiting does not consume the slot. Check state and err for the operation outcome. A timeout leaves the
 *         operation running. At most four tasks can wait on one operation.
 *
 * @param[in]   op_id       Operation ID returned when starting the operation
 * @param[in]   timeout_ms  Wait in milliseconds, 0 to poll or ADF_LANG_WAIT_FOREVER to block
 * @param[out]  out_result  Optional result snapshot on completion or timeout
 *
 * @return
 *       - ESP_OK               Terminal state reached, including failure or cancellation
 *       - ESP_ERR_INVALID_ARG  Invalid operation ID
 *       - ESP_ERR_NOT_FOUND    Unknown or reclaimed operation ID
 *       - ESP_ERR_NO_MEM       Waiter limit reached or waiter allocation failed
 *       - ESP_ERR_TIMEOUT      Operation still pending, the request is not cancelled
 */
esp_err_t adf_lang_op_wait(adf_lang_op_id_t op_id, uint32_t timeout_ms, adf_lang_op_result_t *out_result);

/**
 * @brief  Release a held operation slot
 *
 * @note  A running operation is reclaimed after completion. Reclamation of a terminal slot also waits for its last
 *         waiter to leave.
 *
 * @param[in]  op_id  Operation ID returned when starting the operation
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Invalid operation ID
 *       - ESP_ERR_NOT_FOUND    Unknown or reclaimed operation ID
 */
esp_err_t adf_lang_op_release(adf_lang_op_id_t op_id);

/**
 * @brief  Cancel matching operations and optionally release their retention
 *
 * @param[in]  handle         Owning binding handle
 * @param[in]  instance_gen   Owner generation, or 0 to match every generation of this handle
 * @param[in]  release_slots  Also release matching slots, including those already terminal
 */
void adf_lang_op_cancel_by_owner(void *handle, uint32_t instance_gen, bool release_slots);

/**
 * @brief  Feed a source stream of one binding into a sink stream of another
 *
 *         Frames flow inside ADF; nothing crosses into the script. Typical pairs:
 *         capture -> player (loopback), capture -> RTMP / RTSP / SIP
 *         uplink, SIP downlink / RTSP source -> player. Link before starting the source.
 *
 * @note  Not thread-safe; call from the script thread.
 *
 * @param[in]  src          Node from adf_lang_<source>_node()
 * @param[in]  src_stream   Source stream id, 0 for single-stream sources
 * @param[in]  sink         Node from adf_lang_<sink>_node()
 * @param[in]  sink_stream  Sink stream id
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    src or sink is NULL, identical, closing, or has no service
 *       - ESP_ERR_INVALID_STATE  The sink stream is already linked
 *       - ESP_ERR_NO_MEM         The link table (ADF_LANG_MAX_LINKS) is full
 *       - ESP_ERR_NOT_SUPPORTED  The pair cannot be linked (wrong roles)
 *       - Others                 Error from esp_media_service_link()
 */
esp_err_t adf_lang_media_link(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink,
                              uint16_t sink_stream);

/**
 * @brief  Undo adf_lang_media_link(); stop the source first
 *
 * @param[in]  src          Same source node as the link
 * @param[in]  src_stream   Same source stream id as the link
 * @param[in]  sink         Same sink node as the link
 * @param[in]  sink_stream  Same sink stream id as the link
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  src or sink is NULL or has no service
 *       - ESP_ERR_NOT_FOUND    No active link matches (src, src_stream, sink, sink_stream)
 *       - Others               Error from esp_media_service_unlink()
 */
esp_err_t adf_lang_media_unlink(adf_lang_node_handle_t src, uint16_t src_stream, adf_lang_node_handle_t sink,
                                uint16_t sink_stream);

/**
 * @brief  Return true if @p sink/@p sink_stream currently has an active incoming MediaLink
 *
 * @param[in]  sink         Destination media node
 * @param[in]  sink_stream  Zero-based input stream index
 *
 * @return
 *       - true  When an active link feeds the specified input
 */
bool adf_lang_media_is_sink_linked(adf_lang_node_handle_t sink, uint16_t sink_stream);

/**
 * @brief  Return true if @p src/@p src_stream currently feeds at least one active MediaLink
 *
 * @param[in]  src         Source media node
 * @param[in]  src_stream  Zero-based output stream index
 *
 * @return
 *       - true  When at least one link consumes the specified output
 */
bool adf_lang_media_is_src_linked(adf_lang_node_handle_t src, uint16_t src_stream);

/**
 * @brief  Disconnect an incoming link without stopping the upstream service
 *
 * @param[in]  sink         Destination media node
 * @param[in]  sink_stream  Zero-based input stream index
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing sink node
 *       - ESP_ERR_NOT_FOUND    The requested link cannot be found
 *       - Others               Error propagated from the media service
 */
esp_err_t adf_lang_media_unlink_sink(adf_lang_node_handle_t sink, uint16_t sink_stream);

/**
 * @brief  Unlink all active MediaLinks where @p node is either source or sink
 *
 *         Stops at the first service unlink that is rejected and leaves that record
 *         in place, so the caller can retry after the sink accepts a provider clear.
 *
 * @param[in]  node  Media node to disconnect
 *
 * @return
 *       - ESP_OK               All links removed, including when none were present
 *       - ESP_ERR_INVALID_ARG  Missing media node
 *       - ESP_ERR_NOT_FOUND    A selected link disappeared during teardown
 *       - Others               Error propagated from the media service
 */
esp_err_t adf_lang_media_unlink_node(adf_lang_node_handle_t node);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
