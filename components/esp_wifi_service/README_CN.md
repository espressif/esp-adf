# Wi-Fi Service

- [English Version](./README.md)

## 概述

`esp_wifi_service` 是面向 Espressif 设备的产品级 Wi-Fi 服务组件，用于把设备联网流程中的配置保存、配网交互、自动连接、网络选择和质量探测统一到同一套服务接口中。应用使用该模块后，不需要分别维护凭据存储、SoftAP/Web 配网、BluFi 配网、断线重连和多 AP 选择逻辑，可以更快构建稳定、可维护、便于现场运维的联网产品，缩短从原型验证到量产落地的开发周期。

- **Profile 管理**：维护多组 Wi-Fi 凭据，支持新增、更新、启用、禁用、删除和清理，并通过统一 profile manager 供配网与连接选择共享
- **可替换存储介质**：支持 NVS、文件系统、双分区 raw flash 或用户自定义存储适配层，并可通过加密回调保护已保存凭据
- **多通道配网**：支持 HTTP SoftAP/Web UI、DNS captive portal、BluFi、Network Provisioning（`espressif/network_provisioning`），以及应用自定义配网流程，所有通道都可以写入共享 profile
- **自动启动策略**：服务启动时会根据是否存在已启用配置，自动进入连接选择流程或启动已配置的配网流程
- **智能选择与切换**：根据用户优先级、RSSI、历史连通性、临时黑名单等因素选择更合适的 SSID/BSSID，并在断线或链路退化后重新评估
- **直接连接请求**：保存或更新指定 profile 后请求 selector 立即连接该 SSID，并可选择等待 STA 获取 IP
- **网络质量探测**：支持连通性、延迟和吞吐退化判断，处理“已连接 Wi-Fi 但业务不可用”的场景
- **服务化事件与 API**：通过统一的服务生命周期和事件机制上报连接、配网、凭据、STA 配置和错误状态，便于应用层统一订阅和控制

## MCP Tool 支持

同时启用 `CONFIG_ESP_MCP_ENABLE` 和 `CONFIG_WIFI_SERVICE_MCP_ENABLE` 后，组件会编译 MCP tool handler，可注册到 `esp_service_manager`，并通过现有 `esp_service` MCP server 及其 transport 对外提供远程状态查询和管理操作。

当前提供的工具：

- `esp_wifi_service_get_status`：返回 service 状态、STA 连接信息、IP 信息、配网状态和 profile 数量
- `esp_wifi_service_list_profiles`：列出已保存 profile，不返回密码
- `esp_wifi_service_add_profile`：按 SSID 新增或更新一个已保存 profile
- `esp_wifi_service_set_profile_enabled`：按 SSID 启用或禁用一个 profile
- `esp_wifi_service_delete_profile`：按索引或 SSID 删除一个 profile
- `esp_wifi_service_clear_profiles`：清空所有已保存 profile
- `esp_wifi_service_prov_start`：启动已配置的配网实例
- `esp_wifi_service_prov_stop`：停止正在运行的配网实例
- `esp_wifi_service_request_reeval`：请求 selector 执行一次扫描和重新评估
- `esp_wifi_service_request_connect`：保存或更新一个 profile，并请求立即连接该 SSID；参数包括 `ssid`，以及可选的 `password`、`priority` 和 `wait_sec`

MCP 工具响应不会暴露已保存密码。如果应用将 MCP transport 暴露到可信调试通道之外，应自行增加鉴权和传输安全策略。

## WiFi Profile 存储

Profile 存储支持多种存储介质，常见包括：

- NVS
- 文件系统
- 双分区原始 flash
- 用户自定义存储适配层

支持的安全类型：密码为空的 profile 匹配 Open 和 OWE（Enhanced Open）网络，带密码的 profile 匹配 WPA/WPA2/WPA3 Personal 网络；不支持 WEP 和 Enterprise（802.1X）网络，选择器不会选中这类网络。

### 可选加密存储

存储层支持加密回调：

- 可在写入前加密、读取后解密
- 可配置额外冗余空间，用于处理加密后体积增长

若不配置 `crypto` 接口，则配置信息将按明文存储。

## WiFi 配网

配网支持多种通道并行启用：

