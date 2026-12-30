// Select the (ADF) profile for your board. Copy tone.wav and vad_trigger.mp3 to the card root.
#include <ESPADF.h>

const bool LIST_ONLY = false;  // Set to true to scan without a speaker.

void playTracks(ADFPlayer &player)
{
    // Start the audio device only when the list contains playable entries.
    ADFPlayerCfg cfg;
    cfg.open_sdcard = false;
    if (!player.begin(cfg) ||
        !player.setRepeat(ADF_LANG_PLAYER_REPEAT_ALL) || !player.playIndex(0)) {
        Serial.printf("Playlist failed (%d)\n", player.lastError());
        return;
    }
    Serial.println("Playing in order for 20 s. Send n for the next track");
    for (uint32_t start = millis(); millis() - start < 20000;) {
        ADF.poll();
        if (player.state() == ADF_LANG_PLAYER_STATE_ERROR || (Serial.read() == 'n' && !player.next())) {
            Serial.println("Playlist playback failed");
            return;
        }
        delay(20);
    }
    if (!player.stop()) {
        Serial.printf("Close failed (%d)\n", player.lastError());
        return;
    }
    Serial.println("Playlist finished");
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    if (!ADF.openDevice("fs_sdcard")) {
        Serial.printf("SD failed (%d)\n", ADF.lastError());
        return;
    }
    ADFPlayer player;
    if (player.scanFolder("/sdcard", "mp3,wav", 0)) {
        int count = player.playlistSize();
        Serial.printf("Audio files: %d\n", count);
        for (int i = 0; i < count; ++i) {
            Serial.println(player.trackUrl(i));
        }
        if (count && !LIST_ONLY) {
            playTracks(player);
        }
    } else {
        Serial.printf("Scan failed (%d)\n", player.lastError());
    }
    bool closed = player.end();
    if (!ADF.closeDevice("fs_sdcard") || !closed) {
        Serial.println("Close failed");
    }
}

void loop()
{
    delay(100);
}
