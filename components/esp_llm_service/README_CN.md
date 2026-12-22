# ESP LLM Service

- [English](./README.md)

`esp_llm_service` 为 ESP-ADF 提供统一的 AI 会话服务。

应用程序创建 capture 和 player，配置媒体 stream，并将源 stream 链接到 LLM 的四条媒体流。服务链接并启动后，上行帧由 LLM 消费并交给 backend adapter，下行帧通过 provider 或 direct callback 交给应用持有的播放端。LLM 不拥有 capture/player，也不会替应用创建、链接、启动、停止或销毁它们。

## 功能特性

- 通过 `esp_service` 统一管理会话生命周期
- Backend adapter 契约：能力位、create/start/stop/destroy；adapter 校验 `cfg.streams[]`
- 四条媒体流：`ESP_LLM_MEDIA_STREAM_AUDIO_UP` / `VIDEO_UP` / `AUDIO_DN` / `VIDEO_DN`
- 独立的音视频上行消费任务（`esp_llm_common.h` / `esp_service_scheduler`）
- `esp_llm_service_enable_uplink_track()` 按媒体类型门控上送
- 共享双 track 下行 manager；应用只需把一条 provider link 接到 `esp_audio_player_service` 或 `esp_video_player_service`（均基于 `esp_player_service` 接口）
- Adapter 必须填写下行 `frame->pts`；无独立 DTS 时把 `dts` 设为 PTS 或 `ESP_LLM_PTS_ABSENT`
- 在 `esp_llm_service_cfg_t` 中配置 `audio_downlink_cache_size` / `video_downlink_cache_size`（或 link 前调用 `esp_llm_service_set_downlink_cache_size()`；默认音频 16 KB、视频 128 KB）
- `esp_llm_service_send_text()` / `send_frame()` / `send_custom_data()` / `cancel_response()`
- 通过 `esp_service` event hub 发布通用事件与 backend 原始事件
- Audio AI：借用应用 audio capture 挂载 AFE（VAD / WakeNet / DOA）
- `esp_llm_service_set_wakeup_cancel_response()` 在 create 之后、且 WakeNet 已启用时调用
- `trigger_wakeup()` / `keep_awake()` / `trigger_sleep()` 支持按键与按住说话
- 设置 `ESP_LLM_SERVICE_MCP_ENABLE` 后编译 MCP 会话工具

## 目录结构

```
esp_llm_service/
├── include/
│   ├── esp_llm_service.h       会话生命周期、媒体、控制和事件 API
│   ├── esp_llm_adapter.h       各厂商实现的 backend adapter 契约、能力位和 ESP_LLM_PTS_ABSENT
│   ├── esp_llm_common.h        共享事件类型和 audio AI 策略
│   ├── esp_llm_scheduler.h     服务名和上行任务名
│   └── esp_llm_service_mcp.h   MCP 会话工具
├── private_include/            与仓库内 adapter 共享的辅助 API（PTS 辅助函数、adapter 上下文）
├── src/                        服务、媒体、audio AI、事件和 MCP 实现
└── test_apps/                  契约测试
```

实现与评审指引见 [agent.md](agent.md)，其中包含所有权、启停顺序、四条媒体流、audio AI、事件、线程契约与评审检查清单。

## Backend 适配器

每个 adapter 都是独立组件，实现 `esp_llm_adapter.h` 契约并提供 typed create 函数。产品例程位于 [`adf_examples/ai_agent`](../../adf_examples/ai_agent)。

| 适配器 | 传输 | 音频 | 视频上行 | 视频下行 | 例程 |
| --- | --- | --- | --- | --- | --- |
| [esp_llm_baidu](../esp_llm_baidu) | BRTC | OPUS 或 PCM 16 kHz | 按场景启用的相机流或抓拍 | 生成图像 | [esp_llm_baidu_agent_app](../../adf_examples/ai_agent/esp_llm_baidu_agent_app) |
| [esp_llm_coze](../esp_llm_coze) | WebSocket | OPUS 16 kHz | 不支持 | 不支持 | [esp_llm_coze_agent_app](../../adf_examples/ai_agent/esp_llm_coze_agent_app) |
| [esp_llm_tongyi](../esp_llm_tongyi) | WebSocket | OPUS 16 kHz | 通过 `send_frame()` 发送一次性 JPEG | 不支持 | [esp_llm_tongyi_agent_app](../../adf_examples/ai_agent/esp_llm_tongyi_agent_app) |
| [esp_llm_volc](../esp_llm_volc) | Volc RTC | G.711A 8 kHz 或 OPUS | 适配器支持 | 适配器支持 | [esp_llm_volc_agent_app](../../adf_examples/ai_agent/esp_llm_volc_agent_app) |
| [esp_llm_xiaozhi](../esp_llm_xiaozhi) | WebSocket 或 MQTT+UDP | OPUS 16 kHz（服务端下行协商支持 8-48 kHz） | 不支持 | 不支持 | [esp_llm_xiaozhi_agent_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_agent_app) / [esp_llm_xiaozhi_lite_app](../../adf_examples/ai_agent/esp_llm_xiaozhi_lite_app) |

