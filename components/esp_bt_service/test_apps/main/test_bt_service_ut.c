/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "unity.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_WAIT_MS         4000
#define UT_CALLS_TEXT_MAX  (FAKE_CALLS_MAX * 21)

static esp_bt_service_t *s_service;
static ut_events_t s_events;
static esp_bt_service_setup_t s_setup;
static char s_calls[UT_CALLS_TEXT_MAX];

static void on_event(const adf_event_t *event, void *ctx)
{
    switch (event->event_id) {
        case ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE:
            s_events.profile = *(const esp_bt_service_audio_profile_state_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE:
            s_events.le_peer = *(const esp_bt_service_audio_le_peer_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED:
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED:
            s_events.stream_event = event->event_id;
            s_events.stream = *(const esp_bt_service_audio_stream_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR:
            s_events.stream_error = *(const esp_bt_service_audio_stream_error_payload_t *)event->payload;
            s_events.stream_errors++;
            break;
        case ESP_BT_SERVICE_EVENT_DEVICE_FOUND:
            s_events.found = *(const esp_bt_service_device_found_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED:
            s_events.stopped = *(const esp_bt_service_discovery_stopped_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_PEER_CONNECTED:
        case ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED:
            s_events.peer = *(const esp_bt_service_peer_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD:
            s_events.media_cmd = *(const esp_bt_service_audio_media_cmd_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS:
            s_events.playback = *(const esp_bt_service_audio_playback_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA:
            s_events.metadata = *(const esp_bt_service_audio_metadata_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME:
            s_events.volume = *(const esp_bt_service_audio_volume_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP:
            s_events.volume_step = *(const esp_bt_service_audio_volume_step_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE:
            s_events.call = *(const esp_bt_service_audio_call_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS:
            s_events.tel = *(const esp_bt_service_audio_tel_status_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT:
            s_events.pb_count = *(const esp_bt_service_audio_phonebook_count_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY:
            s_events.pb_entry = *(const esp_bt_service_audio_phonebook_entry_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY:
            s_events.le_disc = *(const esp_bt_service_audio_le_service_discovery_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY:
            s_events.le_cap = *(const esp_bt_service_audio_le_remote_capability_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE:
            s_events.le_caps_complete = *(const esp_bt_service_audio_le_remote_capabilities_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST:
            s_events.big_sync_lost++;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST:
            s_events.pa_sync_lost++;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED:
            s_events.le_uc_rejected = *(const esp_bt_service_audio_le_unicast_rejected_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE:
            s_events.mic_mute = *(const esp_bt_service_audio_mic_mute_payload_t *)event->payload;
            break;
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
        case ESP_BT_SERVICE_EVENT_PAN_STATE:
            s_events.pan_state = *(const esp_bt_service_pan_state_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_PAN_LINK:
            s_events.pan_link = *(const esp_bt_service_pan_link_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_PAN_CONGESTION:
            s_events.pan_congestion = *(const esp_bt_service_pan_congestion_payload_t *)event->payload;
            break;
        case ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED:
            s_events.pan_rx_dropped = *(const esp_bt_service_pan_rx_dropped_payload_t *)event->payload;
            break;
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
        default:
            return;
    }
    s_events.count++;
}

esp_bt_service_t *ut_service(void)
{
    return s_service;
}

ut_events_t *ut_events(void)
{
    return &s_events;
}

esp_bt_service_setup_t *ut_setup(void)
{
    return &s_setup;
}

void ut_prepare(void)
{
    if (s_service != NULL) {
        /* A failed test left its service behind; drop it so that the next one starts clean. */
        esp_service_stop(ESP_SERVICE_BASE(s_service));
        esp_bt_service_destroy(s_service);
    }
    fake_bt_reset();
    fake_bt_install();
    s_service = NULL;
    memset(&s_events, 0, sizeof(s_events));
    s_setup = (esp_bt_service_setup_t)ESP_BT_SERVICE_SETUP_DEFAULT();
}

void ut_create(esp_bt_service_host_mode_t mode)
{
    esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();

    cfg.host_mode = mode;
    TEST_ESP_OK(esp_bt_service_create(&cfg, &s_service));
    TEST_ASSERT_NOT_NULL(s_service);
}

void ut_destroy(void)
{
    TEST_ESP_OK(esp_bt_service_destroy(s_service));
    s_service = NULL;
}

void ut_apply(void)
{
    TEST_ESP_OK(esp_bt_service_apply_setup(s_service, &s_setup));
}

void ut_set_roles(uint32_t classic_roles, uint32_t le_roles, bool connectable, bool discoverable)
{
    s_setup.audio.classic.roles = classic_roles;
    s_setup.audio.le.roles = le_roles;
    s_setup.connectable = connectable;
    s_setup.discoverable = discoverable;
    ut_apply();
}

void ut_start(void)
{
    TEST_ESP_OK(esp_service_start(ESP_SERVICE_BASE(s_service)));
}

void ut_stop(void)
{
    TEST_ESP_OK(esp_service_stop(ESP_SERVICE_BASE(s_service)));
}

void ut_subscribe(void)
{
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();

    info.handler = on_event;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(s_service), &info));
}

void ut_wait_events(int count)
{
    for (int waited = 0; s_events.count < count && waited < UT_WAIT_MS; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(count, s_events.count);
}

void ut_expect_calls(const char *expected)
{
    fake_bt_calls(s_calls, sizeof(s_calls));
    TEST_ASSERT_EQUAL_STRING(expected, s_calls);
}

void ut_expect_calls_contain(const char *expected)
{
    fake_bt_calls(s_calls, sizeof(s_calls));
    TEST_ASSERT_NOT_NULL(strstr(s_calls, expected));
}

void ut_expect_state(esp_service_state_t state, esp_bt_hub_state_t host_state, uint32_t modules_up)
{
    esp_bt_service_status_t status;

    TEST_ESP_OK(esp_bt_service_get_status(s_service, &status));
    TEST_ASSERT_EQUAL(state, status.state);
    TEST_ASSERT_EQUAL(host_state, status.host_state);
    TEST_ASSERT_EQUAL(modules_up, status.modules_up);
}
