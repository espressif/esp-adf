# Xiaozhi Lite

- [中文](./README_CN.md)
- Example difficulty: Complex

## Example Brief

This example demonstrates a Xiaozhi voice conversation on ESP32, ESP32-C3, C5, C6, S3, S31, and P4. After Wi-Fi provisioning and activation, WakeNet starts a session, the device uploads Opus, and it plays the reply. Another wake word interrupts playback. Prompt tones report provisioning, activation, connection, and wake-up. On boards with an LCD, the display shows status, an emotion, and one sentence.

Capture and playback share one `esp_lite_audio_service` codec task. The example does not create a GMF pipeline and does not change the capture or player services.

### Typical Scenarios

A voice device that keeps its audio path in internal RAM talks to Xiaozhi through a microphone and speaker.

## Run Flow

Boot starts a player for provisioning and activation prompts, then releases it. The agent then creates one `esp_lite_audio_service`, links capture to the Xiaozhi uplink and the downlink to playback, and waits for the wake word. Local OGG prompts and the conversation share the codec task. There is no AEC: uplink is gated while the assistant audio plays.

## File Structure

- `main/app_main.c`: platform init and shutdown
- `main/app_network.c`: NVS Wi-Fi profiles and SoftAP HTTP provisioning
- `main/app_activation.c`: activation and digit prompts
- `main/app_ota.c`: firmware download through `esp_ota_service`
- `main/app_agent.c`: lite audio setup and the voice session
- `main/app_ui.c`: status, emotion, one sentence, and the BOOT button
- `prompts/`: Xiaozhi OGG prompt files
- `pytest_esp_llm_xiaozhi_lite.py`: startup check for `Create 'ui': ready`

## Environment Setup

### Hardware Required

ESP32, ESP32-C3, C5, C6, S3, S31, or P4 (paired with an `esp_hosted` Wi-Fi companion such as ESP32-C6) with at least 8 MB flash (16 MB required for ESP32-S31/ESP32-P4) and Wi-Fi. The microphone, speaker, LCD, and button come from the board selected with `esp_board_manager`. The example uses those board devices and does not hard-code GPIO numbers. Input and output are 16 kHz PCM16. The default microphone gain is 30 dB and can be changed in menuconfig (`40 dB` in `sdkconfig.defaults.esp32s31`).

### Default IDF Branch

The example component requires ESP-IDF 5.5.2 or later. It uses `esp_board_manager`.

### Software Required

This repository's `components/esp_llm_service`, `components/esp_llm_xiaozhi`, and `components/esp_lite_audio_service`, plus `espressif/esp_xiaozhi` (`^0.2.0`) and `espressif/mcp-c-sdk` (`^2.2.0`) from the ESP Component Registry.

Set `cfg.codec_task.stack_size` to 28672 in `app_agent.c` for this example. The component default remains 32768 for other formats.

## Build and Flash

Set up the ESP-IDF environment, then enter this example:

```bash
cd adf_examples/ai_agent/esp_llm_xiaozhi_lite_app
idf.py set-target <target>
idf.py bmgr -b <board>
idf.py reconfigure
idf.py menuconfig
idf.py build
idf.py -p PORT flash monitor
```

Run `idf.py set-target` (for example `esp32`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32s3`, `esp32s31`, or `esp32p4`) before `idf.py bmgr` and `idf.py reconfigure` so `board_manager.defaults` and target defaults (`sdkconfig.defaults.<target>`) take effect cleanly. Target-specific defaults:
- `esp32`: `sdkconfig.defaults.esp32` (240 MHz CPU and internal-RAM/IRAM savings compatible with both PSRAM and non-PSRAM boards).
- `esp32c3`: `sdkconfig.defaults.esp32c3` (internal-RAM Wi-Fi/TLS/task optimizations).
- `esp32s3`: `sdkconfig.defaults.esp32s3` (240 MHz CPU, PSRAM BSS/TLS placement, WakeNet9 TTS model; PSRAM mode/speed comes from the selected board).
- `esp32s31`: `sdkconfig.defaults.esp32s31` (`partitions.s31.csv`, 40 dB mic gain, WakeNet9 TTS model).
- `esp32p4`: `sdkconfig.defaults.esp32p4` (`partitions.p4.csv` with `0xA000` partition table offset and 4 MB OTA slots, PSRAM BSS/TLS placement, WakeNet9 TTS model; `esp_hosted` / `esp_wifi_remote` companion target defaults to `esp32c6` unless overridden by the board).

An existing `sdkconfig` is not overwritten by those defaults. `idf.py flash` writes the application, the model partition, and the prompt partition. `CONFIG_XIAOZHI_LITE_DISPLAY` depends on `ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT`, so boards without an LCD build automatically in headless mode.

Menuconfig items:

- `Xiaozhi Lite application`: display toggle (`Show XiaoZhi emotions, status and dialogue on the board LCD`), BOOT button, WakeNet and wake phrase, volume, microphone input gain (`Microphone input gain (dB)`), Wi-Fi SSID and password, HTTP provisioning, OTA (`Install firmware offered by the activation server`), and run duration.
- `ESP Speech Recognition`: WakeNet model (`WakeNet9s` by default; `WakeNet9 TTS` on `esp32s3`/`esp32s31`/`esp32p4`). The default phrase is “你好小智” and must match the selected model.
- `Xiaozhi Assistant`: activation server (`Default OTA URL`) and protocol settings; `Store chat vision explain endpoints` is disabled in `sdkconfig.defaults`.
- `Install firmware offered by the activation server`: enabled by default, so the example flashes firmware provided by the activation server or triggered by MCP `self.upgrade_firmware` (using the 16384-byte mbedTLS incoming fragment length and certificate bundle set in `sdkconfig.defaults`). Disable it if the server offers an image built for a different board or example.

## How to Use the Example

1. On first boot with an empty SSID, join `Xiaozhi-XXXX` and open `http://192.168.4.1`.
2. Enter the activation code shown on the LCD and spoken digit by digit. The first successful connection plays `success.ogg`.
3. Say “你好小智”, wait for the prompt, then speak.
4. Waking again during playback cancels the reply and returns to listening.
5. A BOOT click starts or interrupts a conversation. During listening, a click ends the session. While waiting for the network, a click opens provisioning.

### Log Output

```text
I (xxx) XZ_UI: Create 'ui': ready
I (xxx) XZ_NETWORK: Start 'network': connected
I (xxx) XZ_ACTIVATION: Activate 'device': <message>, code <code>
I (xxx) XZ_ACTIVATION: Create 'activation': ready
I (12893) XZ_AGENT: Start 'xiaozhi_lite': ready, heap=45480
```

`Activate 'device'` prints the activation code at info level. `Create 'activation': ready` means activation finished. `Start 'xiaozhi_lite': ready` means the main loop is waiting for the wake word. Wake and connect events are debug logs.

## Troubleshooting

- **`override_path` is missing**: confirm the local components in this repository contain `CMakeLists.txt` and sources.
- **Board-manager headers are missing**: run `idf.py bmgr -l`, then `bmgr -x`, then `idf.py bmgr -b <board>` again.
- **No sound or no wake-up**: check the ADC, DAC, input channel, and model partition. Input is fixed at 16 kHz PCM16.
- **`Validate feed frame size` or `Validate decoded PCM format`**: this example accepts 16 kHz mono Opus. A larger server frame also requires a larger `APP_DECODE_BYTES`.

## Technical Support

- Issues: [ESP-ADF GitHub issues](https://github.com/espressif/esp-adf/issues)
- Forum: [esp32.com](https://esp32.com/)
