/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

/**
 * Return code coverage
 *
 *   ESP_OK               every case; this group drives the audio module behind an already
 *                        successful start and checks what it publishes
 *   ESP_ERR_INVALID_ARG  invalid arguments to bt_service_ring_alloc() and bt_service_ring_write()
 */

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#include "esp_fourcc.h"

#include "esp_bt_service.h"
#include "esp_bt_service_audio.h"
#include "esp_bt_service_ops.h"
#include "esp_bt_service_ring.h"
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
#include "esp_ble_audio_tmap_api.h"
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */

#include "fake_bt_backend.h"
#include "test_bt_service_ut.h"

#define UT_TAG  "[esp_bt_service]"

/* ── Group 4: audio module ───────────────────────────────── */

TEST_CASE("visibility - Classic and LE follow the setup", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, false, false);

    ut_start();
    fake_bt_t *fake = fake_bt_state();
    TEST_ASSERT_FALSE(fake->connectable);
    TEST_ASSERT_FALSE(fake->discoverable);
    TEST_ASSERT_EQUAL(1, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(1, fake->adv_calls);
    TEST_ASSERT_FALSE(fake->adv_enabled);
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,scan_mode,le_adv," UT_GAP_SUBSCRIBE);
    ut_stop();
    ut_destroy();

    fake_bt_reset();
    fake_bt_install();
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, true, false);

    ut_start();
    fake = fake_bt_state();
    TEST_ASSERT_EQUAL(0, fake->scan_mode_calls);
    TEST_ASSERT_EQUAL(1, fake->adv_calls);
    TEST_ASSERT_TRUE(fake->adv_enabled);
    ut_expect_calls("hub_init,hub_start,audio_init,client_open,le_adv," UT_GAP_SUBSCRIBE);
    ut_stop();
    ut_destroy();
}

