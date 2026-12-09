# 蓝牙 PAN 角色

- [English Version](./README.md)
- 例程难度：⭐⭐

## 例程简介

本例程用 `esp_bt_pan` 演示一种 Classic Bluetooth PAN 角色：PANU（PAN User）连接 NAP 或 GN 对端、作为 GN 组网中心，或作为带 Wi-Fi STA 或以太网上行的 NAP。

应用程序初始化 NVS、`esp_netif`、默认事件循环和一台 `esp_bt_hub`，启动 hub，然后调用 `esp_bt_pan_init()`。PANU 从 Classic inquiry 结果里选择对端，并在链路关闭、连接/打开失败，或一次无匹配的 inquiry 结束后继续搜索。GN 和 NAP 等待 PANU 接入，并提供 `192.168.100.1/24`。

### 典型场景

- 把 ESP PANU 连到提供 NAP 或 GN 的手机或另一块开发板。
- 为多个 PANU 提供 GN 子网。
- 通过 Wi-Fi STA 上行提供 NAP 的 DHCP 和 IPv4 转发，或在 ESP32-S31-Function-CoreBoard-1 上通过板载千兆以太网提供。

### 运行机制

`app_main()` 按 `PAN role` 完成初始化，并把 PAN 推进到 `ESP_BT_PAN_STATE_ROLE_READY`；之后 PANU 进入搜索循环，GN 和 NAP 等待 PANU 接入。

```mermaid
flowchart TD
    A["NVS、esp_netif、默认事件循环"] --> B["esp_bt_hub_init()、esp_bt_hub_start()<br/>自动配对 + 角色本地名"]
    B --> C{"PAN role"}
    C -->|"NAP"| D["创建上行网口<br/>Wi-Fi STA，或 EMAC + PHY"]
    C -->|"GN"| E["打印 GN waiting for PANU peers"]
    C -->|"PANU"| F["对端角色 NAP 或 GN"]
    D --> G["esp_bt_pan_init()"]
    E --> G
    F --> G
    G --> H["获取 PAN 网口租约<br/>打印 PAN state，GN 和 NAP 再打印本地 PAN 地址"]
    H --> I["注册 PAN 网口的 IP 事件"]
    I -->|"GN、NAP"| J["等待 PANU 接入，提供 192.168.100.1/24<br/>组件已设为可连接 + general discoverable"]
    I -->|"PANU"| K["打开 hub client，订阅 Classic GAP<br/>启动搜索任务"]
    K --> L["general inquiry，5 × 1.28 s"]
    L --> M{"名称匹配目标？"}
    M -->|"否，inquiry 自然结束"| N["暂停 2 s"]
    N --> L
    M -->|"是"| O["停止 inquiry，esp_bt_pan_connect()"]
    O -->|"打开失败或链路关闭"| L
    O -->|"链路打开"| P["收到 PAN got IP，ping DHCP 网关"]
    P -->|"对端为 NAP 且配置了 URL"| Q["经 NAPT 下载 HTTP 对象<br/>打印 Internet speed"]
```

- NAP 的 `fallback_dns` 在 `esp_bt_hub_init()` 之前解析，空字符串保持为 `0`。
- NAP 的 Wi-Fi 上行在 `esp_bt_pan_init()` 之前注册 `IP_EVENT_STA_GOT_IP` / `IP_EVENT_STA_LOST_IP`。以太网上行的 IPv4 同样以 `IP_EVENT_ETH_GOT_IP` 到达，但属于上行网口，不属于 PAN 网口。
- GAP 和 PAN 回调只通知搜索任务，不自行开始 discovery。
- `ESP_BT_PAN_EVENT_RX_DROPPED` 或 `ESP_BT_PAN_EVENT_LINK_REJECTED` 时，例程打印 `esp_bt_pan_get_stats()`。

## 环境配置

### 硬件要求

