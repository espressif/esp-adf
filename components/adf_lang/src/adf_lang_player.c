/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_check.h"

#if CONFIG_ADF_LANG_BT_AUDIO
#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_ops.h"
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
#include "adf_event_hub_port.h"
#include "esp_audio_player_service.h"
#include "esp_audio_player_service_setup.h"
#include "esp_board_device.h"
#include "esp_board_manager_defs.h"
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
#include "dev_fs_fat.h"
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */
#include "esp_player_service.h"
#include "esp_player_service_playback.h"
#include "esp_service.h"
#if CONFIG_ADF_LANG_PLAYER_VIDEO
#include "esp_video_player_service.h"
#include "esp_video_player_service_setup.h"
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */

#include "adf_lang_board.h"
#include "adf_lang_core.h"
#include "adf_lang_event.h"
#include "adf_lang_player.h"
#include "adf_lang_stream.h"
#if CONFIG_ADF_LANG_PLAYLIST
#include "esp_playlist.h"
#endif  /* CONFIG_ADF_LANG_PLAYLIST */

#define PERCENT_FULL      100
#define DEFAULT_OUT_RATE  48000
#if defined(ADF_LANG_PLAYLIST_URL_MAX) && (ADF_LANG_PLAYLIST_URL_MAX > ADF_LANG_EVENT_TEXT_LEN)
#define PLAYER_URL_MAX  ADF_LANG_PLAYLIST_URL_MAX
#else
#define PLAYER_URL_MAX  ADF_LANG_EVENT_TEXT_LEN
#endif  /* defined(ADF_LANG_PLAYLIST_URL_MAX) && (ADF_LANG_PLAYLIST_URL_MAX > ADF_LANG_EVENT_TEXT_LEN) */

_Static_assert((int)ADF_LANG_PLAYER_EVT_ERROR == (int)ESP_PLAYER_SERVICE_EVENT_ERROR, "Player event ids drifted");
_Static_assert((int)ADF_LANG_PLAYER_EVT_TRACK_CHANGED == (int)ESP_PLAYER_SERVICE_EVENT_TRACK_CHANGED,
               "Player event ids drifted");
_Static_assert((int)ADF_LANG_PLAYER_STATE_ERROR == (int)ESP_PLAYER_STATE_ERROR, "Player states drifted");
_Static_assert((int)ADF_LANG_PLAYER_PRIO_URGENT == (int)ESP_PLAYER_PRIO_URGENT, "Player priorities drifted");
_Static_assert((int)ADF_LANG_PLAYER_REPEAT_SHUFFLE == (int)ESP_PLAYLIST_REPEAT_SHUFFLE, "Repeat modes drifted");
_Static_assert((int)ADF_LANG_PLAYER_ERR_STAGE_VIDEO_RENDER == (int)ESP_PLAYER_ERROR_SOURCE_VIDEO_RENDER,
               "Player error stages drifted");

typedef enum {
    PLAYER_PLAYLIST_NAV_INDEX,
    PLAYER_PLAYLIST_NAV_NEXT,
    PLAYER_PLAYLIST_NAV_PREV,
} player_playlist_nav_t;

/**
 * @brief  Playback state for a single player stream
 */
typedef struct {
    adf_lang_stream_handle_t  source;                  /*!< Private endpoint for network playback */
    adf_lang_op_id_t          current_op;              /*!< Active operation ID */
    bool                      op_owned_by_caller;      /*!< Caller must release the operation */
    char                      url[PLAYER_URL_MAX];     /*!< Current playback URL */
    adf_lang_player_input_t   input_type;              /*!< Current input source */
    bool                      feed_configured;         /*!< Audio input format configured */
    bool                      video_feed_configured;   /*!< Video input format configured */
    esp_media_audio_info_t    feed_audio;              /*!< Configured audio input */
    esp_media_video_info_t    feed_video;              /*!< Configured video input */
    uint32_t                  sample_rate;             /*!< Reported audio frequency in Hz */
    uint8_t                   channels;                /*!< Reported channel count */
    uint8_t                   bits;                    /*!< Reported bits per sample */
    uint16_t                  video_width;             /*!< Reported width in pixels */
    uint16_t                  video_height;            /*!< Reported height in pixels */
    uint8_t                   video_fps;               /*!< Reported frames per second */
    uint8_t                   audio_tracks;            /*!< Available audio tracks */
    uint8_t                   video_tracks;            /*!< Available video tracks */
    uint32_t                  duration_ms;             /*!< Reported duration in milliseconds */
    uint16_t                  pending_internal_stops;  /*!< Stop events to consume during input changes */
#if CONFIG_ADF_LANG_PLAYLIST
    adf_lang_playlist_handle_t  playlist;  /*!< Owned by this stream until player teardown */
#endif                                     /* CONFIG_ADF_LANG_PLAYLIST */
} player_stream_ctx_t;

/**
 * @brief  Playback service and resources shared across streams
 */
struct adf_lang_player {
    struct adf_lang_node  node;  /*!< Linkable media node, must remain first */
#if CONFIG_ADF_LANG_BT_AUDIO
    struct adf_lang_node   bt;                                       /*!< Optional A2DP source for the playback graph */
    adf_event_sub_token_t  bt_token;                                 /*!< Peer and stream events */
    bool                   bt_started;                               /*!< Bluetooth service running */
#endif                                                               /* CONFIG_ADF_LANG_BT_AUDIO */
    esp_player_service_t     *svc;                                   /*!< Native service owned by this handle */
    pthread_mutex_t           lock;                                  /*!< Protects shared state */
    pthread_cond_t            event_idle;                            /*!< Signals that event handlers have drained */
    uint32_t                  running_events;                        /*!< Event handlers currently executing */
    uint8_t                   stream_num;                            /*!< Number of configured streams */
    bool                      video_enabled;                         /*!< Video configured at creation */
    bool                      started;                               /*!< Service has started */
    bool                      started_once;                          /*!< Service has run at least once */
    uint32_t                  codec_mask;                            /*!< Codec registrations held by the handle */
    bool                      rate;                                  /*!< Shared codec clock reference held */
    adf_lang_board_lease_t    dac_lease;                             /*!< Speaker lease */
    adf_lang_board_lease_t    sd_lease;                              /*!< SD card lease */
    adf_lang_board_lease_t    lcd_lease;                             /*!< Display lease */
    adf_lang_board_lease_t    backlight_lease;                       /*!< Backlight lease */
    player_stream_ctx_t       streams[ADF_LANG_PLAYER_MAX_STREAMS];  /*!< Per-stream playback state */
    adf_lang_cleanup_entry_t  cleanup;                               /*!< Deferred rollback entry */
};

static const char *TAG = "ADF_LANG_PLAYER";

static bool stream_ok(adf_lang_player_handle_t handle, uint16_t stream)
{
    return handle != NULL && !handle->node.closing && handle->svc != NULL && stream < handle->stream_num;
}

static esp_err_t ensure_started(adf_lang_player_handle_t handle)
{
    if (handle->started) {
        return ESP_OK;
    }
    if (!handle->started_once) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_service_start(handle->node.svc);
    if (ret == ESP_OK) {
        handle->started = true;
    }
    return ret;
}

static adf_lang_player_input_t classify_url(const char *url)
{
    if (strstr(url, ".m3u8") != NULL || strncmp(url, "rtsp://", 7) == 0 || strncmp(url, "rtmp://", 7) == 0) {
        return ADF_LANG_PLAYER_INPUT_LIVE_STREAM;
    }
    if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) {
        return ADF_LANG_PLAYER_INPUT_HTTP_VOD;
    }
    return ADF_LANG_PLAYER_INPUT_LOCAL_FILE;
}

static void cancel_stream_op_locked(adf_lang_player_handle_t handle, uint16_t stream)
{
    player_stream_ctx_t *st = &handle->streams[stream];
    if (st->current_op != ADF_LANG_OP_INVALID) {
        (void)adf_lang_op_complete(st->current_op, ADF_LANG_OP_STATE_CANCELLED, ESP_ERR_INVALID_STATE,
                                   0, st->duration_ms, st->url);
        if (!st->op_owned_by_caller) {
            (void)adf_lang_op_release(st->current_op);
        }
        st->current_op = ADF_LANG_OP_INVALID;
        st->op_owned_by_caller = false;
    }
}

static esp_err_t is_native_stream_active(adf_lang_player_handle_t handle, uint16_t stream, bool *out_active)
{
    esp_player_state_t state = ESP_PLAYER_STATE_IDLE;
    esp_err_t ret = esp_player_service_get_state(handle->svc, stream, &state);
    if (ret != ESP_OK) {
        return ret;
    }
    bool playing = state == ESP_PLAYER_STATE_PREPARING || state == ESP_PLAYER_STATE_PLAYING;
    *out_active = playing || state == ESP_PLAYER_STATE_PAUSED;
    return ESP_OK;
}

