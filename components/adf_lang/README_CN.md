# ADF 多语言绑定组件 (`adf_lang`)

- [![组件注册](https://components.espressif.com/components/espressif/adf_lang/badge.svg)](https://components.espressif.com/components/espressif/adf_lang)
- [English](./README.md)

`adf_lang` 基于统一的 C 运行时封装 ESP-ADF 媒体、网络、AI 与系统服务，同时提供三套开发接口：

- **ESP-IDF C 接口**（`include/adf_lang.h`）：覆盖音频/视频播放、采集录音、播放列表、摄像头预览、RTSP、RTMP、SIP、Wi-Fi、按键、OTA 与大模型语音/视觉会话。
- **Arduino C++ 头文件接口**（`arduino/ESPADF.h`、`arduino/AdfLang.h`）：提供 `ADF`、`ADFPlayer`、`ADFRecorder`、`ADFWifi`、`ADFRtsp`、`ADFRtmp`、`ADFSip`、`ADFAgent`、`ADFOta` 等纯头文件类，可用于 Arduino IDE 开发板包或 ESP-IDF Arduino 组件工程。
- **MicroPython 原生 C 模块**（`micropython/micropython.cmake`）：提供原生 `adf` 模块，支持 REPL 交互与软复位下的确定性硬件资源回收。

预编译 Arduino IDE 开发板包、MicroPython 刷机固件包以及成对的 `.ino` / `.py` 示例说明见 [`adf_examples/lang/README_CN.md`](../../adf_examples/lang/README_CN.md)。

## 接入 ESP-IDF 工程

在 `main/idf_component.yml` 中声明 `espressif/adf_lang` 与 `espressif/esp_board_manager`，通过 `esp-bmgr-assist` 选择目标开发板后直接编译（无需手动执行 `idf.py set-target`）：

```bash
idf.py add-dependency "espressif/adf_lang~1.0.0-beta1"
idf.py add-dependency "espressif/esp_board_manager~1.0.0-beta2"
pip install esp-bmgr-assist
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py build
```

也可以直接从组件内置示例创建独立工程：

```bash
idf.py create-project-from-example "espressif/adf_lang^1.0.0-beta1:first_tone"
```

## 快速上手（ESP-IDF C）

```c
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "adf_lang.h"

void app_main(void)
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.volume = 75;

    adf_lang_player_handle_t player = NULL;
    ESP_ERROR_CHECK(adf_lang_player_create(&cfg, &player));
    ESP_ERROR_CHECK(adf_lang_player_start(player));

    int16_t pcm[320];
    for (int n = 0; n < 50; n++) {
        for (int i = 0; i < 320; i++) {
            pcm[i] = (int16_t)(8000.0f * sinf(2.0f * 3.1415926f * 500.0f * (float)(n * 320 + i) / 16000.0f));
        }
        ESP_ERROR_CHECK(adf_lang_player_write_pcm(player, 0, pcm, sizeof(pcm), 16000, 1, 16));
    }
    vTaskDelay(pdMS_TO_TICKS(250));

    ESP_ERROR_CHECK(adf_lang_player_stop(player));
    ESP_ERROR_CHECK(adf_lang_player_destroy(player));
}
```

## Kconfig 配置项

位于 `Component config -> ADF Language Bindings`：

- `CONFIG_ADF_LANG_PLAYER` / `CONFIG_ADF_LANG_PLAYER_VIDEO`：音频播放与板载 LCD 视频渲染。
- `CONFIG_ADF_LANG_PLAYLIST`：目录扫描与 M3U/JSON 播放列表控制。
- `CONFIG_ADF_LANG_CAPTURE` / `CONFIG_ADF_LANG_CAPTURE_VIDEO`：麦克风采集录音、WakeNet/VAD 与摄像头采集。
- `CONFIG_ADF_LANG_RTSP`、`CONFIG_ADF_LANG_RTMP`、`CONFIG_ADF_LANG_SIP`：网络流媒体与 SIP 通话端点。
- `CONFIG_ADF_LANG_WIFI`、`CONFIG_ADF_LANG_BUTTON`、`CONFIG_ADF_LANG_OTA`：Wi-Fi 配置管理/网页配网、板载按键与双分区 OTA。
- `CONFIG_ADF_LANG_AGENT`：通义、小智、扣子语音/视觉会话（仅在开启时按需拉取 `esp_llm_*` 依赖）。
- `CONFIG_ADF_LANG_BT_AUDIO`：经典蓝牙 A2DP 音箱（支持 `esp32`、`esp32s31`）。

## 示例

- [`examples/first_tone`](./examples/first_tone): 最小 ESP-IDF C 示例，打印 `adf_lang_board_build_info()` 并在板载喇叭上播放 1 秒 500 Hz 正弦音。
- [`adf_examples/lang`](../../adf_examples/lang)：13 组成对的 Arduino（`.ino`）与 MicroPython（`.py`）示例，涵盖提示音、SD 卡音视频播放、播放列表、录音回放、网络电台、RTSP/RTMP 直播流、SIP 通话、唤醒词、摄像头预览与大模型对话。
