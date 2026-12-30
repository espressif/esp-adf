// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Mic, speaker, model and FAT card. Back up adf_wake.wav. Say Hi Lexin, then speak for 3 s. Check model if silent.
#include <ESPADF.h>

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    ADFVoice voice;
    if (!voice.begin(ADF_LANG_CAPTURE_AI_VAD | ADF_LANG_CAPTURE_AI_WAKENET, 16000, true)) {
        Serial.printf("WakeNet failed (%d) - check the model partition\n", voice.lastError());
        return;
    }

    // Drain the microphone stream while waiting for a real WakeNet event.
    Serial.println("Say Hi, Lexin (嗨，乐鑫) within 60 seconds");
    uint8_t pcm[1024];
    uint32_t start = millis(), report = start, bytes = 0;
    uint16_t peak = 0;
    while (millis() - start < 60000) {
        size_t n = voice.read(pcm, sizeof(pcm), 3000);
        if (!n) {
            Serial.printf("Microphone failed (%d)\n", voice.lastError());
            return;
        }
        bytes += n;
        adf_lang_capture_pcm_level_t level = {};
        if (!voice.level(level)) {
            Serial.printf("Microphone level unavailable (%d)\n", voice.lastError());
            return;
        }
        peak = max(peak, level.peak);
        if (millis() - report >= 10000) {
            Serial.printf("WakeNet waiting, microphone bytes=%lu peak=%u/32767\n", (unsigned long)bytes, peak);
            if (!peak) {
                Serial.println("No PCM signal. Check microphone and board profile.");
            }
            peak = 0;
            report = millis();
        }
        adf_lang_event_t event;
        if (ADF.poll(event, 0) && event.handle == voice.handle() &&
            event.src == ADF_LANG_EVENT_SRC_CAPTURE && event.type == ADF_LANG_CAPTURE_EVT_WAKEUP) {
            Serial.println("Wake word detected");
            if (!voice.end()) {
                Serial.printf("Voice close failed (%d)\n", voice.lastError());
                return;
            }
            ADFRecorder recorder;
            ADFPlayer player;
            const char *path = "/sdcard/adf_wake.wav";
            Serial.println("Speak for three seconds");
            if (!recorder.recordAndWait(path, 3000, 10000) || !player.playAndWait(path, 10000)) {
                Serial.printf("Record/play failed (%d, %d)\n", recorder.lastError(), player.lastError());
                return;
            }
            Serial.println("WakeWord playback finished");
            return;
        }
    }
    Serial.println("WakeWord timeout");
}

void loop()
{
    delay(100);
}
