/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <cstdio>
#include <type_traits>
#include <utility>
#include "unity.h"
#include "adf_lang_core.h"
#include "ESPADF.h"

using Op = adf_lang_op_id_t *;
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().play(0)), bool>);
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().play("file:///x.mp3", 0)), bool>);
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().play("file:///x.mp3", 0U)), bool>);
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().play("file:///x.mp3", Op {})), bool>);
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().playUrl("file:///x.mp3", 0)), bool>);
static_assert(std::is_same_v<decltype(std::declval<AdfPlayer &>().playUrlOp("file:///x.mp3", Op {}, 0)), bool>);
static_assert(!std::is_copy_constructible_v<AdfPlayer>);
static_assert(!std::is_copy_constructible_v<AdfVoice>);
static_assert(std::is_nothrow_move_constructible_v<AdfRecorder>);
static_assert(std::is_nothrow_move_assignable_v<AdfVoice>);
static_assert(std::is_base_of_v<adf_lang_player_cfg_t, ADFPlayerCfg>);
static_assert(std::is_base_of_v<adf_lang_recorder_cfg_t, ADFRecorderCfg>);
#ifdef ARDUINO
static_assert(std::is_base_of_v<adf_lang_rtsp_cfg_t, ADFRtspCfg>);
#if CONFIG_ADF_LANG_AGENT
static_assert(std::is_base_of_v<adf_lang_agent_cfg_t, ADFAgentCfg>);
#endif  /* CONFIG_ADF_LANG_AGENT */
#endif  /* ARDUINO */

// Check optional calls without writing test files or feeding invalid frames on a board.
static_assert(requires (EspAdfRuntime &adf, ADFPlayer &p, ADFRecorder &r,
                        adf_lang_capture_file_info_t &file, uint16_t w, uint16_t h, uint8_t fps,
                        void *buf, uint32_t pts, adf_lang_op_result_t &result, adf_lang_event_stats_t &stats) {
    adf.eventStats(stats);
    adf.resetEventStats();
    adf.setMasterVolume(adf.masterVolume());
    adf.markBorrowed("fs_sdcard", false);
    adf.waitFinished(1, 3000, &result);
    p.savePlaylist("tracks.json");
    p.clearPlaylist();
    p.loadPlaylist("tracks.json");
    p.setVolume(p.volume());
    p.setMute(p.isMuted());
    p.setOutputVolume(p.outputVolume());
    p.enableId3(true);
    p.setBufferConfig(nullptr);
    p.prev();
    p.stopAll();
    p.setSpeed(1.0f);
    p.position();
    p.positionMs();
    p.duration();
    p.durationMs();
    p.isSeekable();
    p.isPreempted();
    p.trackCount(ADF_LANG_PLAYER_TRACK_AUDIO);
    p.enableTrack(ADF_LANG_PLAYER_TRACK_VIDEO, 0, false);
    p.writeVideoFrame(ADF_LANG_PLAYER_VCODEC_H264, buf, 64, pts, w, h, fps);
    r.setGain(30.0f);
    r.enableStream(0, true);
    r.cameraFormat(w, h, fps);
    r.setOverlayRedraw(false);
    r.oneShot(0);
    r.readVideo(buf, 64, &pts, 10);
    r.recordStart("test.wav", 0, Op {});
    r.pause();
    r.state();
    r.resume();
    r.recordStop();
    r.recordSize();
    r.lastFileInfo(file);
    r.waitFinished(1, 3000, &result);
});

extern "C" void adf_test_fail_close(const char *device, int failures);

TEST_CASE("Arduino - query configured devices without opening them", "[adf_lang][arduino]")
{
    TEST_ASSERT_TRUE(ADF.hasDevice("audio_dac"));
    TEST_ASSERT_TRUE(ADF.hasDevice("audio_adc"));
    TEST_ASSERT_FALSE(ADF.hasDevice(nullptr));
    TEST_ASSERT_FALSE(ADF.hasDevice(""));
    TEST_ASSERT_FALSE(ADF.hasDevice("missing_device"));
}

TEST_CASE("Arduino - short or invalid mix policies release all resources before retry", "[adf_lang][arduino][fault]")
{
    AdfPlayer player;
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.stream_num = 2;
    const adf_lang_player_mix_t one[] = {ADF_LANG_PLAYER_MIX_DEFAULT()};
    TEST_ASSERT_FALSE(player.begin(cfg, one));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, player.lastError());
    const auto *ptr = one;
    TEST_ASSERT_FALSE(player.begin(cfg, ptr, 1));
    TEST_ASSERT_NULL(player.handle());
    adf_lang_player_mix_t mix[] = {one[0], one[0]};
    mix[1].gain = 0;
    TEST_ASSERT_FALSE(player.begin(cfg, mix));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, player.lastError());
    TEST_ASSERT_NULL(player.handle());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    mix[1] = one[0];
    TEST_ASSERT_TRUE(player.begin(cfg, mix));
    TEST_ASSERT_TRUE(player.end());
}

