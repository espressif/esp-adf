# ESP Lite Audio Service

- [English](./README.md)

面向 ESP32-C3/C5/C6 等轻量芯片的双工音频采集与播放服务，通过 `esp_media_service` 接入 LLM 对话链路。
将**上行采集编码**、**下行和提示音解码**以及**重采样 / 声道转换 / 音量 / DAC 输出**放在同一个 `codec_task` 里；采集、可选采集重采样和 WakeNet 留在 `record_task`，避免读麦和唤醒检测堵住播放。全双工为 2 个任务；仅播放时只有 `codec_task`。

## 架构

```text
Board ADC ──▶ record_task (声道选择 / 重采样 / WakeNet) ──▶ [编码时经 PCM queue ──▶ codec_task] ──▶ record provider
                                                                                   │
下行 provider ──────────────────────────┐                                          │
                                        ├──▶ 解码 / 重采样 / 声道转换 / 音量 ──▶ Board DAC
play_tone() 同步交接本地文件 ────────────┘
```

* `esp_lite_audio_service.c`：配置校验、生命周期管理、`codec_task` 调度循环、`esp_media_service` 桥接与事件派发
* `lite_audio_record.c`：Board ADC 采集与声道布局、硬件与录音采样率不同时的单声道重采样（`esp_ae_rate_cvt`）、可选 `gmf_ai_audio` WakeNet、上行编码（`esp_audio_enc`）与 record provider
* `lite_audio_playback.c`：下行 provider 拉取、`esp_lite_audio_service_play_tone()` 本地文件解析、共享解码（`esp_audio_simple_dec`）、声道/重采样转换、音量与 Board DAC 输出

## 快速接入

```c
esp_lite_audio_service_cfg_t cfg = ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
cfg.record.audio_info.bitrate = 24000;
cfg.record.frame_ms = 60;
cfg.record.afe.mask = ESP_LITE_AUDIO_AFE_WAKEWORD;

esp_lite_audio_service_t *audio = NULL;
ESP_ERROR_CHECK(esp_lite_audio_service_create(&cfg, &audio));

ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(audio), ESP_LITE_AUDIO_STREAM_RECORD,
                                       llm, llm_uplink));
ESP_ERROR_CHECK(esp_media_service_link(llm, llm_downlink,
                                       ESP_SERVICE_BASE(audio), ESP_LITE_AUDIO_STREAM_PLAYBACK));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(audio)));
```

## 提示音与下行播放控制

* `esp_lite_audio_service_play_tone(svc, "/prompts/popup.ogg")` 接受绝对路径或 `file://` URI，同步阻塞直到提示音解码并写入 DAC 播放完毕（并发调用按到达顺序排队依次播放，期间暂停拉取下行流，全部播完后恢复）。
* `esp_lite_audio_service_enable_playback(svc, false)` 立即中断当前在途下行帧，并继续排空已入队的下行帧（不解码也不上报 `STREAM_FINISHED`）；不影响提示音播放。

## 任务栈配置参考

`ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT()` 默认将 `codec_task.stack_size` 与 `record_task.stack_size` 设为 `0`，创建服务时会按已启用的编解码与 WakeNet 自动选档；若需进一步压缩内存或有 PSRAM，可显式指定大小或设 `is_ext = true`：

| 任务 | 自动档位 | 适用场景 | 实测峰值参考 |
|---|---|---|---|
| `codec_task` | `32768 B` | 启用 Opus 编码 | ~24–27.5 KiB（极限场景可压到 `28672 B`） |
| `codec_task` | `16384 B` | 非 Opus 编码、仅下行解码或提示音 | OGG ~7.4 KiB，AAC ~3.3 KiB |
| `codec_task` | `4096 B` | 仅 PCM 录音（关闭播放） | < 2 KiB |
| `record_task` | `8192 B` | 启用 WakeNet (`ESP_LITE_AUDIO_AFE_WAKEWORD`) | ~1.3–4 KiB（含板级驱动） |
| `record_task` | `4096 B` | 仅板级 ADC 采集 | ~1–2 KiB |

> 切换编解码格式、帧长或板级驱动后，建议开启 `DEBUG` 日志观察任务退出时打印的 `min free stack`（或调用 `uxTaskGetStackHighWaterMark()`），确保保留至少 `4096 B` 余量。
