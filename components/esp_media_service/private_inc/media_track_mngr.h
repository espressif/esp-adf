/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "esp_gmf_data_queue.h"
#include "esp_media_track_mngr.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

typedef struct {
    esp_media_frame_t       frame;
    size_t                  payload_size;
    size_t                  payload_offset;
    size_t                  alloc_size;
    bool                    has_track_info;
    esp_media_track_info_t  track_info[0];
} track_frame_node_t;

typedef struct {
    esp_media_track_info_t        info;           /*!< Track information seen by the consumer (guarded by info_lock) */
    esp_media_track_info_t        pending_info;   /*!< Last track information queued by the writer (writer only) */
    esp_gmf_data_queue_t         *queue;          /*!< Data queue to store media data */
    _Atomic(track_frame_node_t *) write_node;     /*!< Current write node */
    _Atomic(void *)               write_owner;    /*!< Task that acquired write_node (holds the queue write lock) */
    _Atomic(track_frame_node_t *) read_node;      /*!< Current read node */
    _Atomic bool                  reading;        /*!< A reader owns this read queue between reserve and hold */
    esp_media_track_cache_type_t  cache_type;     /*!< Cache type */
    uint16_t                      addr_align;     /*!< Frame address alignment */
    uint16_t                      size_align;     /*!< Frame size alignment */
    uint32_t                      cache_size;     /*!< Cache size */
    esp_media_frame_release_cb_t  frame_release;  /*!< User frame release callback */
    void                         *release_ctx;    /*!< User frame release context */
} media_track_t;

enum {
    TRACK_MNGR_ABORT_PHASE_IDLE = 0,  /*!< No abort, queues may be used */
    TRACK_MNGR_ABORT_PHASE_RUNNING,   /*!< Abort started; holders still inside queues */
    TRACK_MNGR_ABORT_PHASE_DONE,      /*!< Holders left; queues are safe to destroy */
};

struct esp_media_track_mngr {
    media_track_t                 *tracks;             /*!< Media tracks */
    uint16_t                       max_track_num;      /*!< Maximum track number */
    uint16_t                       track_num;          /*!< Added track number */
    esp_gmf_data_queue_t          *global_queue;       /*!< Global frame cache data queue for multiple tracks */
    bool                           use_global_cache;   /*!< Whether use global cache or not */
    size_t                         global_cache_size;  /*!< Global cache size */
    esp_media_provider_event_cb_t  event_cb;           /*!< Event callback; published with event_ctx under info_lock */
    void                          *event_ctx;          /*!< Event context; published with event_cb under info_lock */
    _Atomic bool                   aborted;            /*!< Whether aborted or not */
    _Atomic uint32_t               abort_phase;        /*!< TRACK_MNGR_ABORT_PHASE_* */
    void                          *abort_eg;           /*!< EventGroup: held-read released under abort */
    portMUX_TYPE                   info_lock;          /*!< Guards track-info copies and the event callback pair */
};

#define TRACK_MNGR_ABORT_HELD_DONE  (1U << 0)

/** Publish event_cb and event_ctx together. The callback is not called here. */
static inline void track_mngr_set_event_cb(esp_media_track_mngr_t *mngr, esp_media_provider_event_cb_t cb,
                                           void *event_ctx)
{
    portENTER_CRITICAL(&mngr->info_lock);
    mngr->event_cb = cb;
    mngr->event_ctx = event_ctx;
    portEXIT_CRITICAL(&mngr->info_lock);
}

/** Call the published event callback outside info_lock. */
static inline void track_mngr_emit_event(esp_media_track_mngr_t *mngr, esp_media_provider_event_t event,
                                        const esp_media_track_info_t *info)
{
    portENTER_CRITICAL(&mngr->info_lock);
    esp_media_provider_event_cb_t cb = mngr->event_cb;
    void *event_ctx = mngr->event_ctx;
    portEXIT_CRITICAL(&mngr->info_lock);
    if (cb != NULL) {
        cb(event, info, event_ctx);
    }
}

static inline bool track_mngr_aborted(const esp_media_track_mngr_t *mngr)
{
    return atomic_load(&mngr->aborted);
}

static inline void track_mngr_set_aborted(esp_media_track_mngr_t *mngr, bool aborted)
{
    atomic_store(&mngr->aborted, aborted);
    if (!aborted) {
        atomic_store(&mngr->abort_phase, TRACK_MNGR_ABORT_PHASE_IDLE);
    }
}

/** Start abort if idle. False if one is already running or done. Winner calls track_mngr_complete_abort(). */
static inline bool track_mngr_try_abort(esp_media_track_mngr_t *mngr)
{
    uint32_t expected = TRACK_MNGR_ABORT_PHASE_IDLE;
    if (!atomic_compare_exchange_strong(&mngr->abort_phase, &expected, TRACK_MNGR_ABORT_PHASE_RUNNING)) {
        return false;
    }
    atomic_store(&mngr->aborted, true);
    return true;
}

