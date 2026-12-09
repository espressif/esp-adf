/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_ERR_INVALID_ARG    a control call with a NULL service, no Classic role, an address that is not
 *                          one, an LE address type above 1, a command that is not one, an empty
 *                          metadata mask, a volume above 100 or a phonebook list that does not exist
 *   ESP_ERR_INVALID_STATE  a control call while the service is stopped or the audio module is idle
 *   ESP_FAIL               esp_bt_audio fails the control call
 *   ESP_OK                 every other case of the group; the event cases only check what is published
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_ops.h"

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG  "[esp_bt_service]"
#define ADDR_A  "AA:BB:CC:DD:EE:FF"
#define ADDR_B  "11:22:33:44:55:66"

/* ── Group 9: audio control and events ────────────────────── */

static const uint8_t s_addr_a[6]   = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
static const uint8_t s_addr_b[6]   = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
static const uint8_t s_on_air_a[6] = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA};
static const uint8_t s_on_air_b[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};

#define STARTED_CALLS  "hub_init,hub_start,audio_init,client_open,scan_mode," UT_GAP_SUBSCRIBE

static void start_classic(void)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, 0, true, true);
    ut_start();
}

TEST_CASE("connect - Classic: every role is connected in turn with the address bytes", UT_TAG)
{
    start_classic();

    TEST_ESP_OK(esp_bt_service_audio_connect_classic(ut_service(), ADDR_A,
                                                     ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF));
    ut_expect_calls(STARTED_CALLS ",cl_connect:2,cl_connect:4");
    TEST_ASSERT_EQUAL_MEMORY(s_addr_a, fake_bt_state()->classic_addr, 6);

    ut_stop();
    ut_destroy();
}

TEST_CASE("connect - Classic inquiry running: the discovery is stopped before the first role", UT_TAG)
{
    start_classic();
    ut_subscribe();

    esp_bt_service_discovery_params_t discovery = {
        .tech = ESP_BT_SERVICE_TECH_CLASSIC,
    };
    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &discovery));
    TEST_ESP_OK(esp_bt_service_audio_connect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    ut_expect_calls_contain("inquiry_start,inquiry_stop,cl_connect:2");
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_CLASSIC, ut_events()->stopped.tech);
    TEST_ASSERT_EQUAL(0, fake_bt_state()->leases);

    ut_stop();
    ut_destroy();
}

TEST_CASE("connect - a Classic role fails: the roles after it are not tried", UT_TAG)
{
    start_classic();
    /* The package connects A2DP and fails HFP. */
    fake_bt_state()->ctrl_fail_after = 1;
    fake_bt_state()->ctrl_fails = 1;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_connect_classic(
                                    ut_service(), ADDR_A,
                                    ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF |
                                        ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE));
    ut_expect_calls(STARTED_CALLS ",cl_connect:2,cl_connect:4");

    ut_stop();
    ut_destroy();
}

TEST_CASE("connect - LE: the address is reversed and the running LE scan is stopped first", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_service_discovery_params_t discovery = {
        .tech = ESP_BT_SERVICE_TECH_LE,
    };
    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &discovery));
    TEST_ESP_OK(esp_bt_service_audio_connect_le(ut_service(), ADDR_A, 1, 5000));

    fake_bt_t *fake = fake_bt_state();
    ut_expect_calls_contain("le_acquire,le_scan_start,le_scan_stop,le_release,le_connect");
    TEST_ASSERT_EQUAL_MEMORY(s_on_air_a, fake->le_addr, 6);
    TEST_ASSERT_EQUAL(1, fake->le_addr_type);
    TEST_ASSERT_EQUAL(5000, fake->le_timeout_ms);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->stopped.tech);

    TEST_ESP_OK(esp_bt_service_audio_disconnect_le(ut_service(), ADDR_B));
    TEST_ASSERT_EQUAL_MEMORY(s_on_air_b, fake->le_addr, 6);

    ut_stop();
    ut_destroy();
}