TEST_CASE("media role - reports the directions of the selected audio roles", UT_TAG)
{
    static const struct {
        uint32_t  classic;
        uint32_t  le;
        esp_media_role_t  role;
    } cases[] = {
        {0, 0, ESP_MEDIA_ROLE_NONE},
        {ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, ESP_MEDIA_ROLE_SRC},
        {ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SRC, 0, ESP_MEDIA_ROLE_SINK},
        {ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, 0, ESP_MEDIA_ROLE_SRC_SINK},
        {ESP_BT_AUDIO_CLASSIC_ROLE_HFP_AG, 0, ESP_MEDIA_ROLE_SRC_SINK},
        {ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT, 0, ESP_MEDIA_ROLE_NONE},
        {0, ESP_BT_AUDIO_LE_ROLE_UNICAST_SERVER, ESP_MEDIA_ROLE_SRC_SINK},
        {0, ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT, ESP_MEDIA_ROLE_SINK},
        {0, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, ESP_MEDIA_ROLE_SRC},
        {0, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE, ESP_MEDIA_ROLE_SINK},
        {0, ESP_BT_AUDIO_LE_ROLE_SCAN_DELEGATOR, ESP_MEDIA_ROLE_NONE},
        {ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF, ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT,
         ESP_MEDIA_ROLE_SRC_SINK},
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        esp_media_role_t role = ESP_MEDIA_ROLE_SRC_SINK;
        ut_set_roles(cases[i].classic, cases[i].le, true, true);
        TEST_ESP_OK(esp_media_service_get_role(ESP_SERVICE_BASE(ut_service()), &role));
        TEST_ASSERT_EQUAL(cases[i].role, role);
    }
#if CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP
    static const struct {
        uint32_t          roles;
        uint8_t           snk_cnt;
        uint8_t           src_cnt;
        esp_media_role_t  role;
    } tmap_cases[] = {
        {ESP_BLE_AUDIO_TMAP_ROLE_UMR, 0, 0, ESP_MEDIA_ROLE_SRC},
        {ESP_BLE_AUDIO_TMAP_ROLE_BMR, 0, 0, ESP_MEDIA_ROLE_SRC},
        {ESP_BLE_AUDIO_TMAP_ROLE_UMS, 0, 0, ESP_MEDIA_ROLE_SINK},
        {ESP_BLE_AUDIO_TMAP_ROLE_BMS, 0, 0, ESP_MEDIA_ROLE_SINK},
        {ESP_BLE_AUDIO_TMAP_ROLE_CT, 1, 0, ESP_MEDIA_ROLE_SRC},
        {ESP_BLE_AUDIO_TMAP_ROLE_CT, 0, 1, ESP_MEDIA_ROLE_SINK},
        {ESP_BLE_AUDIO_TMAP_ROLE_CG, 1, 1, ESP_MEDIA_ROLE_SRC_SINK},
        {ESP_BLE_AUDIO_TMAP_ROLE_CT | ESP_BLE_AUDIO_TMAP_ROLE_UMR | ESP_BLE_AUDIO_TMAP_ROLE_BMR, 2, 1,
         ESP_MEDIA_ROLE_SRC_SINK},
    };
    for (size_t i = 0; i < sizeof(tmap_cases) / sizeof(tmap_cases[0]); i++) {
        esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
        setup.audio.le.user_case = ESP_BT_AUDIO_LE_USER_CASE_TMAP;
        setup.audio.le.roles = tmap_cases[i].roles;
        setup.audio.le.snk_cnt = tmap_cases[i].snk_cnt;
        setup.audio.le.src_cnt = tmap_cases[i].src_cnt;
        setup.connectable = true;
        setup.discoverable = true;
        TEST_ESP_OK(esp_bt_service_apply_setup(ut_service(), &setup));
        esp_media_role_t role = ESP_MEDIA_ROLE_NONE;
        TEST_ESP_OK(esp_media_service_get_role(ESP_SERVICE_BASE(ut_service()), &role));
        TEST_ASSERT_EQUAL(tmap_cases[i].role, role);
    }
#endif  /* CONFIG_BT_AUDIO && CONFIG_BT_ISO && CONFIG_BT_TMAP */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_get_role(NULL, &(esp_media_role_t) {0}));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_media_service_get_role(ESP_SERVICE_BASE(ut_service()), NULL));

    /* The role follows the setup until the service runs. */
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    esp_media_role_t role = ESP_MEDIA_ROLE_NONE;
    TEST_ESP_OK(esp_media_service_get_role(ESP_SERVICE_BASE(ut_service()), &role));
    TEST_ASSERT_EQUAL(ESP_MEDIA_ROLE_SRC, role);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - Classic profile state: published with the address as written", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_audio_event_classic_profile_st_t st = {
        .role = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK,
        .state = ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED,
        .addr = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
        .reason = 7,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_CLASSIC_PROFILE_STATE_CHG, &st);
    /* The link also publishes ESP_BT_SERVICE_EVENT_PEER_CONNECTED. */
    ut_wait_events(2);

    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, ut_events()->profile.role);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_CLASSIC_PROFILE_STATE_CONNECTED, ut_events()->profile.state);
    TEST_ASSERT_EQUAL(7, ut_events()->profile.reason);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", ut_events()->profile.addr);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - LE peer state: published with the address reversed", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_audio_event_le_peer_st_t st = {
        .state = ESP_BT_AUDIO_LE_PEER_STATE_SECURED,
        .addr = {0xFF, 0xEE, 0xDD, 0xCC, 0xBB, 0xAA},
        .conn_handle = 7,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_PEER_STATE_CHG, &st);
    /* The secured peer also publishes ESP_BT_SERVICE_EVENT_PEER_CONNECTED. */
    ut_wait_events(2);

    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_LE_PEER_STATE_SECURED, ut_events()->le_peer.state);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", ut_events()->le_peer.addr);
    TEST_ASSERT_EQUAL(7, ut_events()->le_peer.conn_handle);
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - stream states: mapped to the service streams", UT_TAG)
{
    static const struct {
        esp_bt_audio_stream_dir_t  direction;
        uint32_t  context;
        esp_media_stream_id_t  stream;
    } cases[] = {
        {ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA, ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA},
        {ESP_BT_AUDIO_STREAM_DIR_SINK, ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL, ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE},
        {ESP_BT_AUDIO_STREAM_DIR_SOURCE, ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA, ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA},
        {ESP_BT_AUDIO_STREAM_DIR_SOURCE, ESP_BT_AUDIO_STREAM_CONTEXT_CONVERSATIONAL, ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE},
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_bt_state()->stream = (bt_service_audio_stream_t) {
            .direction = cases[i].direction,
            .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
            .context = cases[i].context,
            .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
            .sample_rate = 44100,
            .channels = 2,
            .bits = 16,
        };
        esp_bt_audio_event_stream_st_t st = {
            .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)(0x1000 + i),
            .state = ESP_BT_AUDIO_STREAM_STATE_ALLOCATED,
        };
        int before = ut_events()->count;

        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
        vTaskDelay(pdMS_TO_TICKS(50));
        TEST_ASSERT_EQUAL(before, ut_events()->count);

        st.state = ESP_BT_AUDIO_STREAM_STATE_STARTED;
        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
        ut_wait_events(before + 1);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED, ut_events()->stream_event);
        TEST_ASSERT_EQUAL(cases[i].stream, ut_events()->stream.stream);
        TEST_ASSERT_EQUAL(cases[i].direction, ut_events()->stream.direction);
        TEST_ASSERT_EQUAL(cases[i].context, ut_events()->stream.context);
        TEST_ASSERT_EQUAL(ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP, ut_events()->stream.profile);
        TEST_ASSERT_EQUAL(ESP_FOURCC_SBC, ut_events()->stream.codec);
        TEST_ASSERT_EQUAL(44100, ut_events()->stream.sample_rate);
        TEST_ASSERT_EQUAL(2, ut_events()->stream.channels);
        TEST_ASSERT_EQUAL(16, ut_events()->stream.bits);

        st.state = ESP_BT_AUDIO_STREAM_STATE_STOPPED;
        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
        ut_wait_events(before + 2);
        TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED, ut_events()->stream_event);
        TEST_ASSERT_EQUAL(cases[i].stream, ut_events()->stream.stream);
    }
    ut_stop();
    ut_destroy();
}

