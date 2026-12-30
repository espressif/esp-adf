// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Mic, speaker and FAT card. Back up adf_demo.wav (overwritten). Speak for 3 s. Check playback.
#include <ESPADF.h>

const bool PLAY_BACK = true;  // Set to false to record without a speaker.
ADFRecorder recorder;
ADFPlayer player;
const char *path = "/sdcard/adf_demo.wav";

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    Serial.println("Speak for three seconds");
    if (!recorder.recordAndWait(path, 3000, 10000)) {
        Serial.printf("Recording failed (%d)\n", recorder.lastError());
        return;
    }
    Serial.printf("Saved %s\n", path);
    if (!PLAY_BACK) {
        return;
    }
    if (!player.playAndWait(path, 10000)) {
        Serial.printf("Playback failed (%d)\n", player.lastError());
        return;
    }
    Serial.println("Playback finished");
}

void loop()
{
    delay(100);
}
