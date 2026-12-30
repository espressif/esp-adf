# 用 Arduino 或 MicroPython 开始使用 ESP-ADF

[English](README.md)

下载对应 CI 作业的 ZIP 并解压。先看包内的 `BOARD.txt`，确认板名与实物相同。以下预览包面向 16 MB Flash、带 PSRAM 的开发板。使用时无需安装 ESP-IDF。烧录前备份原固件、脚本和数据，尤其是切换 Arduino 与 MicroPython 时，先核实两份固件的分区表。

| 开发板 | Arduino IDE | MicroPython |
| --- | --- | --- |
| ESP32-P4X Function EV (rev 3.1+) | 支持 | 支持 |
| ESP32-S31 Korvo-1 | 支持 | 暂无固件 |
| ESP32-S3 Korvo-2 V3 | 支持 | 预览，V3.1 已做串口测试 |

**第一次接板**　先运行 BoardInfo，核对板名、adf_lang 组件版本、源码修订号、IDF 和语言运行时。Configured 表示板型配置，Compiled 表示已编入，Probe 未检测时还须检查接线。接上扬声器再运行 FirstTone，无需网络和 SD 卡。开发包的 dirty 标记表示源码有本地修改。

用 `ADF.hasDevice("camera")` 或 `adf.has_device("camera")` 查询 Board Manager 中配置的名称，查询不会打开设备。用 `#if CONFIG_ADF_LANG_PLAYER` 或 `hasattr(adf, "Player")` 判断固件是否支持播放。OTA 通过 `AdfOta::available()` 或 `adf.Ota.available()` 检查升级分区。

**按手头的外设选第一步**

| 现场条件 | 先运行 | 看什么 |
| --- | --- | --- |
| 只有 USB 数据线 | BoardInfo | 核对板名，Arduino 串口发 `?` 重看。输出的推荐项取决于板型和编译配置 |
| 有扬声器 | FirstTone | 听短音，Arduino 串口发 `t` 再听一次 |
| 无扬声器，有镜头和已供电的屏幕 | CameraPreview | 移动手，确认画面随动作变化。P4 先检查 HMI 背光供电 |
| 有 FAT 卡 | Playlist、PlayAudio | 先确认根目录有 `tone.wav`，再播放。MicroPython 可用下文的 USB 命令免拔卡补文件 |

## Arduino IDE

1. 使用已发布的 GitHub Release 时，直接在 IDE **首选项 > 附加开发板管理器网址** 添加 `https://github.com/espressif/esp-adf/releases/download/arduino-latest/package_esp_adf_index.json`（国内工具链镜像用 `package_esp_adf_index_cn.json`），在开发板管理器安装 **ESP-ADF Arduino** 后跳到第 3 步。
   若使用 CI 单板预览包，从对应 `adf_lang_arduino_board_package` 作业取出 `esp-adf-arduino.zip`，解压后在含索引的目录运行以下命令并在安装期间保持运行（Linux 环境需要 Python 3）：

   ```sh
   python3 -m http.server 18189 --bind 127.0.0.1
   ```

2. 仅本地预览包需要在 **首选项 > 附加开发板管理器网址** 添加 `http://127.0.0.1:18189/package_esp_adf_index.json` 并安装 **ESP-ADF Arduino**。该本地地址仅在上述服务运行时有效。
3. 选择带 **(ADF)** 的准确板型和串口。从 **文件 > 示例 > ESPADF > basic** 打开 **BoardInfo**，上传并以 115200 波特率查看串口。必要时打开监视器后复位。检查 SD、LCD 和编解码器配置。
4. 上传 **FirstTone**，听约一秒的短音。再打开 **PlayAudio**，准备好下方的 SD 卡后再上传。阻塞式 `player.playAndWait("/sdcard/tone.wav", 15000)` 会在首次使用时初始化，完成后释放自己创建的播放器。返回失败时检查 `player.lastError()`。需要处理按键时参考 **PlaybackControls**。

## MicroPython

1. 从 `adf_lang_micropython_build` 取出并解压对应板型的 `esp-adf-micropython-*.zip`。ADF 模块已编入固件。关闭其他串口工具，在解压目录中安装主机工具。Linux 或 macOS 建议先运行 `python3 -m venv .venv` 和 `source .venv/bin/activate`。

   ```sh
   python3 -m pip install 'esptool>=5,<6' mpremote
   ```

