/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"

#include "esp_bt_service_audio_priv.h"

static const char *TAG = "BT_SVC_AUDIO_EVT";

_Static_assert(sizeof(bt_service_audio_stream_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "Stream snapshot does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_metadata_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "Metadata payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_call_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "Call payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_phonebook_entry_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "Phonebook entry payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_le_service_discovery_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "LE service discovery payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_le_remote_capability_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "LE remote capability payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_le_remote_capabilities_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "LE remote capabilities payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_le_unicast_rejected_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "LE unicast rejected payload does not fit in one event message");
_Static_assert(sizeof(esp_bt_service_audio_mic_mute_payload_t) <= ESP_BT_SERVICE_MSG_DATA_MAX,
               "MIC mute payload does not fit in one event message");

static void copy_text(char *dst, size_t size, const char *src)
{
    if (src != NULL) {
        strlcpy(dst, src, size);
    } else {
        dst[0] = '\0';
    }
}

static esp_bt_service_audio_pb_kind_t history_kind(const char *property)
{
    if (property == NULL) {
        return ESP_BT_SERVICE_AUDIO_CALL_OTHER;
    }
    if (strncasecmp(property, "RECEIVED", 8) == 0) {
        return ESP_BT_SERVICE_AUDIO_CALL_INCOMING;
    }
    if (strncasecmp(property, "DIALED", 6) == 0) {
        return ESP_BT_SERVICE_AUDIO_CALL_OUTGOING;
    }
    if (strncasecmp(property, "MISSED", 6) == 0) {
        return ESP_BT_SERVICE_AUDIO_CALL_MISSED;
    }
    return ESP_BT_SERVICE_AUDIO_CALL_OTHER;
}

static void snapshot_phonebook(const esp_bt_audio_pb_entry_t *entry, esp_bt_service_audio_pb_kind_t kind,
                               const char *time, esp_bt_service_audio_phonebook_entry_payload_t *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = kind;
    const char *first = entry->name.first_name ? entry->name.first_name : "";
    const char *last = entry->name.last_name ? entry->name.last_name : "";
    if (entry->fullname != NULL && entry->fullname[0] != '\0') {
        strlcpy(out->name, entry->fullname, sizeof(out->name));
    } else if (first[0] != '\0' && last[0] != '\0') {
        snprintf(out->name, sizeof(out->name), "%s %s", first, last);
    } else {
        strlcpy(out->name, (first[0] != '\0') ? first : last, sizeof(out->name));
    }
    if (entry->tel_count > 0 && entry->tel != NULL) {
        copy_text(out->number, sizeof(out->number), entry->tel[0].number);
    }
    copy_text(out->time, sizeof(out->time), time);
}

void bt_service_audio_event_cb(esp_bt_audio_event_t event, void *data, void *ctx)
{
    bt_service_audio_t *audio = ctx;

    if (audio == NULL) {
        return;
    }
    esp_bt_service_t *service = audio->service;
    if (event == ESP_BT_AUDIO_EVENT_BIG_SYNC_LOST || event == ESP_BT_AUDIO_EVENT_PA_SYNC_LOST) {
        bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, NULL, 0);
        return;
    }
    if (data == NULL) {
        return;
    }
    switch (event) {
        case ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG:
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, data,
                            sizeof(esp_bt_audio_event_classic_profile_st_t));
            break;
        case ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG:
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, data,
                            sizeof(esp_bt_audio_event_le_peer_st_t));
            break;
        case ESP_BT_AUDIO_EVENT_LE_SERVICE_DISCOVERY_STATE_CHG: {
            const esp_bt_audio_event_le_service_discovery_st_t *st = data;
            esp_bt_service_audio_le_service_discovery_payload_t payload = {
                .conn_handle = st->conn_handle,
                .state = st->state,
                .status = st->status,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITY_STATE_CHG: {
            const esp_bt_audio_event_le_remote_capability_st_t *st = data;
            esp_bt_service_audio_le_remote_capability_payload_t payload = {
                .conn_handle = st->conn_handle,
                .capability = st->capability,
                .state = st->state,
                .status = st->status,
                .data = st->data,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITIES_COMPLETE:
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, data,
                            sizeof(esp_bt_service_audio_le_remote_capabilities_payload_t));
            break;
        case ESP_BT_AUDIO_EVENT_UNICAST_REJECTED: {
            const esp_bt_audio_event_unicast_rejected_t *st = data;
            esp_bt_service_audio_le_unicast_rejected_payload_t payload = {
                .conn_handle = st->conn_handle,
                .reason = st->reason,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_MIC_MUTE: {
            const esp_bt_audio_event_mic_mute_t *st = data;
            esp_bt_service_audio_mic_mute_payload_t payload = {
                .mute = st->mute,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG: {
            esp_bt_audio_event_stream_st_t *st = data;
            bt_service_audio_stream_t stream = {.handle = st->stream_handle, .state = st->state};
            /* The stream handle is borrowed: whatever the event needs is read here. */
            if (st->state == ESP_BT_AUDIO_STREAM_STATE_STOPPED ||
                st->state == ESP_BT_AUDIO_STREAM_STATE_RELEASED) {
                if (!bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &stream, sizeof(stream))) {
                    ESP_LOGW(TAG, "Post stream end: event queue full, state %d dropped", (int)st->state);
                }
                break;
            }
            if (audio->backend->stream_snapshot(st->stream_handle, &stream) != ESP_OK) {
                break;
            }
            if (stream.codec_cfg_size > sizeof(stream.codec_cfg)) {
                ESP_LOGW(TAG, "Post stream state: codec config size %" PRIu32 " exceeds %zu",
                         stream.codec_cfg_size, sizeof(stream.codec_cfg));
                break;
            }
            stream.state = st->state;
            if (st->state == ESP_BT_AUDIO_STREAM_STATE_STARTED && !atomic_load(&audio->stopping)) {
                stream.retained = (audio->backend->stream_retain(st->stream_handle) == ESP_OK);
            }
            if (!bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &stream, sizeof(stream)) &&
                stream.retained) {
                esp_err_t ret = audio->backend->stream_release(st->stream_handle);
                if (ret != ESP_OK) {
                    ESP_LOGW(TAG, "Post stream start: event queue full, release failed (%s)", esp_err_to_name(ret));
                } else {
                    ESP_LOGW(TAG, "Post stream start: event queue full, retained stream released");
                }
            }
            break;
        }
        case ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD: {
            esp_bt_service_audio_media_cmd_payload_t payload = {
                .cmd = ((const esp_bt_audio_event_media_ctrl_t *)data)->cmd,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_PLAYBACK_STATUS_CHG: {
            const esp_bt_audio_event_playback_st_t *st = data;
            esp_bt_service_audio_playback_payload_t payload = {
                .event = st->event,
                .status = st->evt_param.play_status,
                .position_ms = st->evt_param.position,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA: {
            const esp_bt_audio_event_playback_metadata_t *meta = data;
            esp_bt_service_audio_metadata_payload_t payload = {0};
            /* Cover art is an image, which a text field cannot carry. */
            if (meta->value == NULL || (meta->type & ESP_BT_AUDIO_PLAYBACK_METADATA_COVER_ART) != 0) {
                return;
            }
            payload.type = meta->type;
            size_t copy = (meta->length < sizeof(payload.value)) ? meta->length : sizeof(payload.value) - 1;
            memcpy(payload.value, meta->value, copy);
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE: {
            const esp_bt_audio_event_vol_absolute_t *vol = data;
            esp_bt_service_audio_volume_payload_t payload = {
                .context = vol->context,
                .mute = vol->mute,
                .volume = vol->vol,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_VOL_RELATIVE: {
            const esp_bt_audio_event_vol_relative_t *vol = data;
            esp_bt_service_audio_volume_step_payload_t payload = {
                .context = vol->context,
                .up = vol->up_down,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG: {
            const esp_bt_audio_event_tel_status_chg_t *st = data;
            esp_bt_service_audio_tel_status_payload_t payload = {
                .tech = st->tech,
                .type = st->type,
            };
            switch (st->type) {
                case ESP_BT_AUDIO_TEL_STATUS_BATTERY:
                    payload.battery = st->data.battery.level;
                    break;
                case ESP_BT_AUDIO_TEL_STATUS_SIGNAL_STRENGTH:
                    payload.signal = st->data.signal_strength.value;
                    break;
                case ESP_BT_AUDIO_TEL_STATUS_ROAMING:
                    payload.active = st->data.roaming.active;
                    break;
                case ESP_BT_AUDIO_TEL_STATUS_NETWORK:
                    payload.active = st->data.network.available;
                    break;
                case ESP_BT_AUDIO_TEL_STATUS_OPERATOR:
                    copy_text(payload.operator, sizeof(payload.operator), st->data.operator_name.name);
                    break;
                default:
                    return;
            }
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_CALL_STATE_CHG: {
            const esp_bt_audio_event_call_state_t *st = data;
            esp_bt_service_audio_call_payload_t payload = {
                .tech = st->tech,
                .direction = st->dir,
                .state = st->state,
                .index = st->idx,
            };
            strlcpy(payload.uri, st->uri, sizeof(payload.uri));
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_PHONEBOOK_COUNT: {
            esp_bt_service_audio_phonebook_count_payload_t payload = {
                .count = *(const uint16_t *)data,
            };
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_PHONEBOOK_ENTRY: {
            esp_bt_service_audio_phonebook_entry_payload_t payload;
            snapshot_phonebook(data, ESP_BT_SERVICE_AUDIO_PHONEBOOK, NULL, &payload);
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)event, &payload, sizeof(payload));
            break;
        }
        case ESP_BT_AUDIO_EVENT_PHONEBOOK_HISTORY: {
            const esp_bt_audio_pb_history_t *history = data;
            esp_bt_service_audio_phonebook_entry_payload_t payload;
            snapshot_phonebook(&history->entry, history_kind(history->property), history->timestamp, &payload);
            bt_service_post(service, BT_SERVICE_MODULE_AUDIO, (uint8_t)ESP_BT_AUDIO_EVENT_PHONEBOOK_ENTRY, &payload,
                            sizeof(payload));
            break;
        }
        default:
            return;
    }
}
