# BT Audio Sink Example

- [Chinese Version](./README_CN.md)

- Regular Example: ![alt text](../../../../docs/_static/level_regular.png "Regular Example") - runs `esp_bt_service` as an audio sink and LE Audio acceptor (A2DP Sink, AVRCP, HFP HF, PBAP PCE, and LE Audio TMAP CT + UMR + BMR), plays received audio through the board speaker, and sends board microphone audio during calls

## Example Brief

- This example creates one `esp_bt_service` configured as an audio receiver/acceptor. On ESP32-S31 with the default dual-mode Bluedroid configuration, both Classic Audio (`A2DP_SNK`, `AVRC_CT`, `AVRC_TG`, `HFP_HF`, `PBAP_PCE`) and LE Audio (`TMAP CT | UMR | BMR`, `MICP`, `VCP`, `PACS`) are initialized together; on ESP32 it runs Classic Audio, and with `sdkconfig.defaults.esp32s31.nimble` it runs LE Audio on NimBLE.
- For the sender/initiator counterpart (`A2DP_SRC`, `HFP_AG`, `TMAP UMS`, `TMAP BMS`), see [`bt_audio_source`](../bt_audio_source/README.md); for Bluetooth PAN networking, see [`bt_pan`](../bt_pan/README.md).
- The service is registered in an `esp_service_manager` with its MCP tools, and an `esp_cli_service` terminal is bound to that manager so tools can be called with `tool call` and lifecycle driven with `svc start` / `svc stop`.
- The example calls `esp_board_manager_init()` once. `DL_MEDIA` and `DL_VOICE` are linked to `esp_player_service` and the board DAC; `UL_VOICE` is linked to `esp_audio_capture_service` and the board ADC. It does not provide `UL_MEDIA` or a generated fallback source. Board initialization, DAC, or ADC failure stops startup.

## Typical Scenarios

- Receive A2DP or LE Audio media and play it through an audio board speaker.
- Act as an HFP HF or LE Audio conversational acceptor, playing remote voice while sending local microphone audio.
- Receive left-only, right-only, stereo unicast, or one/two-BIS broadcast audio.

### Folder Contents

```text
bt_audio_sink/
├── main/
│   ├── app_main.c                 NVS and demo entry
│   ├── bt_audio_sink_demo.c       Service setup, dual-mode sink/acceptor roles, events, CLI helpers
│   ├── bt_audio_sink_demo.h
│   └── Kconfig.projbuild          Device name, discovery duration, LE Audio toggle and channel layout
├── partitions.csv                 3 MB app partition for 4 MB targets
├── partitions_esp32s31.csv        6 MB app partition for ESP32-S31 dual-mode builds
├── pytest_esp_bt_audio_sink.py    Boot, discovery, MCP, and lifecycle smoke test
├── sdkconfig.defaults             Common defaults (MCP dial enabled, player audio)
├── sdkconfig.defaults.esp32       ESP32 Bluedroid Classic sink defaults
├── sdkconfig.defaults.esp32s31    ESP32-S31 Bluedroid dual-mode (Classic + LE Audio) defaults
└── sdkconfig.defaults.esp32s31.nimble  ESP32-S31 NimBLE LE Audio acceptor defaults
```

## Environment Setup

### Hardware Required

- An audio development board with board-manager DAC and ADC devices; `esp32_s31_korvo_1` is used below
- A speaker connected to the board and its onboard microphone
- 4 MB of flash or more (16 MB for `sdkconfig.defaults.esp32s31`)
- USB cable for the console

### Default IDF Branch

This example uses ESP-IDF v6.3 and `esp_board_manager`. Run `install.sh` once if the selected IDF tree has not been installed, then source `export.sh` in each shell.

## Build and Flash

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/esp_bt_service/examples/bt_audio_sink
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p PORT flash monitor
```

Under `BT Audio Sink Example`, `BT_SINK_EXAMPLE_DEVICE_NAME`, `BT_SINK_EXAMPLE_DISCOVERY_MS`, `BT_SINK_EXAMPLE_LE_AUDIO`, and `BT_SINK_EXAMPLE_LE_CHANNEL` configure the device name, discovery duration, LE Audio roles, and sink layout (`Stereo`, `Mono Left`, or `Mono Right`). Exit the monitor with `Ctrl-]`.

## How to Use

1. On startup, the example initializes the complete selected board, links the DAC player and ADC microphone capture, starts Classic Sink and/or LE Audio Acceptor roles, runs discovery, and opens the `sink>` terminal.
2. Example terminal commands:

```text
tool call esp_bt_service_get_status
tool call esp_bt_service_get_devices
tool call esp_bt_service_audio_connect addr=AA:BB:CC:DD:EE:FF
tool call esp_bt_service_audio_playback cmd=next
tool call esp_bt_service_audio_mic_mute mute=true
tool call esp_bt_service_audio_le_broadcast_sync broadcast_name=MyAuracast
bt addr
bt player
bt pbap all 0 10
bt vol 60
bt le sync ESP_BT_Source
bt le sync stop
bt le notify 0x3f
```

### Log Output

A successful startup reports `Mic capture uses audio_adc`, `BT_SERVICE_EXAMPLE_RUNNING`, and `BT_SERVICE_EXAMPLE_DISCOVERY_DONE`. Stream events identify `DL_MEDIA`, `DL_VOICE`, and `UL_VOICE`; there is no `UL_MEDIA` source in this example.

## Troubleshooting

- `Initialize board failed`, `Get board DAC failed`, or `Get board ADC failed`: select an audio board with `idf.py bmgr -b ...` and check its speaker/microphone hardware.
- `tool call` answers `tool call: manager not bound`: enable `CONFIG_ESP_BT_SERVICE_MCP_ENABLE`.
- App does not fit into flash: ESP32-S31 dual-mode builds require `partitions_esp32s31.csv` (`6M` factory partition on 16 MB flash).
- In NimBLE-only builds (`sdkconfig.defaults.esp32s31.nimble`), stopping and immediately restarting `bt` via `svc stop bt` / `svc start bt` can fail in `esp_ble_audio` (`LEA_CAS: [N]CasNotFound[5]`); use the default Bluedroid dual-mode configuration when runtime stop/restart is required.

## Technical Support

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [GitHub issue](https://github.com/espressif/esp-adf/issues)
