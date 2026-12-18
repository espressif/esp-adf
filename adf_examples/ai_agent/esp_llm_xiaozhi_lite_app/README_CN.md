# 小智音频轻量例程

- [English](./README.md)
- 例程难度：⭐⭐⭐

## 例程简介

本例程演示 ESP32 / ESP32-C3 / C5 / C6 / S3 / S31 / P4 通过小智服务进行语音对话。设备完成 Wi-Fi 配网和激活后，
使用 WakeNet 唤醒、上传 Opus 语音并播放回复；再次唤醒可打断回复。
配网、激活、连接和唤醒状态通过小智原版提示音反馈；在带 LCD 的板卡上显示状态、表情与对话文本（无屏板卡自动关闭 LCD 支持）。

### 典型场景

使用内部 RAM 的语音设备，通过麦克风和扬声器与小智交互。

### 运行机制

```mermaid
flowchart TD
    Boot[启动 / board manager] --> Prompt[仅播放器：Wi-Fi 配网 / 激活码播报]
    Prompt --> Release[释放启动播放器]
    Release --> Audio[创建一个 esp_lite_audio_service]
    Audio --> Capture[Capture + ai_audio WakeNet]
    Capture --> Worker[单个 codec task：Opus 编码 / 解码 / Board DAC]
    Worker <--> LLM[esp_llm_xiaozhi / media provider link]
    Local[本地 OGG/Opus 提示音] --> Worker
    LLM --> UI[LVGL：状态 / 表情符号 / 一句对话]
```

对话和本地 OGG 提示音共用 lite audio 的编解码 task，不创建 GMF pipeline。
提示音逐帧提取并复用 Opus 解码器，由共享 `codec_task` 直接解码并写入板载 DAC，不创建独立输出 task 或 simple player。
启动阶段只创建播放器，避免配网、激活 HTTP 请求和双向编解码同时分配内存。
固件升级使用 `esp_ota_service` 的 HTTP source 和 app target；实例仅在升级时创建，
先播放升级提示音并释放音频服务，结束后销毁 OTA 服务。成功后重启，下载失败则重建播放器继续启动；
若十分钟内未收到会话结束事件，则重启，避免释放仍在被下载任务访问的资源。

设备使用 `AUTO_STOP` 会话模式。播放回复时关闭上行，直到音频输出完成后重新发送开始聆听命令并恢复上传；
WakeNet 持续运行。
本例程没有 AEC，实际唤醒率和播放回声影响需要在目标板上验证。

### 资源

| 配置 | 本例程 |
|---|---:|
| 编码 / 解码共享 stack | 28672 B，例程使用 Opus complexity 0 |
| Capture stack | 4096 B，包含 ai_audio/WakeNet |
| LVGL stack | 7168 B |
| LCD 绘图缓冲 | 320 × 4 × 2 = 2560 B，其他 LVGL 内存另计 |
| 三条音频队列 | 各 2048 B |
| 解码缓冲上限 | 4096 B |
| LLM 下行缓存 | 4096 B |
| LLM 上行 task | 4096 B，内部 RAM |
| Agent 主控 task (`xz_agent`) | 8192 B，运行主事件循环、OTA 失败恢复及退出清理（`app_main` 启动后退出以释放原主栈） |

本例程在 `app_agent.c` 中将 `cfg.codec_task.stack_size` 设为 28672。组件默认栈仍是 32768，供其他格式使用。
共享编解码栈配置仅覆盖本例程的板级路径，自定义回调、重采样或其他设备驱动需重新验证。

### 文件结构

- `main/app_main.c`：平台初始化、scheduler 策略和回收。
- `main/app_network.c`：NVS Wi-Fi profiles、SoftAP HTTP 配网。
- `main/app_activation.c`：设备激活和数字播报。
- `main/app_ota.c`：通过 `esp_ota_service` 完成固件下载、进度显示和 pending image 确认。
- `main/app_agent.c`：lite audio 配置、媒体连接和串行会话控制。
- `main/app_priv.h`：应用内部头文件，状态通过 context 传递。
- `main/app_ui.c`：板载 LCD 上的状态、Font Awesome 表情和一句对话，外加 BOOT 按键。
- `prompts/`：直接复制小智中文和公共资源的 21 个 OGG/Opus 文件，无格式转换。
- `pytest_esp_llm_xiaozhi_lite.py`：启动检查，匹配 `Create 'ui': ready`。

## 环境配置

### 硬件要求

ESP32 / ESP32-C3 / C5 / C6 / S3 / S31 / P4（P4 需搭配 `esp_hosted` Wi-Fi 协处理器，默认 `esp32c6`）、至少 8 MB flash（ESP32-S31/ESP32-P4 需 16 MB flash）和 Wi-Fi。麦克风、扬声器、LCD 和按键由 `esp_board_manager` 所选板卡提供，程序使用板级设备，不写死 GPIO。
输入输出为 16 kHz PCM16。麦克风增益默认为 30 dB，可在 menuconfig 中修改（`sdkconfig.defaults.esp32s31` 默认为 40 dB）。

### 默认 IDF 分支

