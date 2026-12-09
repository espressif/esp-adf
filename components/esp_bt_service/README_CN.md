# ESP BT Service

- [English Version](./README.md)

ESP BT Service 是 `esp_service` 上的一个服务，负责蓝牙 host 的生命周期，并管理产品里的各个蓝牙模块。audio 模块包装 `esp_bt_audio`（A2DP、HFP 和 LE Audio），可选的 PAN 模块包装 `esp_bt_pan`。应用不需要自己初始化协议栈或模块：用一个 setup API 选择要运行的内容，启动服务，监听事件。本机收到的音频以 PCM 媒体流的形式提供，可以直接接到 `esp_player_service` 这类 sink；本机发送的音频取自 PCM 媒体流，由 `esp_audio_capture_service` 这类 source 喂数。

## 功能

- 基于 `esp_service` 的生命周期：`start` 按顺序拉起 host 和选中的模块；`stop` 只回收 `start` 做过的部分
- `esp_bt_hub` 可由服务托管，也可由应用托管
- `start` 失败会回滚；`stop` 失败时保留实例，可重试 `stop`
- 设备发现：Classic inquiry 和 LE 扫描，带设备表（含 LE Audio PACS/BASS/TMAP/广播元数据）和对端连接事件
- 音频控制：Classic/LE 连接、Unicast/Broadcast 推流与同步、播放、音量、MICP 静音、通话和电话簿，以及对应的事件
- 收到的 A2DP、HFP 和 LE Audio（LC3，含左右耳双单声道 CIS/BIS 合流）音频变成 PCM 媒体流：解码、重采样并按帧定时，可直接接 `esp_player_service` 这类 sink
- 要发送的音频取自 PCM 媒体流：按通话、A2DP 耳机、LE Unicast 或 LE Broadcast（LC3，含左右耳双单声道拆分）协商出的编解码器，把 source 给的 PCM 编码后发出去
- 按地址建立 PAN 链路和 PAN 事件
- 可选的 MCP 工具，供 AI agent 使用；同一套工具也可以在终端上调用
- 线程资源可通过 `esp_service_scheduler` 调整

## 模块

| 模块 | 包装的组件 | Kconfig | setup | 何时启动 |
| --- | --- | --- | --- | --- |
| audio | `esp_bt_audio` | 始终编译 | `setup.audio` | 选中了 Classic 或 LE 角色 |
| PAN | `esp_bt_pan` | `ESP_BT_SERVICE_PAN_SUPPORT` | `setup.pan` | 选中了 PAN 角色 |

`ESP_BT_SERVICE_PAN_SUPPORT` 依赖 `BT_PAN_ENABLED`，所以 PAN 需要 IDF 6.2 及以上的 Classic 蓝牙（ESP32 和 ESP32-S31）。

## 调用时序

```mermaid
flowchart TD
    A[esp_bt_service_create] --> B[apply_setup]
    B --> C[esp_service_start]
    C --> C1[按需 hub init / start]
    C1 --> C2[模块启动：audio、PAN]
    C2 --> C3[hub client、可见性、GAP 订阅]
    C3 --> D[发现、连接、事件]
    D --> E[esp_service_stop]
    E --> E1[模块停止：PAN、audio]
    E1 --> E2[发现 lease、hub client、按需 hub stop / deinit]
    E2 --> F[esp_bt_service_destroy]
```

## 典型用法

### 服务托管 hub

服务自己初始化并启动 `esp_bt_hub`。需要先初始化 NVS。

```c
ESP_ERROR_CHECK(nvs_flash_init());

esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
esp_bt_service_t *bt = NULL;
ESP_ERROR_CHECK(esp_bt_service_create(&cfg, &bt));

esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT |
                           ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF;
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(bt)));

ESP_ERROR_CHECK(esp_service_stop(ESP_SERVICE_BASE(bt)));
ESP_ERROR_CHECK(esp_bt_service_destroy(bt));
```

AVRCP 角色要和 A2DP 一起选。只有这样 `esp_bt_audio` 才会打开 A2DP 的远程控制功能；否则播放命令、曲目信息和绝对音量都不可用。

### 发现并连接设备

