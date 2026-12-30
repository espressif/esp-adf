/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

// Use a FAT card. Send the network name and password on separate lines at 115200 baud.
#include <AdfLang.h>
#include <esp_heap_caps.h>
#include <dirent.h>

static String readLine(const char *prompt)
{
    do {
        Serial.println(prompt);
        for (int n = 0; n < 500 && !Serial.available(); ++n) {
            delay(20);
        }
    } while (!Serial.available());
    String line = Serial.readStringUntil('\n');
    if (line.endsWith("\r")) {
        line.remove(line.length() - 1);
    }
    return line;
}

static void report(const char *step, unsigned n)
{
    Serial.printf("Cycles %s %u free=%u largest=%u\n", step, n,
                  heap_caps_get_free_size(MALLOC_CAP_8BIT), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static bool audioCycle()
{
    if (!ADF.openDevice("fs_sdcard")) {
        return false;
    }
    DIR *dir = opendir(Adf::sdcardPath().c_str());
    bool mounted = dir && closedir(dir) == 0;
    if (!ADF.closeDevice("fs_sdcard") || !mounted) {
        return false;
    }
    ADFPlayer player;
    int16_t pcm[320] = {};
    if (!player.begin(1, 1, false) || !player.writePcm(pcm, sizeof(pcm))) {
        return false;
    }
    delay(40);
    return player.end();
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    String ssid = readLine("Wi-Fi name?");
    String password = readLine("Wi-Fi password?");
    if (!ADF.begin()) {
        Serial.println("Cycles init failed");
        return;
    }
    for (unsigned n = 1; n <= 100; ++n) {
        if (!audioCycle()) {
            Serial.printf("Cycles SD/audio failed %u\n", n);
            return;
        }
        if (n == 1 || n % 10 == 0) {
            report("SD/audio", n);
        }
    }
    for (unsigned n = 1; n <= 20; ++n) {
        AdfWifi wifi;
        if (!wifi.begin() || !wifi.connect(ssid.c_str(), password.c_str(), 25) || !wifi.end()) {
            Serial.printf("Cycles Wi-Fi failed %u err=%d\n", n, wifi.lastError());
            return;
        }
        delay(300);
        report("Wi-Fi", n);
    }
    for (unsigned elapsed = 10; elapsed <= 140; elapsed += 10) {
        delay(10000);
        report("idle seconds", elapsed);
    }
    Serial.println("Cycles finished");
}

void loop()
{
    delay(100);
}