TEST_CASE("disconnect - Classic: every role is disconnected in turn", UT_TAG)
{
    start_classic();

    TEST_ESP_OK(esp_bt_service_audio_disconnect_classic(
        ut_service(), ADDR_B, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_PBAP_PCE));
    ut_expect_calls(STARTED_CALLS ",cl_disconnect:2,cl_disconnect:40");
    TEST_ASSERT_EQUAL_MEMORY(s_addr_b, fake_bt_state()->classic_addr, 6);

    ut_stop();
    ut_destroy();
}

TEST_CASE("playback - every command reaches esp_bt_audio", UT_TAG)
{
    start_classic();

    for (esp_bt_audio_media_ctrl_cmd_t cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY; cmd <= ESP_BT_AUDIO_MEDIA_CTRL_CMD_PREV;
         cmd++) {
        TEST_ESP_OK(esp_bt_service_audio_playback_cmd(ut_service(), cmd));
        TEST_ASSERT_EQUAL(cmd, fake_bt_state()->playback_cmd);
    }
    TEST_ESP_OK(esp_bt_service_audio_request_metadata(
        ut_service(), ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE | ESP_BT_AUDIO_PLAYBACK_METADATA_ARTIST));
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE | ESP_BT_AUDIO_PLAYBACK_METADATA_ARTIST,
                      fake_bt_state()->metadata_mask);
    ut_expect_calls_contain("playback:1,playback:2,playback:3,playback:4,playback:5,metadata");

    ut_stop();
    ut_destroy();
}

TEST_CASE("volume - set, step and notify reach esp_bt_audio", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_audio_set_volume(ut_service(), 0));
    TEST_ESP_OK(esp_bt_service_audio_set_volume(ut_service(), 100));
    TEST_ASSERT_EQUAL(100, fake->volume);
    TEST_ESP_OK(esp_bt_service_audio_step_volume(ut_service(), true));
    TEST_ASSERT_TRUE(fake->volume_up);
    TEST_ESP_OK(esp_bt_service_audio_step_volume(ut_service(), false));
    TEST_ASSERT_FALSE(fake->volume_up);
    TEST_ESP_OK(esp_bt_service_audio_notify_volume(ut_service(), 64));
    TEST_ASSERT_EQUAL(64, fake->volume);
    TEST_ESP_OK(esp_bt_service_audio_notify_volume(ut_service(), 100));
    TEST_ASSERT_EQUAL(100, fake->volume);
    ut_expect_calls_contain("vol_set,vol_set,vol_step,vol_step,vol_notify,vol_notify");

    ut_stop();
    ut_destroy();
}

TEST_CASE("calls - answer, reject and dial reach esp_bt_audio", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_audio_answer_call(ut_service(), 2));
    TEST_ASSERT_EQUAL(2, fake->call_index);
    TEST_ESP_OK(esp_bt_service_audio_reject_call(ut_service(), 3));
    TEST_ASSERT_EQUAL(3, fake->call_index);
    TEST_ESP_OK(esp_bt_service_audio_dial(ut_service(), "+8613800138000"));
    TEST_ASSERT_EQUAL_STRING("+8613800138000", fake->dial_number);
    /* No number is a redial. */
    TEST_ESP_OK(esp_bt_service_audio_dial(ut_service(), NULL));
    TEST_ASSERT_EQUAL_STRING("", fake->dial_number);
    ut_expect_calls_contain("call_answer,call_reject,call_dial,call_dial");

    ut_stop();
    ut_destroy();
}

TEST_CASE("phonebook - fetch passes the list, the first index and the count", UT_TAG)
{
    start_classic();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_audio_fetch_phonebook(ut_service(), ESP_BT_AUDIO_PB_FETCH_TARGET_MISSED_HISTORY, 5, 10));
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PB_FETCH_TARGET_MISSED_HISTORY, fake->pb_target);
    TEST_ASSERT_EQUAL(5, fake->pb_start);
    TEST_ASSERT_EQUAL(10, fake->pb_count);
    TEST_ESP_OK(esp_bt_service_audio_fetch_phonebook(ut_service(), ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB, 0, 0));
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB, fake->pb_target);
    ut_expect_calls_contain("pb_fetch,pb_fetch");

    ut_stop();
    ut_destroy();
}

