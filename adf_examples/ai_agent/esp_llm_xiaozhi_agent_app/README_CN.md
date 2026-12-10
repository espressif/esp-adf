# 小智智能体（C 版）

- [English](./README.md)
- 例程难度：⭐⭐

## 例程简介

本例程演示用 C 语言接入 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) 云端语音对话。设备完成 Wi-Fi 配网和激活后，用唤醒词打开会话、上传 Opus 并播放回复；提示音、OTA 和 MCP 工具与小智固件的交互对齐，底层使用 ADF 服务：

- 会话和上下行音频走 `esp_llm_xiaozhi`，接在 `esp_llm_service` 上。
- 小智协议（签到、MQTT、WebSocket、UDP 音频、识图上传）由 `espressif/esp_xiaozhi` 完成。
- MCP 用 mcp-c-sdk。Wi-Fi 用 `esp_wifi_service` 的 HTTP SoftAP 配网。屏幕用 `esp_lvgl_adapter` 和 [xiaozhi-fonts](https://github.com/78/xiaozhi-fonts)。

默认板子是 ESP32-S3 Korvo 2.3。

### 功能

| 能力 | 作用 | 配置 | 默认 |
| --- | --- | --- | --- |
| 语音对话 | Opus 16 kHz 单声道上下行 | 始终开启 | 开 |
| 唤醒词 | 唤醒前不上行；唤醒后开通道、上报唤醒词、播 `popup.ogg` | `Enable WakeNet wake-up` | 开 |
| 回声消除 | 通过 `esp_audio_capture_service` 的 SR AFE 启用上行 AEC | 始终开启 | 开 |
| 语音活动检测 | 判断语音起止 | `Enable voice activity detection` | 开 |
| 聆听模式 | AEC 开启时固定使用 `realtime`；播放期间保持采集，再次唤醒可打断当前 TTS 并恢复聆听 | 随 AEC 固定为 `realtime` | realtime |
| 屏幕状态和表情 | 待命 / 连接中 / 聆听中 / 说话中。已对齐的表情是 SPIFFS 里的 EFC，其余用 Twemoji | `Emotion display` 默认 With text；`Play EFC emotion clips` | 开 |
| 提示音 | 配网、激活、成功、唤醒、升级、错误 | SPIFFS 里的 OGG | 开 |
| 音量 | MCP 工具 `self.audio_speaker.set_volume` | 始终注册 | 开 |
| 识图 | MCP 工具 `self.camera.take_photo`，抓一张 JPEG 上传 | `Enable camera` | 板子有摄像头时开 |
| OTA | 签到发现新固件后用 `esp_ota_service` 写入另一槽并重启 | 签到 URL 见下文 | 开 |

唤醒词模型默认使用 `wn10_nihaoxiaozhi`（ESP32-S3 默认配置）。上报给服务器的字符串是 `Wake word reported to Xiaozhi server`，默认「你好小智」。

### 工作流程

```mermaid
flowchart TD
    boot[上电] --> wifi{NVS 里有 Wi-Fi?}
    wifi -->|没有| ap["SoftAP Xiaozhi-XXXX<br/>浏览器打开 http://192.168.4.1"]
    ap --> sta[STA 拿到 IP，关掉配网热点]
    wifi -->|有| sta
    sta --> check["POST 签到 URL<br/>检查版本，取聊天地址"]
    check --> ota{有新固件?}
    ota -->|有| upgrade[下载并重启]
    ota -->|没有| act{需要激活?}
    upgrade --> act
    act -->|是| code[显示并播报激活码，每 10 秒再问一次]
    code --> act
    act -->|否| idle[待命]
    idle --> wake[唤醒词]
    wake --> open["打开音频通道<br/>MQTT+UDP 或 WebSocket"]
    open --> talk[聆听中 / 说话中]
    talk --> wake
    talk --> bye[服务端结束会话]
    bye --> idle
```

屏幕文案和提示音与小智一致：配网是「配网模式」加 `wificonfig.ogg`，激活是 `activation.ogg` 和逐位数字，成功是 `success.ogg` 后回到「待命」。唤醒后先「连接中」，通道打开再「聆听中」，TTS 期间是「说话中」。已经在听或在说时再次唤醒，不重新开通道，只打断当前回复并重新开始听。

### 里面用了什么

签到地址是编译期固定的。聊天用的服务器地址不写死，由签到响应下发，并记在 NVS 里。

| 环节 | 协议 | 说明 |
| --- | --- | --- |
| 签到 / 查版本 | HTTPS POST | `Xiaozhi Assistant` → `Default OTA URL`，默认 `https://api.tenclass.net/xiaozhi/ota/` |
| 控制面 | MQTT 或 WebSocket | 响应里两者都有时用 MQTT。hello、听、打断、MCP、TTS 状态走这条 |
| 音频 | UDP 或 WebSocket | MQTT 模式下 Opus 走 UDP，AES-CTR 加密。只有 WebSocket 时，控制 JSON 和 Opus 二进制走同一条连接 |
| 识图 | HTTPS POST | 地址和 token 来自 MCP `initialize` 的 `capabilities.vision`，不是签到 URL |
| 固件升级 | HTTPS 下载 | 签到响应里的 `firmware.url`，`esp_ota_service` 写到另一个 OTA 槽 |
| 配网 | HTTP SoftAP | 热点名 `Xiaozhi-%02X%02X`（SoftAP MAC 后两字节），门户 `http://192.168.4.1` |

上行是本机采集，经过 AEC / VAD / WakeNet 后编码成 Opus。下行 Opus 交给播放器。本地提示音和 TTS 分开，提示音在唤醒用的播放流上。

### 自定义

**换自己的服务器**

1. `idf.py menuconfig` → `Xiaozhi Assistant` → `Default OTA URL`，改成自己的签到地址，例如 `https://example.com/xiaozhi/ota/`。
2. 重新编译烧录。这个地址编进固件，只改 NVS 不会换签到 URL。
3. 自己的服务要按小智签到协议返回 JSON。聊天地址放在 `websocket`（`url`、`token`）和 / 或 `mqtt`（`endpoint`、`client_id`、`username`、`password`、`publish_topic`、`subscribe_topic`）。两者都有时本例程用 MQTT，音频走 UDP。
4. 擦掉 NVS，否则还会连上一次签到存下来的聊天地址。改分区表时需要整片擦除：`idf.py erase-flash`。
5. 识图地址不在这里配。服务器在 MCP `initialize` 里下发 `capabilities.vision.url` 和 `token`，设备再把 JPEG POST 过去。

**换配网方式**

`Xiaozhi LLM agent application` → `Wi-Fi`：

- 默认：`XIAOZHI_WIFI_SSID` 留空。NVS 没有档案时开 SoftAP 配网；配过之后下次直接连，不再开热点。
- 实验室固定热点：填上 SSID 和密码，跳过配网门户。凭据会进固件，不要提交真实密码。
- 关掉 `Enable HTTP SoftAP provisioning` 后，没有已存档案且 SSID 为空时不会再弹出配网页。

**换表情**

组件内置原来的 21 项表情作为默认表。应用可在调用 `xiaozhi_app_display_init(&cfg)` 时通过 `cfg.emotions` / `cfg.emotion_count` 替换、删减或增加资源，也可以通过 `cfg.custom_ops` 接入自定义显示后端，不需要修改组件。每项可以自定义服务器名字、资源类型、资源路径或 LVGL 图像描述符、备用文本。第一项是未知名字的默认脸。带文字界面由 LVGL 显示；纯图片模式不需要 LVGL，把 RGB565、JPEG、EFC、MJPEG 转成 RGB565 帧送 LCD。

`Xiaozhi display` → `Screen` 默认是 With text (LVGL)：状态、字幕和脸在同一屏。改成 Picture only (direct LCD) 后不创建文字，由 `xiaozhi_app_display` 直接通过 `esp_lcd` 输出 RGB565 帧。字体库里的 Twemoji 是 LVGL 描述符，纯图片模式不读取它，也不再链入字体库。EFC 和 MJPEG 都可以在没有 LVGL 时使用。`main` 只通过 `xiaozhi_app_display_*()` 接口操作显示，传 `NULL` 给 `xiaozhi_app_display_init(NULL)` 即自动启用默认表情表。

- 换成字体库里的另一张图：把这一行的 `emoji_xxxx_32` 改成别的符号。这些符号来自 xiaozhi-fonts 的 32px Twemoji。
- 换成自己的静态图：用 LVGL 图像转换工具生成 `const lv_image_dsc_t my_happy`，配置 `{ "happy", XIAOZHI_APP_DISPLAY_EMOTION_IMAGE, &my_happy, "🙂" }`。纯图片模式会跳过这类资源。
- 使用不依赖 LVGL 的静态图：将 RGB565 数组封装为 `xiaozhi_app_display_rgb565_t`，配置 `XIAOZHI_APP_DISPLAY_EMOTION_RGB565`；或放入 JPEG 文件并配置 `XIAOZHI_APP_DISPLAY_EMOTION_JPEG`。JPEG 解码器支持基线 JPEG，图片长宽需不超过显示区域。
- 服务器多了一个名字：照着加一行。表里没有的名字用第一行。

随工程附带的脸在 `spiffs/*.efc`，120×120、每秒 10 帧。边长用 120 而不是 125，是因为 EFC 的分块是 4 像素。超过 4 秒的动画只保留前 4 秒。`Play EFC emotion clips` 默认打开。

和服务器名字对上的是：`smile_static`→neutral，`smile`→happy，`laugh`→laughing，`snigger`→funny，`cry`→crying，`shy`→embarrassed，`shocked`→surprised，`panic`→shocked，`ponder`→thinking，`leisure`→relaxed，`yummy`→delicious，`asleep`→sleepy，`mock`→silly，`question`→confused。angry、sad、confident 名字相同。素材里没有 loving、winking、cool、kissy，这四行仍是 Twemoji。badminton、investigate、music、mute、sigh、yawn 没有对应的服务器名字，没有放进 flash。

自己换一份时写成：

```c
static const xiaozhi_app_display_emotion_t emotions[] = {
    {"happy", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/happy.efc", "🙂"},
};
xiaozhi_app_display_cfg_t cfg = XIAOZHI_APP_DISPLAY_CFG_DEFAULT();
cfg.emotions = emotions;
cfg.emotion_count = 1;
ESP_ERROR_CHECK(xiaozhi_app_display_init(&cfg));
```

EFC/MJPEG/JPEG 使用 POSIX 路径；静态 RGB565/LVGL 图使用对应的描述符，不能把路径与描述符混用。关闭 EFC 播放或动画文件不可用时，With text 显示这一行的备用文本；Picture only 尝试下一份可显示资源。`spiffs_data` 是 256 KB，提示音和这些表情放在一起。改过分区表后要整片擦除再烧。只烧应用、不烧 `spiffs_data.bin`（当前分区表起始地址 `0xF20000`，改过分区后用 `idf.py partition-table` 核对）时，屏幕上还是旧表情。

重新编码时用 `espressif/esp_efc_codec` 的 `pc/js/dist/encode_gif.mjs`。GIF 必须是整帧，透明色用黑色：

```bash
ffmpeg -y -i in.gif -t 4 -filter_complex \
  "[0:v]fps=10,scale=120:120:flags=neighbor,format=rgba,split[s0][s1];\
   [s0]palettegen=max_colors=24:reserve_transparent=1:transparency_color=black:stats_mode=diff[p];\
   [s1][p]paletteuse=dither=none:alpha_threshold=128" \
  -gifflags -offsetting-transdiff out.gif
node encode_gif.mjs out.gif out.efc 4
```

ffmpeg 默认会裁掉空白，只留下有内容的那一块。EFC 编码器把画布其余部分填成调色板第 0 色。这套图的第 0 色是白色，所以会看到一圈不透明白框，黑色色键只作用在裁出来的那一块上。`-gifflags -offsetting-transdiff` 让每一帧都是完整的 120×120，框外像素本身就是黑色色键。不要用默认的透明色 lime（`00FF00`），这块屏是 BGR，会看成青色。LVGL 后端使用解码出的 RGB565A8 帧保留色键透明度；目前按原生 120×120 显示，如需缩放，应同步处理颜色和 alpha 两个平面。

状态字（待命、聆听中等）在 `main/app_xiaozhi_strings.h`。提示音文件名也在这个头文件里，文件放在 `spiffs/`，烧录时写到 `spiffs_data`。

**其它常用项**

- 上报的唤醒词：`Wake word reported to Xiaozhi server`。本地识别模型在 `Component config` → `ESP Speech Recognition` 里选，ESP32-S3 默认配置为 `wn10_nihaoxiaozhi`。
- 关掉唤醒：`Enable WakeNet wake-up`。关掉后不再等唤醒词。
- 关掉识图：`Camera` → `Enable camera`。没有摄像头的板子这个选项不会出现。
- 默认音量：`Audio output volume`，默认 70，和小智一致。运行中可由 MCP 再改。
- 跑一段时间后退出：`Run time before shutdown`，0 表示一直运行。
- 换音频板：在 `main/app_media.h` 里改 `APP_MEDIA_MIC_GAIN_DB`、`APP_MEDIA_REF_GAIN_DB` 和 `APP_MEDIA_REF_CHANNEL`。参考通道默认 `0xff`，用多通道 ADC 的最后一个 slot；参考通道不在最后时改成具体序号。

### 文件结构

```
esp_llm_xiaozhi_agent_app/
├── main/
│   ├── app_main.c              Wi-Fi、配网结束和启动顺序
│   ├── app_agent.c             唤醒、聆听、MCP 工具、AFE 配置
│   ├── app_media.c             采集、播放和板级音频
│   ├── app_camera.c            单帧 JPEG
│   ├── app_xiaozhi_flow.c      签到、激活、提示音和状态文案
│   ├── app_xiaozhi_ota.c       固件下载和重启
│   ├── app_prompt.c            本地 OGG 提示音
│   └── Kconfig.projbuild
├── components/
│   └── xiaozhi_app_display/    屏幕和默认表情资源
├── spiffs/                     提示音和 EFC 表情
├── pytest_esp_llm_xiaozhi_agent.py  启动检查，匹配 Create 'xiaozhi_agent': ready
├── partitions.csv              两个 7 MB OTA 槽
├── sdkconfig.defaults
└── README_CN.md
```

## 环境配置

### 硬件要求

- 带 `audio_adc`、`audio_dac` 的开发板。识图还需要板级摄像头，屏幕用于表情。
- 16 MB Flash。分区表是 `ota_0` / `ota_1` 各 7 MB，再加上 `model` 和提示音分区。8 MB Flash 放不下两份应用。
- PSRAM。

默认开发板：

```bash
idf.py set-target esp32s3
idf.py bmgr -b esp32_s3_korvo_2_3
```

`idf.py set-target` 要在 `idf.py bmgr` 之前执行。换过分区表后第一次烧录用 `idf.py erase-flash`。

### 默认 IDF 分支

`esp_llm_xiaozhi` 要求 ESP-IDF 5.5 或更新版本。本例程使用 `esp_board_manager` 生成板级设备。

### 编译与烧录

```bash
cd adf_examples/ai_agent/esp_llm_xiaozhi_agent_app
idf.py set-target esp32s3
idf.py bmgr -b esp32_s3_korvo_2_3
idf.py menuconfig
idf.py -p PORT flash monitor
```

## 如何使用

1. 第一次上电，手机连接热点 `Xiaozhi-` 加 MAC 后两字节，浏览器打开 `http://192.168.4.1` 填写路由器。
2. 连上后设备签到。未激活时屏幕显示激活码并逐位播报，在小智控制台输入该码。
3. 进入「待命」后说「你好小智」。听到 `popup.ogg`、屏幕变成「聆听中」即可对话。
4. 说话过程中再次说唤醒词会打断当前回复。
5. 让它看东西时，服务器调用 `self.camera.take_photo`，设备拍一张 JPEG 并上传。

### 日志输出

```text
I (xxx) APP_MAIN: Start 'network': Wi-Fi connected
I (xxx) APP_AGENT: Create 'xiaozhi_agent': ready
I (xxx) APP_MAIN: Start 'xiaozhi_agent': ready
```

`Start 'network': Wi-Fi connected` 表示 STA 已经拿到 IP。`Create 'xiaozhi_agent': ready` 表示会话对象已创建。`Start 'xiaozhi_agent': ready` 表示主循环开始等待唤醒。

## 故障排除

### 配网热点不出现

NVS 里已经有 Wi-Fi 档案，或者 `XIAOZHI_WIFI_SSID` 不是空的。要重新配网就擦除 NVS，并确认 `XIAOZHI_WIFI_HTTP_PROV` 是开的。

### 签到失败

日志里 `getaddrinfo` 失败通常是路由器 DNS 解析不了签到域名。确认 STA 已拿到 IP，并且热点已经关掉（配网未退出时默认网卡仍可能是 AP）。签到 URL 在 `Default OTA URL`。

### 换了服务器仍连旧地址

签到 URL 改了并重新烧录后，聊天用的 MQTT 或 WebSocket 地址还在 NVS。擦除 NVS 后再开机，让设备重新签到。

### 表情是一块白框

表情 GIF 被裁成了内容区域，框外被填成调色板第 0 色（白色）。按上面的命令整帧重编码，透明色用黑色，并烧录 `spiffs_data.bin`。

### 识图没有结果

`Enable camera` 要打开，板子要有摄像头。识图 URL 只有在会话建立、服务器下发 vision 能力之后才有。没有下发时日志是 `Vision explain URL is not set`。

## 技术支持

- 论坛：[esp32.com](https://esp32.com/viewforum.php?f=20)
- 问题反馈：[GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