```c
esp_bt_service_discovery_params_t search = {
    .tech = ESP_BT_SERVICE_TECH_ALL,
    .timeout_ms = 5000,
};
ESP_ERROR_CHECK(esp_bt_service_start_discovery(bt, &search));
/* 每个设备在名字已知后产生一次 ESP_BT_SERVICE_EVENT_DEVICE_FOUND，
 * 每种技术结束时产生一次 ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED。 */

esp_bt_service_device_info_t devices[ESP_BT_SERVICE_MAX_DEVICES];
uint16_t count = 0;
ESP_ERROR_CHECK(esp_bt_service_get_devices(bt, devices, ESP_BT_SERVICE_MAX_DEVICES, &count));

ESP_ERROR_CHECK(esp_bt_service_audio_connect_classic(bt, devices[0].addr,
                                                     ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK |
                                                     ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF));
/* 每个 profile 一次 ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE，
 * 第一条链路建立后一次 ESP_BT_SERVICE_EVENT_PEER_CONNECTED。 */
```

### 控制音频会话

```c
ESP_ERROR_CHECK(esp_bt_service_audio_playback_cmd(bt, ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT));
ESP_ERROR_CHECK(esp_bt_service_audio_set_volume(bt, 96));
ESP_ERROR_CHECK(esp_bt_service_audio_request_metadata(bt, ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE));
ESP_ERROR_CHECK(esp_bt_service_audio_answer_call(bt, 1));
```

无论变化来自这里还是对端，都会以 `ESP_BT_SERVICE_EVENT_AUDIO_*` 事件上报。

### 播放收到的音频

承载收到音频的两条流是 `esp_media_service` 的 source。把它们 link 到 sink；每条 link 占 sink 的一条流。

```c
esp_player_service_cfg_t player_cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
player_cfg.max_stream_num = 2;
esp_player_service_t *player = NULL;
ESP_ERROR_CHECK(esp_player_service_create(&player_cfg, &player));
/* 播放服务的输出按 esp_player_service 的说明配置。 */

ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                       ESP_SERVICE_BASE(player), 0));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                       ESP_SERVICE_BASE(player), 1));
/* 手机一开始发送就有声音；ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED 和
 * ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED 报告两条流上承载的内容。 */
```

### 发送通话音频和发给耳机

承载发送音频的两条流是 `esp_media_service` 的 sink。把 PCM source link 到它们；通话要 16 kHz 单声道，媒体要 48 kHz 立体声。

```c
/* capture 是一个 esp_audio_capture_service：流 0 给 16 kHz 单声道，流 1 给 48 kHz 立体声。 */
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(capture), 0,
                                       ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(capture), 1,
                                       ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA));
/* 通话建立后麦克风的声音就发出去了。发给耳机要选 A2DP source 角色，
 * 用 esp_bt_service_audio_connect_classic() 连上耳机，然后： */
ESP_ERROR_CHECK(esp_bt_service_audio_media_start(bt));
```

### 音频和 PAN 一起运行

```c
esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF;
setup.pan.role = ESP_PAN_ROLE_NAP;
setup.pan.netif.mode = ESP_BT_PAN_NETIF_NAP;
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));
```

PAN 链路用 `esp_bt_service_pan_connect()`、`esp_bt_service_pan_disconnect()`、`esp_bt_service_pan_get_state()` 和 `esp_bt_service_pan_get_stats()` 控制。网络接口本身通过 `esp_bt_pan` 的 lease 接口获取。

### 应用托管 hub

其它模块也要用 `esp_bt_hub` 时，由应用持有 hub，并在 `esp_bt_hub_init()` 和 `esp_bt_hub_start()` 之间创建服务。

```c
esp_bt_hub_config_t hub_cfg = ESP_BT_HUB_CONFIG_DEFAULT();
ESP_ERROR_CHECK(esp_bt_hub_init(&hub_cfg));

esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
cfg.host_mode = ESP_BT_SERVICE_HOST_EXTERNAL;
esp_bt_service_t *bt = NULL;
ESP_ERROR_CHECK(esp_bt_service_create(&cfg, &bt));
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));

ESP_ERROR_CHECK(esp_bt_hub_start());
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(bt)));

ESP_ERROR_CHECK(esp_service_stop(ESP_SERVICE_BASE(bt)));
ESP_ERROR_CHECK(esp_bt_service_destroy(bt));
ESP_ERROR_CHECK(esp_bt_hub_stop());
ESP_ERROR_CHECK(esp_bt_hub_deinit());
```

