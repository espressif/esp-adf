// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Powered LCD + speaker + FAT card with clip.mp4 at root. Expect motion. Check HMI power and ribbon.
#include <ESPADF.h>

const bool LOOP_VIDEO = false;  // Set to true to repeat. Send q between clips to stop.
ADFPlayer player;

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    const char *path = "/sdcard/clip.mp4";
    ADFPlayerCfg cfg;
    cfg.video = true;
    if (!player.begin(cfg) || !player.setSyncMode(ADF_LANG_PLAYER_SYNC_AUDIO)) {
        Serial.printf("Video setup failed (%d)\n", player.lastError());
        player.end();
        return;
    }
    do {
        if (!player.playAndWait(path, 15000)) {
            Serial.printf("Video failed (%d) %s\n", player.lastError(), player.playbackHint(path));
            break;
        }
        Serial.printf("%s finished\n", path);
    } while (LOOP_VIDEO && Serial.read() != 'q');
    if (!player.end()) {
        Serial.printf("Close failed (%d)\n", player.lastError());
    }
}

void loop()
{
    delay(100);
}
