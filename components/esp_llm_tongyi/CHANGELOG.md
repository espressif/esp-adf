# Changelog

## v1.0.0-beta2

### Changes

- Simplified adapter, session, protocol, and transport handling and reused `esp_llm_service` helpers
- Removed `CONFIG_ESP_LLM_TONGYI_ENABLE` Kconfig option (component is always built when included in dependencies)
- Removed unused `ESP_LLM_TONGYI_VIDEO_UP_STREAM_CFG` / `ESP_LLM_TONGYI_DEFAULT_VIDEO_*` macros from `esp_llm_tongyi.h` and aligned `esp_llm_service` dependency to `~1.0.0-beta3`

## v1.0.0-beta1

### Bug Fixes

- Harden Tongyi session/transport lifecycle, control-thread teardown, and reconnect backoff/cancellation
- Support RFC 6455 multi-frame WebSocket fragmentation and interleaved control frames
- Fix Opus downlink PTS calculation, `cancel_response()` throttling/EOS handling, and `WEBSOCKET_EVENT_CLOSED` handling
- Zero API key buffers before free, advertise `ESP_LLM_CAP_TEXT_OUTPUT`, and align `esp_llm_service` dependency to `~1.0.0-beta1`

## v0.5.0~1

### Changes

- Added component registry tags

## v0.5.0

### Features

- Initial version of `esp_llm_tongyi`
