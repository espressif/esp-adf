// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Wi-Fi, LCD and speaker. Use a LAN H.264 feed. Check tracks and advancing position for 15 s.
#include <AdfLang.h>
#include "ADFExampleSerial.h"

using adf_example::readLine;

bool sourceEnded, playerFailed;

void onLiveEvent(const adf_lang_event_t *event, void *)
{
    if ((event->src == ADF_LANG_EVENT_SRC_RTSP && event->type == ADF_LANG_RTSP_EVT_TEARDOWN) ||
        (event->src == ADF_LANG_EVENT_SRC_RTMP && event->type == ADF_LANG_RTMP_EVT_PEER_CLOSED)) {
        sourceEnded = true;
        Serial.printf("Live source ended, error=%d\n", event->err);
    } else if (event->src == ADF_LANG_EVENT_SRC_PLAYER && event->type == ADF_LANG_PLAYER_EVT_ERROR) {
        playerFailed = true;
        Serial.printf("Live player error=%d stage=%lu\n", event->err, (unsigned long)event->value);
    }
}

// True only for a stalled stream whose resources were released successfully.
template <class Source>
bool playStream(Source &source, const String &url, bool videoOnly)
{
    ADFPlayer player;
    sourceEnded = playerFailed = false;
    ADFPlayerCfg cfg;
    cfg.open_sdcard = false;
    cfg.video = true;
    if (!player.begin(cfg) || !source.setUrl(url.c_str()) ||
        !player.onEvent(onLiveEvent) || !source.onEvent(onLiveEvent) ||
        !ADF.link(source, player)) {
        Serial.printf("Live open failed (%d %d %d)\n", player.lastError(), source.lastError(), ADF.lastError());
        return false;
    }
    bool started = source.start();
    if (!started) {
        Serial.printf("Live start failed (%d)\n", source.lastError());
    }
    uint32_t start = millis(), lastMove = start, last = 0;
    uint32_t first = ADF_LANG_UNKNOWN_U32;
    unsigned ready = 0;
    for (int n = 0; started && n < 15; ++n) {
        for (int i = 0; i < 20; ++i) {
            ADF.poll();
            delay(50);
        }
        if (playerFailed || sourceEnded) {
            break;
        }
        adf_lang_player_info_t info = {};
        if (player.state() == ADF_LANG_PLAYER_STATE_IDLE) {
            if (ready) {
                ready = 0;
                break;
            }
            continue;
        }
        if (!player.info(info) || info.state == ADF_LANG_PLAYER_STATE_ERROR) {
            playerFailed = true;
            break;
        }
        uint32_t now = millis();
        Serial.printf("Live t=%lu state=%d ms=%lu audio=%d video=%d\n", (unsigned long)(now - start),
                      info.state, (unsigned long)info.position_ms, info.audio_tracks, info.video_tracks);
        if (info.state != ADF_LANG_PLAYER_STATE_PLAYING || info.video_tracks != 1 ||
            info.audio_tracks != (videoOnly ? 0 : 1)) {
            if (ready) {
                ready = 0;
                break;
            }
            continue;
        }
        ++ready;
        if (info.position_ms != ADF_LANG_UNKNOWN_U32) {
            if (first == ADF_LANG_UNKNOWN_U32) {
                first = info.position_ms;
                lastMove = now;
            } else if (info.position_ms < last) {
                ready = 0;
                break;
            } else if (info.position_ms > last) {
                lastMove = now;
            }
            last = info.position_ms;
        }
        if ((!videoOnly || last > first) && now - lastMove >= 5000) {
            break;
        }
    }
    bool visual = videoOnly && (first == ADF_LANG_UNKNOWN_U32 || first == last);
    bool progress = !playerFailed && !sourceEnded && ready >= 10 &&
                    (visual || (first != ADF_LANG_UNKNOWN_U32 && millis() - lastMove < 5000 &&
                                (last - first) * 4ULL >= (millis() - start) * 3ULL));
    if (!progress) {
        Serial.println("Live stalled or incomplete. Check the server, network and tracks");
    } else if (visual) {
        Serial.println("Live video only. Position unavailable. Check motion on the LCD");
    }
    bool stopped = source.stop();
    bool unlinked = ADF.unlink(source, player);
    bool closed = player.end();
    bool released = source.end();
    Serial.printf("Live progress=%d stop=%d unlink=%d playerClosed=%d sourceClosed=%d\n",
                  progress, stopped, unlinked, closed, released);
    return started && !playerFailed && !progress && stopped && unlinked && closed && released;
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    String name = readLine("Wi-Fi name?");
    String password = readLine("Wi-Fi password?");
    String url = readLine("Live RTMP or RTSP URL?");
    AdfWifi wifi;
    if (!wifi.begin() || !wifi.connect(name.c_str(), password.c_str(), 25)) {
        Serial.printf("Wi-Fi failed (%d)\n", wifi.lastError());
        return;
    }
    if (url.startsWith("rtmp://")) {
        AdfRtmp source;
        if (source.begin(ADF_LANG_RTMP_ROLE_SRC)) {
            playStream(source, url, false);
        } else {
            Serial.printf("Live RTMP failed (%d)\n", source.lastError());
        }
    } else if (url.startsWith("rtsp://")) {
        ADFRtspCfg cfg;
        cfg.video_only = readLine("Video only? yes/no") == "yes";
        AdfRtsp source;
        String mode = readLine("Use TCP? yes / no (UDP) / auto (TCP then UDP on stall)");
        cfg.tcp = mode == "yes" || mode == "auto";
        if (source.begin(cfg)) {
            if (playStream(source, url, cfg.video_only) && mode == "auto") {
                Serial.println("Live RTSP/TCP stalled. Retrying once over UDP");
                cfg.tcp = false;
                if (source.begin(cfg)) {
                    playStream(source, url, cfg.video_only);
                } else {
                    Serial.printf("Live RTSP retry failed (%d)\n", source.lastError());
                }
            }
        } else {
            Serial.printf("Live RTSP failed (%d)\n", source.lastError());
        }
    } else {
        Serial.println("Use rtmp:// or rtsp://");
    }
}

void loop()
{
    delay(100);
}
