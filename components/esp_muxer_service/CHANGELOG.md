# Changelog

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the `muxer_service` example

## v1.0.0-beta2

### Changes

- Add ESP32-P4 and ESP32-S31 support, custom partition table, and 4 MB flash config for `muxer_service` example

## v1.0.0-beta1

### Bugfix

- Rejected non-integer MCP numeric fields
- Logged a streaming reader that stays busy past 3 seconds and kept waiting for release
- Close still flushes the streaming tail after the worker exits, and a full queue drops that tail instead of failing the file close
- One unsupported track is skipped so the other tracks are still added and muxed

### Changes

- Required `esp_muxer` `>=1.2.2`, where audio `sample_rate` is `uint32_t`
- Documented `set_storage_url()`, the 5-minute slice default, and that streams are added only before the first packet
- Free the service only after `esp_media_service_deinit()` returns `ESP_OK`
- Added storage and streaming unit tests

### Breaking changes

- `STREAMING_ONLY` and `BOTH` accept only TS and FLV
- A stream can be added after start only before the first packet. Later tracks are not added, and their frames are not written. Stream update and remove are not applied

## v0.5.0~1

### Changes

- Updated depended components `gmf_core` to ~1.1

## v0.5.0

### Features

- Initial version of `esp_muxer_service`
  - High-level media sink that muxes linked elementary audio/video frames into a container
  - Storage-only, streaming-only, or both output modes (TS / MP4 / FLV / WAV / CAF / OGG / AVI)
  - Link from any media source (`esp_media_service_link`); optional MCP tools
  - Example `muxer_service` with dummy AAC / H264+AAC cases, board-manager SD setup, and UART MCP checks