static esp_err_t close_source(player_stream_ctx_t *st)
{
#if CONFIG_ADF_LANG_RTSP || CONFIG_ADF_LANG_RTMP
    if (st->source) {
        ESP_RETURN_ON_ERROR(adf_lang_stream_destroy(st->source), TAG, "Close playback source");
        st->source = NULL;
    }
#endif  /* CONFIG_ADF_LANG_RTSP || CONFIG_ADF_LANG_RTMP */
    return ESP_OK;
}

static esp_err_t start_url(adf_lang_player_handle_t h, uint16_t stream, const char *url)
{
#if CONFIG_ADF_LANG_RTSP || CONFIG_ADF_LANG_RTMP
    adf_lang_stream_handle_t *source = &h->streams[stream].source;
#if CONFIG_ADF_LANG_RTSP
    if (strncmp(url, "rtsp://", 7) == 0) {
        adf_lang_rtsp_cfg_t cfg = ADF_LANG_RTSP_CFG_DEFAULT();
        cfg.tcp = true;
        ESP_RETURN_ON_ERROR(adf_lang_rtsp_create(&cfg, source), TAG, "Create RTSP source");
    }
#endif  /* CONFIG_ADF_LANG_RTSP */
#if CONFIG_ADF_LANG_RTMP
    if (strncmp(url, "rtmp://", 7) == 0) {
        adf_lang_rtmp_cfg_t cfg = ADF_LANG_RTMP_CFG_DEFAULT();
        cfg.role = ADF_LANG_RTMP_ROLE_SRC;
        ESP_RETURN_ON_ERROR(adf_lang_rtmp_create(&cfg, source), TAG, "Create RTMP source");
    }
#endif  /* CONFIG_ADF_LANG_RTMP */
    if (*source) {
        ESP_RETURN_ON_ERROR(adf_lang_stream_set_url(*source, url), TAG, "Configure playback source");
        ESP_RETURN_ON_ERROR(adf_lang_media_link(adf_lang_stream_node(*source), 0, &h->node, stream),
                            TAG, "Link playback source");
        return adf_lang_stream_start(*source);
    }
#endif  /* CONFIG_ADF_LANG_RTSP || CONFIG_ADF_LANG_RTMP */
    ESP_RETURN_ON_ERROR(esp_player_service_set_url(h->svc, stream, url), TAG, "Set playback URL");
    return esp_player_service_play(h->svc, stream);
}

static esp_err_t stop_stream_or_unlink(adf_lang_player_handle_t handle, uint16_t stream)
{
    ESP_RETURN_ON_ERROR(close_source(&handle->streams[stream]), TAG, "Release playback source");
    bool linked = adf_lang_media_is_sink_linked(&handle->node, stream);
    bool provider_cleared = false;
    esp_err_t ret = ESP_OK;
    if (linked) {
        ret = esp_media_service_set_provider(ESP_SERVICE_BASE(handle->svc), stream, NULL);
        provider_cleared = (ret == ESP_OK);
    }
    bool active = false;
    if (ret == ESP_OK) {
        ret = is_native_stream_active(handle, stream, &active);
    }
    if (ret == ESP_OK && active) {
        pthread_mutex_lock(&handle->lock);
        handle->streams[stream].pending_internal_stops++;
        pthread_mutex_unlock(&handle->lock);

        ret = esp_player_service_stop(handle->svc, stream);
        if (ret != ESP_OK) {
            pthread_mutex_lock(&handle->lock);
            if (handle->streams[stream].pending_internal_stops > 0) {
                handle->streams[stream].pending_internal_stops--;
            }
            pthread_mutex_unlock(&handle->lock);
        }
    }
    if (provider_cleared) {
        esp_err_t detach_ret = adf_lang_media_finish_sink_detach(&handle->node, stream);
        if (ret == ESP_OK) {
            ret = detach_ret;
        }
    }
    return ret;
}

static void reset_feed(player_stream_ctx_t *st)
{
    st->feed_configured = false;
    st->video_feed_configured = false;
}

static void player_on_sink_detached(struct adf_lang_node *node, uint16_t stream)
{
    struct adf_lang_player *player = (struct adf_lang_player *)node;
    if (player == NULL || stream >= player->stream_num) {
        return;
    }
    pthread_mutex_lock(&player->lock);
    player_stream_ctx_t *st = &player->streams[stream];
    reset_feed(st);
    if (st->input_type == ADF_LANG_PLAYER_INPUT_FEED || st->input_type == ADF_LANG_PLAYER_INPUT_LINK) {
        st->input_type = st->url[0] != '\0' ? classify_url(st->url) : ADF_LANG_PLAYER_INPUT_NONE;
    }
    pthread_mutex_unlock(&player->lock);
}

static void query_stream_track_metadata(adf_lang_player_handle_t player, uint16_t stream)
{
    // Stop holds the stream control lock while waiting for this callback. Track queries pin the player independently.
    uint16_t aud_num = 0;
    uint16_t vid_num = 0;
    esp_player_track_info_t audio = {0};
    esp_player_track_info_t video = {0};
    esp_player_service_t *svc = player->svc;
    if (esp_player_service_get_track_num(svc, stream, ESP_PLAYER_TRACK_TYPE_AUDIO, &aud_num) == ESP_ERR_INVALID_STATE) {
        return;
    }
    (void)esp_player_service_get_track_num(svc, stream, ESP_PLAYER_TRACK_TYPE_VIDEO, &vid_num);
    bool have_audio = false;
    if (aud_num) {
        have_audio = esp_player_service_get_track_info(svc, stream, ESP_PLAYER_TRACK_TYPE_AUDIO, 0, &audio) == ESP_OK;
    }
    bool have_video = false;
    if (vid_num) {
        have_video = esp_player_service_get_track_info(svc, stream, ESP_PLAYER_TRACK_TYPE_VIDEO, 0, &video) == ESP_OK;
    }

    pthread_mutex_lock(&player->lock);
    player_stream_ctx_t *st = &player->streams[stream];
    st->audio_tracks = (uint8_t)aud_num;
    st->video_tracks = (uint8_t)vid_num;
    if (!aud_num || have_audio) {
        st->sample_rate = audio.audio_info.sample_rate;
        st->channels = audio.audio_info.channels;
        st->bits = audio.audio_info.bits_per_sample;
    }
    if (!vid_num || have_video) {
        st->video_width = video.video_info.width;
        st->video_height = video.video_info.height;
        st->video_fps = (uint8_t)video.video_info.fps;
    }
    adf_lang_player_input_t input = player->streams[stream].input_type;
    pthread_mutex_unlock(&player->lock);
    if (input != ADF_LANG_PLAYER_INPUT_LOCAL_FILE && input != ADF_LANG_PLAYER_INPUT_HTTP_VOD) {
        return;  // Live sources and PCM feeds have no file duration.
    }
    uint64_t d64 = 0;
    if (esp_player_service_get_duration(player->svc, stream, &d64) == ESP_OK && d64 > 0) {
        pthread_mutex_lock(&player->lock);
        player->streams[stream].duration_ms = (uint32_t)d64;
        pthread_mutex_unlock(&player->lock);
    }
}

