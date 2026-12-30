/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_board_manager.h"
#include "esp_capture_service_ops.h"
#include "esp_heap_caps.h"
#include "esp_extractor_service_ops.h"
#include "esp_muxer_service_ops.h"
#include "unity.h"
#include "adf_lang.h"
#include "adf_lang_core.h"

#define PLAY_WAIT_MS      8000
#define TEST_DIR          "/sdcard/adf_lang_test"
#define TEST_RECORD_PATH  TEST_DIR "/rec.wav"
#define TEST_LIST_PATH    TEST_DIR "/list.json"

// Unity aborts on the first failed assertion. Always close media handles before the next case.
static adf_lang_player_handle_t player;
static adf_lang_capture_handle_t rec;
static adf_lang_playlist_handle_t list;
static esp_extractor_service_t *extractor;
static esp_muxer_service_t *muxer;
static bool codecs;
static bool linked;
static bool s_created_directory;
static _Thread_local bool s_fail_timer;
static _Thread_local bool s_fail_storage;
static _Thread_local bool s_fail_start;

void tearDown(void)
{
    // An assertion in tearDown aborts immediately if the test has already failed.
    // Run every release and reset the fixture before checking any results.
    s_fail_timer = false;
    s_fail_storage = false;
    s_fail_start = false;
    bool ok = true;
    if (linked) {
        ok &= esp_service_stop(ESP_SERVICE_BASE(extractor)) == ESP_OK;
        ok &= esp_service_stop(ESP_SERVICE_BASE(muxer)) == ESP_OK;
        ok &= esp_media_service_unlink(ESP_SERVICE_BASE(extractor), 0, ESP_SERVICE_BASE(muxer), 0) == ESP_OK;
        linked = false;
    }
    if (muxer && esp_media_service_deinit(ESP_SERVICE_BASE(muxer)) != ESP_OK) {
        ok = false;
    } else {
        free(muxer);
    }
    if (extractor && esp_media_service_deinit(ESP_SERVICE_BASE(extractor)) != ESP_OK) {
        ok = false;
    } else {
        free(extractor);
    }
    if (codecs) {
        adf_lang_core_release(ADF_LANG_EXTRACTORS | ADF_LANG_CODEC_MUXER);
        codecs = false;
    }
    if (s_created_directory) {
        (void)rmdir(TEST_DIR);
        s_created_directory = false;
    }
    ok &= !rec || adf_lang_capture_destroy(rec) == ESP_OK;
    ok &= !player || adf_lang_player_destroy(player) == ESP_OK;
    ok &= !list || adf_lang_playlist_destroy(list) == ESP_OK;
    extractor = NULL;
    muxer = NULL;
    rec = NULL;
    player = NULL;
    list = NULL;
    adf_lang_event_stats_t stats = {0};
    ok &= adf_lang_event_get_stats(&stats) == ESP_OK;
    ok &= adf_lang_event_deinit() == ESP_OK;
    TEST_ASSERT_TRUE_MESSAGE(ok, "Media teardown failed");
    TEST_ASSERT_EQUAL_UINT32(0, stats.active_handles);
    TEST_ASSERT_EQUAL_UINT32(0, stats.retained_ops);
}

static void expect_player_event(int type)
{
    TickType_t start = xTaskGetTickCount();
    adf_lang_event_t ev;
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(PLAY_WAIT_MS)) {
        if (adf_lang_event_poll(&ev, 10) == ESP_OK && ev.handle == player &&
            ev.src == ADF_LANG_EVENT_SRC_PLAYER && ev.type == type) {
            TEST_ASSERT_EQUAL_INT(0, ev.stream);
            TEST_ASSERT_EQUAL(type == ADF_LANG_PLAYER_EVT_ERROR ? ESP_FAIL : ESP_OK, ev.err);
            return;
        }
    }
    TEST_FAIL_MESSAGE("Timed out waiting for player event");
}

