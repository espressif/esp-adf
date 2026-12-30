# ADF Arduino 开发板包

先运行 BoardInfo 和 FirstTone，无需 SD 卡。打开示例所在目录，向上三级进入 `ESPADF/extras/`，可找到中英文指南、局域网供流工具和 `examples.json`。打包时按共享清单检查 13 组双语言示例。打包时在输出目录同时生成 `esp-adf-samples.zip`，含示例、校验表和主机端 Python 类型提示。

素材仅在本地使用。将三个示例文件放入 `adf_examples/lang/sdcard/` 后，给 `package_boards.py` 加上 `--export-sdcard` 可单独复制到输出目录的 `sdcard/` 下。压缩包不包含这些文件。CI 将用于调试的引导程序 ELF 保存在原生构建产物中。

本目录生成可通过 Arduino IDE 开发板管理器安装的软件包，包含 ADF/GMF 原生后端及每块板的 ESP Board Manager 配置。IDE 分别编译各个草图。目前提供 ESP32-S3 Korvo-2 V3、ESP32-S31 Korvo-1 和 ESP32-P4X Function EV (rev 3.1+) 三个配置，均要求 16 MB Flash 和 PSRAM。

## Arduino IDE 使用

1. 将 `https://github.com/espressif/esp-adf/releases/download/arduino-latest/package_esp_adf_index.json`（国内工具链镜像用 `package_esp_adf_index_cn.json`，本地调试用生成的 `package_esp_adf_index.json` 地址）加入 **首选项 > 附加开发板管理器网址**。
2. 在开发板管理器中安装 **ESP-ADF Arduino**。
3. 选择 **ESP32-S3 Korvo-2 V3 (ADF)**、**ESP32-S31 Korvo-1 (ADF)** 或 **ESP32-P4X Function EV (rev 3.1+) (ADF)** 及对应串口。
4. 从 **文件 > 示例 > ESPADF** 打开示例，分别验证、上传。

建议先[按任务选择示例并准备 SD 素材](../../adf_examples/lang/README_CN.md)。

入门示例 `WakeWord` 等待真实 WakeNet 事件。板包附带“Hi, 乐鑫” WakeNet 模型，上传时自动写入 512 KiB `model` 分区。真实口令的识别率需要实测。

将本地 `sdcard/` 中的 `tone.wav`、`vad_trigger.mp3` 和 `clip.mp4` 复制到卡根目录。录音会覆盖 `adf_demo.wav` 或 `adf_wake.wav`，请先备份同名文件。串口监视器设为 115200。

安装已构建软件包的用户无需配置 ESP-IDF 或执行 `idf.py bmgr`。使用回环地址生成的软件包是本地开发产物，尚未作为社区正式版本发布。

## 维护者构建

只更新示例、指南、类型提示时，可在仓库根目录运行 `python3 tools/arduino/package_samples.py --output build/samples`，无需 ESP-IDF。生成板包时也会生成这份独立包。

S3 和 S31 使用 OpenH264 软件编码。采集服务默认为视频编码线程分配至少 40 KiB 栈，沿用原生视频采集示例的预算。若在应用中替换全局调度回调，需保留这一配置。

需要 ESP-IDF v6.1.1、Arduino-ESP32 4.0.0 源码发行包，以及 SDK 环境中的 Board Manager Python 助手。编译器和烧录工具元数据固定到实测使用的官方 ESP32 中国镜像索引。

```sh
export IDF_PATH=/path/to/esp-idf-v6.1.1
. "$IDF_PATH/export.sh"
export IDF_CCACHE_ENABLE=1

python tools/arduino/build_sdk.py \
  --arduino-core /path/to/arduino-esp32-4.0.0 \
  --work /tmp/adf-sdk-build \
  --sdk /tmp/adf-sdk

python tools/arduino/package_boards.py \
  --arduino-core /path/to/arduino-esp32-4.0.0 \
  --sdk /tmp/adf-sdk \
  --esp32-index /path/to/package_esp32_index_cn.json \
  --output /tmp/adf-board-dist \
  --base-url http://127.0.0.1:18189 \
  --version 0.1.0-dev

python -m http.server 18189 --bind 127.0.0.1 --directory /tmp/adf-board-dist
```

SDK 仅预编译原生组件，并导入上游 Arduino Kconfig。IDE 正常编译上游 Arduino core 和每个用户草图。软件包同时提供公开 C 头文件、C++ 封装和示例清单。

导出器保留原生静态库文件名，保证 ESP-IDF 链接片段能够正确放置 IRAM/DRAM；同名库通过子目录区分。头文件和静态库引用可随安装目录迁移，编译参数文件不允许残留构建主机绝对路径。

分区表位于 `0x10000`，factory 应用从 `0x20000` 开始，容量为 `0x760000` 字节。WakeNet 模型位于 `0x780000`，容量为 512 KiB。常规上传和合并镜像均止于 MicroPython 文件系统起点 `0x800000` 之前。构建钩子检查 SDK 分区表、镜像范围及模型 SHA-256，Linux 主机需安装 `python3`。

切换语言前先备份脚本与设置。整片擦除、旧版 SDK 和补齐到 16 MB 的镜像都可能覆盖文件。两种布局的 NVS 地址不同，设置可能丢失。BoardInfo 分别显示 OTA 是否编入和分区是否支持升级。默认单应用布局请用 USB 更新。

ESP-IDF v6.1.1 的 P4 配置包含版本限定的启动兼容代码，将 L1 D-cache 仲裁设为芯片团队建议的复位默认值，避免双核启动阶段的偶发总线超时。参见 [IDFGH-18624](https://github.com/espressif/esp-idf/issues/19369)。升级到包含上游修复的 SDK 时应移除此兼容代码并复测。

## 新板型与验证

在 [`tools/adf_lang/boards.json`](../adf_lang/boards.json) 增加板型元数据，用 `build_sdk.py --board BOARD_ID` 构建对应原生 SDK，再纳入软件包。S3 的 `arduino.arch` 填 `xtensa`，P4 和 S31 填 `riscv32`。板包只依赖所选板型需要的编译器。导出器会校验生成代码中的 Board Manager 板名与 SDK 配置名一致。每个配置包含 SDK 设置及生成的设备、外设表；仅选择芯片型号无法替代这些板级设置。

变更 ESP-IDF、原生配置、Flash 布局或组件 ABI 后需要重建对应 SDK。默认使用单 factory 应用分区。16 MB Flash 可选双分区。在空构建目录运行 Arduino 或 MicroPython 构建脚本前设置 `ADF_LANG_OTA_LAYOUT=dual`，先备份文件和设置，再通过 USB 烧录全部镜像。两个应用分区各 7 MiB，WakeNet 位于 `0xe20000`，文件系统从 `0xea0000` 开始，容量 1.375 MiB。升级前用 `AdfOta::available()` 或 `adf.Ota.available()` 检查支持情况，只使用同板型、同布局构建的应用。

CI 的 `adf_lang_arduino_board_package` 按板型分别构建 SDK、打包、通过 Arduino CLI 安装并编译安装目录的各个示例。CI 编译不替代实板验收。


运行 `python3 tools/adf_lang/boards.py` 查看支持清单。只给带 `arduino` 配置的板型生成 Arduino 板包。MicroPython 同一芯片有多种配置时，显式指定 `ADF_LANG_MP_BOARD`。新增板型的总线和外设仍由 Board Manager 定义。