本例程要求 ESP-IDF >= 5.5.2，并使用 `esp_board_manager`。

### 软件要求

使用本仓库 `components/esp_llm_service`、`components/esp_llm_xiaozhi` 和
`components/esp_lite_audio_service`。LLM service 管理对话，Xiaozhi adapter 对接协议，
lite audio 提供 capture/player，通过现有 media provider/link 连接 LLM service。
本例程不修改原有 capture/player service 实现。

`main/idf_component.yml` 直接从组件仓库拉取 `espressif/esp_xiaozhi`（`^0.2.0`）和
`espressif/mcp-c-sdk`（`^2.2.0`）。

小智账号与设备激活流程沿用 `esp_xiaozhi`，OTA 地址在 `Xiaozhi Assistant` 配置菜单中设置。
MCP 引擎用于协议握手与本地设备控制，已注册 `self.get_device_status`、`self.audio_speaker.set_volume` 与
`self.upgrade_firmware`（开启 `CONFIG_XIAOZHI_LITE_OTA` 时）工具，未注册 camera 或视觉工具；初始音量在配置菜单设置。

## 编译和下载

在 ESP-IDF 目录初始化环境，再进入本例程：

```bash
cd adf_examples/ai_agent/esp_llm_xiaozhi_lite_app

idf.py set-target <target>
idf.py bmgr -b <board>
idf.py reconfigure
idf.py menuconfig
idf.py build
idf.py -p PORT flash monitor
```

先执行 `idf.py set-target`（例如 `esp32`、`esp32c3`、`esp32c5`、`esp32c6`、`esp32s3`、`esp32s31` 或 `esp32p4`），再执行 `idf.py bmgr` 和 `idf.py reconfigure`（切换板卡/芯片时确保已清理旧 `sdkconfig`），使 `board_manager.defaults` 与目标 defaults 完整生效。各芯片补充配置：
- `esp32`：[`sdkconfig.defaults.esp32`](sdkconfig.defaults.esp32)（240 MHz 主频及 IRAM/内部 RAM 优化，兼容有/无 PSRAM 板卡）。
- `esp32c3`：[`sdkconfig.defaults.esp32c3`](sdkconfig.defaults.esp32c3)（内部 RAM 的 Wi-Fi/TLS/栈优化；无 PSRAM）。
- `esp32s3`：[`sdkconfig.defaults.esp32s3`](sdkconfig.defaults.esp32s3)（240 MHz 主频、PSRAM BSS/TLS 分配及 WakeNet9 TTS 模型；PSRAM 模式与频率由所选板卡决定）。
- `esp32s31`：[`sdkconfig.defaults.esp32s31`](sdkconfig.defaults.esp32s31)（`partitions.s31.csv`、40 dB 麦克风增益、WakeNet9 TTS 模型）。
- `esp32p4`：[`sdkconfig.defaults.esp32p4`](sdkconfig.defaults.esp32p4)（[`partitions.p4.csv`](partitions.p4.csv)、`0xA000` 分区表偏移及 4 MB OTA 分区、PSRAM BSS/TLS 分配及 WakeNet9 TTS 模型；`esp_hosted`/`esp_wifi_remote` 协处理器默认 `esp32c6`，由板卡按需覆盖）。

已有 sdkconfig 时，在 `Serial flasher config` 确认 flash 容量；`board_manager.defaults` 与 `sdkconfig.defaults.<target>` 不会覆盖已存在的 `sdkconfig`。此外，`CONFIG_XIAOZHI_LITE_DISPLAY` 依赖 `ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT`，无屏板卡会自动关闭 LCD 显示路径。

menuconfig 项目：

- `Xiaozhi Lite application`：LCD 显示开关（`Show XiaoZhi emotions, status and dialogue on the board LCD`）、BOOT 按键、WakeNet 与唤醒词、输出音量、麦克风输入增益（`Microphone input gain (dB)`）、Wi-Fi SSID/密码、HTTP 配网、固件升级开关（`Install firmware offered by the activation server`）和运行时长。本例程使用单声道 ADC 布局，不含独立的 `Xiaozhi display` 菜单或麦克风声道选择项。
- `ESP Speech Recognition`：选择 WakeNet 模型（默认 `WakeNet9s`，`esp32s3`/`esp32s31`/`esp32p4` 默认 `WakeNet9 TTS`）；默认唤醒词“你好小智”，须与实际模型一致。
- `Xiaozhi Assistant`：激活服务地址（`Default OTA URL`）和协议参数；`Xiaozhi Assistant -> Store chat vision explain endpoints` 在 `sdkconfig.defaults` 中默认关闭，避免分配 chat vision 缓冲。
  UDP/MQTT 栈分别使用其现有配置项；更新已有 `sdkconfig` 时需同步 defaults。
- `Xiaozhi Lite application -> Install firmware offered by the activation server`：默认开启，设备会下载并安装激活服务器下发（或 MCP `self.upgrade_firmware` 触发）的固件。若所用服务器下发的是其他板卡或例程的固件，请在 menuconfig 中关闭此选项。该选项依赖 `mbedTLS -> TLS maximum incoming fragment length` 为 `16384` 并开启证书 bundle（已在 `sdkconfig.defaults` 中配置）。
  OTA service 的 HTTP source 没有 ESP HTTPS OTA 的分段请求配置，不能用旧的 partial download
  选项代替此接收上限。关闭后或未触发升级时，不创建 OTA 下载任务或缓冲。
