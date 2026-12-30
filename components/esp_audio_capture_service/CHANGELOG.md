# Changelog

## v1.0.0-beta4

### Bug Fixes

- Discover microphone channel layout via `esp_gmf_ai_audio_get_input_format()` and TDM slot count on I2S TDM boards, and preserve AI audio source startup state cleanly

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the service and the `audio_capture` example

## v1.0.0-beta2

### Bug Fixes

- Hold the DOA input until `esp_gmf_cache` has consumed it. Return truncate while that payload is still referenced so the jobs before DOA do not overwrite it, and release it only when the cache asks for the next chunk
- Add `afe.afe_type` so the compact AFE stays speech recognition unless the caller selects voice communication or full duplex. On a VC or FD AFE, an SR low-cost or high-performance AEC mode is promoted to the matching VoIP or FD mode. Raise the AFE feed and fetch task stacks to 8 KB for VC and FD AFE types and VoIP/FD AEC modes
- Remove redundant AFE suspend before `esp_gmf_pipeline_stop()` and stabilize AI capture unit test task cleanup and read pacing

## v1.0.0-beta1

### Bug Fixes

- Copy the last storage URL before the example checks or plays the file
- Apply ALC gain through the element that publishes the ALC capability, so a caller-owned pool can use its own tag
- Report the ADC sample rate from negotiate when no AI feature is enabled, because that path does not resample

### Changes

- Select the codec or AI source in `apply_setup`. Call `apply_setup` again after changing the feature mask
- Stamp PCM presentation time at the start of the delivered frame

## v0.5.1

### Features

- Added `esp_capture_service_ai_audio_src_trigger_wakeup()`, `trigger_sleep()`, and `keep_awake()` for button and hold-to-talk control of the compact AFE wakeup state

### Breaking Changes

- `esp_capture_service_ai_audio_src_wn_cb_t` now reports wakeup start (`state=1`) and end (`state=0`) plus the wake-word index

## v0.5.0~1

### Changes

- Updated depended components `gmf_ai_audio` to ~1.1, `esp-sr` to ~2.5, and the test app dependency `esp_audio_codec` to ~2.6

## v0.5.0

### Features

- Initial version of `esp_audio_capture_service`
- Board-aware audio recorder built on `esp_capture_service`, discovering the audio ADC through `esp_board_manager`
- Automatic selection of codec-device source or AI audio front-end source when AI features are requested
- Up to two output streams with independent codecs, enable state, and muxers
- Fixed source sample-rate pinning for deterministic multi-stream negotiation
- Reuses `esp_capture_service` runtime features: multi-stream output, storage muxers, manual record, frame pull, and service linking
- Optional AI front-end features: AEC, NS, VAD, WakeNet, DOA, plus callbacks and PCM dump
- Optional MCP tool support for remote setup and control
- Example `audio_record` demonstrating streaming, storage, dual-stream, and AI audio cases
