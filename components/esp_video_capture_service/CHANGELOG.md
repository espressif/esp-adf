# Changelog

## v1.0.0-beta4

### Features

- Added `video_only` to `esp_video_capture_service_cfg_t` to skip audio ADC discovery in camera-only sessions

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the service and the `video_capture` example

## v1.0.0-beta2

### Changes

- Add ESP32-P4 and ESP32-S31 support for the `video_capture` example

## v1.0.0-beta1

### Bug Fixes

- Release overlays only after the previous capture is torn down
- Keep a single-stream overlay on that stream's sink. Share one overlay only when more than one video stream is configured
- Reject a video track whose width, height, or fps is zero
- MCP `fb_num` describes a rebuild on the next apply. A video codec requires width, height, and fps of at least 1; audio-only streams may omit fps

### Changes

- Store template overlays on the video-capture instance, and copy `camera_type` so the caller can free it after apply
- Rebuild the default V4L2 source when `fb_num` changes. A caller-provided `video_src` is left unchanged
- `bitrate` has no upper limit. Zero selects the encoder auto bitrate. GOP is not a setup field; zero selects the esp_video_codec auto GOP of 2 seconds times fps

## v0.5.1

### Features

- Added `esp_video_capture_service_get_default_format()` to get default video format (width, height, fps etc) from video source

## v0.5.0

### Features

- Initial version of `esp_video_capture_service`
- Board-aware video (A/V) recorder built on `esp_capture_service`, discovering camera and audio devices through `esp_board_manager`
- V4L2 camera source with an attached audio capture context for A/V or AI audio on the same handle
- Up to two output streams with independent video / audio codecs, enable state, and muxers
- Optional source-side text overlay (camera type and / or date-time), including shared overlay for multi-stream capture
- Optional full-speed decode before re-encode on the source path (for compressed camera formats such as UVC MJPEG / H.264)
- Reuses `esp_capture_service` runtime features: multi-stream output, storage muxers, manual record, frame pull, one-shot, and service linking
- Optional MCP tool support for remote setup and control
- Example `video_capture` demonstrating video-only, A/V stream, storage, dual-stream, overlay, and AI audio cases
