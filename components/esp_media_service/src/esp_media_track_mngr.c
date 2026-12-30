/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_gmf_data_queue.h"
#include "esp_media_track.h"
#include "esp_media_track_mngr.h"
#include "media_track_mngr.h"
#include "media_service_err.h"

static const char *TAG = "MEDIA_TRACK_MNGR";

#define MEDIA_TRACK_DEFAULT_QUEUE_NUM   (4)
#define MEDIA_TRACK_DEFAULT_QUEUE_SIZE  (8 * 1024)

static inline esp_err_t io_err_to_esp(int ret)
{
    if (ret == 0) {
        return ESP_OK;
    }
    if (ret == ESP_GMF_IO_ABORT) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_ERR_TIMEOUT;
}

static inline size_t normalize_align_size(size_t align_size)
{
    return align_size == 0 ? sizeof(void *) : align_size;
}

static bool track_info_same(const esp_media_track_info_t *a, const esp_media_track_info_t *b)
{
    if (a == NULL || b == NULL) {
        return a == b;
    }
    if (a->id != b->id || a->type != b->type) {
        return false;
    }
    switch (a->type) {
    case ESP_MEDIA_TRACK_TYPE_AUDIO:
        return a->info.audio.codec == b->info.audio.codec &&
               a->info.audio.sample_rate == b->info.audio.sample_rate &&
               a->info.audio.bits_per_sample == b->info.audio.bits_per_sample &&
               a->info.audio.channel == b->info.audio.channel;
    case ESP_MEDIA_TRACK_TYPE_VIDEO:
        return a->info.video.codec == b->info.video.codec &&
               a->info.video.width == b->info.video.width &&
               a->info.video.height == b->info.video.height &&
               a->info.video.fps == b->info.video.fps;
    default:
        return true;
    }
}

static size_t track_queue_size(esp_media_track_mngr_t *mngr, const esp_media_track_mngr_cache_cfg_t *cfg)
{
    if (cfg->cache_type == ESP_MEDIA_TRACK_CACHE_USER) {
        uint16_t queue_num = cfg->user_queue.queue_num == 0 ? MEDIA_TRACK_DEFAULT_QUEUE_NUM : cfg->user_queue.queue_num;
        size_t track_info_size = sizeof(esp_media_track_info_t) * mngr->max_track_num;
        return queue_num * (sizeof(track_frame_node_t) + sizeof(int)) + track_info_size;
    }
    return cfg->track_cache.cache_size == 0 ? MEDIA_TRACK_DEFAULT_QUEUE_SIZE : cfg->track_cache.cache_size;
}

static inline size_t global_queue_size(size_t cache_size)
{
    return cache_size == 0 ? MEDIA_TRACK_DEFAULT_QUEUE_SIZE : cache_size;
}

static inline bool queue_have_data(esp_gmf_data_queue_t *queue)
{
    bool have_data = false;
    return queue != NULL && esp_gmf_data_queue_have_data(queue, &have_data) == 0 && have_data;
}

static media_track_t *find_read_track_by_frame(esp_media_track_mngr_t *mngr, const esp_media_frame_t *frame)
{
    media_track_t *track = find_track_by_frame(mngr, frame);
    if (track != NULL) {
        track_frame_node_t *node = track_node_load(&track->read_node);
        if (node != NULL &&
            (frame->data == NULL || node->frame.data == frame->data || node_payload(node) == frame->data)) {
            return track;
        }
    }
    if (mngr->use_global_cache && frame->data != NULL) {
        for (uint16_t i = 0; i < mngr->track_num; i++) {
            media_track_t *t = &mngr->tracks[i];
            track_frame_node_t *node = track_node_load(&t->read_node);
            if (node == NULL) {
                continue;
            }
            if (node->frame.data == frame->data || node_payload(node) == frame->data) {
                return t;
            }
        }
    }
    return NULL;
}

static media_track_t *select_read_track(esp_media_track_mngr_t *mngr, const esp_media_frame_t *request)
{
    if (mngr->use_global_cache) {
        return mngr->track_num > 0 ? &mngr->tracks[0] : NULL;
    }
    if (request != NULL) {
        media_track_t *track = find_track_by_frame(mngr, request);
        if (track != NULL) {
            return track;
        }
        if (request->type != ESP_MEDIA_TRACK_TYPE_UNKNOWN) {
            return NULL;
        }
    }
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (queue_have_data(mngr->tracks[i].queue)) {
            return &mngr->tracks[i];
        }
    }
    return mngr->track_num > 0 ? &mngr->tracks[0] : NULL;
}