static void expect_player_state(adf_lang_player_state_t expected)
{
    adf_lang_player_state_t state;
    for (int i = 0; i < 300; i++) {
        TEST_ESP_OK(adf_lang_player_get_state(player, 0, &state));
        if (state == expected) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    TEST_ASSERT_EQUAL(expected, state);
}

static uint32_t expect_result(adf_lang_op_id_t op, adf_lang_op_state_t expected)
{
    adf_lang_op_result_t result;
    TEST_ESP_OK(adf_lang_op_wait(op, PLAY_WAIT_MS, &result));
    TEST_ESP_OK(adf_lang_op_release(op));
    TEST_ASSERT_EQUAL(expected, result.state);
    return result.bytes;
}

static void make_player(bool sdcard)
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = sdcard;
    TEST_ESP_OK(adf_lang_player_create(&cfg, &player));
    TEST_ASSERT_NOT_NULL(player);
}

TEST_CASE("player - mix only before start, controls work, missing file raises ERROR", "[adf_lang]")
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.stream_num = 2;
    TEST_ESP_OK(adf_lang_player_create(&cfg, &player));
    adf_lang_player_mix_t mix = ADF_LANG_PLAYER_MIX_DEFAULT();
    mix.gain = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_mix(player, 0, &mix));
    mix.gain = 100;
    TEST_ESP_OK(adf_lang_player_set_mix(player, 0, &mix));
    mix.priority = ADF_LANG_PLAYER_PRIO_NOTIFY;
    TEST_ESP_OK(adf_lang_player_set_mix(player, 1, &mix));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_player_play_url(player, 0, "file:///sdcard/none.mp3"));
    TEST_ESP_OK(adf_lang_player_start(player));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_player_start(player));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_play_url(player, 2, "file:///sdcard/none.mp3"));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_player_set_mix(player, 0, &mix));
    uint8_t volume = 0;
    TEST_ESP_OK(adf_lang_player_set_output_volume(player, 42));
    TEST_ESP_OK(adf_lang_player_get_output_volume(player, &volume));
    TEST_ASSERT_EQUAL_UINT8(42, volume);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_output_volume(player, 101));

    TEST_ESP_OK(adf_lang_player_play_url(player, 0, "file:///sdcard/adf_lang_missing.mp3"));
    expect_player_event(ADF_LANG_PLAYER_EVT_ERROR);
    TEST_ESP_OK(adf_lang_player_stop(player));
}

