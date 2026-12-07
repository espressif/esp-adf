# Changelog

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