- 一块 ESP32 或 ESP32-S31 开发板
- 用于烧录和串口日志的 USB 线
- 一台可被发现的 Classic Bluetooth PAN 对端
- 使用 Wi-Fi 上行的 NAP 模式还需要开发板能够加入的 Wi-Fi 接入点
- 使用以太网上行的 NAP 模式还需要一根接入有 DHCP 网络的网线（引脚默认值按 ESP32-S31-Function-CoreBoard-1）

### 默认 IDF 分支

本例程支持 ESP-IDF release/v6.2 及以后的分支。

本例程不使用 `esp_board_manager`。目标未设置时，`CMakeLists.txt` 把 `IDF_TARGET` 设为 `esp32`。ESP32-S31 通过 `idf.py --preview set-target esp32s31` 选择。

### 软件要求

- PANU：对端的蓝牙名称必须与 `PANU target Bluetooth name` 中的配置一致。默认值随对端角色变化：NAP 为 `ESP_PAN_NAP`，GN 为 `ESP_PAN_GN`。这两个字符串也是 NAP 和 GN 角色的本地名称默认值。
- NAP：上行为 Wi-Fi 时，烧录前在 menuconfig 中填写 Wi-Fi SSID 和密码。Kconfig 里的默认值是占位符。上行为以太网时无需凭据。

## 编译和下载

### 编译准备

编译本例程前，请安装 ESP-IDF release/v6.2 或之后的版本，并在每个终端加载其环境：

```bash
$IDF_PATH/install.sh
. $IDF_PATH/export.sh
```

在 esp-adf 仓库根目录执行：

```bash
cd components/esp_bt_pan/examples/bt_pan
idf.py set-target esp32
```

ESP32-S31：

```bash
idf.py --preview set-target esp32s31
```

`sdkconfig.defaults` 打开 Bluedroid、仅 BR/EDR 的控制器模式、`CONFIG_BT_CLASSIC_ENABLED`、`CONFIG_BT_PAN_ENABLED`、软件共存、`CONFIG_LWIP_IP_FORWARD`、`CONFIG_LWIP_IPV4_NAPT` 和 `CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE`。Kconfig 的默认角色是 PANU。

在干净的构建目录上从 GN 或 NAP 默认文件开始：

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.gn" set-target esp32
```

```bash
idf.py -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.nap" set-target esp32
```

ESP32-S31 使用同一组默认文件：`idf.py --preview -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.gn" set-target esp32s31`（或 `sdkconfig.defaults.nap`）。要选择以太网上行，请在 menuconfig 中把 `NAP uplink interface` 切到 `Ethernet`（等效 sdkconfig 行：`CONFIG_EXAMPLE_UPLINK_ETHERNET=y`）。PHY 型号和 GPIO 默认值按 ESP32-S31-Function-CoreBoard-1 给出；其他开发板通过 `Ethernet PHY` 选项和例程菜单下的以太网 GPIO 配置项适配。

### 项目配置

```bash
idf.py menuconfig
```

`Bluetooth PAN Example` 是顶层菜单：

- `Bluetooth PAN Example` → `PAN role`
  - `PANU client`
  - `NAP with Wi-Fi or Ethernet uplink`
  - `GN hub`
- `Bluetooth PAN Example` → `NAP uplink interface`（NAP）
  - `Wi-Fi station`（默认）
  - `Ethernet`（EMAC 需支持 1000M，目前即 ESP32-S31；PHY 型号和引脚在下面配置）