TEST_CASE("player - repeated playback service cycles keep the heap stable", "[adf_lang]")
{
    size_t before = 0;
    for (int i = 0; i < 4; i++) {
        make_player(false);
        TEST_ESP_OK(adf_lang_player_start(player));
        TEST_ESP_OK(adf_lang_player_destroy(player));
        player = NULL;
        if (i == 0) {
            before = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL(before - 512, heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
}

TEST_CASE("media roundtrip - full inbox and corrupt WAV: complete recording and recover playback", "[adf_lang][sd]")
{
    TEST_ESP_OK(adf_lang_capture_create(NULL, &rec));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_capture_record_stop(rec));
    s_created_directory = mkdir(TEST_DIR, 0775) == 0;
    const adf_lang_event_t filler = {.src = ADF_LANG_EVENT_SRC_BUTTON};
    for (int i = 0; i < CONFIG_ADF_LANG_EVENT_QUEUE_LEN; i++) {
        TEST_ESP_OK(adf_lang_event_post(&filler));
    }
    adf_lang_op_id_t op;
    TEST_ESP_OK(adf_lang_capture_record_start_op(rec, TEST_RECORD_PATH, 1500, &op));
    TEST_ASSERT_TRUE(op == adf_lang_capture_get_current_op(rec));
    adf_lang_op_result_t result;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_op_wait(op, 20, &result));
    TEST_ASSERT_EQUAL(ADF_LANG_OP_STATE_RUNNING, result.state);
    uint32_t bytes = expect_result(op, ADF_LANG_OP_STATE_COMPLETED);
    TEST_ASSERT_GREATER_THAN_UINT32(32000, bytes);
    uint32_t size;
    TEST_ESP_OK(adf_lang_capture_get_record_size(rec, &size));
    TEST_ASSERT_EQUAL_UINT32(bytes, size);
    TEST_ESP_OK(adf_lang_capture_destroy(rec));
    rec = NULL;

    make_player(true);
    TEST_ESP_OK(adf_lang_player_start(player));
    adf_lang_event_t event;
    while (adf_lang_event_poll(&event, 0) == ESP_OK) {
    }
    FILE *file = fopen(TEST_DIR "/corrupt.wav", "wb");
    TEST_ASSERT_NOT_NULL(file);
    fputs("NOT_A_VALID_RIFF_WAV_HEADER_123", file);
    TEST_ASSERT_EQUAL_INT(0, fclose(file));
    TEST_ESP_OK(adf_lang_player_play_url_op(player, 0, "file://" TEST_DIR "/corrupt.wav", &op));
    expect_result(op, ADF_LANG_OP_STATE_FAILED);
    remove(TEST_DIR "/corrupt.wav");
    TEST_ESP_OK(adf_lang_player_play_url_op(player, 0, "file://" TEST_RECORD_PATH, &op));
    TEST_ASSERT_TRUE(op == adf_lang_player_get_current_op(player, 0));
    expect_result(op, ADF_LANG_OP_STATE_COMPLETED);
    remove(TEST_RECORD_PATH);
}

TEST_CASE("recorder - reject invalid containers and pause, resume and finalize WAV", "[adf_lang][sd]")
{
    TEST_ESP_OK(adf_lang_capture_create(NULL, &rec));
    adf_lang_op_id_t op;
    s_created_directory = mkdir(TEST_DIR, 0775) == 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_record_start_op(rec, TEST_DIR "/bad.ogg", 0, &op));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_capture_record_start_op(rec, TEST_DIR "/bad.aac", 0, &op));
    TEST_ESP_OK(adf_lang_capture_record_start_op(rec, TEST_RECORD_PATH, 0, &op));
    vTaskDelay(pdMS_TO_TICKS(600));
    TEST_ESP_OK(adf_lang_capture_record_pause(rec));
    adf_lang_recorder_state_t rst = ADF_LANG_RECORDER_STATE_IDLE;
    TEST_ESP_OK(adf_lang_capture_get_state(rec, &rst));
    TEST_ASSERT_EQUAL(ADF_LANG_RECORDER_STATE_PAUSED, rst);
    TEST_ESP_OK(adf_lang_capture_record_resume(rec));
    TEST_ESP_OK(adf_lang_capture_get_state(rec, &rst));
    TEST_ASSERT_EQUAL(ADF_LANG_RECORDER_STATE_RECORDING, rst);
    vTaskDelay(pdMS_TO_TICKS(600));
    TEST_ESP_OK(adf_lang_capture_record_stop(rec));
    TEST_ASSERT_GREATER_THAN_UINT32(16000, expect_result(op, ADF_LANG_OP_STATE_COMPLETED));
    adf_lang_capture_file_info_t finfo = {0};
    TEST_ESP_OK(adf_lang_capture_get_last_file_info(rec, &finfo));
    TEST_ASSERT_GREATER_THAN_UINT32(16000, finfo.size);
    // Resume can open a second WAV slice. Remove only the two paths produced by this case.
    if (strcmp(finfo.path, TEST_RECORD_PATH) != 0) {
        TEST_ASSERT_EQUAL_STRING(TEST_DIR "/rec_1.wav", finfo.path);
        TEST_ASSERT_EQUAL_INT(0, remove(finfo.path));
    }
    TEST_ASSERT_EQUAL_INT(0, remove(TEST_RECORD_PATH));
}

