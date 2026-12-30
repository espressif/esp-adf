# Changelog

## v1.0.0-beta4

### Features

- Added `ESP_LLM_XIAOZHI_UPLINK_FRAME_SIZE_MS` (`60 ms`) in `esp_llm_xiaozhi_defaults.h`

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the `xiaozhi_voice_chat` example

## v1.0.0-beta2

### Changes

- Simplified adapter, audio, and event handling
- Accepted server-negotiated Opus downlink sample rates across 8–48 kHz and aligned `esp_llm_service` dependency to `~1.0.0-beta3`
- Add ESP32-S31 support for the `xiaozhi_voice_chat` example

## v1.0.0-beta1

### Features

- Initial `esp_llm_xiaozhi` adapter and `esp_llm_xiaozhi_agent_app` / `esp_llm_xiaozhi_lite_app` examples