static void release_pending_user_frames(esp_media_track_mngr_t *mngr, media_track_t *track)
{
    (void)mngr;
    if (track->cache_type != ESP_MEDIA_TRACK_CACHE_USER || track->frame_release == NULL) {
        return;
    }
    while (queue_have_data(track->queue)) {
        void *buffer = NULL;
        int size = 0;
        if (esp_gmf_data_queue_acquire_read(track->queue, &buffer, &size, ESP_GMF_DATA_QUEUE_WAIT_FOREVER) != 0) {
            break;
        }
        if (size >= (int)sizeof(track_frame_node_t)) {
            track_frame_node_t *node = (track_frame_node_t *)buffer;
            if (!node->has_track_info) {
                track->frame_release(&node->frame, track->release_ctx);
            }
        }
        esp_gmf_data_queue_release_read(track->queue);
    }
}

static void release_pending_global_user_frames(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL || mngr->global_queue == NULL) {
        return;
    }
    while (queue_have_data(mngr->global_queue)) {
        void *buffer = NULL;
        int size = 0;
        if (esp_gmf_data_queue_acquire_read(mngr->global_queue, &buffer, &size, ESP_GMF_DATA_QUEUE_WAIT_FOREVER) != 0) {
            break;
        }
        if (size >= (int)sizeof(track_frame_node_t)) {
            track_frame_node_t *node = (track_frame_node_t *)buffer;
            media_track_t *track = find_track_by_frame(mngr, &node->frame);
            if (track != NULL && track->cache_type == ESP_MEDIA_TRACK_CACHE_USER &&
                track->frame_release != NULL && !node->has_track_info) {
                track->frame_release(&node->frame, track->release_ctx);
            }
        }
        esp_gmf_data_queue_release_read(mngr->global_queue);
    }
}

static void finish_read_node(esp_media_track_mngr_t *mngr, media_track_t *track, track_frame_node_t *node)
{
    if (node == NULL) {
        return;
    }
    if (track->cache_type == ESP_MEDIA_TRACK_CACHE_USER && track->frame_release != NULL &&
        !node->has_track_info) {
        track->frame_release(&node->frame, track->release_ctx);
    }
    esp_gmf_data_queue_t *queue = track_queue(mngr, track);
    if (queue != NULL) {
        (void)esp_gmf_data_queue_release_read(queue);
    }
}

/**
 * Return a held read node to its queue, then clear read_node. Clearing last keeps the
 * track busy for abort until the block is consumed, so the abort drain can never see
 * the held block as a pending one.
 */
static void release_held_read_node(esp_media_track_mngr_t *mngr, media_track_t *track, track_frame_node_t *node)
{
    finish_read_node(mngr, track, node);
    track_frame_node_t *expected = node;
    (void)atomic_compare_exchange_strong(&track->read_node, &expected, NULL);
}

static void finish_write_node(esp_media_track_mngr_t *mngr, media_track_t *track, track_frame_node_t *node)
{
    if (node == NULL) {
        return;
    }
    esp_gmf_data_queue_t *queue = track_queue(mngr, track);
    if (queue != NULL) {
        (void)esp_gmf_data_queue_release_write(queue, 0);
    }
    atomic_store(&track->write_owner, NULL);
}

static bool track_has_held_read(const esp_media_track_mngr_t *mngr)
{
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (track_node_load(&mngr->tracks[i].read_node) != NULL) {
            return true;
        }
    }
    return false;
}

/** Track read side is idle: no held frame and no reader between reserve and hold. */
static inline bool track_read_idle(const media_track_t *track)
{
    return track_node_load(&track->read_node) == NULL && !track_read_reserved(track);
}

static bool track_mngr_read_idle(const esp_media_track_mngr_t *mngr)
{
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (!track_read_idle(&mngr->tracks[i])) {
            return false;
        }
    }
    return true;
}

/**
 * Abort must wait while a consumer owns queue data: a held frame, or a reserved reader
 * on a non-empty queue (its acquire_read returns that block right away). A reader blocked
 * on an empty queue does not count: wakeup_tracks() releases it.
 */
static bool track_mngr_reader_busy(esp_media_track_mngr_t *mngr)
{
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        if (track_node_load(&track->read_node) != NULL) {
            return true;
        }
        if (track_read_reserved(track) && queue_have_data(track_queue(mngr, track))) {
            return true;
        }
    }
    return false;
}

/**
 * Live abort only returns write nodes acquired by the calling task. The gmf write lock
 * is a mutex owned by the acquiring task, so a node held by another writer is left to
 * it: its next esp_media_track_write_frame()/release_frame() returns the node, and
 * wakeup_tracks() waits for that.
 */
