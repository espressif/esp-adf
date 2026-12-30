# Changelog

## v1.0.0-beta3

### Features

- Added unicast RTP H.264/audio client receive path (`setup.src.live_h264`) with RTP timestamp tracking, FU-A reassembly, and bounded stop latency

### Notes

- Limitation: `setup.src.live_h264` temporarily implements unicast RTP clock tracking and H.264 depacketization inside `esp_rtsp_service` (`rtsp_live.c`, `rtsp_live_reader.h`, `rtsp_rtp.c`) because `esp_media_protocols` client callbacks (`__esp_rtsp_receive_audio` / `__esp_rtsp_receive_video`) do not yet carry RTP timestamps or reassembled H.264 access units; this path will be migrated into `esp_media_protocols` once supported upstream

## v1.0.0-beta2

### Changes

- Retry Wi-Fi connection in `rtsp_service` example, add `sdkconfig.ci`, and add ESP32-P4 and ESP32-S31 example and test support

## v1.0.0-beta1

### Bug Fixes

- Refuse link and unlink while the service is running
- Fail start with `ESP_ERR_INVALID_STATE` when no provider or no tracks are linked, and with `ESP_ERR_NOT_SUPPORTED` when none of the tracks are AAC, G.711, H.264, or MJPEG
- Reject `set_url` unless it is `rtsp://` with a non-empty host. Credentials stay in the URL userinfo and are not logged
- Return the `esp_rtsp_client_stop` or `esp_rtsp_server_stop` error from stop. Provider abort stays best-effort

### Changes

- Free example service handles only after successful media deinitialization
- Update example cleanup to retain failed teardown handles for retry
- MCP `setup` replaces the whole setup. Omitted fields reset to defaults
- SRC PTS is milliseconds since PLAY from the system clock, because the receive callback has no PTS

## v0.5.1~1

### Changes

- Updated depended components `gmf_core` to ~1.1

## v0.5.1

### Bug Fixes

- Keep CLI available if MCP UART cannot start, and use valid UART pins in example

## v0.5.0

### Features

- Initial version of `esp_rtsp_service`
  - Support RTSP server, pusher, and puller roles
  - Support UDP and interleaved TCP transport
  - Support media-service links, scheduler overrides, and MCP control tools
  - Optional `aud_frame_size` / `vid_frame_size` in setup (0 keeps 4 KB / 64 KB defaults)
