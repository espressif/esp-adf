# Changelog

## v0.1.3

### Changes

- Exclude `test_apps/` from packaged component archives

## v0.1.2

### Changes

- Add ESP32-S31 support for the `bt_hub` example and Bluedroid test app configuration

## v0.1.1

### Bugfix

- Dispatch Classic discovery stopped GAP events to subscribers before waking `esp_bt_hub_classic_discovery_stop()`
- Hold the Classic discovery lease until stopped subscribers return, and reject stop from the GAP dispatch task

## v0.1.0

- Shared Bluetooth host for one controller and one Bluedroid or NimBLE stack
