# ESP 蓝牙 PAN

- [English](./README.md)

`esp_bt_pan` 把 ESP-IDF Classic Bluetooth PAN Profile 接到 `esp-netif`。它通过同步生命周期和有界 worker 支持 PANU（PAN User）、GN（Group Ad-hoc Network）和 NAP（Network Access Point）。应用程序初始化并启动单例 `esp_bt_hub`。PAN 拥有自己的 Profile、worker、队列、RX 缓冲池，以及它创建的 PAN 网口。

组件要求 ESP-IDF release/v6.2 及以上，并且提供 `esp_pan_api.h` 和 `CONFIG_BT_PAN_ENABLED`。

## 功能特性

- 在 Bluedroid Classic 上支持 PANU、GN、NAP。NimBLE 没有 BNEP/PAN 路径。
- `esp-netif` 模式包括 `ESP_BT_PAN_NETIF_PANU`（DHCP client）、`ESP_BT_PAN_NETIF_GN`（静态 hub 地址和 DHCP server）、`ESP_BT_PAN_NETIF_NAP`（DHCP server 和 NAPT）、`ESP_BT_PAN_NETIF_NONE` 和 `ESP_BT_PAN_NETIF_AUTO`。
- `ip_info.ip.addr` 为 0 时，GN 和 NAP 默认地址为 `192.168.100.1/24`。第一条链路打开后，两者都在该子网提供 DHCP。GN 不向上行转发。GN 和 NAP 还会把主机扫描模式设为可连接和 `ESP_BT_HUB_DISCOVERABLE_GENERAL`。
- 同步的 `esp_bt_pan_init()` / `esp_bt_pan_deinit()`。默认超时为 `ESP_BT_PAN_INIT_TIMEOUT_MS` 和 `ESP_BT_PAN_DEINIT_TIMEOUT_MS`（10000 ms）。
- 状态为 `ESP_BT_PAN_STATE_UNINITIALIZED`、`ESP_BT_PAN_STATE_INIT_SUBMITTED`、`ESP_BT_PAN_STATE_PROFILE_READY`、`ESP_BT_PAN_STATE_ROLE_READY`、`ESP_BT_PAN_STATE_DEINIT_SUBMITTED` 和 `ESP_BT_PAN_STATE_FAULT`。
- Worker 栈 `ESP_BT_PAN_WORKER_STACK_SIZE`（4096），优先级 `ESP_BT_PAN_WORKER_PRIORITY`（5），控制队列 `ESP_BT_PAN_EVENT_QUEUE_SIZE`（12），RX 缓冲池 `ESP_BT_PAN_RX_POOL_SIZE`（4）。
- 最多 `ESP_BT_PAN_MAX_LINKS`（4）条链路。超出后成功打开的链路会上报 `ESP_BT_PAN_EVENT_LINK_REJECTED` 并被断开。
- `esp_bt_pan_connect()` 以本地角色为发起方、对端角色为接受方。支持的组合是 PANU 到 PANU、PANU 到 GN、PANU 到 NAP、GN 到 PANU、NAP 到 PANU。其余组合在调用协议栈之前返回 `ESP_ERR_INVALID_ARG`。协议栈只允许一条本地角色为 PANU 的连接。
- 带 generation 检查的网口租约最多 `ESP_BT_PAN_MAX_NETIF_LEASES`（4）个，接口为 `esp_bt_pan_netif_lease_acquire()`、`esp_bt_pan_netif_lease_get()` 和 `esp_bt_pan_netif_lease_release()`。
- NAP 上行网口是应用拥有的 `esp_netif_t`，填在 `config.netif.uplink_netif`。该网口获得 IPv4 后，PAN 刷新 DNS 和 NAPT。`fallback_dns` 为 0 时关闭后备 DNS。
- `esp_bt_pan_get_stats()` 提供 `dropped_rx_packets`、`dropped_control_events` 和 `rejected_links`。

基础配置：

```text
CONFIG_BT_ENABLED=y
CONFIG_BT_BLUEDROID_ENABLED=y
CONFIG_BT_CLASSIC_ENABLED=y
CONFIG_BT_PAN_ENABLED=y
```

NAP 转发外网还需：

```text
CONFIG_LWIP_IP_FORWARD=y
CONFIG_LWIP_IPV4_NAPT=y
```

## 快速开始

应用程序先初始化 NVS、`esp_netif`、默认事件循环和 `esp_bt_hub`，再启动 hub，然后初始化 PAN。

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

先释放 PAN，再停止 hub，这样 Classic 扫描模式投票会在 hub 仍处于运行状态时被清掉：

```c
ESP_ERROR_CHECK(esp_bt_pan_deinit());
ESP_ERROR_CHECK(esp_bt_hub_stop());
ESP_ERROR_CHECK(esp_bt_hub_deinit());
```

`esp_bt_pan_init()` 仅在 Profile 初始化和角色注册都完成后返回 `ESP_OK`。`esp_bt_pan_connect()` 和 `esp_bt_pan_disconnect()` 仅在 `ESP_BT_PAN_STATE_ROLE_READY` 下执行。