2. 执行 `BOARD.txt` 中的烧录命令，把 `PORT` 替换为实际串口。保留目录结构及 `@flash_args`，它指定了引导程序、分区表、应用和 WakeNet 模型的写入地址。复位后如端口变化，请重新选择串口。

   如果出现 `The filesystem appears to be corrupted`，先停下并核实备份和包内分区表。默认 MicroPython 布局的文件系统从 `0x800000` 开始，双应用布局从 `0xea0000` 开始。切换布局时先备份并校验原数据。重新烧录应用不会清空旧文件系统。仅在确认可丢弃原数据后，按分区表擦除 VFS，重启让 MicroPython 初始化，再恢复脚本。

3. 先运行前两个命令，再准备 SD 卡并运行第三个。脚本也可在连接好 MicroPython 串口的 Thonny 中打开运行。

   ```sh
   mpremote connect PORT run examples/basic/BoardInfo.py
   mpremote connect PORT run examples/basic/FirstTone.py
   mpremote connect PORT run examples/audio/PlayAudio.py
   ```

4. 在 REPL 中试用下列接口。单次调用等待完成，失败时抛出异常。需要暂停、事件或异步操作时用 `adf.Player`、`adf.Recorder` 和 `wait_finished()`。操作结果可按名称或原元组索引读取。

   ```python
   import adf, os
   with adf.SDCard() as root:
       print(os.listdir(root))
   result = adf.play('/sdcard/tone.wav')
   print(result.state, result.err)
   ```

`adf.SDCard()` 复用 ADF 的 SD 卷，支持绝对路径的 `open()`、`os.stat()` 和 `os.listdir()`。退出时会关闭仍打开的文件。请勿同时用 `machine.SDCard` 挂载同一张卡。普通播放、录音无需手动挂载。

### 用 mpremote 运行网络示例

关闭 Thonny 的串口连接，运行 `mpremote devs` 找到端口。换板或换端口后，先运行 BoardInfo 识别固件。在 MicroPython 固件包或独立示例包的解压目录运行以下命令。将 `BOARD_ID` 替换为预期板型（如 `esp32_p4x_function_ev_board` 或 `esp32_s3_korvo_2_3`）。板名检查失败时命令会在发送配置前停止。

把解压目录放在个人专用目录下，在解压目录的上一级创建 `secrets.py`，只允许自己读取。把占位值换成本地配置。下面的 IP 仅供示意，请按后文启动服务并替换为电脑的局域网 IP。

```python
SSID = 'YOUR_WIFI_NAME'
PASSWORD = 'YOUR_WIFI_PASSWORD'
URL = 'http://192.0.2.1:8000/vad_trigger.mp3'
TCP = True
RETRY_UDP = False
VIDEO_ONLY = False
```

按示例选择一条命令。`InternetRadio` 使用直连 HTTP MP3。运行 `LiveAV` 前先把 `URL` 换成 RTMP 或 RTSP 地址，如 `rtsp://192.0.2.1:18554/demo/live`。RTSP 传输选项见下文。

```sh
mpremote connect PORT exec "import adf; assert adf.board_info()['board'] == 'BOARD_ID'" + run ../secrets.py + run examples/network/InternetRadio.py
mpremote connect PORT exec "import adf; assert adf.board_info()['board'] == 'BOARD_ID'" + run ../secrets.py + run examples/network/LiveAV.py
```

同一条命令中的两次 `run` 共享设备内存，无需上传配置文件。配置会经串口发往设备，固件可能在 NVS 保存网络设置。请勿在 URL 中包含凭据，勿将 `secrets.py` 提交、分享或放入 HTTP 服务目录。测试结束后删除不再需要的本地配置。

### 准备本地 SD 卡素材

发布包不包含音视频文件。请在电脑上新建 `sdcard/` 目录，自备 PCM WAV 短音频 `tone.wav`、MP3 音频 `vad_trigger.mp3` 和 H.264/AAC 短视频 `clip.mp4`。WAV 和 MP4 的播放时间请控制在 15 秒超时以内。使用读卡器时只需准备所选示例用到的文件。下方 USB 命令需要三个文件都在目录中。