TEST_CASE("event - stream end: reported once whether or not STOPPED precedes RELEASED", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_audio_event_stream_st_t st = {
        .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x2000,
        .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED, ut_events()->stream_event);
    st.state = ESP_BT_AUDIO_STREAM_STATE_STOPPED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED, ut_events()->stream_event);
    st.state = ESP_BT_AUDIO_STREAM_STATE_RELEASED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(2, ut_events()->count);

    st.stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x2001;
    st.state = ESP_BT_AUDIO_STREAM_STATE_STARTED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED, ut_events()->stream_event);
    st.state = ESP_BT_AUDIO_STREAM_STATE_RELEASED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    ut_wait_events(4);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED, ut_events()->stream_event);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA, ut_events()->stream.stream);

    /* A new run forgets the streams of the previous one; the subscriber stays subscribed. */
    ut_stop();
    ut_start();
    int before = ut_events()->count;
    st.stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x2000;
    st.state = ESP_BT_AUDIO_STREAM_STATE_RELEASED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(before, ut_events()->count);

    st.state = ESP_BT_AUDIO_STREAM_STATE_STARTED;
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    ut_wait_events(before + 1);
    TEST_ASSERT_EQUAL(ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED, ut_events()->stream_event);
    ut_stop();
    ut_destroy();
}

#define TRACKED_TEST_STREAM_COUNT  9
#define TRACKED_TEST_BASE_RATE     16000

/**
 * @brief  Tracks started and stopped stream events across more than 8 concurrent handles
 */
typedef struct {
    _Atomic int       started_count;  /*!< Total ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED events seen */
    _Atomic int       stopped_count;  /*!< Total ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED events seen */
    _Atomic uint32_t  stopped_mask;   /*!< Bitmask of stopped stream indices decoded from sample_rate */
} multi_stream_track_ctx_t;

static void multi_stream_event_handler(const adf_event_t *event, void *ctx)
{
    multi_stream_track_ctx_t *track = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED) {
        atomic_fetch_add(&track->started_count, 1);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED) {
        const esp_bt_service_audio_stream_payload_t *payload = event->payload;
        if (payload->sample_rate >= TRACKED_TEST_BASE_RATE) {
            uint32_t idx = (payload->sample_rate - TRACKED_TEST_BASE_RATE) / 100U;
            if (idx < TRACKED_TEST_STREAM_COUNT) {
                atomic_fetch_or(&track->stopped_mask, 1U << idx);
            }
        }
        atomic_fetch_add(&track->stopped_count, 1);
    }
}

