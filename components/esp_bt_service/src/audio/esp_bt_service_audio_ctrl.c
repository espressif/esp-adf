/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_bt_service_audio_priv.h"

static const char *TAG = "BT_SVC_AUDIO";

#define VOLUME_MAX          100
#define ADDR_TYPE_MAX       1
#define CLASSIC_ROLE_FIRST  ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC
#define CLASSIC_ROLE_LAST   ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE

static esp_err_t running_audio(esp_bt_service_t *service, const char *what, bt_service_audio_t **out_audio)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    esp_err_t ret = esp_service_get_state(ESP_SERVICE_BASE(service), &state);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(ret));
        return ret;
    }
    const bt_service_module_slot_t *slot = &service->module[BT_SERVICE_MODULE_AUDIO];
    if (state != ESP_SERVICE_STATE_RUNNING || slot->ops == NULL || !slot->ops->is_up(slot->ctx)) {
        ESP_LOGE(TAG, "%s failed: the audio module is not running", what);
        return ESP_ERR_INVALID_STATE;
    }
    *out_audio = slot->ctx;
    return ESP_OK;
}

static esp_err_t parse_addr(const char *addr, uint8_t out[6], const char *what)
{
    if (!bt_service_addr_from_str(addr, out)) {
        ESP_LOGE(TAG, "%s failed: the address is not written as AA:BB:CC:DD:EE:FF", what);
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static esp_err_t backend_result(esp_err_t ret, const char *what)
{
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(ret));
    }
    return ret;
}

/* esp_bt_audio takes an LE address in on-air order, least significant byte first. */
static void to_on_air(const uint8_t addr[6], uint8_t out[6])
{
    for (size_t i = 0; i < 6; i++) {
        out[i] = addr[5 - i];
    }
}

/* A connection is set up while a discovery no longer uses the radio of that technology. */
static void stop_discovery(esp_bt_service_t *service, esp_bt_service_tech_t tech, const char *what)
{
    if (!bt_service_discovering(service, tech)) {
        return;
    }
    esp_err_t ret = esp_bt_service_stop_discovery(service, tech);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "%s: the discovery could not be stopped: %s", what, esp_err_to_name(ret));
    }
}

static esp_err_t classic_for_roles(bt_service_audio_t *audio, uint32_t roles, uint8_t addr[6], const char *what,
                                   bool connect)
{
    esp_err_t ret = ESP_OK;

    for (uint32_t role = CLASSIC_ROLE_FIRST; role <= CLASSIC_ROLE_LAST && ret == ESP_OK; role <<= 1) {
        if ((roles & role) == 0) {
            continue;
        }
        ret = connect ? audio->backend->classic_connect(role, addr) : audio->backend->classic_disconnect(role, addr);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "%s failed: role 0x%x returned %s", what, (unsigned)role, esp_err_to_name(ret));
        }
    }
    return ret;
}

esp_err_t esp_bt_service_audio_connect_classic(esp_bt_service_t *service, const char *addr, uint32_t roles)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Connect Classic failed: service is NULL");
    ESP_RETURN_ON_FALSE(roles != 0, ESP_ERR_INVALID_ARG, TAG, "Connect Classic failed: roles is 0");

    uint8_t bda[6] = {0};
    esp_err_t ret = parse_addr(addr, bda, "Connect Classic");
    if (ret != ESP_OK) {
        return ret;
    }
    bt_service_audio_t *audio = NULL;
    ret = running_audio(service, "Connect Classic", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    stop_discovery(service, ESP_BT_SERVICE_TECH_CLASSIC, "Connect Classic");
    return classic_for_roles(audio, roles, bda, "Connect Classic", true);
}

esp_err_t esp_bt_service_audio_disconnect_classic(esp_bt_service_t *service, const char *addr, uint32_t roles)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Disconnect Classic failed: service is NULL");
    ESP_RETURN_ON_FALSE(roles != 0, ESP_ERR_INVALID_ARG, TAG, "Disconnect Classic failed: roles is 0");

    uint8_t bda[6] = {0};
    esp_err_t ret = parse_addr(addr, bda, "Disconnect Classic");
    if (ret != ESP_OK) {
        return ret;
    }
    bt_service_audio_t *audio = NULL;
    ret = running_audio(service, "Disconnect Classic", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return classic_for_roles(audio, roles, bda, "Disconnect Classic", false);
}