### 用 USB 补齐 SD 卡素材（可选）

有读卡器时，直接按下一节复制即可。卡已插在 MicroPython 板上时，也可以在 Bash 或 PowerShell 中执行下面的整段命令。替换 `PORT` 和 `BOARD_ID`，只将电脑上的 `sdcard/` 目录挂载给可信设备。命令跳过已有文件，独占创建新文件并回读校验 SHA-256。

```sh
mpremote connect PORT mount sdcard + exec "
import adf, os, hashlib
assert adf.board_info()['board'] == 'BOARD_ID'
with adf.SDCard() as root:
    existing = [n.lower() for n in os.listdir(root)]
    for name in ('tone.wav', 'vad_trigger.mp3', 'clip.mp4'):
        if name in existing:
            print('Skipped', name)
            continue
        path = root + '/' + name
        src_hash, dst_hash = hashlib.sha256(), hashlib.sha256()
        with open(name, 'rb') as src, open(path, 'xb') as dst:
            while block := src.read(224):
                src_hash.update(block)
                if dst.write(block) != len(block):
                    raise OSError('Short write')
        with open(path, 'rb') as f:
            while block := f.read(4096):
                dst_hash.update(block)
        if src_hash.digest() != dst_hash.digest():
            raise OSError('Checksum mismatch', name)
        print('Verified', name)
"
```

如传输中断或校验失败，先检查卡上对应文件。确认是本次未完成的文件后，将其移走再重试。

## 按任务选示例

把本地 `sdcard/` **内的文件**复制到 FAT 格式 SD 卡根目录，先备份同名文件。录音会覆盖 `/sdcard/adf_demo.wav` 或 `/sdcard/adf_wake.wav`。请按板卡要求连接扬声器、麦克风和显示屏，P4 播放视频需要接好 HMI 子板和屏幕背光供电。串口完成消息只能验证软件流程。

Arduino 菜单从 `ESPADF` 下选择分类。MicroPython 包内脚本位于 `examples/分类/示例名.py`，可在脚本开头设置可选变量。仓库中每个示例目录包含同名的 `.ino` 和 `.py`。

| 分类 | 示例 | 预期结果 |
| --- | --- | --- |
| basic | BoardInfo | 打印板级配置和固件能力，无需 SD 卡。配置不代表外设已连接。 |
| basic | FirstTone | 向扬声器发送约 1 秒的 500 Hz 短音。无声先检查扬声器、功放供电和音量。 |
| audio | PlayAudio | 默认播放 `tone.wav`。将路径改为 `/sdcard/vad_trigger.mp3` 可试 MP3。 |
| audio | PlaybackControls | 播放 `vad_trigger.mp3`。在 20 秒内单击板上按键停止或重播。无按键时 Arduino 串口发 `t`，Python 自动切换。 |
| audio | Playlist | 扫描根目录的 MP3、WAV，顺序循环播放 20 秒。Arduino 串口发 `n` 切歌。只看文件列表可设 `LIST_ONLY` 为 `true` 或 `True`。 |
| audio | RecordAndPlay | 录 3 秒 WAV 后回放。只录音可设 `PLAY_BACK` 为 `false` 或 `False`。Python 还校验文件头和大小。 |
| video | PlayMP4 | 默认播放一次 `clip.mp4`。循环播放可设 Arduino `LOOP_VIDEO = true` 或 Python `LOOP = True`，分别用串口 `q` 或 Ctrl+C 停止。 |
| video | CameraPreview | 将相机采集的 100 帧画面按 4∶3 居中显示到 LCD，完成后释放设备。无需 SD 卡或麦克风。 |
| network | InternetRadio | 通过 Wi-Fi 播放直连 HTTP MP3 流，播放 30 秒或音频结束后关闭。无需 SD 卡。 |
| network | LiveAV | 播放局域网 RTMP 或 RTSP 音视频，15 秒后关闭。 |
| network | SipCall | 两端用麦克风、扬声器互拨，视频另需摄像头和屏幕。 |
| ai | WakeWord | 60 秒内对麦克风说“嗨，乐鑫”。看到 `Speak for three seconds` 后再说一句话，示例录制 3 秒到 SD 卡并回放。超时不录音。 |
| ai | AgentChat | 默认离线检查。支持通义语音和单图问答、小智语音、Coze 语音与文字。 |

