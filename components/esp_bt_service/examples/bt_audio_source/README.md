# BT Audio Source Example

- [Chinese Version](./README_CN.md)

- Regular Example: ![alt text](../../../../docs/_static/level_regular.png "Regular Example") - runs `esp_bt_service` as an audio source and LE Audio initiator/broadcaster, sends `/sdcard/media0.mp3` for media, and uses the board microphone and speaker for calls

## Example Brief

- This example creates one `esp_bt_service` configured as an audio sender/initiator. On ESP32-S31 with the default dual-mode Bluedroid configuration, Classic Audio Source (`A2DP_SRC`, `AVRC_CT`, `AVRC_TG`, `HFP_AG`) and LE Audio (`TMAP UMS` Unicast Initiator or `TMAP BMS` Auracast Broadcast Source, selectable in menuconfig) are initialized together; on ESP32 it runs Classic Audio Source, and with `sdkconfig.defaults.esp32s31.nimble` it runs LE Audio on NimBLE.
- For the receiver/acceptor counterpart (`A2DP_SNK`, `HFP_HF`, `PBAP_PCE`, `TMAP CT + UMR + BMR`, `MICP`), see [`bt_audio_sink`](../bt_audio_sink/README.md); for Bluetooth PAN networking, see [`bt_pan`](../bt_pan/README.md).
- The example calls `esp_board_manager_init()` once. `UL_MEDIA` continuously decodes and loops `/sdcard/media0.mp3` as 48 kHz stereo PCM; `UL_VOICE` uses 16 kHz mono data from the board microphone; `DL_VOICE` plays call return audio through the board DAC. On dual-CIS / dual-BIS LE Audio streams, `esp_bt_service` splits stereo media into left and right mono LC3 streams. Board initialization, DAC/ADC access, SD mounting, or a missing media file stops startup; no generated audio fallback is used.

## Typical Scenarios

- Stream `/sdcard/media0.mp3` to an A2DP Sink or LE Audio unicast acceptor.
- Act as an HFP AG, sending local microphone audio and playing remote call audio.
- Broadcast stereo media as two BIS streams for one or two broadcast sinks.

### Folder Contents

```text
bt_audio_source/
├── main/
│   ├── app_main.c                 NVS and demo entry
│   ├── bt_audio_source_demo.c     Service setup, dual-mode source/initiator/BMS roles, events, CLI helpers
│   ├── bt_audio_source_demo.h
│   ├── audio_source.c             Media-only source that decodes and loops SD MP3
│   ├── audio_source.h
│   └── Kconfig.projbuild          Device name, discovery duration and LE role (UMS vs BMS)
├── partitions.csv                 3 MB app partition for 4 MB targets
├── partitions_esp32s31.csv        6 MB app partition for ESP32-S31 dual-mode builds
├── pytest_esp_bt_audio_source.py  Boot, discovery, MCP, and stop smoke test
├── sdkconfig.defaults             Common defaults (A2DP Source, HFP AG, MCP dial enabled)
├── sdkconfig.defaults.esp32       ESP32 Bluedroid Classic source defaults
├── sdkconfig.defaults.esp32s31    ESP32-S31 Bluedroid dual-mode (Classic Source + LE Initiator/BMS) defaults
└── sdkconfig.defaults.esp32s31.nimble  ESP32-S31 NimBLE LE Audio source defaults
```

## Environment Setup

### Hardware Required

- An audio development board with board-manager DAC, ADC, and SD devices; `esp32_s31_korvo_1` is used below
- A speaker, the onboard microphone, and a microSD card containing `/sdcard/media0.mp3`
- 4 MB of flash or more (16 MB for `sdkconfig.defaults.esp32s31`)
- USB cable for the console

### Default IDF Branch

This example uses ESP-IDF v6.3 and `esp_board_manager`. Run `install.sh` once if the selected IDF tree has not been installed, then source `export.sh` in each shell.

## Build and Flash

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/esp_bt_service/examples/bt_audio_source
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p PORT flash monitor
```

Under `BT Audio Source Example`, `BT_SOURCE_EXAMPLE_LE_AUDIO` enables LE Audio alongside Classic Source and `BT_SOURCE_EXAMPLE_LE_ROLE` selects Unicast Initiator (`UMS`) or Broadcast Source (`BMS`). The media path is fixed to `/sdcard/media0.mp3`. Exit the monitor with `Ctrl-]`.

## How to Use

1. Connect to a Bluetooth headset/speaker or an LE Audio acceptor discovered during startup, then stream audio via MCP tools or `bt` helpers:

```text
tool call esp_bt_service_get_devices
tool call esp_bt_service_audio_connect --json "{\"addr\":\"AA:BB:CC:DD:EE:FF\",\"roles\":[\"a2dp_src\",\"hfp_ag\"]}"
bt addr
bt player
bt media start
bt media stop
tool call esp_bt_service_audio_connect --json "{\"tech\":\"le\",\"addr\":\"AA:BB:CC:DD:EE:FF\"}"
bt le caps 0
bt le cancel
bt le unicast start
bt le unicast stop
bt le bcast start
bt le bcast stop
bt sd ls
bt sd status
```

### Log Output

A successful startup reports `Found /sdcard/media0.mp3`, `Streaming file:///sdcard/media0.mp3 on UL_MEDIA`, `Mic capture uses audio_adc`, `BT_AUDIO_SOURCE_EXAMPLE_RUNNING`, and `BT_AUDIO_SOURCE_EXAMPLE_DISCOVERY_DONE`.

## Troubleshooting

- `BT_AUDIO_TMAP: TMAP CG requires a TBS (Call Control) Server`: `esp_bt_audio` v1.3.0 does not implement TBS Server, so the example configures `UMS` without `CG`.
- `Required media file not found: /sdcard/media0.mp3`: insert the SD card and verify the exact file path before restarting.
- `Initialize board failed`, `Get board DAC failed`, or `Get board ADC failed`: select an audio board with `idf.py bmgr -b ...` and check its configured devices.
- `svc stop bt` followed by `svc start bt` with `A2DP_SRC` fails with `a2dp_src_register_aac_sep failed` / `ESP_ERR_INVALID_STATE`: `esp_bt_audio` registers A2DP source endpoints immediately after `esp_a2d_source_init()` before BTC completes A2DP source profile init on restart.

## Technical Support

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [GitHub issue](https://github.com/espressif/esp-adf/issues)
