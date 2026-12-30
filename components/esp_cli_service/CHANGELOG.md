# Changelog

## v1.0.0-beta3

### Bug Fixes

- Mask residual ROM USB Serial/JTAG interrupts before installing the console REPL on ESP32-P4 and reject duplicate driver installation

## v1.0.0-beta2

### Changes

- Add ESP32-P4 and ESP32-S31 support for the CLI example and ESP32-P4 sdkconfig defaults

## v1.0.0-beta1

### Bug Fixes

- Set `repl_stopping` before a failed start destroys the console, so a concurrent static register does not touch it

### Changes

- Preserve the instance on any base teardown failure for retry; free only after successful cleanup

## v0.5.3

### Bug Fixes

- Drain leftover console stdin before starting the REPL so boot logs do not become the first command

## v0.5.2

### Features

- Use `cJSON` from component registry instead of IDF component

## v0.5.1

### Features

- Added USB Serial and USB CDC support for `esp_cli_service`

## v0.5.0~1

### Changes

- Added Component Registry badge to README.md and README_CN.md

## v0.5.0

### Features

- Initial version of `esp_cli_service`
- `esp_service_t` subclass backed by `esp_console` UART REPL
- Extra static commands via `esp_cli_service_register_static_command()`
- Dynamic `svc` / `tool` commands when `esp_cli_service_bind_manager()` is used with `esp_service_manager`
- Tools exposed by `esp_service_manager` are invoked through the generic `tool call <tool_name>` command
- `tool call` arguments as `key=value` pairs (converted using the tool's `inputSchema`) or as a raw JSON object via `--json`