TEST_CASE("event - more than 8 streams started and ended out of order: all report STOPPED", UT_TAG)
{
    multi_stream_track_ctx_t track = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.handler = multi_stream_event_handler;
    info.handler_ctx = &track;
    TEST_ESP_OK(esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info));

    for (uint32_t i = 0; i < TRACKED_TEST_STREAM_COUNT; i++) {
        fake_bt_state()->stream = (bt_service_audio_stream_t) {
            .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
            .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
            .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
            .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
            .sample_rate = TRACKED_TEST_BASE_RATE + i * 100U,
            .channels = 2,
            .bits = 16,
        };
        esp_bt_audio_event_stream_st_t st = {
            .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)(0x5001U + i),
            .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
        };
        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    }

    fake_bt_state()->stream = (bt_service_audio_stream_t) {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
        .sample_rate = TRACKED_TEST_BASE_RATE,
        .channels = 2,
        .bits = 16,
    };
    esp_bt_audio_event_stream_st_t dup_st = {
        .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x5001U,
        .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &dup_st);

    for (int waited = 0;
         atomic_load(&track.started_count) < (TRACKED_TEST_STREAM_COUNT + 1) && waited < 4000;
         waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL_INT(TRACKED_TEST_STREAM_COUNT + 1, atomic_load(&track.started_count));

    static const uint32_t stop_order[TRACKED_TEST_STREAM_COUNT] = {4, 1, 7, 2, 8, 3, 6, 5, 0};
    for (size_t i = 0; i < TRACKED_TEST_STREAM_COUNT; i++) {
        esp_bt_audio_event_stream_st_t st = {
            .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)(0x5001U + stop_order[i]),
            .state = ESP_BT_AUDIO_STREAM_STATE_STOPPED,
        };
        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
    }

    for (int waited = 0;
         atomic_load(&track.stopped_count) < TRACKED_TEST_STREAM_COUNT && waited < 4000;
         waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL_INT(TRACKED_TEST_STREAM_COUNT, atomic_load(&track.stopped_count));
    TEST_ASSERT_EQUAL_HEX32((1U << TRACKED_TEST_STREAM_COUNT) - 1U, atomic_load(&track.stopped_mask));

    esp_bt_audio_event_stream_st_t rel_st = {
        .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x5001U,
        .state = ESP_BT_AUDIO_STREAM_STATE_RELEASED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &rel_st);
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL_INT(TRACKED_TEST_STREAM_COUNT, atomic_load(&track.stopped_count));

    ut_stop();
    ut_destroy();
}

TEST_CASE("event - codec types: reported as FourCC", UT_TAG)
{
    static const struct {
        esp_bt_audio_stream_codec_type_t  codec;
        uint32_t  fourcc;
    } cases[] = {
        {ESP_BT_AUDIO_STREAM_CODEC_SBC, ESP_FOURCC_SBC},
        {ESP_BT_AUDIO_STREAM_CODEC_AAC, ESP_FOURCC_AAC},
        {ESP_BT_AUDIO_STREAM_CODEC_LC3, ESP_FOURCC_LC3},
        {ESP_BT_AUDIO_STREAM_CODEC_UNKNOWN, 0},
    };

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        fake_bt_state()->stream.codec_type = cases[i].codec;
        esp_bt_audio_event_stream_st_t st = {
            .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)(0x3000 + i),
            .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
        };
        fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);
        ut_wait_events((int)i + 1);
        TEST_ASSERT_EQUAL(cases[i].fourcc, ut_events()->stream.codec);
    }
    ut_stop();
    ut_destroy();
}

