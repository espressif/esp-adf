// SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
// SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

// Shared by the Arduino board packages and the S3 sdkconfig.ci.* builds.
// Use a FAT card containing test.wav and test.mp4. The S3 video test also needs a camera.
#include <AdfLang.h>
#include <sys/stat.h>

#define CHECK(call) do { if (!(call)) { Serial.println("FAIL " #call); return false; } } while (0)

#if CONFIG_ADF_LANG_PLAYER && CONFIG_ADF_LANG_CAPTURE
#if CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ADF_LANG_CAPTURE_VIDEO
static bool checkVideoEncoder()
{
    ADFRecorder recorder;
    adf_lang_capture_cfg_t cfg = ADF_LANG_CAPTURE_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.link_output = true;
    cfg.format = ADF_LANG_CAPTURE_FMT_G711A;
    cfg.sample_rate = 8000;
    cfg.video = ADF_LANG_CAPTURE_VIDEO_H264;
    CHECK(recorder.begin(cfg, true));
    const size_t capacity = cfg.width * cfg.height * 2;
    uint8_t *frame = (uint8_t *)ps_malloc(capacity);
    CHECK(frame);
    uint32_t first = 0, last = 0;
    bool encoded = recorder.readVideo(frame, capacity, &first, 5000) > 0;
    for (int i = 1; i < 12 && encoded; ++i) {
        encoded = recorder.readVideo(frame, capacity, &last, 5000) > 0;
    }
    free(frame);
    CHECK(recorder.stop());
    CHECK(recorder.end());
    CHECK(encoded && last > first);
    return true;
}
#endif

static bool hasMedia(const char *path)
{
    struct stat file = {};
    if (stat(path, &file) != 0 || !S_ISREG(file.st_mode) || !file.st_size) {
        Serial.printf("Missing or empty test file %s\n", path);
        return false;
    }
    return true;
}

static bool checkAudio()
{
    ADFPlayer player;
    CHECK(player.addTrack("file:///sdcard/test.wav"));
    CHECK(player.begin());
    CHECK(hasMedia("/sdcard/test.wav"));
    CHECK(player.playlistSize() == 1);
    CHECK(player.clearPlaylist());

    adf_lang_op_id_t op = ADF_LANG_OP_INVALID;
    CHECK(player.play("/sdcard/test.wav", &op));
    delay(300);
    bool controlled = player.pause() && player.resume() && player.seek(500) && player.stop();
    adf_lang_op_result_t result = {};
    bool finished = player.waitFinished(op, 3000, &result);
    CHECK(ADF.releaseOp(op));
    CHECK(controlled && finished && result.state == ADF_LANG_OP_STATE_CANCELLED);
    CHECK(player.end());

    ADFRecorder recorder;
    adf_lang_recorder_cfg_t cfg = ADF_LANG_RECORDER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.link_output = true;
    CHECK(recorder.begin(cfg, true));
    int16_t pcm[512];
    size_t size = recorder.read(pcm, sizeof(pcm), 3000);
    adf_lang_capture_pcm_level_t level = {};
    CHECK(size && recorder.level(level));
    CHECK(recorder.end());
    CHECK(player.begin(1, 10, false));
    CHECK(player.writePcm(pcm, size));
    CHECK(player.writeFrame(ADF_LANG_PLAYER_CODEC_PCM, pcm, size, 0, 16000, 1, 16));
    delay(100);
    CHECK(player.end());
    return true;
}
#endif

