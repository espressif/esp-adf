/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "adf_event_hub.h"

#include "adf_lang_board.h"
#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ADF_EVENT_SUB_TOKEN_INVALID  0U

/* Process-wide codec tables a binding needs while its handle is alive */
/* Probe Motion Photo before the default MJPEG extractor, which also accepts JPEG headers. */
#define ADF_LANG_CODEC_LIVE_PHOTO  (1U << 0)
#define ADF_LANG_CODEC_AUDIO_DEC   (1U << 1)
#define ADF_LANG_CODEC_AUDIO_ENC   (1U << 2)
#define ADF_LANG_CODEC_VIDEO_DEC   (1U << 3)
#define ADF_LANG_CODEC_VIDEO_ENC   (1U << 4)
#define ADF_LANG_CODEC_MUXER       (1U << 5)
#define ADF_LANG_CODEC_EXTRACTOR   (1U << 6)
#if CONFIG_ADF_LANG_LIVE_PHOTO
#define ADF_LANG_EXTRACTORS  (ADF_LANG_CODEC_EXTRACTOR | ADF_LANG_CODEC_LIVE_PHOTO)
#else
#define ADF_LANG_EXTRACTORS  ADF_LANG_CODEC_EXTRACTOR
#endif  /* CONFIG_ADF_LANG_LIVE_PHOTO */

#if CONFIG_ADF_LANG_AGENT
/**
 * @brief  Resume a completed voice turn on the application thread outside the inbox lock
 *
 * @param[in]  event  Event just removed from the binding inbox
 */
void adf_lang_agent_poll(const adf_lang_event_t *event);
#endif  /* CONFIG_ADF_LANG_AGENT */

#if CONFIG_ADF_LANG_CAPTURE
/**
 * @brief  Measure absolute peak and root mean square of signed 16-bit PCM
 *
 * @param[in]   samples  Interleaved PCM
 * @param[in]   count    Total sample count across channels
 * @param[out]  peak     Peak saturated to INT16_MAX
 * @param[out]  rms      Integer RMS after saturation
 *
 * @return
 *       - ESP_OK               Levels measured
 *       - ESP_ERR_INVALID_ARG  Missing pointer or empty input
 */
esp_err_t adf_lang_capture_measure_pcm16(const int16_t *samples, size_t count, uint16_t *peak, uint16_t *rms);
#endif  /* CONFIG_ADF_LANG_CAPTURE */

typedef struct esp_service esp_service_t;
typedef uint32_t adf_event_sub_token_t;

/**
 * @brief  Retry destruction of a retained handle
 *
 * @param[in]  handle  Handle owned by the cleanup queue
 *
 * @return
 *       - ESP_OK  after release, or the error that prevented destruction
 */
typedef esp_err_t (*adf_lang_cleanup_fn_t)(void *handle);

/**
 * @brief  Intrusive queue entry for retrying a failed rollback
 */
typedef struct adf_lang_cleanup_entry {
    struct adf_lang_cleanup_entry *next;     /*!< Next pending teardown */
    void                          *handle;   /*!< Retained handle */
    adf_lang_cleanup_fn_t          destroy;  /*!< Release callback */
    bool                           queued;   /*!< True while the runtime owns this entry */
} adf_lang_cleanup_entry_t;

/**
 * @brief  Media graph node; first member of every linkable binding handle
 */
struct adf_lang_node {
    adf_lang_event_src_t  src;                                                   /*!< Link event source */
    esp_service_t        *svc;                                                   /*!< Service or NULL */
    uint32_t              gen;                                                   /*!< Service instance generation */
    bool                  closing;                                               /*!< True once destruction begins */
    uint8_t               disabled_streams;                                      /*!< Explicitly disabled streams */
    void (*on_sink_detached)(struct adf_lang_node *sink, uint16_t sink_stream);  /*!< Called after unlink */
};

/**
 * @brief  Retain a failed teardown without allocating another object
 *
 *         entry must be embedded in handle. Ownership passes to the runtime;
 *         the caller must not access handle after it has been queued.
 *
 * @param[in,out]  entry    Queue entry embedded in the handle
 * @param[in]      handle   Retained handle transferred to the queue
 * @param[in]      destroy  Callback that retries destruction
 */