## 架构

```mermaid
flowchart LR
  subgraph APP["应用持有的媒体图"]
    MIC["麦克风 / audio capture"]
    CAM["摄像头 / video capture"]
    VP["Video player（DAC + LCD）"]
    CTRL["应用控制线程"]
    EVT["事件订阅者"]
  end

  subgraph LLM["esp_llm_service core"]
    AU["AUDIO_UP (0)<br/>audio uplink task"]
    VU["VIDEO_UP (1)<br/>video uplink task"]
    AD["AUDIO_DN (2)<br/>共享 provider"]
    VD["VIDEO_DN (3)<br/>同一 provider"]
    AI["audio_ai_cfg<br/>AFE sidecar"]
    HUB["event hub publish"]
    LIFE["esp_service 生命周期"]
  end

  subgraph BACKEND["Backend adapter"]
    OPS["adapter ops + context"]
    SDK["厂商 SDK / 云端"]
  end

  MIC -->|"esp_media_service_link"| AU
  CAM -->|"esp_media_service_link"| VU
  AU --> OPS
  VU --> OPS
  OPS --> SDK
  SDK --> OPS
  OPS --> AD
  OPS --> VD
  AD -->|"一条 provider link"| VP
  VD -.->|"同一条 link"| VP
  AD -.->|"direct callback"| CTRL
  VD -.->|"direct callback"| CTRL
  MIC -.->|"只为 AFE 借用"| AI
  AI --> HUB
  OPS --> HUB
  HUB --> EVT
  CTRL --> LIFE
  LIFE --> OPS
```

## 媒体流

LLM 通过四个 stream ID 与 `esp_media_service_link()` 通信：

```c
ESP_LLM_MEDIA_STREAM_AUDIO_UP  /* capture → LLM */
ESP_LLM_MEDIA_STREAM_VIDEO_UP  /* camera → LLM */
ESP_LLM_MEDIA_STREAM_AUDIO_DN  /* LLM → player */
ESP_LLM_MEDIA_STREAM_VIDEO_DN  /* LLM → display */
```

`esp_llm_service_cfg_t.streams[]` 是流开关和格式的唯一来源。Typed adapter 的 DEFAULT 会预填 codec 与采样率；应用打开要用的流，再用同一份 `info` 创建 capture/player。create 之后可用 `esp_llm_service_get_stream_info()` 读回这些格式。Adapter 负责校验 codec/rate/channel，不能接受时返回 `ESP_ERR_NOT_SUPPORTED`。

## 快速开始

优先使用 adapter 提供的 typed wrapper，例如 `esp_llm_volc_create()`、`esp_llm_baidu_create()`、`esp_llm_coze_create()`、`esp_llm_tongyi_create()` 或 `esp_llm_xiaozhi_create()`。

```c
esp_llm_volc_cfg_t cfg = ESP_LLM_VOLC_CFG_DEFAULT();
cfg.iot.product_key = "...";

const esp_media_track_info_t *audio_up =
    &cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info;
const esp_media_track_info_t *audio_dn =
    &cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_DN].info;

esp_capture_service_t *capture = app_create_capture(audio_up);
esp_player_service_t *player = app_create_player(audio_dn);

cfg.service.audio_ai_cfg.capture = capture;
cfg.service.audio_ai_cfg.feature_mask = ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN;

esp_llm_service_t *llm = NULL;
ESP_ERROR_CHECK(esp_llm_volc_create(&cfg, &llm));
ESP_ERROR_CHECK(esp_llm_service_set_wakeup_cancel_response(llm, true));

ESP_ERROR_CHECK(esp_media_service_link(
    ESP_SERVICE_BASE(capture), APP_AUDIO_CAPTURE_STREAM,
    ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP));
ESP_ERROR_CHECK(esp_media_service_link(
    ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    ESP_SERVICE_BASE(player), APP_AUDIO_PLAYER_STREAM));

esp_service_event_subscribe(ESP_SERVICE_BASE(llm), &sub);

esp_service_start(ESP_SERVICE_BASE(player));
esp_service_start(ESP_SERVICE_BASE(llm));
esp_service_start(ESP_SERVICE_BASE(capture));
```

