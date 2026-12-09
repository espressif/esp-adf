/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_check.h"
#include "esp_cli_service.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_media_service.h"
#include "esp_service.h"
#include "esp_service_manager.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_mcp.h"
#include "esp_bt_service_ops.h"

#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
#include "esp_ble_audio_defs.h"
#include "esp_ble_audio_tmap_api.h"
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */

#include "esp_audio_capture_service.h"
#include "esp_audio_capture_service_setup.h"
#include "esp_board_manager_includes.h"
#include "esp_capture_service_ops.h"
#include "esp_codec_dev.h"
#include "esp_player_service.h"
#include "esp_player_service_playback.h"
#include "esp_player_service_setup.h"

#include "bt_audio_sink_demo.h"

#define DISCOVERY_MARGIN_MS 5000
#define PLAYER_STREAM_MEDIA 0
#define PLAYER_STREAM_VOICE 1

/**
 * @brief  What the audio sink demo brings up
 */
// clang-format off
struct bt_audio_sink_demo {
    esp_bt_service_t      *bt;            /*!< Bluetooth service handle */
    esp_service_manager_t *manager;       /*!< Registry that exposes MCP tools */
    esp_cli_service_t     *cli;           /*!< Interactive serial terminal */
    esp_player_service_t  *player;        /*!< Received audio player */
    esp_capture_service_t *capture;       /*!< Call uplink microphone capture */
    void                  *codec_dev;     /*!< Board DAC codec handle */
    bool                   board_inited;    /*!< Board manager initialization state */
#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
    uint8_t                le_ch_mode;      /*!< LE channel mode */
#endif                                      /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */
    bool                   bt_started_once; /*!< Tracks initial BT service startup */
    volatile uint8_t       ended;           /*!< Completed discovery technology bits */
    bool                   stopping;        /*!< Service shutdown state */
};
// clang-format on

static const char *TAG = "BT_SINK_DEMO";

static const char *error_cause(esp_bt_service_audio_stream_error_t error)
{
    switch (error) {
        case ESP_BT_SERVICE_AUDIO_STREAM_ERROR_NO_SOURCE:
            return "no PCM source delivers to the stream";
        case ESP_BT_SERVICE_AUDIO_STREAM_ERROR_FORMAT:
            return "the source does not deliver the PCM the stream needs";
        case ESP_BT_SERVICE_AUDIO_STREAM_ERROR_ENCODE:
            return "the codec is not supported or the encoder failed";
        case ESP_BT_SERVICE_AUDIO_STREAM_ERROR_SEND:
            return "esp_bt_audio takes no audio for the stream";
        default:
            return "unknown";
    }
}