TEST_CASE("loopback - stopping the sink leaves capture available for PCM input", "[adf_lang]")
{
    adf_lang_recorder_cfg_t rcfg = ADF_LANG_RECORDER_CFG_DEFAULT();
    rcfg.open_sdcard = false;
    rcfg.link_output = true;
    TEST_ESP_OK(adf_lang_capture_create(&rcfg, &rec));
    make_player(false);
    TEST_ESP_OK(adf_lang_player_start(player));
    TEST_ESP_OK(adf_lang_media_link(adf_lang_capture_node(rec), 0, adf_lang_player_node(player), 0));
    TEST_ASSERT_TRUE(adf_lang_media_is_src_linked(adf_lang_capture_node(rec), 0));
    TEST_ESP_OK(adf_lang_capture_start(rec));
    expect_player_state(ADF_LANG_PLAYER_STATE_PLAYING);

    adf_lang_player_info_t pinfo = {0};
    TEST_ESP_OK(adf_lang_player_get_info(player, 0, &pinfo));
    TEST_ASSERT_EQUAL(ADF_LANG_PLAYER_INPUT_LINK, pinfo.input_type);
    TEST_ASSERT_FALSE(pinfo.seekable);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_player_seek(player, 0, 100));

    TEST_ESP_OK(adf_lang_player_stop_stream(player, 0));
    TEST_ASSERT_FALSE(adf_lang_media_is_sink_linked(adf_lang_player_node(player), 0));

    int16_t pcm_buf[512] = {0};
    size_t got = 0;
    TEST_ESP_OK(adf_lang_capture_read_pcm(rec, pcm_buf, sizeof(pcm_buf), &got, 500));
    TEST_ASSERT_GREATER_THAN_UINT32(0, (uint32_t)got);
    adf_lang_capture_pcm_level_t lvl = {0};
    TEST_ESP_OK(adf_lang_capture_get_level(rec, &lvl));
    TEST_ASSERT_EQUAL(lvl.peak >= 32760, lvl.clipping);

    TEST_ESP_OK(adf_lang_player_set_volume(player, 0, 68));
    TEST_ESP_OK(adf_lang_player_set_mute(player, 0, true));
    bool muted = false;
    uint8_t svol = 0;
    TEST_ESP_OK(adf_lang_player_get_mute(player, 0, &muted));
    TEST_ASSERT_TRUE(muted);
    TEST_ESP_OK(adf_lang_player_get_volume(player, 0, &svol));
    TEST_ASSERT_EQUAL_UINT8(68, svol);
    TEST_ESP_OK(adf_lang_player_set_volume(player, 0, 25));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_volume(player, 0, 101));
    TEST_ESP_OK(adf_lang_player_set_mute(player, 0, false));
    TEST_ESP_OK(adf_lang_player_get_volume(player, 0, &svol));
    TEST_ASSERT_EQUAL_UINT8(25, svol);
    TEST_ESP_OK(adf_lang_capture_enable_stream(rec, 0, true));

    TEST_ESP_OK(adf_lang_player_set_sync_mode(player, 0, ADF_LANG_PLAYER_SYNC_AUDIO));
    adf_lang_player_buf_cfg_t bcfg = {.disable_network_buffering = true};
    TEST_ESP_OK(adf_lang_player_set_buffer_config(player, 0, &bcfg));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_write_pcm(player, 0, pcm_buf, got, 0, 1, 16));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_write_pcm(player, 0, pcm_buf, got, 16000, 3, 16));
    TEST_ESP_OK(adf_lang_player_write_pcm(player, 0, pcm_buf, got, 16000, 1, 16));
    TEST_ESP_OK(adf_lang_player_get_info(player, 0, &pinfo));
    TEST_ASSERT_EQUAL(ADF_LANG_PLAYER_INPUT_FEED, pinfo.input_type);
    TEST_ASSERT_FALSE(pinfo.seekable);
    TEST_ASSERT_EQUAL_UINT32(16000, pinfo.sample_rate);

    // Cover both teardown orders. This time the source stops before explicit unlink.
    TEST_ESP_OK(adf_lang_player_stop_stream(player, 0));
    TEST_ESP_OK(adf_lang_media_link(adf_lang_capture_node(rec), 0, adf_lang_player_node(player), 0));
    TEST_ESP_OK(adf_lang_capture_stop(rec));
    TEST_ESP_OK(adf_lang_media_unlink(adf_lang_capture_node(rec), 0, adf_lang_player_node(player), 0));
}