void adf_lang_core_defer_cleanup(adf_lang_cleanup_entry_t *entry, void *handle, adf_lang_cleanup_fn_t destroy);

/* Each binding embeds its queue entry. Both failed construction and scope exit transfer ownership here. */
#define ADF_LANG_DEFINE_DEFERRED_DESTROY(name)                                     \
    static esp_err_t retry_destroy(void *handle)                                   \
    {                                                                              \
        return adf_lang_##name##_destroy(handle);                                  \
    }                                                                              \
    void adf_lang_##name##_defer_destroy(adf_lang_##name##_handle_t handle)        \
    {                                                                              \
        if (handle != NULL) {                                                      \
            adf_lang_core_defer_cleanup(&handle->cleanup, handle, retry_destroy);  \
        }                                                                          \
    }

#define ADF_LANG_LOAD_CONFIG(local, cfg)  do {  \
    if ((cfg) != NULL) {                        \
        (local) = *(cfg);                       \
    }                                           \
} while (0)

/* Keep the original create error. Only transfer ownership if destruction fails. */
#define ADF_LANG_ROLLBACK_CREATE(name, handle)  do {                                  \
    esp_err_t destroy_ret = adf_lang_##name##_destroy(handle);                        \
    if (destroy_ret != ESP_OK) {                                                      \
        adf_lang_##name##_defer_destroy(handle);                                      \
        ESP_LOGW(TAG, "Create rollback deferred: %s", esp_err_to_name(destroy_ret));  \
    }                                                                                 \
} while (0)

/**
 * @brief  Retry each pending teardown once; failures remain owned for a later pass
 *
 * @return
 *       - ESP_OK                 If all succeeded
 *       - ESP_ERR_INVALID_STATE  During another pass
 *       - Others                 The first failure
 */
esp_err_t adf_lang_core_reap_cleanup(void);

/**
 * @brief  Count outstanding teardowns
 *
 * @return
 *       - Count  Number of handles awaiting successful destruction
 */
uint32_t adf_lang_core_pending_cleanup_count(void);

/**
 * @brief  Reserve a shared event domain and acquire its runtime dependencies
 *
 *         Services that publish by name can have only one owner per domain.
 *         A failed acquisition leaves the domain available for the next attempt.
 *
 * @param[in]   src    Event source with a shared domain
 * @param[in]   owner  Binding handle
 * @param[out]  gen    Generation for events from this handle
 *
 * @return
 *       - ESP_OK                 The caller owns the domain and a runtime reference
 *       - ESP_ERR_INVALID_STATE  The domain is already in use
 *       - Others                 Runtime initialization failed
 */
esp_err_t adf_lang_core_acquire_publisher(adf_lang_event_src_t src, void *owner, uint32_t *gen);

/**
 * @brief  Release the runtime and domain after successful teardown
 *
 * @param[in]  src    Event source used during acquisition
 * @param[in]  owner  Binding handle that acquired the domain
 */
void adf_lang_core_release_publisher(adf_lang_event_src_t src, void *owner);

/**
 * @brief  Register a new binding handle with the process-wide runtime
 *
 *         Creates the event queue on first use and registers each codec table in
 *         codec_mask that no other live handle holds yet.
 *
 * @param[in]  codec_mask  OR of ADF_LANG_CODEC_* the handle needs, or 0
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_NO_MEM         Queue or codec table allocation failed
 *       - ESP_ERR_INVALID_STATE  The event inbox is closing
 *       - ESP_ERR_NOT_SUPPORTED  The requested codec is unavailable
 *       - Others                 Error from the codec registry
 */
esp_err_t adf_lang_core_acquire(uint32_t codec_mask);

/**
 * @brief  Release what adf_lang_core_acquire() took for one handle
 *
 * @param[in]  codec_mask  Same mask that was passed to adf_lang_core_acquire()
 */
void adf_lang_core_release(uint32_t codec_mask);

/**
 * @brief  Return the number of currently active binding handles
 *
 * @return
 *       - Count  Number of active handles
 */
uint32_t adf_lang_core_handle_count(void);

