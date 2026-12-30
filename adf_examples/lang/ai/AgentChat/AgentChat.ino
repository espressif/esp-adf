// Select the (ADF) profile for your board. Upload, serial 115200. See ESPADF/extras/README.md.
// Mic and speaker. Offline check first. Only opt in on a private console. Check NTP, account and network.
#include <AdfLang.h>
#include "ADFExampleSerial.h"

using adf_example::readLine;

void setup()
{
    Serial.begin(115200);
    ADF.setVerbose(false);
    delay(500);
#if CONFIG_ADF_LANG_AGENT
    String key, workspace, app;  // The agent borrows these strings until destruction.
    AdfWifi wifi;
    ADFAgent agent;
    if (!agent.begin("offline", "offline", "offline") || !agent.end()) {
        Serial.printf("Agent offline check failed (%d)\n", agent.lastError());
        return;
    }
    Serial.println("Agent offline check passed. No upload");
    String mode = readLine("Upload mic audio? xiaozhi (Lite), xiaozhi-full (append -mcp for volume control), "
                           "voice/vision (Tongyi), coze (subtitles), or Enter to exit");
    bool xiaozhi = mode == "xiaozhi" || mode == "xiaozhi-mcp" || mode == "xiaozhi-full" || mode == "xiaozhi-full-mcp";
    bool coze = mode == "coze";
    if (mode != "voice" && mode != "vision" && !xiaozhi && !coze) {
        return;
    }
    String name = readLine("Wi-Fi name?");
    String password = readLine("Wi-Fi password?");
    ADFAgentCfg cfg;
    if (xiaozhi) {
        cfg.backend = ADF_LANG_AGENT_XIAOZHI;
        cfg.lite = !mode.startsWith("xiaozhi-full");
        cfg.volume_tool = mode.endsWith("-mcp");
    } else {
        cfg.backend = coze ? ADF_LANG_AGENT_COZE : ADF_LANG_AGENT_TONGYI;
        cfg.subtitles = coze;
        cfg.vision = mode == "vision";
        key = readLine(coze ? "Coze access token?" : "Tongyi API key?");
        if (!coze) {
            workspace = readLine("Workspace ID?");
        }
        app = readLine(coze ? "Bot ID?" : "App ID?");
        cfg.key = key.c_str();
        cfg.workspace = workspace.c_str();
        cfg.app = app.c_str();
    }
    if (!wifi.begin() || !wifi.connect(name.c_str(), password.c_str(), 25)) {
        Serial.printf("Wi-Fi failed (%d)\n", wifi.lastError());
        return;
    }
    configTime(0, 0, "pool.ntp.org", "ntp.aliyun.com", "time.cloudflare.com");
    struct tm now;
    // Allow for SNTP startup jitter and two 15 s server timeouts.
    if (!getLocalTime(&now, 45000)) {
        Serial.println("Agent clock sync failed. Check NTP access for TLS");
        return;
    }
    if (!agent.begin(cfg)) {
        Serial.printf("Agent setup failed (%d)\n", agent.lastError());
        return;
    }
    if (xiaozhi) {
        char code[32];
        for (int retry = 0; !agent.activate(code, sizeof(code)); ++retry) {
            if (agent.lastError() != ESP_ERR_NOT_FINISHED || retry >= 12) {
                Serial.printf("Activation failed (%d)\n", agent.lastError());
                return;
            }
            Serial.printf("Waiting for Xiaozhi activation %s\n", code);
            delay(10000);
        }
    }
    if (!agent.onEvent([](const adf_lang_event_t *ev, void *) {
        if (ev->type == ADF_LANG_AGENT_EVT_TEXT) {
            Serial.print(ev->text);
        } else if (ev->type == ADF_LANG_AGENT_EVT_SPEAKING) {
            Serial.println("Agent speaking");
        } else if (ev->type == ADF_LANG_AGENT_EVT_VOLUME) {
            Serial.printf("MCP volume requested %u\n", (unsigned)ev->value);
        } else if (ev->type == ADF_LANG_AGENT_EVT_FINISHED) {
            Serial.printf("Agent response finished. DAC volume %u\n", (unsigned)ADF.masterVolume());
        }
    }) || !agent.start()) {
        Serial.printf("Agent start failed (%d)\n", agent.lastError());
        agent.end();
        return;
    }
    Serial.println("Agent starting. Send c to interrupt, s for one JPEG, q to quit");
    if (coze) {
        Serial.println("Send t for a text question");
    }
    bool opened = false, listening = false;
    int previous = -1;
    for (uint32_t start = millis(); millis() - start < 90000;) {
        ADF.poll();
        int state = agent.state();
        if (state != previous) {
            Serial.printf("Agent state %d\n", state);
            previous = state;
        }
        if (state == ADF_LANG_AGENT_DISCONNECTED || state == ADF_LANG_AGENT_ERROR) {
            Serial.println("Agent disconnected. Check account and network, then reset");
            break;
        }
        int command = Serial.read();
        if (command == 'q') {
            break;
        }
        if (xiaozhi && state == ADF_LANG_AGENT_CONNECTED && (!opened || command == 'v')) {
            if (!agent.beginVoice("你好小智")) {
                Serial.printf("Voice channel failed (%d)\n", agent.lastError());
                break;
            }
            opened = true;
            Serial.println("Connected. Opening voice channel. Send v to reopen after disconnect");
        }
        bool ready = xiaozhi && agent.isListening();
        if (ready && !listening) {
            Serial.println("Listening. Speak now");
        }
        listening = ready;
        if (state == ADF_LANG_AGENT_READY) {
            if (command == 'c' && !agent.cancel()) {
                Serial.printf("Agent interrupt failed (%d)\n", agent.lastError());
            }
            if (command == 't' && coze && !agent.sendText("Tell me a short joke")) {
                Serial.printf("Question failed (%d)\n", agent.lastError());
            }
            if (command == 's' && mode == "vision") {
                Serial.printf("Agent snapshot sent=%d\n", agent.snap("What color is the card?"));
            }
        }
        delay(50);
    }
    Serial.printf("Agent closed=%d\n", agent.end());
#else
    Serial.println("Agent requires an ESP-ADF build with CONFIG_ADF_LANG_AGENT");
#endif
}

void loop()
{
    delay(100);
}