static inline track_frame_node_t *track_node_load(const _Atomic(track_frame_node_t *) *slot)
{
    return atomic_load(slot);
}

static inline void track_node_store(_Atomic(track_frame_node_t *) *slot, track_frame_node_t *node)
{
    atomic_store(slot, node);
}

static inline track_frame_node_t *track_node_take(_Atomic(track_frame_node_t *) *slot)
{
    return atomic_exchange(slot, NULL);
}

static inline bool track_node_try_hold(_Atomic(track_frame_node_t *) *slot, track_frame_node_t *node)
{
    track_frame_node_t *expected = NULL;
    return atomic_compare_exchange_strong(slot, &expected, node);
}

/** Reserve the read side of a track queue; only one reader may acquire from a queue at a time. */
static inline bool track_try_reserve_read(media_track_t *track)
{
    bool expected = false;
    return atomic_compare_exchange_strong(&track->reading, &expected, true);
}

static inline void track_release_read_reserve(media_track_t *track)
{
    atomic_store(&track->reading, false);
}

static inline bool track_read_reserved(const media_track_t *track)
{
    return atomic_load(&track->reading);
}

static inline uint32_t queue_timeout_ms(uint32_t timeout_ms)
{
    if (timeout_ms == 0) {
        return ESP_GMF_DATA_QUEUE_NO_WAIT;
    }
    if (timeout_ms == UINT32_MAX) {
        return ESP_GMF_DATA_QUEUE_WAIT_FOREVER;
    }
    return timeout_ms;
}

static inline media_track_t *find_track_by_frame(const esp_media_track_mngr_t *mngr, const esp_media_frame_t *frame)
{
    uint16_t index = 0;
    uint16_t track_num = 0;
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (mngr->tracks[i].info.type == frame->type) {
            if (frame->track_id == mngr->tracks[i].info.id) {
                return &mngr->tracks[i];
            }
            index = i;
            track_num++;
        }
    }
    // When only one track return directly; writers normalize frame.track_id to this track
    if (track_num == 1) {
        return &mngr->tracks[index];
    }
    return NULL;
}

static inline esp_media_track_cache_type_t track_cache_type(const esp_media_track_mngr_t *mngr,
                                                            const media_track_t *track)
{
    (void)mngr;
    return track->cache_type;
}

static inline esp_gmf_data_queue_t *track_queue(esp_media_track_mngr_t *mngr, media_track_t *track)
{
    return mngr->use_global_cache ? mngr->global_queue : track->queue;
}

static inline track_frame_node_t *acquire_frame_node(esp_gmf_data_queue_t *queue, int size, uint32_t timeout_ms,
                                                     int *ret)
{
    void *buffer = NULL;
    if (queue != NULL) {
        *ret = esp_gmf_data_queue_acquire_write(queue, &buffer, size, queue_timeout_ms(timeout_ms));
    } else {
        *ret = ESP_ERR_INVALID_ARG;
        return NULL;
    }
    if (*ret == ESP_GMF_IO_ABORT) {
        *ret = ESP_ERR_INVALID_STATE;
        return NULL;
    }
    if (*ret != 0) {
        *ret = (*ret == ESP_GMF_IO_TIMEOUT) ? ESP_ERR_TIMEOUT : ESP_FAIL;
        return NULL;
    }
    return (track_frame_node_t *)buffer;
}

static inline uint8_t *node_payload(track_frame_node_t *node)
{
    return (uint8_t *)node + node->payload_offset;
}

static inline esp_err_t wakeup_tracks(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (mngr->tracks[i].queue != NULL) {
            esp_gmf_data_queue_wakeup(mngr->tracks[i].queue);
        }
    }
    if (mngr->global_queue != NULL) {
        esp_gmf_data_queue_wakeup(mngr->global_queue);
    }
    return ESP_OK;
}

void track_mngr_reset_data_queue(esp_media_track_mngr_t *mngr);

/**
 * @brief  Whether a consumer holds a frame or is about to take a queued one
 *
 *         Live callers of track_mngr_reset_data_queue() must see false first and
 *         keep consumers paused while resetting.
 */
bool track_mngr_read_busy(esp_media_track_mngr_t *mngr);

/**
 * @brief  Force-release held and queued USER-cache frames (reset / destroy)
 *
 *         Steals in-flight read_node. Not for live abort — that must wait for
 *         the consumer via track_mngr_complete_abort().
 */
void track_mngr_release_user_frames(esp_media_track_mngr_t *mngr);

/**
 * @brief  Finish the abort started by track_mngr_try_abort and mark abort_phase done
 *
 *         Wait until held reads are released, drain pending frames, wake blocked
 *         queue users, then store TRACK_MNGR_ABORT_PHASE_DONE. Queues stay until then.
 */
esp_err_t track_mngr_complete_abort(esp_media_track_mngr_t *mngr);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