static void track_mngr_finish_own_write_nodes(esp_media_track_mngr_t *mngr)
{
    void *self = (void *)xTaskGetCurrentTaskHandle();
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        if (track_node_load(&track->write_node) == NULL || atomic_load(&track->write_owner) != self) {
            continue;
        }
        finish_write_node(mngr, track, track_node_take(&track->write_node));
    }
}

/** Drain USER payloads on tracks whose read side is idle (safe vs consumer). */
static void track_mngr_drain_pending_idle(esp_media_track_mngr_t *mngr)
{
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        if (!track_read_idle(track)) {
            continue;
        }
        release_pending_user_frames(mngr, track);
    }
    if (track_mngr_read_idle(mngr)) {
        release_pending_global_user_frames(mngr);
    }
}

static void track_mngr_signal_held_done(esp_media_track_mngr_t *mngr)
{
    if (mngr->abort_eg != NULL) {
        xEventGroupSetBits((EventGroupHandle_t)mngr->abort_eg, TRACK_MNGR_ABORT_HELD_DONE);
    }
}

/**
 * No timeout on purpose: a held block keeps the gmf queue user count raised, so the
 * following wakeup_tracks() would block on it anyway. Abort therefore requires every
 * held frame to be released (documented on esp_media_provider_abort()).
 */
static void track_mngr_wait_held_done(esp_media_track_mngr_t *mngr)
{
    if (mngr->abort_eg == NULL) {
        return;
    }
    int wait_count = 300;
    while (track_mngr_reader_busy(mngr)) {
        /* Short poll avoids lost-wakeup if the bit was set just before wait. */
        xEventGroupWaitBits((EventGroupHandle_t)mngr->abort_eg, TRACK_MNGR_ABORT_HELD_DONE,
                            pdTRUE, pdFALSE, pdMS_TO_TICKS(10));
        if (--wait_count == 0) {
            ESP_LOGW(TAG, "Abort waiting for held frame release, consumer must release it");
            wait_count = 300;
        }
    }
}

void track_mngr_release_user_frames(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL) {
        return;
    }
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        finish_read_node(mngr, track, track_node_take(&track->read_node));
        finish_write_node(mngr, track, track_node_take(&track->write_node));
        release_pending_user_frames(mngr, track);
    }
    release_pending_global_user_frames(mngr);
}

esp_err_t track_mngr_complete_abort(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    track_mngr_finish_own_write_nodes(mngr);
    /* Held read_node is owned by the consumer — wait for release_frame. */
    track_mngr_wait_held_done(mngr);
    /* Read side idle: this is the only drain under abort (consumers never drain). */
    track_mngr_drain_pending_idle(mngr);
    esp_err_t ret = wakeup_tracks(mngr);
    /* Publish DONE only if this abort is still running. clear_abort may have
     * moved the phase back to IDLE while this wait was in progress. */
    uint32_t running = TRACK_MNGR_ABORT_PHASE_RUNNING;
    (void)atomic_compare_exchange_strong(&mngr->abort_phase, &running, TRACK_MNGR_ABORT_PHASE_DONE);
    return ret;
}

bool track_mngr_read_busy(esp_media_track_mngr_t *mngr)
{
    return mngr != NULL && track_mngr_reader_busy(mngr);
}

void track_mngr_reset_data_queue(esp_media_track_mngr_t *mngr)
{
    track_mngr_release_user_frames(mngr);
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        /* Queued updates are dropped with the queue: compare future updates with
         * what the consumer actually has. */
        track->pending_info = track->info;
        if (track->queue != NULL) {
            esp_gmf_data_queue_reset(track->queue);
        }
    }
    if (mngr->global_queue != NULL) {
        esp_gmf_data_queue_reset(mngr->global_queue);
    }
}

static esp_err_t provider_get_track_num(void *ctx, uint16_t *out_num)
{
    const esp_media_track_mngr_t *mngr = (const esp_media_track_mngr_t *)ctx;
    if (mngr == NULL || out_num == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid get track num args mngr:%p out_num:%p",
                mngr, out_num);
    }
    *out_num = mngr->track_num;
    return ESP_OK;
}

static esp_err_t provider_get_track_info(void *ctx, uint16_t index, esp_media_track_info_t *out_info)
{
    esp_media_track_mngr_t *mngr = (esp_media_track_mngr_t *)ctx;
    if (mngr == NULL || out_info == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid get track info args mngr:%p out_info:%p",
                mngr, out_info);
    }
    if (index >= mngr->track_num) {
        RET_FOR(ESP_ERR_NOT_FOUND, "Track index not found index:%u track_num:%u",
                index, mngr->track_num);
    }
    portENTER_CRITICAL(&mngr->info_lock);
    *out_info = mngr->tracks[index].info;
    portEXIT_CRITICAL(&mngr->info_lock);
    return ESP_OK;
}