TEST_CASE("capture - voice wake controls", "[adf_lang]")
{
    adf_lang_capture_cfg_t vcfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
    vcfg.open_sdcard = false;
    vcfg.link_output = true;
    vcfg.ai_features = ADF_LANG_CAPTURE_AI_VAD;
    TEST_ESP_OK(adf_lang_capture_create(&vcfg, &rec));
    TEST_ESP_OK(adf_lang_capture_start(rec));
    // Capture starts asynchronously. The first PCM frame signals that the AFE is ready.
    int16_t pcm[512];
    size_t bytes;
    TEST_ESP_OK(adf_lang_capture_read_pcm(rec, pcm, sizeof(pcm), &bytes, 5000));
    TEST_ASSERT_GREATER_THAN(0, bytes);
    TEST_ESP_OK(adf_lang_capture_trigger_wakeup(rec));
    TEST_ESP_OK(adf_lang_capture_keep_awake(rec, true));
    TEST_ESP_OK(adf_lang_capture_keep_awake(rec, false));
    TEST_ESP_OK(adf_lang_capture_trigger_sleep(rec));
    TEST_ESP_OK(adf_lang_capture_stop(rec));
}

#if CONFIG_ADF_LANG_PLAYER_VIDEO
TEST_CASE("video - read track metadata while the stream control lock is busy", "[adf_lang][sd][video][fault]")
{
    if (!esp_board_manager_check_name("display_lcd")) {
        TEST_IGNORE_MESSAGE("No LCD on this board");
    }
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.video = true;
    TEST_ESP_OK(adf_lang_player_create(&cfg, &player));
    TEST_ASSERT_EQUAL_MESSAGE(0, access("/sdcard/test.mp4", R_OK), "Copy audio_files/ut/test.mp4 to the SD card root");
    TEST_ESP_OK(adf_lang_player_start(player));
    TEST_ESP_OK(adf_lang_player_play_url(player, 0, "file:///sdcard/test.mp4"));
    expect_player_state(ADF_LANG_PLAYER_STATE_PLAYING);
    adf_lang_player_info_t info;
    TEST_ESP_OK(adf_lang_player_get_info(player, 0, &info));
    TEST_ASSERT_EQUAL_UINT16(320, info.video_width);
    TEST_ASSERT_EQUAL_UINT16(240, info.video_height);
    uint16_t tracks;
    TEST_ESP_OK(adf_lang_player_get_track_num(player, 0, ADF_LANG_PLAYER_TRACK_VIDEO, &tracks));
    TEST_ASSERT_GREATER_THAN_UINT16(0, tracks);
    TEST_ASSERT_EQUAL_UINT16(tracks, info.video_tracks);
    TEST_ESP_OK(adf_lang_player_stop(player));
}
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */

TEST_CASE("playlist - add, read back, JSON round trip, clear", "[adf_lang]")
{
    TEST_ESP_OK(adf_lang_playlist_create(NULL, &list));
    int count = -1;
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
    TEST_ASSERT_EQUAL_INT(0, count);
    TEST_ESP_OK(adf_lang_playlist_add(list, "file:///sdcard/a.mp3", "a"));
    TEST_ESP_OK(adf_lang_playlist_add(list, "http://example.com/b.aac", NULL));
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
    TEST_ASSERT_EQUAL_INT(2, count);
    char url[64];
    char name[32];
    TEST_ESP_OK(adf_lang_playlist_get_item(list, 1, url, sizeof(url), name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("http://example.com/b.aac", url);
    TEST_ASSERT_EQUAL_STRING("http://example.com/b.aac", name);
    char small[4];
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, adf_lang_playlist_get_item(list, 0, small, sizeof(small), NULL, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_playlist_get_item(list, 2, url, sizeof(url), NULL, 0));

    char *json = NULL;
    TEST_ESP_OK(adf_lang_playlist_export_json(list, &json));
    TEST_ASSERT_NOT_NULL(strstr(json, "file:///sdcard/a.mp3"));
    TEST_ESP_OK(adf_lang_playlist_clear(list));
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
    TEST_ASSERT_EQUAL_INT(0, count);
    TEST_ESP_OK(adf_lang_playlist_import_json(list, json));
    free(json);
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
    TEST_ASSERT_EQUAL_INT(2, count);
    TEST_ESP_OK(adf_lang_playlist_get_item(list, 0, url, sizeof(url), name, sizeof(name)));
    TEST_ASSERT_EQUAL_STRING("file:///sdcard/a.mp3", url);
    TEST_ASSERT_EQUAL_STRING("a", name);
}

TEST_CASE("playlist - scan, save, reload and control a long WAV URL", "[adf_lang][sd][playlist]")
{
    make_player(true);
    char mount[16];
    TEST_ESP_OK(adf_lang_board_get_mount_point(mount, sizeof(mount)));
    TEST_ASSERT_EQUAL_STRING("/sdcard", mount);
    s_created_directory = mkdir(TEST_DIR, 0775) == 0;
    // Create a five-second clip with a 120-byte file URL. Never depend on another test's SD contents.
    char url[121];
    TEST_ASSERT_EQUAL_INT(120, snprintf(url, sizeof(url), "file://" TEST_DIR "/controls_%078d.wav", 1));
    const char *path = url + strlen("file://");
    FILE *file = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(file);
    const uint32_t header[] = {0x46464952, 160036, 0x45564157, 0x20746d66, 16,
                               0x00010001, 16000, 32000, 0x00100002, 0x61746164, 160000};
    TEST_ASSERT_EQUAL(sizeof(header), fwrite(header, 1, sizeof(header), file));
    int16_t silence[160] = {0};
    for (int i = 0; i < 500; i++) {
        TEST_ASSERT_EQUAL(sizeof(silence), fwrite(silence, 1, sizeof(silence), file));
    }
    fclose(file);
    adf_lang_playlist_handle_t list = NULL;
    TEST_ESP_OK(adf_lang_player_playlist(&player, 0, &list));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_playlist_scan(list, TEST_DIR, "a,b,c,d,e,f,g,h,i", 0));
    TEST_ESP_OK(adf_lang_playlist_scan(list, TEST_DIR, "wav", 0));
    int count, loaded;
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
    TEST_ESP_OK(adf_lang_playlist_save(list, TEST_LIST_PATH));
    TEST_ESP_OK(adf_lang_playlist_clear(list));
    TEST_ESP_OK(adf_lang_playlist_load(list, TEST_LIST_PATH));
    TEST_ESP_OK(adf_lang_playlist_get_count(list, &loaded));
    TEST_ASSERT_EQUAL_INT(count, loaded);
    int index;
    for (index = 0; index < count; index++) {
        char item[ADF_LANG_PLAYLIST_URL_MAX];
        TEST_ESP_OK(adf_lang_playlist_get_item(list, index, item, sizeof(item), NULL, 0));
        // The media database and direct playback accept different file URI prefixes.
        if (strcmp(item, url) == 0 || (strncmp(item, "file:/", 6) == 0 && strcmp(item + 6, path) == 0)) {
            break;
        }
    }
    TEST_ASSERT_LESS_THAN_INT(count, index);
    TEST_ESP_OK(adf_lang_player_start(player));
    TEST_ESP_OK(adf_lang_player_play_index(player, 0, index));
    expect_player_event(ADF_LANG_PLAYER_EVT_PLAYED);
    TEST_ESP_OK(adf_lang_player_stop_stream(player, 0));
    TEST_ESP_OK(adf_lang_playlist_clear(list));
    // Limit navigation to this clip even if the directory had other WAV files.
    TEST_ESP_OK(adf_lang_playlist_add(list, url, "first"));
    TEST_ESP_OK(adf_lang_playlist_add(list, url, "second"));
    TEST_ESP_OK(adf_lang_player_set_repeat(player, 0, ADF_LANG_PLAYER_REPEAT_ALL));
    TEST_ESP_OK(adf_lang_player_enable_id3(player, 0, true));
    TEST_ESP_OK(adf_lang_player_play_index(player, 0, 0));
    expect_player_state(ADF_LANG_PLAYER_STATE_PLAYING);
    TEST_ESP_OK(adf_lang_player_pause(player, 0));
    expect_player_state(ADF_LANG_PLAYER_STATE_PAUSED);
    TEST_ESP_OK(adf_lang_player_resume(player, 0));
    expect_player_state(ADF_LANG_PLAYER_STATE_PLAYING);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_speed(player, 0, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_speed(player, 0, NAN));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_set_speed(player, 0, INFINITY));
    TEST_ESP_OK(adf_lang_player_set_speed(player, 0, 1.0f));
    adf_lang_player_id3_t id3;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, adf_lang_player_get_id3(player, 0, &id3));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      adf_lang_player_enable_track(player, 0, ADF_LANG_PLAYER_TRACK_AUDIO, 0, true));
    TEST_ESP_OK(adf_lang_player_next(player, 0));
    TEST_ESP_OK(adf_lang_player_prev(player, 0));
    TEST_ESP_OK(adf_lang_player_play(player, 0));
    uint8_t byte = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      adf_lang_player_write_video_frame(player, 0, ADF_LANG_PLAYER_VCODEC_H264, &byte, 1, 0, 1, 1, 1));
    TEST_ESP_OK(adf_lang_player_stop(player));
    remove(path);
    remove(TEST_LIST_PATH);
}