典型生命周期如下：

```mermaid
flowchart TD
    A[创建 capture / player / LLM] --> B[链接媒体 stream]
    B --> C[订阅事件]
    C --> D[启动 player → LLM → capture]
    D --> E[发送文本 / 帧 / 取消回答]
    E --> F[停止 capture → LLM → player]
    F --> G[取消链接并销毁]
```

上面的 `APP_AUDIO_CAPTURE_STREAM`、`APP_AUDIO_PLAYER_STREAM` 与 helper 是应用占位符，不是 LLM API。

## 媒体通路

### 上行

把 capture source 连接到 `AUDIO_UP` 和/或 `VIDEO_UP`，必须在 start 之前完成。LLM 启动时，每条已启用且已连接的上行各自创建一条独立 consume task。任务从 provider acquire frame，调用 adapter `send_frame()`，再 release frame。RUNNING 或 ERROR 状态下再 link 上行会返回 `ESP_ERR_INVALID_STATE`。`esp_llm_service_enable_uplink_track()` 可以在不停止采集的情况下丢掉上送，并可从唤醒事件里调用。该门控跨 stop/start 保持。

应用也可以用 `esp_llm_service_send_frame()` 主动推送音频、视频或一次性 vision 图片。上行 `send_frame()` 不要求 PTS。已经由 linked provider 提供的 streaming frame 不要再手动推送。IMAGE 模式的 backend 可能在尚未请求快照时对视频帧返回 `ESP_OK` 并丢弃。

### Provider 下行

默认情况下，只要启用了下行流（音频和/或视频），LLM 就会创建一个共享 track manager，与是否设置 `downlink_cb` 无关。应用只需 link 一次，通常走 `AUDIO_DN`（无音频时用 `VIDEO_DN`），接到单个播放服务（纯音频接 `esp_audio_player_service`，音视频接 `esp_video_player_service`，均基于 `esp_player_service` 接口）。共享模式要求音视频下行在同一会话内同步结束 EOS；若音视频下行的生命周期相互独立，可设置 `cfg.service.disable_shared_downlink_cache = true`，为 `AUDIO_DN` 与 `VIDEO_DN` 分别导出独立缓存并连接到不同的播放器流：

```c
esp_media_service_link(
    ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
    ESP_SERVICE_BASE(player), APP_PLAYER_AUDIO_STREAM);
/* 开启 disable_shared_downlink_cache 且启用 VIDEO_DN 时： */
esp_media_service_link(
    ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_VIDEO_DN,
    ESP_SERVICE_BASE(player), APP_PLAYER_VIDEO_STREAM);
```

Adapter 必须填写 `frame->pts`，使用 `esp_llm_pts_from_pcm()` / `esp_llm_pts_from_video_fps()`。`ESP_LLM_PTS_ABSENT` 会被拒绝。无独立 DTS 时把 `frame->dts` 设为 PTS 或 `ESP_LLM_PTS_ABSENT`（service 会回填 PTS）。零值 `dts` 视为真实时间戳。`ESP_MEDIA_FRAME_FLAG_KEY` 标记新的 TTS 段或视频流（重置 PTS 游标），`ESP_MEDIA_FRAME_FLAG_EOS` 会转成空 EOS frame。默认 cache 为音频 16 KB、视频 128 KB，可在 create 前通过 `cfg.service.audio_downlink_cache_size` / `cfg.service.video_downlink_cache_size` 配置，或在 `esp_media_service_link()` 之前调用 `esp_llm_service_set_downlink_cache_size()` 调整。任一下行 provider 导出之后不能再改 cache。退出清理时请先停 capture，再停 LLM 与下行 sink（如 `esp_player_service`），并在调用 `esp_llm_service_destroy()` 前先 unlink 所有下行 sink。

### Downlink callback 旁路

Create 前设置 `downlink_cb`，即可观察音频和视频下行帧。它不会绕过 provider：若仍要播放，照常 link player。用 `frame->type` 分流。