static esp_err_t provider_set_cb(void *ctx, esp_media_provider_event_cb_t cb, void *event_ctx)
{
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_media_track_mngr_t *mngr = (esp_media_track_mngr_t *)ctx;
    track_mngr_set_event_cb(mngr, cb, event_ctx);
    return ESP_OK;
}

static esp_err_t provider_release_frame(void *ctx, esp_media_frame_t *frame)
{
    if (ctx == NULL || frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_media_track_mngr_t *mngr = (esp_media_track_mngr_t *)ctx;
    media_track_t *track = find_read_track_by_frame(mngr, frame);
    track_frame_node_t *node = (track != NULL) ? track_node_load(&track->read_node) : NULL;
    if (node == NULL) {
        ESP_LOGE(TAG, "Failed to release frame type:%d size:%u track:%p",
                 (int)frame->type, (unsigned)frame->size, (void *)track);
        return ESP_ERR_INVALID_STATE;
    }
    release_held_read_node(mngr, track, node);
    /* Under abort: wake the abort waiter; it drains pending frames itself, so two
     * drains never race on the same queue head. */
    if (track_mngr_aborted(mngr)) {
        track_mngr_signal_held_done(mngr);
    }
    return ESP_OK;
}

/**
 * Called with the read reservation of *io_track held. acquire_read always returns the
 * oldest unconsumed block without consuming it, so the queue must not be touched while
 * another frame from it is still held, and a block we fail to hold must only drop the
 * reader reference (peek_release), never be consumed (release_read).
 */
static esp_err_t acquire_read_node(esp_media_track_mngr_t *mngr, media_track_t **io_track,
                                   track_frame_node_t **out_node, uint32_t timeout_ms)
{
    media_track_t *track = *io_track;
    /* Re-check after reserving: abort either sees the reservation or we see the abort. */
    if (track_mngr_aborted(mngr)) {
        return ESP_ERR_INVALID_STATE;
    }
    bool held = mngr->use_global_cache ? track_has_held_read(mngr) :
                                         (track_node_load(&track->read_node) != NULL);
    if (held) {
        return ESP_ERR_INVALID_STATE;
    }
    void *buffer = NULL;
    int size = 0;
    esp_gmf_data_queue_t *queue = track_queue(mngr, track);
    int qret = ESP_GMF_IO_FAIL;
    if (queue != NULL) {
        qret = esp_gmf_data_queue_acquire_read(queue, &buffer, &size, queue_timeout_ms(timeout_ms));
    }
    if (qret != 0) {
        return io_err_to_esp(qret);
    }
    if (size < (int)sizeof(track_frame_node_t)) {
        esp_gmf_data_queue_release_read(queue);
        return ESP_FAIL;
    }
    track_frame_node_t *node = (track_frame_node_t *)buffer;
    if (mngr->use_global_cache) {
        media_track_t *node_track = find_track_by_frame(mngr, &node->frame);
        if (node_track != NULL) {
            track = node_track;
        } else if (node->frame.type != ESP_MEDIA_TRACK_TYPE_UNKNOWN && !node->has_track_info) {
            esp_gmf_data_queue_release_read(queue);
            return ESP_ERR_NOT_FOUND;
        }
    }
    ESP_LOGD(TAG, "Acquire frame, track:%p %d, read_node:%p", track, (int)track->info.type, node);
    if (!track_node_try_hold(&track->read_node, node)) {
        esp_gmf_data_queue_peek_release(queue);
        return ESP_ERR_INVALID_STATE;
    }
    *io_track = track;
    *out_node = node;
    return ESP_OK;
}

static esp_err_t provider_acquire_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    if (ctx == NULL || out_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_media_track_mngr_t *mngr = (esp_media_track_mngr_t *)ctx;
    if (track_mngr_aborted(mngr)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (mngr->track_num == 0) {
        return timeout_ms == 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_TIMEOUT;
    }
    media_track_t *track = select_read_track(mngr, out_frame);
    if (track == NULL) {
        return timeout_ms == 0 ? ESP_ERR_NOT_FOUND : ESP_ERR_TIMEOUT;
    }
    /* One reader per queue: a concurrent reader, or the abort drain, must never get the
     * block this reader is about to hold. */
    media_track_t *reserved = track;
    if (!track_try_reserve_read(reserved)) {
        return ESP_ERR_INVALID_STATE;
    }
    track_frame_node_t *node = NULL;
    esp_err_t ret = acquire_read_node(mngr, &track, &node, timeout_ms);
    /* Released after the hold so abort always sees either the reservation or read_node. */
    track_release_read_reserve(reserved);
    if (ret != ESP_OK) {
        return ret;
    }
    if (track_mngr_aborted(mngr)) {
        release_held_read_node(mngr, track, node);
        track_mngr_signal_held_done(mngr);
        return ESP_ERR_INVALID_STATE;
    }
    /* TRACK_REMOVED is a notification: the track slot and its info are kept. */
    if (node->has_track_info) {
        if ((node->frame.flags & ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED) != 0) {
            esp_media_track_info_t removed = node->track_info[0];
            release_held_read_node(mngr, track, node);
            track_mngr_emit_event(mngr, ESP_MEDIA_PROVIDER_EVENT_TRACK_REMOVED, &removed);
            return track_mngr_aborted(mngr) ? ESP_ERR_INVALID_STATE : ESP_ERR_NOT_FOUND;
        }
        esp_media_track_info_t updated;
        portENTER_CRITICAL(&mngr->info_lock);
        track->info = node->track_info[0];
        updated = track->info;
        portEXIT_CRITICAL(&mngr->info_lock);
        track_mngr_emit_event(mngr, ESP_MEDIA_PROVIDER_EVENT_TRACK_UPDATED, &updated);
    }
    *out_frame = node->frame;
    if (track_cache_type(mngr, track) == ESP_MEDIA_TRACK_CACHE_INTERNAL && !node->has_track_info) {
        out_frame->data = node_payload(node);
        /* Keep node metadata aligned with the pointer returned to the caller. */
        node->frame.data = out_frame->data;
    }
    return ESP_OK;
}

static esp_err_t provider_read_frame(void *ctx, esp_media_frame_t *out_frame, uint32_t timeout_ms)
{
    if (ctx == NULL || out_frame == NULL || out_frame->data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    void *buffer = out_frame->data;
    size_t buffer_size = out_frame->size;
    esp_err_t ret = provider_acquire_frame(ctx, out_frame, timeout_ms);
    if (ret != ESP_OK) {
        return ret;
    }
    if (out_frame->size > buffer_size) {
        /* Documented: the frame is dropped and out_frame->size reports its size. */
        ESP_LOGW(TAG, "Frame size over read buffer %d > %d", (int)out_frame->size, (int)buffer_size);
        size_t frame_size = out_frame->size;
        provider_release_frame(ctx, out_frame);
        out_frame->data = buffer;
        out_frame->size = frame_size;
        return ESP_ERR_INVALID_SIZE;
    }
    if (out_frame->size > 0 && out_frame->data != NULL) {
        memcpy(buffer, out_frame->data, out_frame->size);
    }
    size_t actual_size = out_frame->size;
    ret = provider_release_frame(ctx, out_frame);
    if (ret != ESP_OK) {
        return ret;
    }
    out_frame->data = buffer;
    out_frame->size = actual_size;
    return ESP_OK;
}

static esp_err_t provider_abort(void *ctx)
{
    if (ctx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_media_track_mngr_t *mngr = (esp_media_track_mngr_t *)ctx;
    if (!track_mngr_try_abort(mngr)) {
        return ESP_OK;
    }
    return track_mngr_complete_abort(mngr);
}

esp_err_t esp_media_track_mngr_create(const esp_media_track_mngr_cfg_t *cfg, esp_media_track_mngr_t **out_mngr)
{
    if (cfg == NULL || cfg->max_track_num == 0 || out_mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid args cfg:%p out_mngr:%p",
                cfg, out_mngr);
    }
    esp_media_track_mngr_t *mngr = calloc(1, sizeof(esp_media_track_mngr_t));
    if (mngr == NULL) {
        RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate track mngr");
    }
    mngr->tracks = calloc(cfg->max_track_num, sizeof(*mngr->tracks));
    if (mngr->tracks == NULL) {
        free(mngr);
        RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate tracks max:%u", cfg->max_track_num);
    }

    mngr->max_track_num = cfg->max_track_num;
    mngr->use_global_cache = cfg->use_global_cache;
    mngr->global_cache_size = global_queue_size(cfg->global_cache.cache_size);
    portMUX_INITIALIZE(&mngr->info_lock);
    mngr->abort_eg = xEventGroupCreate();
    if (mngr->abort_eg == NULL) {
        free(mngr->tracks);
        free(mngr);
        RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate abort event group");
    }
    if (mngr->use_global_cache) {
        mngr->global_queue = esp_gmf_data_queue_create((int)mngr->global_cache_size);
        if (mngr->global_queue == NULL) {
            size_t global_cache_size = mngr->global_cache_size;
            vEventGroupDelete((EventGroupHandle_t)mngr->abort_eg);
            free(mngr->tracks);
            free(mngr);
            RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate global queue size:%u",
                    (unsigned)global_cache_size);
        }
    }

    *out_mngr = mngr;
    return ESP_OK;
}

esp_err_t esp_media_track_mngr_destroy(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid args mngr:%p", mngr);
    }
    RET_CHK(esp_media_track_mngr_reset(mngr), "Failed to reset provider before destroy");
    if (mngr->global_queue != NULL) {
        esp_gmf_data_queue_wakeup(mngr->global_queue);
        esp_gmf_data_queue_destroy(mngr->global_queue);
        mngr->global_queue = NULL;
    }
    if (mngr->abort_eg != NULL) {
        vEventGroupDelete((EventGroupHandle_t)mngr->abort_eg);
        mngr->abort_eg = NULL;
    }
    if (mngr->tracks != NULL) {
        free(mngr->tracks);
        mngr->tracks = NULL;
    }
    free(mngr);
    return ESP_OK;
}

static void quiesce_track_queues(esp_media_track_mngr_t *mngr)
{
    /* Queues are destroyed below, so quiesce every task that may use them first: the
     * abort flag makes new reads/writes fail fast, complete_abort waits for held frames,
     * drains USER payloads and wakes blocked readers/writers (it returns once no task is
     * inside a queue). An abort already in progress must finish before those queues go. */
    if (track_mngr_try_abort(mngr)) {
        (void)track_mngr_complete_abort(mngr);
    } else {
        while (atomic_load(&mngr->abort_phase) == TRACK_MNGR_ABORT_PHASE_RUNNING) {
            vTaskDelay(1);
        }
    }
    /* A reserved reader either left the woken queue or sees the abort flag right away. */
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        while (track_read_reserved(&mngr->tracks[i])) {
            vTaskDelay(1);
        }
    }
}