TEST_CASE("names - every event has a name and unknown ids have none", UT_TAG)
{
    const char *name = NULL;

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    static const struct {
        esp_bt_service_event_t  event;
        const char *name;
    } cases[] = {
        {ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE, "AUDIO_PROFILE_STATE"},
        {ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE, "AUDIO_LE_PEER_STATE"},
        {ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED, "AUDIO_STREAM_STARTED"},
        {ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED, "AUDIO_STREAM_STOPPED"},
        {ESP_BT_SERVICE_EVENT_DEVICE_FOUND, "DEVICE_FOUND"},
        {ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED, "DISCOVERY_STOPPED"},
        {ESP_BT_SERVICE_EVENT_PEER_CONNECTED, "PEER_CONNECTED"},
        {ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED, "PEER_DISCONNECTED"},
        {ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD, "AUDIO_MEDIA_CMD"},
        {ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS, "AUDIO_PLAYBACK_STATUS"},
        {ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA, "AUDIO_PLAYBACK_METADATA"},
        {ESP_BT_SERVICE_EVENT_AUDIO_VOLUME, "AUDIO_VOLUME"},
        {ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP, "AUDIO_VOLUME_STEP"},
        {ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE, "AUDIO_CALL_STATE"},
        {ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS, "AUDIO_TEL_STATUS"},
        {ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT, "AUDIO_PHONEBOOK_COUNT"},
        {ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY, "AUDIO_PHONEBOOK_ENTRY"},
#if CONFIG_ESP_BT_SERVICE_PAN_SUPPORT
        {ESP_BT_SERVICE_EVENT_PAN_STATE, "PAN_STATE"},
        {ESP_BT_SERVICE_EVENT_PAN_LINK, "PAN_LINK"},
        {ESP_BT_SERVICE_EVENT_PAN_CONGESTION, "PAN_CONGESTION"},
        {ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED, "PAN_RX_DROPPED"},
#endif  /* CONFIG_ESP_BT_SERVICE_PAN_SUPPORT */
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TEST_ESP_OK(esp_service_get_event_name(ESP_SERVICE_BASE(ut_service()), cases[i].event, &name));
        TEST_ASSERT_EQUAL_STRING(cases[i].name, name);
    }
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_service_get_event_name(ESP_SERVICE_BASE(ut_service()), 9999, &name));
    ut_destroy();
}

/**
 * @brief  Synchronization state for holding the service event task in a subscriber callback
 */
typedef struct {
    SemaphoreHandle_t  entered;  /*!< Signaled once when the subscriber enters the blocking callback */
    SemaphoreHandle_t  release;  /*!< Waited on once so the test can saturate the event queue */
    _Atomic bool       blocked;  /*!< Ensures only the first event blocks while queued events drain */
} stream_queue_block_ctx_t;

static void block_event_handler(const adf_event_t *event, void *ctx)
{
    stream_queue_block_ctx_t *block = ctx;

    if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD && !atomic_exchange(&block->blocked, true)) {
        xSemaphoreGive(block->entered);
        xSemaphoreTake(block->release, portMAX_DELAY);
    }
}

TEST_CASE("event - stream started when event queue is full: retained reference is released", UT_TAG)
{
    stream_queue_block_ctx_t block = {0};

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();

    block.entered = xSemaphoreCreateBinary();
    if (block.entered == NULL) {
        ut_stop();
        ut_destroy();
        TEST_FAIL_MESSAGE("Failed to create entered semaphore");
    }
    block.release = xSemaphoreCreateBinary();
    if (block.release == NULL) {
        vSemaphoreDelete(block.entered);
        ut_stop();
        ut_destroy();
        TEST_FAIL_MESSAGE("Failed to create release semaphore");
    }

    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.event_id = ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD;
    info.handler = block_event_handler;
    info.handler_ctx = &block;
    esp_err_t sub_ret = esp_service_event_subscribe(ESP_SERVICE_BASE(ut_service()), &info);
    if (sub_ret != ESP_OK) {
        vSemaphoreDelete(block.entered);
        vSemaphoreDelete(block.release);
        ut_stop();
        ut_destroy();
        TEST_ESP_OK(sub_ret);
    }

    esp_bt_audio_event_media_ctrl_t media_cmd = {
        .cmd = ESP_BT_AUDIO_MEDIA_CTRL_CMD_PLAY,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    if (xSemaphoreTake(block.entered, pdMS_TO_TICKS(4000)) != pdTRUE) {
        xSemaphoreGive(block.release);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(block.entered);
        vSemaphoreDelete(block.release);
        TEST_FAIL_MESSAGE("Timed out waiting for subscriber callback");
    }

    for (int i = 0; i < 24; i++) {
        fake_bt_emit(ESP_BT_AUDIO_EVENT_MEDIA_CTRL_CMD, &media_cmd);
    }

    bt_service_audio_stream_t props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
        .sample_rate = 44100,
        .channels = 2,
        .bits = 16,
    };
    esp_bt_audio_stream_handle_t handle = fake_bt_stream_open(&props);
    if (handle == NULL) {
        xSemaphoreGive(block.release);
        ut_stop();
        ut_destroy();
        vSemaphoreDelete(block.entered);
        vSemaphoreDelete(block.release);
        TEST_FAIL_MESSAGE("Failed to open fake stream");
    }

    esp_bt_audio_event_stream_st_t st = {
        .stream_handle = handle,
        .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);

    int refs_before_unblock = fake_bt_stream_refs(handle);

    xSemaphoreGive(block.release);
    ut_stop();
    int refs_after_unblock = fake_bt_stream_refs(handle);

    ut_destroy();
    fake_bt_stream_close(handle);
    vSemaphoreDelete(block.entered);
    vSemaphoreDelete(block.release);

    TEST_ASSERT_EQUAL_INT(0, refs_before_unblock);
    TEST_ASSERT_EQUAL_INT(0, refs_after_unblock);
}

