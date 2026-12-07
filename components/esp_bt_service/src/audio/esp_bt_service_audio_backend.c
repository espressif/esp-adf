/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "sdkconfig.h"

#include <inttypes.h>
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"

#include "esp_bt_audio.h"
#include "esp_bt_audio_classic.h"
#include "esp_bt_audio_le.h"
#include "esp_bt_audio_media.h"
#include "esp_bt_audio_mic.h"
#include "esp_bt_audio_pb.h"
#include "esp_bt_audio_playback.h"
#include "esp_bt_audio_tel.h"
#include "esp_bt_audio_vol.h"

#include "esp_bt_service_audio_priv.h"

/* The LE Audio functions exist only when esp_bt_audio was built with them. */
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO
#define BT_SERVICE_LE_AUDIO  1
#else
#define BT_SERVICE_LE_AUDIO  0
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO */

static const char *TAG = "BT_SVC_AUDIO_BE";

static esp_err_t real_stream_snapshot(esp_bt_audio_stream_handle_t handle, bt_service_audio_stream_t *out)
{
    esp_bt_audio_stream_codec_info_t codec = {0};

    if (handle == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = esp_bt_audio_stream_get_codec_info(handle, &codec);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_bt_audio_stream_get_dir(handle, &out->direction);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_bt_audio_stream_get_profile(handle, &out->profile);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_bt_audio_stream_get_context(handle, &out->context);
    if (ret != ESP_OK) {
        return ret;
    }
    if (codec.cfg_size > sizeof(out->codec_cfg)) {
        ESP_LOGW(TAG, "Stream snapshot failed: codec config size %" PRIu32 " exceeds %zu",
                 codec.cfg_size, sizeof(out->codec_cfg));
        return ESP_ERR_INVALID_SIZE;
    }
    if (codec.cfg_size > 0 && codec.codec_cfg == NULL) {
        ESP_LOGW(TAG, "Stream snapshot failed: codec config pointer is NULL");
        return ESP_ERR_INVALID_STATE;
    }
    out->handle = handle;
    out->codec_type = codec.codec_type;
    out->sample_rate = codec.sample_rate;
    out->channels = __builtin_popcount(codec.channels);
    out->locations = codec.channels;
    out->bits = codec.bits;
    out->codec_cfg_size = codec.cfg_size;
    if (codec.cfg_size > 0) {
        memcpy(out->codec_cfg, codec.codec_cfg, codec.cfg_size);
    }
    return ESP_OK;
}

static esp_err_t real_le_set_advertising(bool enable)
{
#if BT_SERVICE_LE_AUDIO
    return esp_bt_audio_le_set_advertising(enable);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO */
}

static esp_err_t real_classic_connect(uint32_t role, uint8_t addr[6])
{
#ifdef CONFIG_BT_CLASSIC_ENABLED
    return esp_bt_audio_classic_connect(role, addr);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_BT_CLASSIC_ENABLED */
}

static esp_err_t real_classic_disconnect(uint32_t role, uint8_t addr[6])
{
#ifdef CONFIG_BT_CLASSIC_ENABLED
    return esp_bt_audio_classic_disconnect(role, addr);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_BT_CLASSIC_ENABLED */
}

static esp_err_t real_le_connect(uint8_t addr_type, const uint8_t addr[6], uint32_t timeout_ms)
{
#if BT_SERVICE_LE_AUDIO
    return esp_bt_audio_le_connect(addr_type, addr, timeout_ms);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO */
}

static esp_err_t real_le_connect_cancel(void)
{
#if BT_SERVICE_LE_AUDIO
    return esp_bt_audio_le_connect_cancel();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO */
}

static esp_err_t real_le_disconnect(const uint8_t addr[6])
{
#if BT_SERVICE_LE_AUDIO
    return esp_bt_audio_le_disconnect_peer(addr);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO */
}

static esp_err_t real_le_get_remote_capabilities(uint16_t conn_handle,
                                                 esp_bt_audio_le_remote_capability_snapshot_t *snapshot)
{
#if BT_SERVICE_LE_AUDIO
    return esp_bt_audio_le_get_remote_capabilities(conn_handle, snapshot);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO */
}

static esp_err_t real_le_unicast_start(void)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_UNICAST_CLIENT && CONFIG_BT_CAP_INITIATOR
    return esp_bt_audio_le_unicast_start();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_UNICAST_CLIENT && CONFIG_BT_CAP_INITIATOR */
}

static esp_err_t real_le_unicast_stop(void)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_UNICAST_CLIENT && CONFIG_BT_CAP_INITIATOR
    return esp_bt_audio_le_unicast_stop();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_UNICAST_CLIENT && CONFIG_BT_CAP_INITIATOR */
}