esp_err_t esp_media_track_mngr_reset(esp_media_track_mngr_t *mngr)
{
    if (mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid args mngr:%p", mngr);
    }
    if (track_mngr_aborted(mngr)) {
        quiesce_track_queues(mngr);
    }
    track_mngr_release_user_frames(mngr);
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        if (track->queue != NULL) {
            esp_gmf_data_queue_wakeup(track->queue);
            esp_gmf_data_queue_destroy(track->queue);
        }
        memset(track, 0, sizeof(*track));
    }
    mngr->track_num = 0;
    if (mngr->global_queue != NULL) {
        esp_gmf_data_queue_wakeup(mngr->global_queue);
        esp_gmf_data_queue_reset(mngr->global_queue);
    }
    track_mngr_set_aborted(mngr, false);
    return ESP_OK;
}

static void track_mngr_destroy_track_queues(esp_media_track_mngr_t *mngr)
{
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        media_track_t *track = &mngr->tracks[i];
        if (track->queue != NULL) {
            esp_gmf_data_queue_destroy(track->queue);
            track->queue = NULL;
        }
    }
}

static inline void track_mngr_destroy_global_queue(esp_media_track_mngr_t *mngr)
{
    if (mngr->global_queue != NULL) {
        esp_gmf_data_queue_destroy(mngr->global_queue);
        mngr->global_queue = NULL;
    }
}

