/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"

#include "fake_bt_backend.h"

static fake_bt_t s_fake;
static uint8_t s_client_slot;
static bool s_fake_enabled;

static void record(const char *name)
{
    if (s_fake.call_count < FAKE_CALLS_MAX) {
        strlcpy(s_fake.calls[s_fake.call_count], name, sizeof(s_fake.calls[0]));
        s_fake.call_count++;
    }
}

static void record_number(const char *name, uint32_t number)
{
    if (s_fake.call_count < FAKE_CALLS_MAX) {
        snprintf(s_fake.calls[s_fake.call_count], sizeof(s_fake.calls[0]), "%s%lx", name, (unsigned long)number);
        s_fake.call_count++;
    }
}

/* How a control call of the audio module ends; the knobs decide. */
static esp_err_t control_result(void)
{
    if (s_fake.ctrl_fail_after > 0) {
        s_fake.ctrl_fail_after--;
        return ESP_OK;
    }
    if (s_fake.ctrl_fails-- > 0) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t control(const char *name)
{
    record(name);
    return control_result();
}

static esp_err_t fake_hub_init(const esp_bt_hub_config_t *config)
{
    record("hub_init");
    if (s_fake.hub_init_fail) {
        if (s_fake.hub_init_fault) {
            s_fake.hub_state = ESP_BT_HUB_STATE_FAULT;
            s_fake.hub_fault_phase = FAKE_HUB_FAULT_DEINIT;
        }
        return ESP_FAIL;
    }
    s_fake.hub_state = ESP_BT_HUB_STATE_INITIALIZED;
    s_fake.hub_fault_phase = FAKE_HUB_FAULT_NONE;
    return ESP_OK;
}

static esp_err_t fake_hub_start(void)
{
    record("hub_start");
    if (s_fake.hub_start_fail) {
        if (s_fake.hub_start_fault) {
            s_fake.hub_state = ESP_BT_HUB_STATE_FAULT;
            s_fake.hub_fault_phase = FAKE_HUB_FAULT_STOP;
        }
        return ESP_FAIL;
    }
    s_fake.hub_state = ESP_BT_HUB_STATE_RUNNING;
    s_fake.hub_fault_phase = FAKE_HUB_FAULT_NONE;
    return ESP_OK;
}

static esp_err_t fake_hub_stop(void)
{
    record("hub_stop");
    if (s_fake.hub_state != ESP_BT_HUB_STATE_RUNNING &&
        !(s_fake.hub_state == ESP_BT_HUB_STATE_FAULT && s_fake.hub_fault_phase == FAKE_HUB_FAULT_STOP)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_fake.hub_stop_fails-- > 0) {
        s_fake.hub_state = ESP_BT_HUB_STATE_FAULT;
        s_fake.hub_fault_phase = FAKE_HUB_FAULT_STOP;
        return ESP_FAIL;
    }
    s_fake.hub_state = ESP_BT_HUB_STATE_INITIALIZED;
    s_fake.hub_fault_phase = FAKE_HUB_FAULT_NONE;
    return ESP_OK;
}

static esp_err_t fake_hub_deinit(void)
{
    record("hub_deinit");
    if (s_fake.hub_state != ESP_BT_HUB_STATE_INITIALIZED &&
        !(s_fake.hub_state == ESP_BT_HUB_STATE_FAULT && s_fake.hub_fault_phase == FAKE_HUB_FAULT_DEINIT)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_fake.hub_deinit_fail || s_fake.hub_deinit_fails-- > 0) {
        s_fake.hub_state = ESP_BT_HUB_STATE_FAULT;
        s_fake.hub_fault_phase = FAKE_HUB_FAULT_DEINIT;
        return ESP_FAIL;
    }
    s_fake.hub_state = ESP_BT_HUB_STATE_STOPPED;
    s_fake.hub_fault_phase = FAKE_HUB_FAULT_NONE;
    return ESP_OK;
}

static esp_err_t fake_hub_state_get(esp_bt_hub_state_t *out_state)
{
    *out_state = s_fake.hub_state;
    return ESP_OK;
}

static esp_err_t fake_hub_is_initialized(bool *out_initialized)
{
    *out_initialized = (s_fake.hub_state == ESP_BT_HUB_STATE_INITIALIZED || s_fake.hub_state == ESP_BT_HUB_STATE_RUNNING);
    return ESP_OK;
}

static esp_err_t fake_client_open(const char *name, esp_bt_hub_client_handle_t *out_client)
{
    record("client_open");
    *out_client = (esp_bt_hub_client_handle_t)&s_client_slot;
    s_fake.clients++;
    return ESP_OK;
}

static esp_err_t fake_client_close(esp_bt_hub_client_handle_t client)
{
    record("client_close");
    if (s_fake.client_close_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.clients--;
    return ESP_OK;
}

static esp_err_t fake_classic_scan_mode_set(esp_bt_hub_client_handle_t client, bool connectable,
                                            esp_bt_hub_discoverable_t discoverable)
{
    record("scan_mode");
    s_fake.scan_mode_calls++;
    if (s_fake.scan_mode_fail_after > 0) {
        s_fake.scan_mode_fail_after--;
    } else if (s_fake.scan_mode_fails > 0) {
        s_fake.scan_mode_fails--;
        return ESP_FAIL;
    }
    s_fake.connectable = connectable;
    s_fake.discoverable = (discoverable != ESP_BT_HUB_DISCOVERABLE_NONE);
    return ESP_OK;
}

static esp_err_t fake_audio_init(esp_bt_audio_config_t *config)
{
    record("audio_init");
    s_fake.audio_cfg = config;
    if (s_fake.audio_init_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.audio_inited = true;
    return ESP_OK;
}

static esp_err_t fake_audio_deinit(void)
{
    record("audio_deinit");
    s_fake.streams_held_at_deinit = 0;
    for (int i = 0; i < FAKE_STREAMS_MAX; i++) {
        if (s_fake.streams[i].used && s_fake.streams[i].service_refs > 0) {
            s_fake.streams_held_at_deinit++;
        }
    }
    if (s_fake.audio_deinit_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.audio_inited = false;
    return ESP_OK;
}

static fake_stream_t *stream_of(esp_bt_audio_stream_handle_t handle)
{
    for (int i = 0; i < FAKE_STREAMS_MAX; i++) {
        if (handle == (esp_bt_audio_stream_handle_t)&s_fake.streams[i]) {
            return s_fake.streams[i].used ? &s_fake.streams[i] : NULL;
        }
    }
    return NULL;
}

static esp_err_t fake_stream_snapshot(esp_bt_audio_stream_handle_t handle, bt_service_audio_stream_t *out)
{
    fake_stream_t *stream = stream_of(handle);

    /* A handle that is no fake stream stands for a stream the service cannot retain. */
    *out = (stream != NULL) ? stream->props : s_fake.stream;
    out->handle = handle;
    return ESP_OK;
}

static esp_err_t fake_stream_retain(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    stream->service_refs++;
    return ESP_OK;
}

static esp_err_t fake_stream_release(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL || stream->service_refs <= 0) {
        return ESP_ERR_INVALID_STATE;
    }
    SemaphoreHandle_t entered = s_fake.release_entered;
    SemaphoreHandle_t allow = s_fake.release_allow;
    if (entered != NULL) {
        xSemaphoreGive(entered);
    }
    if (allow != NULL) {
        xSemaphoreTake(allow, portMAX_DELAY);
    }
    stream->service_refs--;
    return ESP_OK;
}

static esp_err_t fake_stream_acquire_read(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                          uint32_t wait_ms)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    for (uint32_t waited = 0; stream->count == 0 || atomic_load(&stream->hold_reads); waited++) {
        if (waited >= wait_ms) {
            stream->read_timeouts++;
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    int slot = stream->head;
    packet->is_done = stream->done[slot];
    packet->bad_frame = stream->bad[slot];
    packet->size = stream->done[slot] ? 0 : stream->size[slot];
    packet->data = stream->done[slot] ? NULL : stream->data + slot * FAKE_STREAM_DATA_MAX;
    packet->data_owner = NULL;
    return ESP_OK;
}

static esp_err_t fake_stream_release_read(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL || stream->count == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (stream->read_release_fails > 0) {
        stream->read_release_fails--;
        return ESP_ERR_INVALID_STATE;
    }
    stream->head = (stream->head + 1) % FAKE_STREAM_QUEUE_LEN;
    stream->count--;
    return ESP_OK;
}

/* Stands for a packet the service is filling in; the package sets the same fields. */
static uint8_t s_write_slot;

static esp_err_t fake_stream_acquire_write(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                           uint32_t wanted_size)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (stream->write_fails > 0) {
        stream->write_fails--;
        return ESP_ERR_INVALID_STATE;
    }
    if (stream->written == NULL) {
        stream->written = heap_caps_calloc(FAKE_STREAM_WRITTEN_MAX, FAKE_STREAM_WRITTEN_MAX_LEN,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (stream->written == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (stream->written_count == FAKE_STREAM_WRITTEN_MAX) {
        return ESP_ERR_INVALID_STATE;
    }
    int slot = (stream->written_head + stream->written_count) % FAKE_STREAM_WRITTEN_MAX;
    packet->data = stream->written + slot * FAKE_STREAM_WRITTEN_MAX_LEN;
    packet->size = (wanted_size < FAKE_STREAM_WRITTEN_MAX_LEN) ? wanted_size : FAKE_STREAM_WRITTEN_MAX_LEN;
    packet->data_owner = &s_write_slot;
    return ESP_OK;
}

static esp_err_t fake_stream_release_write(esp_bt_audio_stream_handle_t handle, esp_bt_audio_stream_packet_t *packet,
                                           uint32_t wait_ms)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL || packet->data_owner == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    packet->data_owner = NULL;
    packet->data = NULL;
    if (packet->size == 0) {
        return ESP_OK;
    }
    int slot = (stream->written_head + stream->written_count) % FAKE_STREAM_WRITTEN_MAX;
    stream->written_size[slot] = (uint16_t)packet->size;
    stream->written_count++;
    stream->written_total++;
    packet->size = 0;
    return ESP_OK;
}

static uint8_t s_classic_sub_slot;
static uint8_t s_le_sub_slot;
static uint8_t s_discovery_slot;
static uint8_t s_scan_slot;

static esp_err_t fake_gap_subscribe(esp_bt_hub_gap_domain_t domain, esp_bt_hub_gap_cb_t callback, void *user_ctx,
                                    esp_bt_hub_gap_sub_handle_t *out_sub)
{
    if (domain == ESP_BT_HUB_GAP_DOMAIN_CLASSIC) {
        record("gap_subscribe_cls");
        s_fake.classic_gap_subscribed = true;
        s_fake.classic_gap_cb = callback;
        s_fake.classic_gap_ctx = user_ctx;
        *out_sub = (esp_bt_hub_gap_sub_handle_t)&s_classic_sub_slot;
    } else {
        record("gap_subscribe_le");
        s_fake.le_gap_subscribed = true;
        s_fake.le_gap_cb = callback;
        s_fake.le_gap_ctx = user_ctx;
        *out_sub = (esp_bt_hub_gap_sub_handle_t)&s_le_sub_slot;
    }
    return ESP_OK;
}

static esp_err_t fake_gap_unsubscribe(esp_bt_hub_gap_sub_handle_t sub)
{
    if (sub == (esp_bt_hub_gap_sub_handle_t)&s_le_sub_slot) {
        record("gap_unsubscribe_le");
        s_fake.le_gap_subscribed = false;
        s_fake.le_gap_cb = NULL;
    } else {
        record("gap_unsubscribe_cls");
        s_fake.classic_gap_subscribed = false;
        s_fake.classic_gap_cb = NULL;
    }
    return ESP_OK;
}

static bool fake_classic_discovery_supported(void)
{
    return s_fake.classic_supported;
}

static bool fake_le_scan_supported(void)
{
    return s_fake.le_supported;
}

static bt_service_gap_result_t fake_classic_gap_result(uint32_t event, const void *param,
                                                       bt_service_inquiry_result_t *out)
{
    if (event == FAKE_GAP_CLASSIC_ENDED_EVT) {
        return BT_SERVICE_GAP_ENDED;
    }
    if (event != FAKE_GAP_CLASSIC_RESULT_EVT) {
        return BT_SERVICE_GAP_IGNORED;
    }
    *out = *(const bt_service_inquiry_result_t *)param;
    return BT_SERVICE_GAP_REPORT;
}

static esp_err_t fake_adv_report_parse(uint32_t event, const void *param, esp_bt_hub_le_adv_report_t *out)
{
    if (event != FAKE_GAP_BLE_REPORT_EVT) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    *out = *(const esp_bt_hub_le_adv_report_t *)param;
    return ESP_OK;
}

static esp_err_t fake_classic_discovery_start(esp_bt_hub_client_handle_t client, uint8_t inquiry_len,
                                              esp_bt_hub_discovery_handle_t *out_discovery)
{
    record("inquiry_start");
    if (s_fake.inquiry_start_fails-- > 0) {
        return ESP_FAIL;
    }
    *out_discovery = (esp_bt_hub_discovery_handle_t)&s_discovery_slot;
    s_fake.inquiry_len = inquiry_len;
    s_fake.inquiry_active = true;
    s_fake.leases++;
    return ESP_OK;
}

static esp_err_t fake_classic_discovery_stop(esp_bt_hub_discovery_handle_t discovery)
{
    record("inquiry_stop");
    SemaphoreHandle_t entered = s_fake.classic_disc_stop_entered;
    SemaphoreHandle_t allow = s_fake.classic_disc_stop_allow;
    if (entered != NULL) {
        xSemaphoreGive(entered);
    }
    if (allow != NULL) {
        xSemaphoreTake(allow, portMAX_DELAY);
    }
    if (s_fake.inquiry_stop_fails-- > 0) {
        return ESP_FAIL;
    }
    bool was_active = s_fake.inquiry_active;
    s_fake.inquiry_active = false;
    s_fake.leases--;
    if (was_active && s_fake.classic_gap_cb != NULL) {
        s_fake.classic_gap_cb(FAKE_GAP_CLASSIC_ENDED_EVT, NULL, s_fake.classic_gap_ctx);
    }
    return ESP_OK;
}

static esp_err_t fake_le_scan_acquire(esp_bt_hub_client_handle_t client, esp_bt_hub_le_scan_handle_t *out_scan)
{
    record("le_acquire");
    if (s_fake.le_acquire_fails-- > 0) {
        return ESP_FAIL;
    }
    *out_scan = (esp_bt_hub_le_scan_handle_t)&s_scan_slot;
    s_fake.leases++;
    return ESP_OK;
}

static esp_err_t fake_le_ext_scan_start(esp_bt_hub_le_scan_handle_t scan, const esp_bt_hub_le_ext_scan_params_t *params)
{
    record("le_scan_start");
    if (s_fake.le_start_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.scan_duration_ms = params->duration_ms;
    s_fake.le_scan_active = true;
    return ESP_OK;
}

static esp_err_t fake_le_ext_scan_stop(esp_bt_hub_le_scan_handle_t scan)
{
    record("le_scan_stop");
    if (s_fake.le_scan_stop_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.le_scan_active = false;
    return ESP_OK;
}

static esp_err_t fake_le_scan_release(esp_bt_hub_le_scan_handle_t scan)
{
    record("le_release");
    if (s_fake.le_release_fails-- > 0) {
        return ESP_FAIL;
    }
    s_fake.leases--;
    return ESP_OK;
}

static esp_err_t fake_le_set_advertising(bool enable)
{
    record("le_adv");
    s_fake.adv_calls++;
    if (s_fake.adv_fail_after > 0) {
        s_fake.adv_fail_after--;
    } else if (s_fake.adv_fails > 0) {
        s_fake.adv_fails--;
        return ESP_FAIL;
    }
    s_fake.adv_enabled = enable;
    return ESP_OK;
}

static esp_err_t fake_classic_connect(uint32_t role, uint8_t addr[6])
{
    record_number("cl_connect:", role);
    memcpy(s_fake.classic_addr, addr, 6);
    return control_result();
}

static esp_err_t fake_classic_disconnect(uint32_t role, uint8_t addr[6])
{
    record_number("cl_disconnect:", role);
    memcpy(s_fake.classic_addr, addr, 6);
    return control_result();
}

static esp_err_t fake_le_connect(uint8_t addr_type, const uint8_t addr[6], uint32_t timeout_ms)
{
    memcpy(s_fake.le_addr, addr, 6);
    s_fake.le_addr_type = addr_type;
    s_fake.le_timeout_ms = timeout_ms;
    return control("le_connect");
}

static esp_err_t fake_le_connect_cancel(void)
{
    return control("le_conn_cancel");
}

static esp_err_t fake_le_disconnect(const uint8_t addr[6])
{
    memcpy(s_fake.le_addr, addr, 6);
    return control("le_disconnect");
}

static esp_err_t fake_le_get_remote_capabilities(uint16_t conn_handle,
                                                 esp_bt_audio_le_remote_capability_snapshot_t *snapshot)
{
    s_fake.remote_cap_conn_handle = conn_handle;
    record("le_remote_caps");
    if (s_fake.remote_cap_not_found-- > 0) {
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t ret = control_result();
    if (ret == ESP_OK && snapshot != NULL) {
        *snapshot = s_fake.remote_cap_snapshot;
    }
    return ret;
}

static esp_err_t fake_le_unicast_start(void)
{
    return control("le_uc_start");
}

static esp_err_t fake_le_unicast_stop(void)
{
    return control("le_uc_stop");
}

static esp_err_t fake_le_broadcast_source_start(void)
{
    return control("le_bsrc_start");
}

static esp_err_t fake_le_broadcast_source_stop(void)
{
    return control("le_bsrc_stop");
}

static esp_err_t fake_le_broadcast_sync(const uint8_t *broadcast_name, const uint8_t *broadcast_code,
                                        uint32_t bit_field, uint32_t timeout_ms)
{
    strlcpy(s_fake.bcast_sync_name, broadcast_name ? (const char *)broadcast_name : "",
            sizeof(s_fake.bcast_sync_name));
    s_fake.bcast_sync_encrypted = (broadcast_code != NULL);
    if (broadcast_code != NULL) {
        memcpy(s_fake.bcast_sync_code, broadcast_code, sizeof(s_fake.bcast_sync_code));
    } else {
        memset(s_fake.bcast_sync_code, 0, sizeof(s_fake.bcast_sync_code));
    }
    s_fake.bcast_sync_bis = bit_field;
    s_fake.bcast_sync_timeout_ms = timeout_ms;
    return control("le_bcast_sync");
}

static esp_err_t fake_le_pa_sync_terminate(void)
{
    return control("le_bcast_stop");
}

static esp_err_t fake_mic_set_mute(bool mute)
{
    s_fake.mic_muted = mute;
    s_fake.mic_state = mute ? ESP_BT_AUDIO_MIC_MUTED : ESP_BT_AUDIO_MIC_UNMUTED;
    return control("mic_set_mute");
}

static esp_err_t fake_mic_get_mute(esp_bt_audio_mic_mute_state_t *mute)
{
    record("mic_get_mute");
    esp_err_t ret = control_result();
    if (ret == ESP_OK && mute != NULL) {
        *mute = s_fake.mic_state;
    }
    return ret;
}

static esp_err_t fake_media_start(void)
{
    return control("media_start");
}

static esp_err_t fake_media_stop(void)
{
    return control("media_stop");
}

static esp_err_t fake_playback_cmd(esp_bt_audio_media_ctrl_cmd_t cmd)
{
    s_fake.playback_cmd = cmd;
    record_number("playback:", cmd);
    return control_result();
}

static esp_err_t fake_playback_request_metadata(uint32_t mask)
{
    s_fake.metadata_mask = mask;
    return control("metadata");
}

static esp_err_t fake_playback_reg_notifications(uint32_t mask)
{
    s_fake.playback_notify_mask = mask;
    return control("reg_notify");
}

static esp_err_t fake_vol_set_absolute(uint32_t vol)
{
    s_fake.volume = vol;
    return control("vol_set");
}

static esp_err_t fake_vol_set_relative(bool up_down)
{
    s_fake.volume_up = up_down;
    return control("vol_step");
}

static esp_err_t fake_vol_notify(uint32_t vol)
{
    s_fake.volume = vol;
    return control("vol_notify");
}

static esp_err_t fake_call_answer(uint8_t idx)
{
    s_fake.call_index = idx;
    return control("call_answer");
}

static esp_err_t fake_call_reject(uint8_t idx)
{
    s_fake.call_index = idx;
    return control("call_reject");
}

static esp_err_t fake_call_dial(const char *number)
{
    snprintf(s_fake.dial_number, sizeof(s_fake.dial_number), "%s", number ? number : "");
    return control("call_dial");
}

static esp_err_t fake_pb_fetch(esp_bt_audio_pb_fetch_target_t target, uint16_t start_idx, uint16_t count)
{
    s_fake.pb_target = target;
    s_fake.pb_start = start_idx;
    s_fake.pb_count = count;
    return control("pb_fetch");
}

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
static esp_err_t fake_pan_init(const esp_bt_pan_config_t *config)
{
    record("pan_init");
    s_fake.pan_cfg = config;
    if (s_fake.pan_init_fails-- > 0) {
        s_fake.pan_state = s_fake.pan_init_fault ? ESP_BT_PAN_STATE_FAULT : ESP_BT_PAN_STATE_UNINITIALIZED;
        return ESP_FAIL;
    }
    s_fake.pan_state = ESP_BT_PAN_STATE_ROLE_READY;
    return ESP_OK;
}

static esp_err_t fake_pan_deinit(void)
{
    record("pan_deinit");
    if (s_fake.pan_deinit_fails-- > 0) {
        return ESP_FAIL;
    }
    /* The real module reports its release before it returns. */
    if (s_fake.pan_cfg != NULL && s_fake.pan_cfg->event_cb != NULL) {
        esp_bt_pan_event_data_t data = {0};
        s_fake.pan_cfg->event_cb(ESP_BT_PAN_EVENT_STOPPED, &data, s_fake.pan_cfg->event_user_ctx);
    }
    s_fake.pan_state = ESP_BT_PAN_STATE_UNINITIALIZED;
    return ESP_OK;
}

static esp_err_t fake_pan_get_state(esp_bt_pan_state_t *out_state)
{
    if (out_state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_state = s_fake.pan_state;
    return ESP_OK;
}

static esp_err_t fake_pan_get_stats(esp_bt_pan_stats_t *out_stats)
{
    *out_stats = s_fake.stats;
    return ESP_OK;
}

static esp_err_t fake_pan_connect(const esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role)
{
    record("pan_connect");
    memcpy(s_fake.last_bda, remote_bda, sizeof(s_fake.last_bda));
    s_fake.last_local_role = local_role;
    s_fake.last_peer_role = peer_role;
    return ESP_OK;
}

static esp_err_t fake_pan_disconnect(uint16_t handle)
{
    record("pan_disconnect");
    s_fake.last_handle = handle;
    return ESP_OK;
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

static const bt_service_backend_t s_hub_backend = {
    .hub_init                    = fake_hub_init,
    .hub_start                   = fake_hub_start,
    .hub_stop                    = fake_hub_stop,
    .hub_deinit                  = fake_hub_deinit,
    .hub_state_get               = fake_hub_state_get,
    .hub_is_initialized          = fake_hub_is_initialized,
    .client_open                 = fake_client_open,
    .client_close                = fake_client_close,
    .classic_scan_mode_set       = fake_classic_scan_mode_set,
    .classic_discovery_supported = fake_classic_discovery_supported,
    .le_scan_supported           = fake_le_scan_supported,
    .gap_subscribe               = fake_gap_subscribe,
    .gap_unsubscribe             = fake_gap_unsubscribe,
    .classic_gap_result          = fake_classic_gap_result,
    .adv_report_parse            = fake_adv_report_parse,
    .classic_discovery_start     = fake_classic_discovery_start,
    .classic_discovery_stop      = fake_classic_discovery_stop,
    .le_scan_acquire             = fake_le_scan_acquire,
    .le_ext_scan_start           = fake_le_ext_scan_start,
    .le_ext_scan_stop            = fake_le_ext_scan_stop,
    .le_scan_release             = fake_le_scan_release,
};

static const bt_service_audio_backend_t s_audio_backend = {
    .init                      = fake_audio_init,
    .deinit                    = fake_audio_deinit,
    .stream_snapshot           = fake_stream_snapshot,
    .stream_retain             = fake_stream_retain,
    .stream_release            = fake_stream_release,
    .stream_acquire_read       = fake_stream_acquire_read,
    .stream_release_read       = fake_stream_release_read,
    .stream_acquire_write      = fake_stream_acquire_write,
    .stream_release_write      = fake_stream_release_write,
    .media_start               = fake_media_start,
    .media_stop                = fake_media_stop,
    .le_set_advertising        = fake_le_set_advertising,
    .classic_connect           = fake_classic_connect,
    .classic_disconnect        = fake_classic_disconnect,
    .le_connect                 = fake_le_connect,
    .le_connect_cancel          = fake_le_connect_cancel,
    .le_disconnect              = fake_le_disconnect,
    .le_get_remote_capabilities = fake_le_get_remote_capabilities,
    .le_unicast_start           = fake_le_unicast_start,
    .le_unicast_stop            = fake_le_unicast_stop,
    .le_broadcast_source_start  = fake_le_broadcast_source_start,
    .le_broadcast_source_stop   = fake_le_broadcast_source_stop,
    .le_broadcast_sync          = fake_le_broadcast_sync,
    .le_pa_sync_terminate       = fake_le_pa_sync_terminate,
    .mic_set_mute               = fake_mic_set_mute,
    .mic_get_mute               = fake_mic_get_mute,
    .playback_cmd               = fake_playback_cmd,
    .playback_request_metadata  = fake_playback_request_metadata,
    .playback_reg_notifications = fake_playback_reg_notifications,
    .vol_set_absolute          = fake_vol_set_absolute,
    .vol_set_relative          = fake_vol_set_relative,
    .vol_notify                = fake_vol_notify,
    .call_answer               = fake_call_answer,
    .call_reject               = fake_call_reject,
    .call_dial                 = fake_call_dial,
    .pb_fetch                  = fake_pb_fetch,
};

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
static const bt_service_pan_backend_t s_pan_backend = {
    .init       = fake_pan_init,
    .deinit     = fake_pan_deinit,
    .get_state  = fake_pan_get_state,
    .get_stats  = fake_pan_get_stats,
    .connect    = fake_pan_connect,
    .disconnect = fake_pan_disconnect,
};
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

esp_bt_audio_stream_handle_t fake_bt_stream_open(const bt_service_audio_stream_t *props)
{
    fake_stream_t *stream = NULL;

    for (int i = 0; i < FAKE_STREAMS_MAX && stream == NULL; i++) {
        if (!s_fake.streams[i].used) {
            stream = &s_fake.streams[i];
        }
    }
    if (stream == NULL) {
        return NULL;
    }
    uint8_t *data = calloc(FAKE_STREAM_QUEUE_LEN, FAKE_STREAM_DATA_MAX);
    if (data == NULL) {
        return NULL;
    }
    memset(stream, 0, sizeof(*stream));
    stream->used = true;
    stream->props = *props;
    stream->props.handle = (esp_bt_audio_stream_handle_t)stream;
    stream->props.retained = false;
    stream->data = data;
    return stream->props.handle;
}

void fake_bt_stream_push(esp_bt_audio_stream_handle_t handle, const void *data, uint32_t size)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return;
    }
    if (stream->count == FAKE_STREAM_QUEUE_LEN) {
        stream->head = (stream->head + 1) % FAKE_STREAM_QUEUE_LEN;
        stream->count--;
        stream->overflows++;
    }
    int slot = (stream->head + stream->count) % FAKE_STREAM_QUEUE_LEN;
    if (size > FAKE_STREAM_DATA_MAX) {
        size = FAKE_STREAM_DATA_MAX;
    }
    stream->size[slot] = (uint16_t)size;
    stream->bad[slot] = false;
    stream->done[slot] = false;
    memcpy(stream->data + slot * FAKE_STREAM_DATA_MAX, data, size);
    stream->count++;
}

void fake_bt_stream_push_bad(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return;
    }
    fake_bt_stream_push(handle, NULL, 0);
    stream->bad[(stream->head + stream->count - 1) % FAKE_STREAM_QUEUE_LEN] = true;
}

void fake_bt_stream_finish(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL) {
        return;
    }
    fake_bt_stream_push(handle, NULL, 0);
    stream->done[(stream->head + stream->count - 1) % FAKE_STREAM_QUEUE_LEN] = true;
}

void fake_bt_stream_close(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream != NULL) {
        free(stream->data);
        free(stream->written);
        memset(stream, 0, sizeof(*stream));
    }
}

int fake_bt_stream_written(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    return (stream != NULL) ? stream->written_count : 0;
}

int fake_bt_stream_take(esp_bt_audio_stream_handle_t handle, uint8_t *out, uint32_t size)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream == NULL || stream->written_count == 0) {
        return 0;
    }
    int slot = stream->written_head;
    uint32_t bytes = stream->written_size[slot];
    if (bytes > size) {
        bytes = size;
    }
    memcpy(out, stream->written + slot * FAKE_STREAM_WRITTEN_MAX_LEN, bytes);
    stream->written_head = (stream->written_head + 1) % FAKE_STREAM_WRITTEN_MAX;
    stream->written_count--;
    return (int)bytes;
}

void fake_bt_stream_refuse(esp_bt_audio_stream_handle_t handle, int writes)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream != NULL) {
        stream->write_fails = writes;
    }
}

void fake_bt_stream_fail_read_release(esp_bt_audio_stream_handle_t handle, int fails)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream != NULL) {
        stream->read_release_fails = fails;
    }
}

