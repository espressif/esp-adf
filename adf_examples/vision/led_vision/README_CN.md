# LED Vision 示例

- [English Version](./README.md)
- 例程难度：⭐⭐⭐

## 例程简介

本例程演示一个通过摄像头取色的屏幕氛围灯。摄像头拍摄屏幕，例程提取画面四边的颜色，显示在对应位置的 WS2811 灯带上。用户可通过本例程提供的网页标定屏幕位置、设置灯带布局，并调整取色和相机参数。

### 典型场景

- 随电视或投影画面变色的家庭影院氛围灯

### 运行机制

1. `esp_board_manager` 初始化 SC101IOT 摄像头和外接 WS2811 灯带
2. `esp_capture` 持续提供 RGB565X 图像，`cam2led` 任务逐帧读取
3. `esp_ambient_led` 按标定位置对屏幕四边分区取色，并按灯带排列顺序输出各区域的颜色
4. `led_refresh` 任务应用亮度、饱和度等设置，通过 `led_strip` 的 RMT 后端刷新灯带
5. `led_vision_web` 提供配置网页，用于抓图、标定以及灯带、取色和相机参数设置

Wi-Fi 在后台连接，联网失败或网页服务不可用时，摄像头取色和灯带刷新仍会运行。

## 环境配置

### 硬件要求

- SC101IOT 广角摄像头，用于采集完整屏幕画面
- WS2811 灯带及配套的 12 V 电源和电平转换板，用于显示画面边缘的颜色；电平转换板将 GPIO15 的控制信号转换为 5 V 后接入灯带 `DIN`
- 可通过局域网访问开发板的手机或 PC，用于打开配置页面

本例程默认配置使用 100 个 WS2811 控制 IC，上下各 32 个、左右各 18 个。本例程不需要板载 LCD、触摸屏或音频设备。

### ESP-IDF 版本

本例程支持 ESP-IDF release/v5.5（>= v5.5.3）以及 IDF v6.1。

## 编译和烧录

激活 ESP-IDF 环境并进入例程目录：

```bash
. $IDF_PATH/export.sh
cd adf_examples/vision/led_vision
```

首次使用时，在已激活的 ESP-IDF Python 环境中安装 Board Manager 辅助工具（同一环境只需一次）：

```bash
python -m pip install esp-bmgr-assist
```

选择开发板：

```bash
idf.py bmgr -b esp32_s31_korvo_1
# 或
idf.py bmgr -b esp32_s3_korvo_2_3
```

配置 Wi-Fi 和 LED Vision 参数：

```bash
idf.py menuconfig
```

在 **LED Vision Example Configuration** 菜单中配置：

- **Wi-Fi** → **WiFi SSID**：Wi-Fi 名称
- **Wi-Fi** → **WiFi Password**：Wi-Fi 密码
- **WS2811 RMT data GPIO**：灯带数据引脚，默认 GPIO15
- **Addressable IC count (not physical LED beads)**：控制 IC 数量上限，默认 100
- **Camera-to-LED processing FPS**：取色处理帧率

编译、烧录并查看串口输出：

```bash
idf.py build
idf.py -p PORT flash monitor
```

## 如何使用例程

