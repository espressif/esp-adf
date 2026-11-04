# ESP Bluetooth PAN

- [中文版](./README_CN.md)

`esp_bt_pan` connects the ESP-IDF Classic Bluetooth PAN profile to `esp-netif`. It supports the PANU (PAN User), GN (Group Ad-hoc Network), and NAP (Network Access Point) roles through a synchronous lifecycle and a bounded worker. The application initializes and starts the singleton `esp_bt_hub`. PAN owns its profile, worker, queues, RX pool, and the PAN network interface it creates.

The component requires ESP-IDF release/v6.2 or later, `esp_pan_api.h`, and `CONFIG_BT_PAN_ENABLED`.

## Features

- Roles PANU, GN, and NAP on Bluedroid Classic. NimBLE has no BNEP/PAN path.
- `esp-netif` modes `ESP_BT_PAN_NETIF_PANU` (DHCP client), `ESP_BT_PAN_NETIF_GN` (static hub address and DHCP server), `ESP_BT_PAN_NETIF_NAP` (DHCP server and NAPT), `ESP_BT_PAN_NETIF_NONE`, and `ESP_BT_PAN_NETIF_AUTO`.
- GN and NAP default to `192.168.100.1/24` when `ip_info.ip.addr` is 0. Both serve DHCP on that subnet after the first link opens. GN does not forward to an uplink. GN and NAP also set the hub scan mode to connectable and `ESP_BT_HUB_DISCOVERABLE_GENERAL`.
- Synchronous `esp_bt_pan_init()` / `esp_bt_pan_deinit()`. The default timeouts are `ESP_BT_PAN_INIT_TIMEOUT_MS` and `ESP_BT_PAN_DEINIT_TIMEOUT_MS` (10000 ms).
- States `ESP_BT_PAN_STATE_UNINITIALIZED`, `ESP_BT_PAN_STATE_INIT_SUBMITTED`, `ESP_BT_PAN_STATE_PROFILE_READY`, `ESP_BT_PAN_STATE_ROLE_READY`, `ESP_BT_PAN_STATE_DEINIT_SUBMITTED`, and `ESP_BT_PAN_STATE_FAULT`.
- Worker stack `ESP_BT_PAN_WORKER_STACK_SIZE` (4096), priority `ESP_BT_PAN_WORKER_PRIORITY` (5), control queue `ESP_BT_PAN_EVENT_QUEUE_SIZE` (12), and RX pool `ESP_BT_PAN_RX_POOL_SIZE` (4).
- At most `ESP_BT_PAN_MAX_LINKS` (4) links. An extra successful open is reported as `ESP_BT_PAN_EVENT_LINK_REJECTED` and disconnected.
- `esp_bt_pan_connect()` uses the local role as initiator and the peer role as acceptor. Supported pairs are PANU to PANU, PANU to GN, PANU to NAP, GN to PANU, and NAP to PANU. Any other pair returns `ESP_ERR_INVALID_ARG` before the stack is called. The stack allows one connection that uses the local PANU role.
- Generation-checked netif leases, at most `ESP_BT_PAN_MAX_NETIF_LEASES` (4), through `esp_bt_pan_netif_lease_acquire()`, `esp_bt_pan_netif_lease_get()`, and `esp_bt_pan_netif_lease_release()`.
- NAP uplink is an application-owned `esp_netif_t` in `config.netif.uplink_netif`. PAN refreshes DNS and NAPT when that uplink gains IPv4. `fallback_dns` of 0 disables the fallback.
- Counters from `esp_bt_pan_get_stats()`: `dropped_rx_packets`, `dropped_control_events`, and `rejected_links`.

Enable:

```text
CONFIG_BT_ENABLED=y
CONFIG_BT_BLUEDROID_ENABLED=y
CONFIG_BT_CLASSIC_ENABLED=y
CONFIG_BT_PAN_ENABLED=y
```

NAP forwarding also requires:

```text
CONFIG_LWIP_IP_FORWARD=y
CONFIG_LWIP_IPV4_NAPT=y
```

## Quick Start

The application initializes NVS, `esp_netif`, the default event loop, and `esp_bt_hub`, then starts the hub before PAN.

```c
#include "esp_bt_hub.h"
#include "esp_bt_pan.h"

esp_bt_hub_config_t hub = ESP_BT_HUB_CONFIG_DEFAULT();
hub.pairing_auto_reply = true;
ESP_ERROR_CHECK(esp_bt_hub_init(&hub));
ESP_ERROR_CHECK(esp_bt_hub_start());

esp_bt_pan_config_t config = ESP_BT_PAN_CONFIG_DEFAULT();
config.pan_cfg.role = ESP_PAN_ROLE_PANU;
ESP_ERROR_CHECK(esp_bt_pan_init(&config));
```

Release PAN before stopping the hub, so its Classic scan-mode vote is cleared while the hub is still running:

```c
ESP_ERROR_CHECK(esp_bt_pan_deinit());
ESP_ERROR_CHECK(esp_bt_hub_stop());
ESP_ERROR_CHECK(esp_bt_hub_deinit());
```

`esp_bt_pan_init()` returns `ESP_OK` only after profile initialization and role registration both complete. `esp_bt_pan_connect()` and `esp_bt_pan_disconnect()` run only in `ESP_BT_PAN_STATE_ROLE_READY`.

On PANU to PANU, the application assigns both IP addresses. The default PANU DHCP client does not obtain an address on that link.

PANU discovery stays in the application. Subscribe to Classic GAP, parse `ESP_BT_GAP_DISC_RES_EVT` with `esp_bt_hub_classic_inquiry_result_parse()`, stop the discovery lease, then call `esp_bt_pan_connect()`.

NAP with an uplink:

```c
config.pan_cfg.role = ESP_PAN_ROLE_NAP;
config.netif.mode = ESP_BT_PAN_NETIF_NAP;
config.netif.uplink_netif = wifi_sta_netif;
```

`wifi_sta_netif` is created and connected by the application. Set `config.netif.fallback_dns` when the product needs a DNS address and the uplink has none. Set `config.netif.mode` to `ESP_BT_PAN_NETIF_NONE` to skip netif creation.

## Notes

- The BTC callback copies control events into the bounded queue and RX frames into the four-slot pool. It does not call `esp-netif`, run cleanup, or invoke the application callback. The PAN worker does that work.
- Application callbacks run on the PAN worker and must return without blocking. `esp_bt_pan_event_data_t` is valid only until the callback returns.
- `esp_bt_pan_init()` and `esp_bt_pan_deinit()` reject calls made from the PAN worker or a BTC callback with `ESP_ERR_INVALID_STATE`.
- A full RX pool or RX queue drops the packet and increments `dropped_rx_packets`. Control-queue overflow enters `ESP_BT_PAN_STATE_FAULT`: during initialization the worker rolls back immediately; after `ROLE_READY` one `ESP_BT_PAN_EVENT_FAULT` is reported and the resources are kept until `esp_bt_pan_deinit()` reports `ESP_BT_PAN_EVENT_STOPPED` under `ESP_BT_PAN_STATE_DEINIT_SUBMITTED`.
- While `esp_bt_pan_deinit()` waits for the RX pool to empty, the worker keeps draining the RX queue; frames that arrive during that wait are released and dropped silently.
- `ESP_BT_PAN_EVENT_STOPPED` runs in `ESP_BT_PAN_STATE_DEINIT_SUBMITTED` after the profile, the PAN netif, and the hub client are released. The worker, queues, and RX pool stay until the callback returns, and are destroyed before `esp_bt_pan_deinit()` returns. No PAN event is delivered after `ESP_BT_PAN_EVENT_STOPPED`; stack stragglers such as a late link close or data indication are dropped silently.
- Deinit is rejected while a netif lease is held. An old lease cannot resolve a netif created by a later `esp_bt_pan_init()`.
- DNS and NAPT stay pending until every step succeeds, and they are retried when uplink IPv4 information changes.
- BNEP bulk traffic shares the BR/EDR airtime with A2DP and HFP. Control, telemetry, and occasional HTTP keep audio stable. A large download can cause audible underruns.

## SoC Compatibility

- The supported configuration is Bluedroid with Classic Bluetooth and `CONFIG_BT_PAN_ENABLED`.

## FAQ

**Why does `esp_bt_pan_init()` time out?**

The log is `Initialize failed: profile readiness timed out after %u ms` or `Initialize failed: Bluetooth hub is not running`. Call `esp_bt_hub_init()` and `esp_bt_hub_start()` first, and enable Bluedroid Classic plus `CONFIG_BT_PAN_ENABLED`. The default wait is 10000 ms. A readiness timeout leaves `ESP_BT_PAN_STATE_FAULT` and does not cancel an accepted profile. Call `esp_bt_pan_deinit()` before `esp_bt_hub_stop()` or another `esp_bt_pan_init()`.

**Why do NAP clients have no Internet access?**

The Wi-Fi STA uplink must have IPv4 and DNS, and `CONFIG_LWIP_IP_FORWARD` plus `CONFIG_LWIP_IPV4_NAPT` must be enabled. There is no built-in public DNS address. Set `config.netif.fallback_dns` when the uplink provides none.

**Why does audio underrun while PAN is connected?**

BNEP and A2DP share one BR/EDR ACL. Reduce PAN throughput while audio is playing.

**Why does deinit fail while the application still uses the PAN netif?**

`esp_bt_pan_netif_lease_release()` must run before `esp_bt_pan_deinit()`. Keep the lease held for the whole time the returned `esp_netif_t *` is used.
