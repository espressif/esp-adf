// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Speaker + FAT card with tone.wav at root. Use a short PCM WAV. Check filename and volume.
#include <ESPADF.h>

ADFPlayer player;

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    const char *path = "/sdcard/tone.wav";  // Or "/sdcard/vad_trigger.mp3".
    if (player.playAndWait(path, 15000)) {
        Serial.printf("%s finished\n", path);
    } else {
        Serial.printf("%s failed (%d) %s\n", path, player.lastError(), player.playbackHint(path));
    }
}

void loop()
{
    delay(100);
}