- `Bluetooth PAN Example` → `Ethernet PHY`（NAP 且上行为以太网；目前为 `YT8531`）
- `Bluetooth PAN Example` → 以太网配置（NAP 且上行为以太网）：`Ethernet PHY address`（默认 `-1` 自动检测）、`Ethernet PHY reset GPIO number`（7）、`SMI MDC GPIO number`（5）、`SMI MDIO GPIO number`（6），以及 RGMII 信号 GPIO：`TX_CTL`（12）、`TXD0`-`TXD3`（8-11）、`TX_CLK`（13）、`RX_CLK`（14）、`RX_CTL`（15）、`RXD0`-`RXD3`（19、18、17、16）、`PHY reference clock`（-1）。默认值按 ESP32-S31-Function-CoreBoard-1；自定义开发板请按原理图修改。
- `Bluetooth PAN Example` → `Local Bluetooth device name`（默认随角色变化：PANU 为 `ESP_BT_PAN`，NAP 为 `ESP_PAN_NAP`，GN 为 `ESP_PAN_GN`）
- `Bluetooth PAN Example` → `PANU peer role` → `NAP` 或 `GN`（PANU）
- `Bluetooth PAN Example` → `PANU target Bluetooth name`（PANU；对端为 NAP 时默认 `ESP_PAN_NAP`，对端为 GN 时默认 `ESP_PAN_GN`）
- `Bluetooth PAN Example` → `NAP Wi-Fi uplink SSID`（NAP 且上行为 Wi-Fi）
- `Bluetooth PAN Example` → `NAP Wi-Fi uplink password`（NAP 且上行为 Wi-Fi）
- `Bluetooth PAN Example` → `NAP fallback DNS`（NAP，默认 `8.8.8.8`；空字符串关闭后备 DNS）
- `Bluetooth PAN Example` → `ICMP echo count after PAN got IP`（PANU，默认 `4`）
- `Bluetooth PAN Example` → `ICMP echo timeout (ms)`（PANU，默认 `1000`）
- `Bluetooth PAN Example` → `HTTP URL for Internet speed test (NAP peer)`（PANU→NAP，默认 `http://speed.cloudflare.com/__down?bytes=262144`；空字符串关闭）
- `Bluetooth PAN Example` → `Internet speed test download limit`（PANU→NAP，默认 `262144`）

`sdkconfig.defaults` 已经选中：

- `Component config` → `LWIP` → `Enable IP forwarding`
- `Component config` → `LWIP` → `Enable NAT`

要支持其他以太网 PHY，在 `main/Kconfig.projbuild` 的 `Ethernet PHY` choice 里加一个选项，并新增实现 `main/eth_phy.h` 中 `eth_phy_specific_init()` 钩子的 `main/eth_phy_<chip>.c`；`main.c` 无需改动。

配置完成后按 `s` 保存，然后按 `Esc` 退出。

### 编译与烧录

- 编译示例程序：

```bash
idf.py build
```

- 烧录程序并运行 monitor 工具来查看串口输出（替换 PORT 为端口名称）：

```bash
idf.py -p PORT flash monitor
```

- 退出调试界面使用 `Ctrl-]`。该快捷键只退出 monitor。例程没有设备侧的正常退出命令。

## 如何使用例程

### 功能和用法

- PANU：让对端以配置的蓝牙名称保持可被发现。例程在 `esp_bt_pan_connect()` 之前停止 inquiry。链路关闭、连接或打开失败，或一次无匹配的 inquiry 结束后会再次搜索（inquiry 自然结束时先暂停 2 s）。收到 `PAN got IP` 后会 ping DHCP 网关，并打印 `PAN hub reachable` 或 `PAN hub unreachable`。对端为 NAP 时，hub 有应答后可下载 `CONFIG_EXAMPLE_SPEEDTEST_URL`，成功则打印 `Internet speed: ...`。
- GN：等待 PANU。PAN 网口为 `192.168.100.1/24`，第一条链路会在该子网启动 DHCP server。GN 不向上行转发。失去最后一条链路会产生 lost-IP。
- NAP：开发板先建立所选上行（加入配置的接入点，或完成以太网自协商），然后等待 PANU。上行获得 IPv4 后应用 DNS 和 NAPT，地址变化时会重试。组件优先使用上行 DNS，仅在上行没有 DNS 时使用 `fallback_dns`。NAPT 成功的标志是没有组件警告 `NAP forwarding deferred`；启用测速时还要看到 PANU 的 `Internet speed:`。
- 超过 `ESP_BT_PAN_MAX_LINKS` 的链路会打印 `PAN link rejected at capacity`，随后打印 `PAN stats: dropped_rx_packets=..., dropped_control_events=..., rejected_links=...`，并被断开。
- 自动配对已启用。主机默认的固定 Classic PIN 是 `0000`，并拒绝 passkey 输入。
- PAN 网口租约覆盖设备固件的整个运行期。例程没有设备侧的正常退出命令，`Ctrl-]` 只退出 monitor。实际应用拆除该协议栈时，必须先停止网口的使用者，然后取消订阅并关闭，释放租约，调用 `esp_bt_pan_deinit()`，再停止并反初始化 hub。

