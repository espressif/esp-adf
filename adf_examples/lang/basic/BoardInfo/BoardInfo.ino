// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// No accessories. Check board, build and configured devices. Wrong name? Select the matching profile.
#include <ESPADF.h>
#include <esp_arduino_version.h>

void showBoard()
{
    const auto &build = ADF.boardInfo();
    Serial.printf("Board %s\nBuild adf_lang %s %s IDF %s\nRuntime Arduino %s\n",
                  build.board, build.version, build.revision, build.idf, ESP_ARDUINO_VERSION_STR);
    const bool dac = ADF.hasDevice("audio_dac");
    const bool sd = ADF.hasDevice("fs_sdcard");
    const bool lcd = ADF.hasDevice("display_lcd");
    const bool camera = ADF.hasDevice("camera");
    Serial.printf("Configured DAC=%d ADC=%d SD=%d LCD=%d camera=%d\n",
                  dac, ADF.hasDevice("audio_adc"), sd, lcd, camera);
    Serial.print("Compiled");
#if CONFIG_ADF_LANG_PLAYER
    Serial.print(" Player");
#endif
#if CONFIG_ADF_LANG_PLAYER_VIDEO
    Serial.print(" Video");
#endif
#if CONFIG_ADF_LANG_CAPTURE
    Serial.print(" Recorder Voice");
#endif
#if CONFIG_ADF_LANG_WIFI
    Serial.print(" WiFi");
#endif
#if CONFIG_ADF_LANG_RTMP
    Serial.print(" RTMP");
#endif
#if CONFIG_ADF_LANG_RTSP
    Serial.print(" RTSP");
#endif
#if CONFIG_ADF_LANG_SIP
    Serial.print(" SIP");
#endif
#if CONFIG_ADF_LANG_AGENT
    Serial.print(" Agent");
#endif
#if CONFIG_ADF_LANG_OTA
    Serial.printf(" OTA (available=%d)", AdfOta::available());
#endif
    Serial.println();
    Serial.println("Probe: not run. Check the board name and cables before continuing.");
#if CONFIG_ADF_LANG_PLAYER
    if (dac) {
        Serial.println("Speaker connected? Run FirstTone without SD or Wi-Fi.");
    }
#endif
#if CONFIG_ADF_LANG_CAPTURE_VIDEO && CONFIG_ADF_LANG_PLAYER_VIDEO
    if (camera && lcd) {
        Serial.println("Camera and powered LCD connected? Run CameraPreview and check motion.");
    }
#endif
#if CONFIG_ADF_LANG_PLAYLIST
    if (sd) {
        Serial.println("FAT card inserted? Copy a WAV or MP3 to the card root and run Playlist.");
    }
#endif
    Serial.println("Send ? to repeat BoardInfo.");
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    if (!ADF.begin()) {
        Serial.printf("ADF start failed (%d). Check the selected board.\n", ADF.lastError());
        return;
    }
    showBoard();
}

void loop()
{
    if (Serial.read() == '?') {
        showBoard();
    }
    delay(100);
}