static esp_err_t real_le_broadcast_source_start(void)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SOURCE
    return esp_bt_audio_le_broadcast_source_start();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SOURCE */
}

static esp_err_t real_le_broadcast_source_stop(void)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SOURCE
    return esp_bt_audio_le_broadcast_source_stop();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SOURCE */
}

static esp_err_t real_le_broadcast_sync(const uint8_t *broadcast_name, const uint8_t *broadcast_code,
                                        uint32_t bit_field, uint32_t timeout_ms)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SINK
    return esp_bt_audio_le_broadcast_sync(broadcast_name, broadcast_code, bit_field, timeout_ms);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SINK */
}

static esp_err_t real_le_pa_sync_terminate(void)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SINK
    return esp_bt_audio_le_pa_sync_terminate();
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_BAP_BROADCAST_SINK */
}

static esp_err_t real_mic_set_mute(bool mute)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_MICP_MIC_DEV
    return esp_bt_audio_mic_set_mute(mute);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_MICP_MIC_DEV */
}

static esp_err_t real_mic_get_mute(esp_bt_audio_mic_mute_state_t *mute)
{
#if BT_SERVICE_LE_AUDIO && CONFIG_BT_MICP_MIC_DEV
    return esp_bt_audio_mic_get_mute(mute);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* BT_SERVICE_LE_AUDIO && CONFIG_BT_MICP_MIC_DEV */
}

static esp_err_t real_media_start(void)
{
    return esp_bt_audio_media_start(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC, NULL);
}

static esp_err_t real_media_stop(void)
{
    return esp_bt_audio_media_stop(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC);
}

static esp_err_t real_playback_cmd(esp_bt_audio_media_ctrl_cmd_t cmd)
{
    switch (cmd) {
        case ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY:
            return esp_bt_audio_playback_play();
        case ESP_BT_AUDIO_MEDIA_CTRL_CMD_PAUSE:
            return esp_bt_audio_playback_pause();
        case ESP_BT_AUDIO_MEDIA_CTRL_CMD_STOP:
            return esp_bt_audio_playback_stop();
        case ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT:
            return esp_bt_audio_playback_next();
        case ESP_BT_AUDIO_MEDIA_CTRL_CMD_PREV:
            return esp_bt_audio_playback_prev();
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

const bt_service_audio_backend_t *bt_service_audio_backend_default(void)
{
    static const bt_service_audio_backend_t backend = {
        .init                       = esp_bt_audio_init,
        .deinit                     = esp_bt_audio_deinit,
        .stream_snapshot            = real_stream_snapshot,
        .stream_retain              = esp_bt_audio_stream_retain,
        .stream_release             = esp_bt_audio_stream_release,
        .stream_acquire_read        = esp_bt_audio_stream_acquire_read,
        .stream_release_read        = esp_bt_audio_stream_release_read,
        .stream_acquire_write       = esp_bt_audio_stream_acquire_write,
        .stream_release_write       = esp_bt_audio_stream_release_write,
        .media_start                = real_media_start,
        .media_stop                 = real_media_stop,
        .le_set_advertising         = real_le_set_advertising,
        .classic_connect            = real_classic_connect,
        .classic_disconnect         = real_classic_disconnect,
        .le_connect                 = real_le_connect,
        .le_connect_cancel          = real_le_connect_cancel,
        .le_disconnect              = real_le_disconnect,
        .le_get_remote_capabilities = real_le_get_remote_capabilities,
        .le_unicast_start           = real_le_unicast_start,
        .le_unicast_stop            = real_le_unicast_stop,
        .le_broadcast_source_start  = real_le_broadcast_source_start,
        .le_broadcast_source_stop   = real_le_broadcast_source_stop,
        .le_broadcast_sync          = real_le_broadcast_sync,
        .le_pa_sync_terminate       = real_le_pa_sync_terminate,
        .mic_set_mute               = real_mic_set_mute,
        .mic_get_mute               = real_mic_get_mute,
        .playback_cmd               = real_playback_cmd,
        .playback_request_metadata  = esp_bt_audio_playback_request_metadata,
        .playback_reg_notifications = esp_bt_audio_playback_reg_notifications,
        .vol_set_absolute           = esp_bt_audio_vol_set_absolute,
        .vol_set_relative           = esp_bt_audio_vol_set_relative,
        .vol_notify                 = esp_bt_audio_vol_notify,
        .call_answer                = esp_bt_audio_call_answer,
        .call_reject                = esp_bt_audio_call_reject,
        .call_dial                  = esp_bt_audio_call_dial,
        .pb_fetch                   = esp_bt_audio_pb_fetch,
    };
    return &backend;
}
