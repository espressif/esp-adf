# ESP BT Service 示例使用指南

- [English Version](./README.md)

`components/esp_bt_service/examples/` 下包含 3 个示例，用于演示并端到端验证 `esp_bt_service` 的音频接收、音频发送与 PAN 组网能力：

| 示例 | 角色与协议 | 硬件外设与音频源 | 终端提示符 | 文档 |
| --- | --- | --- | --- | --- |
| [`bt_audio_sink`](./bt_audio_sink/README_CN.md) | A2DP Sink、AVRCP、HFP HF、PBAP PCE、LE Audio `CT \| UMR \| BMR` | `esp_board_manager_init()` 初始化板载 DAC（播放 `DL_MEDIA`/`DL_VOICE`）与 ADC（采集 `UL_VOICE`） | `sink>` | [README_CN.md](./bt_audio_sink/README_CN.md) |
| [`bt_audio_source`](./bt_audio_source/README_CN.md) | A2DP Source、AVRCP、HFP AG、LE Audio `UMS` 或 `BMS` | `esp_board_manager_init()` 初始化板载 SD 卡（`/sdcard/media0.mp3` 喂给 `UL_MEDIA`）、ADC（`UL_VOICE`）与 DAC（`DL_VOICE`） | `src>` | [README_CN.md](./bt_audio_source/README_CN.md) |
| [`bt_pan`](./bt_pan/README_CN.md) | Classic PAN（`PANU` / `NAP` / `GN`） | 不使用 `esp_board_manager`，基于 `esp_netif` | `pan>` | [README_CN.md](./bt_pan/README_CN.md) |

---

## 1. 音频示例的数据流与设计约束

`bt_audio_sink` 与 `bt_audio_source` 默认面向支持 `esp_board_manager` 的音频开发板（本文以两块 `esp32_s31_korvo_1` 为例）：

1. **一次性板级初始化**：两个示例均在启动时调用一次 `esp_board_manager_init()`，再通过 `esp_board_manager_get_device_handle()` 获取 `audio_dac` 与 `audio_adc` 句柄；退出时统一调用 `esp_board_manager_deinit()`。
2. **失败即停止**：没有软件测试音或 PCM 计数器回退。如果 `esp_board_manager_init()`、DAC、ADC 或 Source 侧的 `/sdcard/media0.mp3` 任一环节不可用，示例会直接报错并停止启动。
3. **媒体流与通话流分工**：
   - **媒体场景（A2DP / LE Unicast / LE Broadcast）**：`bt_audio_source` 从 `/sdcard/media0.mp3` 解码 48 kHz 立体声 PCM 送入 `UL_MEDIA`；`bt_audio_sink` 从 `DL_MEDIA` 送入板载 DAC 喇叭播放。双单声道 CIS/BIS 场景下，`esp_bt_service` 内部自动将立体声拆分为 Left/Right LC3 流，或在接收端合流。
   - **通话场景（HFP AG ↔ HF）**：无论作为 Source（AG）还是 Sink（HF），通话上行（`UL_VOICE`）固定来自各自板载 ADC 采集的 16 kHz 单声道麦克风音频，通话下行（`DL_VOICE`）固定送到各自板载 DAC 喇叭播放。

---

## 2. 控制台命令机制（MCP 与静态命令）

两个音频示例在本地串口控制台同时提供三类命令：

| 前缀 | 实现机制 | 说明 |
| --- | --- | --- |
| `tool call <tool> ...` | **本地 MCP 工具链路** | `esp_bt_service` 通过 `esp_bt_service_mcp_schema_get()` / `esp_bt_service_tool_invoke()` 注册进 `esp_service_manager`，`esp_cli_service` 在串口本地分发执行（默认关闭 HTTP/SSE/WS/UART/STDIO/SDIO 网络传输） |
| `bt ...` | **示例静态命令** | 通过 `esp_cli_service_register_static_command()` 注册，直接调用 `esp_bt_service_audio_*` C API 或板级辅助逻辑（如 `bt media start/stop`、`bt le ch`、`bt sd ls`） |
| `svc ...` | **`esp_cli_service` 内置命令** | 控制服务生命周期，如 `svc start bt`、`svc stop bt` |

> `esp_console` 仅解析双引号，不支持单引号包裹 JSON。传入 `--json` 参数时请使用双引号并转义内部引号，例如：`tool call esp_bt_service_audio_connect --json "{\"addr\":\"AA:BB:CC:DD:EE:FF\"}"`。

---

## 3. 硬件准备与编译烧录

### 硬件准备

- 两块 `esp32_s31_korvo_1` 开发板（各连接喇叭，分别接串口如 `/dev/ttyUSB0` 与 `/dev/ttyUSB1`）。
- 一张 microSD 卡，根目录放置 `/sdcard/media0.mp3`，插入 Source 开发板。

### 环境变量与板级工具