- 网页方式（HTTP + Web UI）
- 蓝牙方式（BluFi）
- Network Provisioning（`espressif/network_provisioning`，SoftAP 或 BLE）

服务启动时，如果存在至少一个已启用的配置，则启动连接流程；否则启动所有已配置的配网流程。

### BluFi

BLUFI 通道用于手机侧蓝牙配网，典型流程是：

- 手机发送网络信息
- 设备尝试连接并上报状态
- 凭据保存到共享的 profile 管理器
- 配网停止后，服务重新启动 selector 逻辑

BLUFI 凭据提交会通过 service 事件上报：

- `ESP_WIFI_SERVICE_EVENT_PROV_CREDENTIAL_RECEIVED`： 返回接收到的 WiFi 信息
- `ESP_WIFI_SERVICE_EVENT_PROV_ERROR`：应用或保存凭据失败时触发
- `esp_wifi_service_prov_send()` 可向已连接的 BLUFI peer 发送自定义数据；HTTP 配网当前对
  下行 peer 数据返回 `ESP_ERR_NOT_SUPPORTED`

`CONFIG_WIFI_SERVICE_PROV_BLUFI_ENABLE` 依赖 ESP-BLUFI 协议栈（`BT_BLE_BLUFI_ENABLE` 或 `BT_NIMBLE_BLUFI_ENABLE`）和 `esp_bt_hub`：在 `esp_bt_hub_init()` 之后、`esp_bt_hub_start()` 之前调用 `esp_wifi_service_prov_blufi_hub_prepare()`，在 `esp_bt_hub_stop()` 之前停止 BLUFI，并在 `esp_bt_hub_deinit()` 之前调用 `esp_wifi_service_prov_blufi_hub_release()`。如果当前构建中 BLUFI 不可用，HTTP 配网仍可独立使用。

启用 `WIFI_SERVICE_PROV_BLUFI_BLE_SMP_ENABLE` 时，请将 hub 配置中的 `pairing_auto_reply` 设为 false；否则 hub 会在 BLUFI GAP handler 拒绝之前接受数值比较请求，削弱 MITM 保护。

### HTTP API

HTTP 配网会启动 SoftAP、DNS captive portal 辅助功能、HTTP server、周期性扫描缓存，以及默认或自定义 Web UI。未配置 SoftAP SSID 时，默认名称为 `ESP_SVC_XXXXXX`，其中 `XXXXXX` 来自设备 SoftAP MAC 地址。SoftAP 密码须为 8..63 个可打印 ASCII 字符：空字符串表示开放热点，无效取值会使启动以 `ESP_ERR_INVALID_ARG` 失败。它提供状态查询、配置管理、扫描结果和停止配网 API。

#### 默认 API

默认 API 前缀为 `/prov`，注册以下 API：

- `GET /prov/status`
  - 返回 HTTP 配网和 STA 状态
  - 响应示例：`{"agent":"http","running":true,"connected":true,"ssid":"Office","bssid":"aa:bb:cc:dd:ee:ff","rssi":-45,"ip":"192.168.4.2","netmask":"255.255.255.0","gw":"192.168.4.1"}`
  - 字段：
    - `agent`：配网通道名称，默认为 `http`
    - `running`：HTTP 配网通道是否正在运行
    - `connected`：STA 是否已关联到 AP
    - `ssid`、`bssid`、`rssi`：已连接时的当前 AP 信息
    - `ip`、`netmask`、`gw`：当前 STA IPv4 信息
- `GET /prov/profiles`
  - 返回已保存的配置列表
  - 响应示例：`{"count":2,"profiles":[{"index":0,"ssid":"Office","priority":10,"enabled":true}]}`
  - 字段：
    - `count`：已保存配置数量
    - `profiles[]`：配置数组
    - `index`：配置索引，可用于后续删除操作
    - `ssid`：网络名称
    - `priority`：用户优先级（`0~20`，数值越大越优先）
    - `enabled`：该配置是否参与自动选择
- `POST /prov/profiles`
  - 先连接提交的 AP，连接成功后添加或更新凭据
  - 要求 `Content-Type: application/json`
  - 请求字段：
    - `ssid`（必填）：目标网络名称；空值会返回错误，超过 32 字节返回 `400`
    - `password`（可选）：网络密码；开放网络可为空字符串，超过 64 字节返回 `400`
    - `priority`（可选）：优先级；超出范围的值会被限制到 `0~20`
  - JSON 请求示例：`{"ssid":"Office","password":"12345678","priority":10}`
  - 成功响应包含当前状态：`{"result":"ok","message":"Connected and profile saved.","status":{...}}`
