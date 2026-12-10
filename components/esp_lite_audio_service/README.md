# ESP Lite Audio Service

- [中文](./README_CN.md)

Lightweight full-duplex audio capture and playback service for memory-constrained targets such as ESP32-C3/C5/C6, connecting to LLM conversation pipelines through `esp_media_service`.
It shares a single `codec_task` for **uplink encoding**, **downlink and prompt tone decoding**, and **resampling / channel conversion / software volume / DAC output**, while keeping board ADC reads, optional capture resampling, and WakeNet detection on `record_task` so microphone reads and wake-word inference never stall playback. Full-duplex runs with 2 worker tasks; playback-only uses `codec_task` alone.

## Architecture

```text
Board ADC ──▶ record_task (channel select / rate convert / WakeNet) ──▶ [PCM queue when encoded ──▶ codec_task] ──▶ record provider
                                                                                                       │
Downlink provider ──────────────────────┐                                                              │
                                        ├──▶ decode / resample / ch convert / volume ──▶ Board DAC
play_tone() synchronous local handoff ──┘
```

* `esp_lite_audio_service.c`: configuration validation, service lifecycle management, `codec_task` scheduling loop, `esp_media_service` bridging, and event dispatch
* `lite_audio_record.c`: board ADC capture and mic channel selection, optional capture rate conversion (`esp_ae_rate_cvt`) when hardware and record rates differ, optional `gmf_ai_audio` WakeNet, uplink encoding (`esp_audio_enc`), and record provider
* `lite_audio_playback.c`: downlink provider polling, `esp_lite_audio_service_play_tone()` local file parsing, shared decoding (`esp_audio_simple_dec`), channel/rate conversion, volume control, and board DAC output

## Quick Start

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

## Prompt Tones and Playback Control

* `esp_lite_audio_service_play_tone(svc, "/prompts/popup.ogg")` accepts an absolute path or `file://` URI and blocks synchronously until the tone is decoded and written to the DAC (concurrent callers are queued in arrival order, pausing downlink polling until all queued tones finish).
* `esp_lite_audio_service_enable_playback(svc, false)` cancels the active downlink frame immediately and drains queued downlink frames (without decoding or emitting `STREAM_FINISHED`), while leaving local prompt tones unaffected.

## Task Stack Reference

`ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT()` initializes `codec_task.stack_size` and `record_task.stack_size` to `0`, allowing `esp_lite_audio_service_create()` to auto-select stack sizes from the enabled codecs and WakeNet configuration. You may override them explicitly or set `is_ext = true` when PSRAM is available:

| Task | Auto Profile | Use Case | Measured Peak Reference |
|---|---|---|---|
| `codec_task` | `32768 B` | Opus encoding enabled | ~24–27.5 KiB (can be tuned down to `28672 B` in tight-RAM builds) |
| `codec_task` | `16384 B` | Non-Opus encoding, downlink decoding only, or prompt tones | OGG ~7.4 KiB, AAC ~3.3 KiB |
| `codec_task` | `4096 B` | PCM capture only (`playback.enable = false`) | < 2 KiB |
| `record_task` | `8192 B` | WakeNet enabled (`ESP_LITE_AUDIO_AFE_WAKEWORD`) | ~1.3–4 KiB (including board driver) |
| `record_task` | `4096 B` | Board ADC capture only | ~1–2 KiB |

> After switching codecs, frame durations, or board audio drivers, enable `DEBUG` logs to inspect the `min free stack` reported on task exit (or call `uxTaskGetStackHighWaterMark()`) and keep at least `4096 B` of headroom.