每个编译、烧录和串口终端都要先加载 ESP-IDF 环境：

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
```

### 编译与烧录 Sink（默认立体声 + Classic + LE）

```bash
cd components/esp_bt_service/examples/bt_audio_sink
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

### 编译与烧录 Source（默认 UMS 单播 + Classic）

```bash
cd components/esp_bt_service/examples/bt_audio_source
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p /dev/ttyUSB1 flash monitor
```

---

## 4. 启动检查

两块板重启后，等待扫描结束并出现以下日志与提示符：

- **Sink (`/dev/ttyUSB0`)**：
  - `Mic capture uses audio_adc (48000 Hz -> 16000 Hz mono)`
  - `BT_SERVICE_EXAMPLE_RUNNING`
  - `BT_SERVICE_EXAMPLE_DISCOVERY_DONE`
  - 出现 `sink>` 提示符
- **Source (`/dev/ttyUSB1`)**：
  - `Mic capture uses audio_adc (48000 Hz -> 16000 Hz mono)`
  - `Found /sdcard/media0.mp3 (... bytes), starting media stream`
  - `Streaming file:///sdcard/media0.mp3 on UL_MEDIA`
  - `BT_AUDIO_SOURCE_EXAMPLE_RUNNING`
  - `BT_AUDIO_SOURCE_EXAMPLE_DISCOVERY_DONE`
  - 出现 `src>` 提示符

先在两边读取蓝牙 MAC 地址与设备状态（下文以 `<SINK_MAC>` 表示 Sink 端打印的地址）：

```text
sink> bt addr
sink> bt player

src>  bt addr
src>  bt player
src>  bt sd status
```

正常输出应包含 `player: output=speaker vol=75` 与 `sd: active=1 frames=... peak=...`。

---

## 5. 双板对测操作步骤

### 5.1 A2DP 音乐播放（Source -> Sink）

```text
# 1. Source 连接 Sink 的 a2dp_src 角色
src> tool call esp_bt_service_audio_connect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"a2dp_src\"]}"

# 2. 等待双方打印 AUDIO_PROFILE_STATE 连接完成（profile=0x1/0x2 state=2）后推流
src> bt media start
```

- **预期现象**：Sink 喇叭播放 `/sdcard/media0.mp3` 音乐；Source 出现 `AUDIO_STREAM_STARTED stream=3 profile=1`，Sink 出现 `AUDIO_STREAM_STARTED stream=0 profile=1` 与 `PLAYER_PLAYED stream=0`。
- **可选控制与断开**：

```text
src> bt sd status
src> bt media stop
src> tool call esp_bt_service_audio_disconnect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"a2dp_src\"]}"
```

### 5.2 HFP 双向通话（AG <-> HF）

```text
# 1. Source 连接 Sink 的 hfp_ag 角色
src> tool call esp_bt_service_audio_connect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"hfp_ag\"]}"

# 2. 等待 HFP SLC 建立（profile=0x8/0x4 state=2）后拨号触发 SCO
src> tool call esp_bt_service_audio_dial number=10086
```

- **预期现象**：双方均开启 `stream=1`（`DL_VOICE`）与 `stream=2`（`UL_VOICE`，`profile=2`，`rate=16000`）并进入播放状态；对着任一开发板麦克风说话，另一端喇叭应能听到声音。
- **挂断与断开**：

```text
src> tool call esp_bt_service_audio_reject_call index=1
src> tool call esp_bt_service_audio_disconnect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"hfp_ag\"]}"
```

### 5.3 LE Audio 单播（UMS -> UMR，含立体声与左/右单声道）

Sink 端默认启动为立体声（`snk_cnt=2, loc=0x3`），可通过 `bt le ch` 在运行时直接切换单/双声道布局，无需重新编译 Sink：

```text
sink> bt le ch stereo   # 立体声：2 个 ASE，loc=0x3
sink> bt le ch left     # 仅左声道：1 个 ASE，loc=0x1
sink> bt le ch right    # 仅右声道：1 个 ASE，loc=0x2
```

在选定 Sink 声道布局后，在 **Source (`src>`)** 执行 LE 连接并推流：

```text
src> tool call esp_bt_service_audio_connect --json "{\"tech\":\"le\",\"addr\":\"<SINK_MAC>\"}"

# 等待 Source 打印 AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE 后启动单播流
src> bt le unicast start
```

- **预期现象**：
  - `stereo`：Sink 打印 `AUDIO_STREAM_STARTED stream=0 profile=3 codec=0x3033434c rate=48000 loc=0x3` 并播放双声道音乐。
  - `left` / `right`：Source 自动将立体声降混为对应单声道发送，Sink 打印 `loc=0x1` 或 `loc=0x2` 并播放。
- **停流与断开**（切换 `bt le ch` 前先停止并断开当前 LE 连接）：