static void on_bt_event(const adf_event_t *event, void *ctx)
{
    bt_audio_sink_demo_t *demo = ctx;
    const char *name = NULL;

    if (demo == NULL || event == NULL ||
        esp_service_get_event_name(ESP_SERVICE_BASE(demo->bt), event->event_id, &name) != ESP_OK) {
        return;
    }
    const void *payload = (event->payload_len > 0) ? event->payload : NULL;
    if (payload == NULL) {
        ESP_LOGI(TAG, "%s", name);
        return;
    }
    switch (event->event_id) {
        case ESP_BT_SERVICE_EVENT_DEVICE_FOUND: {
            const esp_bt_service_device_found_payload_t *found = payload;
            if (found->le_audio.is_le_audio) {
                ESP_LOGI(TAG,
                         "%s %s name='%s' rssi=%d pacs=%d bass=%d tmap=0x%x "
                         "bcast_id=0x%" PRIx32 " bcast_name='%s'",
                         name, found->addr, found->name, found->rssi, (int)found->le_audio.pacs_included,
                         (int)found->le_audio.bass_included, (unsigned)found->le_audio.tmap_role,
                         found->le_audio.broadcast_id, found->le_audio.broadcast_name);
            } else {
                ESP_LOGI(TAG, "%s %s name='%s' rssi=%d", name, found->addr, found->name, found->rssi);
            }
            break;
        }
        case ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED: {
            const esp_bt_service_discovery_stopped_payload_t *stopped = payload;
            ESP_LOGI(TAG, "%s tech=0x%x error=%s", name, (unsigned)stopped->tech, esp_err_to_name(stopped->reason));
            demo->ended |= (uint8_t)stopped->tech;
            break;
        }
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED: {
            const esp_bt_service_peer_payload_t *peer = payload;
            ESP_LOGI(TAG, "%s tech=0x%x addr=%s roles=0x%" PRIx32, name, (unsigned)peer->tech, peer->addr, peer->roles);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE: {
            const esp_bt_service_audio_profile_state_payload_t *state = payload;
            ESP_LOGI(TAG, "%s profile=0x%x state=%d addr=%s", name, (unsigned)state->role, (int)state->state,
                     state->addr);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE: {
            const esp_bt_service_audio_le_peer_payload_t *state = payload;
            ESP_LOGI(TAG, "%s state=%d addr=%s", name, (int)state->state, state->addr);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED:
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED: {
            const esp_bt_service_audio_stream_payload_t *stream = payload;
            ESP_LOGI(TAG, "%s stream=%u profile=%d codec=0x%08" PRIx32 " rate=%" PRIu32 " loc=0x%" PRIx32, name,
                     (unsigned)stream->stream, (int)stream->profile, stream->codec, stream->sample_rate,
                     stream->locations);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD: {
            const esp_bt_service_audio_media_cmd_payload_t *cmd = payload;
            ESP_LOGI(TAG, "%s cmd=%d", name, (int)cmd->cmd);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS: {
            const esp_bt_service_audio_playback_payload_t *status = payload;
            ESP_LOGI(TAG, "%s change=0x%x status=%u position=%u", name, (unsigned)status->event,
                     (unsigned)status->status, (unsigned)status->position_ms);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA: {
            const esp_bt_service_audio_metadata_payload_t *meta = payload;
            ESP_LOGI(TAG, "%s type=0x%x value='%s'", name, (unsigned)meta->type, meta->value);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME: {
            const esp_bt_service_audio_volume_payload_t *vol = payload;
            ESP_LOGI(TAG, "%s mute=%d volume=%u", name, (int)vol->mute, (unsigned)vol->volume);
            if (demo->player != NULL && demo->codec_dev != NULL) {
                uint8_t out_vol = vol->mute ? 0 : (uint8_t)((vol->volume > 100) ? 100 : vol->volume);
                esp_player_service_set_output_volume(demo->player, out_vol);
            }
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP: {
            const esp_bt_service_audio_volume_step_payload_t *step = payload;
            ESP_LOGI(TAG, "%s up=%d", name, (int)step->up);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE: {
            const esp_bt_service_audio_call_payload_t *call = payload;
            ESP_LOGI(TAG, "%s state=%d index=%u", name, (int)call->state, (unsigned)call->index);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS: {
            const esp_bt_service_audio_tel_status_payload_t *tel = payload;
            ESP_LOGI(TAG, "%s type=%d sig=%d bat=%u act=%d op='%s'", name, (int)tel->type, (int)tel->signal,
                     (unsigned)tel->battery, (int)tel->active, tel->operator);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT: {
            const esp_bt_service_audio_phonebook_count_payload_t *pb = payload;
            ESP_LOGI(TAG, "%s count=%u", name, (unsigned)pb->count);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY: {
            const esp_bt_service_audio_phonebook_entry_payload_t *entry = payload;
            ESP_LOGI(TAG, "%s kind=%d name='%s' number='%s'", name, (int)entry->kind, entry->name, entry->number);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR: {
            const esp_bt_service_audio_stream_error_payload_t *error = payload;
            ESP_LOGW(TAG, "%s stream=%u: %s", name, (unsigned)error->stream, error_cause(error->error));
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY: {
            const esp_bt_service_audio_le_service_discovery_payload_t *disc = payload;
            ESP_LOGI(TAG, "%s handle=%u state=%d status=%" PRId32, name, disc->conn_handle, (int)disc->state,
                     disc->status);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY: {
            const esp_bt_service_audio_le_remote_capability_payload_t *cap = payload;
            ESP_LOGI(TAG, "%s handle=%u cap=0x%x state=%d", name, cap->conn_handle, (unsigned)cap->capability,
                     (int)cap->state);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE: {
            const esp_bt_service_audio_le_remote_capabilities_payload_t *caps = payload;
            ESP_LOGI(TAG, "%s handle=%u avail=0x%" PRIx32 " tmap=0x%" PRIx32, name, caps->conn_handle, caps->available,
                     caps->tmap_role_mask);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED: {
            const esp_bt_service_audio_le_unicast_rejected_payload_t *rej = payload;
            ESP_LOGW(TAG, "%s handle=%u reason=%d", name, rej->conn_handle, (int)rej->reason);
            break;
        }
        case ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE: {
            const esp_bt_service_audio_mic_mute_payload_t *mic = payload;
            ESP_LOGI(TAG, "%s mute=%d", name, (int)mic->mute);
            break;
        }
        default:
            ESP_LOGI(TAG, "%s", name);
            break;
    }
}

static esp_err_t on_player_event(const esp_player_service_event_msg_t *msg, void *ctx)
{
    const char *name = NULL;

    switch (msg->type) {
        case ESP_PLAYER_SERVICE_EVENT_PLAYED:
            name = "PLAYER_PLAYED";
            break;
        case ESP_PLAYER_SERVICE_EVENT_FINISHED:
            name = "PLAYER_FINISHED";
            break;
        case ESP_PLAYER_SERVICE_EVENT_ERROR:
            name = "PLAYER_ERROR";
            break;
        default:
            return ESP_OK;
    }
    ESP_LOGI(TAG, "%s stream=%u", name, (unsigned)msg->stream);
    return ESP_OK;
}

static esp_err_t link_downlink_streams(bt_audio_sink_demo_t *demo)
{
    ESP_RETURN_ON_ERROR(esp_media_service_link(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                               ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_MEDIA),
                        TAG, "Link media failed");
    return esp_media_service_link(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                  ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_VOICE);
}

static void on_player_state(const adf_event_t *event, void *ctx)
{
    bt_audio_sink_demo_t *demo = ctx;
    const esp_service_state_changed_payload_t *state = event->payload;

    if (demo->stopping || event->payload_len != sizeof(*state) || state->new_state != ESP_SERVICE_STATE_INITIALIZED) {
        return;
    }
    esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                             ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_MEDIA);
    esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                             ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_VOICE);
    esp_err_t ret = link_downlink_streams(demo);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Link streams again failed: %s", esp_err_to_name(ret));
    }
}

static esp_err_t create_player(bt_audio_sink_demo_t *demo)
{
    esp_player_service_cfg_t cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 2;
    ESP_RETURN_ON_ERROR(esp_player_service_create(&cfg, &demo->player), TAG, "Create player failed");

    esp_player_service_setup_t setup = ESP_PLAYER_SERVICE_SETUP_DEFAULT();
    dev_audio_codec_handles_t *dac = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, (void **)&dac), TAG,
                        "Get board DAC failed");
    ESP_RETURN_ON_FALSE(dac != NULL && dac->codec_dev != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "Board DAC codec is unavailable");
    demo->codec_dev = dac->codec_dev;
    setup.codec_dev = demo->codec_dev;
    ESP_RETURN_ON_ERROR(esp_player_service_apply_setup(demo->player, &setup), TAG, "Setup player failed");
    ESP_RETURN_ON_ERROR(esp_player_service_set_output_volume(demo->player, 75), TAG, "Set output volume failed");

    esp_player_mix_cfg_t media = {
        .active_gain = 1.0f,
        .duck_gain = 0.5f,
        .transition_ms = 50,
        .priority = ESP_PLAYER_PRIO_BACKGROUND,
        .preempt_mode = ESP_PLAYER_PREEMPT_COEXIST,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    esp_player_mix_cfg_t voice = {
        .active_gain = 1.0f,
        .duck_gain = 1.0f,
        .transition_ms = 20,
        .priority = ESP_PLAYER_PRIO_URGENT,
        .preempt_mode = ESP_PLAYER_PREEMPT_EXCLUSIVE,
        .on_preempt = ESP_PLAYER_ON_PREEMPT_DROP,
    };
    ESP_RETURN_ON_ERROR(esp_player_service_set_mix_cfg(demo->player, PLAYER_STREAM_MEDIA, &media), TAG,
                        "Mix config of media failed");
    ESP_RETURN_ON_ERROR(esp_player_service_set_mix_cfg(demo->player, PLAYER_STREAM_VOICE, &voice), TAG,
                        "Mix config of call audio failed");
    ESP_RETURN_ON_ERROR(esp_player_service_set_event_cb(demo->player, on_player_event, demo), TAG,
                        "Player events failed");

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_SERVICE_EVENT_STATE_CHANGED;
    info.handler = on_player_state;
    info.handler_ctx = demo;
    ESP_RETURN_ON_ERROR(esp_service_event_subscribe(ESP_SERVICE_BASE(demo->player), &info), TAG, "Player state failed");

    return link_downlink_streams(demo);
}

static esp_err_t link_voice_uplink(bt_audio_sink_demo_t *demo)
{
    esp_media_service_unlink(ESP_SERVICE_BASE(demo->capture), 0, ESP_SERVICE_BASE(demo->bt),
                             ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE);
    return esp_media_service_link(ESP_SERVICE_BASE(demo->capture), 0, ESP_SERVICE_BASE(demo->bt),
                                  ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE);
}

static void on_bt_state(const adf_event_t *event, void *ctx)
{
    bt_audio_sink_demo_t *demo = ctx;
    const esp_service_state_changed_payload_t *state = event->payload;

    if (demo->stopping || event->payload_len != sizeof(*state) || state->new_state != ESP_SERVICE_STATE_RUNNING) {
        return;
    }
    if (!demo->bt_started_once) {
        demo->bt_started_once = true;
        return;
    }
    esp_err_t ret = esp_capture_service_enable_stream(demo->capture, 0, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Restore voice uplink failed: %s", esp_err_to_name(ret));
    }
}

static esp_err_t create_mic_capture(bt_audio_sink_demo_t *demo)
{
    dev_audio_codec_handles_t *adc = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_ADC, (void **)&adc), TAG,
                        "Get board ADC failed");
    ESP_RETURN_ON_FALSE(adc != NULL && adc->codec_dev != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "Board ADC codec is unavailable");
    ESP_RETURN_ON_ERROR(esp_codec_dev_set_in_gain(adc->codec_dev, 30.0f), TAG, "Set input gain failed");

    esp_audio_capture_service_cfg_t cfg = ESP_AUDIO_CAPTURE_SERVICE_CFG_DEFAULT();
    cfg.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_ADC;
    cfg.max_stream_num = 1;
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_create(&cfg, &demo->capture), TAG, "Create mic capture failed");

    esp_audio_capture_service_setup_t setup = {
        .stream_num = 1,
        .fixed_src_sample_rate = 48000,
        .streams[0] =
            {
                .enabled = true,
                .audio_info =
                    {
                        .codec = ESP_CAPTURE_FMT_ID_PCM,
                        .sample_rate = 16000,
                        .bits_per_sample = 16,
                        .channel = 1,
                    },
            },
    };
    ESP_RETURN_ON_ERROR(esp_audio_capture_service_apply_setup(demo->capture, &setup), TAG, "Setup mic capture failed");
    ESP_LOGI(TAG, "Mic capture uses %s (48000 Hz -> 16000 Hz mono)", ESP_BOARD_DEVICE_NAME_AUDIO_ADC);
    return link_voice_uplink(demo);
}

static esp_err_t subscribe_bt_state(bt_audio_sink_demo_t *demo)
{
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();

    info.event_id = ESP_SERVICE_EVENT_STATE_CHANGED;
    info.handler = on_bt_state;
    info.handler_ctx = demo;
    return esp_service_event_subscribe(ESP_SERVICE_BASE(demo->bt), &info);
}

#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
static esp_err_t apply_bt_setup(bt_audio_sink_demo_t *demo)
{
    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
#if CONFIG_BT_CLASSIC_ENABLED
    setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT |
                                ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF |
                                ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE;
#endif /* CONFIG_BT_CLASSIC_ENABLED */
    setup.audio.le.user_case = ESP_BT_AUDIO_LE_USER_CASE_TMAP;
    setup.audio.le.roles = ESP_BLE_AUDIO_TMAP_ROLE_CT | ESP_BLE_AUDIO_TMAP_ROLE_UMR | ESP_BLE_AUDIO_TMAP_ROLE_BMR;
    setup.audio.le.src_cnt = 1;
    setup.audio.le.vcp_rend.volume = 50;
    setup.audio.le.vcp_rend.step = 10;
    setup.audio.le.pacs.sink_enabled = 1;
    setup.audio.le.pacs.sink_context_mask = ESP_BLE_AUDIO_CONTEXT_TYPE_ANY;
    setup.audio.le.pacs.source_enabled = 1;
    setup.audio.le.pacs.source_context_mask = ESP_BLE_AUDIO_CONTEXT_TYPE_ANY;
    setup.audio.le.pacs.source_locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT;

    if (demo->le_ch_mode == 1) {
        setup.audio.le.snk_cnt = 1;
        setup.audio.le.pacs.sink_locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT;
    } else if (demo->le_ch_mode == 2) {
        setup.audio.le.snk_cnt = 1;
        setup.audio.le.pacs.sink_locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
    } else {
        setup.audio.le.snk_cnt = 2;
        setup.audio.le.pacs.sink_locations = ESP_BT_AUDIO_AUDIO_LOC_FRONT_LEFT | ESP_BT_AUDIO_AUDIO_LOC_FRONT_RIGHT;
    }
    ESP_LOGI(TAG, "LE Audio sink channel config: snk_cnt=%u sink_loc=0x%" PRIx32, (unsigned)setup.audio.le.snk_cnt,
             setup.audio.le.pacs.sink_locations);
    return esp_bt_service_apply_setup(demo->bt, &setup);
}

static esp_err_t set_le_channel_mode(bt_audio_sink_demo_t *demo, const char *mode)
{
    uint8_t next_mode = 0;

    if (strcmp(mode, "stereo") == 0) {
        next_mode = 0;
    } else if (strcmp(mode, "left") == 0) {
        next_mode = 1;
    } else if (strcmp(mode, "right") == 0) {
        next_mode = 2;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    demo->le_ch_mode = next_mode;
    ESP_RETURN_ON_ERROR(esp_service_stop(ESP_SERVICE_BASE(demo->capture)), TAG, "stop capture");
    ESP_RETURN_ON_ERROR(esp_service_stop(ESP_SERVICE_BASE(demo->bt)), TAG, "stop bt");
    esp_err_t ret = apply_bt_setup(demo);
    if (ret == ESP_OK) {
        ret = link_voice_uplink(demo);
    }
    if (ret == ESP_OK && demo->player != NULL) {
        esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                 ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_MEDIA);
        esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                 ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_VOICE);
        ret = link_downlink_streams(demo);
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->capture));
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->bt));
    }
    return ret;
}
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */

#if CONFIG_BT_CLASSIC_ENABLED
static esp_bt_audio_pb_fetch_target_t parse_pbap_target(const char *name)
{
    if (strcmp(name, "all") == 0 || strcmp(name, "main") == 0) {
        return ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB;
    }
    if (strcmp(name, "in") == 0 || strcmp(name, "incoming") == 0) {
        return ESP_BT_AUDIO_PB_FETCH_TARGET_INCOMING_HISTORY;
    }
    if (strcmp(name, "out") == 0 || strcmp(name, "outgoing") == 0) {
        return ESP_BT_AUDIO_PB_FETCH_TARGET_OUTGOING_HISTORY;
    }
    if (strcmp(name, "missed") == 0) {
        return ESP_BT_AUDIO_PB_FETCH_TARGET_MISSED_HISTORY;
    }
    if (strcmp(name, "combined") == 0) {
        return ESP_BT_AUDIO_PB_FETCH_TARGET_COMBINED_HISTORY;
    }
    return (esp_bt_audio_pb_fetch_target_t)0;
}
#endif /* CONFIG_BT_CLASSIC_ENABLED */

static int bt_command(void *ctx, int argc, char **argv)
{
    bt_audio_sink_demo_t *demo = ctx;
    esp_err_t ret = ESP_ERR_INVALID_ARG;

    if (argc == 2 && strcmp(argv[1], "addr") == 0) {
        uint8_t mac[6] = {0};
        ret = esp_read_mac(mac, ESP_MAC_BT);
        if (ret == ESP_OK) {
            printf("addr: %02X:%02X:%02X:%02X:%02X:%02X\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
    } else if (argc >= 2 && argc <= 3 && strcmp(argv[1], "player") == 0) {
        uint8_t vol = 0;
        ret = esp_player_service_get_output_volume(demo->player, &vol);
        if (ret == ESP_OK) {
            printf("player: output=speaker vol=%u\n", (unsigned)vol);
        }
    } else
#if CONFIG_BT_CLASSIC_ENABLED
        if (argc >= 3 && argc <= 5 && strcmp(argv[1], "pbap") == 0) {
        esp_bt_audio_pb_fetch_target_t target = parse_pbap_target(argv[2]);
        uint16_t start_idx = (argc >= 4) ? (uint16_t)strtoul(argv[3], NULL, 10) : 0;
        uint16_t count = (argc >= 5) ? (uint16_t)strtoul(argv[4], NULL, 10) : 10;
        if (target != 0) {
            ret = esp_bt_service_audio_fetch_phonebook(demo->bt, target, start_idx, count);
        }
    } else
#endif /* CONFIG_BT_CLASSIC_ENABLED */
#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
        if (argc == 4 && strcmp(argv[1], "le") == 0 && strcmp(argv[2], "notify") == 0) {
        uint32_t mask = (uint32_t)strtoul(argv[3], NULL, 0);
        ret = esp_bt_service_audio_reg_playback_notifications(demo->bt, mask);
    } else if (argc == 4 && strcmp(argv[1], "le") == 0 && strcmp(argv[2], "ch") == 0) {
        ret = set_le_channel_mode(demo, argv[3]);
    } else if (argc >= 3 && argc <= 4 && strcmp(argv[1], "le") == 0 && strcmp(argv[2], "sync") == 0) {
        if (argc == 4 && strcmp(argv[3], "stop") == 0) {
            ret = esp_bt_service_audio_le_broadcast_sync_stop(demo->bt);
        } else {
            esp_bt_service_audio_le_broadcast_sync_cfg_t cfg = ESP_BT_SERVICE_AUDIO_LE_BROADCAST_SYNC_CFG_DEFAULT();
            if (argc == 4) {
                cfg.broadcast_name = argv[3];
            }
            ret = esp_bt_service_audio_le_broadcast_sync(demo->bt, &cfg);
        }
    } else
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */
        if (argc == 3 && strcmp(argv[1], "vol") == 0) {
            uint32_t vol = (uint32_t)strtoul(argv[2], NULL, 10);
            ret = esp_bt_service_audio_notify_volume(demo->bt, vol);
            if (demo->player != NULL && demo->codec_dev != NULL && vol <= 100) {
                esp_err_t spk_ret = esp_player_service_set_output_volume(demo->player, (uint8_t)vol);
                if (ret != ESP_OK) {
                    ret = spk_ret;
                }
            }
        }
    printf("bt: %s\n", (ret == ESP_OK) ? "OK" : esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

static esp_err_t create_services(bt_audio_sink_demo_t *demo)
{
    ESP_RETURN_ON_ERROR(esp_board_manager_init(), TAG, "Initialize board failed");
    demo->board_inited = true;

    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
    if (strlen(CONFIG_BT_SINK_EXAMPLE_DEVICE_NAME) >= sizeof(cfg.host_config.device_name)) {
        ESP_LOGE(TAG, "Create service failed: the device name is longer than %u characters",
                 (unsigned)sizeof(cfg.host_config.device_name) - 1);
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(cfg.host_config.device_name, CONFIG_BT_SINK_EXAMPLE_DEVICE_NAME, sizeof(cfg.host_config.device_name));
    ESP_RETURN_ON_ERROR(esp_bt_service_create(&cfg, &demo->bt), TAG, "create service");

#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
#if CONFIG_BT_SINK_EXAMPLE_LE_MONO_LEFT
    demo->le_ch_mode = 1;
#elif CONFIG_BT_SINK_EXAMPLE_LE_MONO_RIGHT
    demo->le_ch_mode = 2;
#else
    demo->le_ch_mode = 0;
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_MONO_LEFT */
    ESP_RETURN_ON_ERROR(apply_bt_setup(demo), TAG, "apply setup");
#elif CONFIG_BT_CLASSIC_ENABLED
    esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
    setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT |
                                ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF |
                                ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE;
    ESP_RETURN_ON_ERROR(esp_bt_service_apply_setup(demo->bt, &setup), TAG, "apply setup");
#else
    ESP_LOGE(TAG, "No Classic Bluetooth or LE Audio role is enabled on this target");
    return ESP_ERR_NOT_SUPPORTED;
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ADF_EVENT_ANY_ID;
    info.handler = on_bt_event;
    info.handler_ctx = demo;
    ESP_RETURN_ON_ERROR(esp_service_event_subscribe(ESP_SERVICE_BASE(demo->bt), &info), TAG, "subscribe");

    esp_service_manager_config_t manager_cfg = ESP_SERVICE_MANAGER_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_service_manager_create(&manager_cfg, &demo->manager), TAG, "create service manager");
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    esp_service_registration_t reg = {
        .service = ESP_SERVICE_BASE(demo->bt),
        .category = "bluetooth",
        .flags = ESP_SERVICE_REG_FLAG_SKIP_BATCH_START | ESP_SERVICE_REG_FLAG_SKIP_BATCH_STOP,
        .tool_invoke = esp_bt_service_tool_invoke,
    };
    ESP_RETURN_ON_ERROR(esp_bt_service_mcp_schema_get(demo->bt, &reg.tool_desc), TAG, "get tool descriptions");
    ESP_RETURN_ON_ERROR(esp_service_manager_register(demo->manager, &reg), TAG, "register tools");
#endif /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */

    esp_cli_service_config_t cli_cfg = ESP_CLI_SERVICE_CONFIG_DEFAULT();
    cli_cfg.prompt = "sink>";
    cli_cfg.manager = demo->manager;
    ESP_RETURN_ON_ERROR(esp_cli_service_create(&cli_cfg, &demo->cli), TAG, "create terminal");
    ESP_RETURN_ON_ERROR(esp_cli_service_track_service(demo->cli, ESP_SERVICE_BASE(demo->bt), "bluetooth"), TAG,
                        "track service");
    ESP_RETURN_ON_ERROR(create_player(demo), TAG, "create player");
    ESP_RETURN_ON_ERROR(esp_cli_service_track_service(demo->cli, ESP_SERVICE_BASE(demo->player), "player"), TAG,
                        "track player");
    ESP_RETURN_ON_ERROR(create_mic_capture(demo), TAG, "create microphone capture");
    ESP_RETURN_ON_ERROR(esp_cli_service_track_service(demo->cli, ESP_SERVICE_BASE(demo->capture), "capture"), TAG,
                        "track capture");
    ESP_RETURN_ON_ERROR(subscribe_bt_state(demo), TAG, "subscribe BT state");
    esp_console_cmd_t bt_cmd = {
        .command = "bt",
        .help = "Sink helpers: addr, player, phonebook fetch, volume notify, and "
                "LE ch/sync/notify",
        .hint = "addr | player | pbap <all|in|out|missed|combined> [start] "
                "[count] | vol <0-100> | le ch <stereo|left|right> | le sync "
                "[name|stop] | le notify <mask>",
        .func_w_context = bt_command,
        .context = demo,
    };
    ESP_RETURN_ON_ERROR(esp_cli_service_register_static_command(demo->cli, &bt_cmd), TAG, "register bt cmd");
    return ESP_OK;
}

static void discover(bt_audio_sink_demo_t *demo)
{
    static const esp_bt_service_tech_t techs[] = {ESP_BT_SERVICE_TECH_CLASSIC, ESP_BT_SERVICE_TECH_LE};

    for (size_t i = 0; i < sizeof(techs) / sizeof(techs[0]); i++) {
        esp_bt_service_discovery_params_t params = ESP_BT_SERVICE_DISCOVERY_PARAMS_DEFAULT();
        params.tech = techs[i];
        params.timeout_ms = CONFIG_BT_SINK_EXAMPLE_DISCOVERY_MS;
        esp_err_t ret = esp_bt_service_start_discovery(demo->bt, &params);
        if (ret == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Discovery of tech 0x%x is not built in", (unsigned)techs[i]);
            demo->ended |= (uint8_t)techs[i];
        } else if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Discovery of tech 0x%x failed: %s", (unsigned)techs[i], esp_err_to_name(ret));
            demo->ended |= (uint8_t)techs[i];
        }
    }

    esp_bt_service_status_t status = {0};
    for (uint32_t waited = 0; waited < CONFIG_BT_SINK_EXAMPLE_DISCOVERY_MS + DISCOVERY_MARGIN_MS; waited += 100) {
        if (demo->ended == ESP_BT_SERVICE_TECH_ALL) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (esp_bt_service_get_status(demo->bt, &status) == ESP_OK) {
        ESP_LOGI(TAG, "Discovery ended, %u device(s) found", (unsigned)status.devices);
    }
    ESP_LOGI(TAG, "BT_SERVICE_EXAMPLE_DISCOVERY_DONE");
}

static void stop_services(bt_audio_sink_demo_t *demo)
{
    demo->stopping = true;
    if (demo->cli != NULL) {
        esp_service_stop(ESP_SERVICE_BASE(demo->cli));
    }
    if (demo->bt != NULL) {
        esp_service_stop(ESP_SERVICE_BASE(demo->bt));
    }
    if (demo->capture != NULL) {
        if (demo->bt != NULL) {
            esp_media_service_unlink(ESP_SERVICE_BASE(demo->capture), 0, ESP_SERVICE_BASE(demo->bt),
                                     ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE);
        }
        esp_service_stop(ESP_SERVICE_BASE(demo->capture));
        esp_capture_service_destroy(demo->capture);
        demo->capture = NULL;
    }
    if (demo->player != NULL) {
        if (demo->bt != NULL) {
            esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                     ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_MEDIA);
            esp_media_service_unlink(ESP_SERVICE_BASE(demo->bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                     ESP_SERVICE_BASE(demo->player), PLAYER_STREAM_VOICE);
        }
        esp_service_stop(ESP_SERVICE_BASE(demo->player));
        esp_player_service_destroy(demo->player);
    }
    if (demo->cli != NULL) {
        esp_cli_service_destroy(demo->cli);
    }
    if (demo->bt != NULL) {
        esp_bt_service_destroy(demo->bt);
    }
    if (demo->manager != NULL) {
        esp_service_manager_destroy(demo->manager);
    }
    if (demo->board_inited) {
        esp_board_manager_deinit();
        demo->board_inited = false;
        demo->codec_dev = NULL;
    }
    free(demo);
}

bt_audio_sink_demo_t *bt_audio_sink_demo_start(void)
{
    bt_audio_sink_demo_t *demo = calloc(1, sizeof(*demo));
    if (demo == NULL) {
        ESP_LOGE(TAG, "Start failed: no memory");
        return NULL;
    }
    esp_err_t ret = create_services(demo);
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->player));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start player failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->capture));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start mic capture failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->bt));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start service failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret == ESP_OK) {
        ret = esp_service_start(ESP_SERVICE_BASE(demo->cli));
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Start terminal failed: %s", esp_err_to_name(ret));
        }
    }
    if (ret != ESP_OK) {
        stop_services(demo);
        ESP_LOGE(TAG, "BT_SERVICE_EXAMPLE_FAILED: %s", esp_err_to_name(ret));
        return NULL;
    }

    ESP_LOGI(TAG, "BT_SERVICE_EXAMPLE_RUNNING");
    discover(demo);
#if CONFIG_ESP_BT_SERVICE_MCP_ENABLE
    ESP_LOGI(TAG, "The terminal accepts 'svc', 'tool' and 'bt' commands, for example:");
    ESP_LOGI(TAG, "  tool call esp_bt_service_get_devices");
    ESP_LOGI(TAG, "  tool call esp_bt_service_audio_connect addr=AA:BB:CC:DD:EE:FF");
#if CONFIG_BT_SINK_EXAMPLE_LE_AUDIO
    ESP_LOGI(TAG, "  tool call esp_bt_service_audio_mic_mute mute=true");
    ESP_LOGI(TAG, "  tool call esp_bt_service_audio_le_broadcast_sync "
                  "broadcast_name=MyAuracast");
#endif /* CONFIG_BT_SINK_EXAMPLE_LE_AUDIO */
#endif /* CONFIG_ESP_BT_SERVICE_MCP_ENABLE */
    return demo;
}