void fake_bt_stream_hold_reads(esp_bt_audio_stream_handle_t handle, bool hold)
{
    fake_stream_t *stream = stream_of(handle);

    if (stream != NULL) {
        atomic_store(&stream->hold_reads, hold);
    }
}

int fake_bt_stream_refs(esp_bt_audio_stream_handle_t handle)
{
    fake_stream_t *stream = stream_of(handle);

    return (stream != NULL) ? stream->service_refs : 0;
}

void fake_bt_reset(void)
{
    for (int i = 0; i < FAKE_STREAMS_MAX; i++) {
        free(s_fake.streams[i].data);
        free(s_fake.streams[i].written);
    }
    memset(&s_fake, 0, sizeof(s_fake));
    s_fake.hub_state = ESP_BT_HUB_STATE_STOPPED;
    s_fake.hub_fault_phase = FAKE_HUB_FAULT_NONE;
    s_fake.classic_supported = true;
    s_fake.le_supported = true;
}

void fake_bt_install(void)
{
    s_fake_enabled = true;
}

void fake_bt_uninstall(void)
{
    s_fake_enabled = false;
}

extern const bt_service_backend_t *__real_bt_service_backend_default(void);
extern const bt_service_audio_backend_t *__real_bt_service_audio_backend_default(void);
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
extern const bt_service_pan_backend_t *__real_bt_service_pan_backend_default(void);
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

