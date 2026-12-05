# LED Vision Example

- [中文版](./README_CN.md)
- Example difficulty: ⭐⭐⭐

## Example Brief

This example demonstrates an ambient lighting system that uses a camera to sample screen colors. A camera captures the screen, and the example samples its four edges to set the colors of the corresponding sections of a WS2811 strip. Use the example's web page to calibrate the screen position, configure the strip layout, and adjust sampling and camera settings.

### Typical Scenarios

- Home theater ambient lighting that follows the colors on a TV or projection screen

### How It Works

1. `esp_board_manager` initializes the SC101IOT camera and external WS2811 strip
2. `esp_capture` continuously provides RGB565X images, which the `cam2led` task reads frame by frame
3. `esp_ambient_led` samples regions along the four calibrated screen edges and outputs their colors in strip order
4. The `led_refresh` task applies brightness, saturation, and other settings, then refreshes the strip through the `led_strip` RMT backend
5. `led_vision_web` provides a web page for image capture, calibration, and strip, sampling, and camera settings

Wi-Fi connects in the background. Camera sampling and strip refresh continue if Wi-Fi cannot connect or the web server is unavailable.

## Environment Setup

### Hardware Requirements

- An SC101IOT wide-angle camera to capture the entire screen
- A WS2811 strip with a matching 12 V supply and level-shifter board to display the colors at the screen edges. The level-shifter board converts the GPIO15 control signal to 5 V for the strip data input `DIN`
- A phone or PC that can reach the board over the local network to open the configuration page

The default layout uses 100 WS2811 controller ICs: 32 each on the top and bottom, and 18 each on the left and right. The on-board LCD, touch panel, and audio devices are not used.

### ESP-IDF Versions

This example supports ESP-IDF release/v5.5 (>= v5.5.3) and IDF v6.1.

## Build and Flash

Activate ESP-IDF and enter the example directory:

```bash
. $IDF_PATH/export.sh
cd adf_examples/vision/led_vision
```

Before first use, install the Board Manager helper in the active ESP-IDF Python environment (once per environment):

```bash
python -m pip install esp-bmgr-assist
```

Select a board:

```bash
idf.py bmgr -b esp32_s31_korvo_1
# Or
idf.py bmgr -b esp32_s3_korvo_2_3
```

Configure Wi-Fi and LED Vision settings:

```bash
idf.py menuconfig
```

Under **LED Vision Example Configuration**, configure:

- **Wi-Fi** → **WiFi SSID**: Wi-Fi network name
- **Wi-Fi** → **WiFi Password**: Wi-Fi password
- **WS2811 RMT data GPIO**: strip data pin, GPIO15 by default
- **Addressable IC count (not physical LED beads)**: maximum controller IC count, 100 by default
- **Camera-to-LED processing FPS**: camera-to-LED processing frame rate

Build, flash, and monitor:

```bash
idf.py build
idf.py -p PORT flash monitor
```

## Using the Example

1. Install the strip around the screen, point the camera at the screen, and power the board and strip.
2. After the board connects to Wi-Fi, open the configuration page at `http://<board-ip>/set` in a browser on a phone or PC that can reach the board over the local network. See [HTTP Interface](#http-interface) below for the available endpoints. Replace `<board-ip>` with the board's actual IP address, available from the serial log or client information provided by the router or hotspot.
3. Complete calibration and configuration on the page, then click “应用” (Apply) in each section after making changes:
   - **esp_ambient_led 完整配置** (Full esp_ambient_led Configuration): click “采集一帧” (Capture Frame) to calibrate the screen position and adjust sampling settings. Set the per-edge controller IC counts, starting position, and strip direction to match the installation so colors from each screen edge appear on the corresponding strip section.
   - **摄像头参数** (Camera Settings): adjust exposure and white balance. To keep white balance fixed, display a solid white screen, select automatic white balance, and click “应用” (Apply). Once stable, click “读取” (Read), switch to manual white balance, and click Apply to retain the red and blue gains just read.
   - **应用层颜色后处理** (Application Color Postprocessing): adjust strip brightness and saturation

4. Check the processing frame rate and processed frame count in the serial log, and confirm that the frame count keeps increasing.

Settings on the web page return to their defaults after a restart.

### HTTP Interface

| Route | Function |
|---|---|
| `/set` | Page for image capture, calibration, and settings |
| `/pic` | Capture and return a JPEG snapshot |
| `/led_state` | Read the RGB colors most recently sent successfully to the strip |

### Log Output

The following excerpt contains key example logs captured on ESP32-S31-Korvo-1, including steps [ 1 ]–[ 7 ], the IP address, and runtime frame rate.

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

## Troubleshooting

- **Configuration page unavailable:** Check that the address uses the board's current IP and that the phone or PC can reach the board. If the board has not obtained an IP address, check the Wi-Fi name and password in menuconfig and the network signal.
- **Strip does not light up:** Check the strip's 12 V supply, the level-shifter board's 5 V control signal, and whether the signal is connected to the strip data input `DIN`.

## Technical Support

For technical support, use the following links:

- Forum: [esp32.com](https://esp32.com/viewforum.php?f=20)
- Issues: [GitHub issue](https://github.com/espressif/esp-adf/issues)

We will get back to you as soon as possible.
