# Changelog

## v1.0.0-beta3

### Features

- Added container track query and selection APIs (`esp_player_service_get_track_num()`, `esp_player_service_get_track_info()`, and `esp_player_service_enable_track()`)

### Bug Fixes

- Skip zero-byte writes to `codec_dev_writer`, remove premature ALC gain writes before playback start, and preserve stream state cleanly across stop/reopen transitions

## v1.0.0-beta2

### Bug Fixes

- Fixed feed and linked paths dropping empty EOS frames (`data == NULL`, `size == 0`, `ESP_MEDIA_FRAME_FLAG_EOS`) and prevented empty EOS from starting inactive streams
- Prevented feed and linked streams from submitting frames to a track after EOS while its peer is still open. Back-to-back sessions now wait for the previous render to drain
- Clear stale `feed_eos_mask` when an A/V feed session is invalidated so the next write does not stall in drain
- Re-check `EXCLUSIVE` `DROP` preemption after drain wait so a preempted victim is not restarted
- Fixed a possible deadlock during unlink, stop and deinit by waking the player before aborting the provider

## v1.0.0-beta1

### Bug Fixes

- Fixed race between playlist auto-advance and user transport/navigation calls via per-slot generation counter and control lock (`ctrl_lock`)
- Fixed linked-stream lifecycle across `esp_service_stop()` / `esp_service_start()` and rejected direct `set_url()` / `play()` on linked streams
- Preserved user pause intent across `EXCLUSIVE` preemption and rolled back state on failed configuration calls
- Hardened parameter validation for playback speed, mix configuration, volume mapping, and excluded `test_apps/` from the component archive in `idf_component.yml`

### Changes

- Preserve the instance on any base teardown failure for retry; free only after successful cleanup

## v0.5.2~1

### Changes

- Updated depended components `gmf_core` and `gmf_audio` to ~1.1, `esp_player` and `esp_audio_render` to ~1.1, `esp_audio_codec` to ~2.6

## v0.5.2

### Bug Fixes

- Accept a new track set after the linked source aborts or removes its tracks

## v0.5.1

### Bug Fixes

- Accept a late audio or video track on a running feed/link stream so sources that announce A/V in separate messages can still start the second decoder

## v0.5.0

### Features

- Initial version of `esp_player_service`
- Media sink service (`ESP_MEDIA_ROLE_SINK`) for multi-stream playback through `esp_media_service` / `esp_service`
- One mixer per instance, with optional caller-owned video render
- Per-stream URL, feed (`write_frame`), and media-link (zero-copy) inputs
- Per-stream playlist with auto-advance and repeat modes
- Concurrent mix with priority-based preemption (COEXIST / EXCLUSIVE)
- Playback, volume, mix, playlist, and ID3 APIs take a stream id
