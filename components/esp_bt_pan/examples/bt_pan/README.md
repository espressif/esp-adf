# Bluetooth PAN Roles

- [中文版](./README_CN.md)
- Regular Example: ⭐⭐

## Example Brief

This example demonstrates one Classic Bluetooth PAN role at a time with `esp_bt_pan`: PANU (PAN User) to a NAP or GN peer, a GN hub, or a NAP hub with a Wi-Fi STA or Ethernet uplink.

The application initializes NVS, `esp_netif`, the default event loop, and one `esp_bt_hub`, starts the hub, then calls `esp_bt_pan_init()`. PANU selects the peer from Classic inquiry results and keeps searching after a closed link, a failed connect or open, or an inquiry that ends with no match. GN and NAP wait for incoming PANU links and serve `192.168.100.1/24`.

### Typical Scenarios

- Connect an ESP PANU to a phone or another board that provides NAP or GN.
- Provide a GN subnet to several PANU peers.
- Provide NAP DHCP and IPv4 forwarding through a Wi-Fi STA uplink, or through the onboard gigabit Ethernet of the ESP32-S31-Function-CoreBoard-1.

### Run Flow

`app_main()` initializes the selected `PAN role` and brings PAN up to `ESP_BT_PAN_STATE_ROLE_READY`; after that PANU runs its search loop while GN and NAP wait for PANU peers.

```mermaid
flowchart TD
    A["NVS, esp_netif, default event loop"] --> B["esp_bt_hub_init(), esp_bt_hub_start()<br/>auto pairing + role local name"]
    B --> C{"PAN role"}
    C -->|"NAP"| D["Create uplink netif<br/>Wi-Fi STA, or EMAC + PHY"]
    C -->|"GN"| E["Log GN waiting for PANU peers"]
    C -->|"PANU"| F["Peer role NAP or GN"]
    D --> G["esp_bt_pan_init()"]
    E --> G
    F --> G
    G --> H["Acquire PAN netif lease<br/>log PAN state; GN and NAP also log the local PAN address"]
    H --> I["Register IP events for the PAN netif"]
    I -->|"GN, NAP"| J["Wait for PANU peers, serve 192.168.100.1/24<br/>component already set connectable + general discoverable"]
    I -->|"PANU"| K["Open hub client, subscribe Classic GAP<br/>start search task"]
    K --> L["General inquiry, 5 x 1.28 s"]
    L --> M{"Name matches target?"}
    M -->|"No, inquiry ends naturally"| N["Pause 2 s"]
    N --> L
    M -->|"Yes"| O["Stop inquiry, esp_bt_pan_connect()"]
    O -->|"Open failed or link closed"| L
    O -->|"Link open"| P["PAN got IP, ping DHCP gateway"]
    P -->|"NAP peer with URL set"| Q["HTTP download through NAPT<br/>log Internet speed"]
```

- NAP parses `fallback_dns` before `esp_bt_hub_init()`, and an empty string leaves it at `0`.
- The NAP Wi-Fi uplink registers `IP_EVENT_STA_GOT_IP` / `IP_EVENT_STA_LOST_IP` before `esp_bt_pan_init()`. With the Ethernet uplink, IPv4 also arrives as `IP_EVENT_ETH_GOT_IP`, on the uplink netif rather than the PAN netif.
- The GAP and PAN callbacks only notify the search task; they do not start discovery themselves.
- On `ESP_BT_PAN_EVENT_RX_DROPPED` or `ESP_BT_PAN_EVENT_LINK_REJECTED`, the example logs `esp_bt_pan_get_stats()`.

## Environment Setup

### Hardware Required

- One ESP32 or ESP32-S31 development board
- A USB cable for flashing and the serial log
- A discoverable Classic Bluetooth PAN peer
- NAP mode with the Wi-Fi uplink also requires a Wi-Fi access point that the board can join
- NAP mode with the Ethernet uplink also requires an Ethernet cable into a network with DHCP (the pin defaults follow the ESP32-S31-Function-CoreBoard-1)

### Default IDF Branch

This example supports ESP-IDF release/v6.2 and later.

It does not use `esp_board_manager`. `CMakeLists.txt` sets `IDF_TARGET` to `esp32` when the target is unset. ESP32-S31 is selected with `idf.py --preview set-target esp32s31`.

### Software Requirements

- PANU: the peer must advertise the Bluetooth name configured in `PANU target Bluetooth name`. The default follows the peer role: `ESP_PAN_NAP` for NAP and `ESP_PAN_GN` for GN. Those strings are also the default local names of the NAP and GN roles.
- NAP: set the Wi-Fi SSID and password in menuconfig before flashing when the uplink is Wi-Fi. The Kconfig defaults are placeholders. For the Ethernet uplink, no credentials are needed.

## Build and Flash

### Build Preparation

Before building this example, install ESP-IDF release/v6.2 or later and source its environment in each shell:

```bash
$IDF_PATH/install.sh
. $IDF_PATH/export.sh
```

From the esp-adf repository root:

```bash
cd components/esp_bt_pan/examples/bt_pan
idf.py set-target esp32
```

For ESP32-S31:

```bash
idf.py --preview set-target esp32s31
```

`sdkconfig.defaults` enables Bluedroid, BR/EDR-only controller mode, `CONFIG_BT_CLASSIC_ENABLED`, `CONFIG_BT_PAN_ENABLED`, software coexistence, `CONFIG_LWIP_IP_FORWARD`, `CONFIG_LWIP_IPV4_NAPT`, and `CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE`. The Kconfig default role is PANU.

To start from the GN or NAP defaults file on a clean build directory:

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.gn" set-target esp32
```

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.nap" set-target esp32
```

For ESP32-S31, use the same defaults list with `idf.py --preview -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.gn" set-target esp32s31` (or `sdkconfig.defaults.nap`). To select the Ethernet uplink, switch `NAP uplink interface` to `Ethernet` in menuconfig (equivalent sdkconfig line: `CONFIG_EXAMPLE_UPLINK_ETHERNET=y`). The PHY model and GPIO defaults follow the ESP32-S31-Function-CoreBoard-1; the `Ethernet PHY` choice and the Ethernet GPIO items under the example menu adapt them to other boards.

### Project Configuration

```bash
idf.py menuconfig
```

`Bluetooth PAN Example` is a top-level menu:

- `Bluetooth PAN Example` → `PAN role`
  - `PANU client`
  - `NAP with Wi-Fi or Ethernet uplink`
  - `GN hub`
- `Bluetooth PAN Example` → `NAP uplink interface` (NAP)
  - `Wi-Fi station` (default)
  - `Ethernet` (targets with a 1000M-capable internal EMAC, ESP32-S31 today; PHY model and pins configured below)
- `Bluetooth PAN Example` → `Ethernet PHY` (NAP with Ethernet uplink; currently `YT8531`)
- `Bluetooth PAN Example` → Ethernet settings (NAP with Ethernet uplink): `Ethernet PHY address` (default `-1` auto-detect), `Ethernet PHY reset GPIO number` (7), `SMI MDC GPIO number` (5), `SMI MDIO GPIO number` (6), and the RGMII signal GPIOs: `TX_CTL` (12), `TXD0`-`TXD3` (8-11), `TX_CLK` (13), `RX_CLK` (14), `RX_CTL` (15), `RXD0`-`RXD3` (19, 18, 17, 16), `PHY reference clock` (-1). Defaults follow the ESP32-S31-Function-CoreBoard-1; override them for a custom board.
- `Bluetooth PAN Example` → `Local Bluetooth device name` (default follows the role: PANU `ESP_BT_PAN`, NAP `ESP_PAN_NAP`, GN `ESP_PAN_GN`)
- `Bluetooth PAN Example` → `PANU peer role` → `NAP` or `GN` (PANU)
- `Bluetooth PAN Example` → `PANU target Bluetooth name` (PANU, default `ESP_PAN_NAP` for a NAP peer and `ESP_PAN_GN` for a GN peer)
- `Bluetooth PAN Example` → `NAP Wi-Fi uplink SSID` (NAP with Wi-Fi uplink)
- `Bluetooth PAN Example` → `NAP Wi-Fi uplink password` (NAP with Wi-Fi uplink)
- `Bluetooth PAN Example` → `NAP fallback DNS` (NAP, default `8.8.8.8`; empty string disables fallback)
- `Bluetooth PAN Example` → `ICMP echo count after PAN got IP` (PANU, default `4`)
- `Bluetooth PAN Example` → `ICMP echo timeout (ms)` (PANU, default `1000`)
- `Bluetooth PAN Example` → `HTTP URL for Internet speed test (NAP peer)` (PANU→NAP, default `http://speed.cloudflare.com/__down?bytes=262144`; empty disables)
- `Bluetooth PAN Example` → `Internet speed test download limit` (PANU→NAP, default `262144`)

`sdkconfig.defaults` already selects:

- `Component config` → `LWIP` → `Enable IP forwarding`
- `Component config` → `LWIP` → `Enable NAT`

To support another Ethernet PHY, add an option to the `Ethernet PHY` choice in `main/Kconfig.projbuild` and a new `main/eth_phy_<chip>.c` implementing the `eth_phy_specific_init()` hook declared in `main/eth_phy.h`; `main.c` needs no change.

Press `s` to save and `Esc` to exit after configuration.

### Build and Flash Commands

- Build the example:

```bash
idf.py build
```

- Flash the firmware and run the serial monitor (replace PORT with your port name):

```bash
idf.py -p PORT flash monitor
```

- To exit the monitor, use `Ctrl-]`. That only exits the monitor. The example has no on-device command that exits normally.

## How to Use the Example

### Functionality and Usage

