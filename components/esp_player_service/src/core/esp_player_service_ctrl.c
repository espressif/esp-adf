/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"

#include "esp_player.h"
#include "esp_player_advance.h"

#include "esp_player_service_playback.h"
#include "esp_player_service_priv.h"
#include "player_out.h"

static const char *TAG = "PLAYER_SERVICE_CTRL";

static esp_err_t set_url_locked(esp_player_service_t *service, player_stream_slot_t *slot,
                                esp_media_stream_id_t stream, const char *url)
{
    esp_err_t ret = ESP_OK;
    if (slot->stop_task) {
        ESP_LOGE(TAG, "Set URL failed: stream %u is stopping", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    if (ps_slot_linked(slot)) {
        /* The provider bridge owns a linked stream and would switch it back to
           its feed URL on the next frame; unlink first, as for write_frame. */
        ESP_LOGE(TAG, "Set URL failed: stream %u is linked to a provider", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    player_source_kind_t old_source_kind = slot->mix.source_kind;
    slot->mix.source_kind = PS_SRC_URL;
    if (ps_validate_preempt_source(slot) != ESP_OK) {
        ESP_LOGE(TAG, "Invalid preempt policy for URL on stream %u", (unsigned)stream);
        slot->mix.source_kind = old_source_kind;
        return ESP_ERR_INVALID_ARG;
    }
    ret = ps_ensure_player(service, slot, stream);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create player for stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
        slot->mix.source_kind = old_source_kind;
        return ret;
    }
    char *dup = strdup(url);
    if (dup == NULL) {
        ESP_LOGE(TAG, "Failed to duplicate URL on stream %u", (unsigned)stream);
        slot->mix.source_kind = old_source_kind;
        return ESP_ERR_NO_MEM;
    }
    /* esp_player only takes a URL while idle, so a new URL on a running stream
       stops the current input first ("a new URL resets the stream state"). */
    esp_player_state_t st = ps_slot_get_play_state(slot);
    if (st == ESP_PLAYER_STATE_PREPARING ||
        st == ESP_PLAYER_STATE_PLAYING ||
        st == ESP_PLAYER_STATE_PAUSED) {
        ps_slot_cancel_auto_advance(slot);
        ret = ps_player_err_to_esp(esp_player_stop(slot->player));
        ps_slot_cancel_auto_advance(slot);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to stop stream %u before new URL: %s",
                     (unsigned)stream, esp_err_to_name(ret));
            free(dup);
            slot->mix.source_kind = old_source_kind;
            return ret;
        }
        /* Same bookkeeping as esp_player_service_stop(): any feed session is over. */
        slot->feed_session = false;
        slot->feed_decl_reset = true;
        ps_slot_reset_pause(slot);
    }
    /* URL uses the extractor: restore output A/V mask so a previous audio-only
       feed does not leave MASK_AUDIO for the next movie. */
    ret = ps_apply_player_av_mask(slot, ps_stream_av_mask(slot));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to restore av_mask on stream %u: %s",
                 (unsigned)stream, esp_err_to_name(ret));
        free(dup);
        slot->mix.source_kind = old_source_kind;
        return ret;
    }
    ret = ps_player_err_to_esp(esp_player_set_url(slot->player, url));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set URL on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
        free(dup);
        slot->mix.source_kind = old_source_kind;
        return ret;
    }
    ps_slot_cancel_auto_advance(slot);
    slot->feed_eos_mask = 0;
    ps_slot_reset_pause(slot);
    memset(&slot->sample_info, 0, sizeof(slot->sample_info));
    free(slot->url);
    slot->url = dup;
    return ESP_OK;
}

