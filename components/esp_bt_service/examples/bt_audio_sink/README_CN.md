# BT Audio Sink 示例

- [English Version](./README.md)

- 常规示例：![alt text](../../../../docs/_static/level_regular.png "Regular Example") —— 把 `esp_bt_service` 作为音频接收端与 LE Audio Acceptor 运行，通过板载喇叭播放接收音频，并在通话时发送板载麦克风音频

## 示例简介

- 本示例演示作为蓝牙音频接收端/从设备（Sink / Acceptor）运行 `esp_bt_service`。在 ESP32-S31 默认 Bluedroid 双模配置下，**Classic Audio**（`A2DP_SNK`、`AVRC_CT`、`AVRC_TG`、`HFP_HF`、`PBAP_PCE`）与 **LE Audio**（`TMAP CT | UMR | BMR`、`MICP`、`VCP`、`PACS`）会同时初始化；ESP32 运行 Classic Audio；使用 `sdkconfig.defaults.esp32s31.nimble` 可切换为纯 NimBLE LE Audio Acceptor。
- 发送端/主设备示例请见 [`bt_audio_source`](../bt_audio_source/README_CN.md)；蓝牙 PAN 组网示例请见 [`bt_pan`](../bt_pan/README_CN.md)。
- 服务及其 MCP 工具注册到 `esp_service_manager` 并绑定 `esp_cli_service` 终端，可在串口通过 `tool call` 调用工具，通过 `svc start` / `svc stop` 控制生命周期。
- 示例只调用一次 `esp_board_manager_init()`。`DL_MEDIA` 与 `DL_VOICE` 绑定到板载 DAC player；`UL_VOICE` 绑定到板载 ADC 的 `esp_audio_capture_service`。本示例没有 `UL_MEDIA` 或测试音回退，board、DAC 或 ADC 初始化失败时直接停止启动。

## 典型场景

- 接收 A2DP 或 LE Audio 媒体并通过音频板喇叭播放。
- 作为 HFP HF 或 LE Audio 通话 Acceptor，播放远端语音并发送本地麦克风音频。
- 接收仅左声道、仅右声道、立体声单播或单/双 BIS 广播音频。

### 目录内容

```text
bt_audio_sink/
├── main/
│   ├── app_main.c                 NVS 与演示入口
│   ├── bt_audio_sink_demo.c       服务创建、双模 Sink/Acceptor 配置、事件日志、CLI 命令
│   ├── bt_audio_sink_demo.h
│   └── Kconfig.projbuild          设备名、发现时长、LE Audio 开关与声道布局
├── partitions.csv                 4 MB 目标芯片使用的 3 MB app 分区
├── partitions_esp32s31.csv        ESP32-S31 双模使用的 6 MB app 分区
├── pytest_esp_bt_audio_sink.py    启动、发现、MCP 与启停冒烟测试
├── sdkconfig.defaults             通用配置（启用 MCP 拨号与 player audio）
├── sdkconfig.defaults.esp32       ESP32 Bluedroid Classic Sink 默认配置
├── sdkconfig.defaults.esp32s31    ESP32-S31 Bluedroid 双模（Classic + LE Audio）默认配置
└── sdkconfig.defaults.esp32s31.nimble  ESP32-S31 NimBLE 纯 LE Audio Acceptor 配置
```

## 环境配置

### 硬件需求

- 一块带 board-manager DAC 和 ADC 设备的音频开发板；下文使用 `esp32_s31_korvo_1`
- 已连接的喇叭和板载麦克风
- 4 MB 及以上 flash（`sdkconfig.defaults.esp32s31` 需 16 MB flash）
- 用于控制台的 USB 线

### 默认 IDF 分支

本示例使用 ESP-IDF v6.3 和 `esp_board_manager`。若所选 IDF 尚未安装，请先运行一次 `install.sh`，每个 shell 中再 source `export.sh`。

## 编译和烧写

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/esp_bt_service/examples/bt_audio_sink
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p PORT flash monitor
```

在 `BT Audio Sink Example` 中可通过 `BT_SINK_EXAMPLE_DEVICE_NAME`、`BT_SINK_EXAMPLE_DISCOVERY_MS`、`BT_SINK_EXAMPLE_LE_AUDIO` 与 `BT_SINK_EXAMPLE_LE_CHANNEL` 调整设备名、发现时长、LE Audio 角色及单/双声道布局（立体声、左声道或右声道）。用 `Ctrl-]` 退出 monitor。

## 如何使用

1. 启动后示例一次性初始化所选开发板，绑定 DAC player 和 ADC 麦克风采集，启动 Classic Sink 与/或 LE Audio Acceptor 角色，运行首轮发现并进入 `sink>` 终端。
2. 常用终端命令：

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

### 日志输出

成功启动会输出 `Mic capture uses audio_adc`、`BT_SERVICE_EXAMPLE_RUNNING` 和 `BT_SERVICE_EXAMPLE_DISCOVERY_DONE`。音频流事件应包含 `DL_MEDIA`、`DL_VOICE` 与 `UL_VOICE`；本示例不会提供 `UL_MEDIA`。

## 故障排除

- 启动报 `Initialize board failed`、`Get board DAC failed` 或 `Get board ADC failed`：请通过 `idf.py bmgr -b ...` 选择音频板，并检查喇叭和麦克风硬件。
- `tool call` 提示 `tool call: manager not bound`：需开启 `CONFIG_ESP_BT_SERVICE_MCP_ENABLE`。
- 固件超出分区：ESP32-S31 双模构建需使用 `partitions_esp32s31.csv`（16 MB flash 上的 6 MB factory 分区）。
- 在纯 NimBLE 配置（`sdkconfig.defaults.esp32s31.nimble`）下，通过 `svc stop bt` 停止后再次 `svc start bt` 会在 `esp_ble_audio` 内部触发 `LEA_CAS: [N]CasNotFound[5]`；需要运行时反复启停时请使用默认的 Bluedroid 双模配置。

## 技术支持

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求：[GitHub issue](https://github.com/espressif/esp-adf/issues)