static esp_err_t player_event_cb(const esp_player_service_event_msg_t *msg, void *ctx)
{
    if (msg == NULL || ctx == NULL) {
        return ESP_OK;
    }
    adf_lang_player_handle_t player = (adf_lang_player_handle_t)ctx;
    uint16_t stream = (uint16_t)msg->stream;
    adf_lang_player_evt_t type = (adf_lang_player_evt_t)msg->type;
    uint32_t value = 0;
    if (msg->type == ESP_PLAYER_SERVICE_EVENT_ERROR &&
        msg->data != NULL && msg->data_len >= sizeof(esp_player_error_source_t)) {
        value = (uint32_t) * (const esp_player_error_source_t *)msg->data;
    }

    pthread_mutex_lock(&player->lock);
    if (player->node.closing || stream >= player->stream_num) {
        pthread_mutex_unlock(&player->lock);
        return ESP_OK;
    }
    player->running_events++;
    player_stream_ctx_t *st = &player->streams[stream];

    if (type == ADF_LANG_PLAYER_EVT_STOPPED && st->pending_internal_stops > 0) {
        st->pending_internal_stops--;
        uint32_t gen = player->node.gen;
        char stale_url[PLAYER_URL_MAX];
        strncpy(stale_url, st->url, sizeof(stale_url) - 1);
        stale_url[sizeof(stale_url) - 1] = '\0';
        pthread_mutex_unlock(&player->lock);
        adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_PLAYER, player, gen, ADF_LANG_OP_INVALID,
                              (int32_t)type, (int32_t)stream, ESP_OK, value, stale_url, false);
        goto event_done;
    }

    if (type == ADF_LANG_PLAYER_EVT_TRACK_CHANGED) {
        cancel_stream_op_locked(player, stream);
#if CONFIG_ADF_LANG_PLAYLIST
        esp_playlist_handle_t native =
            st->playlist != NULL ? (esp_playlist_handle_t)adf_lang_playlist_native(st->playlist) : NULL;
        esp_playlist_info_t info = {0};
        if (native != NULL && esp_playlist_curr(native, &info) == ESP_OK && info.media_url[0] != '\0') {
            snprintf(st->url, sizeof(st->url), "%.*s", (int)sizeof(st->url) - 1, info.media_url);
        }
#endif  /* CONFIG_ADF_LANG_PLAYLIST */
        adf_lang_op_id_t new_op = ADF_LANG_OP_INVALID;
        const char *label = st->url[0] != '\0' ? st->url : "playlist";
        if (adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, player, player->node.gen, label, &new_op) == ESP_OK) {
            st->current_op = new_op;
            st->op_owned_by_caller = false;
            st->input_type = st->url[0] != '\0' ? classify_url(st->url) : ADF_LANG_PLAYER_INPUT_LOCAL_FILE;
            reset_feed(st);
            st->duration_ms = ADF_LANG_UNKNOWN_U32;
        }
    }

    uint32_t gen = player->node.gen;
    adf_lang_op_id_t op_id = st->current_op;
    esp_err_t ev_err = (type == ADF_LANG_PLAYER_EVT_ERROR) ? ESP_FAIL : ESP_OK;
    char url_copy[PLAYER_URL_MAX];
    strncpy(url_copy, st->url, sizeof(url_copy) - 1);
    url_copy[sizeof(url_copy) - 1] = '\0';
    pthread_mutex_unlock(&player->lock);

    if (type == ADF_LANG_PLAYER_EVT_TRACK_INFO ||
        type == ADF_LANG_PLAYER_EVT_AUDIO_INFO ||
        type == ADF_LANG_PLAYER_EVT_VIDEO_INFO) {
        query_stream_track_metadata(player, stream);
    }

    pthread_mutex_lock(&player->lock);
    uint32_t dur = st->duration_ms;
    adf_lang_op_state_t term_state = ADF_LANG_OP_STATE_NONE;
    esp_err_t op_err = ESP_OK;
    bool release_unowned = false;
    if (op_id != ADF_LANG_OP_INVALID && op_id == st->current_op) {
        if (type == ADF_LANG_PLAYER_EVT_STOPPED) {
            term_state = ADF_LANG_OP_STATE_CANCELLED;
            op_err = ESP_ERR_INVALID_STATE;
        } else if (type == ADF_LANG_PLAYER_EVT_FINISHED) {
            term_state = ADF_LANG_OP_STATE_COMPLETED;
        } else if (type == ADF_LANG_PLAYER_EVT_ERROR) {
            term_state = ADF_LANG_OP_STATE_FAILED;
            op_err = ESP_FAIL;
        }
        if (term_state != ADF_LANG_OP_STATE_NONE) {
            release_unowned = !st->op_owned_by_caller;
            st->current_op = ADF_LANG_OP_INVALID;
            st->op_owned_by_caller = false;
        }
    }
    pthread_mutex_unlock(&player->lock);

    if (term_state == ADF_LANG_OP_STATE_FAILED && player->sd_lease.active) {
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
        const char *path = strncmp(url_copy, "file://", 7) == 0 ? url_copy + 7 : url_copy;
        dev_fs_fat_handle_t *sd = NULL;
        dev_fs_fat_config_t *sd_cfg = NULL;
        const char *mount = NULL;
        if (esp_board_device_get_handle(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&sd) == ESP_OK &&
            sd != NULL && sd->mount_point != NULL && sd->mount_point[0] != '\0') {
            mount = sd->mount_point;
        } else if (esp_board_device_get_config(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&sd_cfg) == ESP_OK &&
                   sd_cfg != NULL && sd_cfg->mount_point != NULL && sd_cfg->mount_point[0] != '\0') {
            mount = sd_cfg->mount_point;
        }
        size_t mlen = mount ? strlen(mount) : 0;
        // Avoid probing network URLs and arbitrary VFS backends from the event task.
        if (mlen > 0 && strncmp(path, mount, mlen) == 0 && path[mlen] == '/' && !strpbrk(path, "?#")) {
            struct stat st_file;
            if (stat(path, &st_file) != 0 && errno == ENOENT) {
                op_err = ESP_ERR_NOT_FOUND;
            }
        }
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */
    }
    if (term_state != ADF_LANG_OP_STATE_NONE) {
        (void)adf_lang_core_complete_op(op_id, term_state, op_err, value, dur, url_copy,
                                        ADF_LANG_EVENT_SRC_PLAYER, player, gen,
                                        (int32_t)type, (int32_t)stream, ev_err, value);
        if (release_unowned) {
            (void)adf_lang_op_release(op_id);
        }
    } else {
        adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_PLAYER, player, gen, op_id,
                              (int32_t)type, (int32_t)stream, ev_err, value, url_copy, false);
    }

event_done:
    pthread_mutex_lock(&player->lock);
    player->running_events--;
    if (player->running_events == 0) {
        pthread_cond_broadcast(&player->event_idle);
    }
    pthread_mutex_unlock(&player->lock);
    return ESP_OK;
}

static esp_err_t create_service(adf_lang_player_handle_t player, const adf_lang_player_cfg_t *cfg, uint32_t out_rate)
{
    esp_err_t ret = ESP_OK;
    if (cfg->video) {
#if CONFIG_ADF_LANG_PLAYER_VIDEO
        esp_video_player_service_cfg_t svc_cfg = ESP_VIDEO_PLAYER_SERVICE_CFG_DEFAULT();
        svc_cfg.max_stream_num = cfg->stream_num;
        ret = esp_video_player_service_create(&svc_cfg, &player->svc);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: video player service returned %s", esp_err_to_name(ret));
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
    } else {
        esp_audio_player_service_cfg_t svc_cfg = ESP_AUDIO_PLAYER_SERVICE_CFG_DEFAULT();
        svc_cfg.max_stream_num = cfg->stream_num;
        ret = esp_audio_player_service_create(&svc_cfg, &player->svc);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: audio player service returned %s", esp_err_to_name(ret));
    }
    player->node.svc = ESP_SERVICE_BASE(player->svc);

    esp_audio_player_service_setup_t setup = ESP_AUDIO_PLAYER_SERVICE_SETUP_DEFAULT();
    setup.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_DAC;
    setup.fixed_out_sample_info.sample_rate = out_rate;
    ret = esp_audio_player_service_apply_setup(player->svc, &setup);
    ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: DAC setup at %u Hz returned %s", (unsigned)out_rate,
                        esp_err_to_name(ret));
#if CONFIG_ADF_LANG_PLAYER_VIDEO
    if (cfg->video) {
        esp_video_player_service_setup_t vsetup = ESP_VIDEO_PLAYER_SERVICE_SETUP_DEFAULT();
        vsetup.audio_dev_name = NULL;
        ret = esp_video_player_service_apply_setup(player->svc, &vsetup);
        ESP_RETURN_ON_ERROR(ret, TAG, "Create failed: LCD setup returned %s", esp_err_to_name(ret));
    }
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */
    return ESP_OK;
}

static esp_err_t navigate_playlist(adf_lang_player_handle_t handle, uint16_t stream,
                                   player_playlist_nav_t navigation, int index)
{
    if (!stream_ok(handle, stream) || index < 0) {
        return ESP_ERR_INVALID_ARG;
    }
#if !CONFIG_ADF_LANG_PLAYLIST
    return ESP_ERR_NOT_SUPPORTED;
#else
    esp_err_t ret = ensure_started(handle);
    if (ret != ESP_OK) {
        return ret;
    }
    if (handle->streams[stream].source || adf_lang_media_is_sink_linked(&handle->node, stream)) {
        ret = stop_stream_or_unlink(handle, stream);
        if (ret != ESP_OK) {
            return ret;
        }
    }

    bool active = false;
    (void)is_native_stream_active(handle, stream, &active);
    if (active) {
        pthread_mutex_lock(&handle->lock);
        handle->streams[stream].pending_internal_stops++;
        pthread_mutex_unlock(&handle->lock);
    }

    if (navigation == PLAYER_PLAYLIST_NAV_INDEX) {
        ret = esp_player_service_play_index(handle->svc, stream, index);
    } else if (navigation == PLAYER_PLAYLIST_NAV_NEXT) {
        ret = esp_player_service_next(handle->svc, stream);
    } else {
        ret = esp_player_service_prev(handle->svc, stream);
    }
    if (ret != ESP_OK && active) {
        bool still_active = false;
        (void)is_native_stream_active(handle, stream, &still_active);
        pthread_mutex_lock(&handle->lock);
        if (still_active) {
            if (handle->streams[stream].pending_internal_stops > 0) {
                handle->streams[stream].pending_internal_stops--;
            }
        } else {
            cancel_stream_op_locked(handle, stream);
        }
        pthread_mutex_unlock(&handle->lock);
    }
    return ret;
#endif  /* !CONFIG_ADF_LANG_PLAYLIST */
}