static inline esp_err_t track_mngr_fail_queue_alloc(esp_media_track_mngr_t *mngr, const char *msg)
{
    track_mngr_set_aborted(mngr, true);
    wakeup_tracks(mngr);
    RET_FOR(ESP_ERR_NO_MEM, "%s", msg);
}

esp_err_t esp_media_track_mngr_set_global_cache(esp_media_track_mngr_t *mngr, bool enable, size_t cache_size)
{
    if (mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid args mngr:%p", mngr);
    }

    size_t new_cache_size = global_queue_size(cache_size);
    bool mode_change = (mngr->use_global_cache != enable);
    bool size_change = enable && mngr->use_global_cache && (mngr->global_cache_size != new_cache_size);

    bool queues_missing = false;
    if (mngr->use_global_cache) {
        queues_missing = (mngr->global_queue == NULL);
    } else {
        for (uint16_t i = 0; i < mngr->track_num; i++) {
            if (mngr->tracks[i].cache_size > 0 && mngr->tracks[i].queue == NULL) {
                queues_missing = true;
                break;
            }
        }
    }
    /* Unchanged mode with live queues: clear a finished abort. A missing queue means a
     * previous rebuild failed after destroying the old one, so fall through and recreate. */
    if (!mode_change && !size_change && !queues_missing) {
        return esp_media_track_clear_abort(mngr);
    }

    quiesce_track_queues(mngr);
    /* Drop stale nodes and clear the queue quit state before reuse. */
    track_mngr_reset_data_queue(mngr);

    /* Destroy before recreate to avoid peak usage of two large caches at once. */
    if (enable) {
        track_mngr_destroy_track_queues(mngr);
        track_mngr_destroy_global_queue(mngr);
        mngr->global_cache_size = new_cache_size;
        mngr->use_global_cache = true;
        mngr->global_queue = esp_gmf_data_queue_create((int)new_cache_size);
        if (mngr->global_queue == NULL) {
            return track_mngr_fail_queue_alloc(mngr, "Failed to allocate global queue");
        }
    } else {
        track_mngr_destroy_global_queue(mngr);
        mngr->use_global_cache = false;
        for (uint16_t i = 0; i < mngr->track_num; i++) {
            media_track_t *track = &mngr->tracks[i];
            if (track->queue == NULL && track->cache_size > 0) {
                track->queue = esp_gmf_data_queue_create((int)track->cache_size);
                if (track->queue == NULL) {
                    return track_mngr_fail_queue_alloc(mngr, "Failed to allocate track queue");
                }
            }
        }
    }
    /* Rebuilt queues are empty and idle: resume normal operation. */
    track_mngr_set_aborted(mngr, false);
    return ESP_OK;
}

