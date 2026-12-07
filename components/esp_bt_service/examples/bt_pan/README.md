# BT PAN Example

- [Chinese Version](./README_CN.md)

- Regular Example: ![alt text](../../../../docs/_static/level_regular.png "Regular Example") - runs `esp_bt_service` with the Bluetooth PAN module (`PANU`, `NAP`, or `GN`), `esp_netif` integration, owned or external `esp_bt_hub` host ownership, and PAN MCP tools on a serial terminal

## Example Brief

- This example demonstrates Bluetooth Personal Area Networking (PAN) through `esp_bt_service` (`CONFIG_ESP_BT_SERVICE_PAN_SUPPORT=y`). It configures `setup.pan.role` (`PANU`, `NAP`, or `GN` via Kconfig) with `ESP_BT_PAN_NETIF_AUTO`, registers IP event logging (`esp_netif`), exposes the PAN MCP tools on an `esp_cli_service` terminal, and demonstrates both `ESP_BT_SERVICE_HOST_OWNED` and `ESP_BT_SERVICE_HOST_EXTERNAL` host ownership modes.
- PAN runs on Bluedroid Classic and can also be enabled alongside audio in custom applications; for audio-focused examples see [`bt_audio_sink`](../bt_audio_sink/README.md) and [`bt_audio_source`](../bt_audio_source/README.md).

### Folder Contents

```text
bt_pan/
├── main/
│   ├── app_main.c               NVS, esp_netif, default event loop, and demo entry
│   ├── bt_pan_demo.c            PAN setup, owned/external hub option, IP/PAN events, `bt pan stats`
│   ├── bt_pan_demo.h
│   └── Kconfig.projbuild        Device name, discovery duration, PAN role (PANU/NAP/GN), external host toggle
├── partitions.csv               3 MB app partition
├── pytest_esp_bt_pan_example.py Boot, discovery, PAN MCP, and lifecycle smoke test
├── sdkconfig.defaults           Bluedroid Classic + PAN + MCP defaults
├── sdkconfig.defaults.esp32     ESP32 BR/EDR-only controller defaults
└── sdkconfig.defaults.esp32s31  ESP32-S31 BR/EDR-only controller + PSRAM defaults
```

## Environment Setup

### Hardware Required

- An ESP32 or ESP32-S31 development board (PAN uses Classic Bluetooth)
- 4 MB of flash or more
- USB cable for the console

### Default IDF Branch

This example uses ESP-IDF >= v6.2. It does not use `esp_board_manager`.

## Build and Flash

```bash
. $IDF_PATH/export.sh
cd components/esp_bt_service/examples/bt_pan
idf.py set-target esp32s31
idf.py build
idf.py -p PORT flash monitor
```

Under `BT PAN Example`, `BT_PAN_EXAMPLE_ROLE` selects `PANU` (DHCP client), `NAP` (DHCP server), or `GN` (DHCP server), and `BT_PAN_EXAMPLE_EXTERNAL_HOST` switches between `ESP_BT_SERVICE_HOST_OWNED` and `ESP_BT_SERVICE_HOST_EXTERNAL`. Exit the monitor with `Ctrl-]`.

## How to Use

```text
tool call esp_bt_service_get_status
tool call esp_bt_service_pan_get_status
tool call esp_bt_service_get_devices
tool call esp_bt_service_pan_connect addr=AA:BB:CC:DD:EE:FF local_role=panu peer_role=nap
tool call esp_bt_service_pan_disconnect handle=1
tool call esp_bt_service_get_events
bt pan stats
svc stop bt
svc start bt
```

When `GN` or `NAP` is selected, `esp_bt_pan` casts its own `esp_bt_hub` vote to keep the device connectable and generally discoverable until PAN stops, even if `esp_bt_service_set_visibility(false, false)` is called (`PANU` casts no scan-mode vote). `esp_bt_service_get_status` reports this service's configured visibility request rather than the merged controller scan mode.

### Log Output

Continuous log from an ESP32-S31 board running `sdkconfig.defaults.esp32s31`:

```text
I (1103) BT_PAN_EXAMPLE: BT PAN example is ready
I (1103) ADF_EVENT_HUB: Create 'bt': domain registered
I (1104) ESP_SERVICE: [bt] Initialized
I (1108) BT_SVC: Create 'bt': service initialized
I (1112) SERVICE_MGR: Service manager created (max_services=16)
I (1131) SERVICE_MGR: Parsed 19 tools from JSON
I (1131) SERVICE_MGR: Registered service 'bt' with 19 tools
I (1131) ADF_EVENT_HUB: Create 'esp_cli_service': domain registered
I (1135) ESP_SERVICE: [esp_cli_service] Initialized
I (1296) ESP_BT_HUB_BDROID: Init 'bluedroid': success
I (1296) ESP_BT_HUB: Init 'hub': success
I (1300) ESP_BT_HUB: Start 'hub': success
I (1308) BT_PAN_DEMO: PAN_STATE state=3 reason=ESP_OK
I (1317) BT_PAN_DEMO: STATE_CHANGED
I (1317) ESP_SERVICE: [bt] Started
I (1976) esp_cli_service: Start 'esp_cli_service': REPL running
I (2005) ESP_SERVICE: [esp_cli_service] Started
I (2006) BT_PAN_DEMO: BT_PAN_EXAMPLE_RUNNING
I (2070) BT_PAN_DEMO: DEVICE_FOUND 30:ED:A0:F3:CB:31 name='ESP-Phone' rssi=-61
I (7131) BT_PAN_DEMO: DISCOVERY_STOPPED tech=0x1 error=ESP_OK
I (7213) BT_PAN_DEMO: Discovery ended, 3 device(s) found
I (7213) BT_PAN_DEMO: BT_PAN_EXAMPLE_DISCOVERY_DONE
pan> tool call esp_bt_service_pan_get_status
{"ok":true,"state":"role_ready","dropped_rx_packets":0,"dropped_control_events":0,"rejected_links":0}
pan> bt pan stats
pan: state=3 dropped_rx=0 dropped_ctrl=0 rejected=0
```

## Troubleshooting

- `CONFIG_ESP_BT_SERVICE_PAN_SUPPORT` is disabled: enable `CONFIG_BT_PAN_ENABLED` on ESP-IDF >= v6.2 for `esp32` or `esp32s31`.
- Peer connection rejected or IP not obtained: ensure the remote peer runs the matching PAN role (`PANU` <-> `NAP`/`GN`) and `esp_netif_init()` was called before starting `esp_bt_service`.

## Technical Support

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [GitHub issue](https://github.com/espressif/esp-adf/issues)
