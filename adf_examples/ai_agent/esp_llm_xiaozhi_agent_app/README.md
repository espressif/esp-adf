# ESP LLM Xiaozhi Agent

- [中文](./README_CN.md)
- Example difficulty: Regular

## Example Brief

This example demonstrates a Xiaozhi voice conversation on ESP32-S3. After Wi-Fi provisioning and device activation, a wake word opens the audio channel, uploads 16 kHz mono Opus, and plays the reply. Prompt tones, OTA, and the volume MCP tool follow the same user-visible flow as the Xiaozhi firmware. The session uses `esp_llm_xiaozhi` on `esp_llm_service`.

### Typical Scenarios

A Korvo-class board with a microphone, speaker, and LCD talks to the Xiaozhi cloud.

## File Structure

- `main/app_main.c`: Wi-Fi bring-up and start order
- `main/app_agent.c`: wake-up, listening, and MCP tools
- `main/app_media.c`: capture, playback, and board audio
- `main/app_xiaozhi_flow.c`: check-in, activation, prompts, and status text
- `main/app_xiaozhi_ota.c`: firmware download and reboot
- `components/xiaozhi_app_display/`: LCD status, sentence, and emotion
- `spiffs/`: prompt tones and EFC emotions
- `pytest_esp_llm_xiaozhi_agent.py`: startup check for `Create 'xiaozhi_agent': ready`

## Environment Setup

### Hardware Required

- A board with `audio_adc` and `audio_dac`. Vision also needs the board camera. The LCD shows status and emotions.
- 16 MB flash. The partition table has two 7 MB OTA slots plus model and prompt partitions.
- PSRAM.

### Default IDF Branch

`esp_llm_xiaozhi` requires ESP-IDF 5.5 or later. This example uses `esp_board_manager` to generate the board devices.

Default board:

```bash
idf.py set-target esp32s3
idf.py bmgr -b esp32_s3_korvo_2_3
```

Run `idf.py set-target` before `idf.py bmgr`. After a partition-table change, erase flash once with `idf.py erase-flash`.

## Build and Flash

Set up the ESP-IDF environment, then enter this example:

```bash
cd adf_examples/ai_agent/esp_llm_xiaozhi_agent_app
idf.py set-target esp32s3
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py menuconfig
idf.py build
idf.py -p PORT flash monitor
```

Menuconfig items:

- `Xiaozhi Assistant` -> `Default OTA URL`: check-in URL. The chat server address comes from the check-in response.
- `XIAOZHI_WIFI_SSID`: leave empty to use an NVS profile or HTTP SoftAP provisioning. A non-empty value skips the portal and is compiled into the firmware.
- `XIAOZHI_WIFI_HTTP_PROV`: HTTP SoftAP provisioning.
- `Xiaozhi display`: with-text LVGL or picture-only direct LCD. `xiaozhi_app_display_init(NULL)` uses the built-in emotion table.
- Wake word, camera, and output volume are under the example menu. ADC gain macros are `APP_MEDIA_MIC_GAIN_DB`, `APP_MEDIA_REF_GAIN_DB`, and `APP_MEDIA_REF_CHANNEL` in `main/app_media.h`.

## How to Use the Example

1. On first boot, join SoftAP `Xiaozhi-` plus the last four hexadecimal digits of the SoftAP MAC, then open `http://192.168.4.1`.
2. The device checks in. If it is not activated, the screen shows the activation code and the digits are spoken.
3. After the standby screen, say the wake word. `popup.ogg` plays and the screen switches to listening.
4. Saying the wake word again interrupts the current reply.
5. When the server calls `self.camera.take_photo`, the device captures one JPEG and uploads it.

### Log Output

```text
I (xxx) APP_MAIN: Start 'network': Wi-Fi connected
I (xxx) APP_AGENT: Create 'xiaozhi_agent': ready
I (xxx) APP_MAIN: Start 'xiaozhi_agent': ready
```

`Start 'network': Wi-Fi connected` means the station has an address. `Create 'xiaozhi_agent': ready` means the session object exists. `Start 'xiaozhi_agent': ready` means the main loop is waiting for the wake word.

## Troubleshooting

- **No provisioning hotspot**: an NVS Wi-Fi profile already exists, or `XIAOZHI_WIFI_SSID` is not empty. Erase NVS and keep `XIAOZHI_WIFI_HTTP_PROV` enabled.
- **Check-in fails with `getaddrinfo`**: the station has no DNS, or the provisioning AP is still the default netif. Confirm the station address and the `Default OTA URL`.
- **New server, old chat address**: the check-in URL is compiled in, but the last MQTT or WebSocket address stays in NVS. Erase NVS and boot again.
- **Vision does nothing**: enable the camera on a board that has one. The vision URL exists only after the server sends `capabilities.vision`. Otherwise the log is `Vision explain URL is not set`.

## Technical Support

- Forum: [esp32.com](https://esp32.com/viewforum.php?f=20)
- Issues: [ESP-ADF GitHub issues](https://github.com/espressif/esp-adf/issues)