/**
 * @brief  Return the number of retained operations in the operation table
 *
 * @return
 *       - Count  Number of operations with retained results
 */
uint32_t adf_lang_op_retained_count(void);

/**
 * @brief  Reset operation table (used by test teardown when no handles are alive)
 */
void adf_lang_op_reset_all(void);

/**
 * @brief  Agree on one sample rate for the board DAC and ADC
 *
 *         On boards such as ESP32-S3-Korvo-2 the speaker and microphone codecs share
 *         one I2S clock, so a playback and a capture running together must open them
 *         at the same rate. The first holder sets the rate; later holders get it back.
 *
 * @param[in]  wanted  Rate the caller would choose on its own, in Hz
 *
 * @return
 *       - Rate  Shared rate in Hz to use when opening the codec
 */
uint32_t adf_lang_core_codec_rate_acquire(uint32_t wanted);

/**
 * @brief  Drop one hold taken by adf_lang_core_codec_rate_acquire()
 */
void adf_lang_core_codec_rate_release(void);

/**
 * @brief  Acquire the display and its optional backlight
 *
 *         The caller owns any acquired leases even when backlight setup fails.
 *
 * @param[in]   exclusive  Require exclusive access to the display
 * @param[out]  lcd        Display lease
 * @param[out]  light      Backlight lease, left untouched for a borrowed display
 *
 * @return
 *       - ESP_OK  Display ready
 *       - Other   Device acquisition failed
 */
esp_err_t adf_lang_board_acquire_display(bool exclusive, adf_lang_board_lease_t *lcd, adf_lang_board_lease_t *light);

/**
 * @brief  Release device leases in order, stopping on the first failure
 *
 * @param[in]  leases  Leases to release, including any already released on a previous attempt
 * @param[in]  count   Number of leases
 *
 * @return
 *       - ESP_OK  All leases released
 *       - Other   Release failed, the caller can retry with the same leases
 */
esp_err_t adf_lang_board_release_leases(adf_lang_board_lease_t *const leases[], size_t count);

/**
 * @brief  Build an event tagged with an operation ID and instance generation, and post it
 *
 * @param[in]  src           Event domain
 * @param[in]  handle        Binding handle associated with the event
 * @param[in]  instance_gen  Generation of the binding handle
 * @param[in]  op_id         Operation ID, or ADF_LANG_OP_INVALID for an event without an operation
 * @param[in]  type          Event type in this domain
 * @param[in]  stream        Stream index for the notification
 * @param[in]  err           Status reported in the event
 * @param[in]  value         Numeric payload
 * @param[in]  text          Optional text copied into the record
 * @param[in]  coalescible   Allow updates to replace a matching queued event
 */
void adf_lang_core_emit_op(adf_lang_event_src_t src, void *handle, uint32_t instance_gen, adf_lang_op_id_t op_id,
                           int32_t type, int32_t stream, esp_err_t err, uint32_t value, const char *text,
                           bool coalescible);

/**
 * @brief  Commit terminal operation state, post notification event to inbox, and then wake waiters
 *
 * @param[in]  op_id           Operation ID, or ADF_LANG_OP_INVALID for an event without an operation
 * @param[in]  terminal_state  Final operation state
 * @param[in]  op_err          Status stored with the operation
 * @param[in]  bytes           Byte count reported at completion
 * @param[in]  duration_ms     Duration in milliseconds or ADF_LANG_UNKNOWN_U32
 * @param[in]  text            Optional text copied into the record
 * @param[in]  ev_src          Domain of the notification
 * @param[in]  handle          Binding handle associated with the event
 * @param[in]  instance_gen    Generation of the binding handle
 * @param[in]  ev_type         Notification event type
 * @param[in]  stream          Stream index for the notification
 * @param[in]  ev_err          Status sent with the notification
 * @param[in]  ev_value        Numeric notification payload
 *
 * @return
 *       - ESP_OK               On completion or notification only
 *       - ESP_ERR_INVALID_ARG  For a nonterminal state
 *       - ESP_ERR_NOT_FOUND    For an unknown operation
 */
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
                                    uint32_t ev_value);