static esp_err_t check_track_cfg(const esp_media_track_mngr_t *mngr, const esp_media_track_mngr_track_cfg_t *cfg)
{
    const esp_media_track_mngr_cache_cfg_t *cache_cfg = &cfg->cache_cfg;
    if (cache_cfg->cache_type != ESP_MEDIA_TRACK_CACHE_INTERNAL &&
        cache_cfg->cache_type != ESP_MEDIA_TRACK_CACHE_USER) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid track cache type:%d", (int)cache_cfg->cache_type);
    }
    if (cache_cfg->cache_type == ESP_MEDIA_TRACK_CACHE_INTERNAL) {
        uint16_t size_align = cache_cfg->track_cache.size_align;
        if ((size_align & (size_align - 1)) != 0) {
            RET_FOR(ESP_ERR_INVALID_ARG, "Track size_align must be a power of two size_align:%u",
                    (unsigned)size_align);
        }
    }
    /* Writers and readers select tracks by (type, id): a duplicate would be unreachable. */
    for (uint16_t i = 0; i < mngr->track_num; i++) {
        if (mngr->tracks[i].info.type == cfg->info.type && mngr->tracks[i].info.id == cfg->info.id) {
            RET_FOR(ESP_ERR_INVALID_ARG, "Duplicate track type:%d id:%u",
                    (int)cfg->info.type, (unsigned)cfg->info.id);
        }
    }
    return ESP_OK;
}

esp_err_t esp_media_track_mngr_add_track(esp_media_track_mngr_t *mngr, const esp_media_track_mngr_track_cfg_t *cfg)
{
    if (mngr == NULL || cfg == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid add track args mngr:%p cfg:%p", mngr, cfg);
    }
    RET_CHK(check_track_cfg(mngr, cfg), "Invalid track config");
    if (mngr->track_num >= mngr->max_track_num) {
        RET_FOR(ESP_ERR_NO_MEM, "Track limit reached track_num:%u max:%u",
                mngr->track_num, mngr->max_track_num);
    }

    media_track_t *track = &mngr->tracks[mngr->track_num];
    track->cache_size = track_queue_size(mngr, &cfg->cache_cfg);
    if (mngr->use_global_cache) {
        if (mngr->global_queue == NULL) {
            mngr->global_queue = esp_gmf_data_queue_create((int)mngr->global_cache_size);
            if (mngr->global_queue == NULL) {
                RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate global queue size:%u",
                        (unsigned)mngr->global_cache_size);
            }
        }
    } else {
        track->queue = esp_gmf_data_queue_create((int)track->cache_size);
        if (track->queue == NULL) {
            RET_FOR(ESP_ERR_NO_MEM, "Failed to allocate track queue index:%u",
                    mngr->track_num);
        }
    }
    track->info = cfg->info;
    track->pending_info = cfg->info;
    track->cache_type = cfg->cache_cfg.cache_type;
    if (track->cache_type == ESP_MEDIA_TRACK_CACHE_USER) {
        track->addr_align = sizeof(void *);
        track->frame_release = cfg->cache_cfg.user_queue.frame_release;
        track->release_ctx = cfg->cache_cfg.user_queue.release_ctx;
    } else {
        track->addr_align = normalize_align_size(cfg->cache_cfg.track_cache.addr_align);
        track->size_align = cfg->cache_cfg.track_cache.size_align;
    }
    mngr->track_num++;
    track_mngr_emit_event(mngr, ESP_MEDIA_PROVIDER_EVENT_TRACK_ADDED, &cfg->info);
    return ESP_OK;
}