TEST_CASE("control - invalid arguments: ESP_ERR_INVALID_ARG and no call to esp_bt_audio", UT_TAG)
{
    start_classic();

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_classic(NULL, ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_classic(ut_service(), ADDR_A, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_classic(ut_service(), NULL, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_classic(ut_service(), "AA:BB:CC:DD:EE", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_classic(ut_service(), "aa:bb:cc:dd:ee:ff:00", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_disconnect_classic(NULL, ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_disconnect_classic(ut_service(), ADDR_A, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_disconnect_classic(ut_service(), "phone", ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_le(NULL, ADDR_A, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_le(ut_service(), ADDR_A, 2, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_connect_le(ut_service(), NULL, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_disconnect_le(NULL, ADDR_A));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_disconnect_le(ut_service(), ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_playback_cmd(NULL, ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_playback_cmd(ut_service(), ESP_BT_AUDIO_MEDIA_CTRL_CMD_UNKNOWN));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_playback_cmd(ut_service(), (esp_bt_audio_media_ctrl_cmd_t)99));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_request_metadata(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_request_metadata(ut_service(), 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_set_volume(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_set_volume(ut_service(), 101));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_set_volume(ut_service(), 255));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_step_volume(NULL, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_notify_volume(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_notify_volume(ut_service(), 101));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_notify_volume(ut_service(), 255));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_answer_call(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_reject_call(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_dial(NULL, "10086"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_fetch_phonebook(NULL, ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_fetch_phonebook(ut_service(), (esp_bt_audio_pb_fetch_target_t)0, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      esp_bt_service_audio_fetch_phonebook(ut_service(), (esp_bt_audio_pb_fetch_target_t)6, 0, 0));
    ut_expect_calls(STARTED_CALLS);

    ut_stop();
    ut_destroy();
}

TEST_CASE("control - stopped service or idle audio module: ESP_ERR_INVALID_STATE and no call to esp_bt_audio",
          UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_start();
    ut_expect_calls("hub_init,hub_start,client_open," UT_GAP_SUBSCRIBE);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_connect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_connect_le(ut_service(), ADDR_A, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_disconnect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_disconnect_le(ut_service(), ADDR_A));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_playback_cmd(ut_service(), ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_request_metadata(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_set_volume(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_step_volume(ut_service(), true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_notify_volume(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_answer_call(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_reject_call(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_dial(ut_service(), "10086"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_fetch_phonebook(ut_service(), ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB, 0, 0));
    ut_expect_calls("hub_init,hub_start,client_open," UT_GAP_SUBSCRIBE);

    ut_stop();
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_connect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_playback_cmd(ut_service(), ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY));
    ut_destroy();
}

TEST_CASE("control - esp_bt_audio fails: every call returns the error", UT_TAG)
{
    start_classic();
    fake_bt_state()->ctrl_fails = 20;

    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_connect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_disconnect_classic(ut_service(), ADDR_A, ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_connect_le(ut_service(), ADDR_A, 0, 0));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_disconnect_le(ut_service(), ADDR_A));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_playback_cmd(ut_service(), ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_request_metadata(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_set_volume(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_step_volume(ut_service(), true));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_notify_volume(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_answer_call(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_reject_call(ut_service(), 1));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_dial(ut_service(), "10086"));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_fetch_phonebook(ut_service(), ESP_BT_AUDIO_PB_FETCH_TARGET_MAIN_PB, 0, 0));

    ut_stop();
    ut_destroy();
}

TEST_CASE("events - playback: media command, status, position and metadata", UT_TAG)
{
    start_classic();
    ut_subscribe();

    esp_bt_audio_event_media_ctrl_t cmd = {
        .cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &cmd);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT, ut_events()->media_cmd.cmd);

    esp_bt_audio_event_playback_st_t status = {
        .event = ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_STATUS_CHANGE,
        .evt_param.play_status = ESP_BT_AUDIO_PLAYBACK_STATUS_PLAYING,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_STATUS_CHG, &status);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_STATUS_CHANGE, ut_events()->playback.event);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_STATUS_PLAYING, ut_events()->playback.status);

    status.event = ESP_BT_AUDIO_PLAYBACK_EVENT_PLAY_POS_CHANGED;
    status.evt_param.position = 12345;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_STATUS_CHG, &status);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(12345, ut_events()->playback.position_ms);

    uint8_t title[] = "Night Ride";
    esp_bt_audio_event_playback_metadata_t meta = {
        .type = ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE,
        .length = sizeof(title) - 1,
        .value = title,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE, ut_events()->metadata.type);
    TEST_ASSERT_EQUAL_STRING("Night Ride", ut_events()->metadata.value);

    /* A long text is cut to the size of the payload; cover art is not reported. */
    static uint8_t long_text[ESP_BT_SERVICE_AUDIO_METADATA_MAX_LEN + 40];
    memset(long_text, 'x', sizeof(long_text));
    meta.length = sizeof(long_text);
    meta.value = long_text;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);
    ut_wait_events(5);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_METADATA_MAX_LEN - 1, strlen(ut_events()->metadata.value));

    meta.type = ESP_BT_AUDIO_PLAYBACK_METADATA_COVER_ART;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PLAYBACK_METADATA, &meta);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(5, ut_events()->count);

    ut_stop();
    ut_destroy();
}

TEST_CASE("events - volume: absolute volume and volume step", UT_TAG)
{
    start_classic();
    ut_subscribe();

    esp_bt_audio_event_vol_absolute_t absolute = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .mute = true,
        .vol = 96,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_ABSOLUTE, &absolute);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA, ut_events()->volume.context);
    TEST_ASSERT_TRUE(ut_events()->volume.mute);
    TEST_ASSERT_EQUAL(96, ut_events()->volume.volume);

    esp_bt_audio_event_vol_relative_t relative = {
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .up_down = false,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_VOL_RELATIVE, &relative);
    ut_wait_events(2);
    TEST_ASSERT_FALSE(ut_events()->volume_step.up);

    ut_stop();
    ut_destroy();
}

TEST_CASE("events - calls: call state and telephony status", UT_TAG)
{
    start_classic();
    ut_subscribe();

    esp_bt_audio_event_call_state_t call = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .idx = 1,
        .dir = ESP_BT_AUDIO_CALL_DIR_INCOMING,
        .state = ESP_BT_AUDIO_CALL_STATE_INCOMING,
        .uri = "tel:+8613800138000",
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CALL_STATE_CHG, &call);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_TECH_CLASSIC, ut_events()->call.tech);
    TEST_ASSERT_EQUAL(1, ut_events()->call.index);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CALL_DIR_INCOMING, ut_events()->call.direction);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CALL_STATE_INCOMING, ut_events()->call.state);
    TEST_ASSERT_EQUAL_STRING("tel:+8613800138000", ut_events()->call.uri);

    esp_bt_audio_event_tel_status_chg_t tel = {
        .tech = ESP_BT_AUDIO_TECH_CLASSIC,
        .type = ESP_BT_AUDIO_TEL_STATUS_BATTERY,
        .data.battery.level = 87,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_TEL_STATUS_BATTERY, ut_events()->tel.type);
    TEST_ASSERT_EQUAL(87, ut_events()->tel.battery);

    tel.type = ESP_BT_AUDIO_TEL_STATUS_SIGNAL_STRENGTH;
    tel.data.signal_strength.value = 4;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(4, ut_events()->tel.signal);
    TEST_ASSERT_EQUAL(0, ut_events()->tel.battery);

    tel.type = ESP_BT_AUDIO_TEL_STATUS_ROAMING;
    tel.data.roaming.active = true;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    ut_wait_events(4);
    TEST_ASSERT_TRUE(ut_events()->tel.active);

    tel.type = ESP_BT_AUDIO_TEL_STATUS_NETWORK;
    tel.data.network.available = false;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    ut_wait_events(5);
    TEST_ASSERT_FALSE(ut_events()->tel.active);

    tel.type = ESP_BT_AUDIO_TEL_STATUS_OPERATOR;
    strlcpy(tel.data.operator_name.name, "China Mobile", sizeof(tel.data.operator_name.name));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    ut_wait_events(6);
    TEST_ASSERT_EQUAL_STRING("China Mobile", ut_events()->tel.operator);

    tel.type = ESP_BT_AUDIO_TEL_STATUS_MAX;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_TEL_STATUS_CHG, &tel);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(6, ut_events()->count);

    ut_stop();
    ut_destroy();
}

TEST_CASE("events - phonebook: count, entry and history entry", UT_TAG)
{
    start_classic();
    ut_subscribe();

    uint16_t count = 12;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_COUNT, &count);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(12, ut_events()->pb_count.count);

    char fullname[] = "Li Lei";
    char number[] = "+8613800138000";
    esp_bt_audio_pb_tel_t tel[2] = {
        {.number = number},
        {.number = number},
    };
    esp_bt_audio_pb_entry_t entry = {
        .fullname = fullname,
        .tel_count = 2,
        .tel = tel,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_ENTRY, &entry);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_PHONEBOOK, ut_events()->pb_entry.kind);
    TEST_ASSERT_EQUAL_STRING("Li Lei", ut_events()->pb_entry.name);
    TEST_ASSERT_EQUAL_STRING("+8613800138000", ut_events()->pb_entry.number);
    TEST_ASSERT_EQUAL_STRING("", ut_events()->pb_entry.time);

    /* Without a full name the first and the family name are joined. */
    char first[] = "Han";
    char last[] = "Meimei";
    esp_bt_audio_pb_entry_t parts = {
        .name.first_name = first,
        .name.last_name = last,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_ENTRY, &parts);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL_STRING("Han Meimei", ut_events()->pb_entry.name);
    TEST_ASSERT_EQUAL_STRING("", ut_events()->pb_entry.number);

    char property[] = "MISSED";
    char timestamp[] = "20261126T101500Z";
    esp_bt_audio_pb_history_t history = {
        .entry = entry,
        .property = property,
        .timestamp = timestamp,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_HISTORY, &history);
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_CALL_MISSED, ut_events()->pb_entry.kind);
    TEST_ASSERT_EQUAL_STRING("Li Lei", ut_events()->pb_entry.name);
    TEST_ASSERT_EQUAL_STRING("20261126T101500Z", ut_events()->pb_entry.time);

    strlcpy(property, "dialed", sizeof(property));
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_HISTORY, &history);
    ut_wait_events(5);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_CALL_OUTGOING, ut_events()->pb_entry.kind);

    history.property = NULL;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PHONEBOOK_HISTORY, &history);
    ut_wait_events(6);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_CALL_OTHER, ut_events()->pb_entry.kind);

    ut_stop();
    ut_destroy();
}