`start` 要求 hub 已经在运行，否则返回 `ESP_ERR_INVALID_STATE`。这种模式下服务不会 stop 或 deinit hub。

## Setup

`esp_bt_service_apply_setup()` 在下一次 `start` 时生效，要求服务处于停止状态。

| 字段 | 含义 |
| --- | --- |
| `audio.classic.roles` | `ESP_BT_AUDIO_CLASSIC_ROLE_*` 位。A2DP source 和 sink 互斥，HFP HF 和 AG 互斥 |
| `audio.le` | LE Audio 配置，见 `esp_bt_audio` |
| `pan.role` | `ESP_PAN_ROLE_*` 位；选多个角色时 `pan.netif.mode` 必须指定其中一个 |
| `pan.netif` | 传给 `esp_bt_pan_init()` 的 `esp_bt_pan_netif_config_t`；除 PAN 接口外的网络接口都归应用，包括 NAP 的上行接口 |
| `connectable` | 本服务关于接受入站连接的投票 |
| `discoverable` | 本服务关于可被远端发现的投票 |

默认什么都不开：没有选角色的模块不会启动。`connectable` 和 `discoverable` 是本服务的可见性请求（也是 `esp_bt_service_get_status()` 上报的值）：有 Classic 模块运行时通过本服务的 `esp_bt_hub` client 投票给 Classic 扫描模式；选了 LE 角色时，LE 广播跟随 `connectable`。`esp_bt_hub` 会将所有 client 的投票向上合并，因此其他 hub client 仍可能使控制器保持更高的可见性——特别是当 PAN `GN` 或 `NAP` 运行时，`esp_bt_pan` 会独立投出可连接与通用可发现票直到 PAN 停止（`PANU` 不投扫描模式票）。`esp_bt_service_set_visibility()` 在运行期间修改本服务的投票，并保留到之后的启动。`esp_bt_audio` 没有编入的角色会让 `start` 返回 `ESP_ERR_NOT_SUPPORTED`。

## 设备发现与设备表

`esp_bt_service_start_discovery()` 同时运行 Classic inquiry 和 LE 扫描，各持续 `timeout_ms`；传 NULL 时两种技术都搜索 `ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS`。Classic inquiry 向上取整到 1.28 s 的整数倍。`esp_bt_service_stop_discovery()` 可以提前结束。每种技术结束时产生一次 `ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED`；停止服务会结束正在进行的发现，但不产生该事件。

发现过的和已连接的设备都留在设备表里，`esp_bt_service_get_devices()` 按最近出现的时间从新到旧返回。设备在名字已知后上报一次 `ESP_BT_SERVICE_EVENT_DEVICE_FOUND`，每轮发现、每种技术各一次；没有名字的设备只出现在设备表里。表满时先淘汰最久没出现、没有名字也没有连接的设备。下一次 `start` 会清空设备表。

`ESP_BT_SERVICE_EVENT_PEER_CONNECTED` 和 `ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED` 跟随设备的链路：手机连上 A2DP 和 HFP 时只上报一次连接，最后一个 profile 断开时再上报一次断开。

## 音频控制

| 接口 | 作用 |
| --- | --- |
| `esp_bt_service_audio_connect_classic()`、`_disconnect_classic()` | 逐个角色连接或断开设备的 Classic profile |
| `esp_bt_service_audio_connect_le()`、`_le_connect_cancel()`、`_disconnect_le()` | 连接、取消挂起连接或断开 LE Audio 设备 |
| `esp_bt_service_audio_le_get_remote_capabilities()` | 获取已连接 LE 对端的远端能力发现快照 |
| `esp_bt_service_audio_le_unicast_start()`、`_le_unicast_stop()` | 启动或停止 LE Audio Unicast Client 向对端推流 |
| `esp_bt_service_audio_le_broadcast_source_start()`、`_le_broadcast_source_stop()` | 启动或停止 LE Audio Broadcast Source 广播音频 |
| `esp_bt_service_audio_le_broadcast_sync()`、`_le_broadcast_sync_stop()` | 作为 Broadcast Sink 同步到指定广播，或终止同步 |
| `esp_bt_service_audio_mic_set_mute()`、`_mic_get_mute()` | 设置或查询本地 LE Audio MICP 麦克风静音状态 |
| `esp_bt_service_audio_playback_cmd()`、`_request_metadata()`、`_reg_playback_notifications()` | 发送播放、暂停、停止、上一首、下一首；请求曲目信息；订阅播放状态通知 |
| `esp_bt_service_audio_set_volume()`、`_step_volume()`、`_notify_volume()` | 发给对端的绝对、相对音量，以及把本地音量通知对端 |
| `esp_bt_service_audio_answer_call()`、`_reject_call()`、`_dial()` | 接听、拒接或挂断，拨号或重拨 |
| `esp_bt_service_audio_fetch_phonebook()` | 拉取电话簿或通话记录；条目通过事件到达 |
| `esp_bt_service_audio_media_start()`、`_media_stop()` | 开始或停止把音乐发给已连接的 A2DP 耳机 |