TEST_CASE("Arduino - move transfers ownership and failed close remains retryable", "[adf_lang][arduino]")
{
    {
        AdfPlayer player;
        TEST_ASSERT_FALSE(player.play(""));
        TEST_ASSERT_FALSE(player.play("item.wav", 1));
        TEST_ASSERT_NULL(player.handle());
        TEST_ASSERT_NOT_NULL(std::strstr(player.playbackHint("tone.wav"), "absolute path"));
        TEST_ASSERT_TRUE(player.addTrack("file:///sdcard/tone.wav"));
        TEST_ASSERT_NOT_NULL(player.handle());
        TEST_ASSERT_NULL(player.node());
        TEST_ASSERT_TRUE(player.begin(1, 20, false));
        TEST_ASSERT_EQUAL_INT(1, player.playlistSize());
        auto handle = player.handle();
        AdfPlayer moved(std::move(player));
        TEST_ASSERT_NULL(player.handle());
        TEST_ASSERT_EQUAL_PTR(handle, moved.handle());
        adf_test_fail_close("audio_dac", 2);
        TEST_ASSERT_FALSE(moved.end());
        TEST_ASSERT_EQUAL_PTR(handle, moved.handle());
        TEST_ASSERT_NULL(moved.node());
        TEST_ASSERT_FALSE(moved.begin(1, 20, false));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, moved.lastError());
        TEST_ASSERT_FALSE(moved.play("/sdcard/tone.wav"));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, moved.lastError());
        TEST_ASSERT_FALSE(moved.play("/sdcard/tone.wav", 1));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, moved.lastError());
        TEST_ASSERT_FALSE(moved.playFolder("/sdcard"));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, moved.lastError());
        TEST_ASSERT_EQUAL_PTR(handle, moved.handle());
        // The destructor's second failed close must transfer ownership to the runtime.
    }
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    TEST_ESP_OK(adf_lang_event_dispatch(1, 0, nullptr));
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
}

TEST_CASE("Arduino - failed move cleanup transfers the previous owner exactly once", "[adf_lang][arduino][fault]")
{
    AdfPlayer player;
    TEST_ASSERT_TRUE(player.begin(1, 20, false));
    AdfPlayer empty;
    TEST_ASSERT_FALSE(empty.onEvent(nullptr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, empty.lastError());
    adf_test_fail_close("audio_dac", 1);
    player = std::move(empty);
    TEST_ASSERT_NULL(player.handle());
    TEST_ASSERT_NULL(empty.handle());
    TEST_ASSERT_TRUE(player.end());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, player.lastError());
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    TEST_ESP_OK(adf_lang_core_reap_cleanup());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
}

TEST_CASE("Arduino - blocking wait propagates the native failure stage and releases the result", "[adf_lang][arduino]")
{
    adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
    uint32_t stage = 0;
    TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &stage, adf_lang_instance_next_gen(), nullptr, &op));
    TEST_ESP_OK(adf_lang_op_complete(op, ADF_LANG_OP_STATE_FAILED, ESP_ERR_INVALID_SIZE, 7, 0, nullptr));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, adf_lang_arduino_detail::wait_media(op, 0, &stage));
    TEST_ASSERT_EQUAL_UINT32(7, stage);
    TEST_ESP_OK(adf_lang_op_start(ADF_LANG_EVENT_SRC_PLAYER, &stage, adf_lang_instance_next_gen(), nullptr, &op));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_arduino_detail::wait_media(op, 0));
    TEST_ESP_OK(adf_lang_op_complete(op, ADF_LANG_OP_STATE_COMPLETED, ESP_OK, 0, 0, nullptr));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, adf_lang_op_release(op));
}

TEST_CASE("Arduino - blocking recording and playback close only automatically opened handles",
          "[adf_lang][arduino][sd]")
{
    constexpr auto path = "/sdcard/adf_lang_blocking.wav";
    AdfRecorder recorder;
    TEST_ASSERT_FALSE(recorder.recordAndWait(path, 0));
    TEST_ASSERT_NULL(recorder.handle());
    TEST_ASSERT_TRUE(recorder.recordAndWait(path, 500, 10000));
    TEST_ASSERT_NULL(recorder.handle());
    AdfPlayer player;
    TEST_ASSERT_TRUE(player.playAndWait(path, 10000));
    TEST_ASSERT_NULL(player.handle());
    TEST_ASSERT_TRUE(player.begin());
    auto handle = player.handle();
    TEST_ASSERT_FALSE(player.playAndWait(path, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, player.lastError());
    TEST_ASSERT_EQUAL_PTR(handle, player.handle());
    TEST_ASSERT_NOT_NULL(std::strstr(player.playbackHint(path), "timed out"));
    TEST_ASSERT_TRUE(player.stop());
    std::remove(path);
    TEST_ASSERT_TRUE(player.end());
}

TEST_CASE("Arduino - capture move and button replacement: retain one owner", "[adf_lang][arduino]")
{
    adf_lang_capture_cfg_t cfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
    cfg.open_sdcard = false;
    AdfRecorder recorder;
    TEST_ASSERT_TRUE(recorder.begin(cfg));
    auto handle = recorder.handle();
    AdfRecorder moved(std::move(recorder));
    TEST_ASSERT_NULL(recorder.handle());
    TEST_ASSERT_EQUAL_PTR(handle, moved.handle());
    TEST_ASSERT_TRUE(moved.end());

    auto callback = [](const adf_lang_event_t *, void *) {};
    TEST_ASSERT_TRUE(ADF.onButton(callback, ADF_LANG_BUTTON_EVT_BIT(ADF_LANG_BUTTON_EVT_SINGLE_CLICK)));
    TEST_ASSERT_TRUE(ADF.onButton(callback));
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    TEST_ASSERT_TRUE(ADF.onButton(nullptr));
    TEST_ASSERT_TRUE(ADF.onButton(nullptr));
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
}