S31 使用软件解码 H.264。建议先用短片验证，再试 320×180 长视频。长片实际播放时间可能略长于文件时长，请给超时参数留出余量。Linux 下可在解压目录运行 `sha256sum -c SHA256SUMS` 校验文件。

## 试用网络电台、语音唤醒和相机

- **InternetRadio** 需要一个直接返回 MP3 音频的 `http://` 地址。网页、播放列表和 HTTPS 地址不适用。可先在解压目录运行 `python3 -m http.server 8000 --directory sdcard`，用同一局域网内电脑的 IP 替换 `http://<电脑 IP>:8000/vad_trigger.mp3` 中的占位符。短文件播放结束会提前退出。直播测试请换成长时间的 MP3 流。
  - Arduino 串口监视器选择 115200 和换行，按提示逐行发送网络名、密码、URL。错过提示可按复位键。
  - MicroPython 按上文用 `mpremote` 连续运行本地配置和示例。也可以在 REPL 导入模块后调用 `InternetRadio.listen(ssid, password, url)`。
  - 仅在可信网络和串口上测试。连接信息可能保存在设备 NVS。请勿提交填过密码的脚本或分享串口记录。
- **WakeWord** 需要带 `wn9_hilexin` 的完整板包或固件。MicroPython 升级时使用 `@flash_args` 一起烧录模型和分区表，再执行 `mpremote connect PORT run examples/ai/WakeWord.py`。默认布局的模型位于 `0x780000`，双应用布局位于 `0xe20000`。先备份同名录音。
- **CameraPreview** 需要板型对应的摄像头和已供电的 LCD。P4 需接好 HMI 子板、相机排线和背光供电。运行 `mpremote connect PORT run examples/video/CameraPreview.py`，在镜头前移动物体检查画面。Arduino 用 `ADF.cameraPreview(100)`，MicroPython 用 `adf.camera_preview(frames=100)`。两者均等待预览结束后返回。

**P4**　运行电台时检查 `Radio position` 持续增长并确认扬声器有声。若 Wi-Fi 初始化失败，先检查 ESP-Hosted 协处理器和供电。

**S3**　用 `Recorder.readinto()` 和 `level()` 检查麦克风电平。摄像头预览报 258 时，先用 `adf.set_verbose(True)` 和 `adf.camera_preview(frames=4)` 检查传感器识别，再检查排线和供电。

## 常见问题

- 找不到 `ESPADF.h` 时检查选中的板型是否带 **(ADF)**。换用另一个 CI 作业的板包时，请在开发板管理器刷新索引并安装对应版本。
- 遇到 `ImportError` 时先核对 `BOARD.txt` 和串口，并在 REPL 中执行 `import adf`。常规 MicroPython 固件不含 ADF 原生模块。
- S31 Korvo-1 的默认接线使用 1 线 SDMMC，串口显示 `bus_width=1` 属于正常现象。P4 Function EV 保持 4 线。挂载失败时 ADF 会自动重试一次，仍失败请检查 FAT 文件系统、卡根目录的文件名和供电。
- 播放超时时先确认短片或音频的时长小于传入的 `timeout_ms`，再检查文件和外设。Arduino 显式调用 `begin()` 后，超时不会关闭用户持有的对象，可调用 `end()` 释放。

## 素材、操作速查和诊断

- **指南与文件校验**　在 Arduino 示例目录向上三级，从 `ESPADF/extras/` 查看指南。在 ZIP 解压目录运行 `sha256sum -c SHA256SUMS` 校验包内文件。独立包内 `examples.json` 列出配对示例及数量。将 `stubs/adf.pyi` 放到电脑项目的类型提示目录。它覆盖入门常用接口，不要上传到设备。
- **代码提示**　在 REPL 试 `help(adf)`，内置帮助的内容取决于固件。用 `adf.quick_help('topics')` 查主题，再试 `adf.quick_help('record')`。Arduino 建议从 `ESPADF.h` 开始，网络、按键和 Agent 使用 `AdfLang.h`。
- **普通输出与排障**　示例用 `ADF.setVerbose(false)` 或 `adf.set_verbose(False)` 将 IDF 全局日志设到 WARN。改为 true 或 True 查看 INFO，受编译选项限制。第三方组件也可能输出网络信息。关闭串口日志保存，使用可信终端，分享前删去账号、地址、令牌和对话内容。

