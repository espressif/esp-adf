/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <math.h>

#include "esp_log.h"

#include "esp_player.h"

#include "esp_player_service_playback.h"
#include "esp_player_service_priv.h"
#include "player_out.h"

static const char *TAG = "PLAYER_SERVICE_MIX";

/* Preparing/playing/paused hold the floor; finished/stopped/error/idle release it. */
static bool slot_holds_floor(const player_stream_slot_t *slot)
{
    if (!slot->mix.cfg_set) {
        return false;
    }
    esp_player_state_t st = ps_slot_get_play_state(slot);
    return st == ESP_PLAYER_STATE_PLAYING ||
           st == ESP_PLAYER_STATE_PREPARING ||
           st == ESP_PLAYER_STATE_PAUSED;
}

static void apply_slot_fade(player_stream_slot_t *slot, uint8_t stream, bool foreground)
{
    if (!slot->mix.cfg_set || slot->audio_slot == NULL) {
        return;
    }
    int8_t want = foreground ? 1 : 0;
    if (slot->mix.fade_state == want) {
        return;
    }
    if (player_out_slot_set_fade(slot->service->out, stream, foreground) == ESP_OK) {
        slot->mix.fade_state = want;
        return;
    }
    ESP_LOGW(TAG, "Failed to set fade on stream %u (foreground=%d)", (unsigned)stream, (int)foreground);
}

