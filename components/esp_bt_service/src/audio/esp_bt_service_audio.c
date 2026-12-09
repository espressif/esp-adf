/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_fourcc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
#include "esp_ble_audio_tmap_api.h"
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */

#include "esp_bt_service_audio_priv.h"

static const char *TAG = "BT_SVC_AUDIO";

#define EVENT_FLUSH_MS                2000
#define DEFAULT_PLAYBACK_NOTIFY_MASK  (ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_STATUS_CHANGE \
                                       | ESP_BT_AUDIO_PLAYBACK_EVENT_TRACK_CHANGE     \
                                       | ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_POS_CHANGED)

_Static_assert(ESP_BT_AUDIO_EVENT_MIC_MUTE < BT_SERVICE_AUDIO_EVENT_STREAM_ERROR,
               "Internal audio event overlaps esp_bt_audio_event_t");

/**
 * @brief  Tracked started-stream node
 */
struct bt_service_audio_tracked {
    bt_service_audio_stream_t       stream;  /*!< Started stream snapshot */
    struct bt_service_audio_tracked *next;   /*!< Next tracked stream */
};

static void audio_reset(void *ctx);

static esp_err_t audio_init(esp_bt_service_t *service, void **out_ctx)
{
    bt_service_audio_t *audio = calloc(1, sizeof(*audio));

    ESP_RETURN_ON_FALSE(audio != NULL, ESP_ERR_NO_MEM, TAG, "Init failed: no mem");

    audio->service = service;
    audio->backend = bt_service_audio_backend_default();
    atomic_store(&audio->stopping, true);
    esp_err_t ret = bt_service_downlink_init(audio);
    if (ret == ESP_OK) {
        ret = bt_service_uplink_init(audio);
    }
    if (ret != ESP_OK) {
        bt_service_downlink_deinit(audio);
        free(audio);
        return ret;
    }
    *out_ctx = audio;
    return ESP_OK;
}

static void audio_deinit(void *ctx)
{
    bt_service_uplink_deinit(ctx);
    bt_service_downlink_deinit(ctx);
    audio_reset(ctx);
    free(ctx);
}

static esp_err_t audio_start(void *ctx)
{
    bt_service_audio_t *audio = ctx;
    esp_bt_service_t *service = audio->service;

    xSemaphoreTake(service->lock, portMAX_DELAY);
    audio->cfg = (esp_bt_audio_config_t) {
        .event_cb = bt_service_audio_event_cb,
        .event_user_ctx = audio,
        .classic = service->setup.audio.classic,
        .le = service->setup.audio.le,
    };
    xSemaphoreGive(service->lock);
    if (audio->cfg.classic.roles == 0 && audio->cfg.le.roles == 0) {
        return ESP_OK;
    }
    /* esp_bt_audio enables the AVRCP features of A2DP only when an AVRCP role is selected too. */
    if ((audio->cfg.classic.roles & (ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC | ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK)) != 0 &&
        (audio->cfg.classic.roles & (ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG)) == 0) {
        ESP_LOGW(TAG, "Start 'audio': A2DP without an AVRCP role; playback control, track metadata and absolute "
                      "volume stay unavailable");
    }

    esp_err_t ret = audio->backend->init(&audio->cfg);
    if (ret != ESP_OK) {
        /* A failed rollback can leave the package initialized; stop() retries then. */
        audio->up = (audio->backend->deinit() != ESP_OK);
        return ret;
    }
    audio->up = true;
    atomic_store(&audio->stopping, false);
    bt_service_downlink_start(audio);
    bt_service_uplink_start(audio);
    return ESP_OK;
}

static esp_err_t audio_stop(void *ctx)
{
    bt_service_audio_t *audio = ctx;
    esp_err_t ret;

    /* Retained stream handles have to go back before the package is deinitialized. */
    atomic_store(&audio->stopping, true);
    ret = bt_service_downlink_stop(audio);
    if (ret == ESP_OK) {
        ret = bt_service_uplink_stop(audio);
    }
    if (ret != ESP_OK) {
        return ret;
    }
    /* A stream event still in the queue would hand its handle to the deinitialized package. */
    ret = bt_service_event_flush(audio->service, EVENT_FLUSH_MS);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = audio->backend->deinit();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Stop failed: %s", esp_err_to_name(ret));
        return ret;
    }
    audio->up = false;
    return ESP_OK;
}

static bool audio_is_up(void *ctx)
{
    return ((bt_service_audio_t *)ctx)->up;
}

static bool audio_uses_classic(void *ctx)
{
    return ((bt_service_audio_t *)ctx)->cfg.classic.roles != 0;
}