extern const bt_service_audio_backend_t *__real_bt_service_audio_backend_default(void);

TEST_CASE("event - stream snapshot oversized codec config: dropped without retaining", UT_TAG)
{
    const bt_service_audio_backend_t *real_backend = __real_bt_service_audio_backend_default();
    TEST_ASSERT_NOT_NULL(real_backend);
    TEST_ASSERT_NOT_NULL(real_backend->stream_snapshot);

    bt_service_audio_stream_t snapshot = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, real_backend->stream_snapshot(NULL, &snapshot));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      real_backend->stream_snapshot((esp_bt_audio_stream_handle_t)(uintptr_t)0x1234, NULL));

    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK, 0, true, true);
    ut_start();
    ut_subscribe();

    bt_service_audio_stream_t props = {
        .direction = ESP_BT_AUDIO_STREAM_DIR_SINK,
        .profile = ESP_BT_AUDIO_STREAM_PROFILE_CLASSIC_A2DP,
        .context = ESP_BT_AUDIO_STREAM_CONTEXT_MEDIA,
        .codec_type = ESP_BT_AUDIO_STREAM_CODEC_SBC,
        .sample_rate = 44100,
        .channels = 2,
        .bits = 16,
        .codec_cfg_size = BT_SERVICE_AUDIO_CODEC_CFG_MAX + 1,
    };
    esp_bt_audio_stream_handle_t handle = fake_bt_stream_open(&props);
    if (handle == NULL) {
        ut_stop();
        ut_destroy();
        TEST_FAIL_MESSAGE("Failed to open fake stream");
    }

    esp_bt_audio_event_stream_st_t st = {
        .stream_handle = handle,
        .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &st);

    fake_bt_state()->stream = props;
    esp_bt_audio_event_stream_st_t fallback_st = {
        .stream_handle = (esp_bt_audio_stream_handle_t)(uintptr_t)0x4000,
        .state = ESP_BT_AUDIO_STREAM_STATE_STARTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_STREAM_STATE_CHG, &fallback_st);

    vTaskDelay(pdMS_TO_TICKS(50));
    int events_count = ut_events()->count;
    int refs = fake_bt_stream_refs(handle);

    ut_stop();
    ut_destroy();
    fake_bt_stream_close(handle);

    TEST_ASSERT_EQUAL_INT(0, events_count);
    TEST_ASSERT_EQUAL_INT(0, refs);
}

