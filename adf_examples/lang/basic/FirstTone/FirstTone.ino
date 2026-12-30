// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Connect speaker. Expect a short 500 Hz tone without SD. Check amplifier power if silent.
#include <ESPADF.h>

void playTone()
{
    ADFPlayer player;
    // 32 samples per cycle at 16 kHz gives a 500 Hz tone.
    int16_t pcm[320];
    for (int i = 0; i < 320; ++i) {
        pcm[i] = (i % 32 < 16) ? 3000 : -3000;
    }
    ADFPlayerCfg cfg;
    cfg.open_sdcard = false;
    if (!player.begin(cfg)) {
        Serial.printf("FirstTone output failed (%d). Check board and DAC\n", player.lastError());
        return;
    }
    for (int i = 0; i < 50; ++i) {
        if (!player.writePcm(pcm, sizeof(pcm))) {
            Serial.printf("FirstTone write failed (%d)\n", player.lastError());
            return;
        }
        delay(20);
    }
    delay(250);
    if (player.end()) {
        Serial.println("FirstTone sent. If silent, check speaker and volume");
    } else {
        Serial.printf("FirstTone close failed (%d)\n", player.lastError());
    }
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    playTone();
    Serial.println("Send t to play again.");
}

void loop()
{
    if (Serial.read() == 't') {
        playTone();
    }
    delay(100);
}