```text
src> bt le unicast stop
src> tool call esp_bt_service_audio_disconnect --json "{\"tech\":\"le\",\"addr\":\"<SINK_MAC>\"}"
```

### 5.4 LE Audio 广播（BMS -> BMR，单/双 BIS）

因协议栈对同一角色集互斥，Source 不能同时启用 `UMS` 和 `BMS`。测试广播前需将 `bt_audio_source` 切到 `BMS` 并重新编译烧录：

1. 在 `components/esp_bt_service/examples/bt_audio_source` 运行 `idf.py menuconfig`：
   - 进入 `BT Audio Source Example` > `LE Audio sender role`
   - 选择 `Broadcast Source: BMS (Auracast dual-BIS stereo broadcast)`
2. 重新编译并烧录 Source：

```bash
idf.py -p /dev/ttyUSB1 build flash monitor
```

3. **Source (`src>`)** 启动广播源（默认广播名 `ESP_BT_Source`，双 BIS：`loc=0x1` + `loc=0x2`）：

```text
src> bt le bcast start
```

4. **Sink (`sink>`)** 按需求同步全部 BIS 或指定单个 BIS：

```text
# 场景 A：Sink 为 stereo，同步双 BIS（左+右）
sink> bt le ch stereo
sink> bt le sync ESP_BT_Source

# 场景 B：Sink 切为 left，仅同步 BIS 1（左声道）
sink> bt le sync stop
sink> bt le ch left
sink> tool call esp_bt_service_audio_le_broadcast_sync --json "{\"broadcast_name\":\"ESP_BT_Source\",\"bis_sync\":1}"

# 场景 C：Sink 切为 right，仅同步 BIS 2（右声道）
sink> bt le sync stop
sink> bt le ch right
sink> tool call esp_bt_service_audio_le_broadcast_sync --json "{\"broadcast_name\":\"ESP_BT_Source\",\"bis_sync\":2}"
```

5. **停止广播与同步**：

```text
sink> bt le sync stop
src>  bt le bcast stop
```

---

## 6. 常用工具与辅助命令速查

### MCP 工具（`tool call <name> ...`）

- 服务状态与发现：`esp_bt_service_get_status`、`esp_bt_service_get_devices`、`esp_bt_service_get_events`、`esp_bt_service_start_discovery`、`esp_bt_service_stop_discovery`、`esp_bt_service_set_visibility`
- 连接管理：`esp_bt_service_audio_connect`、`esp_bt_service_audio_disconnect`
- 媒体与音量：`esp_bt_service_audio_playback`、`esp_bt_service_audio_request_metadata`、`esp_bt_service_audio_set_volume`、`esp_bt_service_audio_step_volume`
- 通话控制：`esp_bt_service_audio_dial`、`esp_bt_service_audio_answer_call`、`esp_bt_service_audio_reject_call`
- LE Audio：`esp_bt_service_audio_le_unicast_start`、`esp_bt_service_audio_le_unicast_stop`、`esp_bt_service_audio_le_broadcast_source_start`、`esp_bt_service_audio_le_broadcast_source_stop`、`esp_bt_service_audio_le_broadcast_sync`、`esp_bt_service_audio_le_broadcast_sync_stop`、`esp_bt_service_audio_mic_mute`

### 示例静态命令（`bt ...`）与生命周期命令（`svc ...`）

| 命令 | 适用示例 | 作用 |
| --- | --- | --- |
| `bt addr` | Sink / Source | 打印本机蓝牙 MAC 地址 |
| `bt player` | Sink / Source | 查看板载喇叭输出与当前音量 |
| `bt vol <0-100>` | Sink / Source | 发送音量通知并调节 Sink 喇叭音量 |
| `bt pbap <all\|in\|out\|missed\|combined> [start] [count]` | Sink | 拉取远端电话簿或通话记录 |
| `bt le ch <stereo\|left\|right>` | Sink | 运行时切换 LE Audio Sink 声道布局并重启蓝牙服务 |
| `bt le sync [name\|stop]` | Sink | 按广播名同步或停止同步 LE Audio 广播 |
| `bt le notify <mask>` | Sink / Source | 注册 LE 播放状态通知 |
| `bt media start\|stop` | Source | 启停 A2DP Source 媒体流 |
| `bt le unicast start\|stop` | Source | 启停 LE Unicast 媒体流 |
| `bt le bcast start\|stop` | Source | 启停 LE Broadcast 媒体流 |
| `bt le caps <conn_handle>` / `bt le cancel` | Source | 查看对端 LE Audio 能力快照 / 取消连接 |
| `bt sd ls` / `bt sd status` | Source | 列出 `/sdcard` 文件 / 查看 MP3 解码与推流计数 |
| `bt pan stats` | PAN | 查看 PAN 链路状态与收发包统计 |
| `svc stop bt` / `svc start bt` | 全部示例 | 停止或重启 `esp_bt_service` |
