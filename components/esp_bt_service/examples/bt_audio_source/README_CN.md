# BT Audio Source 示例

- [English Version](./README.md)

- 常规示例：![alt text](../../../../docs/_static/level_regular.png "Regular Example") —— 把 `esp_bt_service` 作为音频发送端与 LE Audio 发起端/广播端运行，媒体场景发送 `/sdcard/media0.mp3`，通话场景使用板载麦克风和喇叭

## 示例简介

- 本示例演示作为蓝牙音频发送端/主设备（Source / Initiator / Broadcaster）运行 `esp_bt_service`。在 ESP32-S31 默认 Bluedroid 双模配置下，**Classic Audio Source**（`A2DP_SRC`、`AVRC_CT`、`AVRC_TG`、`HFP_AG`）与 **LE Audio**（在 menuconfig 中选择 `TMAP UMS` 单播发起端或 `TMAP BMS` Auracast 广播发送端）会同时初始化；ESP32 运行 Classic Source；使用 `sdkconfig.defaults.esp32s31.nimble` 可切换为纯 NimBLE LE Audio 发送端。
- 接收端示例请见 [`bt_audio_sink`](../bt_audio_sink/README_CN.md)；蓝牙 PAN 组网示例请见 [`bt_pan`](../bt_pan/README_CN.md)。
- 示例只调用一次 `esp_board_manager_init()`。`UL_MEDIA` 固定循环解码 `/sdcard/media0.mp3` 为 48 kHz 双声道 PCM；`UL_VOICE` 使用板载麦克风采集的 16 kHz 单声道数据；`DL_VOICE` 通过板载 DAC 播放通话回传音频。双 CIS / 双 BIS 场景由 `esp_bt_service` 将立体声拆成左右单声道 LC3 流。board、DAC、ADC、SD 卡或媒体文件不可用时启动失败，不使用测试音回退。

## 典型场景

- 向 A2DP Sink 或 LE Audio 单播 Acceptor 推送 `/sdcard/media0.mp3`。
- 作为 HFP AG，发送本地麦克风音频并播放远端通话音频。
- 将立体声媒体通过两路 BIS 广播给一个或两个广播接收端。

### 目录内容

```text
bt_audio_source/
├── main/
│   ├── app_main.c                 NVS 与演示入口
│   ├── bt_audio_source_demo.c     服务创建、双模 Source/Initiator/BMS 配置、事件日志、CLI 命令
│   ├── bt_audio_source_demo.h
│   ├── audio_source.c             仅解码并循环发送 SD 卡 MP3 的媒体源
│   ├── audio_source.h
│   └── Kconfig.projbuild          设备名、发现时长与 LE 角色（UMS 或 BMS）
├── partitions.csv                 4 MB 目标芯片使用的 3 MB app 分区
├── partitions_esp32s31.csv        ESP32-S31 双模使用的 6 MB app 分区
├── pytest_esp_bt_audio_source.py  启动、发现、MCP 与停止冒烟测试
├── sdkconfig.defaults             通用配置（A2DP Source、HFP AG、启用 MCP 拨号）
├── sdkconfig.defaults.esp32       ESP32 Bluedroid Classic Source 默认配置
├── sdkconfig.defaults.esp32s31    ESP32-S31 Bluedroid 双模（Classic Source + LE Initiator/BMS）默认配置
└── sdkconfig.defaults.esp32s31.nimble  ESP32-S31 NimBLE 纯 LE Audio 发送端配置
```

## 环境配置

### 硬件需求

- 一块带 board-manager DAC、ADC 和 SD 设备的音频开发板；下文使用 `esp32_s31_korvo_1`
- 喇叭、板载麦克风，以及包含 `/sdcard/media0.mp3` 的 microSD 卡
- 4 MB 及以上 flash（`sdkconfig.defaults.esp32s31` 需 16 MB flash）
- 用于控制台的 USB 线

### 默认 IDF 分支

本示例使用 ESP-IDF v6.3 和 `esp_board_manager`。若所选 IDF 尚未安装，请先运行一次 `install.sh`，每个 shell 中再 source `export.sh`。

## 编译和烧写

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/esp_bt_service/examples/bt_audio_source
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p PORT flash monitor
```

在 `BT Audio Source Example` 中，`BT_SOURCE_EXAMPLE_LE_AUDIO` 控制是否与 Classic Source 同时启用 LE Audio，`BT_SOURCE_EXAMPLE_LE_ROLE` 用于切换 Unicast Initiator（`UMS`）或 Broadcast Source（`BMS`）。媒体路径固定为 `/sdcard/media0.mp3`。用 `Ctrl-]` 退出 monitor。

## 如何使用

1. 发现耳机、音箱或 LE Audio Acceptor 对端后，可通过 MCP 工具或 `bt` 命令行发起连接并推流：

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

### 日志输出

成功启动会输出 `Found /sdcard/media0.mp3`、`Streaming file:///sdcard/media0.mp3 on UL_MEDIA`、`Mic capture uses audio_adc`、`BT_AUDIO_SOURCE_EXAMPLE_RUNNING` 和 `BT_AUDIO_SOURCE_EXAMPLE_DISCOVERY_DONE`。

## 故障排除

- `BT_AUDIO_TMAP: TMAP CG requires a TBS (Call Control) Server`：`esp_bt_audio` v1.3.0 暂未实现 TBS Server，因此本示例仅配置 `UMS` 而不叠加 `CG`。
- `Required media file not found: /sdcard/media0.mp3`：请插入 SD 卡并确认文件路径完全一致，再重启示例。
- 启动报 `Initialize board failed`、`Get board DAC failed` 或 `Get board ADC failed`：请通过 `idf.py bmgr -b ...` 选择音频板，并检查其设备配置。
- 启用 `A2DP_SRC` 时，通过 `svc stop bt` 停止后再次 `svc start bt` 会在 `esp_bt_audio` 内部报 `a2dp_src_register_aac_sep failed` / `ESP_ERR_INVALID_STATE`，因为 `esp_bt_audio` 在 `esp_a2d_source_init()` 后未等待 BTC profile init 完成即注册 SEP。

## 技术支持

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求：[GitHub issue](https://github.com/espressif/esp-adf/issues)
