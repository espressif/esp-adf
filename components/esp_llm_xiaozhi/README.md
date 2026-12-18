# ESP LLM Xiaozhi

- [中文](./README_CN.md)

Xiaozhi protocol adapter for [esp_llm_service](../esp_llm_service), connecting ESP-ADF applications to the [Xiaozhi AI](https://xiaozhi.me) ecosystem ([78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)). It wraps [espressif/esp_xiaozhi](https://components.espressif.com/components/espressif/esp_xiaozhi) in C and maps transport events, 16 kHz mono Opus uplink/downlink streams, wake-word voice sessions, and `EMOJI` / `SYSTEM_CMD` raw events.

## Difference from Official `xiaozhi-esp32`

| Aspect | Official [`xiaozhi-esp32`](https://github.com/78/xiaozhi-esp32) | ESP-ADF `esp_llm_xiaozhi` |
| --- | --- | --- |
| Language & architecture | Standalone C++ monolithic firmware integrating board HAL, audio pipeline, UI, Wi-Fi, OTA, and MCP | C adapter component plugged into `esp_llm_service`, decoupling protocol transport from media, networking, and UI |
| Audio capture & playback | Built-in C++ `AudioService` / `AudioCodec` | Handled by modular ESP-ADF media services (`esp_audio_capture_service` / `esp_audio_player_service` or `esp_lite_audio_service`) linked through `esp_media_service` |
| Protocol & transport | C++ `MqttProtocol` / `WebsocketProtocol` | Delegated to C component `espressif/esp_xiaozhi` (MQTT+UDP or WebSocket, MCP transport) |
| Provisioning, OTA, activation & UI | Integrated into the firmware state machine | Owned by the application or companion ESP-ADF services (`esp_wifi_service`, `esp_ota_service`, `esp_lvgl_adapter`, `mcp-c-sdk`) |
| Board support | Per-board C++ board subclasses | Standardized `esp_board_manager` device definitions |

## Notes

- The application owns the `esp_mcp_t` engine and may restart the LLM service without recreating its MCP tools.
- Only one active `esp_llm_xiaozhi` instance is supported because `espressif/esp_xiaozhi` transport events do not identify their originating chat handle.
- `ESP_LLM_EVENT_MEDIA_READY` is emitted after the audio channel opens (negotiated 8–48 kHz mono Opus) **and** the listen request succeeds.
- Downlink PTS uses monotonic packet arrival time for media ordering rather than Opus decode duration.

## Examples

- Minimal voice chat: [xiaozhi_voice_chat](./examples/xiaozhi_voice_chat)
- Full-featured agent (ESP32-S3, AFE AEC/VAD/WakeNet, EFC emotions, camera vision, OTA): [esp_llm_xiaozhi_agent_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_agent_app)
- Lightweight internal-RAM agent (ESP32/C3/C5/C6/S3/S31/P4 via `esp_lite_audio_service`): [esp_llm_xiaozhi_lite_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_lite_app)