TEST_CASE("le audio control - unicast, broadcast, connect cancel, remote capabilities, mic mute and notifications",
          UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0,
                 ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE
                     | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK,
                 true, true);
    ut_start();
    ut_subscribe();
    fake_bt_t *fake = fake_bt_state();

    TEST_ESP_OK(esp_bt_service_audio_le_connect_cancel(ut_service()));
    TEST_ESP_OK(esp_bt_service_audio_le_unicast_start(ut_service()));
    TEST_ESP_OK(esp_bt_service_audio_le_unicast_stop(ut_service()));
    TEST_ESP_OK(esp_bt_service_audio_le_broadcast_source_start(ut_service()));
    TEST_ESP_OK(esp_bt_service_audio_le_broadcast_source_stop(ut_service()));

    /* Broadcast sync stops any running LE discovery first. */
    esp_bt_service_discovery_params_t disc = {.tech = ESP_BT_SERVICE_TECH_LE, .timeout_ms = 5000};
    TEST_ESP_OK(esp_bt_service_start_discovery(ut_service(), &disc));
    esp_bt_service_audio_le_broadcast_sync_cfg_t sync_cfg = {
        .broadcast_name = "Auracast-Demo",
        .broadcast_code = "SecretKey123",
        .encrypted = true,
        .bis_sync = 0x03,
        .timeout_ms = 8000,
    };
    TEST_ESP_OK(esp_bt_service_audio_le_broadcast_sync(ut_service(), &sync_cfg));
    TEST_ASSERT_EQUAL_STRING("Auracast-Demo", fake->bcast_sync_name);
    TEST_ASSERT_TRUE(fake->bcast_sync_encrypted);
    TEST_ASSERT_EQUAL_MEMORY("SecretKey123", fake->bcast_sync_code, 12);
    TEST_ASSERT_EQUAL_HEX32(0x03, fake->bcast_sync_bis);
    TEST_ASSERT_EQUAL(8000, fake->bcast_sync_timeout_ms);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_TECH_LE, ut_events()->stopped.tech);

    TEST_ESP_OK(esp_bt_service_audio_le_broadcast_sync(ut_service(), NULL));
    TEST_ASSERT_EQUAL_STRING("", fake->bcast_sync_name);
    TEST_ASSERT_FALSE(fake->bcast_sync_encrypted);
    TEST_ESP_OK(esp_bt_service_audio_le_broadcast_sync_stop(ut_service()));

    fake->remote_cap_snapshot = (esp_bt_audio_le_remote_capability_snapshot_t) {
        .conn_handle = 9,
        .attempted = 0x0F,
        .available = 0x07,
        .tmap_role_mask = 0x08,
    };
    esp_bt_audio_le_remote_capability_snapshot_t snap = {0};
    TEST_ESP_OK(esp_bt_service_audio_le_get_remote_capabilities(ut_service(), 9, &snap));
    TEST_ASSERT_EQUAL(9, fake->remote_cap_conn_handle);
    TEST_ASSERT_EQUAL(0x07, snap.available);
    TEST_ASSERT_EQUAL(0x08, snap.tmap_role_mask);

    fake->remote_cap_not_found = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_bt_service_audio_le_get_remote_capabilities(ut_service(), 99, &snap));

    TEST_ESP_OK(esp_bt_service_audio_mic_set_mute(ut_service(), true));
    TEST_ASSERT_TRUE(fake->mic_muted);
    esp_bt_audio_mic_mute_state_t mute_state = ESP_BT_AUDIO_MIC_UNMUTED;
    TEST_ESP_OK(esp_bt_service_audio_mic_get_mute(ut_service(), &mute_state));
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_MIC_MUTED, mute_state);

    TEST_ESP_OK(esp_bt_service_audio_reg_playback_notifications(ut_service(), 0x03));
    TEST_ASSERT_EQUAL_HEX32(0x03, fake->playback_notify_mask);

    /* Argument validation and backend failure propagation. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_connect_cancel(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_get_remote_capabilities(NULL, 1, &snap));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_get_remote_capabilities(ut_service(), 1, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_unicast_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_unicast_stop(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_broadcast_source_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_broadcast_source_stop(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_broadcast_sync(NULL, &sync_cfg));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_le_broadcast_sync_stop(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_mic_set_mute(NULL, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_mic_get_mute(NULL, &mute_state));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_mic_get_mute(ut_service(), NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_reg_playback_notifications(NULL, 1));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_bt_service_audio_reg_playback_notifications(ut_service(), 0));

    fake->ctrl_fails = 11;
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_connect_cancel(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_get_remote_capabilities(ut_service(), 9, &snap));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_unicast_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_unicast_stop(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_broadcast_source_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_broadcast_source_stop(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_broadcast_sync(ut_service(), NULL));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_le_broadcast_sync_stop(ut_service()));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_mic_set_mute(ut_service(), false));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_mic_get_mute(ut_service(), &mute_state));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_bt_service_audio_reg_playback_notifications(ut_service(), 1));

    ut_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_le_unicast_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_le_broadcast_source_start(ut_service()));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_le_broadcast_sync(ut_service(), NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_bt_service_audio_mic_set_mute(ut_service(), true));
    ut_destroy();
}