#define INPUT_PATH      "/sdcard/adf_lang_roundtrip_input.wav"
#define ROUNDTRIP_PATH  "/sdcard/adf_lang_roundtrip.wav"

__typeof__(xTaskCreatePinnedToCore) adf_test_create_task;
__typeof__(esp_capture_service_set_storage_url) adf_test_set_storage_url;
__typeof__(esp_capture_start) adf_test_capture_start;

BaseType_t adf_test_create_task(TaskFunction_t task, const char *name, uint32_t stack, void *arg,
                                UBaseType_t priority, TaskHandle_t *out, BaseType_t core)
{
    if (s_fail_timer && name && strcmp(name, "adf_rec_tmr") == 0) {
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    }
    return xTaskCreatePinnedToCore(task, name, stack, arg, priority, out, core);
}

esp_err_t adf_test_set_storage_url(esp_capture_service_t *service, esp_media_stream_id_t stream, const char *url)
{
    return s_fail_storage ? ESP_ERR_NO_MEM : esp_capture_service_set_storage_url(service, stream, url);
}

esp_capture_err_t adf_test_capture_start(esp_capture_handle_t capture)
{
    if (s_fail_start) {
        s_fail_start = false;
        return ESP_CAPTURE_ERR_NO_MEM;
    }
    return esp_capture_start(capture);
}

static void expect_capture_restart(void)
{
    uint8_t pcm[64];
    size_t bytes = 0;
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_op_retained_count());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_capture_one_shot(rec, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_capture_read_pcm(rec, pcm, sizeof(pcm), &bytes, 0));
    TEST_ESP_OK(adf_lang_capture_start(rec));
    TEST_ESP_OK(adf_lang_capture_stop(rec));
}

TEST_CASE("capture - retry after record setup and service restart both fail", "[adf_lang]")
{
    adf_lang_capture_cfg_t cfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.link_output = true;
    TEST_ESP_OK(adf_lang_capture_create(&cfg, &rec));
    TEST_ESP_OK(adf_lang_capture_start(rec));

    s_fail_storage = true;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_capture_record_start(rec, INPUT_PATH));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_capture_start(rec));
    s_fail_start = true;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_capture_record_start(rec, INPUT_PATH));
    TEST_ASSERT_FALSE(s_fail_start);
    s_fail_storage = false;
    expect_capture_restart();
}