static esp_err_t allocate_player(adf_lang_player_handle_t *out)
{
    struct adf_lang_player *player = calloc(1, sizeof(*player));
    if (player == NULL) {
        ESP_LOGE(TAG, "Create failed: out of memory");
        return ESP_ERR_NO_MEM;
    }
    int err = pthread_mutex_init(&player->lock, NULL);
    if (err != 0) {
        goto fail_sync;
    }
    err = pthread_cond_init(&player->event_idle, NULL);
    if (err != 0) {
        pthread_mutex_destroy(&player->lock);
        goto fail_sync;
    }
    player->node.src = ADF_LANG_EVENT_SRC_PLAYER;
    player->node.gen = adf_lang_instance_next_gen();
    player->node.on_sink_detached = player_on_sink_detached;
    *out = player;
    return ESP_OK;

fail_sync:
    ESP_LOGE(TAG, "Create failed: player synchronization init returned %d", err);
    free(player);
    return (err == ENOMEM || err == EAGAIN) ? ESP_ERR_NO_MEM : ESP_FAIL;
}

#if CONFIG_ADF_LANG_BT_AUDIO
static void bluetooth_event(const adf_event_t *event, void *ctx)
{
    adf_lang_player_handle_t h = ctx;
    int type;
    switch (event->event_id) {
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
            type = ADF_LANG_PLAYER_EVT_BT_CONNECTED;
            break;
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED:
            type = ADF_LANG_PLAYER_EVT_BT_DISCONNECTED;
            break;
        default:
            return;
    }
    adf_lang_core_emit_op(ADF_LANG_EVENT_SRC_PLAYER, h, h->node.gen, ADF_LANG_OP_INVALID, type,
                          0, ESP_OK, 0, NULL, false);
}

static esp_err_t close_bluetooth(adf_lang_player_handle_t h)
{
    if (!h->bt.svc) {
        return ESP_OK;
    }
    if (h->bt_token) {
        ESP_RETURN_ON_ERROR(adf_lang_core_unsubscribe(h->bt.svc, h->bt_token), TAG, "Unsubscribe Bluetooth");
        h->bt_token = ADF_EVENT_SUB_TOKEN_INVALID;
    }
    if (h->bt_started) {
        ESP_RETURN_ON_ERROR(esp_service_stop(h->bt.svc), TAG, "Stop Bluetooth");
        h->bt_started = false;
    }
    ESP_RETURN_ON_ERROR(adf_lang_media_unlink_node(&h->bt), TAG, "Unlink Bluetooth");
    ESP_RETURN_ON_ERROR(esp_bt_service_destroy((esp_bt_service_t *)h->bt.svc), TAG, "Destroy Bluetooth");
    h->bt.svc = NULL;
    return ESP_OK;
}
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */

static bool feed_matches(const player_stream_ctx_t *st, const esp_media_track_info_t *track)
{
    if (track->type == ESP_MEDIA_TRACK_TYPE_AUDIO) {
        const esp_media_audio_info_t *audio = &track->info.audio;
        return st->feed_configured && st->feed_audio.codec == audio->codec &&
               st->feed_audio.sample_rate == audio->sample_rate && st->feed_audio.channel == audio->channel &&
               st->feed_audio.bits_per_sample == audio->bits_per_sample;
    }
    const esp_media_video_info_t *video = &track->info.video;
    return st->video_feed_configured && st->feed_video.codec == video->codec &&
           st->feed_video.width == video->width && st->feed_video.height == video->height &&
           st->feed_video.fps == video->fps;
}

static esp_err_t configure_feed(adf_lang_player_handle_t handle, uint16_t stream, const esp_media_track_info_t *track)
{
    player_stream_ctx_t *st = &handle->streams[stream];
    bool audio = track->type == ESP_MEDIA_TRACK_TYPE_AUDIO;
    esp_media_track_info_t other = {0};
    pthread_mutex_lock(&handle->lock);
    if (feed_matches(st, track)) {
        pthread_mutex_unlock(&handle->lock);
        return ESP_OK;
    }
    bool reset = audio ? st->feed_configured : st->video_feed_configured;
    if (st->feed_configured && st->video_feed_configured) {
        if (audio) {
            other.type = ESP_MEDIA_TRACK_TYPE_VIDEO;
            other.info.video = st->feed_video;
        } else {
            other.type = ESP_MEDIA_TRACK_TYPE_AUDIO;
            other.info.audio = st->feed_audio;
        }
    }
    pthread_mutex_unlock(&handle->lock);

    /* A format change stops both tracks. Restore the unchanged one first. */
    esp_err_t ret;
    if (reset) {
        ret = stop_stream_or_unlink(handle, stream);
        if (ret != ESP_OK) {
            return ret;
        }
        pthread_mutex_lock(&handle->lock);
        reset_feed(st);
        pthread_mutex_unlock(&handle->lock);
        if (other.type != ESP_MEDIA_TRACK_TYPE_UNKNOWN) {
            ret = esp_player_service_set_track(handle->svc, stream, &other);
            if (ret != ESP_OK) {
                return ret;
            }
            pthread_mutex_lock(&handle->lock);
            if (audio) {
                st->video_feed_configured = true;
            } else {
                st->feed_configured = true;
            }
            pthread_mutex_unlock(&handle->lock);
        }
    }
    ret = esp_player_service_set_track(handle->svc, stream, track);
    if (ret != ESP_OK) {
        return ret;
    }
    pthread_mutex_lock(&handle->lock);
    st->input_type = ADF_LANG_PLAYER_INPUT_FEED;
    if (audio) {
        st->feed_configured = true;
        st->feed_audio = track->info.audio;
        st->sample_rate = st->feed_audio.sample_rate;
        st->channels = st->feed_audio.channel;
        st->bits = st->feed_audio.bits_per_sample;
    } else {
        st->video_feed_configured = true;
        st->feed_video = track->info.video;
        st->video_width = st->feed_video.width;
        st->video_height = st->feed_video.height;
        st->video_fps = st->feed_video.fps;
    }
    pthread_mutex_unlock(&handle->lock);
    return ESP_OK;
}