| 任务 | Arduino | MicroPython | 怎么判断结果 |
| --- | --- | --- | --- |
| 等一次播放 | `player.playAndWait(path, 15000)` | `adf.play(path, timeout_ms=15000)` | 阻塞，默认音量 80，范围 0–100。超时单位毫秒，省略时默认一直等。Arduino 返回 bool，失败立即读 `lastError()` 和 `playbackHint(path)`。Python 返回 OperationResult，失败抛异常 |
| 改音量或停止 | `player.begin()` 后 `player.play(path)` | `with adf.Player() as p:` 内 `p.play(path)` | play 提交后返回。循环调用 `ADF.poll()` 或 `adf.poll()` 派发事件。`pause()`、`resume()`、`stop()` 控制第 0 路。停止后重新 `play(path)` |
| 录音 | `recorder.recordAndWait(path, 3000, 10000)` | `adf.record(path, seconds=3, timeout_ms=10000)` | 等待文件关闭。Arduino 录制时长为毫秒，Python 默认为 5 秒。使用绝对 WAV 路径 |
| 预览 | `ADF.cameraPreview()` | `adf.camera_preview()` | 默认阻塞显示 100 帧并释放。Arduino 检查 bool，Python 正常返回 None |
| 异步结果 | `player.play(path, &op)` 后 `ADF.waitFinished(op, 15000, &result)` | `with p.play_async(path) as op:` 内 `result = op.wait(15000)` | 等到结束仍须检查 `result.state` 为 `ADF_LANG_OP_STATE_COMPLETED` 或 `adf.OP_STATE_COMPLETED` 且 `err == 0`。失败、取消、超时分开处理 |

Arduino 等待后调用 `ADF.releaseOp(op)`，Python 退出操作上下文自动释放结果槽。协程用 `await op.wait_async(15000)`。同步或异步等待超时后均可在同一个上下文中继续等待。释放结果槽不会停止播放，先 `stop()` 再重播。便捷操作只负责自己创建的对象。显式打开的对象由调用方 `end()` 或 `close()`，关闭失败时保留对象重试。不要在事件回调里阻塞或销毁，设置标志后交给主循环。

**排障练习**　用 PlayAudio 依次试 `tone.wav`、`/sdcard/missing.wav`、`/sdcard/tone.wav`，在同一个 REPL 或草图内重试。相对路径先改为绝对路径，缺文件检查卡根目录。若打开失败，先关闭其他串口客户端、播放器和重复挂载，再检查供电和 FAT。解码失败时换已验证能播放的同格式文件。有进度但黑屏先查 P4 HMI 电源、排线、复位和背光。电台每 5 秒报告位置，遇到连接错误或停顿只重试一次。短文件结束会单独提示。唤醒示例每 10 秒显示处理后的 PCM 峰值，持续为零时检查麦克风。只有唤醒事件才表示模型触发。记录距离、尝试次数和实际回放。预览时移动色卡，连跑两轮再播放 WAV 以检查释放。

## 蓝牙音箱、动态照片和工具调用

- **A2DP**　S31 Arduino 用 `ADFPlayer p;` 创建长期持有的对象。检查 `p.begin(1, 72, false)`、`p.setVolume(100)`、`p.bluetooth("ADF-S31")` 的返回值，在循环中调用 `ADF.poll()`。手机选中该设备后，从低音量开始播放。`begin` 同时设置流和输出音量，流设为 100 可避免重复衰减。用 `p.bluetooth(nullptr)` 断开，再用 `p.end()` 释放。MicroPython 先检查 `hasattr(adf, "Player") and hasattr(adf.Player, "bluetooth")`。
- **Live Photo**　将带动态照片 XMP 标记和内嵌 MP4 的 JPG 放到 SD 卡。Arduino 使用 `p.begin(1, 80, true, true)` 和 `p.playAndWait("/sdcard/motion.jpg", 15000)`，MicroPython 使用 `adf.play('/sdcard/motion.jpg', video=True, timeout_ms=15000)`。这里播放的是内嵌视频。
- **MCP**　本地会话查询先调用 `agent.registerTools()` 或 `agent.register_tools()`，再用 `invokeTool` 或 `invoke_tool` 调用 `esp_llm_service_get_session`，参数为 `{}`。小智语音调音量需另行启用 `cfg.volume_tool = true` 或 `adf.Agent.xiaozhi(lite=True, volume_tool=True)`，默认关闭。
- 显式 `end()` 失败时保留对象重试。Arduino 对象析构时未能释放的资源会由后续 `ADF.poll()` 或 `ADF.end()` 重试。MicroPython 其他线程正在采集或联网时，等调用完成再重试 `adf.deinit()`。

