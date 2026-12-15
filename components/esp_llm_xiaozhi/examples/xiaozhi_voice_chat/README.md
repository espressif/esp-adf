# Xiaozhi Voice Chat Example

- Basic Example: ⭐

## Example Brief

This example demonstrates a voice conversation with Xiaozhi using the board microphone and speaker. It connects to Wi-Fi, opens a voice session, and streams audio through `esp_llm_xiaozhi`.

### Typical Scenarios

Use this project as a starting point for a device that needs Xiaozhi voice interaction without a display.

## Environment Setup

### Hardware Required

- An ESP development board supported by `esp_board_manager` with audio ADC and DAC devices.
- A Wi-Fi connection with internet access.

### Default IDF Branch

This example supports ESP-IDF release/v5.5 and later. By default, it uses the ESP-IDF checkout configured by `$ADF_PATH`.

## Build and Flash

Set up the ESP-IDF environment, then enter this example directory:

```bash
cd $ADF_PATH/components/esp_llm_xiaozhi/examples/xiaozhi_voice_chat
idf.py set-target <target>
pip install esp-bmgr-assist
idf.py bmgr -b <board_name>
```

Set the Wi-Fi SSID and password in `menuconfig` under **Xiaozhi audio example**, then build and flash:

```bash
idf.py menuconfig
idf.py build
idf.py -p PORT flash monitor
```

## How to Use the Example

After flashing, the device connects to the configured Wi-Fi network and checks Xiaozhi device activation before starting the voice session. If the device is not activated yet, read the 6-digit activation code from the serial log (`Activate 'device': ..., code <code>`) and enter it in the Xiaozhi console. Once activated, the example creates the audio services and starts the voice session. Speak after the ready log is printed.

The example flow is kept in `main/app_main.c`: initialize Wi-Fi, complete device activation (`esp_xiaozhi_chat_get_info()` / `esp_xiaozhi_chat_activate()`), initialize board audio, create the capture/player and Xiaozhi services, link the audio streams, then start the voice session.

### Log Output

```text
I (xxx) XIAOZHI_AUDIO: Start 'wifi': connected
I (xxx) XIAOZHI_AUDIO: Activate 'device': ready
I (xxx) XIAOZHI_AUDIO: Start 'voice': ready
```

`Start 'wifi': connected` means the station has an address. `Activate 'device': ready` means the device is activated and server config is available. `Start 'voice': ready` means the Xiaozhi session is open. Speak after that line.

## Troubleshooting

- **Wi-Fi does not connect**: check the SSID, password, and internet access.
- **Board audio initialization fails**: select a board definition that provides both `audio_adc` and `audio_dac`.
- **No speech audio**: confirm that the selected board routes its microphone and speaker correctly and that Opus encoder/decoder support is enabled.

## Technical Support

- Technical support: [ESP32 Forum](https://esp32.com/viewforum.php?f=20)
- Issue reports: [ESP-ADF GitHub issues](https://github.com/espressif/esp-adf/issues)