TEST_CASE("ring - alloc and write validation, oversized drop, and wraparound: sample alignment preserved", UT_TAG)
{
    bt_service_ring_t ring = {0};

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_alloc(NULL, 16, 4, 32, 4));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_alloc(&ring, 0, 4, 32, 4));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_alloc(&ring, 16, 0, 32, 4));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_alloc(&ring, 18, 4, 32, 4));
    TEST_ASSERT_NULL(ring.data);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_write(NULL, NULL, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_write(&ring, NULL, 0));

    TEST_ESP_OK(bt_service_ring_alloc(&ring, 16, 4, 32, 4));
    TEST_ASSERT_NOT_NULL(ring.data);

    TEST_ESP_OK(bt_service_ring_write(&ring, NULL, 0));
    TEST_ASSERT_EQUAL_UINT(0, ring.len);
    TEST_ASSERT_EQUAL_UINT(0, ring.overflows);

    uint8_t initial[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    TEST_ESP_OK(bt_service_ring_write(&ring, initial, sizeof(initial)));
    TEST_ASSERT_EQUAL_UINT(4, ring.len);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_write(&ring, NULL, 4));
    TEST_ASSERT_EQUAL_UINT(4, ring.len);

    uint8_t unaligned[21] = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bt_service_ring_write(&ring, unaligned, sizeof(unaligned)));
    TEST_ASSERT_EQUAL_UINT(4, ring.len);
    TEST_ASSERT_EQUAL_UINT(0, ring.overflows);

    uint8_t out[16] = {0};
    TEST_ASSERT_EQUAL_UINT(4, bt_service_ring_read(&ring, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(initial, out, sizeof(initial));
    TEST_ASSERT_EQUAL_UINT(0, ring.len);

    uint8_t oversized[20] = {0};
    for (size_t i = 0; i < sizeof(oversized); i++) {
        oversized[i] = (uint8_t)i;
    }
    TEST_ESP_OK(bt_service_ring_write(&ring, oversized, sizeof(oversized)));
    TEST_ASSERT_EQUAL_UINT(16, ring.len);
    TEST_ASSERT_EQUAL_UINT32(4, ring.overflows);

    memset(out, 0, sizeof(out));
    TEST_ASSERT_EQUAL_UINT(16, bt_service_ring_read(&ring, out, sizeof(out)));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(&oversized[4], out, 16);
    TEST_ASSERT_EQUAL_UINT(0, ring.len);

    /* Advance pos into the middle of the ring so the next write wraps across the end. */
    uint8_t pre[12] = {0};
    for (size_t i = 0; i < sizeof(pre); i++) {
        pre[i] = (uint8_t)(0x20 + i);
    }
    TEST_ESP_OK(bt_service_ring_write(&ring, pre, sizeof(pre)));
    TEST_ASSERT_EQUAL_UINT(8, bt_service_ring_read(&ring, out, 8));
    TEST_ASSERT_EQUAL_UINT(4, ring.len);
    TEST_ASSERT_EQUAL_UINT(0, ring.len % ring.sample_bytes);

    uint8_t wrap[12] = {0};
    for (size_t i = 0; i < sizeof(wrap); i++) {
        wrap[i] = (uint8_t)(0x40 + i);
    }
    TEST_ESP_OK(bt_service_ring_write(&ring, wrap, sizeof(wrap)));
    TEST_ASSERT_EQUAL_UINT(16, ring.len);
    TEST_ASSERT_EQUAL_UINT(0, ring.len % ring.sample_bytes);

    /* A subsequent wrapped write overflows by one whole sample while keeping alignment. */
    uint8_t extra[8] = {0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67};
    TEST_ESP_OK(bt_service_ring_write(&ring, extra, sizeof(extra)));
    TEST_ASSERT_EQUAL_UINT(16, ring.len);
    TEST_ASSERT_EQUAL_UINT(0, ring.len % ring.sample_bytes);
    TEST_ASSERT_EQUAL_UINT32(12, ring.overflows);

    memset(out, 0, sizeof(out));
    TEST_ASSERT_EQUAL_UINT(16, bt_service_ring_read(&ring, out, sizeof(out)));
    uint8_t expected[16] = {
        0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4A, 0x4B,
        0x60, 0x61, 0x62, 0x63,
        0x64, 0x65, 0x66, 0x67,
    };
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, out, sizeof(expected));
    TEST_ASSERT_EQUAL_UINT(0, ring.len);

    bt_service_ring_free(&ring);
    TEST_ASSERT_NULL(ring.data);
    TEST_ASSERT_EQUAL_UINT(0, ring.cap);
}