/**
 * @brief  Subscribe a callback-mode handler and return its exact unsubscribe token
 *
 * @param[in]   svc        Service owning the event domain
 * @param[in]   handler    Handler invoked by the event hub
 * @param[in]   ctx        Borrowed handler context, valid until unsubscribe completes
 * @param[out]  out_token  Receives the token, or NULL for a service-managed subscription
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    For missing input
 *       - ESP_ERR_INVALID_STATE  For an inactive service
 *       - ESP_ERR_NO_MEM         If full
 *       - Others                 The subscription error
 */
esp_err_t adf_lang_core_subscribe_ex(esp_service_t *svc, adf_event_handler_t handler, void *ctx,
                                     adf_event_sub_token_t *out_token);

/**
 * @brief  Unsubscribe a single subscription token on @p svc (with in-flight barrier)
 *
 * @param[in]  svc    Service owning the event domain
 * @param[in]  token  Token returned by adf_lang_core_subscribe_ex()
 *
 * @return
 *       - ESP_OK                 If detached or no token
 *       - ESP_ERR_NOT_FOUND      For an unknown token
 *       - ESP_ERR_INVALID_STATE  For an active teardown
 *       - Others                 The event hub error
 */
esp_err_t adf_lang_core_unsubscribe(esp_service_t *svc, adf_event_sub_token_t token);

/**
 * @brief  Quiesce one service subscription, then purge queued events and callbacks for its handle
 *
 *         Safe to call on partially-created bindings with an invalid token.
 *         On unsubscribe failure, the token and inbox remain unchanged so the
 *         owning binding can retry destruction without freeing live callback state.
 *
 * @param[in]      svc           Service owning the event domain
 * @param[in,out]  token         Token returned by adf_lang_core_subscribe_ex()
 * @param[in]      handle        Binding handle associated with the event
 * @param[in]      instance_gen  Generation of the binding handle
 *
 * @return
 *       - ESP_OK                 After cleanup
 *       - ESP_ERR_INVALID_STATE  For a missing service with a live token
 *       - Others                 The unsubscribe error
 */
esp_err_t adf_lang_core_teardown_subscription(esp_service_t *svc,
                                              adf_event_sub_token_t *token,
                                              void *handle,
                                              uint32_t instance_gen);

/**
 * @brief  Remembered media service link endpoints, empty when source is NULL
 */
typedef struct {
    esp_service_t *source;         /*!< Producer or NULL if disconnected */
    esp_service_t *sink;           /*!< Consumer */
    uint16_t       source_stream;  /*!< Producer stream */
    uint16_t       sink_stream;    /*!< Consumer stream */
} adf_lang_media_connection_t;

/**
 * @brief  Link two native media services and remember the endpoints on success
 *
 * @param[in,out]  link           Empty connection
 * @param[in]      source         Producer service
 * @param[in]      source_stream  Producer stream
 * @param[in]      sink           Consumer service
 * @param[in]      sink_stream    Consumer stream
 *
 * @return
 *       - ESP_OK                 Connected
 *       - ESP_ERR_INVALID_ARG    Missing connection or invalid endpoint
 *       - ESP_ERR_INVALID_STATE  Connection already in use
 *       - Others                 Error from esp_media_service_link()
 */
esp_err_t adf_lang_media_connect(adf_lang_media_connection_t *link, esp_service_t *source, uint16_t source_stream,
                                 esp_service_t *sink, uint16_t sink_stream);

/**
 * @brief  Unlink a remembered connection, retaining its endpoints if unlink fails
 *
 * @param[in,out]  link  Connection to clear
 *
 * @return
 *       - ESP_OK               Disconnected or already empty
 *       - ESP_ERR_INVALID_ARG  Missing connection
 *       - Others               Error from esp_media_service_unlink()
 */
esp_err_t adf_lang_media_disconnect(adf_lang_media_connection_t *link);

/**
 * @brief  Finish bookkeeping and restore the source after native sink detach
 *
 * @param[in]  sink         Destination node
 * @param[in]  sink_stream  Stream on the destination
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  For a NULL sink
 *       - ESP_ERR_NOT_FOUND    For a missing link
 */
esp_err_t adf_lang_media_finish_sink_detach(adf_lang_node_handle_t sink, uint16_t sink_stream);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
