# BT PAN 示例

- [English Version](./README.md)

- 常规示例：![alt text](../../../../docs/_static/level_regular.png "Regular Example") —— 运行带蓝牙 PAN 模块（`PANU`、`NAP` 或 `GN`）的 `esp_bt_service`，集成 `esp_netif`、演示内部/外部 `esp_bt_hub` Host 所有权模式，并在串口终端暴露 PAN MCP 工具

## 示例简介

- 本示例演示通过 `esp_bt_service` 使用蓝牙 PAN 组网功能（`CONFIG_ESP_BT_SERVICE_PAN_SUPPORT=y`）。通过 Kconfig 选择 `PANU`、`NAP` 或 `GN` 角色并启用 `ESP_BT_PAN_NETIF_AUTO`，订阅 `esp_netif` IP 事件与全部 `PAN_*` 事件，在 `esp_cli_service` 终端暴露 PAN MCP 工具，同时支持切换 `ESP_BT_SERVICE_HOST_OWNED` 与 `ESP_BT_SERVICE_HOST_EXTERNAL` 两种 Host 托管模式。
- PAN 基于 Bluedroid Classic，在产品中也可与音频模块共存；音频接收端与发送端示例分别见 [`bt_audio_sink`](../bt_audio_sink/README_CN.md) 与 [`bt_audio_source`](../bt_audio_source/README_CN.md)。

### 目录内容

```text
bt_pan/
├── main/
│   ├── app_main.c               NVS、esp_netif、默认事件循环与演示入口
│   ├── bt_pan_demo.c            PAN 配置、内部/外部 hub 开关、IP/PAN 事件日志、`bt pan stats`
│   ├── bt_pan_demo.h
│   └── Kconfig.projbuild        设备名、发现时长、PAN 角色（PANU/NAP/GN）、外部 Host 开关
├── partitions.csv               3 MB app 分区
├── pytest_esp_bt_pan_example.py 启动、发现、PAN MCP 与启停冒烟测试
├── sdkconfig.defaults           Bluedroid Classic + PAN + MCP 默认配置
├── sdkconfig.defaults.esp32     ESP32 BR/EDR 控制器默认配置
└── sdkconfig.defaults.esp32s31  ESP32-S31 BR/EDR 控制器与 PSRAM 默认配置
```

## 环境配置

### 硬件需求

- 一块 ESP32 或 ESP32-S31 开发板（PAN 需要 Classic 蓝牙）
- 4 MB 及以上 flash
- 用于控制台的 USB 线

### 默认 IDF 分支

本示例使用 ESP-IDF >= v6.2，不使用 `esp_board_manager`。

## 编译和烧写

```bash
. $IDF_PATH/export.sh
cd components/esp_bt_service/examples/bt_pan
idf.py set-target esp32s31
idf.py build
idf.py -p PORT flash monitor
```

在 `BT PAN Example` 中，`BT_PAN_EXAMPLE_ROLE` 可切换 `PANU`（DHCP 客户端）、`NAP`（DHCP 服务端）或 `GN`（DHCP 服务端）；`BT_PAN_EXAMPLE_EXTERNAL_HOST` 可切换 `ESP_BT_SERVICE_HOST_OWNED` 与 `ESP_BT_SERVICE_HOST_EXTERNAL`。用 `Ctrl-]` 退出 monitor。

## 如何使用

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

选择 `GN` 或 `NAP` 时，`esp_bt_pan` 会向 `esp_bt_hub` 独立投票，使设备在 PAN 停止前始终保持可连接和通用可发现，即使调用 `esp_bt_service_set_visibility(false, false)` 也是如此（`PANU` 不投扫描模式票）。`esp_bt_service_get_status` 上报的是本服务配置的可见性请求，而非合并后的控制器扫描模式。

### 日志输出

ESP32-S31 使用 `sdkconfig.defaults.esp32s31` 的实际运行日志：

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

## 故障排除

- `CONFIG_ESP_BT_SERVICE_PAN_SUPPORT` 未启用：在 `esp32` 或 `esp32s31` 上使用 ESP-IDF >= v6.2，并开启 `CONFIG_BT_PAN_ENABLED=y`。
- 对端连接被拒或未获取到 IP：确认对端启用了匹配的 PAN 角色（`PANU` <-> `NAP`/`GN`），且已在启动服务前调用 `esp_netif_init()`。

## 技术支持

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求：[GitHub issue](https://github.com/espressif/esp-adf/issues)
