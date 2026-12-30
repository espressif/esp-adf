# ADF Language Bindings (`adf_lang`)

- [![Component Registry](https://components.espressif.com/components/espressif/adf_lang/badge.svg)](https://components.espressif.com/components/espressif/adf_lang)
- [中文版](./README_CN.md)

`adf_lang` exposes ESP-ADF media, network, AI, and platform services through three interfaces backed by one C runtime:

- **ESP-IDF C API** (`include/adf_lang.h`): handle-based functions for playback, capture, playlists, camera preview, RTSP, RTMP, SIP, Wi-Fi, buttons, OTA, and LLM voice/vision sessions.
- **Arduino C++ headers** (`arduino/ESPADF.h`, `arduino/AdfLang.h`): header-only classes (`ADF`, `ADFPlayer`, `ADFRecorder`, `ADFWifi`, `ADFRtsp`, `ADFRtmp`, `ADFSip`, `ADFAgent`, `ADFOta`) usable in Arduino IDE board packages or Arduino-as-an-ESP-IDF-component projects.
- **MicroPython user C module** (`micropython/micropython.cmake`): native `adf` module with deterministic resource release across REPL sessions and soft resets.

For prebuilt Arduino IDE packages, MicroPython firmware archives, and paired `.ino` / `.py` examples, see [`adf_examples/lang/README.md`](../../adf_examples/lang/README.md).

## Add to an ESP-IDF Project

Declare `espressif/adf_lang` and `espressif/esp_board_manager` in `main/idf_component.yml`, select a target board with `esp-bmgr-assist`, and build without running `idf.py set-target` manually:

```bash
idf.py add-dependency "espressif/adf_lang~1.0.0-beta1"
idf.py add-dependency "espressif/esp_board_manager~1.0.0-beta2"
pip install esp-bmgr-assist
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py build
```

Or create a standalone project directly from the bundled example:

```bash
idf.py create-project-from-example "espressif/adf_lang^1.0.0-beta1:first_tone"
```

## Quick Start (ESP-IDF C)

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

## Kconfig Options

Under `Component config -> ADF Language Bindings`:

- `CONFIG_ADF_LANG_PLAYER` / `CONFIG_ADF_LANG_PLAYER_VIDEO`: audio playback and LCD video output.
- `CONFIG_ADF_LANG_PLAYLIST`: folder scanning and M3U/JSON playlist navigation.
- `CONFIG_ADF_LANG_CAPTURE` / `CONFIG_ADF_LANG_CAPTURE_VIDEO`: microphone recording, WakeNet/VAD, and camera capture.
- `CONFIG_ADF_LANG_RTSP`, `CONFIG_ADF_LANG_RTMP`, `CONFIG_ADF_LANG_SIP`: network streaming and VoIP endpoints.
- `CONFIG_ADF_LANG_WIFI`, `CONFIG_ADF_LANG_BUTTON`, `CONFIG_ADF_LANG_OTA`: Wi-Fi profiles/provisioning, board buttons, and dual-slot OTA.
- `CONFIG_ADF_LANG_AGENT`: Tongyi, Xiaozhi, and Coze voice/vision sessions (pulls `esp_llm_*` dependencies only when enabled).
- `CONFIG_ADF_LANG_BT_AUDIO`: Classic Bluetooth A2DP sink on supported targets (`esp32`, `esp32s31`).

## Examples

- [`examples/first_tone`](./examples/first_tone): minimal ESP-IDF C application that queries `adf_lang_board_build_info()` and plays a 500 Hz sine wave on the board speaker.
- [`adf_examples/lang`](../../adf_examples/lang): 13 paired Arduino (`.ino`) and MicroPython (`.py`) examples covering tone playback, SD audio/MP4, playlists, recording, Internet radio, RTSP/RTMP live A/V, SIP calls, wake words, camera preview, and LLM agents.