TEST_CASE("event - LE Audio events: service discovery, capabilities, sync lost, unicast rejected, mic mute", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_UNICAST_CLIENT | ESP_BT_AUDIO_LE_ROLE_BROADCAST_SINK, true, true);
    ut_start();
    ut_subscribe();

    esp_bt_audio_event_le_service_discovery_st_t disc = {
        .conn_handle = 3,
        .state = ESP_BT_AUDIO_LE_SERVICE_DISCOVERY_RESOLVED,
        .status = 0,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_SERVICE_DISCOVERY_STATE_CHG, &disc);
    ut_wait_events(1);
    TEST_ASSERT_EQUAL(3, ut_events()->le_disc.conn_handle);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_LE_SERVICE_DISCOVERY_RESOLVED, ut_events()->le_disc.state);

    /* MCS_SERVER becoming available automatically subscribes to playback notifications. */
    esp_bt_audio_event_le_remote_capability_st_t cap = {
        .conn_handle = 3,
        .capability = ESP_BT_AUDIO_LE_REMOTE_CAPABILITY_MCS_SERVER,
        .state = ESP_BT_AUDIO_LE_CAPABILITY_STATE_AVAILABLE,
        .status = 0,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITY_STATE_CHG, &cap);
    ut_wait_events(2);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_LE_REMOTE_CAPABILITY_MCS_SERVER, ut_events()->le_cap.capability);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_LE_CAPABILITY_STATE_AVAILABLE, ut_events()->le_cap.state);
    TEST_ASSERT_NOT_EQUAL(0, fake_bt_state()->playback_notify_mask);

    esp_bt_audio_le_remote_capability_snapshot_t snap = {
        .conn_handle = 3,
        .attempted = 0x3F,
        .available = 0x25,
        .tmap_role_mask = 0x08,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_LE_REMOTE_CAPABILITIES_COMPLETE, &snap);
    ut_wait_events(3);
    TEST_ASSERT_EQUAL(3, ut_events()->le_caps_complete.conn_handle);
    TEST_ASSERT_EQUAL(0x25, ut_events()->le_caps_complete.available);
    TEST_ASSERT_EQUAL(0x08, ut_events()->le_caps_complete.tmap_role_mask);

    fake_bt_emit(ESP_BT_AUDIO_EVENT_BIG_SYNC_LOST, NULL);
    fake_bt_emit(ESP_BT_AUDIO_EVENT_PA_SYNC_LOST, NULL);
    ut_wait_events(5);
    TEST_ASSERT_EQUAL(1, ut_events()->big_sync_lost);
    TEST_ASSERT_EQUAL(1, ut_events()->pa_sync_lost);

    esp_bt_audio_event_unicast_rejected_t rej = {
        .conn_handle = 4,
        .reason = ESP_BT_AUDIO_UNICAST_REJECT_CODEC,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_UNICAST_REJECTED, &rej);
    ut_wait_events(6);
    TEST_ASSERT_EQUAL(4, ut_events()->le_uc_rejected.conn_handle);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_UNICAST_REJECT_CODEC, ut_events()->le_uc_rejected.reason);

    esp_bt_audio_event_mic_mute_t mic = {
        .mute = ESP_BT_AUDIO_MIC_MUTED,
    };
    fake_bt_emit(ESP_BT_AUDIO_EVENT_MIC_MUTE, &mic);
    ut_wait_events(7);
    TEST_ASSERT_EQUAL(ESP_BT_AUDIO_MIC_MUTED, ut_events()->mic_mute.mute);

    ut_stop();
    ut_destroy();
}

TEST_CASE("visibility - Broadcast Source role advertises when discoverable even if connectable is false", UT_TAG)
{
    ut_create(ESP_BT_SERVICE_HOST_OWNED);
    ut_set_roles(0, ESP_BT_AUDIO_LE_ROLE_BROADCAST_SOURCE, false, true);
    ut_start();

    TEST_ASSERT_TRUE(fake_bt_state()->adv_enabled);
    TEST_ESP_OK(esp_bt_service_set_visibility(ut_service(), false, false));
    TEST_ASSERT_FALSE(fake_bt_state()->adv_enabled);

    ut_stop();
    ut_destroy();
}