- PANU: keep the peer discoverable under the configured Bluetooth name. The example stops inquiry before `esp_bt_pan_connect()`. After link close, connect or open failure, or an inquiry that ends with no match, it searches again (2 s pause after a natural inquiry stop). After `PAN got IP`, it pings the DHCP gateway and logs `PAN hub reachable` or `PAN hub unreachable`. With a NAP peer, a successful hub reply can download `CONFIG_EXAMPLE_SPEEDTEST_URL` and logs `Internet speed: ...` on success.
- GN: wait for PANU peers. The PAN netif is `192.168.100.1/24`, and the first link starts a DHCP server on that subnet. GN does not forward to an uplink. Losing the last link produces lost-IP.
- NAP: the board brings up the selected uplink (joins the configured access point, or auto-negotiates the Ethernet link), then waits for PANU peers. DNS and NAPT are applied when the uplink gets IPv4, and they are retried when that address changes. The component prefers uplink DNS and uses `fallback_dns` only when uplink DNS is absent. NAPT success is the absence of the component warning `NAP forwarding deferred` plus a PANU `Internet speed:` line when the speed test is enabled.
- A link past `ESP_BT_PAN_MAX_LINKS` prints `PAN link rejected at capacity`, then `PAN stats: dropped_rx_packets=..., dropped_control_events=..., rejected_links=...`, and is disconnected.
- Automatic pairing is enabled. The fixed Classic PIN from the hub default is `0000`, and passkey entry is rejected.
- The PAN netif lease is held for the whole time the device firmware runs. The example has no on-device command for a normal exit, and `Ctrl-]` only exits the monitor. An application that tears this stack down must stop users of the netif, then unsubscribe and close, release the lease, call `esp_bt_pan_deinit()`, and stop and deinitialize the hub.

### Log Output

No hardware monitor capture is included with this example. Confirm a run with the messages printed by `main.c` and the PAN callback.

- After init: `PAN profile and role ready`, then `PAN state=<n>` (expect `ESP_BT_PAN_STATE_ROLE_READY`). GN and NAP also print `PAN netif IP: <ip>, mask: <mask>, gw: <gw>` (default `192.168.100.1/24`).
- PAN IPv4: `PAN got IP: <ip>, mask: <mask>, gw: <gw>` and `PAN lost IP` for the leased PAN netif. PANU uses these lines to show DHCP success after the link opens.
- NAP Wi-Fi uplink: `Wi-Fi STA got IP: <ip>, mask: <mask>, gw: <gw>` and `Wi-Fi STA lost IP`, separate from the PAN `192.168.100.1` address. NAP may also print `NAP fallback DNS: <ip>` or `NAP fallback DNS disabled`. With the Ethernet uplink the equivalent lines are `Ethernet link up: <speed> Mbps <duplex> duplex` / `Ethernet link down` and `Ethernet uplink got IP: ...` / `Ethernet uplink lost IP`.
- PANU: `Searching for peer "<name>"`, then `Selected peer "<name>"`, then `PAN link open, status=ESP_OK`. Searching resumes after link close, connect/open failure, or an inquiry that ends with no match.
- PANU data path: `Start ping <gw>`, then `PAN hub reachable` (or `PAN hub unreachable`). With a NAP peer and a configured speed-test URL: `Internet speed: <bytes> bytes in <ms> ms (<kbit/s> kbit/s), connect <ms> ms` (or `Internet speed test failed: ...`).
- GN prints `GN waiting for PANU peers` before init. NAP prints `NAP waiting for PANU peers, Wi-Fi uplink "<ssid>"` (or `NAP waiting for PANU peers, Ethernet uplink`) before init.

## Troubleshooting

### PAN initialization times out

`esp_bt_pan_init()` logs one of these messages:

- `Initialize failed: Bluetooth hub is not running`
- `Initialize failed: profile readiness timed out after 10000 ms`

### PANU never selects a peer

The compared name is the PANU target Bluetooth name, including case. The defaults match the hub local name: `ESP_PAN_NAP` for NAP and `ESP_PAN_GN` for GN. The peer must be discoverable during the inquiry. Results with an empty name are ignored. The log line for a match is `Selected peer "<name>"`. After an inquiry ends with no match, the example waits 2 s and starts another inquiry.

### NAP clients receive no Internet access

Confirm the uplink has IPv4 and DNS. `sdkconfig.defaults` enables `Component config` → `LWIP` → `Enable IP forwarding` and `Enable NAT`. Set `NAP fallback DNS` when the uplink has no DNS; leave it empty to disable fallback. NAPT success is indicated by the absence of the component warning `NAP forwarding deferred`. When the speed test is enabled, PANU also logs `Internet speed: ...`. `Internet speed test failed: ...` usually means DNS, the uplink, or a URL that is not a direct `http://` response. With the Ethernet uplink, also confirm `Ethernet link up` appears (check the cable and that the network provides DHCP); the uplink netif gets no IPv4 while the link is down.

### The application does not fit in the factory partition

Keep `CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE=y` from `sdkconfig.defaults`.

## Technical Support

For technical support, use the links below:

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [esp-adf issues](https://github.com/espressif/esp-adf/issues)

We will reply as soon as possible.