esp_err_t esp_player_service_set_url(esp_player_service_t *service,
                                     esp_media_stream_id_t stream,
                                     const char *url)
{
    if (service == NULL || url == NULL) {
        ESP_LOGE(TAG, "Set URL failed: service or url is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Set URL failed: invalid stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    esp_err_t ret = set_url_locked(service, slot, stream, url);
    ps_slot_unlock(slot);
    return ret;
}

esp_err_t esp_player_service_play(esp_player_service_t *service,
                                  esp_media_stream_id_t stream)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Play failed: service is NULL or stream %u is invalid", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->stop_task) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Play failed: stream %u is stopping", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    if (ps_slot_linked(slot)) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Play failed: stream %u is driven by its provider bridge", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    if (slot->player == NULL || slot->url == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Play failed: no player or URL on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    ps_slot_cancel_auto_advance(slot);
    ps_slot_reset_pause(slot);
    (void)ps_apply_stream_volume(slot, slot->volume, slot->muted);
    esp_err_t ret = ps_player_err_to_esp(esp_player_run(slot->player));
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Play failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_pause(esp_player_service_t *service,
                                   esp_media_stream_id_t stream)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Pause failed: service is NULL or stream %u is invalid", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Pause failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    if (slot->mix.preempted && slot->mix.preempt_paused &&
        ps_slot_get_play_state(slot) == ESP_PLAYER_STATE_PAUSED) {
        /* Held paused by an EXCLUSIVE stream: record the caller's pause so that
           arbitration keeps it paused when that stream ends. The state test
           bounds the flag so a non-paused stream is never reported paused. */
        slot->mix.user_paused = true;
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_pause(slot->player));
    if (ret == ESP_OK) {
        slot->mix.user_paused = true;
    }
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Pause failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_resume(esp_player_service_t *service,
                                    esp_media_stream_id_t stream)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Resume failed: service is NULL or stream %u is invalid", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Resume failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    if (slot->mix.preempted && slot->mix.preempt_paused &&
        ps_slot_get_play_state(slot) == ESP_PLAYER_STATE_PAUSED) {
        /* An EXCLUSIVE stream still holds the floor: record the intent only;
           arbitration resumes this stream once that stream ends. */
        slot->mix.user_paused = false;
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_resume(slot->player));
    if (ret == ESP_OK) {
        slot->mix.user_paused = false;
        slot->mix.preempt_paused = false;
    }
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Resume failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_stop(esp_player_service_t *service,
                                  esp_media_stream_id_t stream)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Stop failed: service is NULL or stream %u is invalid", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Stop failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    ps_slot_cancel_auto_advance(slot);
    esp_err_t ret = ps_player_err_to_esp(esp_player_stop(slot->player));
    /* Again after the stop: a FINISHED raised while it was in flight must not
       restart the stream behind the caller's back. */
    ps_slot_cancel_auto_advance(slot);
    if (ret != ESP_OK) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Stop failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
        return ret;
    }
    /* Forget the input kind so the next set_url / set_track can pick a
       different path. PAUSE vs DROP is re-checked against the new kind. A
       linked stream keeps LINK: its bridge restarts it with the next frame. */
    if (!ps_slot_linked(slot)) {
        slot->mix.source_kind = PS_SRC_NONE;
    }
    (void)ps_apply_stream_volume(slot, slot->volume, slot->muted);
    ps_slot_reset_pause(slot);
    slot->feed_session = false;
    slot->feed_eos_mask = 0;
    slot->feed_decl_reset = true;
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_seek(esp_player_service_t *service,
                                  esp_media_stream_id_t stream,
                                  uint64_t time_ms)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Seek failed: service is NULL or stream %u is invalid", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Seek failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_seek(slot->player, time_ms));
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Seek failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_set_speed(esp_player_service_t *service,
                                       esp_media_stream_id_t stream,
                                       float speed)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    /* isfinite() also rejects NaN, for which every comparison is false. */
    if (slot == NULL || !isfinite(speed) || speed <= 0.0f || speed > ESP_PLAYER_SERVICE_SPEED_MAX) {
        ESP_LOGE(TAG, "Set speed failed: invalid stream %u or speed", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Set speed failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_set_speed(slot->player, speed));
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Set speed failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_get_track_num(esp_player_service_t *service,
                                           esp_media_stream_id_t stream,
                                           esp_player_track_type_t type,
                                           uint16_t *out_num)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    ESP_RETURN_ON_FALSE(slot && out_num && type < ESP_PLAYER_TRACK_TYPE_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid track arguments");
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    ESP_RETURN_ON_FALSE(player, ESP_ERR_INVALID_STATE, TAG, "No player on stream %u", (unsigned)stream);
    esp_err_t ret = ps_player_err_to_esp(esp_player_get_track_num(player, type, out_num));
    ps_slot_release_player(slot);
    return ret;
}

esp_err_t esp_player_service_get_track_info(esp_player_service_t *service,
                                            esp_media_stream_id_t stream,
                                            esp_player_track_type_t type,
                                            uint16_t track_idx,
                                            esp_player_track_info_t *out_info)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    ESP_RETURN_ON_FALSE(slot && out_info && type < ESP_PLAYER_TRACK_TYPE_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid track arguments");
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    ESP_RETURN_ON_FALSE(player, ESP_ERR_INVALID_STATE, TAG, "No player on stream %u", (unsigned)stream);
    esp_err_t ret = ps_player_err_to_esp(esp_player_get_track_info(player, type, track_idx, out_info));
    ps_slot_release_player(slot);
    return ret;
}

esp_err_t esp_player_service_enable_track(esp_player_service_t *service,
                                          esp_media_stream_id_t stream,
                                          esp_player_track_type_t type,
                                          uint16_t track_idx,
                                          bool enable)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    ESP_RETURN_ON_FALSE(slot && type < ESP_PLAYER_TRACK_TYPE_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "Invalid track arguments");
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    ESP_RETURN_ON_FALSE(player, ESP_ERR_INVALID_STATE, TAG, "No player on stream %u", (unsigned)stream);
    esp_err_t ret = ps_player_err_to_esp(esp_player_enable_track(player, type, track_idx, enable));
    ps_slot_release_player(slot);
    return ret;
}