const bt_service_backend_t *__wrap_bt_service_backend_default(void)
{
    return s_fake_enabled ? &s_hub_backend : __real_bt_service_backend_default();
}

const bt_service_audio_backend_t *__wrap_bt_service_audio_backend_default(void)
{
    return s_fake_enabled ? &s_audio_backend : __real_bt_service_audio_backend_default();
}

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
const bt_service_pan_backend_t *__wrap_bt_service_pan_backend_default(void)
{
    return s_fake_enabled ? &s_pan_backend : __real_bt_service_pan_backend_default();
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

fake_bt_t *fake_bt_state(void)
{
    return &s_fake;
}

void fake_bt_calls(char *out, size_t size)
{
    size_t used = 0;

    out[0] = '\0';
    for (int i = 0; i < s_fake.call_count && used < size; i++) {
        int written = snprintf(out + used, size - used, "%s%s", (i == 0) ? "" : ",", s_fake.calls[i]);
        if (written < 0 || (size_t)written >= size - used) {
            break;
        }
        used += (size_t)written;
    }
}

void fake_bt_emit(esp_bt_audio_event_t event, void *data)
{
    if (s_fake.audio_cfg != NULL && s_fake.audio_cfg->event_cb != NULL) {
        s_fake.audio_cfg->event_cb(event, data, s_fake.audio_cfg->event_user_ctx);
    }
}

#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
void fake_bt_pan_emit(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data)
{
    if (s_fake.pan_cfg != NULL && s_fake.pan_cfg->event_cb != NULL) {
        s_fake.pan_cfg->event_cb(event, data, s_fake.pan_cfg->event_user_ctx);
    }
}
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */

void fake_bt_emit_classic_result(const bt_service_inquiry_result_t *result)
{
    if (s_fake.classic_gap_cb != NULL) {
        s_fake.classic_gap_cb(FAKE_GAP_CLASSIC_RESULT_EVT, (void *)result, s_fake.classic_gap_ctx);
    }
}

void fake_bt_emit_classic_done(void)
{
    s_fake.inquiry_active = false;
    if (s_fake.classic_gap_cb != NULL) {
        s_fake.classic_gap_cb(FAKE_GAP_CLASSIC_ENDED_EVT, NULL, s_fake.classic_gap_ctx);
    }
}

void fake_bt_emit_le_report(const esp_bt_hub_le_adv_report_t *report)
{
    if (s_fake.le_gap_cb != NULL) {
        s_fake.le_gap_cb(FAKE_GAP_BLE_REPORT_EVT, (void *)report, s_fake.le_gap_ctx);
    }
}
