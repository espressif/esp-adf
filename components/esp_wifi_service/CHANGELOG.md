# Changelog

## v1.0.0-beta1

### Features

- Added BLUFI provisioning on `esp_bt_hub` with a hub client, GAP subscription, and advertising lease
- Added `esp_wifi_service_prov_blufi_hub_prepare()` and `esp_wifi_service_prov_blufi_hub_release()`
- Added an optional network provisioning agent (`esp_wifi_service_prov_network`) around `espressif/network_provisioning` with SoftAP and BLE schemes

### Changes

- Preserve the instance on any base teardown failure and retain failed provisioning resources for cleanup retry
- Suppress expected shutdown-notification rejection instead of reporting a false stop failure
- Moved the nearby network list above the connect form in the default provisioning Web UI
- Replaced direct Bluetooth initialization in the Wi-Fi service example with `esp_bt_hub`
- Require the application to start `esp_bt_hub` and call `esp_wifi_service_prov_blufi_hub_prepare()` before starting BLUFI provisioning
- Fail BLUFI agent start with `ESP_ERR_INVALID_ARG` when `device_name` is longer than 31 characters
- Keep the BLUFI provisioning instance when its stop fails and return the stop error from `esp_wifi_service_prov_blufi_destroy()` so the release can be retried
- Require ESP-IDF v5.5 or later because `esp_bt_hub` requires it
- Set the example STA listen interval to 1 for faster DHCP during provisioning
- Declare the BLUFI and network agent APIs only when their Kconfig options are enabled
- Fail network agent creation with `ESP_ERR_NOT_SUPPORTED` for a scheme or security version that is not compiled

### Bugfix

- Pause the HTTP agent's periodic Wi-Fi scan while a SoftAP client is connected so the client keeps its link

## v0.5.3

### Features

- Added `esp_wifi_service_get_scan_handle` for getting scan handle

## v0.5.2~1

### Bugfix

- Fixed duplicate managed component resolution for `adf_event_hub` by using the local component override consistently with `esp_service`

## v0.5.2

### Features

- Added `esp_wifi_service_request_connect()` for saving or updating a profile and requesting an immediate selector-driven connection
- Added `ESP_WIFI_SERVICE_EVENT_STA_CONFIG` so applications can adjust STA config before HTTP provisioning, BluFi provisioning, selector switching, or direct connect applies it

### Changes

- Added `esp_wifi_service` test apps and CI coverage for profile management, provisioning, storage, and direct connect flows
- Added a shared Wi-Fi scan agent for HTTP provisioning, BluFi provisioning, and selector reevaluation, with scan requests batched by configuration and BluFi Wi-Fi list requests always receiving results, an empty list, or an explicit failure

## v0.5.1

### Changes

- Added support for ESP-IDF v6.0 and later

## v0.5.0

### Features

- Initial version of `esp_wifi_service`
- ADF service integration for Wi-Fi lifecycle, provisioning, connection selection, and events
- Profile manager for multiple Wi-Fi credentials with add, update, enable, disable, delete, and cleanup operations
- Replaceable profile storage media including NVS, file system, raw dual-partition flash, and custom adapters
- HTTP SoftAP/Web UI provisioning with captive portal support and cached scan results
- BluFi provisioning support using the shared profile manager
- Automatic startup policy that selects saved networks or starts configured provisioning agents
- Wi-Fi selector with priority, RSSI, probe health, temporary blocklist, and re-evaluation support
- Optional MCP tools for remote status query and profile/provisioning management
