// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Mic, speaker and Wi-Fi. Use two trusted SIP peers. Check both audio directions. Video needs camera and LCD.
#include <AdfLang.h>
#include "ADFExampleSerial.h"

using adf_example::readLine;

bool registered, incoming, finished, answered, audioStarted, videoStarted;

void onSip(const adf_lang_event_t *event, void *)
{
    Serial.printf("SIP event %d\n", event->type);
    switch (event->type) {
        case ADF_LANG_SIP_EVT_REGISTERED: registered = true; break;
        case ADF_LANG_SIP_EVT_INCOMING: incoming = true; break;
        case ADF_LANG_SIP_EVT_ANSWERED: answered = true; break;
        case ADF_LANG_SIP_EVT_AUDIO_BEGIN:
            audioStarted = true;
            Serial.println("SIP audio ready. Speak now");
            break;
        case ADF_LANG_SIP_EVT_VIDEO_BEGIN: videoStarted = true; break;
        case ADF_LANG_SIP_EVT_ERROR:
        case ADF_LANG_SIP_EVT_UNREGISTERED:
        case ADF_LANG_SIP_EVT_HANGUP: finished = true; break;
    }
}

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
    String name = readLine("Wi-Fi name?");
    String password = readLine("Wi-Fi password?");
    String uri = readLine("SIP URI?");
    bool direct = readLine("Direct P2P? yes/no") == "yes";
    bool video = readLine("Send camera video too? yes/no") == "yes";
    String peer = readLine("Peer extension or ACCEPT to answer the next caller and send microphone audio");
    if (peer.isEmpty() || uri.isEmpty()) {
        return;
    }
    AdfWifi wifi;
    if (!wifi.begin() || !wifi.connect(name.c_str(), password.c_str(), 25)) {
        Serial.printf("Wi-Fi failed (%d)\n", wifi.lastError());
        return;
    }
    AdfSip sip;
    if (!sip.begin(uri.c_str(), direct) || !sip.onEvent(onSip)) {
        Serial.printf("SIP open failed (%d)\n", sip.lastError());
        return;
    }
    if (sip.startAudio(80, video)) {
        bool sent = false;
        for (uint32_t start = millis(); !finished && millis() - start < 45000;) {
            ADF.poll();
            if (!sent && !finished) {
                bool accept = peer == "ACCEPT";
                if (accept ? incoming : (direct || registered)) {
                    sent = accept ? sip.answer() : sip.call(peer.c_str());
                    if (!sent) {
                        Serial.printf("SIP request failed (%d)\n", sip.lastError());
                        break;
                    }
                }
            }
            delay(20);
        }
        if (sent && !finished) {
            sip.hangup();
        }
        if (!audioStarted || (video && !videoStarted)) {
            Serial.println("SIP missing media. Check peer, account and network");
        }
        Serial.printf("SIP answered=%d audio=%d video=%d\n", answered, audioStarted, videoStarted);
    } else {
        Serial.printf("SIP start failed (%d)\n", sip.lastError());
    }
    bool ok = sip.stop();
    ok &= sip.end();
    Serial.printf("SIP closed=%d\n", ok);
}

void loop()
{
    delay(100);
}
