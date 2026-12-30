# Changelog

## v1.0.0-beta3

### Bug Fixes

- Normalize length-prefixed AVCC packets to Annex B, buffer standalone SPS/PPS until the next IDR frame, and reject late source callbacks while stopping

## v1.0.0-beta2

### Changes

- Retry Wi-Fi connection in `rtmp_service` example, add `sdkconfig.ci`, and add ESP32-P4 and ESP32-S31 example support

## v1.0.0-beta1

### Bug Fixes

- Fail sink start with `ESP_ERR_INVALID_STATE` when no provider is linked
- Validate `rtmp://` and `rtmps://` URLs before they are stored
- Treat a missing scheduler thread entry as silent and fall back to defaults. Warn only for other scheduler errors

### Changes

- Free example service handles only after successful media deinitialization
- Update example cleanup to retain failed teardown handles for retry
- Add `src.trust_key_frame` so key frames come from the source flag instead of payload inference
- An `rtmps://` URL with no certificate uses the certificate bundle when it is enabled
- Embed the MCP schema as text so `cJSON_Parse` sees a terminating NUL
- Align the example `esp_wifi_remote` pin with `esp_hosted` ~2.12

## v0.5.1

### Bug Fixes

- Keep CLI available if MCP UART cannot start, and use valid UART pins in example

## v0.5.0

### Features

- Initial version of `esp_rtmp_service`
  - Support RTMP / RTMPS server, pusher, and puller roles
  - Support media-service links, scheduler overrides, and MCP control tools