1. 将灯带安装在屏幕周围，摄像头对准屏幕，并给开发板和灯带供电。
2. 开发板联网后，在与开发板网络互通的手机或 PC 上，用浏览器打开配置页面 `http://<board-ip>/set`，相关接口见下文 [HTTP 接口](#http-接口)。`<board-ip>` 为开发板实际 IP，可从串口日志或路由器、热点提供的设备信息中查询。
3. 在配置页面中完成标定和参数设置，修改后点击对应区域的“应用”：
   - **esp_ambient_led 完整配置**：点击“采集一帧”标定屏幕位置，并调整取色参数。按实际安装设置各边控制 IC 数量、起始位置和排列方向，让画面各边的颜色显示在对应位置的灯带上。
   - **摄像头参数**：调整曝光和白平衡。固定白平衡时，让屏幕显示纯白，选择自动白平衡并点击“应用”；稳定后点击“读取”，再切换为手动白平衡并点击“应用”，固定读回的红蓝增益。
   - **应用层颜色后处理**：调整灯光亮度和饱和度

4. 查看串口日志中的处理帧率和已处理帧数，确认帧数持续增加。

网页中的设置在重启后会恢复默认值。

### HTTP 接口

| 路由 | 功能 |
|---|---|
| `/set` | 抓图、标定和参数设置页面 |
| `/pic` | 抓取并返回 JPEG 图像 |
| `/led_state` | 读取最近一次成功输出到灯带的 RGB 颜色 |

### 日志输出

以下为 ESP32-S31-Korvo-1 实机运行时的例程关键日志摘录，包含 [ 1 ]～[ 7 ] 步骤、IP与运行帧率等关键信息。

```yaml
I (1034) main_task: Calling app_main()
I (1034) LED_VISION: [ 1 ] Initialize Wi-Fi (background connection)
I (1393) LED_VISION_PIPE: [ 2 ] Initialize camera via esp_board_manager
I (1560) LED_VISION_PIPE: [ 3 ] Initialize WS2811 via esp_board_manager (gpio=15, ICs=100)
I (1621) LED_VISION_PIPE: Create 'WS2811': RMT ready, gpio=15, ICs=100, RGB, 20000000 Hz, DMA=on
I (1642) LED_VISION_PIPE: [ 4 ] Configure esp_capture source /dev/video2
I (1677) LED_VISION_PIPE: Configure 'capture': 1280x720 RGB565-BE source=15 fps, sink=15 fps, buffers=4, sinks=2
I (1686) LED_VISION_PIPE: Configure 'JPEG snapshot': ready on demand
I (1701) LED_VISION_CAMERA_CTRL: Configure 'startup camera controls': AE=0x30, AE weights=00 FF FF FF
I (1701) LED_VISION_PIPE: [ 5 ] Initialize esp_ambient_led
I (2620) LED_VISION_PIPE: Create 'esp_ambient_led': ready, samples=100
I (2620) LED_VISION_PIPE: [ 6 ] Start tasks 'cam2led' and 'led_refresh'
I (2693) LED_VISION_PIPE: Start 'led_refresh': task ready
I (2696) LED_VISION_PIPE: Start 'pipeline': running
I (2696) LED_VISION_PIPE: Start 'cam2led': task ready
I (2702) LED_VISION_WEB: Start 'HTTP server': port=80, handlers=10
I (2744) LED_VISION: [ 7 ] Start 'HTTP UI': port=80
I (2749) LED_VISION: Connect 'Wi-Fi': ready, IPv4=10.74.125.120
I (2754) LED_VISION: HTTP configuration UI: http://10.74.125.120/set
I (2760) LED_VISION: Start 'LED Vision': ready
I (2764) main_task: Returned from app_main()
I (3734) LED_VISION_PIPE: Status 'cam2led': fps=14.44, frames=15
I (4758) LED_VISION_PIPE: Status 'cam2led': fps=15.63, frames=31
I (5782) LED_VISION_PIPE: Status 'cam2led': fps=15.62, frames=47
```

## 故障排除

- **打不开配置页面：** 检查页面地址中的 IP 是否为开发板当前 IP，以及手机或 PC 与开发板之间的网络是否互通。开发板未获得 IP 时，检查 menuconfig 中的 Wi-Fi 名称、密码及网络信号。
- **灯带不亮：** 检查灯带的 12 V 供电、电平转换板输出的 5 V 控制信号，以及信号是否接入灯带的数据输入端 `DIN`。

## 技术支持

请按照下面的链接获取技术支持：

- 技术支持参见 [esp32.com](https://esp32.com/viewforum.php?f=20) 论坛
- 问题反馈与功能需求，请创建 [GitHub issue](https://github.com/espressif/esp-adf/issues)

我们会尽快回复。