- `DELETE /prov/profiles?ssid=...` 或 `DELETE /prov/profiles?index=...`
  - 按 SSID 或索引删除一个配置
  - 参数：
    - `ssid`：按网络名称删除，取值需 URL 编码（与 `index` 互斥）
    - `index`：按配置索引删除（与 `ssid` 互斥）
  - 成功响应：`{"result":"ok"}`
- `POST /prov/profiles/clear`
  - 清空所有已保存配置
  - 成功响应：`{"result":"ok"}`
- `POST /prov/profiles/enabled`
  - 启用或禁用指定配置
  - 要求 `Content-Type: application/json`
  - JSON 示例：`{"ssid":"Office","enabled":true}`
  - 字段：
    - `ssid`：目标网络名称
    - `enabled`：布尔值；`true` 表示启用，`false` 表示禁用
  - 成功响应：`{"result":"ok"}`
- `POST /prov/credentials`
  - 当前实现未注册该 API。请使用 `POST /prov/profiles`
- `GET /prov/scan_result`
  - 返回配网通道周期性非阻塞扫描得到的缓存扫描结果
  - 结果按 RSSI 排序，并按 SSID 去重，保留信号更强的条目
  - 响应示例：`{"aps":[{"ssid":"Office","rssi":-45,"channel":1,"encrypted":true}]}`
  - 字段：
    - `aps[]`：扫描结果数组
    - `ssid`：网络名称
    - `rssi`：信号强度，单位 dBm（越接近 0 通常越好）
    - `channel`：AP 信道号
    - `encrypted`：AP 认证模式是否非开放
- `POST /prov/stop`
  - 异步结束当前 HTTP 配网流程
  - 成功响应：`{"result":"ok"}`

JSON 是通用响应格式。凭据提交当前仅接受 JSON。

说明：

- 为避免阻塞 `httpd` 任务并防止多个模块竞争消费扫描结果，Wi-Fi service scan agent 统一负责非阻塞 driver 扫描。HTTP 配网会在 scan callback 中拷贝结果到自己的 AP 记录缓存，再用于响应 `GET /prov/scan_result`
- 默认启用 captive portal 友好行为：常见系统连通性检测 URL 会重定向到入口页面，SoftAP DNS 响应会指向设备自身

#### 自定义 API

除默认 API 外，也可以注册业务路由：

- 在服务启动时挂载自定义 handler
- 复用同一个 HTTP server 上下文
- 适用于设备信息、诊断、区域配置等 API

简单示例（在默认配网 server 上追加一个自定义路由）：

```c
#include "esp_http_server.h"

static esp_err_t app_version_get(httpd_req_t *req)
{
    (void)req;
    return httpd_resp_sendstr(req, "{\"version\":\"1.0.0\"}");
}

static esp_err_t app_register_http_routes(void *httpd_handle, void *user_ctx)
{
    (void)user_ctx;
    httpd_handle_t server = (httpd_handle_t)httpd_handle;

    httpd_uri_t version_uri = {
        .uri = "/app/version",
        .method = HTTP_GET,
        .handler = app_version_get,
        .user_ctx = NULL,
    };
    return httpd_register_uri_handler(server, &version_uri);
}

esp_wifi_service_prov_http_config_t http_cfg = {
    .name = "http",
    .register_cb = app_register_http_routes,
    .register_ctx = app_ctx,  // 可选用户上下文
};
```

### Web UI

Web UI 与 HTTP 通道配合使用，提供浏览器端交互。

#### 默认 Web UI

默认页面提供从扫描到凭据提交的完整流程：

- 扫描并选择可见网络
- 填写并提交凭据
- 查看和管理已保存配置
- 查看状态并主动停止配网

当 `CONFIG_WIFI_SERVICE_PROV_HTTP_DEFAULT_WEBUI_ENABLE` 启用且未提供 `esp_wifi_service_prov_web_ui_config_t.data` 时，会使用内置页面。

#### 自定义 Web UI