static bool is_broadcast_source_only(const esp_bt_audio_le_cfg_t *le)
{
    if (le->roles == 0) {
        return false;
    }
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
    if (le->user_case == ESP_BT_AUDIO_LE_USER_CASE_TMAP) {
        return le->roles == ESP_BLE_AUDIO_TMAP_ROLE_BMS;
    }
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */
    return le->roles == ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE;
}

static esp_err_t audio_apply_visibility(void *ctx, bool connectable, bool discoverable)
{
    bt_service_audio_t *audio = ctx;

    if (audio->cfg.le.roles == 0) {
        return ESP_OK;
    }
    bool enable = is_broadcast_source_only(&audio->cfg.le) ? (connectable || discoverable) : connectable;
    esp_err_t ret = audio->backend->le_set_advertising(enable);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Set LE advertising failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static void audio_reset(void *ctx)
{
    bt_service_audio_t *audio = ctx;

    while (audio->tracked != NULL) {
        bt_service_audio_tracked_t *next = audio->tracked->next;
        free(audio->tracked);
        audio->tracked = next;
    }
    audio->tracked = NULL;
}

static bt_service_audio_stream_t *tracked_find(bt_service_audio_t *audio, esp_bt_audio_stream_handle_t handle)
{
    for (bt_service_audio_tracked_t *node = audio->tracked; node != NULL; node = node->next) {
        if (node->stream.handle == handle) {
            return &node->stream;
        }
    }
    return NULL;
}

static void tracked_add(bt_service_audio_t *audio, const bt_service_audio_stream_t *stream)
{
    bt_service_audio_stream_t *existing = tracked_find(audio, stream->handle);
    if (existing != NULL) {
        *existing = *stream;
        return;
    }
    bt_service_audio_tracked_t *node = heap_caps_malloc_prefer(sizeof(*node), 2,
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                               MALLOC_CAP_DEFAULT);
    if (node == NULL) {
        ESP_LOGW(TAG, "Track stream failed: no mem");
        return;
    }
    node->stream = *stream;
    node->next = audio->tracked;
    audio->tracked = node;
}

static void tracked_remove(bt_service_audio_t *audio, esp_bt_audio_stream_handle_t handle)
{
    bt_service_audio_tracked_t **link = &audio->tracked;
    while (*link != NULL) {
        bt_service_audio_tracked_t *node = *link;
        if (node->stream.handle == handle) {
            *link = node->next;
            free(node);
            return;
        }
        link = &node->next;
    }
}

static esp_media_stream_id_t stream_of(esp_bt_audio_stream_dir_t direction, uint32_t context)
{
    bool voice = (context & ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL) != 0;

    if (direction == ESP_BT_AUDIO_STREAM_DIR_SOURCE) {
        return voice ? ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE : ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA;
    }
    return voice ? ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE : ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA;
}

static uint32_t codec_fourcc(esp_bt_audio_stream_codec_type_t codec)
{
    switch (codec) {
        case ESP_BT_AUDIO_STREAM_CODEC_SBC:
            return ESP_FOURCC_SBC;
        case ESP_BT_AUDIO_STREAM_CODEC_AAC:
            return ESP_FOURCC_AAC;
        case ESP_BT_AUDIO_STREAM_CODEC_LC3:
            return ESP_FOURCC_LC3;
        default:
            return 0;
    }
}

static void dispatch_profile_state(esp_bt_service_t *service, const uint8_t *data, uint16_t size)
{
    esp_bt_audio_event_classic_profile_st_t st;
    esp_bt_service_audio_profile_state_payload_t payload = {0};

    if (size != sizeof(st)) {
        return;
    }
    memcpy(&st, data, sizeof(st));
    payload.role = st.role;
    payload.state = st.state;
    payload.reason = st.reason;
    /* Classic events carry the address MSB first. */
    bt_service_addr_to_str(payload.addr, st.addr, false);
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE, &payload, sizeof(payload));
    if (st.state == ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED) {
        bt_service_peer_state(service, ESP_BT_SERVICE_TECH_CLASSIC, payload.addr, st.role, true, ESP_OK);
    } else if (st.state == ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_DISCONNECTED) {
        bt_service_peer_state(service, ESP_BT_SERVICE_TECH_CLASSIC, payload.addr, st.role, false, (esp_err_t)st.reason);
    }
}