### 日志输出

本例程没有附带硬件监视器采集。用 `main.c` 和 PAN 回调打印的消息确认运行结果。

- 初始化后：`PAN profile and role ready`，然后是 `PAN state=<n>`（期望为 `ESP_BT_PAN_STATE_ROLE_READY`）。GN 和 NAP 还会打印 `PAN netif IP: <ip>, mask: <mask>, gw: <gw>`（默认 `192.168.100.1/24`）。
- PAN IPv4：租约 PAN 网口的 `PAN got IP: <ip>, mask: <mask>, gw: <gw>` 和 `PAN lost IP`。PANU 用这些行显示链路打开后的 DHCP 成功。
- NAP Wi-Fi 上行：`Wi-Fi STA got IP: <ip>, mask: <mask>, gw: <gw>` 和 `Wi-Fi STA lost IP`，与 PAN 的 `192.168.100.1` 地址分开。NAP 还可能打印 `NAP fallback DNS: <ip>` 或 `NAP fallback DNS disabled`。以太网上行的对应日志是 `Ethernet link up: <speed> Mbps <duplex> duplex` / `Ethernet link down` 和 `Ethernet uplink got IP: ...` / `Ethernet uplink lost IP`。
- PANU：`Searching for peer "<name>"`，然后是 `Selected peer "<name>"`，再是 `PAN link open, status=ESP_OK`。链路关闭、连接/打开失败，或一次无匹配的 inquiry 结束后会继续搜索。
- PANU 数据通路：`Start ping <gw>`，然后是 `PAN hub reachable`（或 `PAN hub unreachable`）。对端为 NAP 且配置了测速 URL 时，还会出现 `Internet speed: <bytes> bytes in <ms> ms (<kbit/s> kbit/s), connect <ms> ms`（或 `Internet speed test failed: ...`）。
- GN 在 init 之前打印 `GN waiting for PANU peers`。NAP 在 init 之前打印 `NAP waiting for PANU peers, Wi-Fi uplink "<ssid>"`（以太网上行为 `NAP waiting for PANU peers, Ethernet uplink`）。

## 故障排除

### PAN 初始化超时

`esp_bt_pan_init()` 会打印下面其中一条：

- `Initialize failed: Bluetooth hub is not running`
- `Initialize failed: profile readiness timed out after 10000 ms`

### PANU 一直没有选中对端

比较的名称是 PANU 目标蓝牙名称，区分大小写。默认值与 hub 本地名称一致：NAP 为 `ESP_PAN_NAP`，GN 为 `ESP_PAN_GN`。inquiry 期间对端必须可被发现。空名称的结果会被忽略。匹配时的日志是 `Selected peer "<name>"`。一次 inquiry 无匹配结束后，例程等待 2 s 再开始下一次 inquiry。

### NAP 客户端无法访问外网

确认上行已有 IPv4 和 DNS。`sdkconfig.defaults` 打开了 `Component config` → `LWIP` → `Enable IP forwarding` 和 `Enable NAT`。上行没有 DNS 时设置 `NAP fallback DNS`；留空则关闭后备 DNS。NAPT 成功的标志是没有组件警告 `NAP forwarding deferred`，以及（启用时）PANU 打印 `Internet speed:`。`Internet speed test failed: ...` 通常是 DNS、上行或 URL 不是直接的 `http://` 响应。使用以太网上行时，还需确认出现了 `Ethernet link up`（检查网线和网络是否提供 DHCP）；链路断开期间上行网口不会获得 IPv4。

### 应用程序放不进 factory 分区

保留 `sdkconfig.defaults` 中的 `CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE=y`。

## 技术支持

请按照下面的链接获取技术支持：

- 技术支持参见 [esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求：[esp-adf issues](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