可以替换为自定义页面资源：

- 指定页面内容和挂载路径
- 指定 content type
- 保持与默认 API 契约兼容，尤其是 `POST /prov/profiles` 和 `GET /prov/scan_result`

简单示例（Hello World 页面调用上面的 `GET /app/version`）：

```c
static const char hello_world_web_ui[] =
    "<!doctype html><html><body>"
    "<h1>Hello World</h1>"
    "<p id='ver'>loading...</p>"
    "<script>"
    "fetch('/app/version').then(r=>r.json()).then(d=>{"
    "document.getElementById('ver').textContent='version: '+(d.version||'unknown');"
    "}).catch(()=>{document.getElementById('ver').textContent='version: request failed';});"
    "</script>"
    "</body></html>";

esp_wifi_service_prov_http_config_t http_cfg = {
    .name = "http",
    .web_ui = {
        .data = (const uint8_t *)hello_world_web_ui,
        .data_len = sizeof(hello_world_web_ui) - 1,
        .path = "/",
        .content_type = "text/html",
    },
};
```

### Network Provisioning

`CONFIG_WIFI_SERVICE_PROV_NETWORK_ENABLE` 会编译一个可选的 Network Provisioning agent，封装 Component Registry 组件 `espressif/network_provisioning` 的 manager（`network_prov_mgr_*`）。`esp_wifi_service_prov_network_create()` 选择传输 scheme（SoftAP 或 BLE）、安全版本（0、1 或 2）、版本 1 的 PoP、版本 2 的 SRP 用户名/密码或 salt/verifier，以及 service name（SoftAP SSID 或 BLE 设备名，为 NULL 时使用 `PROV_XXXXXX`，来自 station MAC 地址）。被接受的凭据会以 `default_priority` 作为已启用 profile 添加并标记为最近可用，station 获取 IP 后 manager 自行停止。被拒绝的凭据会派发配网错误事件，并重置 manager 状态，以便在同一会话中应用下一条凭据。启动和停止与其他 agent 一样通过 `esp_wifi_service_start_provisioning()` / `esp_wifi_service_stop_provisioning()` 进行；`esp_wifi_service_prov_network_destroy()` 释放 manager、`IP_EVENT_STA_GOT_IP` handler 和它创建的 SoftAP netif，并在 manager 仍在运行时保留实例，以便重试调用。未编译的 scheme 或安全版本会以 `ESP_ERR_NOT_SUPPORTED` 失败。对于 BLE scheme，`ble.service_uuid` 替换默认的 GATT service UUID，`ble.mfg_data` 配合 `ble.mfg_data_len` 在 scan response 中加入制造商数据；后者在进程内保持生效，之后未设置它的 agent 仍会广播该数据。

### 自定义配网流程

如果不使用内置交互通道，也可以在应用层实现自己的配网流程：

- 收集凭据并写入 profile storage
- 按需启动或停止配网通道
- 后续由 selector 逻辑接管连接和切换

常用服务 API：

- `esp_wifi_service_start_provisioning()` / `esp_wifi_service_stop_provisioning()`
- `esp_wifi_service_is_provisioning_running()`
- `esp_wifi_service_request_connect()` 会保存或更新指定 profile，按需停止配网、启动 selector，并请求立即连接该 SSID。`wait_sec` 设为 `0` 时在请求被接受后返回，设为非零值时会等待 STA 获取 IP 直到超时。
- `esp_wifi_service_request_connect_ex()` 可为每次直连指定总尝试次数。所有尝试共用一个等待时限，次数耗尽时提前返回。
- 可以通过 `esp_wifi_service_profile_mgr_add()`、`esp_wifi_service_profile_mgr_delete()` 及相关 profile manager API 直接写入配置

## WiFi 选择与切换

WiFi 选择与切换用于解决设备在多网络环境中的自动连接问题。设备可能保存了家庭、办公室、热点等多组 WiFi 配置，也可能在同一 SSID 下看到多个 AP。该模块会在合适的时机重新评估可用网络，尽量让设备连接到更稳定、更符合用户偏好的 AP。

典型触发场景包括：

- 信号变差
- 当前网络访问外部服务失败
- 网络延迟持续偏高
- 实际吞吐低于预期
- 设备断开后需要重新寻找可用网络

### 候选排序