static void dispatch_le_peer_state(esp_bt_service_t *service, const uint8_t *data, uint16_t size)
{
    esp_bt_audio_event_le_peer_st_t st;
    esp_bt_service_audio_le_peer_payload_t payload = {0};

    if (size != sizeof(st)) {
        return;
    }
    memcpy(&st, data, sizeof(st));
    payload.state = st.state;
    payload.conn_handle = st.conn_handle;
    payload.reason = st.reason;
    /* LE events carry the address LSB first. */
    bt_service_addr_to_str(payload.addr, st.addr, true);
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE, &payload, sizeof(payload));
    bool up = (st.state == ESP_BT_AUDIO_LE_PEER_STATE_ACL_CONNECTED) || (st.state == ESP_BT_AUDIO_LE_PEER_STATE_SECURED);
    bool down = (st.state == ESP_BT_AUDIO_LE_PEER_STATE_DISCONNECTED) || (st.state == ESP_BT_AUDIO_LE_PEER_STATE_FAILED);
    if (up || down) {
        bt_service_peer_state(service, ESP_BT_SERVICE_TECH_LE, payload.addr, 0, up, (esp_err_t)st.reason);
    }
}

static void dispatch_stream_state(esp_bt_service_t *service, bt_service_audio_t *audio, const uint8_t *data,
                                  uint16_t size)
{
    bt_service_audio_stream_t stream;
    esp_bt_service_audio_stream_payload_t payload = {0};

    if (size != sizeof(stream)) {
        return;
    }
    memcpy(&stream, data, sizeof(stream));
    if (stream.state == ESP_BT_AUDIO_STREAM_STATE_ALLOCATED) {
        return;
    }
    bool started = (stream.state == ESP_BT_AUDIO_STREAM_STATE_STARTED);
    if (started) {
        tracked_add(audio, &stream);
        /* Takes over the retained handle; the event is published even when the audio cannot be carried. */
        if (stream.direction == ESP_BT_AUDIO_STREAM_DIR_SOURCE) {
            bt_service_uplink_stream_started(audio, &stream);
        } else {
            bt_service_downlink_stream_started(audio, &stream);
        }
    } else {
        bt_service_downlink_stream_ended(audio, stream.handle);
        bt_service_uplink_stream_ended(audio, stream.handle);
        bt_service_audio_stream_t *known = tracked_find(audio, stream.handle);
        if (known == NULL) {
            /* RELEASED follows STOPPED; both must not report the same end twice. */
            return;
        }
        stream = *known;
        tracked_remove(audio, stream.handle);
    }
    payload.stream = stream_of(stream.direction, stream.context);
    payload.profile = stream.profile;
    payload.direction = stream.direction;
    payload.context = stream.context;
    payload.codec = codec_fourcc(stream.codec_type);
    payload.sample_rate = stream.sample_rate;
    payload.channels = (uint8_t)stream.channels;
    payload.bits = (uint8_t)stream.bits;
    payload.locations = stream.locations;
    uint16_t event = started ? ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED : ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED;
    bt_service_publish(service, event, &payload, sizeof(payload));
}

/* The event callback already queued these events as service payloads. */
static void dispatch_payload(esp_bt_service_t *service, uint16_t event, const uint8_t *data, uint16_t size,
                             size_t payload_size)
{
    if (size == payload_size) {
        bt_service_publish(service, event, data, size);
    }
}

static void dispatch_le_remote_capability(esp_bt_service_t *service, bt_service_audio_t *audio, const uint8_t *data,
                                          uint16_t size)
{
    esp_bt_service_audio_le_remote_capability_payload_t payload;

    if (size != sizeof(payload)) {
        return;
    }
    memcpy(&payload, data, sizeof(payload));
    bt_service_publish(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY, &payload, sizeof(payload));
    if (payload.capability == ESP_BT_AUDIO_LE_REMOTE_CAPABILITY_MCS_SERVER
        && payload.state == ESP_BT_AUDIO_LE_CAPABILITY_STATE_AVAILABLE
        && audio->backend->playback_reg_notifications != NULL) {
        esp_err_t ret = audio->backend->playback_reg_notifications(DEFAULT_PLAYBACK_NOTIFY_MASK);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Register LE playback notifications failed: %s", esp_err_to_name(ret));
        }
    }
}

