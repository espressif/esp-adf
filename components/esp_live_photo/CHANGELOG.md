# Changelog

## v1.0.1

### Bug Fixes

- Claim JPEG inputs during automatic extractor probing only when `MotionPhoto` or `MicroVideo` markers are present so plain JPEG/MJPEG streams are not intercepted

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the `live_photo_capture` example

## v1.0.0-beta2

### Bug Fixes

- Use 16 KB stdio buffering and reserve-write chunks in the live photo muxer
- Flush the 16 KB stdio buffer before `fclose` in the default writer so picolibc close write failures are not ignored
- Cache the first video frame unconditionally as cover fallback and anchor capture duration after file open

### Changes

- Add ESP32-S31 support and ESP32-S3/S31 configurations for `live_photo_capture` example

## v1.0.0-beta1

### Changes

- Keep the parsed cover JPEG in the output pool and return that buffer directly.
  Release it on the next frame read or on close when the caller has not taken it

### Bug Fixes

- Free the previous best-frame buffer before allocating a larger one, and copy a frame only when it is selected
- Clear the saved cover metadata when the new buffer cannot be allocated, so a later frame can still be chosen
- Link the whole test app so the unit tests are not dropped, and require the pytest run to execute at least one test
- Set the audio input gain after the ADC is ready. The default gain is too low for the live photo voice track

### Tests

- Check the stored cover JPEG CRC, and each video frame CRC and PTS, in the RAM-file unit test

## v1.0.0~1

### Docs

- Updated example README files to use the latest ESP Board Manager board selection commands and board names

## v1.0.0

### Features

- Initial version of `esp_live_photo`
