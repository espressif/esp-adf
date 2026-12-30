# Changelog

## v1.0.0-beta2

### Features

- Added `esp_capture_service_set_video_src_fixed_caps()` to configure raw video source format before pipeline negotiation
- Added `esp_capture_service_is_storage_slice()` to match a storage path and its numbered muxer slices

### Bug Fixes

- Assigned a 40 KB encoder task stack when software Opus encoding is active on ESP32-S3

## v1.0.0-beta1

### Bug Fixes

- Copy the last storage URL once. The heap copy is allocated outside the URL spinlock
- Prefix the public error macros so they no longer clash with other components
- Reject parent-directory segments in MCP storage paths, and only stat the last recorded URL
- Reject audio channel and bit-depth values that would be truncated into the stream format
- Return a sink error from a forever global-cache read once every track rejects it
- Return `ESP_ERR_INVALID_STATE` when a linked provider is used after its stream is cleared
- Allow setup to replace a capture that is in the error or paused state
- Replace the storage mutex with a spinlock, and mark the pointer URL getter unsafe
- Copy the manual storage URL under the URL spinlock before the muxer uses it

### Changes

- Preserve the instance on any base teardown failure for retry; free only after successful cleanup
- Accept esp_capture's already-stopped result so configured, never-started captures can be destroyed
- Retain failed user deinit callbacks and their contexts until cleanup succeeds

## v0.5.1~1

### Changes

- Updated depended components `esp_capture` to ~1.1

## v0.5.1

### Bug Fixes

- Fixed capture service failing to restart after stop when used through a linked media provider

## v0.5.0

### Features

- Initial version of `esp_capture_service`
- Media source service (`ESP_MEDIA_ROLE_SRC`) wrapping the `esp_capture` engine through `esp_media_service` / `esp_service`
- Declarative setup bundle for sources, streams, tracks, and muxers with atomic apply
- Multi-stream capture with independent codecs and run-state per stream
- Up to three tracks per stream: audio, video, and muxer
- Pull-based frame access and provider-based linking to other media services
- Lazy-binding storage muxer (MP4 / TS / FLV / WAV / CAF / OGG) with manual or auto record
- Runtime stream / track enable, one-shot capture, and escape hatches to native `esp_capture` / sink handles
- Optional shared video overlay and full-speed decode on the source path (when enabled in `esp_capture`)