发起连接会先结束该技术正在进行的发现。封面上报不了。A2DP source 和 sink 不能同时运行：`esp_bt_service_audio_media_start()` 要求 setup 里选了 A2DP source 角色，并且已经用它连上耳机。

## MCP 工具

打开 `ESP_BT_SERVICE_MCP_ENABLE` 后，服务向 `esp_service_manager` 描述自己的工具，AI agent 或 `esp_cli_service` 终端就可以操作它：

```c
esp_service_registration_t reg = {
    .service = ESP_SERVICE_BASE(bt),
    .category = "bluetooth",
    .tool_invoke = esp_bt_service_tool_invoke,
};
ESP_ERROR_CHECK(esp_bt_service_mcp_schema_get(bt, &reg.tool_desc));
ESP_ERROR_CHECK(esp_service_manager_register(manager, &reg));
```

| 工具 | 范围 |
| --- | --- |
| `esp_bt_service_get_status`、`_start`、`_stop` | 服务的生命周期和可见性 |
| `esp_bt_service_start_discovery`、`_stop_discovery`、`_get_devices` | 发现和设备表 |
| `esp_bt_service_set_visibility` | 运行期间的可连接、可发现 |
| `esp_bt_service_get_events` | 上次调用以来产生的事件，JSON 形式 |
| `esp_bt_service_audio_*` | 连接、断开、播放、曲目信息、音量、通话 |
| `esp_bt_service_pan_*` | 带 PAN 模块时：状态、连接、断开 |

`esp_bt_service_audio_dial` 只在打开 `ESP_BT_SERVICE_MCP_DIAL_ENABLE` 时编译。`esp_bt_service_get_events` 背后的事件记录只保留最近的事件；电话簿条目不记录，拨打的号码只保留最后几位。失败的工具调用返回错误码并写明错误名。见 `examples/bt_audio_sink`、`examples/bt_audio_source` 与 `examples/bt_pan`。

## 媒体流

`esp_bt_audio` 的音频流按方向和音频上下文映射到一个服务媒体流。流只上报一次结束，不管协议栈是否在 `RELEASED` 之前上报了 `STOPPED`。每条流上都是交错存放的 16 bit PCM，服务在 PCM 和跟对端协商出的编解码器之间转换，两边都不用关心编解码器。

| 流 | 在 `esp_media_service` 里的角色 | PCM 格式 | 转换 |
| --- | --- | --- | --- |
| `ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA` | source | 48 kHz、立体声 | 从 A2DP SBC/AAC 和 LE Audio LC3（立体声或双单声道 L/R CIS/BIS）转，任意采样率 |
| `ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE` | source | 16 kHz、单声道 | 从 HFP mSBC 和 LE Audio LC3 通话流转；丢帧做隐藏 |
| `ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE` | sink | 16 kHz、单声道 | 转成 HFP mSBC 和 LE Audio LC3 通话流 |
| `ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA` | sink | 48 kHz、立体声 | 转成 A2DP SBC/AAC 和 LE Audio LC3（立体声或双单声道 L/R CIS/BIS 拆分）；单声道时混成单声道 |

两条 source 流用 `esp_media_service_link()` 接到 sink，两条 sink 流接到 PCM source。

收到的音频解码后按 10 ms 一帧的 PCM 交给 sink。