TEST_CASE("media round trip - extractor writes recorded PCM through a real WAV muxer", "[adf_lang][sd]")
{
    TEST_ESP_OK(adf_lang_capture_create(NULL, &rec));
    uint32_t generation = adf_lang_capture_get_instance_gen(rec);
    TEST_ASSERT_NOT_EQUAL(0, generation);
    adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
    s_fail_timer = true;
    esp_err_t ret = adf_lang_capture_record_start_op(rec, INPUT_PATH, 400, &op);
    s_fail_timer = false;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, ret);
    TEST_ASSERT_TRUE(op == ADF_LANG_OP_INVALID);
    expect_capture_restart();
    TEST_ESP_OK(adf_lang_capture_record_start_op(rec, INPUT_PATH, 400, &op));
    TEST_ASSERT_EQUAL_UINT32(generation, adf_lang_op_get_gen(op));
    expect_result(op, ADF_LANG_OP_STATE_COMPLETED);
    uint32_t size = 0;
    TEST_ESP_OK(adf_lang_capture_get_record_size(rec, &size));
    TEST_ASSERT_GREATER_THAN(1024, size);
    TEST_ESP_OK(adf_lang_core_acquire(ADF_LANG_EXTRACTORS | ADF_LANG_CODEC_MUXER));
    codecs = true;
    esp_extractor_service_cfg_t ecfg = ESP_EXTRACTOR_SERVICE_CFG_DEFAULT();
    TEST_ESP_OK(esp_extractor_service_create(&ecfg, &extractor));
    TEST_ESP_OK(esp_extractor_service_set_extract_mask(extractor, ESP_EXTRACT_MASK_AUDIO));
    TEST_ESP_OK(esp_extractor_service_set_auto_loop(extractor, true));
    esp_muxer_service_cfg_t mcfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    TEST_ESP_OK(esp_muxer_service_create(&mcfg, &muxer));
    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.muxer_type = ESP_MUXER_TYPE_WAV;
    setup.slice_duration = UINT32_MAX;
    TEST_ESP_OK(esp_muxer_service_setup(muxer, &setup));
    TEST_ESP_OK(esp_muxer_service_set_storage_url(muxer, ROUNDTRIP_PATH));
    TEST_ESP_OK(esp_extractor_service_set_url(extractor, "file://" INPUT_PATH));
    esp_service_t *src = ESP_SERVICE_BASE(extractor);
    esp_service_t *sink = ESP_SERVICE_BASE(muxer);
    TEST_ESP_OK(esp_media_service_link(src, 0, sink, 0));
    linked = true;
    TEST_ESP_OK(esp_service_start(sink));
    TEST_ESP_OK(esp_service_start(src));
    vTaskDelay(pdMS_TO_TICKS(300));
    TEST_ESP_OK(esp_extractor_service_seek(extractor, 200));
    vTaskDelay(pdMS_TO_TICKS(300));
    TEST_ESP_OK(esp_service_stop(src));
    TEST_ESP_OK(esp_service_stop(sink));
    TEST_ESP_OK(esp_media_service_unlink(src, 0, sink, 0));
    linked = false;
    FILE *file = fopen(ROUNDTRIP_PATH, "rb");
    TEST_ASSERT_NOT_NULL(file);
    char header[12];
    TEST_ASSERT_EQUAL(12, fread(header, 1, sizeof(header), file));
    TEST_ASSERT_EQUAL_MEMORY("RIFF", header, 4);
    TEST_ASSERT_EQUAL_MEMORY("WAVE", header + 8, 4);
    TEST_ASSERT_EQUAL(0, fseek(file, 0, SEEK_END));
    TEST_ASSERT_GREATER_THAN(1024, ftell(file));
    fclose(file);
    remove(ROUNDTRIP_PATH);
    remove(INPUT_PATH);
}