esp_err_t esp_bt_service_audio_connect_le(esp_bt_service_t *service, const char *addr, uint8_t addr_type,
                                          uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Connect LE failed: service is NULL");
    ESP_RETURN_ON_FALSE(addr_type <= ADDR_TYPE_MAX, ESP_ERR_INVALID_ARG, TAG, "Connect LE failed: addr_type is not 0 or 1");

    uint8_t bda[6] = {0};
    esp_err_t ret = parse_addr(addr, bda, "Connect LE");
    if (ret != ESP_OK) {
        return ret;
    }
    bt_service_audio_t *audio = NULL;
    ret = running_audio(service, "Connect LE", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    stop_discovery(service, ESP_BT_SERVICE_TECH_LE, "Connect LE");
    uint8_t on_air[6] = {0};
    to_on_air(bda, on_air);
    return backend_result(audio->backend->le_connect(addr_type, on_air, timeout_ms), "Connect LE");
}

esp_err_t esp_bt_service_audio_le_connect_cancel(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Cancel LE connect failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Cancel LE connect", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_connect_cancel(), "Cancel LE connect");
}

esp_err_t esp_bt_service_audio_disconnect_le(esp_bt_service_t *service, const char *addr)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Disconnect LE failed: service is NULL");

    uint8_t bda[6] = {0};
    esp_err_t ret = parse_addr(addr, bda, "Disconnect LE");
    if (ret != ESP_OK) {
        return ret;
    }
    bt_service_audio_t *audio = NULL;
    ret = running_audio(service, "Disconnect LE", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    uint8_t on_air[6] = {0};
    to_on_air(bda, on_air);
    return backend_result(audio->backend->le_disconnect(on_air), "Disconnect LE");
}

esp_err_t esp_bt_service_audio_le_get_remote_capabilities(esp_bt_service_t *service, uint16_t conn_handle,
                                                          esp_bt_audio_le_remote_capability_snapshot_t *out_snapshot)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_snapshot != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Get remote capabilities failed: service or out_snapshot is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Get remote capabilities", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_get_remote_capabilities(conn_handle, out_snapshot),
                          "Get remote capabilities");
}

esp_err_t esp_bt_service_audio_le_unicast_start(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE unicast start failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE unicast start", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_unicast_start(), "LE unicast start");
}

esp_err_t esp_bt_service_audio_le_unicast_stop(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE unicast stop failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE unicast stop", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_unicast_stop(), "LE unicast stop");
}

esp_err_t esp_bt_service_audio_le_broadcast_source_start(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE broadcast source start failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE broadcast source start", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_broadcast_source_start(), "LE broadcast source start");
}

esp_err_t esp_bt_service_audio_le_broadcast_source_stop(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE broadcast source stop failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE broadcast source stop", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_broadcast_source_stop(), "LE broadcast source stop");
}

esp_err_t esp_bt_service_audio_le_broadcast_sync(esp_bt_service_t *service,
                                                 const esp_bt_service_audio_le_broadcast_sync_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE broadcast sync failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE broadcast sync", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_bt_service_audio_le_broadcast_sync_cfg_t local =
        cfg ? *cfg : (esp_bt_service_audio_le_broadcast_sync_cfg_t)ESP_BT_SERVICE_AUDIO_LE_BROADCAST_SYNC_CFG_DEFAULT();
    stop_discovery(service, ESP_BT_SERVICE_TECH_LE, "LE broadcast sync");
    return backend_result(audio->backend->le_broadcast_sync((const uint8_t *)local.broadcast_name,
                                                            local.encrypted ? local.broadcast_code : NULL,
                                                            local.bis_sync, local.timeout_ms),
                          "LE broadcast sync");
}

esp_err_t esp_bt_service_audio_le_broadcast_sync_stop(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "LE broadcast sync stop failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "LE broadcast sync stop", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->le_pa_sync_terminate(), "LE broadcast sync stop");
}

esp_err_t esp_bt_service_audio_mic_set_mute(esp_bt_service_t *service, bool mute)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Set mic mute failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Set mic mute", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->mic_set_mute(mute), "Set mic mute");
}

