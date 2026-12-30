// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Speaker + FAT card with vad_trigger.mp3. Click a board key to stop/replay. Check key support.
#include <AdfLang.h>

bool toggle = false;

void onButton(const adf_lang_event_t *event, void *)
{
    if (event->type == ADF_LANG_BUTTON_EVT_SINGLE_CLICK) {
        toggle = true;
    }
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    const char *path = "/sdcard/vad_trigger.mp3";
    ADFPlayer player;
    if (!ADF.onButton(onButton)) {
        Serial.println("No keys. Use t over serial");
    }
    if (!player.begin() || !player.play(path)) {
        ADF.onButton(nullptr);
        Serial.printf("Start failed (%d) %s\n", player.lastError(), player.playbackHint(path));
        return;
    }
    Serial.println("Click a key or send t to stop/replay. Demo ends in 20 s");
    bool finished = false;
    for (uint32_t start = millis(); millis() - start < 20000;) {
        ADF.poll();
        auto state = player.state();
        if (state == ADF_LANG_PLAYER_STATE_ERROR) {
            Serial.println("MP3 failed");
            break;
        }
        if (!finished && state == ADF_LANG_PLAYER_STATE_FINISHED) {
            Serial.println("MP3 finished. Click or send t to replay");
        }
        finished = state == ADF_LANG_PLAYER_STATE_FINISHED;
        if (toggle || Serial.read() == 't') {
            toggle = false;
            bool playing = state == ADF_LANG_PLAYER_STATE_PLAYING;
            if (!(playing ? player.stop() : player.play(path))) {
                Serial.printf("Control failed (%d)\n", player.lastError());
                break;
            }
            Serial.println(playing ? "Stop requested" : "Replay requested");
        }
        delay(20);
    }
    ADF.onButton(nullptr);
    if (!player.end()) {
        Serial.printf("Close failed (%d)\n", player.lastError());
    }
}

void loop()
{
    delay(100);
}
