# ESP Muxer Service

- [![组件注册](https://components.espressif.com/components/espressif/esp_muxer_service/badge.svg)](https://components.espressif.com/components/espressif/esp_muxer_service)
- [English](./README.md)

`esp_muxer_service` 是面向应用开发者的高层 **媒体 sink**：把已编码的基本音频 / 视频帧封装进容器。链接任意媒体源并启动 muxer 后，即可在存储上得到文件、从队列读到封装字节流，或两者同时进行——无需自写封装循环、管理切片，也无需在应用里拷贝帧。

返回句柄为建立在 `esp_media_service` / `esp_service` 上的标准媒体服务。创建后调用 `esp_muxer_service_setup()` / `esp_muxer_service_set_storage_url()`，再 `esp_media_service_link()` 以及常规 start / stop。打包、文件 IO 与流式队列都留在服务内部，产品代码保持短而可复用。

典型场景：把采集或解封装后的 A/V 录到 SD、为自定义发送端产出直播 TS/FLV 字节流，或在写文件的同时推送封装包。

## 优势

- **用服务拼应用，而不是写 muxer 内部逻辑。** 创建 muxer、`setup()` 容器与模式、`esp_media_service_link()` 源、先启动 muxer 再启动源。录制、直播封装或两者兼有，都是同一套短调用。
- **任意源即插即用。** 可链接 [`esp_audio_capture_service`](../esp_audio_capture_service/README.md)、[`esp_video_capture_service`](../esp_video_capture_service/README.md)、[`esp_extractor_service`](../esp_extractor_service/README.md)、dummy 源或其他 `esp_media_service` SRC。帧在进程内传递，应用无需拷贝或重新打时间戳。
- **落盘只需路径，不必自己写文件。** 设置 `storage_dir` 或 `set_storage_url()`。服务可从已知扩展名推断容器、自动创建目录（最大深度 2），并可按时长切片。
- **直播封装不必再搭一条管线。** `STREAMING_ONLY` 或 `BOTH` 通过 `acquire` / `read` / `release` 给出封装后的容器字节（不是 `esp_media_frame_t`）。只有 TS 和 FLV 支持流式。
- **一种模式切换覆盖产品形态。** `STORAGE_ONLY` / `STREAMING_ONLY` / `BOTH` 共用同一 setup 结构，不必为“录像”和“推流”写两套代码。
- **固件可以很小。** `esp_muxer_register_default()` 只会拉入 menuconfig **ESP_Muxer Configuration** 中仍启用的容器。关掉不用的类型即可减小 Flash（见 [优化体积](#优化体积)）。

## 功能

- 面向任意媒体源的容器封装 sink（采集、extractor、dummy、协议源）
- 仅存储、仅流式或两者兼有
- 可从存储 URL 扩展名推断容器类型
- 自动创建存储目录（最大深度 2）
- 可选文件写 RAM 缓存
- 可选流式队列缓存
- 可通过 `esp_service_scheduler` 覆盖线程资源（`muxer_sink`）

## 数据流

```mermaid
flowchart LR
    SRC["media SRC<br/>capture / extractor / dummy"] -->|"esp_media_service_link"| MUX["muxer SINK"]
    MUX --> FILE["storage file<br/>TS/MP4/FLV/..."]
    MUX --> Q["streaming queue<br/>acquire / read / release"]
```

简要规则：

- muxer 不会作为媒体源。输出的是容器包，不是 `esp_media_frame_t`
- 链接产出基本 AAC / H264（或其他已映射编解码）的源。它可以在 muxer 启动后再发布轨道，但每一路流都必须在第一帧之前发布
- **先启动 muxer 再启动源**。流尚未加入时到达的帧不会写入
- 流式 API 仅在 start 之后的 `STREAMING_ONLY` 或 `BOTH` 模式下有效

## 调用顺序

```mermaid
flowchart TD
    A[注册 muxer] --> B[esp_muxer_service_create]
    B --> C[esp_muxer_service_setup]
    C --> D[可选 set_storage_url]
    D --> E[esp_media_service_link]
    E --> F[esp_service_start muxer]
    F --> G[esp_service_start src]
    G --> H[read_streaming_data / 存储文件]
    H --> I[先 stop 源再 stop muxer]
    I --> J[unlink / deinit 成功后 free]
```

## 典型用法

```c
#include "esp_muxer_default.h"
#include "esp_muxer_service.h"
#include "esp_muxer_service_ops.h"
#include "esp_media_service.h"
#include "esp_service.h"

ESP_ERROR_CHECK(esp_muxer_register_default());

esp_muxer_service_cfg_t cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
esp_muxer_service_t *muxer = NULL;
ESP_ERROR_CHECK(esp_muxer_service_create(&cfg, &muxer));

esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
setup.muxer_type = ESP_MUXER_TYPE_TS;
setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
setup.ram_cache_size = 16 * 1024;
ESP_ERROR_CHECK(esp_muxer_service_setup(muxer, &setup));

ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(muxer)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(src)));

uint8_t buffer[4096];
size_t size = sizeof(buffer);
ESP_ERROR_CHECK(esp_muxer_service_read_streaming_data(muxer, buffer, &size, 2000));

esp_service_stop(ESP_SERVICE_BASE(src));
esp_service_stop(ESP_SERVICE_BASE(muxer));
esp_media_service_unlink(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                         ESP_SERVICE_BASE(muxer), ESP_MEDIA_DEFAULT_STREAM);
if (esp_media_service_deinit(ESP_SERVICE_BASE(muxer)) == ESP_OK) {
    free(muxer);
}
```

若要落盘，将 `mode` 设为 `STORAGE_ONLY` 或 `BOTH` 并设置 `storage_dir`（例如 `/sdcard/muxed`），或调用 `esp_muxer_service_set_storage_url()` 传入如 `/sdcard/muxed/clip.ts` 的路径。

## 创建配置

`esp_muxer_service_cfg_t`：

| 字段 | 说明 |
| --- | --- |
| `name` | 调度 / MCP 使用的服务名；`NULL` 使用 `esp_muxer_service` |

## Setup

在 stop 状态下通过 `esp_muxer_service_setup_t` 应用：

| 字段 | 说明 |
| --- | --- |
| `muxer_type` | 容器类型（默认 `ESP_MUXER_TYPE_TS`） |
| `storage_dir` | 切片文件目录；`NULL` 且未设 URL 时关闭存储 |
| `slice_duration` | 切片时长（ms）；`0` 表示 5 分钟 |
| `ram_cache_size` | 文件写 RAM 缓存；`0` 使用默认值 |
| `streaming_cache_size` | 流式队列缓存；`0` 使用默认值 |
| `mode` | `STORAGE_ONLY` / `STREAMING_ONLY` / `BOTH` |

`esp_muxer_service_set_storage_url()` 优先于 `storage_dir`，并在用 `NULL` 清除之前为每一次会话的每一片命名：第一片直接使用该 URL，第 N 片在文件名扩展名前插入 `_N`。启用存储时，文件名里可识别的扩展名（例如 `.mp4`、`.ts`、`.flv`）决定 `muxer_type`，并且优先于之后的 `esp_muxer_service_setup()`。仅在服务停止时可调用。

未设置 URL 时，文件名为 `muxed_<slice>.<ext>`，每次 start 切片序号都从 0 开始，因此下一次录制会覆盖上一次的文件。若要保留每段录音，先停止服务，再在下次 start 前用新路径调用 `esp_muxer_service_set_storage_url()`（例如 `/sdcard/muxed/clip-2.ts`）。`STREAMING_ONLY` 模式下忽略 URL，也不会创建 `storage_dir`。

## 运行时操作

```c
esp_muxer_service_acquire_streaming_data(muxer, &data, &size, timeout_ms);
esp_muxer_service_release_streaming_data(muxer);
esp_muxer_service_read_streaming_data(muxer, buffer, &inout_size, timeout_ms);
```

由所有者任务调用 `esp_media_service_deinit()`，仅返回 `ESP_OK` 时才能 free。失败保留对象并重试，禁止从回调直接销毁；先停止外部调用并断开媒体连接。示例在清理失败时终止，不释放对象，也不丢弃仍有效的句柄。

## 调度

安装 `esp_service_scheduler_set_cb()` 并匹配：

- 服务名：创建时 `name` 的前缀（默认 `esp_muxer_service`；例程 MCP 使用 `esp_muxer_service_mcp`）
- 线程名：`ESP_MUXER_SCHED_TASK`（`muxer_sink`）

默认工作线程：栈 6144、优先级 10、固定在核 0。工作线程始终绑核：调度器 `core_id` 小于 0（无亲和性）时映射到核 0。用 `strncmp(..., ESP_MUXER_SERVICE_NAME, ...)` 匹配 `service_name`，默认实例和带 `_mcp` 后缀的实例共用同一套 `muxer_sink` 配置。

## 优化体积

裁掉不用的容器，避免 `esp_muxer_register_default()` 把多余 muxer 链进固件。在 `idf.py menuconfig` 中打开：

```text
Component config → ESP_Muxer Configuration
```

各项默认均为 **y**。产品不写的类型请全部关掉：

| Kconfig | 容器 |
| --- | --- |
| `CONFIG_ESP_MUXER_MP4_SUPPORT` | MP4 |
| `CONFIG_ESP_MUXER_TS_SUPPORT` | MPEG-TS |
| `CONFIG_ESP_MUXER_OGG_SUPPORT` | OGG |
| `CONFIG_ESP_MUXER_WAV_SUPPORT` | WAV |
| `CONFIG_ESP_MUXER_FLV_SUPPORT` | FLV |
| `CONFIG_ESP_MUXER_CAF_SUPPORT` | CAF |
| `CONFIG_ESP_MUXER_AVI_SUPPORT` | AVI |

本例程 / 只写 TS 的典型录像产品应保持 `CONFIG_ESP_MUXER_TS_SUPPORT=y`，其余设为 **n**。对已禁用的 `muxer_type` 调用 `esp_muxer_service_setup()` 会返回 `ESP_ERR_NOT_SUPPORTED`。

另外：

- 若不调用 `esp_muxer_register_default()`，请只注册真正用到的 muxer
- 不需要 MCP 时关闭 `CONFIG_ESP_MUXER_SERVICE_MCP_ENABLE`
- 用 `esp_service_scheduler_set_cb()` 调整 `muxer_sink` 的栈 / 优先级 / 核，而不是给所有产品加大默认栈

## 配置项

- `ESP_MUXER_SERVICE_MCP_ENABLE`（依赖 `ESP_MCP_ENABLE`）
- 容器类型由 `esp_muxer` 的 **ESP_Muxer Configuration** 控制（`CONFIG_ESP_MUXER_*_SUPPORT`）

## 注意事项

- 运行中调用 setup / `set_storage_url` 会返回 `ESP_ERR_INVALID_STATE`
- 未链接源时 start 返回 `ESP_ERR_INVALID_STATE`
- 仅存储模式下，流式读接口会失败
- 只有 TS 和 FLV 支持流式。`STREAMING_ONLY` / `BOTH` 使用其他类型（包括 MP4）时，setup 和 start 返回 `ESP_ERR_NOT_SUPPORTED`
- 所有 `add_*_stream` 必须在第一包 `add_*_packet` 之前完成。start 之后、写入任何包之前发布的轨道仍会加入。第一包之后出现的轨道不会加入，其帧也不写入。不支持修改或删除已加入的流：先停止，改源后再启动。源丢掉的轨道不再写帧
- 读缓冲区过小返回 `ESP_ERR_INVALID_SIZE` 并保留该块，供下次读取；未 acquire 就 release 返回 `ESP_ERR_INVALID_STATE`
- 不要把封装后的容器字节喂给 RTMP/RTSP sink，那些服务消费的是基本帧。录制与直播推流应对**同一源**分别链接
- stop / deinit 前必须释放已获取的流式缓冲区
- 文件存储需要已挂载的文件系统（通常通过 `esp_board_manager` 挂载 SD）

## 示例

参见 [`examples/muxer_service`](./examples/muxer_service/README_CN.md)，覆盖 dummy AAC 与 dummy H264+AAC 链接、board-manager SD 配置以及 MCP UART 验证。

## MCP 工具

当 `CONFIG_ESP_MUXER_SERVICE_MCP_ENABLE=y`（依赖 `CONFIG_ESP_MCP_ENABLE`）时：

- 配置 / 控制类工具覆盖 `setup`、`set_storage_url`、`start`、`stop`
- 通过 `esp_muxer_service_mcp_schema_get()` 与 `esp_muxer_service_tool_invoke()` 向 service manager 注册
- 媒体 link / unlink 仍属于 `esp_media_service` MCP；封装字节不会经过 MCP

UART 端到端验证请参见 `muxer_service` 例程中的 MCP 操作指南。

## 技术支持

请通过以下渠道获取技术支持：

- 技术支持：[esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能请求：[GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
