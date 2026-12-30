# Changelog

## v1.0.0-beta4

### Bug Fixes

- Skip `get_position` and `get_duration` queries in MCP `get_status` while the stream is `IDLE`

### Changes

- Delegate container track queries and selection in `esp_video_player_service_ctrl.c` to `esp_player_service`

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the service, `video_player_mix_cli_example`, and the test app

## v1.0.0-beta2

### Changes

- Add ESP32-S31 support for the `video_player_mix_cli_example` example

## v1.0.0-beta1

### Bug Fixes

- Refused `esp_video_player_service_set_render()` with `ESP_ERR_INVALID_STATE` when a stream already has a player on a different render, and rebuilt the board render before tearing down the previous render in `esp_video_player_service_apply_setup()` so a failed setup preserves the installed video output
- Guarded the global subclass context list with a spinlock, kept caller-provided GMF pools unmodified, propagated element registration failures (`ESP_ERR_NO_MEM` / `ESP_FAIL`), and rolled back self-attached audio context on `esp_video_player_service_attach()` failure
- Logged a warning and applied default render task configuration when the scheduler lookup fails or requests no core affinity
- Hardened MCP `set_speed`, `set_mix_cfg`, `get_track_info`, `enable_track`, and `tool_invoke` validation (`ESP_ERR_INVALID_ARG`), and omitted unreadable fields in `get_status`
- Declared `esp_service` as a direct public dependency, pinned `cjson` to `^1.7.19` with private linkage, and excluded `test_apps/` from the component archive in `idf_component.yml`

## v0.5.0~2

### Changes

- Updated depended components `gmf_core` and `gmf_video` to ~1.1, `esp_video_render` to ~1.1, `esp_audio_codec` to ~2.6

## v0.5.0~1

### Changes

- Updated `video_player_mix_cli_example` build instructions to use the target selected by ESP Board Manager

## v0.5.0

### Features

- Initial version of `esp_video_player_service`
- Board-aware A/V player built on `esp_player_service`, discovering LCD and DAC through `esp_board_manager`
- `create()` returns one parent handle with audio attach and video context; `attach()` adds a display to an existing player
- Board LCD or caller-owned `esp_video_render`
- Container track APIs: `get_track_num` / `get_track_info` / `enable_track`
- Reuses `esp_player_service` runtime features: multi-stream mix, playlist, URL / feed / link, and volume
- Optional MCP tool support for remote playback and container tracks
- Example `video_player_mix_cli_example` demonstrating movie + TTS mix (URL / playlist or elementary-stream feed)