## 实时音视频和 Agent

只在可信网络和私有终端操作。MicroPython 的配置变量在本地临时副本开头设置，或在 REPL 中赋值后执行 `exec(open('示例名.py').read())`，后者需要先将脚本传到设备。不要在仓库或共享日志中保存实际值。Arduino 串口监视器选换行，按提示逐行输入。三组联网示例均需要 SSID、PASSWORD。每次重试前先关闭上一轮会话。

1. **LiveAV**　在局域网电脑安装 MediaMTX 和带 libx264、drawtext、libmp3lame 的 FFmpeg。MicroPython 包、独立包或板包 extras 目录内运行 `bash live_streams.sh <电脑局域网IPv4> dual`。在源码树使用 `tools/adf_lang/live_streams.sh`。允许测试板访问 TCP 11935、18554 及 UDP 18000、18001。用 `rtmp://<电脑IP>:11935/demo/av` 或 `rtsp://<电脑IP>:18554/demo/live` 作为 URL。默认 H.264 320×240、10 fps，RTMP 搭配 MP3，RTSP 搭配 G.711 A-law。双轨先试 RTMP。RTSP 可选 TCP（`VIDEO_ONLY=False` 和 `TCP=True`）或 UDP（`TCP=False`）。在存在丢包的网络上先用 TCP。单独验收 TCP 时关闭 `RETRY_UDP`。允许切换传输时，Arduino 在 TCP 提示处输入 `auto`，MicroPython 设置 `TCP=True` 和 `RETRY_UDP=True`。停流后会关闭原会话并用 UDP 重试一次。若网络只开放 TCP，请不要开启重试。短测要求至少 10 个有效采样，开始播放后轨道不能丢失，位置不能倒退，最长连续停顿小于 5 秒，累计推进量至少达到采样耗时的 75%。这是示例的筛查阈值。串口时钟不能证明实际帧率、听感或音画同步。检查连续运动、时码、每秒的白块与短音是否同步。结束后重跑一次。用 Ctrl+C 停供流，再换 `video` 模式测 RTSP 纯视频，设置 `VIDEO_ONLY=True`、`TCP=True` 或串口两次答 yes。只应有 1 条视频轨，位置可能为 0，须看屏确认。`aac` 模式用于单独排查 AAC 兼容性。
2. **SipCall**　会发送现场声音。仅在双方同意的隔离局域网测试，UDP 不加密。先确认两板 IP，双方分别用 `udp://1001:local@<接听板IP>:5060`、`udp://1002:local@<主叫板IP>:5060`，local 是直连演示的占位值，使用服务器时替换为账号密码。先启动接听板。Arduino 输入 URI、yes（直连）、no（纯音频）、ACCEPT（接听下一通）。MicroPython 主叫设置 `URI`、`P2P=True`、`PEER='1002'`。反向时 Python 设 `ACCEPT=True` 且 PEER 留空。直连测试若使用其他端口，确保两端一致。通过注册服务器时改为服务器 URI、`P2P=False`。确认振铃、接听、双向说话、45 秒内自动挂断、重拨。显式启用双方的 `VIDEO=True` 或视频选项后才发送相机画面。事件 10 和 12 分别表示音频和视频会话开始，仍须在两端检查实际效果。
3. **AgentChat**　默认只在本地打开和释放会话。联网前准备 Wi-Fi 和 NTP。Arduino 从私有串口输入模式和配置，MicroPython 在本地 `secrets.py` 中设置 `UPLOAD` 和对应参数。选中以下模式会向所选服务上传麦克风音频，可能计费。用支持标准输入的串口终端，按 `c` 打断，`q` 退出，会话最长 90 秒。
   - 通义用 `voice` 或 `vision`，需要 `API_KEY`、`WORKSPACE_ID` 和 `APP_ID`。视觉应用在 `vision` 下每按一次 `s` 拍摄并发送一张 JPEG。
   - 小智用 `xiaozhi`（Lite）或 `xiaozhi-full`（完整模式）。需要语音调音量时用 `xiaozhi-mcp` 或 `xiaozhi-full-mcp`。首次按私有串口提示完成激活。串口分别显示工具请求值和播放结束时的 DAC 驱动音量。持续调用 `ADF.poll()` 或 `adf.poll()`。完整模式和 Lite 模式都会在播放回答时暂停上行，播完即可直接追问。仅在通道关闭后按 `v` 重新开启。默认 `volume=80`（0–100），`mic_gain_db=30`（0–60 dB，-1 保持板级设置）。需要 VAD 或唤醒词时改用普通音频模式。
   - Coze 用 `coze`，需要 `ACCESS_TOKEN` 和 `BOT_ID`。终端显示字幕，按 `t` 发文字问题。