重评估时，系统会扫描周围 AP，并只保留能匹配已保存且已启用配置的候选项。候选网络会按业务优先级排序，而不是简单选择信号最强的 AP。

排序时主要考虑：

- 用户配置的优先级，适合表达“优先连公司网络”或“优先连主路由”等偏好
- 当前 AP 信号质量，避免连接到过弱或不稳定的网络
- 最近一次可正常访问网络的配置，减少反复尝试明显不可用网络
- 临时黑名单，避开刚刚发生探测失败或质量退化的 BSSID

排序完成后，系统按当前连接状态执行不同动作：

- 如果设备尚未连接 WiFi，则直接连接最佳候选
- 如果当前连接已经是最佳候选，则保持当前连接
- 如果发现更合适的 AP，则先断开当前连接，再连接新候选
- 如果候选网络没有明显优势，则保持当前连接，避免频繁切换

应用也可以调用 `esp_wifi_service_request_connect()` 跳过一次扫描和重新评估流程。该直接连接请求仍然使用共享 profile manager 和 selector 状态，但会立即应用指定的已保存 SSID。它适用于命令行工具、配置流程，或远程管理侧已经明确目标 AP 的场景。

### 指定 SSID 的有限重试

```c
const esp_wifi_service_connect_cfg_t cfg = {
    .ssid = ssid,
    .password = password,
    .prio = 5,
    .max_attempts = 3,
    .wait_sec = 15,
};
esp_err_t ret = esp_wifi_service_request_connect_ex(service, &cfg);
```

这里最多尝试 3 次（含首次），总共等待 15 秒。`max_attempts` 范围为 1–255，不能为 0。每个请求只保存一次 profile。获取 IP 前收到目标网络断连事件时，selector 沿用同一 STA 配置重试，不重新选网。主动断开原 AP 不计入失败。驱动会扫描全部信道，并按信号强度对同名 BSSID 排序；`STA_CONFIG` 订阅者可以改设其他扫描方式。目标 AP 报告认证失败时请求以 `ESP_ERR_WIFI_PASSWORD` 结束且不重试，其他调用方主动断开 STA 时以 `ESP_ERR_INVALID_STATE` 结束。

首次连接或重试时，若 `esp_wifi_connect()` 返回 `ESP_ERR_WIFI_CONN`，selector 会请求断开 STA，收到断连事件后重新发起本次尝试。若没有断连事件，则在首个扫描重试间隔到期、确认 STA 空闲后重新发起。被拒绝的调用不消耗尝试次数，也不延长总时限。每次尝试只允许这样恢复一次，若再次被拒绝，即使是异步请求也会以 `ESP_ERR_WIFI_CONN` 结束。没有单次 DHCP 超时；驱动接受连接后，若一直未收到断连或获取 IP 事件，阻塞调用等到总时限。

- 目标网络获取 IP 返回 `ESP_OK`，次数耗尽返回 `ESP_FAIL`，总时限先到返回 `ESP_ERR_TIMEOUT` 并停止重试。保存配置或提交驱动请求时的同步错误原样返回。
- `wait_sec = 0` 时，`ESP_OK` 只表示已受理。调用返回后即可释放配置和字符串。通过 `ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT` 判断结果；单次 `DISCONNECTED` 不代表最终失败。
- 与活动中的直连请求重叠的调用返回 `ESP_ERR_INVALID_STATE`，不会改写 profile，但 `esp_wifi_service_request_connect()` 会接管仍在进行中的旧版请求，并把被接管的请求以取消（`ESP_ERR_INVALID_STATE`）上报。显式重新选网、启动配网或停止服务会取消活动中的请求，阻塞调用返回 `ESP_ERR_INVALID_STATE`，并通过 `ESP_WIFI_SERVICE_EVENT_DIRECT_CONNECT_RESULT` 上报；在模式切换进行期间从事件回调发起的调用会被拒绝。不要在事件回调中阻塞等待。

原接口仍只尝试一次，异步连接失败不会让阻塞调用提前返回，只有认证失败会立即返回 `ESP_ERR_WIFI_PASSWORD`。等待在 selector 以目标 AP 的 IP 地址结束该请求时返回，请求结束之后 STA 拿到 IP 地址也会返回；旧 AP 或其他网卡的 IP 地址不会结束等待。直连成功后再掉线，恢复正常自动选网。