static bool checkBindings()
{
    CHECK(ADF.begin());
    CHECK(ADF.hasDevice("audio_dac") && ADF.hasDevice("audio_adc"));
    CHECK(!ADF.hasDevice("missing_device"));
    adf_lang_event_stats_t stats = {};
    ADF.resetEventStats();
    CHECK(ADF.eventStats(stats) && stats.high_watermark >= stats.queued);
#if CONFIG_ADF_LANG_WIFI && CONFIG_ADF_LANG_BUTTON
    AdfWifi wifi;
    CHECK(!wifi.isConnected() && wifi.lastError() == ESP_ERR_INVALID_ARG);
    CHECK(!wifi.isProvisioning() && wifi.lastError() == ESP_ERR_INVALID_STATE);
    CHECK(!wifi.requestReevaluation() && wifi.lastError() == ESP_ERR_INVALID_STATE);
    CHECK(ADF.onButton([](const adf_lang_event_t *, void *) {}));
    CHECK(ADF.onButton(nullptr));
#endif
#if CONFIG_ADF_LANG_OTA
    AdfOta ota;
    adf_lang_ota_progress_t progress;
    CHECK(!ota.progress(progress));
    CHECK(ota.begin() && ota.progress(progress) && !progress.done && !progress.ready);
    CHECK(ota.end());
#endif
#if CONFIG_ADF_LANG_RTSP && CONFIG_ADF_LANG_RTMP && CONFIG_ADF_LANG_SIP
    AdfRtsp rtsp;
    AdfRtmp rtmp;
    AdfSip sip;
    adf_lang_rtsp_cfg_t server = ADF_LANG_RTSP_CFG_DEFAULT();
    server.role = ADF_LANG_RTSP_ROLE_SERVER;
    server.local_port = 8554;
    CHECK(rtsp.begin(server));
    CHECK(!rtsp.begin(server) && rtsp.lastError() == ESP_ERR_INVALID_STATE);
    CHECK(rtsp.setUrl("rtsp://127.0.0.1/live"));
    CHECK(rtmp.begin(ADF_LANG_RTMP_ROLE_SRC));
    CHECK(rtmp.setUrl("rtmp://127.0.0.1/live/test"));
    CHECK(sip.begin("udp://100@127.0.0.1:5060"));
    CHECK(sip.end());
    CHECK(rtmp.end());
    CHECK(rtsp.end());
#endif
#if CONFIG_ADF_LANG_PLAYER && CONFIG_ADF_LANG_CAPTURE
#if CONFIG_ADF_LANG_AGENT && CONFIG_ESP_LLM_SERVICE_MCP_ENABLE
    ADFAgent agent;
    CHECK(agent.begin("offline", "offline", "offline"));
    CHECK(agent.capabilities() & ADF_LANG_AGENT_CAP_AUDIO_INPUT);
    adf_lang_agent_stream_info_t info = {};
    CHECK(agent.streamInfo(true, info) && info.sample_rate && info.channels);
    CHECK(agent.streamInfo(false, info) && info.sample_rate && info.channels);
    char code[32];
    CHECK(!agent.activate(code, sizeof(code)) && agent.lastError() == ESP_ERR_INVALID_STATE);
    CHECK(agent.registerTools());
    char response[1024] = {};
    CHECK(agent.invokeTool("esp_llm_service_get_session", "{}", response, sizeof(response)));
    CHECK(!agent.invokeTool("esp_llm_service_start", "{}", response, sizeof(response)));
    CHECK(agent.state() == ADF_LANG_AGENT_IDLE && !agent.isListening());
    CHECK(agent.end());
    adf_lang_agent_cfg_t cfg = {};
    cfg.backend = ADF_LANG_AGENT_XIAOZHI;
    cfg.lite = true;
    adf_lang_agent_audio_cfg_t audio = {101, 30};
    cfg.audio = &audio;
    CHECK(!agent.begin(cfg) && agent.lastError() == ESP_ERR_INVALID_ARG);
    audio = adf_lang_agent_audio_defaults(cfg.backend, cfg.lite);
    CHECK(audio.volume == 80 && audio.mic_gain_db == 30);
    CHECK(adf_lang_agent_audio_defaults(cfg.backend, false).volume == 80);
    audio.mic_gain_db = 61;
    CHECK(!agent.begin(cfg) && agent.lastError() == ESP_ERR_INVALID_ARG);
    audio.mic_gain_db = 30;
    cfg.volume_tool = true;
    CHECK(agent.begin(cfg) && agent.end());
    cfg = {};
    cfg.backend = ADF_LANG_AGENT_COZE;
    cfg.key = cfg.app = "offline";
    cfg.subtitles = true;
    cfg.downlink_cache_size = 32 * 1024;
    CHECK(agent.begin(cfg));
    CHECK(agent.capabilities() & ADF_LANG_AGENT_CAP_TEXT_INPUT);
    CHECK(agent.streamInfo(false, info) && info.codec);
    CHECK(agent.end());
#endif
#if CONFIG_ADF_LANG_BT_AUDIO
    ADFPlayer speaker;
    CHECK(speaker.begin(1, 25, false));
    CHECK(speaker.bluetooth("ADF speaker"));
    CHECK(speaker.bluetooth(nullptr));
    CHECK(speaker.end());
#endif
    CHECK(checkAudio());
#if CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ADF_LANG_CAPTURE_VIDEO
    CHECK(checkVideoEncoder());
#endif
#if CONFIG_ADF_LANG_PLAYER_VIDEO
    ADFPlayer video;
    CHECK(video.begin(1, 20, true, true));
    CHECK(hasMedia("/sdcard/test.mp4"));
    CHECK(video.setSyncMode(ADF_LANG_PLAYER_SYNC_AUDIO));
    CHECK(video.playAndWait("/sdcard/test.mp4", 15000));
    CHECK(video.end());
#endif
#if CONFIG_SR_WN_WN9_HILEXIN
    ADFVoice voice;
    CHECK(voice.begin(ADF_LANG_CAPTURE_AI_VAD | ADF_LANG_CAPTURE_AI_WAKENET, 16000, true));
    int16_t pcm[512];
    CHECK(voice.read(pcm, sizeof(pcm), 5000) > 0);
    CHECK(voice.keepAwake(true) && voice.triggerWakeup());
    CHECK(voice.keepAwake(false) && voice.triggerSleep());
    CHECK(voice.stop());
    CHECK(voice.end());
#endif
#endif
    CHECK(ADF.end());
    CHECK(ADF.begin());
    CHECK(ADF.end());
    return true;
}

void setup()
{
    Serial.begin(115200);
    delay(500);
    Serial.println(checkBindings() ? "Bindings OK" : "Bindings failed");
}

void loop()
{
    delay(100);
}
