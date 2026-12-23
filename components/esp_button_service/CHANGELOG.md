# Changelog

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the service and `button_svc_example`

## v1.0.0-beta2

### Changes

- Add ESP32-P4 and ESP32-S31 support for `button_svc_example`, remove hardcoded `esp32s3` target, and add ESP32-P4 defaults

## v1.0.0-beta1

### Bug Fixes

- Release devices and callbacks when create fails, because `esp_service_init` does not call `on_deinit`
- Keep the running and low-power flags independent, so leaving low power does not publish while stopped or paused
- On destroy, hold the callback refcount, unregister `iot_button` callbacks, then wait for an in-flight callback to leave before freeing the context. Stop and pause still only suspend forwarding
- Drain an in-flight button callback with an atomic refcount, so stop does not depend on the `esp_timer` task
- Keep a button when at least one selected event registers; warn and skip the events that fail
- Reject an `event_mask` that selects no supported event
- Skip a button device that fails to initialize, and still start the buttons that succeeded

### Changes

- Preserve the instance on any base teardown failure for retry; free only after successful cleanup
- Document the button-callback context, the `LONG_PRESS_HOLD` rate, and that `BUTTON_MULTIPLE_CLICK` is unsupported
- Document that destroy unregisters `iot_button` callbacks and that this clears every callback of the same event

## v0.5.1

### Changes

- Remove unnecessary sdkconfig for board manager

## v0.5.0~1

### Changes

- Added Component Registry badge to README.md and README_CN.md

## v0.5.0

### Features

- Initial version of `esp_button_service`
- `esp_service_t` subclass that wraps `esp_board_manager` button devices
- Typed button-event forwarding (press, release, single-click, long-press, etc.) via the service event hub
- Per-service event hub subscription (`esp_service_event_subscribe`); per-button `iot_button` callbacks with automatic unregister on service deinit (stop only suspends forwarding)