### 自动选网的重试行为

当没有找到可用候选网络时，selector 会按照退避表重试扫描。内置退避表为 `1000, 5000, 10000, 20000, 30000` ms。应用可以通过 `selector_policy.retry.scan_retry_ms` 和 `scan_retry_num` 覆盖该表；配置会在服务创建时被拷贝，每个间隔必须非 0，重试次数超过表长度后会继续使用最后一个间隔。

`selector_policy.retry.max_connect_retry` 仅限制自动选网选中候选后连续失败的次数，不控制直连。`0` 表示持续重试。非 0 值表示连续失败达到该次数后停止自动重新评估；计数会在 STA 获取 IP、向 selector 提交直连请求（即使随后被拒绝）、显式调用 `esp_wifi_service_request_reeval()`、被取消的直连请求等满首个扫描重试间隔、selector 停止或启动失败时清零。

### STA 配置事件

在配网通道或 selector 调用 `esp_wifi_set_config()` 前，服务会发布 `ESP_WIFI_SERVICE_EVENT_STA_CONFIG`，payload 为 `esp_wifi_service_sta_config_event_t`。使用 callback 方式订阅的应用可以在同步事件分发期间修改其中的 `wifi_config_t`。该事件适合统一设置应用侧持有的 STA 参数，例如 `listen_interval`、PMF 策略，或其他需要同时作用于 HTTP 配网、BluFi 配网、selector 切换和直接连接请求的字段。直接连接请求不得修改其中的 SSID，否则请求会以 `ESP_ERR_INVALID_ARG` 失败。

### 网络质量探测

网络质量探测用于处理“WiFi 已连接但业务不可用”的情况。例如设备已经拿到 IP，但云端接口访问失败、网络延迟过高，或下载吞吐长期不足。此时仅依赖 WiFi 连接状态不足以判断网络是否可用，需要进一步从业务访问角度评估链路质量。

探测逻辑可以覆盖：

- 访问指定 URL，确认网络具备外部连通性
- 统计请求耗时，判断链路延迟是否持续偏高
- 读取固定大小的数据，估算实际吞吐是否满足最低要求
- 在连续失败或持续退化后触发重新选择

#### 连通性检查

连通性检查用于确认当前网络是否真的可以访问目标服务。若连续访问失败，系统会认为当前 AP 虽然已经连接，但不适合作为业务网络继续使用。此时可以将当前 BSSID 临时加入黑名单，并触发新一轮候选选择。

#### 吞吐/延迟检查

吞吐和延迟检查用于发现“能访问但体验差”的网络。比如 AP 信号看起来还可以，但实际访问云服务很慢，或吞吐长时间低于业务要求。系统不会因为一次偶发抖动立即切换，而是在连续退化达到阈值后再触发处理，减少误判。

当质量退化被确认后，当前 BSSID 可以被临时避开，selector 会重新扫描并选择更合适的候选网络。

#### 退化处理

退化处理的核心目标是在稳定性和可用性之间取得平衡：

- 对轻微或偶发问题，只上报事件，不立即切换
- 对连续失败或持续退化，触发重新扫描和候选选择
- 对刚失败的 BSSID 设置临时避让时间，避免在短时间内反复连接同一个不可用 AP

### 流程图

```mermaid
flowchart TD
    A[服务初始化] --> B{存在已启用配置}
    B -- 是 --> C[启动 selector]
    B -- 否 --> E[启动已配置的配网通道]
    E --> F[接收凭据并保存配置]
    F --> P[停止配网]
    P --> C
    C --> G[扫描候选 AP 并排序]
    G --> H{需要切换}
    H -- 否 --> I[保持当前连接]
    H -- 是 --> J[切换或故障转移]
    J --> K[连接并获取 IP]
    K --> L[连通性/质量探测]
    L --> M{探测失败或退化}
    M -- 否 --> I
    M -- 是 --> G
```

## 用法

服务持有 Wi-Fi 驱动和默认 STA netif，因此每个应用只能存在一个实例；若它们已存在，`esp_wifi_service_create()` 会以 `ESP_ERR_INVALID_STATE` 失败。

最小初始化示例（NVS profile store + HTTP 配网 + selector 策略）：