PANU 到 PANU 时，应用自行配置两端 IP。默认 PANU DHCP client 在这条链路上不会获得地址。

PANU 的设备发现由应用完成。订阅 Classic GAP，用 `esp_bt_hub_classic_inquiry_result_parse()` 解析 `ESP_BT_GAP_DISC_RES_EVT`，停止发现 lease，再调用 `esp_bt_pan_connect()`。

带上行网口的 NAP：

```c
config.pan_cfg.role = ESP_PAN_ROLE_NAP;
config.netif.mode = ESP_BT_PAN_NETIF_NAP;
config.netif.uplink_netif = wifi_sta_netif;
```

`wifi_sta_netif` 由应用创建并连接。上行网口没有 DNS 而产品需要地址时，设置 `config.netif.fallback_dns`。把 `config.netif.mode` 设为 `ESP_BT_PAN_NETIF_NONE` 可跳过网口创建。

## 注意事项

- BTC 回调把控制事件复制到有界队列，把 RX 帧复制到 4 槽缓冲池。它不调用 `esp-netif`，不执行清理，也不调用应用回调。这些工作由 PAN worker 完成。
- 应用回调运行在 PAN worker 上，必须在返回前结束，不得阻塞。`esp_bt_pan_event_data_t` 只在回调返回前有效。
- 从 PAN worker 或 BTC 回调调用 `esp_bt_pan_init()` 和 `esp_bt_pan_deinit()` 会得到 `ESP_ERR_INVALID_STATE`。
- RX 缓冲池或 RX 队列满时丢弃该包，并增加 `dropped_rx_packets`。控制队列溢出会进入 `ESP_BT_PAN_STATE_FAULT`：初始化期间由 worker 立即回滚；`ROLE_READY` 之后上报一次 `ESP_BT_PAN_EVENT_FAULT`，资源保留到 `esp_bt_pan_deinit()` 在 `ESP_BT_PAN_STATE_DEINIT_SUBMITTED` 下上报 `ESP_BT_PAN_EVENT_STOPPED`。
- `esp_bt_pan_deinit()` 等待 RX 缓冲池排空期间，worker 会持续排空 RX 队列；等待期间到达的 RX 帧会被释放并静默丢弃。
- `ESP_BT_PAN_EVENT_STOPPED` 在 Profile、PAN 网口和 hub client 释放之后触发，此时状态为 `ESP_BT_PAN_STATE_DEINIT_SUBMITTED`。worker、队列和 RX 缓冲池保留到回调返回，并在 `esp_bt_pan_deinit()` 返回前销毁。`ESP_BT_PAN_EVENT_STOPPED` 之后不会再投递任何 PAN 事件；迟到的链路关闭或数据指示等协议栈残留会被静默丢弃。
- 仍持有网口租约时，反初始化会被拒绝。旧租约不能解析到后来一次 `esp_bt_pan_init()` 创建的网口。
- DNS 和 NAPT 在每一步都成功之前保持未就绪，上行 IPv4 信息变化时会重试。
- BNEP 大流量与 A2DP、HFP 共享 BR/EDR 空口。控制、遥测和少量 HTTP 下音频保持稳定。大流量下载会造成可闻的欠载。

## SoC 兼容性

- 支持的配置是打开 Classic Bluetooth 和 `CONFIG_BT_PAN_ENABLED` 的 Bluedroid。

## FAQ

**为什么 `esp_bt_pan_init()` 会超时？**

日志为 `Initialize failed: profile readiness timed out after %u ms` 或 `Initialize failed: Bluetooth hub is not running`。先调用 `esp_bt_hub_init()` 和 `esp_bt_hub_start()`，并打开 Bluedroid Classic 和 `CONFIG_BT_PAN_ENABLED`。默认等待 10000 ms。就绪超时后状态为 `ESP_BT_PAN_STATE_FAULT`，已接受的 profile 不会被取消。在 `esp_bt_hub_stop()` 或下一次 `esp_bt_pan_init()` 之前必须调用 `esp_bt_pan_deinit()`。

**为什么 NAP 客户端无法访问外网？**

Wi-Fi STA 上行网口必须已有 IPv4 和 DNS，并且打开 `CONFIG_LWIP_IP_FORWARD` 与 `CONFIG_LWIP_IPV4_NAPT`。组件没有内置公共 DNS 地址。上行网口未提供 DNS 时设置 `config.netif.fallback_dns`。

**为什么 PAN 已连接时音频欠载？**

BNEP 和 A2DP 共用一条 BR/EDR ACL。播放音频时降低 PAN 吞吐量。

**为什么应用仍在使用 PAN 网口时反初始化失败？**

调用 `esp_bt_pan_deinit()` 之前要先调用 `esp_bt_pan_netif_lease_release()`。返回的 `esp_netif_t *` 在整个使用期间都要持有租约。
