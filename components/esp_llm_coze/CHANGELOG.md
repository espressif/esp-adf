# Changelog

## v1.0.0-beta2

### Changes

- Simplified adapter lifecycle/event handling and reused `esp_llm_service` helpers

## v1.0.0-beta1

### Bug Fixes

- Handle server barge-in (`conversation.chat.canceled` / `speech_started`), `WEBSOCKET_EVENT_CLOSED`/`FINISH`, and stop/destroy EOS flushing
- Synchronize `esp_coze` chat handle lifecycle and downlink TTS state across WebSocket, control, and cancel paths
- Fix Opus and G.711 downlink PTS calculation, stop/start teardown error handling, and WebSocket-task stop/destroy guards
- Validate credentials and config ranges at create, zeroize `access_token` on free, filter raw WS event floods, and align `esp_llm_service` dependency to `~1.0.0-beta1`

## v0.5.0~1

### Changes

- Added component registry tags

## v0.5.0

### Features

- Initial version of `esp_llm_coze`
