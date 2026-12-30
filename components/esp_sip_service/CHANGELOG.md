# Changelog

## v1.0.0-beta3

### Bug Fixes

- Decode and deduplicate RFC 2833 and `DTMF-*` downlink events under `downlink.lock` and handle out-of-order UDP packets and lost `End` packets

## v1.0.0-beta2

### Changes

- Add ESP32-P4 and ESP32-S31 support for the `sip_service` example

## v1.0.0-beta1

### Bug Fixes

- Added a dedicated downlink mutex (`sip_downlink_state_t.lock`) and read `call_state` under the service lock in `is_early_media()` to serialize track creation, reset, global cache updates, and RTP writes across event and RTP threads
- Added an in-flight borrow counter (`handle_refs`) and waited in `sip_on_stop()` for all active signaling/header callers to return before calling `esp_rtc_service_deinit()`
- Stopped aborting the upstream provider on `sip_on_stop()` so restarting SIP alone does not leave a running capture source muted, and re-applied the global downlink cache size on `sip_on_start()`
- Preserved `msg_pending` across `HANGUP` and `ERROR` events, clamped scheduler thread stack sizes to `UINT16_MAX`, and removed the redundant service lock from `sip_downlink_receive_dtmf()`
- Bounded `set_frame_size()` (1 MB), `set_cache_size()` (4 MB), `send_dtmf()` volume (`0..63`) and duration (`1..8000` ms), and rejected negative `send_message()` `body_len`
- Declared `esp_timer` in `PRIV_REQUIRES`, pinned `cjson` to `^1.7.19`, and excluded `test_apps/` from the component archive in `idf_component.yml`

### Changes

- Update manual deinit/free guidance and the example to free only after `ESP_OK`

## v0.5.0

### Features

- Initial version of `esp_sip_service`
  - Support SIP registration, outgoing calls, incoming calls, answer and hangup
  - Support full-duplex media on a single instance as `ESP_MEDIA_ROLE_SRC_SINK`
    (stream 0 uplink sink, stream 1 downlink source)
  - Support SDES-SRTP negotiation modes, out-of-band DTMF (RFC2833) and SIP MESSAGE
  - Support custom INVITE headers, private headers and raw header inspection
  - Support P2P mode that skips registration for direct device-to-device calls
  - Support media-service links and MCP control tools