esp_err_t esp_bt_service_audio_mic_get_mute(esp_bt_service_t *service, esp_bt_audio_mic_mute_state_t *out_mute)
{
    ESP_RETURN_ON_FALSE(service != NULL && out_mute != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Get mic mute failed: service or out_mute is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Get mic mute", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->mic_get_mute(out_mute), "Get mic mute");
}

esp_err_t esp_bt_service_audio_reg_playback_notifications(esp_bt_service_t *service, uint32_t mask)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Register playback notifications failed: service is NULL");
    ESP_RETURN_ON_FALSE(mask != 0, ESP_ERR_INVALID_ARG, TAG, "Register playback notifications failed: mask is 0");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Register playback notifications", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->playback_reg_notifications(mask), "Register playback notifications");
}

esp_err_t esp_bt_service_audio_media_start(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Media start failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Media start", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->media_start(), "Media start");
}

esp_err_t esp_bt_service_audio_media_stop(esp_bt_service_t *service)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Media stop failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Media stop", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->media_stop(), "Media stop");
}

esp_err_t esp_bt_service_audio_playback_cmd(esp_bt_service_t *service, esp_bt_audio_media_ctrl_cmd_t cmd)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Playback command failed: service is NULL");
    ESP_RETURN_ON_FALSE(cmd >= ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY && cmd <= ESP_BT_AUDIO_MEDIA_CTRL_CMD_PREV,
                        ESP_ERR_INVALID_ARG, TAG, "Playback command failed: cmd is not a command");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Playback command", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->playback_cmd(cmd), "Playback command");
}

esp_err_t esp_bt_service_audio_request_metadata(esp_bt_service_t *service, uint32_t mask)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Request metadata failed: service is NULL");
    ESP_RETURN_ON_FALSE(mask != 0, ESP_ERR_INVALID_ARG, TAG, "Request metadata failed: mask is 0");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Request metadata", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->playback_request_metadata(mask), "Request metadata");
}

esp_err_t esp_bt_service_audio_set_volume(esp_bt_service_t *service, uint32_t volume)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Set volume failed: service is NULL");
    ESP_RETURN_ON_FALSE(volume <= VOLUME_MAX, ESP_ERR_INVALID_ARG, TAG, "Set volume failed: volume is greater than %d",
                        VOLUME_MAX);

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Set volume", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->vol_set_absolute(volume), "Set volume");
}

esp_err_t esp_bt_service_audio_step_volume(esp_bt_service_t *service, bool up)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Step volume failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Step volume", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->vol_set_relative(up), "Step volume");
}

esp_err_t esp_bt_service_audio_notify_volume(esp_bt_service_t *service, uint32_t volume)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Notify volume failed: service is NULL");
    ESP_RETURN_ON_FALSE(volume <= VOLUME_MAX, ESP_ERR_INVALID_ARG, TAG, "Notify volume failed: volume is greater than %d",
                        VOLUME_MAX);

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Notify volume", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->vol_notify(volume), "Notify volume");
}

esp_err_t esp_bt_service_audio_answer_call(esp_bt_service_t *service, uint8_t index)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Answer call failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Answer call", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->call_answer(index), "Answer call");
}

esp_err_t esp_bt_service_audio_reject_call(esp_bt_service_t *service, uint8_t index)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Reject call failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Reject call", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->call_reject(index), "Reject call");
}

esp_err_t esp_bt_service_audio_dial(esp_bt_service_t *service, const char *number)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Dial failed: service is NULL");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Dial", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->call_dial(number), "Dial");
}

esp_err_t esp_bt_service_audio_fetch_phonebook(esp_bt_service_t *service, esp_bt_audio_pb_fetch_target_t target,
                                               uint16_t start_index, uint16_t count)
{
    ESP_RETURN_ON_FALSE(service != NULL, ESP_ERR_INVALID_ARG, TAG, "Fetch phonebook failed: service is NULL");
    ESP_RETURN_ON_FALSE(target >= ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB &&
                            target <= ESP_BT_AUDIO_PB_FETCH_TARGET_COMBINED_HISTORY,
                        ESP_ERR_INVALID_ARG, TAG, "Fetch phonebook failed: target is not a list");

    bt_service_audio_t *audio = NULL;
    esp_err_t ret = running_audio(service, "Fetch phonebook", &audio);
    if (ret != ESP_OK) {
        return ret;
    }

    return backend_result(audio->backend->pb_fetch(target, start_index, count), "Fetch phonebook");
}