- `ESP-Service: OTA Service -> Verification and rollback`：默认启用 service 的固件确认接口，
  实际回滚还需开启当前 IDF 对应的 bootloader rollback，并选择由应用确认。
  本地初始化（UI 与音频服务）通过后，在进入联网与激活流程前调用 `esp_ota_service_is_pending_verify()` /
  `esp_ota_service_confirm_update()` 确认新固件，避免配网或服务器异常期间重启触发回滚，再按需发起下一版升级。

`idf.py flash` 同时下载应用、model 分区和本地提示音分区。
分区包含两个 3 MiB OTA slot（ESP32-S31/ESP32-P4 为两个 4 MiB OTA slot）、1 MiB model 和 896 KiB 提示音 SPIFFS。
本例程所选 WakeNet 模型约 123 KiB；更换模型后须重新检查 model 分区容量。

## 如何使用例程

1. 首次启动且未配置 SSID 时，连接 `Xiaozhi-XXXX` 热点，浏览器打开 `http://192.168.4.1` 完成配网。
2. 按 LCD、串口和语音提示输入设备激活码；数字提示音逐个播报，首次连接小智后播放成功提示音。
3. 说“你好小智”，听到提示音后开始讲话。设备上传语音并播放服务器回复。
4. 回复播放过程中再次唤醒，设备取消当前回复并恢复聆听；LCD 跟随服务器更新表情与文本。
5. 单击 BOOT 开始对话或打断回复；聆听时单击结束会话。等待联网时单击进入配网。

提示音播放时独占输出并暂停上传。回调只投递控制消息，主任务执行网络会话及音频控制。
`RUN_SECONDS` 非零时，程序按 LLM stop、音频 stop、双向 unlink、destroy 的顺序退出。

### 交互反馈

| 状态 | 提示音 | 表情 / 图标 |
|---|---|---|
| 首次配网 / 请求配网 | `wificonfig.ogg` | `gear` |
| 激活 | `activation.ogg`、数字 | `link` |
| 首次连接成功 | `success.ogg` | `neutral` |
| 唤醒 / 开始对话 | `popup.ogg` | `neutral` |
| 对话回复 | 服务器 Opus | 服务器 emotion |
| 会话错误 / 断线 | `exclamation.ogg` | `cancel` / `cloud_off` |
| 固件升级 | `upgrade.ogg` | `download` |

提示音文件与当前 `xiaozhi-esp32` 中文资源逐字节一致。状态图标和服务器表情均通过 `app_ui.c` 中的 `emotion_glyph()` 映射为 `Font Awesome`（`font_awesome_30_4`）字形显示，不内置小智表情图片或动画 task，与新版小智 Material Symbols 的外观存在差异。
当前 SDK 尚未暴露服务器 alert，电量播报、camera、完整聊天布局及低功耗策略也未实现；
这些行为不能视为与小智全量对齐。相机和视频不在本例程范围内。

### 日志输出

```text
I (xxx) XZ_UI: Create 'ui': ready
I (xxx) XZ_NETWORK: Start 'network': connected
I (xxx) XZ_ACTIVATION: Activate 'device': <message>, code <code>
I (xxx) XZ_ACTIVATION: Create 'activation': ready
I (12893) XZ_AGENT: Start 'xiaozhi_lite': ready, heap=45480
```

`Activate 'device'` 用 info 级别打印激活码。`Create 'ui': ready` 表示屏幕已创建。`Start 'network': connected` 表示 STA 已联网。`Create 'activation': ready` 表示设备已激活。`Start 'xiaozhi_lite': ready` 表示主循环开始等待唤醒。唤醒和连接事件在 debug 级别。

## 故障排除

- **`override_path` 不存在或不是组件**：检查本仓库对应组件目录是否包含 `CMakeLists.txt` 和源码；
  不能将仅含旧 build 文件的目录作为组件。
- **编译提示缺少 board manager 设备头文件**：先 `idf.py bmgr -l` 检查环境，再用 `bmgr -x`
  清理生成状态，重新执行 `idf.py bmgr -b <board>`；不要手工添加板级 `REQUIRES` 或设备 Kconfig 开关。
- **没有声音或唤醒失败**：核对所选板卡的 ADC/DAC、输入声道和模型分区；本例程输入固定为 16 kHz PCM16。
- **`Validate feed frame size` 或 `Validate decoded PCM format`**：本例程限制 16 kHz mono Opus，
  更大的服务端帧需要同时调整 `APP_DECODE_BYTES`，不能只增加缓存。
- **内存不足**：检查日志中的 heap，以及网络/TLS 峰值。共享 stack 不能消除 codec 状态、WakeNet 模型和网络缓冲开销。

## 技术支持

- 论坛：[esp32.com](https://esp32.com/viewforum.php?f=20)
- 问题反馈：[GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