```c
esp_llm_volc_cfg_t cfg = ESP_LLM_VOLC_CFG_DEFAULT();
cfg.service.downlink_cb = on_downlink;
cfg.service.downlink_cb_ctx = app_ctx;
```

Frame 及 payload 只在 callback 调用期间有效，需要留用时由应用复制。未 link player 时 callback 仍会收到帧；已启用的下行流仍可 `get_provider`。

## 音频 AI

`esp_llm_audio_ai_cfg_t` 是 LLM 唯一保留应用媒体句柄的位置。`capture` 始终归应用所有，只为挂载 AFE feature 与 callback 而被借用。

```c
cfg.service.audio_ai_cfg.capture = capture;
cfg.service.audio_ai_cfg.feature_mask =
    ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_VAD |
    ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_WN |
    ESP_AUDIO_CAPTURE_SERVICE_AI_FEATURE_DOA;
```

LLM 必须先于 capture 启动，以便挂载 AFE；capture 必须先于 LLM 停止，以便拆除 AFE。唤醒会发布 `ESP_LLM_EVENT_WAKEUP`（`esp_llm_wakeup_info_t`）。VAD 发布 `ESP_LLM_EVENT_VAD`，payload 为 `int` AFE 状态。DOA 以名为 `"DOA"` 的 backend-raw 事件发布，payload 为 `float`。若要在唤醒开始时取消当前回答，create 之后调用 `esp_llm_service_set_wakeup_cancel_response(llm, true)`（`feature_mask` 必须包含 WakeNet）。若产品需要唤醒前不上送麦克风，在 create 之后调用 `esp_llm_service_enable_uplink_track(llm, ESP_MEDIA_TRACK_TYPE_AUDIO, false)`，再在唤醒事件里打开。

## 事件

Adapter 用 `esp_llm_event_t` 调用 event dispatcher。Service 会深拷贝 envelope、`backend_event_name`（仅当 `common_id` 为 `ESP_LLM_EVENT_NONE`）与 payload 后再发布。

使用 `esp_service_event_subscribe()` 订阅。Callback 收到的是 `adf_event_t`，其中 `payload` 指向 `esp_llm_event_t`。`common_id` 表示跨 backend 通用语义；原始 backend 事件把 `common_id` 设为 `ESP_LLM_EVENT_NONE`，并以 event-hub ID `ESP_LLM_EVENT_BACKEND_RAW` 发布。

通用事件包括唤醒、VAD、已连接、已断开、媒体就绪、文本、错误与本轮交互完成。音视频下行数据不走事件。空的 `send_text()` / `send_custom_data()` 返回 `ESP_ERR_INVALID_ARG`。`esp_llm_service_get_capabilities()` 是 create 时 adapter 静态能力与 `cfg.streams[]` 已启用流的交集，不随 runtime uplink gate 变化。

## 注意事项

- 公开生命周期直接调用 `esp_service_start(ESP_SERVICE_BASE(llm))` 与 `esp_service_stop(ESP_SERVICE_BASE(llm))`。
- 停止顺序：先停 capture，再停 LLM，最后停 player。`audio_ai_cfg` 也要求这一顺序。
- 上行 provider 的 `acquire_frame` 返回 `ESP_ERR_INVALID_STATE`（例如 capture 已停止并 abort 了 provider）时，consume task 视为上游暂停：不发布错误，按 `ESP_LLM_SERVICE_UPLINK_FRAME_TIMEOUT_MS` 退避后继续轮询，因此 capture 可以先于 LLM 停止、晚于 LLM 启动。单次 `acquire_frame` 返回 `ESP_ERR_TIMEOUT` 时跳过本轮并继续轮询，不报错也不退出。其他非超时 acquire 错误会发布 `ESP_LLM_EVENT_ERROR` 并结束该路上行。
- `esp_llm_service_destroy()` 会通过 `esp_media_service_deinit()` 在需要时自动停止实例、释放 adapter 并在成功后把 handle 置为 `NULL`（使用 `audio_ai_cfg` 时仍建议先停 capture）。如果停止失败、上行任务仍在运行，或 adapter 没有释放，handle 会保留以便重试。
- Adapter `stop()` 返回前必须静默自己的 callback。
- 控制面 API 必须由一个应用线程串行调用。`enable_uplink_track` 是线程安全的，可从 event-hub handler 调用。callback 型 handler 在发布者线程（uplink task、AFE 回调或适配器 SDK 线程）上同步执行，应尽快返回。禁止在事件 handler 或 `downlink_cb` 中调用生命周期控制 API（`esp_service_start()`、`esp_service_stop()`、`esp_llm_service_destroy()`）或其他阻塞的控制面 API：重入生命周期调用会被拒绝，或因 stop 等待 uplink task 而超时或死锁。请改用 queue 订阅或投递到应用线程处理。
- `cancel_response` 只取消当前生成/TTS 回合，保留 backend 连接与对话 session。启用 `esp_llm_service_set_wakeup_cancel_response(llm, true)` 后，服务还会在 AFE 回调线程上调用它，因此可能与应用的 `send_*` 调用并发；适配器的 `cancel_response` 必须对发送、自身 SDK 回调和下行写入保持线程安全。
- 媒体 provider 的链接只能在服务处于 `INITIALIZED` 状态时进行；其他状态下链接会返回 `ESP_ERR_INVALID_STATE`。
- 下行 cache 大小只能在服务处于 `INITIALIZED` 状态且在 `esp_media_service_link()` 之前修改；任一下行 provider 导出之后该调用会被拒绝。

