# First Tone Example

- [Chinese Version](./README_CN.md)

- Basic Example: ![alt text](../../../../docs/_static/level_basic.png "Basic Example") - queries `adf_lang` build identity and plays a one-second 500 Hz sine wave through the board speaker

## Example Brief

This example demonstrates initializing `adf_lang_player_create()`, writing 16 kHz 16-bit mono PCM frames with `adf_lang_player_write_pcm()`, and releasing the board audio DAC on completion without requiring Wi-Fi or an SD card. At startup, `app_main()` logs the selected `esp_board_manager` board profile and `adf_lang` version returned by `adf_lang_board_build_info()`.

## Typical Scenarios

Verify audio board speaker output and `espressif/adf_lang` integration in a standalone ESP-IDF project before adding file, network, or AI features.

### Folder Contents

```text
first_tone/
├── CMakeLists.txt
├── partitions.csv                 4 MB factory partition
├── pytest_first_tone.py           Boot and tone completion smoke test
├── sdkconfig.defaults             Player-only feature profile
├── sdkconfig.defaults.esp32p4     ESP32-P4 rev 3.1+ console and PSRAM defaults
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml          Declares espressif/adf_lang and espressif/esp_board_manager
    └── app_main.c                 Logs build info and plays 50 frames of 500 Hz PCM
```

## Environment Setup

### Hardware Required

- An audio development board supported by `esp_board_manager` with a DAC (`audio_dac`); `esp32_s3_korvo_2_3` is used below
- A speaker or headphones connected to the board audio output
- USB data cable for flashing and serial console

### Default IDF Branch

This example uses ESP-IDF v5.5 or later and `esp_board_manager`. Run `install.sh` once if the selected IDF tree has not been installed, then source `export.sh` in each shell.

## Build and Flash

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/adf_lang/examples/first_tone
idf.py bmgr -l
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py build
idf.py -p PORT flash monitor
```

Under `Component config -> ADF Language Bindings`, `CONFIG_ADF_LANG_PLAYER` enables the playback path while non-playback modules remain disabled in `sdkconfig.defaults`. Exit the monitor with `Ctrl-]`.

## How to Use

1. Connect a speaker or headphones to the board.
2. Build and flash the firmware; on boot the board logs the build profile, plays a one-second 500 Hz tone at volume 75, releases the DAC, and prints `FIRST_TONE_DONE`.

### Log Output

```text
I (412) FIRST_TONE: Board=esp32_s3_korvo_2_3 adf_lang=1.0.0-beta1 (d46a5a23d) idf=v6.1.1
I (1538) FIRST_TONE: FIRST_TONE_DONE
```

## Troubleshooting

- `FIRST_TONE: Create player failed: ESP_ERR_NOT_FOUND`: run `idf.py bmgr -b <board_name>` for a board that defines `audio_dac` in `esp_board_manager`.
- Serial prints `FIRST_TONE_DONE` with no audible output: check the speaker connector, power switch, and headphone/speaker routing on the development board.

## Technical Support

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [GitHub issue](https://github.com/espressif/esp-adf/issues)