每条流有自己的 track manager，所以 sink 在 `create` 和 `destroy` 之间随时可以 link：link 时就宣告 track，sink 等第一帧即可，不用轮询。下行最多保留 `ESP_BT_SERVICE_AUDIO_BUFFER_MS` 的已解码音乐（默认 250 ms），用来吸收手机的突发发送；通话音频取这个值和 120 ms 中较小的那个。缓冲满了就一次丢掉最旧的音频。`ESP_BT_SERVICE_RESAMPLE_QUALITY` 选择重采样器的质量，默认 2；采样率已经等于输出采样率的音频不重采样。

一条流结束后，下行先发 1.5 s 的静音，通话音频是 300 ms，然后发一个带 `ESP_MEDIA_FRAME_FLAG_EOS` 的帧：sink 由此知道 track 结束了；在这段时间里开始的新流沿用同一个 track，中间不会有断开标记。服务不解码的编解码器照样上报流已开始，但没有声音。

要发送的音频在服务运行、source 已 link 之后就开读，没有活动流时也读：采集管线没人读时会阻塞。两条流各保留最多 120 ms（通话）和 200 ms（媒体）的 PCM；缓冲满了丢掉最旧的音频，一条流开始时只留最后 40 ms。source 必须给出上表里这条流的 PCM 格式；格式不对会上报，不发送。

通话音频跟着链路走：服务每收到一个包就发一帧 mSBC，source 跟不上时丢掉这几帧，不会越积越多。发给 A2DP 耳机的音乐由 `esp_bt_audio` 定步，每 20 ms 放一批。

凡是让一条流发不出去的原因，每条流在故障持续期间上报一次 `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR`（若流恢复后再次出现同一原因，会再次上报）：没有 link source、source 格式不对、编解码器不支持或编码器失败、`esp_bt_audio` 拒收。

服务 stop 或 source 被 unlink 时会 abort 它的 PCM source，框架里的 sink 都是这样。source 如何恢复取决于具体实现：`esp_audio_capture_service` 在服务重新 start（且流已启用并绑定了 sink）或 `esp_capture_service_enable_stream(..., true)` 成功时才清除 abort 状态，仅重新 link 不会恢复；而自定义 source（例如示例里的 `audio_source`）可以在 link 时清除 abort 状态。

## 调度

服务创建一个线程，把各模块排队的事件转成服务事件；有音频时，每条承载收到音频的流再各有一个线程；source 已 link 时，每条承载发送音频的流各有一个线程。线程参数来自 `esp_service_scheduler_get_thread_cfg()`；在 `esp_service_scheduler_set_cb()` 里用 create 时的 `name` 和下面的线程名匹配：

| 线程名宏 | 默认名字 | 默认栈 / 优先级 / 核 |
| --- | --- | --- |
| `ESP_BT_SERVICE_SCHED_TASK_EVENT` | `bt_evt` | 4K / 8 / 不绑核 |
| `ESP_BT_SERVICE_SCHED_TASK_DOWNLINK` | `bt_dl` | 8K / 10 / 不绑核 |
| `ESP_BT_SERVICE_SCHED_TASK_UPLINK_VOICE` | `bt_ul_v` | 8K / 10 / 不绑核 |
| `ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA` | `bt_ul_m` | 8K / 10 / 不绑核 |

## 事件

在 `ESP_SERVICE_BASE(bt)` 上用 `esp_service_event_subscribe()` 订阅。生命周期变化仍然用 `ESP_SERVICE_EVENT_STATE_CHANGED`。