static esp_err_t validate_preempt_policy(esp_player_on_preempt_t on_preempt,
                                         player_source_kind_t source_kind)
{
    if (source_kind == PS_SRC_NONE) {
        return ESP_OK;  /* not enough facts yet */
    }
    bool realtime = (source_kind == PS_SRC_FEED || source_kind == PS_SRC_LINK);
    if (on_preempt == ESP_PLAYER_ON_PREEMPT_PAUSE && realtime) {
        return ESP_ERR_INVALID_ARG;
    }
    if (on_preempt == ESP_PLAYER_ON_PREEMPT_DROP && source_kind == PS_SRC_URL) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

/* Mixer gain is fixed once running; program while idle. Idempotent. */
void ps_apply_pending_mix_gains(esp_player_service_t *service)
{
    if (service == NULL || !player_out_audio_is_open(service->out) || service->streams == NULL) {
        return;
    }
    for (uint8_t i = 0; i < service->max_stream_num; i++) {
        player_stream_slot_t *slot = &service->streams[i];
        if (!slot->mix.cfg_set || slot->mix.gain_applied) {
            continue;
        }
        if (player_out_slot_set_gain(service->out, i, &slot->mix.gain) == ESP_OK) {
            slot->mix.gain_applied = true;
        } else {
            ESP_LOGW(TAG, "Failed to apply mixer gain on stream %u", (unsigned)i);
        }
    }
}

/* Apply fade/pause/resume/DROP for floor-holding slots. Runs on the defer task. */
void ps_arbitrate_preemption(esp_player_service_t *service)
{
    if (service == NULL || service->streams == NULL) {
        return;
    }
    for (uint8_t i = 0; i < service->max_stream_num; i++) {
        player_stream_slot_t *l = &service->streams[i];
        /* Hold the victim's transport lock so a user stop / play cannot land
           between the state check and the pause / resume / stop below. Only
           one slot lock is held at a time; other slots are only read. */
        ps_slot_lock(l);
        bool holds = slot_holds_floor(l);
        if (!holds && !l->mix.preempt_dropped) {
            /* Off floor: clear any preemption we imposed. */
            l->mix.preempted = false;
            l->mix.preempt_paused = false;
            l->mix.user_paused = false;
            ps_slot_unlock(l);
            continue;
        }
        /* Higher EXCLUSIVE -> suppressed; any higher -> ducked; else foreground. */
        bool has_higher = false;
        bool has_higher_exclusive = false;
        for (uint8_t j = 0; j < service->max_stream_num; j++) {
            if (j == i) {
                continue;
            }
            player_stream_slot_t *h = &service->streams[j];
            if (!slot_holds_floor(h) || h->mix.priority <= l->mix.priority) {
                continue;
            }
            has_higher = true;
            if (h->mix.preempt_mode == ESP_PLAYER_PREEMPT_EXCLUSIVE) {
                has_higher_exclusive = true;
                break;
            }
        }
        player_mix_state_t want = has_higher_exclusive ? PS_MIX_SUPPRESSED
                                  : has_higher         ? PS_MIX_DUCKED
                                                       : PS_MIX_FOREGROUND;
        if (want == PS_MIX_SUPPRESSED) {
            l->mix.preempted = true;
            if (l->mix.on_preempt == ESP_PLAYER_ON_PREEMPT_PAUSE && l->player != NULL) {
                esp_player_state_t st = ps_slot_get_play_state(l);
                if (st == ESP_PLAYER_STATE_PLAYING) {
                    if (esp_player_pause(l->player) == ESP_PLAYER_ERR_OK) {
                        l->mix.preempt_paused = true;
                        ESP_LOGI(TAG, "EXCLUSIVE preempt paused stream %u", (unsigned)i);
                    } else {
                        ESP_LOGW(TAG, "Failed to pause stream %u for EXCLUSIVE preempt", (unsigned)i);
                    }
                } else if (st == ESP_PLAYER_STATE_PAUSED) {
                    l->mix.preempt_paused = true;
                }
            } else if (l->mix.on_preempt == ESP_PLAYER_ON_PREEMPT_DROP && l->player != NULL &&
                       (l->mix.source_kind == PS_SRC_FEED || l->mix.source_kind == PS_SRC_LINK ||
                        ps_slot_linked(l))) {
                esp_player_state_t st = ps_slot_get_play_state(l);
                if (ps_state_needs_stop(st)) {
                    if (esp_player_stop(l->player) == ESP_PLAYER_ERR_OK) {
                        l->feed_session = false;
                        l->mix.preempt_dropped = true;
                        ESP_LOGI(TAG, "EXCLUSIVE preempt stopped DROP stream %u", (unsigned)i);
                    } else {
                        apply_slot_fade(l, i, false);
                        ESP_LOGW(TAG, "Failed to stop DROP stream %u for EXCLUSIVE preempt", (unsigned)i);
                    }
                } else {
                    l->mix.preempt_dropped = true;
                }
            }
        } else {
            if (!holds) {
                /* A DROP stream we stopped earlier: floor is free now; next write restarts it. */
                l->mix.preempted = false;
                l->mix.preempt_dropped = false;
                l->mix.preempt_paused = false;
                ps_slot_unlock(l);
                continue;
            }
            if (l->mix.preempt_paused && l->mix.user_paused) {
                /* The caller paused it while it was preempted: hand the pause over. */
                l->mix.preempt_paused = false;
                ESP_LOGI(TAG, "Stream %u stays paused by request after EXCLUSIVE preempt", (unsigned)i);
            } else if (l->mix.preempt_paused && l->player != NULL) {
                if (ps_slot_get_play_state(l) != ESP_PLAYER_STATE_PAUSED) {
                    l->mix.preempt_paused = false;
                } else if (esp_player_resume(l->player) == ESP_PLAYER_ERR_OK) {
                    l->mix.preempt_paused = false;
                    ESP_LOGI(TAG, "Resumed stream %u after EXCLUSIVE preempt", (unsigned)i);
                } else {
                    l->mix.preempt_paused = false;
                    ESP_LOGW(TAG, "Failed to resume stream %u after EXCLUSIVE preempt", (unsigned)i);
                }
            }
            /* DROP recovery: restart fill so sync clock catches real-time PTS. */
            if (l->mix.preempted && l->mix.on_preempt == ESP_PLAYER_ON_PREEMPT_DROP &&
                l->player != NULL &&
                (l->mix.source_kind == PS_SRC_FEED || l->mix.source_kind == PS_SRC_LINK ||
                 ps_slot_linked(l))) {
                ESP_LOGI(TAG, "DROP recovery stopped stream %u", (unsigned)i);
                esp_player_stop(l->player);
                l->feed_session = false;
            }
            l->mix.preempted = false;
            l->mix.preempt_dropped = false;
            l->mix.preempt_paused = false;
            apply_slot_fade(l, i, want == PS_MIX_FOREGROUND);
        }
        ps_slot_unlock(l);
    }
}

/* PAUSE only for URL; DROP only for feed/link. No-op until both cfg and source known. */
esp_err_t ps_validate_preempt_source(const player_stream_slot_t *slot)
{
    if (slot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!slot->mix.cfg_set) {
        return ESP_OK;
    }
    return validate_preempt_policy(slot->mix.on_preempt, slot->mix.source_kind);
}

esp_err_t esp_player_service_set_mix_cfg(esp_player_service_t *service,
                                         esp_media_stream_id_t stream,
                                         const esp_player_mix_cfg_t *cfg)
{
    if (service == NULL || cfg == NULL) {
        ESP_LOGE(TAG, "Set mix cfg failed: service or cfg is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (!isfinite(cfg->active_gain) || !isfinite(cfg->duck_gain) ||
        cfg->active_gain <= 0.0f || cfg->duck_gain < 0.0f || cfg->active_gain < cfg->duck_gain) {
        ESP_LOGE(TAG, "Set mix cfg failed: invalid gain values");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->priority != ESP_PLAYER_PRIO_BACKGROUND &&
        cfg->priority != ESP_PLAYER_PRIO_NOTIFY &&
        cfg->priority != ESP_PLAYER_PRIO_URGENT) {
        ESP_LOGE(TAG, "Set mix cfg failed: invalid priority %d", (int)cfg->priority);
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->preempt_mode != ESP_PLAYER_PREEMPT_COEXIST &&
        cfg->preempt_mode != ESP_PLAYER_PREEMPT_EXCLUSIVE) {
        ESP_LOGE(TAG, "Set mix cfg failed: invalid preempt mode");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->on_preempt != ESP_PLAYER_ON_PREEMPT_PAUSE &&
        cfg->on_preempt != ESP_PLAYER_ON_PREEMPT_DROP) {
        ESP_LOGE(TAG, "Set mix cfg failed: invalid on_preempt policy");
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Set mix cfg failed: invalid stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    /* Arbitration only ever runs on the defer task, and only a configured slot
       can hold the floor, so this call is what makes that task necessary. */
    esp_err_t defer_ret = ps_ensure_defer(service);
    if (defer_ret != ESP_OK) {
        ESP_LOGE(TAG, "Set mix cfg failed on stream %u: no arbitration task", (unsigned)stream);
        return defer_ret;
    }
    ps_slot_lock(slot);
    esp_err_t ret = validate_preempt_policy(cfg->on_preempt, slot->mix.source_kind);
    if (ret != ESP_OK) {
        ps_slot_unlock(slot);
        ESP_LOGE(TAG, "Invalid preempt policy for stream %u source", (unsigned)stream);
        return ret;
    }
    player_out_mixer_gain_t new_gain = {
        .initial_gain = cfg->duck_gain,
        .target_gain = cfg->active_gain,
        .transition_ms = cfg->transition_ms,
    };
    bool gain_applied = false;
    if (player_out_audio_is_open(service->out)) {
        if (player_out_slot_set_gain(service->out, (uint8_t)stream, &new_gain) != ESP_OK) {
            ps_slot_unlock(slot);
            ESP_LOGE(TAG, "Cannot apply mix gain on stream %u: mixer already running", (unsigned)stream);
            return ESP_ERR_INVALID_STATE;
        }
        gain_applied = true;
    }
    slot->mix.priority = cfg->priority;
    slot->mix.preempt_mode = cfg->preempt_mode;
    slot->mix.on_preempt = cfg->on_preempt;
    slot->mix.gain = new_gain;
    slot->mix.cfg_set = true;
    slot->mix.gain_applied = gain_applied;
    slot->mix.fade_state = -1;  /* force the first fade to be applied */
    ps_slot_unlock(slot);
    return ESP_OK;
}

esp_err_t esp_player_service_get_preempt_state(esp_player_service_t *service,
                                               esp_media_stream_id_t stream,
                                               bool *out_preempted)
{
    if (service == NULL || out_preempted == NULL) {
        ESP_LOGE(TAG, "Get preempt state failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_slot_t *slot = ps_find_slot_by_stream(service, stream);
    if (slot == NULL) {
        ESP_LOGE(TAG, "Get preempt state failed: invalid stream %u", (unsigned)stream);
        return ESP_ERR_INVALID_ARG;
    }
    *out_preempted = slot->mix.preempted;
    return ESP_OK;
}
