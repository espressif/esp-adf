# ESP RTMP Service

- [![组件注册](https://components.espressif.com/components/espressif/esp_rtmp_service/badge.svg)](https://components.espressif.com/components/espressif/esp_rtmp_service)
- [English](./README.md)

RTMP 服务是高层 RTMP 实现：与采集、dummy 或播放服务链接即可，无需自行处理协议握手与音视频管线。

覆盖完整 RTMP 栈：

- **RTMP / RTMPS**
- **Server** — 本地收流与转发
- **Pusher（SINK）** — 将音视频推送到直播服务器
- **Puller（SRC）** — 从直播 URL 拉取音视频

典型用途：

- 将实时音视频推送到 YouTube 等收流服务器
- 在本地部署 RTMP 服务器，用于实时视频或音频应用

## 功能

- 基于 URL 配置（`rtmp://` / `rtmps://`）
- 与其他媒体服务链接，无需自行管理帧
- 一个实例对应一种角色：SERVER、SRC（拉流）或 SINK（推流）
- 交错音视频在 link 时使用共享缓存
- 可通过 `esp_service_scheduler` 覆盖线程资源

## 数据流

```mermaid
flowchart LR
    Dummy["dummy / capture SRC"] -->|"link"| Push["rtmp SINK 推流"]
    Push --> URL["rtmp://host/app/stream"]
    URL2["rtmp://host/app/stream"] --> Pull["rtmp SRC 拉流"]
    Pull -->|"link"| Sink["dummy / render SINK"]
    Clients["ffmpeg / 另一块 ESP"] --> Server["rtmp SERVER"]
```

简要规则：

- SINK 与 SRC 传输基本音视频帧，不是 FLV 文件字节
- SERVER 没有 `esp_media_service_link` 数据通路
- SINK 在 start 时连接，只使用当时已经存在的轨道。先加上这些轨道，再启动 SINK，最后启动 source 任务。拉流先启动 RTMP source，再启动下游 sink，这样轨道队列先于读取存在。停止时顺序相反
- 不要把 `esp_muxer_service` 的流式封装字节送入 RTMP；muxer 与 RTMP 应共享同一路基本音视频源

## 调用顺序

```mermaid
flowchart TD
    A[esp_rtmp_service_create role] --> B[setup / set_url]
    B --> C[optional esp_media_service_link]
    C --> D[esp_service_start]
    D --> E[optional query for SERVER]
    E --> F[esp_service_stop]
    F --> G[断开连接 / deinit 成功后 free]
```

## 典型用法

### 推流（SINK）

```c
esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SINK);
esp_rtmp_service_t *rtmp = NULL;
ESP_ERROR_CHECK(esp_rtmp_service_create(&cfg, &rtmp));
esp_rtmp_service_setup_t setup = ESP_RTMP_SERVICE_SINK_SETUP_DEFAULT();
ESP_ERROR_CHECK(esp_rtmp_service_setup(rtmp, &setup));
ESP_ERROR_CHECK(esp_rtmp_service_set_url(rtmp, "rtmp://192.168.1.10/live/stream0"));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(rtmp), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(rtmp)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(src)));
```

### 拉流（SRC）

```c
esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SRC);
esp_rtmp_service_t *rtmp = NULL;
ESP_ERROR_CHECK(esp_rtmp_service_create(&cfg, &rtmp));
esp_rtmp_service_setup_t setup = ESP_RTMP_SERVICE_SRC_SETUP_DEFAULT();
ESP_ERROR_CHECK(esp_rtmp_service_setup(rtmp, &setup));
ESP_ERROR_CHECK(esp_rtmp_service_set_url(rtmp, "rtmp://192.168.1.10/live/stream0"));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(rtmp), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(rtmp)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(sink)));
```

### 服务器

```c
esp_rtmp_service_cfg_t cfg = ESP_RTMP_SERVICE_CFG_DEFAULT(ESP_RTMP_SERVICE_ROLE_SERVER);
esp_rtmp_service_t *server = NULL;
ESP_ERROR_CHECK(esp_rtmp_service_create(&cfg, &server));
esp_rtmp_service_setup_t setup = ESP_RTMP_SERVICE_SERVER_SETUP_DEFAULT();
ESP_ERROR_CHECK(esp_rtmp_service_setup(server, &setup));
ESP_ERROR_CHECK(esp_rtmp_service_set_url(server, "rtmp://0.0.0.0:1935/live"));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(server)));
esp_rtmp_service_query(server);
```

URL 形态：

| 角色 | URL |
| --- | --- |
| SERVER | `rtmp[s]://host:port/app` |
| SRC / SINK | `rtmp[s]://host:port/app/stream` |

## 调度器

| 角色 | 线程名宏 | 默认名称 |
| --- | --- | --- |
| SINK | `ESP_RTMP_SERVICE_PUSH_TASK_NAME` | `rtmp_push` |
| SRC | `ESP_RTMP_SERVICE_SRC_TASK_NAME` | `rtmp_src` |
| SERVER | `ESP_RTMP_SERVICE_SERVER_TASK_NAME` | `rtmp_server` |

在 `esp_service_scheduler_set_cb()` 中匹配 create 时的 `name` 以及上表线程名。

## 配置项

角色编译开关：`ESP_RTMP_SERVICE_SRC_SUPPORT`、`ESP_RTMP_SERVICE_SINK_SUPPORT`、`ESP_RTMP_SERVICE_SERVER_SUPPORT`。

## 事件

通过 `ESP_SERVICE_BASE(rtmp)` 调用 `esp_service_event_subscribe()` 订阅。RTMP 服务会发布：

- SRC/SINK 远端断开：`ESP_RTMP_SERVICE_EVENT_PEER_CLOSED`
- SERVER 新客户端：`ESP_RTMP_SERVICE_EVENT_SERVER_CLIENT_CONNECTED`
- SERVER 拉流端开始 / 停止：`ESP_RTMP_SERVICE_EVENT_SERVER_PULLER_STARTED` / `STOPPED`，携带流名

事件载荷为 `esp_rtmp_service_event_payload_t`。基础生命周期转换仍使用 `ESP_SERVICE_EVENT_STATE_CHANGED`。

## 注意事项

- Setup 与 `set_url` 要求服务处于停止状态
- SINK 必须先 link 上游 source 再启动；未 link 的 SINK 启动时返回 `ESP_ERR_INVALID_STATE`。先加上游轨道再启动 SINK。connect 只使用这些轨道，不会等待后加的轨道
- SINK 已经发出一帧之后，上游 track abort 会结束推流线程。再次启动前先 stop
- 除 `ESP_ERR_NO_MEM` 与 `ESP_ERR_NOT_SUPPORTED` 外，推流发送失败会发布一次 `PEER_CLOSED` 并结束推流线程。未配置轨道的帧会被跳过。服务内部不重连
- 不支持的 codec 会被跳过。已支持的编码格式允许采样率、声道、宽、高、帧率为 0，协议栈从码流读取这些值。已知真实参数时应填上
- 轨道更新不会改变本次推流会话。要应用新参数需先 stop 再 start
- RTMP source 更新轨道时会等到有空闲的控制槽。`stop` 会 abort track manager，该 abort 会唤醒这次等待
- `esp_rtmp_service_query()` 仅适用于 SERVER
- SERVER 是开放服务器：不对客户端鉴权，任何能访问该端口的客户端都可以推流或拉流
- SERVER 仅在 `set_url` 使用 `rtmps://` 时启用 TLS。服务器仍需要自己的证书
- SRC 与 SINK 的 `rtmps://` 在未提供 CA 且未设置 `crt_bundle_attach` 时会打印警告；若开启 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`，则使用 `esp_crt_bundle_attach` 校验对端
- SRC 默认自行判断关键帧：MJPEG 每一帧都是关键帧，H.264 在 IDR NAL 处恢复。上游已经正确标记关键帧时，设置 `src.trust_key_frame`
- H.264 拉流时，单独的 Annex B SPS/PPS 参数包不会作为视频帧交给解码器。接收端最多缓存 4096 字节参数，等待下一帧关键帧。若关键帧缺少参数则在写入前补齐，时间戳取自关键帧。
- Sink 通过 link 的 `get_request` 请求全局交错缓存
- 由所有者任务调用 `esp_media_service_deinit()`，仅在返回 `ESP_OK` 后 free。失败保留句柄供重试。销毁前停止外部调用和 MCP 分发，并断开媒体连接；不要在回调内调用。

## 示例

推流、拉流与服务器演示见 [`examples/rtmp_service`](./examples/rtmp_service/README_CN.md)。

## MCP 工具

当 `CONFIG_ESP_RTMP_SERVICE_MCP_ENABLE=y`（依赖 `CONFIG_ESP_MCP_ENABLE`）时：

- 配置 / 控制类工具覆盖 `setup`、`set_url`、`start`、`stop` 与 `query`
- 通过 `esp_rtmp_service_mcp_schema_get()` 与 `esp_rtmp_service_tool_invoke()` 注册
- 媒体 link / unlink 仍属于 `esp_media_service` MCP；媒体帧不会经过 MCP

UART 验证请参见 `rtmp_service` 例程中的 MCP 操作指南。

## 技术支持

请通过以下渠道获取技术支持：

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能请求：[GitHub issue](https://github.com/espressif/esp-adf/issues)