| 事件 | payload | 何时 |
| --- | --- | --- |
| `ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE` | `esp_bt_service_audio_profile_state_payload_t` | Classic profile 的连接状态变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE` | `esp_bt_service_audio_le_peer_payload_t` | LE peer 连接、加密完成或断开 |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED` | `esp_bt_service_audio_stream_payload_t` | 手机或对端开始发送或请求音频 |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED` | `esp_bt_service_audio_stream_payload_t` | 该流结束 |
| `ESP_BT_SERVICE_EVENT_PAN_STATE` | `esp_bt_service_pan_state_payload_t` | PAN 自己进入就绪、停止或故障 |
| `ESP_BT_SERVICE_EVENT_PAN_LINK` | `esp_bt_service_pan_link_payload_t` | PAN 链路建立、断开或被拒绝 |
| `ESP_BT_SERVICE_EVENT_PAN_CONGESTION` | `esp_bt_service_pan_congestion_payload_t` | PAN 链路的拥塞状态变化 |
| `ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED` | `esp_bt_service_pan_rx_dropped_payload_t` | PAN 丢弃了收到的包 |
| `ESP_BT_SERVICE_EVENT_DEVICE_FOUND` | `esp_bt_service_device_found_payload_t` | 发现得到了某个设备的名字 |
| `ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED` | `esp_bt_service_discovery_stopped_payload_t` | 某种技术的发现结束 |
| `ESP_BT_SERVICE_EVENT_PEER_CONNECTED` | `esp_bt_service_peer_payload_t` | 某个设备的第一条链路建立 |
| `ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED` | `esp_bt_service_peer_payload_t` | 某个设备的最后一条链路断开 |
| `ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD` | `esp_bt_service_audio_media_cmd_payload_t` | 对端发来播放命令 |
| `ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS` | `esp_bt_service_audio_playback_payload_t` | 播放状态或曲目进度变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA` | `esp_bt_service_audio_metadata_payload_t` | 收到当前曲目的一个文本字段 |
| `ESP_BT_SERVICE_EVENT_AUDIO_VOLUME` | `esp_bt_service_audio_volume_payload_t` | 对端设置了绝对音量 |
| `ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP` | `esp_bt_service_audio_volume_step_payload_t` | 对端要求调节一格音量 |
| `ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE` | `esp_bt_service_audio_call_payload_t` | 通话状态变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS` | `esp_bt_service_audio_tel_status_payload_t` | 电量、信号、漫游、网络或运营商变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT` | `esp_bt_service_audio_phonebook_count_payload_t` | 即将到达的条目数 |
| `ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY` | `esp_bt_service_audio_phonebook_entry_payload_t` | 一条电话簿或通话记录 |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR` | `esp_bt_service_audio_stream_error_payload_t` | 要发送的音频编不了或发不出去，每条流在原因持续期间上报一次（恢复后复发会再次上报） |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY` | `esp_bt_service_audio_le_service_discovery_payload_t` | LE GATT 音频服务发现状态变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY` | `esp_bt_service_audio_le_remote_capability_payload_t` | 单个远端 LE Audio 能力状态变化 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE` | `esp_bt_service_audio_le_remote_capabilities_payload_t` | 远端 LE Audio 能力发现完成 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST` | 无 | Broadcast Isochronous Group 同步丢失 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST` | 无 | 周期广播同步丢失 |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED` | `esp_bt_service_audio_le_unicast_rejected_payload_t` | Unicast 启动拒绝了某个已连接的 acceptor |
| `ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE` | `esp_bt_service_audio_mic_mute_payload_t` | 本地 MICP 麦克风静音状态变化 |

```c
static void on_bt_event(const adf_event_t *event, void *ctx)
{
    if (event->event_id == ESP_BT_SERVICE_EVENT_DEVICE_FOUND) {
        const esp_bt_service_device_found_payload_t *found = event->payload;
        printf("Found %s %s\n", found->addr, found->name);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE) {
        const esp_bt_service_audio_call_payload_t *call = event->payload;
        printf("Call %u state %d\n", call->index, call->state);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_PAN_LINK) {
        const esp_bt_service_pan_link_payload_t *link = event->payload;
        printf("PAN link %u %s %s\n", link->handle, link->opened ? "opened" : "closed", link->addr);
    }
}

adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
info.handler = on_bt_event;
ESP_ERROR_CHECK(esp_service_event_subscribe(ESP_SERVICE_BASE(bt), &info));
```

所有地址都写成 `AA:BB:CC:DD:EE:FF`，与主机序无关。通过服务发起的 PAN 停止不会产生 `ESP_BT_SERVICE_EVENT_PAN_STATE`。

## 资源占用

在 ESP32-S31 上用测试工程实测，没有对端连接：

| 步骤 | 耗时 | 内部堆 | PSRAM |
| --- | --- | --- | --- |
| `create` | 10 ms 以内 | 6 KB | 9 KB |
| `start`，Classic 音频（A2DP sink、AVRCP、HFP HF） | 50–120 ms | 60 KB | 40 KB |
| `start`，A2DP sink 加 PAN NAP，不建网络接口 | 50 ms | 62 KB | 53 KB |
| `esp_media_service_link()` 两条收到音频的流 | 1 ms 以内 | 1 KB 以内 | 20 KB |
| 播放 44.1 kHz 的 SBC 音乐 | | 8 KB | 73 KB |
| 播放 44.1 kHz 的 AAC 音乐 | | 8 KB | 121 KB |
| 播放 mSBC 通话音频 | | 8 KB | 11 KB |
| `esp_media_service_link()` 两条发送音频的流 | 1 ms 以内 | 17 KB | 52 KB |
| 给 A2DP 耳机发 AAC 音乐 | | 0 | 100 KB |
| 给 A2DP 耳机发 SBC 音乐 | | 0 | 27 KB |
| 发送 mSBC 通话音频 | | 0 | 27 KB |
| `stop` | 约 270 ms | 释放 | 释放 |

`create` 包含 `ESP_BT_SERVICE_MAX_DEVICES` 项的设备表、事件队列、两条收到音频的流的 track manager，以及打开 MCP 工具时的事件记录。link 加上 track 的帧缓存。播放的三行加上解码任务（从一条流的第一帧起到 track 结束）及其解码器、重采样器和 `ESP_BT_SERVICE_AUDIO_BUFFER_MS` 的缓冲：73 KB 里有 48 KB 是这个缓冲。link 两条发送音频的流加上两个任务（source 已 link 期间一直存在）和为它们保留的 PCM：52 KB 里有 38 KB 是媒体缓冲。发送的三行加上这条流的编码器，从流开始到流结束。这些数字来自把包换成假实现的测试工程，所以对任何 sink 和 source 都成立。

## 注意事项

- 一个进程只有一个实例：`esp_bt_audio` 和 `esp_bt_pan` 都是单例
- Classic 蓝牙需要 ESP32 或 ESP32-S31；LE Audio 需要 ESP32-S31；LE 发现需要 host 支持扩展扫描报告
- `start` 和 `stop` 会阻塞；有设备连接时更久
- 回调运行在服务的事件任务上：不要阻塞，也不要在回调里调生命周期 API
- 事件的 payload 是快照；回调返回后还要用的内容请复制
- `esp_bt_service_destroy()` 只能在 owner 任务里调用；失败时保留句柄重试
- 发现期间服务持有 `esp_bt_hub` 的 inquiry 或扫描 lease；lease 被别人占着时 `esp_bt_service_start_discovery()` 返回 `ESP_ERR_INVALID_STATE`
- 电话簿条目和通话号码是个人数据：要保存它们的应用自己负责
- PAN 链路占用 `esp_bt_pan` 的 `ESP_BT_PAN_MAX_LINKS` 表
- sink 停止或 unlink 时会 abort 这条流的 track。下一条流开始时恢复，sink 重新 link 这条流则立即恢复：在 sink 停止之后、再次启动之前重新 link，例程就是这么做的。流进行中，sink 拒收一帧半秒后，服务会自己重新宣告 track
- 重采样是开销最大的一步：ESP32-S31 @ 320 MHz、调试构建下，44.1 kHz 立体声在重采样质量 2 时每 11.6 ms 音频约花 2.2 ms，质量 1 时约 0.9 ms。手机发 48 kHz 时不需要重采样
- `ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE` 的 source 必须给 16 kHz 单声道，`ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA` 的 source 必须给 48 kHz 立体声，都是 16 bit；否则上报 `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR`，不发送
- 服务 stop 时会 abort 它的 PCM source，恢复方式取决于 source：`esp_audio_capture_service` 需要重新 start（且流已启用并绑定了 sink）或调用 `esp_capture_service_enable_stream(..., true)` 来恢复，仅重新 link 无效；自定义 source（例如示例里的 `audio_source`）可以在 link 时恢复
- mSBC 和 SBC 的编码很便宜，AAC 不便宜：ESP32-S31 @ 320 MHz、调试构建下，一帧 mSBC 每 7.5 ms 音频约 0.06 ms，一帧 SBC 每 2.7 ms 音频约 0.12 ms，一帧 AAC 每 23 ms 音频约 4.5 ms；编解码器的采样率不同时再加上重采样：协商成 44.1 kHz AAC 的 A2DP 耳机大约占去一个核的 40 %

## 技术支持

如有任何问题，请在 [Espressif 的 ADF 仓库](https://github.com/espressif/esp-adf/issues) 提交 issue，我们会尽快回复。