```c
#include "esp_config_storage.h"
#include "esp_config_manager.h"
#include "esp_service.h"
#include "esp_wifi_service_prov_http.h"
#include "esp_wifi_service.h"

static esp_wifi_service_t *s_wifi_service;

static void on_wifi_service_event(const adf_event_t *event, void *ctx)
{
    (void)ctx;
    if (event->event_id == ESP_WIFI_SERVICE_EVENT_STA_GOT_IP) {
        // Network is ready.
    } else if (event->event_id == ESP_WIFI_SERVICE_EVENT_STA_CONFIG) {
        const esp_wifi_service_sta_config_event_t *info =
            (const esp_wifi_service_sta_config_event_t *)event->payload;
        if (info && info->config) {
            info->config->sta.listen_interval = 3;
        }
    }
}

void wifi_service_startup(void)
{
    static esp_config_storage_nvs_t nvs_cfg = {
        .nvs_namespace = "wifi_store",
        .key_primary = "profile_p",
        .key_backup = "profile_b",
    };
    esp_config_storage_t profile_store = NULL;
    ESP_ERROR_CHECK(esp_config_storage_init_nvs(&nvs_cfg, &profile_store));
    esp_wifi_service_profile_mgr_cfg_t profile_cfg = {
        .max_profiles = 8,
        .storage = profile_store,
        .crypto = NULL,
        .crypto_extra_size = 0,
    };
    esp_wifi_service_profile_mgr_t profile_manager = NULL;
    ESP_ERROR_CHECK(esp_wifi_service_profile_mgr_init(&profile_cfg, &profile_manager));

    esp_wifi_service_prov_t *http_agent = NULL;
    esp_wifi_service_prov_http_config_t http_cfg = {
        .name = "http",
        .port = 80,
        .profile_manager = profile_manager,
        .default_priority = 10,
    };
    ESP_ERROR_CHECK(esp_wifi_service_prov_http_create(&http_cfg, &http_agent));

    // 以下配置演示自定义 selector 策略；实际使用时可将 selector_policy 设为 NULL 使用内置默认策略。
    static const uint32_t scan_retry_ms[] = {1000, 5000, 10000, 30000};
    esp_wifi_service_selector_cfg_t selector_cfg = {
        .triggers_mask = ESP_WIFI_SERVICE_SELECTOR_TRIGGER_RSSI_LOW |
                         ESP_WIFI_SERVICE_SELECTOR_TRIGGER_PROBE_FAILED,
        .select_order = {
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_PRIORITY,
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_QUALITY,
            ESP_WIFI_SERVICE_SELECTOR_CRITERION_PROBE_TRUSTED,
        },
        .rssi = {
            .threshold_dbm = -75,
            .check_period_ms = 5000,
        },
        .probe = {
            .url = "http://connectivitycheck.gstatic.com/generate_204",
            .check_period_min = 5,
            .timeout_ms = 5000,
            .expected_status = 204,
            .blocked_seconds = 15,
        },
        .retry = {
            .scan_retry_ms = scan_retry_ms,
            .scan_retry_num = sizeof(scan_retry_ms) / sizeof(scan_retry_ms[0]),
            .max_connect_retry = 0,    // 0 表示持续重试，直到 profile 被禁用或移除
        },
    };

    esp_wifi_service_config_t cfg = {
        .name = "wifi_service",
        .profile_manager = profile_manager,
        .prov_list = &http_agent,
        .prov_num = 1,
        .selector_policy = &selector_cfg,         /* 设为 NULL 时使用内置策略：低 RSSI 时重新评估网络，
                                                   * 使用默认扫描重试退避，连接失败时持续重试，
                                                   * 并按探测可信度、信号质量和 profile 优先级选择候选网络。
                                                   */

    };

    ESP_ERROR_CHECK(esp_wifi_service_create(&cfg, &s_wifi_service));

    esp_service_t *base = (esp_service_t *)s_wifi_service;
    adf_event_subscribe_info_t sub_info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub_info.event_id = ADF_EVENT_ANY_ID;
    sub_info.handler = on_wifi_service_event;
    ESP_ERROR_CHECK(esp_service_event_subscribe(base, &sub_info));
    ESP_ERROR_CHECK(esp_service_start(base));
}
```
