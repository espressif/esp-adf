# ESP LLM Xiaozhi

- [English](./README.md)

面向 [esp_llm_service](../esp_llm_service) 的小智（[xiaozhi.me](https://xiaozhi.me) / [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)）协议适配器。基于 C 语言封装 [espressif/esp_xiaozhi](https://components.espressif.com/components/espressif/esp_xiaozhi)，负责把小智协议事件、16 kHz 单声道 Opus 上下行音频流、唤醒语音会话控制以及 `EMOJI` / `SYSTEM_CMD` 原始事件接入 `esp_llm_service`。

## 与官方 `xiaozhi-esp32` 的差异

| 维度 | 官方 [`xiaozhi-esp32`](https://github.com/78/xiaozhi-esp32) | ESP-ADF `esp_llm_xiaozhi` |
| --- | --- | --- |
| 语言与架构 | 独立的 C++ 单体固件，将板级 HAL、音频链路、UI、Wi-Fi、OTA 和 MCP 集成在同一个应用里 | 作为 `esp_llm_service` 的 C 语言后端适配器组件，将小智协议与媒体、网络、UI 解耦 |
| 音频采集与播放 | 内置 C++ `AudioService` / `AudioCodec` | 交给可插拔的 ESP-ADF 媒体服务（`esp_audio_capture_service` / `esp_audio_player_service` 或 `esp_lite_audio_service`），通过 `esp_media_service` 连接 |
| 协议与传输 | C++ `MqttProtocol` / `WebsocketProtocol` | 由 C 组件 `espressif/esp_xiaozhi` 实现（MQTT+UDP 或 WebSocket，以及 MCP 通道） |
| 配网、OTA、激活与界面 | 耦合在固件状态机中 | 由应用层或对应 ESP-ADF 服务组合实现（`esp_wifi_service`、`esp_ota_service`、`esp_lvgl_adapter`、`mcp-c-sdk`） |
| 板级适配 | 按开发板编写 C++ Board 子类 | 统一通过 `esp_board_manager` 描述外设 |

## 使用说明

- `esp_mcp_t` 由应用创建和持有，可在不重建 MCP 工具的情况下重启 LLM 服务。
- 因为 `espressif/esp_xiaozhi` 的传输事件不携带 chat 句柄，同一时刻仅支持一个活跃的 `esp_llm_xiaozhi` 实例。
- `ESP_LLM_EVENT_MEDIA_READY` 在音频通道打开（并核对协商为 8–48 kHz 单声道 Opus）**且**开始聆听请求成功后上报。
- 下行 PTS 使用包到达时的单调时间，用于媒体队列排序，并非 Opus 解码时长测量值。

## 示例工程

- 基础语音对话示例：[xiaozhi_voice_chat](./examples/xiaozhi_voice_chat)
- 完整智能体示例（ESP32-S3，支持 AFE AEC/VAD/WakeNet、EFC 表情动画、摄像头识图与 OTA）：[esp_llm_xiaozhi_agent_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_agent_app)
- 轻量级内部 RAM 示例（ESP32/C3/C5/C6/S3/S31/P4，基于 `esp_lite_audio_service`）：[esp_llm_xiaozhi_lite_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_lite_app)
