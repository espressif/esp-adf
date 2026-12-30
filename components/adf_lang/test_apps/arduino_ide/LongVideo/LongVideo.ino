/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <ESPADF.h>
#include <sys/stat.h>

// Regression fixture on the SD card. The short test.mp4 cannot
// exercise sustained software decode or reproduce CPU0 idle starvation.
#define LONG_VIDEO_PATH "/sdcard/320x180_44100_2.mp4"

ADFPlayer player;

void setup()
{
    Serial.begin(115200);
    delay(500);
    if (!ADF.begin() || !player.begin(1, 85, true, true)) {
        Serial.println("LONG FAIL begin");
        return;
    }
    struct stat st = {};
    if (stat(LONG_VIDEO_PATH, &st) || st.st_size != 40537082) {
        Serial.printf("LONG FAIL wrong file %ld\n", (long)st.st_size);
        player.end();
        return;
    }
    Serial.printf("LONG START %ld\n", (long)st.st_size);
    if (!player.setSyncMode(ADF_LANG_PLAYER_SYNC_AUDIO) || !player.play("file://" LONG_VIDEO_PATH)) {
        Serial.printf("LONG FAIL start %d\n", player.lastError());
        player.end();
        return;
    }
    const uint32_t start = millis();
    uint32_t last = start;
    while (true) {
        ADF.poll();
        const auto state = player.state();
        const uint32_t now = millis();
        if (state == ADF_LANG_PLAYER_STATE_FINISHED) {
            Serial.printf("LONG FINISHED elapsed=%lu\n", (unsigned long)(now - start));
            break;
        }
        if (state == ADF_LANG_PLAYER_STATE_ERROR || now - start >= 1200000UL) {
            Serial.printf("LONG FAIL state=%d elapsed=%lu\n", (int)state, (unsigned long)(now - start));
            break;
        }
        if (now - last >= 10000) {
            last = now;
            Serial.printf("LONG PROGRESS elapsed=%lu pos=%lu dur=%lu\n", (unsigned long)(now - start),
                          (unsigned long)player.positionMs(), (unsigned long)player.durationMs());
        }
        delay(20);
    }
    Serial.printf("LONG CLOSE %d\n", player.end());
}

void loop()
{
    delay(100);
}