static void audio_dispatch(esp_bt_service_t *service, void *ctx, uint8_t event, const uint8_t *data, uint16_t size)
{
    bt_service_audio_t *audio = ctx;

    switch (event) {
        case ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG:
            dispatch_profile_state(service, data, size);
            break;
        case ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG:
            dispatch_le_peer_state(service, data, size);
            break;
        case ESP_BT_AUDIO_EVENT_LE_SERVICE_DISCOVERY_STATE_CHG:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY, data, size,
                             sizeof(esp_bt_service_audio_le_service_discovery_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITY_STATE_CHG:
            dispatch_le_remote_capability(service, audio, data, size);
            break;
        case ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITIES_COMPLETE:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE, data, size,
                             sizeof(esp_bt_service_audio_le_remote_capabilities_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_BIG_SYNC_LOST:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST, NULL, size, 0);
            break;
        case ESP_BT_AUDIO_EVENT_PA_SYNC_LOST:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST, NULL, size, 0);
            break;
        case ESP_BT_AUDIO_EVENT_UNICAST_REJECTED:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED, data, size,
                             sizeof(esp_bt_service_audio_le_unicast_rejected_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_MIC_MUTE:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE, data, size,
                             sizeof(esp_bt_service_audio_mic_mute_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG:
            dispatch_stream_state(service, audio, data, size);
            break;
        case ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD, data, size,
                             sizeof(esp_bt_service_audio_media_cmd_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_PLAYBACK_STATUS_CHG:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS, data, size,
                             sizeof(esp_bt_service_audio_playback_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA, data, size,
                             sizeof(esp_bt_service_audio_metadata_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_VOLUME, data, size,
                             sizeof(esp_bt_service_audio_volume_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_VOL_RELATIVE:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP, data, size,
                             sizeof(esp_bt_service_audio_volume_step_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS, data, size,
                             sizeof(esp_bt_service_audio_tel_status_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_CALL_STATE_CHG:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE, data, size,
                             sizeof(esp_bt_service_audio_call_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_PHONEBOOK_COUNT:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT, data, size,
                             sizeof(esp_bt_service_audio_phonebook_count_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_PHONEBOOK_ENTRY:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY, data, size,
                             sizeof(esp_bt_service_audio_phonebook_entry_payload_t));
            break;
        case BT_SERVICE_AUDIO_EVENT_STREAM_ERROR:
            dispatch_payload(service, ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR, data, size,
                             sizeof(esp_bt_service_audio_stream_error_payload_t));
            break;
        default:
            break;
    }
}

static esp_err_t audio_get_provider(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                                    esp_media_provider_t *out_provider)
{
    return bt_service_downlink_get_provider(ctx, stream, out_provider);
}

static esp_err_t audio_set_request(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                                   const esp_media_service_request_t *request)
{
    return bt_service_downlink_set_request(ctx, stream, request);
}

static esp_err_t audio_set_provider(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                                    const esp_media_provider_t *provider)
{
    return bt_service_uplink_set_provider(ctx, stream, provider);
}

static esp_err_t audio_get_request(esp_bt_service_t *service, void *ctx, esp_media_stream_id_t stream,
                                   esp_media_service_request_t *request)
{
    return bt_service_uplink_get_request(ctx, stream, request);
}

static const char *audio_event_to_name(uint16_t event)
{
    switch (event) {
        case ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE:
            return "AUDIO_PROFILE_STATE";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE:
            return "AUDIO_LE_PEER_STATE";
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED:
            return "AUDIO_STREAM_STARTED";
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED:
            return "AUDIO_STREAM_STOPPED";
        case ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD:
            return "AUDIO_MEDIA_CMD";
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS:
            return "AUDIO_PLAYBACK_STATUS";
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA:
            return "AUDIO_PLAYBACK_METADATA";
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME:
            return "AUDIO_VOLUME";
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP:
            return "AUDIO_VOLUME_STEP";
        case ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE:
            return "AUDIO_CALL_STATE";
        case ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS:
            return "AUDIO_TEL_STATUS";
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT:
            return "AUDIO_PHONEBOOK_COUNT";
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY:
            return "AUDIO_PHONEBOOK_ENTRY";
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR:
            return "AUDIO_STREAM_ERROR";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY:
            return "AUDIO_LE_SERVICE_DISCOVERY";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY:
            return "AUDIO_LE_REMOTE_CAPABILITY";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE:
            return "AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST:
            return "AUDIO_LE_BIG_SYNC_LOST";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST:
            return "AUDIO_LE_PA_SYNC_LOST";
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED:
            return "AUDIO_LE_UNICAST_REJECTED";
        case ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE:
            return "AUDIO_MIC_MUTE";
        default:
            return NULL;
    }
}

const bt_service_module_ops_t esp_bt_service_audio_module = {
    .name             = "audio",
    .init             = audio_init,
    .deinit           = audio_deinit,
    .start            = audio_start,
    .stop             = audio_stop,
    .is_up            = audio_is_up,
    .uses_classic     = audio_uses_classic,
    .apply_visibility = audio_apply_visibility,
    .reset            = audio_reset,
    .dispatch         = audio_dispatch,
    .event_to_name    = audio_event_to_name,
    .get_provider     = audio_get_provider,
    .set_request      = audio_set_request,
    .set_provider     = audio_set_provider,
    .get_request      = audio_get_request,
};
