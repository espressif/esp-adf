# First Tone 示例

- [English Version](./README.md)

- 基础示例：![alt text](../../../../docs/_static/level_basic.png "Basic Example") —— 查询 `adf_lang` 构建信息并通过板载喇叭播放 1 秒 500 Hz 正弦音

## 示例简介

本示例演示通过 `adf_lang_player_create()` 初始化播放器、调用 `adf_lang_player_write_pcm()` 写入 16 kHz 16-bit 单声道 PCM 帧并在播放结束后释放板载音频 DAC，全程无需 Wi-Fi 或 SD 卡。启动时 `app_main()` 会通过 `adf_lang_board_build_info()` 打印当前选择的 `esp_board_manager` 开发板名称与 `adf_lang` 版本信息。

## 典型场景

在独立 ESP-IDF 工程中验证 `espressif/adf_lang` 组件接入与开发板扬声器通路，随后再按需开启文件、网络流或 AI 会话功能。

### 目录内容

```text
first_tone/
├── CMakeLists.txt
├── partitions.csv                 4 MB factory 应用分区表
├── pytest_first_tone.py           启动与播放完成冒烟测试
├── sdkconfig.defaults             仅启用播放功能的最小配置
├── sdkconfig.defaults.esp32p4     ESP32-P4 rev 3.1+ 串口与 PSRAM 配置
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml          声明 espressif/adf_lang 与 espressif/esp_board_manager
    └── app_main.c                 打印构建信息并写入 50 帧 500 Hz 正弦波 PCM
```

## 环境配置

### 硬件需求

- 一块支持 `esp_board_manager` 且具备 `audio_dac` 设备的音频开发板；下文使用 `esp32_s3_korvo_2_3`
- 连接在开发板音频输出接口上的喇叭或耳机
- 用于烧录与串口监控的 USB 数据线

### 默认 IDF 分支

本示例支持 ESP-IDF v5.5 及以上版本并使用 `esp_board_manager`。若当前 IDF 尚未安装工具链，请先执行一次 `install.sh`，每次打开终端后执行 `export.sh`。

## 编译和烧写

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
cd components/adf_lang/examples/first_tone
idf.py bmgr -l
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py build
idf.py -p PORT flash monitor
```

在 `Component config -> ADF Language Bindings` 下，`sdkconfig.defaults` 仅开启 `CONFIG_ADF_LANG_PLAYER` 并关闭其余子模块以减小编译体积。使用 `Ctrl-]` 退出串口监控。

## 如何使用

1. 将喇叭或耳机接入开发板音频输出口。
2. 编译烧录后上电运行，串口会输出开发板型号与版本号，喇叭播放 1 秒 500 Hz 正弦音（音量 75），随后释放 DAC 并输出 `FIRST_TONE_DONE`。

### 日志输出

```text
I (412) FIRST_TONE: Board=esp32_s3_korvo_2_3 adf_lang=1.0.0-beta1 (d46a5a23d) idf=v6.1.1
I (1538) FIRST_TONE: FIRST_TONE_DONE
```

## 故障排除

- 串口报 `FIRST_TONE: Create player failed: ESP_ERR_NOT_FOUND`：请先执行 `idf.py bmgr -b <board_name>` 选择包含 `audio_dac` 设备的音频开发板。
- 串口输出 `FIRST_TONE_DONE` 但无声音：请检查喇叭排线、开发板电源开关及耳机/功放输出切换开关。

## 技术支持

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求：[GitHub issue](https://github.com/espressif/esp-adf/issues)
