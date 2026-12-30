# Changelog

## v1.0.0-beta4

### Bug Fixes

- Skip `get_position` and `get_duration` queries in MCP `get_status` while the stream is `IDLE`

## v1.0.0-beta3

### Changes

- Update the `esp_board_manager` dependency to `~1.0.0-beta2` in the service, `audio_player_mcp_example`, `audio_player_mix_cli_example`, and the test app

## v1.0.0-beta2

### Changes

- Add ESP32-S31 support for `audio_player_mcp_example` and `audio_player_mix_cli_example`, and expand mix CLI factory partition to 3 MB

## v1.0.0-beta1

### Bug Fixes

- Guarded the global subclass attach list with a spinlock across `attach`, `detach`, and setup cache helpers, and removed the unused borrowed `cfg` copy
- Rejected `esp_audio_player_service_apply_setup()` on unattached handles before touching the parent, and returned `ESP_ERR_INVALID_STATE` when `dev_name == NULL` would overwrite a parent-installed outlet
- Bounded MCP `set_speed` to `[0.5, 2.0]`, emitted `null` for failed status getters in `get_status`, documented full-replacement semantics on `set_mix_cfg`, and added range/enum constraints to the MCP tool schema
- Declared `esp_service` as a direct public dependency, made optional `json` linkage private, and excluded `test_apps/` from the component archive in `idf_component.yml`

## v0.5.0~2

### Changes

- Updated the `test_apps` dependency `esp_audio_codec` to ~2.6 (the component itself does not depend on it)

## v0.5.0~1

### Changes

- Enlarged the `audio_player_mcp_example` factory partition to 3072K
- Updated `audio_player_mix_cli_example` and `audio_player_mcp_example` build instructions to use the target selected by ESP Board Manager

## v0.5.0

### Features

- Initial version of `esp_audio_player_service`
- Board-aware audio player built on `esp_player_service`, discovering the DAC through `esp_board_manager`
- Output selection: custom PCM writer, codec device, or board DAC
- Reuses `esp_player_service` runtime features: multi-stream mix, playlist, URL / feed / link, volume, and ID3
- Optional MCP tool support for remote playback and ID3
- Examples `audio_player_mix_cli_example` (URL playlist, link, and feed) and `audio_player_mcp_example`