static esp_err_t write_feed(adf_lang_player_handle_t handle, uint16_t stream, const esp_media_track_info_t *track,
                            const void *data, size_t bytes, uint32_t pts_ms)
{
    if (!handle->started || adf_lang_media_is_sink_linked(&handle->node, stream)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = configure_feed(handle, stream, track);
    if (ret != ESP_OK) {
        return ret;
    }
    esp_media_frame_t frame = {
        .type = track->type,
        .data = (void *)data,
        .size = bytes,
        .pts = pts_ms,
    };
    return esp_player_service_write_frame(handle->svc, stream, &frame);
}

ADF_LANG_DEFINE_DEFERRED_DESTROY(player)

esp_err_t adf_lang_player_create(const adf_lang_player_cfg_t *cfg, adf_lang_player_handle_t *out)
{
    (void)adf_lang_core_reap_cleanup();
    if (out == NULL) {
        ESP_LOGE(TAG, "Create failed: out is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    adf_lang_player_cfg_t local = ADF_LANG_PLAYER_CFG_DEFAULT();
    ADF_LANG_LOAD_CONFIG(local, cfg);
    if (local.stream_num < 1 || local.stream_num > ADF_LANG_PLAYER_MAX_STREAMS || local.volume > PERCENT_FULL) {
        ESP_LOGE(TAG, "Create failed: stream_num %u or volume %u out of range", local.stream_num, local.volume);
        return ESP_ERR_INVALID_ARG;
    }
#if !CONFIG_ADF_LANG_PLAYER_VIDEO
    if (local.video) {
        ESP_LOGE(TAG, "Create failed: video needs CONFIG_ADF_LANG_PLAYER_VIDEO");
        return ESP_ERR_NOT_SUPPORTED;
    }
#endif  /* !CONFIG_ADF_LANG_PLAYER_VIDEO */

    adf_lang_player_handle_t player = NULL;
    ESP_RETURN_ON_ERROR(allocate_player(&player), TAG, "Allocate player");
    player->stream_num = local.stream_num;
    player->video_enabled = local.video;
    for (uint8_t i = 0; i < local.stream_num; i++) {
        player->streams[i].duration_ms = ADF_LANG_UNKNOWN_U32;
    }
    uint32_t codec_mask = ADF_LANG_EXTRACTORS | ADF_LANG_CODEC_AUDIO_DEC;
    if (local.video) {
        codec_mask |= ADF_LANG_CODEC_VIDEO_DEC;
    }

    esp_err_t ret;
    ESP_GOTO_ON_ERROR(adf_lang_core_acquire(codec_mask), fail, TAG, "Register codecs");
    player->codec_mask = codec_mask;

    ESP_GOTO_ON_ERROR(adf_lang_board_acquire_lease("audio_dac", false, &player->dac_lease), fail, TAG, "Open DAC");
    if (local.open_sdcard) {
        ESP_GOTO_ON_ERROR(adf_lang_board_acquire_lease("fs_sdcard", false, &player->sd_lease),
                          fail, TAG, "Open SD card");
    }
    if (local.video) {
        ESP_GOTO_ON_ERROR(adf_lang_board_acquire_display(false, &player->lcd_lease, &player->backlight_lease),
                          fail, TAG, "Open display");
    }
    uint32_t wanted = local.out_sample_rate != 0 ? local.out_sample_rate : DEFAULT_OUT_RATE;
    uint32_t out_rate = adf_lang_core_codec_rate_acquire(wanted);
    player->rate = true;
    if (out_rate != wanted) {
        ESP_LOGW(TAG, "Create: DAC follows the running capture at %u Hz instead of %u Hz", (unsigned)out_rate,
                 (unsigned)wanted);
    }

    ESP_GOTO_ON_ERROR(create_service(player, &local, out_rate), fail, TAG, "Create service");
    ESP_GOTO_ON_ERROR(esp_player_service_set_event_cb(player->svc, player_event_cb, player),
                      fail, TAG, "Set player callback");
    ESP_GOTO_ON_ERROR(esp_player_service_set_output_volume(player->svc, local.volume), fail, TAG, "Set output volume");
    for (uint8_t i = 0; i < local.stream_num; i++) {
        ESP_GOTO_ON_ERROR(esp_player_service_set_volume(player->svc, i, local.volume), fail, TAG, "Set stream volume");
    }
    (void)adf_lang_board_set_dac_volume(local.volume);

    *out = player;
    return ESP_OK;

fail:
    ADF_LANG_ROLLBACK_CREATE(player, player);
    return ret;
}

esp_err_t adf_lang_player_bluetooth(adf_lang_player_handle_t handle, const char *name)
{
#if CONFIG_ADF_LANG_BT_AUDIO
    if (!stream_ok(handle, 0)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!name) {
        return close_bluetooth(handle);
    }
    if (!handle->started || handle->bt.svc || adf_lang_media_is_sink_linked(&handle->node, 0)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
    if (!*name || strlcpy(cfg.host_config.device_name, name, sizeof(cfg.host_config.device_name)) >=
                      sizeof(cfg.host_config.device_name)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_bt_service_t *bt = NULL;
    ESP_RETURN_ON_ERROR(esp_bt_service_create(&cfg, &bt), TAG, "Create Bluetooth");
    handle->bt.src = ADF_LANG_EVENT_SRC_BT_AUDIO;
    handle->bt.svc = ESP_SERVICE_BASE(bt);
    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
    setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT;
    setup.audio.classic.roles |= ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG;
    esp_err_t ret = esp_bt_service_apply_setup(bt, &setup);
    if (ret == ESP_OK) {
        ret = adf_lang_core_subscribe_ex(handle->bt.svc, bluetooth_event, handle, &handle->bt_token);
    }
    if (ret == ESP_OK) {
        ret = adf_lang_media_link(&handle->bt, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, &handle->node, 0);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(handle->bt.svc);
        handle->bt_started = ret == ESP_OK;
    }
    if (ret != ESP_OK) {
        // The player retains any resources whose release needs another attempt.
        (void)close_bluetooth(handle);
    }
    return ret;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
}

esp_err_t adf_lang_player_destroy(adf_lang_player_handle_t handle)
{
    if (handle == NULL) {
        ESP_LOGE(TAG, "Destroy failed: handle is NULL");
        return ESP_ERR_INVALID_ARG;
    }
#if CONFIG_ADF_LANG_BT_AUDIO
    ESP_RETURN_ON_ERROR(close_bluetooth(handle), TAG, "Close Bluetooth");
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
    for (uint8_t i = 0; i < handle->stream_num; i++) {
        ESP_RETURN_ON_ERROR(close_source(&handle->streams[i]), TAG, "Release playback source");
    }
    pthread_mutex_lock(&handle->lock);
    handle->node.closing = true;
    pthread_mutex_unlock(&handle->lock);
    esp_err_t unlink_ret = adf_lang_media_unlink_node(&handle->node);
    if (unlink_ret != ESP_OK) {
        pthread_mutex_lock(&handle->lock);
        handle->node.closing = false;
        pthread_mutex_unlock(&handle->lock);
        ESP_LOGE(TAG, "Destroy failed: unlink returned %s", esp_err_to_name(unlink_ret));
        return unlink_ret;
    }

    if (handle->svc != NULL) {
        (void)esp_player_service_set_event_cb(handle->svc, NULL, NULL);
    }

    pthread_mutex_lock(&handle->lock);
    while (handle->running_events != 0) {
        pthread_cond_wait(&handle->event_idle, &handle->lock);
    }
    for (uint8_t i = 0; i < handle->stream_num; i++) {
        cancel_stream_op_locked(handle, i);
    }
    pthread_mutex_unlock(&handle->lock);
    adf_lang_event_purge_handle(handle, handle->node.gen);
    adf_lang_op_cancel_by_owner(handle, handle->node.gen, true);

    if (handle->svc != NULL) {
        /* The service still owns the native playlist, the decoder tables and the board
           devices until it is really gone; on any return but ESP_OK it is retained for a
           destroy retry (esp_player_service.h: "Teardown failed; instance retained for
           retry"). Release nothing and keep this handle so that retry is possible. */
        esp_err_t destroy_ret = esp_player_service_destroy(handle->svc);
        ESP_RETURN_ON_ERROR(destroy_ret, TAG,
                            "Destroy failed: player service teardown returned %s; handle kept for retry",
                            esp_err_to_name(destroy_ret));
        handle->svc = NULL;
        handle->node.svc = NULL;
    }
#if CONFIG_ADF_LANG_PLAYLIST
    for (size_t i = 0; i < ADF_LANG_PLAYER_MAX_STREAMS; i++) {
        adf_lang_playlist_handle_t *list = &handle->streams[i].playlist;
        if (*list != NULL) {
            ESP_RETURN_ON_ERROR(adf_lang_playlist_destroy(*list), TAG, "Release stream playlist");
            *list = NULL;
        }
    }
#endif  /* CONFIG_ADF_LANG_PLAYLIST */
    adf_lang_board_lease_t *leases[] = {&handle->backlight_lease, &handle->lcd_lease,
                                        &handle->sd_lease, &handle->dac_lease};
    ESP_RETURN_ON_ERROR(adf_lang_board_release_leases(leases, sizeof(leases) / sizeof(leases[0])), TAG,
                        "Release player devices");
    if (handle->rate) {
        adf_lang_core_codec_rate_release();
    }
    if (handle->codec_mask != 0) {
        adf_lang_core_release(handle->codec_mask);
    }
    pthread_cond_destroy(&handle->event_idle);
    pthread_mutex_destroy(&handle->lock);
    free(handle);
    return ESP_OK;
}

esp_err_t adf_lang_player_set_mix(adf_lang_player_handle_t handle, uint16_t stream, const adf_lang_player_mix_t *mix)
{
    if (!stream_ok(handle, stream) || mix == NULL ||
        mix->gain == 0 || mix->gain > PERCENT_FULL || mix->duck_gain > PERCENT_FULL) {
        ESP_LOGE(TAG, "Set mix failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    if (handle->started) {
        ESP_LOGE(TAG, "Set mix failed: player already started");
        return ESP_ERR_INVALID_STATE;
    }
    esp_player_mix_cfg_t cfg = {
        .active_gain = (float)mix->gain / PERCENT_FULL,
        .duck_gain = (float)mix->duck_gain / PERCENT_FULL,
        .transition_ms = mix->transition_ms,
        .priority = (esp_player_priority_t)mix->priority,
        .preempt_mode = mix->exclusive ? ESP_PLAYER_PREEMPT_EXCLUSIVE : ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = mix->drop_on_preempt ? ESP_PLAYER_ON_PREEMPT_DROP : ESP_PLAYER_ON_PREEMPT_PAUSE,
    };
    return esp_player_service_set_mix_cfg(handle->svc, stream, &cfg);
}

esp_err_t adf_lang_player_start(adf_lang_player_handle_t handle)
{
    if (handle == NULL || handle->node.closing || handle->svc == NULL) {
        ESP_LOGE(TAG, "Start failed: invalid handle");
        return ESP_ERR_INVALID_ARG;
    }
    if (handle->started) {
        ESP_LOGE(TAG, "Start failed: already started");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_service_start(handle->node.svc);
    if (ret != ESP_OK) {
        return ret;
    }
    handle->started = true;
    handle->started_once = true;
    return ESP_OK;
}

esp_err_t adf_lang_player_stop(adf_lang_player_handle_t handle)
{
    if (handle == NULL || handle->node.closing || handle->svc == NULL) {
        ESP_LOGE(TAG, "Stop failed: invalid handle");
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle->started) {
        return ESP_OK;
    }
#if CONFIG_ADF_LANG_BT_AUDIO
    ESP_RETURN_ON_ERROR(close_bluetooth(handle), TAG, "Close Bluetooth");
#endif  /* CONFIG_ADF_LANG_BT_AUDIO */
    for (uint8_t i = 0; i < handle->stream_num; i++) {
        ESP_RETURN_ON_ERROR(close_source(&handle->streams[i]), TAG, "Release playback source");
        (void)adf_lang_media_unlink_sink(&handle->node, i);
    }
    pthread_mutex_lock(&handle->lock);
    for (uint8_t i = 0; i < handle->stream_num; i++) {
        player_stream_ctx_t *st = &handle->streams[i];
        cancel_stream_op_locked(handle, i);
        st->input_type = ADF_LANG_PLAYER_INPUT_NONE;
        reset_feed(st);
        st->pending_internal_stops = 0;
    }
    pthread_mutex_unlock(&handle->lock);

    esp_err_t ret = esp_service_stop(handle->node.svc);
    if (ret != ESP_OK) {
        return ret;
    }
    handle->started = false;
    return ESP_OK;
}

esp_err_t adf_lang_player_play_url_op(adf_lang_player_handle_t handle,
                                      uint16_t stream,
                                      const char *url,
                                      adf_lang_op_id_t *out_op)
{
    if (out_op != NULL) {
        *out_op = ADF_LANG_OP_INVALID;
    }
    if (!stream_ok(handle, stream) || url == NULL || url[0] == '\0') {
        ESP_LOGE(TAG, "Play URL failed: invalid handle, stream, or url");
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(url) >= PLAYER_URL_MAX) {
        ESP_LOGE(TAG, "Play URL failed: url exceeds fixed event storage");
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t ret = ensure_started(handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = stop_stream_or_unlink(handle, stream);
    if (ret != ESP_OK) {
        return ret;
    }

    pthread_mutex_lock(&handle->lock);
    player_stream_ctx_t *st = &handle->streams[stream];
    cancel_stream_op_locked(handle, stream);

    adf_lang_op_id_t new_op = ADF_LANG_OP_INVALID;
    ret = adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, handle, handle->node.gen, url, &new_op);
    if (ret != ESP_OK) {
        pthread_mutex_unlock(&handle->lock);
        return ret;
    }
    strncpy(st->url, url, sizeof(st->url) - 1);
    st->url[sizeof(st->url) - 1] = '\0';
    char url_local[PLAYER_URL_MAX];
    memcpy(url_local, st->url, sizeof(url_local));
    st->current_op = new_op;
    st->op_owned_by_caller = (out_op != NULL);
    st->input_type = classify_url(url_local);
    reset_feed(st);
    st->duration_ms = ADF_LANG_UNKNOWN_U32;
    st->audio_tracks = 1;
    st->video_tracks = handle->video_enabled ? 1 : 0;
    if (out_op != NULL) {
        *out_op = new_op;
    }
    pthread_mutex_unlock(&handle->lock);

    ret = start_url(handle, stream, url_local);
    if (ret != ESP_OK) {
        (void)close_source(st);
        pthread_mutex_lock(&handle->lock);
        if (st->current_op == new_op) {
            st->current_op = ADF_LANG_OP_INVALID;
            st->op_owned_by_caller = false;
        }
        if (out_op != NULL) {
            *out_op = ADF_LANG_OP_INVALID;
        }
        pthread_mutex_unlock(&handle->lock);
        (void)adf_lang_op_complete(new_op, ADF_LANG_OP_STATE_FAILED, ret, 0, ADF_LANG_UNKNOWN_U32, url_local);
        (void)adf_lang_op_release(new_op);
    }
    return ret;
}

esp_err_t adf_lang_player_play_url(adf_lang_player_handle_t handle, uint16_t stream, const char *url)
{
    return adf_lang_player_play_url_op(handle, stream, url, NULL);
}

esp_err_t adf_lang_player_play(adf_lang_player_handle_t handle, uint16_t stream)
{
    if (!stream_ok(handle, stream)) {
        ESP_LOGE(TAG, "Play failed: invalid handle or stream");
        return ESP_ERR_INVALID_ARG;
    }
    char url_copy[PLAYER_URL_MAX];
    pthread_mutex_lock(&handle->lock);
    strncpy(url_copy, handle->streams[stream].url, sizeof(url_copy) - 1);
    url_copy[sizeof(url_copy) - 1] = '\0';
    pthread_mutex_unlock(&handle->lock);
    if (url_copy[0] == '\0') {
        ESP_LOGE(TAG, "Play failed: no URL set");
        return ESP_ERR_INVALID_STATE;
    }
    return adf_lang_player_play_url_op(handle, stream, url_copy, NULL);
}

esp_err_t adf_lang_player_pause(adf_lang_player_handle_t handle, uint16_t stream)
{
    if (!stream_ok(handle, stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_pause(handle->svc, stream);
}

esp_err_t adf_lang_player_resume(adf_lang_player_handle_t handle, uint16_t stream)
{
    if (!stream_ok(handle, stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_resume(handle->svc, stream);
}

esp_err_t adf_lang_player_stop_stream(adf_lang_player_handle_t handle, uint16_t stream)
{
    if (!stream_ok(handle, stream)) {
        ESP_LOGE(TAG, "Stop stream failed: invalid handle or stream");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = stop_stream_or_unlink(handle, stream);
    if (ret != ESP_OK) {
        return ret;
    }
    pthread_mutex_lock(&handle->lock);
    player_stream_ctx_t *st = &handle->streams[stream];
    cancel_stream_op_locked(handle, stream);
    st->input_type = ADF_LANG_PLAYER_INPUT_NONE;
    reset_feed(st);
    pthread_mutex_unlock(&handle->lock);
    return ESP_OK;
}

esp_err_t adf_lang_player_seek(adf_lang_player_handle_t handle, uint16_t stream, uint32_t position_ms)
{
    if (!stream_ok(handle, stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (adf_lang_media_is_sink_linked(&handle->node, stream)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    pthread_mutex_lock(&handle->lock);
    adf_lang_player_input_t in_type = handle->streams[stream].input_type;
    pthread_mutex_unlock(&handle->lock);
    if (in_type == ADF_LANG_PLAYER_INPUT_LIVE_STREAM || in_type == ADF_LANG_PLAYER_INPUT_FEED) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return esp_player_service_seek(handle->svc, stream, (uint64_t)position_ms);
}

esp_err_t adf_lang_player_set_speed(adf_lang_player_handle_t handle, uint16_t stream, float speed)
{
    if (!stream_ok(handle, stream) || !isfinite(speed) || speed <= 0.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_set_speed(handle->svc, stream, speed);
}

esp_err_t adf_lang_player_get_state(adf_lang_player_handle_t handle, uint16_t stream,
                                    adf_lang_player_state_t *out_state)
{
    if (!stream_ok(handle, stream) || out_state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_player_state_t state = ESP_PLAYER_STATE_IDLE;
    esp_err_t ret = esp_player_service_get_state(handle->svc, stream, &state);
    if (ret == ESP_OK) {
        *out_state = (adf_lang_player_state_t)state;
    }
    return ret;
}

esp_err_t adf_lang_player_get_position(adf_lang_player_handle_t handle, uint16_t stream, uint32_t *out_ms)
{
    if (!stream_ok(handle, stream) || out_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t pos = 0;
    esp_err_t ret = esp_player_service_get_position(handle->svc, stream, &pos);
    if (ret != ESP_OK) {
        *out_ms = ADF_LANG_UNKNOWN_U32;
        return ret;
    }
    *out_ms = (uint32_t)pos;
    return ESP_OK;
}

esp_err_t adf_lang_player_get_duration(adf_lang_player_handle_t handle, uint16_t stream, uint32_t *out_ms)
{
    if (!stream_ok(handle, stream) || out_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint64_t duration = 0;
    esp_err_t ret = esp_player_service_get_duration(handle->svc, stream, &duration);
    if (ret != ESP_OK) {
        return ret;
    }
    *out_ms = duration == 0 ? ADF_LANG_UNKNOWN_U32 : (uint32_t)duration;
    return ESP_OK;
}

esp_err_t adf_lang_player_get_info(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_info_t *out_info)
{
    if (!stream_ok(handle, stream) || out_info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));
    bool linked = adf_lang_media_is_sink_linked(&handle->node, stream);

    pthread_mutex_lock(&handle->lock);
    player_stream_ctx_t *st = &handle->streams[stream];
    out_info->input_type = linked && !st->source ? ADF_LANG_PLAYER_INPUT_LINK : st->input_type;
    out_info->position_ms = 0;
    out_info->duration_ms = st->duration_ms;
    out_info->sample_rate = st->sample_rate;
    out_info->channels = st->channels;
    out_info->bits = st->bits;
    out_info->video_width = st->video_width;
    out_info->video_height = st->video_height;
    out_info->video_fps = st->video_fps;
    out_info->audio_tracks = st->audio_tracks;
    out_info->video_tracks = st->video_tracks;
    pthread_mutex_unlock(&handle->lock);

    (void)adf_lang_player_get_state(handle, stream, &out_info->state);
    (void)adf_lang_player_get_position(handle, stream, &out_info->position_ms);
    if (linked || out_info->input_type == ADF_LANG_PLAYER_INPUT_FEED ||
        out_info->input_type == ADF_LANG_PLAYER_INPUT_LIVE_STREAM) {
        out_info->duration_ms = ADF_LANG_UNKNOWN_U32;
    } else {
        (void)adf_lang_player_get_duration(handle, stream, &out_info->duration_ms);
    }
    bool preempted = false;
    if (esp_player_service_get_preempt_state(handle->svc, stream, &preempted) == ESP_OK) {
        out_info->preempted = preempted;
    }
    adf_lang_player_input_t input = out_info->input_type;
    out_info->seekable = input == ADF_LANG_PLAYER_INPUT_LOCAL_FILE || input == ADF_LANG_PLAYER_INPUT_HTTP_VOD;
    return ESP_OK;
}

esp_err_t adf_lang_player_get_track_num(adf_lang_player_handle_t handle, uint16_t stream,
                                        adf_lang_player_track_t type, uint16_t *out_num)
{
    if (!stream_ok(handle, stream) || out_num == NULL ||
        (type != ADF_LANG_PLAYER_TRACK_AUDIO && type != ADF_LANG_PLAYER_TRACK_VIDEO)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_player_service_get_track_num(handle->svc, stream, (esp_player_track_type_t)type, out_num);
    return (ret == ESP_OK || handle->video_enabled) ? ret : ESP_ERR_INVALID_STATE;
}

esp_err_t adf_lang_player_enable_track(adf_lang_player_handle_t handle, uint16_t stream,
                                       adf_lang_player_track_t type, uint16_t track_idx, bool enable)
{
    if (!stream_ok(handle, stream) ||
        (type != ADF_LANG_PLAYER_TRACK_AUDIO && type != ADF_LANG_PLAYER_TRACK_VIDEO)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle->video_enabled) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return esp_player_service_enable_track(handle->svc, stream, (esp_player_track_type_t)type, track_idx, enable);
}

esp_err_t adf_lang_player_enable_id3(adf_lang_player_handle_t handle, uint16_t stream, bool enable)
{
    if (!stream_ok(handle, stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_enable_id3_parse(handle->svc, stream, enable);
}

esp_err_t adf_lang_player_get_id3(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_id3_t *out_id3)
{
    if (!stream_ok(handle, stream) || out_id3 == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_id3, 0, sizeof(*out_id3));
    const esp_extractor_id3_info_t *info = NULL;
    esp_err_t ret = esp_player_service_get_id3_info(handle->svc, stream, &info);
    if (ret != ESP_OK || info == NULL) {
        return ret != ESP_OK ? ret : ESP_ERR_NOT_FOUND;
    }
    if (info->title != NULL) {
        strncpy(out_id3->title, info->title, sizeof(out_id3->title) - 1);
    }
    if (info->author != NULL) {
        strncpy(out_id3->artist, info->author, sizeof(out_id3->artist) - 1);
    }
    if (info->album != NULL) {
        strncpy(out_id3->album, info->album, sizeof(out_id3->album) - 1);
    }
    return ESP_OK;
}

esp_err_t adf_lang_player_set_sync_mode(adf_lang_player_handle_t handle, uint16_t stream, adf_lang_player_sync_t mode)
{
    if (!stream_ok(handle, stream) || mode > ADF_LANG_PLAYER_SYNC_NONE) {
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_set_sync_mode(handle->svc, stream, (esp_player_sync_mode_t)mode);
}

esp_err_t adf_lang_player_set_buffer_config(adf_lang_player_handle_t handle, uint16_t stream,
                                            const adf_lang_player_buf_cfg_t *cfg)
{
    if (!stream_ok(handle, stream)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg == NULL) {
        return esp_player_service_set_buffer_config(handle->svc, stream, NULL);
    }
    esp_player_buffer_config_t bcfg = {
        .extractor_pool_size = cfg->extractor_pool_size,
        .http_read_buf_size = cfg->http_read_buf_size,
        .prebuffer_resume_ms = cfg->prebuffer_resume_ms,
        .rebuffer_enter_ms = cfg->rebuffer_enter_ms,
        .rebuffer_resume_ms = cfg->rebuffer_resume_ms,
        .rebuffer_grace_ms = cfg->rebuffer_grace_ms,
        .disable_network_buffering = cfg->disable_network_buffering,
    };
    return esp_player_service_set_buffer_config(handle->svc, stream, &bcfg);
}

esp_err_t adf_lang_player_set_volume(adf_lang_player_handle_t handle, uint16_t stream, uint8_t volume)
{
    return stream_ok(handle, stream) ? esp_player_service_set_volume(handle->svc, stream, volume) : ESP_ERR_INVALID_ARG;
}

esp_err_t adf_lang_player_get_volume(adf_lang_player_handle_t handle, uint16_t stream, uint8_t *out_volume)
{
    return stream_ok(handle, stream) ? esp_player_service_get_volume(handle->svc, stream, out_volume)
                                     : ESP_ERR_INVALID_ARG;
}

esp_err_t adf_lang_player_set_mute(adf_lang_player_handle_t handle, uint16_t stream, bool mute)
{
    return stream_ok(handle, stream) ? esp_player_service_set_mute(handle->svc, stream, mute) : ESP_ERR_INVALID_ARG;
}

esp_err_t adf_lang_player_get_mute(adf_lang_player_handle_t handle, uint16_t stream, bool *out_mute)
{
    return stream_ok(handle, stream) ? esp_player_service_get_mute(handle->svc, stream, out_mute) : ESP_ERR_INVALID_ARG;
}

esp_err_t adf_lang_player_set_output_volume(adf_lang_player_handle_t handle, uint8_t volume)
{
    if (handle == NULL || handle->node.closing || handle->svc == NULL || volume > PERCENT_FULL) {
        ESP_LOGE(TAG, "Set output volume failed: invalid handle or volume");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_player_service_set_output_volume(handle->svc, volume);
    if (ret == ESP_OK) {
        (void)adf_lang_board_set_dac_volume(volume);
    }
    return ret;
}

esp_err_t adf_lang_player_get_output_volume(adf_lang_player_handle_t handle, uint8_t *out_volume)
{
    if (handle == NULL || handle->node.closing || handle->svc == NULL || out_volume == NULL) {
        ESP_LOGE(TAG, "Get output volume failed: invalid handle or output");
        return ESP_ERR_INVALID_ARG;
    }
    return esp_player_service_get_output_volume(handle->svc, out_volume);
}

esp_err_t adf_lang_player_write_frame(adf_lang_player_handle_t handle,
                                      uint16_t stream,
                                      adf_lang_player_codec_t codec,
                                      const void *data,
                                      size_t bytes,
                                      uint32_t pts_ms,
                                      uint32_t sample_rate,
                                      uint8_t channels,
                                      uint8_t bits)
{
    if (!stream_ok(handle, stream) || data == NULL || bytes == 0 || codec > ADF_LANG_PLAYER_CODEC_G711U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (codec == ADF_LANG_PLAYER_CODEC_PCM &&
        (sample_rate == 0 || channels == 0 || channels > 2 || (bits != 16 && bits != 24 && bits != 32))) {
        return ESP_ERR_INVALID_ARG;
    }
    static const esp_media_codec_fourcc_t k_fourcc[] = {
        [ADF_LANG_PLAYER_CODEC_PCM] = ESP_FOURCC_PCM,
        [ADF_LANG_PLAYER_CODEC_MP3] = ESP_FOURCC_MP3,
        [ADF_LANG_PLAYER_CODEC_AAC] = ESP_FOURCC_AAC,
        [ADF_LANG_PLAYER_CODEC_OPUS] = ESP_FOURCC_OPUS,
        [ADF_LANG_PLAYER_CODEC_FLAC] = ESP_FOURCC_FLAC,
        [ADF_LANG_PLAYER_CODEC_G711A] = ESP_FOURCC_ALAW,
        [ADF_LANG_PLAYER_CODEC_G711U] = ESP_FOURCC_ULAW,
    };
    esp_media_track_info_t track = {
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio = {
            .codec = k_fourcc[codec],
            .sample_rate = sample_rate,
            .channel = channels,
            .bits_per_sample = bits,
        },
    };
    return write_feed(handle, stream, &track, data, bytes, pts_ms);
}

esp_err_t adf_lang_player_write_video_frame(adf_lang_player_handle_t handle,
                                            uint16_t stream,
                                            adf_lang_player_vcodec_t codec,
                                            const void *data,
                                            size_t bytes,
                                            uint32_t pts_ms,
                                            uint16_t width,
                                            uint16_t height,
                                            uint8_t fps)
{
    if (!stream_ok(handle, stream) || data == NULL || bytes == 0 ||
        codec > ADF_LANG_PLAYER_VCODEC_MJPEG || width == 0 || height == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!handle->video_enabled) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_media_track_info_t track = {
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .info.video = {
            .codec = (codec == ADF_LANG_PLAYER_VCODEC_H264) ? ESP_FOURCC_H264 : ESP_FOURCC_MJPG,
            .width = width,
            .height = height,
            .fps = fps,
        },
    };
    return write_feed(handle, stream, &track, data, bytes, pts_ms);
}

esp_err_t adf_lang_player_write_pcm(adf_lang_player_handle_t handle,
                                    uint16_t stream,
                                    const void *pcm,
                                    size_t bytes,
                                    uint32_t sample_rate,
                                    uint8_t channels,
                                    uint8_t bits)
{
    return adf_lang_player_write_frame(handle, stream, ADF_LANG_PLAYER_CODEC_PCM,
                                       pcm, bytes, 0, sample_rate, channels, bits);
}

#if CONFIG_ADF_LANG_PLAYLIST
esp_err_t adf_lang_player_playlist(adf_lang_player_handle_t *player, uint16_t stream, adf_lang_playlist_handle_t *out)
{
    ESP_RETURN_ON_FALSE(player && out && stream < ADF_LANG_PLAYER_MAX_STREAMS, ESP_ERR_INVALID_ARG, TAG,
                        "Invalid playlist request");
    bool prepared = *player == NULL;
    adf_lang_player_handle_t h = *player;
    if (prepared) {
        ESP_RETURN_ON_ERROR(allocate_player(&h), TAG, "Prepare player");
    } else if (h->node.closing || (h->svc && stream >= h->stream_num)) {
        return ESP_ERR_INVALID_ARG;
    }
    player_stream_ctx_t *st = &h->streams[stream];
    if (!st->playlist) {
        adf_lang_playlist_handle_t list = NULL;
        esp_err_t ret = adf_lang_playlist_create(NULL, &list);
        if (ret == ESP_OK && h->svc) {
            ret = esp_player_service_set_playlist(h->svc, stream, adf_lang_playlist_native(list));
        }
        if (ret != ESP_OK) {
            if (list) {
                (void)adf_lang_playlist_destroy(list);
            }
            if (prepared) {
                ADF_LANG_ROLLBACK_CREATE(player, h);
            }
            return ret;
        }
        pthread_mutex_lock(&h->lock);
        st->playlist = list;
        pthread_mutex_unlock(&h->lock);
    }
    *player = h;
    *out = st->playlist;
    return ESP_OK;
}
#endif  /* CONFIG_ADF_LANG_PLAYLIST */

esp_err_t adf_lang_player_open(const adf_lang_player_cfg_t *cfg, adf_lang_player_handle_t *player)
{
    ESP_RETURN_ON_FALSE(player, ESP_ERR_INVALID_ARG, TAG, "Missing player");
    if (!*player) {
        return adf_lang_player_create(cfg, player);
    }
#if CONFIG_ADF_LANG_PLAYLIST
    adf_lang_player_handle_t prepared = *player;
    ESP_RETURN_ON_FALSE(!prepared->svc && !prepared->node.closing, ESP_ERR_INVALID_STATE, TAG, "Player busy");
    adf_lang_player_cfg_t defaults = ADF_LANG_PLAYER_CFG_DEFAULT();
    unsigned count = cfg ? cfg->stream_num : defaults.stream_num;
    for (unsigned i = count; i < ADF_LANG_PLAYER_MAX_STREAMS; i++) {
        ESP_RETURN_ON_FALSE(!prepared->streams[i].playlist, ESP_ERR_INVALID_ARG, TAG, "Playlist stream out of range");
    }
    adf_lang_player_handle_t active = NULL;
    ESP_RETURN_ON_ERROR(adf_lang_player_create(cfg, &active), TAG, "Open player");
    for (size_t i = 0; i < ADF_LANG_PLAYER_MAX_STREAMS; i++) {
        adf_lang_playlist_handle_t list = prepared->streams[i].playlist;
        if (list) {
            esp_err_t ret = esp_player_service_set_playlist(active->svc, i, adf_lang_playlist_native(list));
            if (ret != ESP_OK) {
                ADF_LANG_ROLLBACK_CREATE(player, active);
                return ret;
            }
        }
    }
    for (size_t i = 0; i < active->stream_num; i++) {
        active->streams[i].playlist = prepared->streams[i].playlist;
        prepared->streams[i].playlist = NULL;
    }
    *player = active;
    ADF_LANG_ROLLBACK_CREATE(player, prepared);
    return ESP_OK;
#else
    return ESP_ERR_INVALID_STATE;
#endif  /* CONFIG_ADF_LANG_PLAYLIST */
}

esp_err_t adf_lang_player_set_repeat(adf_lang_player_handle_t handle, uint16_t stream,
                                     adf_lang_player_repeat_t mode)
{
    if (!stream_ok(handle, stream) || mode > ADF_LANG_PLAYER_REPEAT_SHUFFLE) {
        return ESP_ERR_INVALID_ARG;
    }
#if !CONFIG_ADF_LANG_PLAYLIST
    return ESP_ERR_NOT_SUPPORTED;
#else
    return esp_player_service_set_repeat_mode(handle->svc, stream, (esp_playlist_repeat_mode_t)mode);
#endif  /* !CONFIG_ADF_LANG_PLAYLIST */
}

esp_err_t adf_lang_player_play_index(adf_lang_player_handle_t handle, uint16_t stream, int index)
{
    return navigate_playlist(handle, stream, PLAYER_PLAYLIST_NAV_INDEX, index);
}

esp_err_t adf_lang_player_next(adf_lang_player_handle_t handle, uint16_t stream)
{
    return navigate_playlist(handle, stream, PLAYER_PLAYLIST_NAV_NEXT, 0);
}

esp_err_t adf_lang_player_prev(adf_lang_player_handle_t handle, uint16_t stream)
{
    return navigate_playlist(handle, stream, PLAYER_PLAYLIST_NAV_PREV, 0);
}

adf_lang_op_id_t adf_lang_player_get_current_op(adf_lang_player_handle_t handle, uint16_t stream)
{
    if (!stream_ok(handle, stream)) {
        return ADF_LANG_OP_INVALID;
    }
    pthread_mutex_lock(&handle->lock);
    adf_lang_op_id_t op = handle->streams[stream].current_op;
    pthread_mutex_unlock(&handle->lock);
    return op;
}

uint32_t adf_lang_player_get_instance_gen(adf_lang_player_handle_t handle)
{
    return (handle != NULL && !handle->node.closing) ? handle->node.gen : 0U;
}

adf_lang_node_handle_t adf_lang_player_node(adf_lang_player_handle_t handle)
{
    return (handle != NULL && !handle->node.closing && handle->svc != NULL) ? &handle->node : NULL;
}

void *adf_lang_player_native(adf_lang_player_handle_t handle)
{
    return (handle != NULL && !handle->node.closing) ? handle->svc : NULL;
}
