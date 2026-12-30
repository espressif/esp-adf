# Changelog

## v1.0.0-beta4

### Bug Fixes

- Move `wifi_selector_scan_done()` scratch buffers to the heap so scan completion does not overflow the `sys_evt` task stack

## v1.0.0-beta3

### Bug Fixes

- Serialize network provisioning stop through the system event loop, and log while waiting for the stop sync instead of an unbounded silent take
- Wait for an in-flight probe or throughput start/stop before provisioning or service stop frees those monitors
- Take the direct-connect result before releasing the selector lock on GOT_IP so a later request cannot overwrite it
- Restore automatic selection after recoverable direct-connect failures, including blocking timeout cancels with an idle driver, legacy `ESP_FAIL`, and extended exhausted-attempt, timeout, and driver failures
- Publish `ESP_WIFI_SERVICE_EVENT_STA_GOT_IP` only for the Wi-Fi service station netif
- End a blocking legacy direct-connect wait with `ESP_ERR_INVALID_STATE` when provisioning starts or the service stops
- Cancel an in-flight legacy direct-connect request when another legacy request replaces it, and disconnect the previous driver attempt before starting the replacement

### Changes

- Move ESP32-P4 `esp_hosted` and `esp_wifi_remote` dependencies to `wifi_service_example` and `test_apps`, and add ESP32-P4 and ESP32-S31 support for `wifi_service_example`
- Wait for pending station TCP FINs before stopping Wi-Fi during destroy, bounded by `CONFIG_LWIP_TCP_RTO_TIME` plus one slow TCP timer interval
- Serialize provisioning, service lifecycle, direct-connect preparation, and selector re-evaluation; calls from event callbacks during an active mode change return `ESP_ERR_INVALID_STATE`

### Features

- Added `esp_wifi_service_request_connect_ex()` and `esp_wifi_service_connect_cfg_t` (`ssid`, `password`, `prio`, `max_attempts`, `wait_sec`)
- Added `ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT` and `esp_wifi_service_direct_connect_result_t` (`result`, `ssid`)
- Added `esp_wifi_service_prov_network_ble_t` (`service_uuid`, `mfg_data`, `mfg_data_len`) and the `ble` field of `esp_wifi_service_prov_network_config_t`

## v1.0.0-beta2

### Changes

- Request the settings of the HTTP server thread, the deferred stop task and the SoftAP DNS task from `esp_service_scheduler_get_thread_cfg()`, keyed by the HTTP agent `name` and the thread names in `esp_wifi_service_scheduler.h`; defaults are unchanged
- Require `Content-Type: application/json` on `POST /prov/profiles/enabled` and URL-encoded `ssid` values on `DELETE /prov/profiles`
- Reject an invalid SoftAP password with `ESP_ERR_INVALID_ARG` instead of opening the AP, and refuse a second SoftAP start with `ESP_ERR_INVALID_STATE`
- Fail `esp_wifi_service_create()` with `ESP_ERR_INVALID_STATE` when the default STA netif or the Wi-Fi driver already exists
- Let a profile with an empty password match OWE networks
- Pin `espressif/cjson`, exclude `test_apps/` from the package, and link `bt` only with BLUFI enabled

### Bugfix

- Use the SSID before releasing the JSON tree in `POST /prov/profiles/enabled`, report profile indexes and accept them for delete so the default Web UI works
- Read the full HTTP request body and stop logging raw requests
- Reject over-long credentials over HTTP, MCP and BLUFI instead of truncating them, and keep 32-byte SSIDs and 64-byte PSKs intact in the STA config
- Copy published event payloads so queue-mode subscribers receive stable data
- Serialize HTTP agent start, stop and destroy, and join the deferred stop task instead of freeing under it
- Stop provisioning agents before restarting the selector and return the agent stop error
- Restore the STA power-save mode after provisioning and wait for the SoftAP DNS task instead of deleting it
- Drop the SoftAP netif before switching the Wi-Fi mode so the AP stop handler cannot touch it
- Accept only STA and APSTA BLUFI opmodes and coalesce repeated BLUFI scan requests
- Apply a new BLUFI credential without a spurious disconnect report: the connect request disconnects an associated or connecting station and waits for its `STA_DISCONNECTED` before applying the credential, reports a failed apply or connect start, and `STA_LOST_IP` is reported only while associated
- Drop the redundant direct BLUFI deinit that made every stop log `BLUFI already de-initialized`
- Roll back the profile image when a store write fails
- Guard the selector blacklist with a lock and evict the entry that expires first when it is full
- Wait for in-flight timer, scan and monitor callbacks before freeing the selector, and detach monitors that do not stop in time
- Convert the connect wait to ticks without 32-bit overflow
- Stop replacing the global cJSON allocator and redact MCP tool arguments from the log
- Wrap lines to 120 columns and complete the private header Doxygen
- Tear the SoftAP down before `PROV_PEER_DISCONNECTED` is dispatched, so a selector started from that handler keeps its first scan
- Skip the peer events of the HTTP agent while its deferred stop runs, so a subscriber that stops provisioning from the event callback cannot deadlock with the stop task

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
