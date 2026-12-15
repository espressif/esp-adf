# Changelog

## v1.0.0-beta2

### Features

- Added `esp_llm_media_write_track()` in `esp_llm_adapter_utils.h` to write downlink frames directly to the linked player track without re-invoking `downlink_cb`

## v1.0.0-beta1

### Bug Fixes

- Harden stop/destroy concurrency, AFE detach rollback, and uplink/downlink state gates
- Fix uplink abort backoff, frame type validation, downlink cache resize rollback, and MCP/event payload checks
- Clarify `downlink_cb` tap semantics and lifecycle/reentrancy contracts in headers and docs

## v0.5.0

### Features

- Initial version of `esp_llm_service`