`agent.register_tools()` 后可在本地调用 `agent.invoke_tool('esp_llm_service_get_session')`。Arduino 对应 `registerTools()` 和 `invokeTool()`。小智远程调音量需显式开启 `volume_tool`，默认关闭。

`wifi.scan()` 通过轮询最多返回 10 条热点信息。要开启网页配网，使用 `adf.Wifi(provision_password=secret)` 或 `wifi.begin(4, true, secret)`，密钥为 8 到 63 个可打印 ASCII 字符。用 `wifi.info(out)`（`adf_lang_wifi_info_t`）或 `out = wifi.info()` 读取热点。手机用上述密钥连接 `out.ap_ssid`，浏览器打开 `http://<out.ap_ip>/` 后填写路由器密码。等 `wifi.isConnected()` 或 `wifi.isconnected()` 成功，再读取最新的 `out.ip`。完成后调用 `wifi.provision(False)` 或 `wifi.provision(false)`。无已存网络时服务可在启动时开启配网。S31 Arduino 的播放器启动后可调用 `player.bluetooth("ADF")` 接收手机音频，用 `player.bluetooth(nullptr)` 关闭。

日常调音量只改 `player.setOutputVolume(80)` 或 `player.set_output_volume(80)`，范围 0–100。创建时的音量同时设置输出与流增益。混音才单独改流增益。SIP 等 `AUDIO_BEGIN` 后再说话，小智以 `isListening()` 或 `is_listening()` 为准。继续轮询才能在本地播放结束后恢复监听。

RTSP 用 `ADFRtspCfg cfg` 后设置 `cfg.role` 和 `cfg.local_port`，再调用 `source.begin(cfg)`。MicroPython 用 `adf.Rtsp(role=adf.RTSP_ROLE_SERVER, local_port=8554)`。拉流选 `SRC` 并连接播放器，推流选 `SINK` 并接入采集端。RTSP 的 `SERVER` 也接采集端，外部播放器用 `ffplay rtsp://<板子IP>:8554/live` 拉取配置的路径。RTMP 的 `SERVER` 在远端推流和拉流客户端之间中继，无需本地媒体连接。

### 应用升级

1. 检查 `AdfOta::available()` 或 `adf.Ota.available()`。双槽固件中用 `ota.begin()` 或 `with adf.Ota() as ota:` 创建服务，调用 `ota.update(url, cert)` 后继续轮询。
2. Arduino 用 `adf_lang_ota_progress_t p` 和 `ota.progress(p)`，MicroPython 用 `p = ota.progress()`。未知总长度时 `p.percent` 为 -1。设置等待上限，超时调用 `ota.abort()`。仅在 `p.done && p.ready` 时关闭服务并重启进入新镜像。
3. 重启后检查 `AdfOta::isPending()` 或 `adf.Ota.is_pending()`。启用回滚且需要确认时，板级自检通过再调用 `confirm()`，自检失败调用 `rollback()`。