esp_err_t esp_media_track_mngr_update_track(esp_media_track_mngr_t *mngr, uint16_t index,
                                            const esp_media_track_info_t *info)
{
    if (mngr == NULL || info == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid args mngr:%p info:%p",
                mngr, info);
    }
    if (index >= mngr->track_num) {
        RET_FOR(ESP_ERR_NOT_FOUND, "Track index not found index:%u track_num:%u",
                index, mngr->track_num);
    }
    if (track_mngr_aborted(mngr)) {
        RET_FOR(ESP_ERR_INVALID_STATE, "Track mngr aborted mngr:%p", mngr);
    }
    media_track_t *track = &mngr->tracks[index];
    /* Compare with the last queued info: track->info only changes when the consumer
     * reaches the update frame, and is written by the consumer task. */
    if (track_info_same(&track->pending_info, info)) {
        return ESP_OK;
    }
    esp_gmf_data_queue_t *queue = track_queue(mngr, track);
    if (queue == NULL) {
        RET_FOR(ESP_ERR_NO_MEM, "Track queue unavailable index:%u", index);
    }
    int size = sizeof(track_frame_node_t) + sizeof(esp_media_track_info_t);
    int ret = ESP_OK;
    track_frame_node_t *node = acquire_frame_node(queue, size, ESP_GMF_DATA_QUEUE_WAIT_FOREVER, &ret);
    if (node == NULL) {
        RET_FOR(ret, "Failed to queue track update index:%u", index);
    }
    memset(node, 0, size);
    node->frame.track_id = track->pending_info.id;
    node->frame.type = info->type;
    node->frame.flags = ESP_MEDIA_FRAME_FLAG_TRACK_CHANGED;
    node->has_track_info = true;
    node->track_info[0] = *info;
    node->alloc_size = size;
    if (esp_gmf_data_queue_release_write(queue, size) != 0) {
        RET_FOR(ESP_FAIL, "Failed to commit track update index:%u", index);
    }
    track->pending_info = *info;
    return ESP_OK;
}

esp_err_t esp_media_track_mngr_remove_track(esp_media_track_mngr_t *mngr, uint16_t index)
{
    if (mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid remove track args mngr:%p", mngr);
    }
    if (index >= mngr->track_num) {
        RET_FOR(ESP_ERR_NOT_FOUND, "Track index not found index:%u track_num:%u",
                index, mngr->track_num);
    }
    if (track_mngr_aborted(mngr)) {
        RET_FOR(ESP_ERR_INVALID_STATE, "Track mngr aborted mngr:%p", mngr);
    }
    media_track_t *track = &mngr->tracks[index];
    esp_gmf_data_queue_t *queue = track_queue(mngr, track);
    if (queue == NULL) {
        RET_FOR(ESP_ERR_NO_MEM, "Track queue unavailable index:%u", index);
    }
    int size = sizeof(track_frame_node_t) + sizeof(esp_media_track_info_t);
    int ret = ESP_OK;
    track_frame_node_t *node = acquire_frame_node(queue, size, ESP_GMF_DATA_QUEUE_WAIT_FOREVER, &ret);
    if (node == NULL) {
        RET_FOR(ret, "Failed to queue track removal index:%u", index);
    }
    memset(node, 0, size);
    node->frame.track_id = track->pending_info.id;
    node->frame.type = track->pending_info.type;
    node->frame.flags = ESP_MEDIA_FRAME_FLAG_TRACK_REMOVED;
    node->has_track_info = true;
    node->track_info[0] = track->pending_info;
    node->alloc_size = size;
    if (esp_gmf_data_queue_release_write(queue, size) != 0) {
        RET_FOR(ESP_FAIL, "Failed to commit track removal index:%u", index);
    }
    return ESP_OK;
}

esp_err_t esp_media_track_mngr_get_provider(esp_media_track_mngr_t *mngr, esp_media_provider_t *provider)
{
    if (provider == NULL || mngr == NULL) {
        RET_FOR(ESP_ERR_INVALID_ARG, "Invalid get provider args mngr:%p provider:%p",
                mngr, provider);
    }
    static const esp_media_provider_ops_t s_provider_ops = {
        .get_track_num = provider_get_track_num,
        .get_track_info = provider_get_track_info,
        .set_event_cb = provider_set_cb,
        .acquire_frame = provider_acquire_frame,
        .read_frame = provider_read_frame,
        .release_frame = provider_release_frame,
        .abort = provider_abort,
    };
    provider->ops = &s_provider_ops;
    provider->ctx = mngr;
    return ESP_OK;
}