esp_err_t esp_player_service_get_duration(esp_player_service_t *service,
                                          esp_media_stream_id_t stream,
                                          uint64_t *out_duration)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL || out_duration == NULL) {
        ESP_LOGE(TAG, "Get duration failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    if (player == NULL) {
        ESP_LOGE(TAG, "Get duration failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_get_duration(player, out_duration));
    ps_slot_release_player(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get duration failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_get_position(esp_player_service_t *service,
                                          esp_media_stream_id_t stream,
                                          uint64_t *out_position)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL || out_position == NULL) {
        ESP_LOGE(TAG, "Get position failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    if (player == NULL) {
        ESP_LOGE(TAG, "Get position failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_get_play_time(player, out_position));
    ps_slot_release_player(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get position failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_get_state(esp_player_service_t *service,
                                       esp_media_stream_id_t stream,
                                       esp_player_state_t *out_state)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL || out_state == NULL) {
        ESP_LOGE(TAG, "Get state failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    *out_state = ps_slot_get_play_state(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_enable_id3_parse(esp_player_service_t *service, esp_media_stream_id_t stream, bool enable)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Enable ID3 parse failed: invalid stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    ps_slot_lock(slot);
    bool old_enable = slot->id3_parse_enable;
    slot->id3_parse_enable = enable;
    if (slot->player == NULL) {
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_enable_id3_parse(slot->player, enable));
    if (ret != ESP_OK) {
        slot->id3_parse_enable = old_enable;
        ESP_LOGE(TAG, "Enable ID3 parse failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    ps_slot_unlock(slot);
    return ret;
}

esp_err_t esp_player_service_get_id3_info(esp_player_service_t *service, esp_media_stream_id_t stream,
                                          const esp_extractor_id3_info_t **out_info)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL || out_info == NULL) {
        ESP_LOGE(TAG, "Get ID3 info failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    esp_player_handle_t player = ps_slot_acquire_player(slot);
    if (player == NULL) {
        ESP_LOGE(TAG, "Get ID3 info failed: no player on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_get_id3_info(player, out_info));
    ps_slot_release_player(slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get ID3 info failed on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_set_buffer_config(esp_player_service_t *service,
                                               esp_media_stream_id_t stream,
                                               const esp_player_buffer_config_t *config)
{
    if (service == NULL || stream >= service->max_stream_num) {
        ESP_LOGE(TAG, "Set buffer config failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = &service->streams[stream];
    ps_slot_lock(slot);
    if (config == NULL) {
        memset(&slot->buffer_cfg, 0, sizeof(slot->buffer_cfg));
        slot->buffer_cfg_set = false;
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_player_buffer_config_t old_cfg = slot->buffer_cfg;
    bool old_set = slot->buffer_cfg_set;
    slot->buffer_cfg = *config;
    slot->buffer_cfg_set = true;
    if (slot->player == NULL || !ps_has_video_out(slot)) {
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_set_buffer_config(slot->player, config));
    if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED) {
        slot->buffer_cfg = old_cfg;
        slot->buffer_cfg_set = old_set;
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Failed to set buffer config on stream %u: %s",
                 (unsigned)stream, esp_err_to_name(ret));
        return ret;
    }
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_set_sync_mode(esp_player_service_t *service,
                                           esp_media_stream_id_t stream,
                                           esp_player_sync_mode_t sync_mode)
{
    if (service == NULL || stream >= service->max_stream_num ||
        sync_mode >= ESP_PLAYER_SYNC_MODE_MAX) {
        ESP_LOGE(TAG, "Set sync mode failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = &service->streams[stream];
    ps_slot_lock(slot);
    esp_player_sync_mode_t old_mode = slot->sync_mode;
    slot->sync_mode = sync_mode;
    if (slot->player == NULL || !ps_has_video_out(slot)) {
        ps_slot_unlock(slot);
        return ESP_OK;
    }
    esp_err_t ret = ps_player_err_to_esp(esp_player_set_sync_mode(slot->player, sync_mode));
    if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED && ret != ESP_ERR_INVALID_STATE) {
        slot->sync_mode = old_mode;
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Failed to set sync mode on stream %u: %s",
                 (unsigned)stream, esp_err_to_name(ret));
        return ret;
    }
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_set_event_cb(esp_player_service_t *service,
                                          esp_player_service_event_cb_t cb,
                                          void *ctx)
{
    if (service == NULL) {
        ESP_LOGE(TAG, "Set event callback failed: service is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&service->event_lock);
    service->event_cb = cb;
    service->event_ctx = ctx;
    portEXIT_CRITICAL(&service->event_lock);
    return ESP_OK;
}

esp_err_t esp_player_service_set_volume(esp_player_service_t *service,
                                        esp_media_stream_id_t stream,
                                        uint8_t volume)
{
    if (service == NULL || volume > 100 || stream >= service->max_stream_num) {
        ESP_LOGE(TAG, "Set volume failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    if (service->pool == NULL) {
        ESP_LOGE(TAG, "Set volume failed: no GMF pool on stream %u", (unsigned)stream);
        return ESP_ERR_NOT_SUPPORTED;
    }
    player_stream_slot_t *slot = &service->streams[stream];
    ps_slot_lock(slot);
    esp_err_t ret = ps_apply_stream_volume(slot, volume, slot->muted);
    if (ret == ESP_OK) {
        slot->volume = volume;
    }
    ps_slot_unlock(slot);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to apply volume on stream %u: %s", (unsigned)stream, esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_player_service_get_volume(esp_player_service_t *service,
                                        esp_media_stream_id_t stream,
                                        uint8_t *out_volume)
{
    if (service == NULL || out_volume == NULL || stream >= service->max_stream_num) {
        ESP_LOGE(TAG, "Get volume failed: invalid argument on stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = &service->streams[stream];
    ps_slot_lock(slot);
    *out_volume = slot->volume;
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_set_mute(esp_player_service_t *service, esp_media_stream_id_t stream, bool mute)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    ESP_RETURN_ON_FALSE(slot, ESP_ERR_INVALID_ARG, TAG, "Invalid mute stream");
    ESP_RETURN_ON_FALSE(service->pool, ESP_ERR_NOT_SUPPORTED, TAG, "Missing GMF pool");
    ps_slot_lock(slot);
    esp_err_t ret = ps_apply_stream_volume(slot, slot->volume, mute);
    if (ret == ESP_OK) {
        slot->muted = mute;
    }
    ps_slot_unlock(slot);
    return ret;
}

esp_err_t esp_player_service_get_mute(esp_player_service_t *service, esp_media_stream_id_t stream, bool *out_mute)
{
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    ESP_RETURN_ON_FALSE(slot && out_mute, ESP_ERR_INVALID_ARG, TAG, "Invalid mute query");
    ps_slot_lock(slot);
    *out_mute = slot->muted;
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_set_output_volume(esp_player_service_t *service, uint8_t volume)
{
    if (service == NULL || volume > 100) {
        ESP_LOGE(TAG, "Set output volume failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *guard = (service->streams != NULL && service->max_stream_num > 0)
                                      ? &service->streams[0]
                                      : NULL;
    ps_slot_lock(guard);
    if (service->out != NULL) {
        esp_err_t ret = player_out_set_device_volume(service->out, volume);
        if (ret != ESP_OK) {
            ps_slot_unlock(guard);
            /* Keep the cached value equal to what is actually applied. */
            ESP_LOGE(TAG, "Set output volume failed: %s", esp_err_to_name(ret));
            return ret;
        }
    }
    /* Without an output yet, the value is applied when apply_setup opens it. */
    service->output_volume = volume;
    ps_slot_unlock(guard);
    return ESP_OK;
}

esp_err_t esp_player_service_get_output_volume(esp_player_service_t *service, uint8_t *out_volume)
{
    if (service == NULL || out_volume == NULL) {
        ESP_LOGE(TAG, "Get output volume failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    *out_volume = service->output_volume;
    return ESP_OK;
}
