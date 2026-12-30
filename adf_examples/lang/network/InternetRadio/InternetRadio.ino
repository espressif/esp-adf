// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Wi-Fi and speaker. Enter a direct LAN HTTP MP3 URL. Expect 30 s of progress. Check for redirects.
#include <AdfLang.h>
#include "ADFExampleSerial.h"

using adf_example::readLine;

bool listenOnce(const String &ssid, const String &password, const String &url)
{
    AdfWifi wifi;
    if (!wifi.begin() || !wifi.connect(ssid.c_str(), password.c_str(), 25)) {
        Serial.printf("Wi-Fi failed (%d)\n", wifi.lastError());
        return false;
    }
    Serial.println("Wi-Fi connected");
    ADFPlayer radio;
    if (!radio.play(url.c_str())) {
        Serial.printf("Radio start failed (%d)\n", radio.lastError());
        return false;
    }
    // Limit the demo to 30 seconds of playback. Live streams have no end.
    uint32_t start = millis();
    uint32_t playing = 0, report = start, last = UINT32_MAX;
    while (millis() - start < 50000) {
        ADF.poll();
        auto state = radio.state();
        if (state == ADF_LANG_PLAYER_STATE_PLAYING && !playing) {
            Serial.println("Radio playing");
            playing = millis();
        }
        if (state == ADF_LANG_PLAYER_STATE_ERROR || state == ADF_LANG_PLAYER_STATE_STOPPED) {
            break;
        }
        if (state == ADF_LANG_PLAYER_STATE_PLAYING && millis() - report >= 5000) {
            uint32_t pos = radio.positionMs();
            Serial.printf("Radio progress %lu ms\n", (unsigned long)pos);
            if (pos == ADF_LANG_UNKNOWN_U32 || (last != UINT32_MAX && pos <= last)) {
                Serial.println("Radio stalled. Check Wi-Fi and direct MP3 source");
                return false;
            }
            report = millis();
            last = pos;
        }
        if (playing && (state == ADF_LANG_PLAYER_STATE_FINISHED || millis() - playing >= 30000)) {
            uint32_t finalPos = radio.positionMs();
            if (state != ADF_LANG_PLAYER_STATE_FINISHED &&
                (state != ADF_LANG_PLAYER_STATE_PLAYING || finalPos == ADF_LANG_UNKNOWN_U32 || finalPos < 22500)) {
                Serial.println("Radio stalled. Check Wi-Fi and direct MP3 source");
                return false;
            }
            Serial.println(state == ADF_LANG_PLAYER_STATE_FINISHED ? "Radio file ended" : "Radio 30 s elapsed");
            Serial.printf("Radio position %lu ms\n", (unsigned long)finalPos);
            bool closed = radio.end();
            bool disconnected = wifi.end();
            if (closed && disconnected) {
                Serial.println("Radio finished");
                return true;
            }
            break;
        }
        delay(100);
    }
    Serial.println("Radio failed or timed out");
    return false;
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    String ssid = readLine("Wi-Fi name?");
    String password = readLine("Wi-Fi password?");
    String url = readLine("Direct HTTP MP3 stream URL?");
    if (ssid.isEmpty() || !url.startsWith("http://")) {
        Serial.println("Check network name and HTTP URL");
        return;
    }
    if (!listenOnce(ssid, password, url)) {
        Serial.println("Radio failed. Retrying once in 2 s");
        delay(2000);
        listenOnce(ssid, password, url);
    }
}

void loop()
{
    delay(100);
}
