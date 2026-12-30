# Changelog

## v1.0.0-beta2

### Bug Fixes

- Quiesce active track queues and reserved readers before resetting an aborted `esp_media_track_mngr_t`, and guard unused `on_deinit` parameter when both dummy source and sink are disabled

## v1.0.0-beta1

### Changes

- Zero-initialize the media service object in `esp_media_service_init()` (single initialization per instance) and clear `media_ops` on init failure or successful `esp_media_service_deinit()`
- Adapt private cleanup and MCP table removal to staged base teardown; retain the instance on any cleanup failure

### Bug Fixes

- A second acquire while a frame is held returns `ESP_ERR_INVALID_STATE` and does not consume that frame. One reader per queue; global cache applies that to the whole provider
- Abort runs once and waits until holders leave. Only the task that acquired a write frame releases its queue lock. `esp_media_track_mngr_set_global_cache()` waits for an in-progress abort before destroying queues, and rebuilds queues a failed recreate left missing
- `esp_media_service_link()` applies the sink request, or a default request when the sink has none. `ESP_ERR_NO_MEM` from that reset fails the link; a busy source still links
- The provider event callback and context are published as one pair. A full MCP name table fails init and rolls the service back
- A running dummy sink rejects a provider change. Dummy source read stops after abort. `esp_media_dummy_service_sync_record()` returns `ESP_ERR_INVALID_STATE` while a consumer holds or is about to take a frame
- MCP registration waits with `vTaskDelay` so a lower-priority registrant can run. Name lookup calls `esp_service_get_name()` outside the table lock
- Abort publishes done only while it is still running. `esp_media_track_clear_abort()` waits for that abort before it resets queues

## v0.5.3~1

### Changes

- Updated depended components `gmf_core` to ~1.1

## v0.5.3

### Bug Fixes

- Return USER-cache frames on write abort and provider abort before wakeup, avoiding owner-pool leaks after queue reset
- Claim in-flight read/write nodes with atomic take before release to avoid double-free when abort races with frame release
- Abort waits for the consumer to release a held read frame; that release drains pending USER frames, then abort wakes queues
- Make write/provider abort single-flight so concurrent stop and task exit do not double-free USER frames

## v0.5.2

### Features

- Allow `esp_media_track_mngr_set_global_cache()` after tracks exist (re-link)
- Extended `esp_media_track_clear_abort()` to keep tracks while draining queues (no wakeup)
- Recreate global/track queues destroy-first to limit peak memory; set abort if recreate fails

### Bug Fixes

- Clear abort and drain queues when global cache is reconfigured with the same mode
- Skip `esp_media_track_mngr_update_track()` when typical codec/layout fields are unchanged
- Fixed `dummy_src` H264 start code length changes for SPS-PPS and NAL
- Fixed release frame failed to find frame in global_cache case

## v0.5.1

### Features

- Added `dummy_src`, `dummy_sink` for debug support

## v0.5.0

### Features

- Initial version of `esp_media_service`