## 性能

| 项目 | 取值 |
| --- | --- |
| 下行 cache（音频） | 默认 16 KB，通过 `audio_downlink_cache_size` 或 `esp_llm_service_set_downlink_cache_size()` 调整 |
| 下行 cache（视频） | 默认 128 KB，通过 `video_downlink_cache_size` 或同一 API 调整 |
| 上行任务数 | 每条已启用且已连接的上行流一个任务，最多两个 |
| 上行任务栈 | 默认 8192 字节；用 `esp_service_scheduler_set_cb()` 调整 `aud_up` / `vid_up` |
| 上行任务优先级 | 默认 5；用同一个 scheduler 回调调整 |
| 上行任务核心 | 默认 0；PSRAM 栈不要用 `tskNO_AFFINITY` |
| 上行 acquire 超时 | `ESP_LLM_SERVICE_UPLINK_FRAME_TIMEOUT_MS`，默认 100 ms，范围 10-1000 ms |
| 上行停止超时 | `ESP_LLM_SERVICE_UPLINK_STOP_TIMEOUT_MS`，每个任务默认 5000 ms，范围 100-15000 ms |
| 下行 track manager | 默认一个共享 manager；开启 `disable_shared_downlink_cache` 时音视频各自独立 |
| 事件发布 | 每次发布都会深拷贝 envelope、backend 事件名和 payload |

## SoC 兼容性

服务本身与芯片无关，能力取决于与之链接的各个服务。音频会话需要板级提供 `audio_adc` 和 `audio_dac`；视频流还需要相机和显示屏。Audio AI 功能依赖 `esp_audio_capture_service` 的 AFE 支持，单核 SoC 上上行任务的核心 ID 必须为 0。

仓库内的 adapter 在 ESP32-S3、ESP32-S31 和 ESP32-P4 上验证。各 adapter 的具体限制见对应的 adapter README。

## FAQ

**为什么服务不自己创建 capture 和 player？**

不同产品需要的播放器流数量不同，是否有相机、提示音如何混音也各不相同。把这些对象留在应用侧，同一张媒体图就能同时服务 LLM、本地提示音和 URL 播放，更换 backend adapter 时也不必改动媒体图。

**为什么 player 要先启动，capture 要最后启动？**

player 必须在第一帧下行数据到达之前就绪；LLM 必须在 capture 启动之前处于运行状态，`audio_ai_cfg` 中的 AFE sidecar 才能挂载到 capture 服务上。停止顺序相反，这样 AFE 能在 capture 消失前先拆除。

**为什么调用 `enable_uplink_track()` 后 `esp_llm_service_get_capabilities()` 不变？**

能力在 create 时一次性确定，是 adapter 静态能力位与 `cfg.streams[]` 已启用流的交集。上行门控只是运行期的上送过滤，并不改变会话本身能做什么，因此不会重写该掩码。

**设置了 downlink callback，但没有声音。**

Callback 是旁路，不是 provider 的替代。若仍需渲染这些帧，同样要把 player link 到 `AUDIO_DN` 或 `VIDEO_DN`。

## 技术支持

如需技术支持，请使用以下链接：

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题报告和功能请求：[GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
