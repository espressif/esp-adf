# Changelog

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the `extractor_service` example

## v1.0.0-beta2

### Changes

- Retry Wi-Fi connection in `extractor_service` example, add `sdkconfig.ci`, and add ESP32-P4 and ESP32-S31 example support

## v1.0.0-beta1

### Bugfix

- A seek that loses the race with worker exit no longer aborts frames already extracted
- That seek fails its queued command before releasing its claim, so stop cannot free the queue under it
- Stop and seek share a lock around clearing the track abort, so stop's abort is not cleared after it was requested. The lock is not held across `write_abort`, which waits for unread frames
- Stop does not wait for an in-flight seek before `esp_extractor_close()`. Close aborts the input, and waiting would stall on unread output
- Auto loop seeks back to 0 without marking track frames EOS. A seek already queued at EOS runs before any track EOS
- Seek aborts extracted frames before the seek command is queued, so the worker cannot clear that abort early and leave the new position aborted

### Changes

- Preserve callback-shared IO until event draining completes and free the example handle only after successful deinitialization
- Update example cleanup to retain failed teardown handles for retry

## v0.5.0~1

### Changes

- Updated depended components `gmf_io` to ~1.1

## v0.5.0

### Features

- Initial version of `esp_extractor_service`
  - High-level media source that demuxes local files, HTTP(S)/HLS, or in-memory buffers into elementary audio/video frames
  - Link to any media sink (`esp_media_service_link`) or pull frames through `get_provider`
  - Optional file IO, HTTP IO, HLS, and MCP tools
  - Example `extractor_service` with board-manager SD setup, console cases, and UART MCP checks
