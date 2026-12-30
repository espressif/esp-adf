# Changelog

## v1.0.0-beta4

### Features

- Added paired Arduino and MicroPython examples under `lang/` (`basic`, `audio`, `video`, `network`, and `ai`)

### Changes

- Configure microphone gain via `esp_lite_audio_record_cfg_t::mic_gain_db` and `ESP_LLM_XIAOZHI_UPLINK_FRAME_SIZE_MS` in `esp_llm_xiaozhi_lite_app`

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in examples that use Board Manager
- Remove the redundant direct dependency on `esp_boards` from `esp_llm_xiaozhi_agent_app`
- Rename the `av_record_live_display` overlay to `esp32_p4x_function_ev_board` and update the board selection commands in both READMEs

## v1.0.0-beta2

### Bug Fixes

- Support SC101IOT camera on ESP32-S31 in `av_record_live_display` by probing `MJPEG` capability before calling `set_fixed_caps()`, closing the video source after probing, and falling back to auto-negotiation when `MJPEG` is not advertised

### Changes

- Simplified the six `ai_agent` LLM examples (`esp_llm_baidu_agent_app`, `esp_llm_coze_agent_app`, `esp_llm_volc_agent_app`, `esp_llm_tongyi_agent_app`, `esp_llm_xiaozhi_agent_app`, and `esp_llm_xiaozhi_lite_app`), split Tongyi vision into `tongyi_vision`, and hardened media/network teardown
- Add ESP32-P4 and ESP32-S31 support and board configurations across `ai_agent`, `checks`, `player`, `protocols`, `recorder`, `services_hub`, `system`, and `vision` examples
- Add Wi-Fi connection retries in `esp_llm_baidu_agent_app`, `esp_llm_coze_agent_app`, `esp_llm_tongyi_agent_app`, and `esp_llm_volc_agent_app`
- Use RAM Wi-Fi storage, enlarge the NVS partition, and add ESP32-P4 hosted Wi-Fi dependencies in `services_hub`
- Enlarge `play_music_control` `factory` partition to `0x2C0000` and update example pytest configurations

## v1.0.0-beta1

### Features

- Added `vision/led_vision` for camera color sampling and WS2811 ambient lighting, with browser calibration and parameter controls on ESP32-S3 and ESP32-S31
- Added `esp_llm_xiaozhi_agent_app` for Xiaozhi voice conversation via `esp_llm_xiaozhi`
- Added `esp_llm_xiaozhi_lite_app` for Xiaozhi voice conversation via `esp_lite_audio_service`

## v0.2.8~2

### Bug Fixes

- Pinned `av_record_live_display` dependency ranges and dropped the direct `esp_video` dependency so `esp_capture` 1.1 selects `esp_video` 2.5

## v0.2.8~1

### Bug Fixes

- Added Wi-Fi connection retry loop in `system/audio_power_save` to recover from transient `esp_wifi_service_request_connect()` failures

## v0.2.8

### Features

- Added `esp_llm_baidu_agent_app` example for Baidu RTC agent voice dialog via `esp_llm_baidu` and `esp_llm_service`
- Added `esp_llm_coze_agent_app` example for Coze WebSocket duplex voice chat via `esp_llm_coze`
- Added `esp_llm_volc_agent_app` example for Volcengine conversational AI voice chat via `esp_llm_volc`
- Added `esp_llm_tongyi_agent_app` example for Tongyi (DashScope) WebSocket voice chat with optional vision via `esp_llm_tongyi`

## v0.2.7~1

### Changes

- Updated depended components `esp_audio_codec` to ~2.6

## v0.2.7

### Features

- Added `protocols/sip_cli`, a full-duplex SIP endpoint with PBX registration,
  P2P calling, audio/video media, DTMF, SIP MESSAGE and SRTP controls

## v0.2.6

### Features

- Added a basic `protocols/rtsp_push` example that publishes camera and microphone media to a configurable RTSP server
- Added `protocols/rtsp_cli` example covering the RTSP server, client push, and client play roles in one firmware, with runtime role switching from the CLI
- Added `protocols/rtmp_cli` example covering the RTMP publisher, player and relay server roles in one firmware, with runtime role switching from the CLI and combined local-live and on-board loopback modes

## v0.2.5~1

### Bug Fixes

- Fixed `services_hub` to depend on local ADF services via `override_path` instead of the whole `components/` tree

## v0.2.5

### Features

- Updated `music_player` example with a dark touch UI, playlist dialog, playback progress, and multi-board display scaling

## v0.2.4

### Docs

- Updated example README files to use the latest ESP Board Manager board selection commands and board names

### Features

- Added interactive tap-to-record UI with live timer and FPS overlay to `av_record_live_display` example

## v0.2.3

- Fixed build error on CI for IDFv6

## v0.2.2

### Features

- Updated `esp_audio_analyzer_app` example with debug script and support for IDF v6

## v0.2.1

### Features

- Added `av_record_live_display` example for recording audio and video to file with live display
- Added `play_music_control` example with CLI multi-source playback (SD card, HTTP/HTTPS, LittleFS)
- Added `audio_power_save` example for idle low power with MQTT keepalive and UART/MQTT/GPIO/timer wakeup prompts
- Added `music_player` example demonstrating SD card music playback with LVGL music demo UI

## v0.2.0

### Features

- Added `services_hub` example demonstrating multi-service orchestration (Wi-Fi, OTA, CLI, button) via `adf_event_hub` and `esp_service_manager`, with optional MCP integration

## v0.1.0

### Features

- Initial version of `adf_examples`
