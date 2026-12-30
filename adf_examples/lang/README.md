# Get started with ESP-ADF in Arduino or MicroPython

[中文](README_CN.md)

Extract the ZIP from the matching CI job and check the exact board in `BOARD.txt`. These preview builds require 16 MB flash and PSRAM. You can use them without ESP-IDF. Back up your firmware, scripts and data before flashing. Check both partition tables before switching runtimes.

| Board | Arduino IDE | MicroPython |
| --- | --- | --- |
| ESP32-P4X Function EV (rev 3.1+) | Available | Available |
| ESP32-S31 Korvo-1 | Available | No firmware |
| ESP32-S3 Korvo-2 V3 | Available | Preview, serial tests on V3.1 |

**First connection**  Run BoardInfo to check the profile, adf_lang component version, source revision, IDF and runtime. Configured describes the board profile. Compiled lists firmware features. Probe says whether devices were tested. Connect a speaker for FirstTone, without Wi-Fi or SD. A dirty suffix indicates local source changes.

Use `ADF.hasDevice("camera")` or `adf.has_device("camera")` to check a Board Manager name without opening it. Check firmware support with `#if CONFIG_ADF_LANG_PLAYER` or `hasattr(adf, "Player")`. For OTA, check the inactive slot with `AdfOta::available()` or `adf.Ota.available()`.

**Choose your first test by the hardware you have**

| Connected | Run | Check |
| --- | --- | --- |
| Only a USB data cable | BoardInfo | Confirm the board. Send `?` in Arduino Serial Monitor to repeat. Suggestions depend on the profile and build |
| Speaker | FirstTone | Listen for a tone. Send `t` on Arduino to repeat |
| Camera and powered display, no speaker | CameraPreview | Move your hand and check motion. Check P4 HMI backlight power first |
| FAT card | Playlist, PlayAudio | Check for `tone.wav` at the root. MicroPython can copy missing samples over USB as shown below |

## Arduino IDE

1. For a published GitHub Release, add `https://github.com/espressif/esp-adf/releases/download/arduino-latest/package_esp_adf_index.json` (or `package_esp_adf_index_cn.json` for China-mirror toolchains) in **Preferences > Additional Boards Manager URLs**, install **ESP-ADF Arduino** in Boards Manager, and skip to step 3.
   For a local CI preview archive, extract `esp-adf-arduino.zip` from the matching `adf_lang_arduino_board_package` job, then run this local server from the extracted directory containing `package_esp_adf_index.json` and keep it running during installation (Linux requires Python 3):

   ```sh
   python3 -m http.server 18189 --bind 127.0.0.1
   ```

2. For local preview only, add `http://127.0.0.1:18189/package_esp_adf_index.json` in **Preferences > Additional Boards Manager URLs** and install **ESP-ADF Arduino**. This loopback URL works only while the server is running.
3. Select the exact **(ADF)** board and port. Upload **File > Examples > ESPADF > basic > BoardInfo**. Open the serial monitor at 115200 baud and reset if necessary. Check the configured SD, LCD and audio capabilities.
4. Upload **FirstTone** and listen for a one-second tone. Prepare the SD card as described below and upload **PlayAudio**. The blocking call `player.playAndWait("/sdcard/tone.wav", 15000)` initializes and closes the player it creates. Check `player.lastError()` on failure. For nonblocking playback see the polling loop in **PlaybackControls**.

## MicroPython

1. Extract the matching `esp-adf-micropython-*.zip` from `adf_lang_micropython_build`. The firmware includes the ADF module. Close other serial tools and install these host tools. On Linux or macOS first create a virtual environment with `python3 -m venv .venv` and activate it with `source .venv/bin/activate`.

   ```sh
   python3 -m pip install 'esptool>=5,<6' mpremote
   ```

2. From the extracted directory run the flash command in `BOARD.txt`, replacing `PORT` with the serial port. Keep `@flash_args` and the directory structure intact for the bootloader, partition table, application and WakeNet model offsets. Check the port again after reset.

   If the board reports `The filesystem appears to be corrupted`, stop and check your backup and partition table. The default MicroPython filesystem starts at `0x800000`. The dual-slot layout uses `0xea0000`. Back up and verify your files before switching layouts. Flashing the application leaves old filesystem data in place. Only if that data can be discarded, erase the VFS region specified by the partition table, reboot to let MicroPython initialize it, then restore your scripts.

3. Run the first two commands, prepare the SD card, then run the third. You can also run the scripts in Thonny using the MicroPython serial connection.

   ```sh
   mpremote connect PORT run examples/basic/BoardInfo.py
   mpremote connect PORT run examples/basic/FirstTone.py
   mpremote connect PORT run examples/audio/PlayAudio.py
   ```

4. Try these calls at the REPL. Single calls block until completion and raise on failure. Use `adf.Player`, `adf.Recorder` and `wait_finished()` for controls, events or asynchronous operations. Results support named fields and the original tuple indexes.

   ```python
   import adf, os
   with adf.SDCard() as root:
       print(os.listdir(root))
   result = adf.play('/sdcard/tone.wav')
   print(result.state, result.err)
   ```

`adf.SDCard()` shares the ADF volume for absolute paths with `open()`, `os.stat()` and `os.listdir()`. Leaving the context closes remaining files. Avoid mounting the same card with `machine.SDCard`. Playback and recording manage the card automatically.

### Run network examples with mpremote

Disconnect Thonny and find the port with `mpremote devs`. After switching ports, run BoardInfo to identify the firmware. In the extracted MicroPython or samples ZIP, replace `BOARD_ID` with the intended profile, such as `esp32_p4x_function_ev_board` or `esp32_s3_korvo_2_3`. A mismatch stops the command before it sends any settings.

Create `secrets.py` in a **private parent directory** one level above the extracted folder. Limit read access to your account. Replace the placeholders below, start a server as described later in this guide and substitute its LAN IP for the example IP.

```python
SSID = 'YOUR_WIFI_NAME'
PASSWORD = 'YOUR_WIFI_PASSWORD'
URL = 'http://192.0.2.1:8000/vad_trigger.mp3'
TCP = True
RETRY_UDP = False
VIDEO_ONLY = False
```

Choose one command. Use a direct HTTP MP3 URL for `InternetRadio`. Before running `LiveAV`, change `URL` to RTMP or RTSP, for example `rtsp://192.0.2.1:18554/demo/live`. See the transport options below.

```sh
mpremote connect PORT exec "import adf; assert adf.board_info()['board'] == 'BOARD_ID'" + run ../secrets.py + run examples/network/InternetRadio.py
mpremote connect PORT exec "import adf; assert adf.board_info()['board'] == 'BOARD_ID'" + run ../secrets.py + run examples/network/LiveAV.py
```

The two `run` commands share device memory without uploading a configuration file. Settings travel over serial and firmware may retain network settings in NVS. Keep credentials out of URLs. Never commit, share or serve `secrets.py` over HTTP. Remove the local file when you no longer need it.

### Prepare local SD files

Media files are local to your computer and excluded from the packages. Create an `sdcard/` folder and add your own short PCM WAV as `tone.wav`, MP3 as `vad_trigger.mp3` and H.264/AAC MP4 as `clip.mp4`. Keep WAV and MP4 playback below the 15-second timeout. With a card reader, copy only the files your example needs. Prepare all three for the USB command below.

### Copy missing SD files over USB

With a card reader, follow the next section. If the card is already in a MicroPython board, you can run the entire block below in Bash or PowerShell. Replace `PORT` and `BOARD_ID`. Mount only the local `sdcard/` directory on a trusted device. The command skips existing files, creates each new file exclusively and verifies its SHA-256 by reading it back.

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

After an interruption or checksum failure, inspect the card. Move aside only files you know were incomplete before retrying.

## Choose an example by task

Copy the **contents** of `sdcard/` to the root of a FAT SD card. Back up matching names first. Recording overwrites `/sdcard/adf_demo.wav` or `/sdcard/adf_wake.wav`. Connect speakers, microphone and display as needed. P4 video requires the HMI board and display backlight power. A serial completion message only confirms software execution.

Choose a category under `ESPADF` in Arduino IDE. MicroPython scripts are under `examples/category/Name.py`. Set configuration variables at the top of the script when needed. In the repository each example folder contains matching `.ino` and `.py` files.

| Category | Example | Expected result |
| --- | --- | --- |
| basic | BoardInfo | Print configured devices and firmware features without an SD card. This does not detect physical connections. |
| basic | FirstTone | Send a 500 Hz tone for about one second. Check the speaker, amplifier power and volume if silent. |
| audio | PlayAudio | Play `tone.wav`. Change the path to `/sdcard/vad_trigger.mp3` for MP3. |
| audio | PlaybackControls | Play `vad_trigger.mp3`. Click a key to stop/replay for 20 seconds. Without keys use serial `t` on Arduino or automatic switching on Python. |
| audio | Playlist | Scan MP3 and WAV files at the card root and cycle through them for 20 s. Send `n` on Arduino to skip. Set `LIST_ONLY` to `true` or `True` to list files without playing. |
| audio | RecordAndPlay | Record three seconds of WAV and play it back. Set `PLAY_BACK` to `false` or `False` to record only. Python also checks the header and size. |
| video | PlayMP4 | Play `clip.mp4` once. For repeats set Arduino `LOOP_VIDEO = true` or Python `LOOP = True`. Send `q` between clips or press Ctrl+C respectively to stop. |
| video | CameraPreview | Display 100 live frames centered on the LCD at a 4∶3 aspect ratio, then release both devices. No SD card or microphone needed. |
| network | InternetRadio | Play a direct HTTP MP3 stream over Wi-Fi for up to 30 seconds or until EOF. No SD card needed. |
| network | LiveAV | Play a LAN RTMP or RTSP stream for 15 seconds and close it. |
| network | SipCall | Call a trusted peer with microphone and speaker. Video also needs a camera and LCD. |
| ai | WakeWord | Say “嗨，乐鑫” (Hi, Lexin) within 60 seconds. At `Speak for three seconds`, speak again. The board records three seconds to SD and plays it back. A timeout skips recording. |
| ai | AgentChat | Offline by default. Tongyi voice and snapshots, Xiaozhi voice, or Coze voice and text. |

S31 decodes H.264 in software. Start with a short clip, then try a longer 320×180 video. Allow extra time in the playback timeout as playback can take longer than the media duration. On Linux run `sha256sum -c SHA256SUMS` from the extracted directory to check the files.

## Try Internet radio, wake word detection and camera preview

- **InternetRadio** expects a direct `http://` MP3 stream. Web pages, playlists and HTTPS URLs are unsupported. For a quick test, run `python3 -m http.server 8000 --directory sdcard` in the extracted directory. Replace the host in `http://<computer-IP>:8000/vad_trigger.mp3` with your computer's LAN IP. The demo exits early for short files. Use a continuous MP3 stream to test live playback.
  - In Arduino Serial Monitor, select 115200 baud and newline. Send the network name, password and URL on separate lines as prompted. Reset the board if you missed a prompt.
  - For MicroPython, use the paired `mpremote run` commands above. You can also import the module at the REPL and call `InternetRadio.listen(ssid, password, url)`.
  - Use a trusted network and serial connection. The board may retain network settings in NVS. Keep credentials out of source control and shared serial logs.
- **WakeWord** needs a complete board package or firmware containing `wn9_hilexin`. For MicroPython, flash all images with `@flash_args` including the new partition table and model, then run `mpremote connect PORT run examples/ai/WakeWord.py`. The model starts at `0x780000` by default or `0xe20000` for dual-slot builds. Back up recordings with the same name.
- **CameraPreview** needs a compatible camera and a powered LCD. On P4 connect the HMI board, camera cable and backlight supply. Run `mpremote connect PORT run examples/video/CameraPreview.py` and move an object in front of the lens. Both `ADF.cameraPreview(100)` and `adf.camera_preview(frames=100)` block until the preview completes.

**P4**  Check that `Radio position` increases and listen for audio. If Wi-Fi initialization fails, check the ESP-Hosted coprocessor and board power.

**S3**  Check mic levels with `Recorder.readinto()` and `level()`. If camera preview returns 258, run `adf.set_verbose(True)` and `adf.camera_preview(frames=4)` to check sensor detection. Check the ribbon cable and power.

## Troubleshooting

- If `ESPADF.h` is missing, select an **(ADF)** board. When switching CI packages, refresh the index and install the corresponding version in Boards Manager.
- For an `ImportError`, check `BOARD.txt` and the serial port, then try `import adf` at the REPL. Stock MicroPython firmware lacks the native ADF module.
- Expect `bus_width=1` on the standard S31 Korvo-1 SDMMC pinout. P4 Function EV uses four data lines. ADF retries a failed mount once. If it still fails, check FAT formatting, filenames at the card root and power.
- On timeout, check that the clip duration fits within `timeout_ms`, then check the media and peripherals. An Arduino object explicitly opened with `begin()` remains yours after timeout. Call `end()` to close it.

## Samples, controls and diagnosis

The Arduino guide is in `ESPADF/extras/`, three levels above a sketch. Run `sha256sum -c SHA256SUMS` in the extracted ZIP directory to verify packaged files. The samples ZIP lists paired examples and counts in `examples.json`. Put `stubs/adf.pyi` in the editor's local stub directory on your computer. It covers the starter APIs.

Try `help(adf)` on the device, then `adf.quick_help('topics')` and `adf.quick_help('record')` for offline tips. Start Arduino sketches with `ESPADF.h` or use `AdfLang.h` for networking, buttons and Agent. Examples set the global ESP-IDF log threshold to WARN. Switch to INFO with `ADF.setVerbose(true)` or `adf.set_verbose(True)` within the build limits. Third-party components can still log network details. Use a private terminal, disable logging and remove credentials, URLs and transcripts before sharing diagnostics.

| Task | Arduino | MicroPython | Result |
| --- | --- | --- | --- |
| Play once | `player.playAndWait(path, 15000)` | `adf.play(path, timeout_ms=15000)` | Blocks. Volume defaults to 80 on a 0–100 scale. Timeouts use ms, default unlimited. Arduino returns bool, read `lastError()` and `playbackHint(path)` immediately on failure. Python returns OperationResult or raises |
| Control playback | `player.begin()` then `player.play(path)` | `p.play(path)` inside `with adf.Player() as p:` | Returns after submission. Dispatch events with `ADF.poll()` or `adf.poll()`. Use `pause()`, `resume()`, `stop()` on stream 0, then `play(path)` again |
| Record | `recorder.recordAndWait(path, 3000, 10000)` | `adf.record(path, seconds=3, timeout_ms=10000)` | Waits for file close. Use absolute WAV paths. Arduino uses ms, Python defaults to 5 seconds |
| Preview | `ADF.cameraPreview()` | `adf.camera_preview()` | Blocks for 100 frames by default and closes. Check the bool on Arduino. Python returns None on success |
| Wait for an operation | `player.play(path, &op)` then `ADF.waitFinished(op, 15000, &result)` | `result = op.wait(15000)` inside `with p.play_async(path) as op:` | Check `result.state` for `ADF_LANG_OP_STATE_COMPLETED` or `adf.OP_STATE_COMPLETED` and `err == 0`. Handle cancellation, failure and timeout separately |

Release retained operations with `ADF.releaseOp(op)` or the Python operation context. In a coroutine use `await op.wait_async(15000)`. Both waits can be retried within the same context after timeout. Releasing a result leaves playback running. Call `stop()` before replaying. Convenience methods close what they open. Close your own objects with `end()` or `close()`. Retain the object to retry a failed close. Set flags in callbacks and close from the main loop.

Try `tone.wav`, `/sdcard/missing.wav` and `/sdcard/tone.wav` in the same session. Use absolute paths and check the file at the card root. Close other serial monitors, release the previous player and remove duplicate mounts. Check power and FAT format. Try a known working file of the same format to isolate codec errors. For a blank P4 display check HMI power, ribbon, reset and backlight. InternetRadio reports position every five seconds and retries once on a connection error or stall. Short files report EOF separately. WakeWord reports bytes read. Record distance, attempts and audible results. Move a color card during two preview runs, then play WAV to test reuse.

## Bluetooth audio, Live Photo and tools

- **A2DP** on S31 Arduino. Keep an `ADFPlayer p;` alive. Check the results of `p.begin(1, 72, false)`, `p.setVolume(100)` and `p.bluetooth("ADF-S31")`. Call `ADF.poll()` in the loop. Pair the phone and start at low phone volume. Initial volume applies to both the stream and the output. Setting the stream to 100 avoids double attenuation. Call `p.bluetooth(nullptr)` and then `p.end()` to close. On MicroPython check `hasattr(adf, "Player") and hasattr(adf.Player, "bluetooth")` first.
- **Live Photo**. Copy a JPG with Motion Photo XMP metadata and an embedded MP4 to the SD card. Use `p.begin(1, 80, true, true)` and `p.playAndWait("/sdcard/motion.jpg", 15000)` in Arduino or `adf.play('/sdcard/motion.jpg', video=True, timeout_ms=15000)` in MicroPython to play the embedded video.
- **MCP**. For local queries, call `agent.registerTools()` or `agent.register_tools()`, then invoke `esp_llm_service_get_session` with `{}` via `invokeTool` or `invoke_tool`. To let Xiaozhi change speaker volume by voice, opt in with `cfg.volume_tool = true` or `adf.Agent.xiaozhi(lite=True, volume_tool=True)`.
- If explicit `end()` fails, keep the object and retry. After scope exit Arduino retries pending cleanup on `ADF.poll()` or `ADF.end()`. In MicroPython, let other threads finish recording or connecting before retrying `adf.deinit()`.

## Live media and Agent

Use a trusted LAN and private terminal. Supply SSID and PASSWORD locally. Set Python variables at the top of a temporary local copy or upload the unmodified script first and set variables at the REPL before `exec(open('ExampleName.py').read())`. Keep actual values out of shared logs and source control. For Arduino, send one value per line as prompted. Close a session before retrying.

1. **LiveAV** requires MediaMTX and FFmpeg with libx264, drawtext and libmp3lame. In the MicroPython ZIP, samples ZIP or Arduino extras run `bash live_streams.sh <LAN-IPv4> dual`. In the repo use `tools/adf_lang/live_streams.sh`. Allow the boards to reach TCP 11935 and 18554 plus UDP 18000 and 18001. Set URL to `rtmp://<IP>:11935/demo/av` for MP3 or `rtsp://<IP>:18554/demo/live` for G.711 A-law. Both use H.264 at 320×240, 10 fps. Try RTMP first. For dual-track RTSP set `VIDEO_ONLY=False`. Use `TCP=True` on lossy networks, or `TCP=False` for UDP. Keep `RETRY_UDP=False` when checking TCP alone. To allow one UDP retry after closing a stalled TCP session, enter `auto` at the Arduino TCP prompt or set `TCP=True` and `RETRY_UDP=True` in MicroPython. Leave retries off on TCP-only networks. The demo requires at least 10 ready samples, no loss of negotiated tracks, no position regression, no stationary interval of 5 seconds or longer and at least 75% of elapsed time in playback progress. This clock check cannot establish display FPS, sound or A/V sync. Check motion, timecode and the flash and tone every second. Run twice. Stop the server with Ctrl+C, then use `video` for RTSP video only with `VIDEO_ONLY=True` and `TCP=True`, or answer yes twice. Expect one video track. Verify motion visually if position stays at zero. Use `aac` for a separate codec test.
2. **SipCall** sends microphone audio. Use consenting peers on an isolated LAN. UDP is unencrypted. Find each board's IP and use `udp://1001:local@<receiver-IP>:5060` and `udp://1002:local@<caller-IP>:5060` respectively. The word local is a placeholder for direct calls. Use your account password for a registrar. Start the receiver first. On Arduino enter URI, yes for direct, no for video, then ACCEPT to answer the next caller. On Python set `URI`, `P2P=True`, `PEER='1002'`. To receive instead, leave PEER empty and set `ACCEPT=True`. For a registrar use the server URI and `P2P=False`. Check ringing, answer, both audio directions, automatic hangup within 45 seconds and redial. Enable `VIDEO=True` or opt in on both consoles for camera streaming. Events 10 and 12 indicate audio and video session start. Verify the actual output separately.
3. **AgentChat** opens and closes a local session by default. Online modes need Wi-Fi and NTP. Enter the mode and settings on a private Arduino serial console or set `UPLOAD` and the matching fields in your local MicroPython `secrets.py`. These modes send microphone audio to the selected service and may incur charges. Use a terminal with live standard input. Send `c` to interrupt or `q` to quit within 90 seconds.
   - Tongyi uses `voice` or `vision` with `API_KEY`, `WORKSPACE_ID` and `APP_ID`. With a vision application, each `s` command in `vision` mode uploads one JPEG.
   - Use `xiaozhi` (Lite) or `xiaozhi-full`. To enable voice volume control, use `xiaozhi-mcp` or `xiaozhi-full-mcp`. Follow the private serial prompt to activate the device. The console shows the requested volume and the DAC driver volume after playback. Keep calling `ADF.poll()` or `adf.poll()`. Both audio modes pause microphone uploads during each response and resume listening after local playback ends. Ask a follow-up directly. Send `v` only if the channel closes. The defaults are `volume=80` (0–100) and `mic_gain_db=30` (0–60 dB or -1 for the board setting). Select normal audio for VAD or wake words.
   - For `coze`, set `ACCESS_TOKEN` and `BOT_ID`. Read subtitles on the console and send `t` to ask a text question.

Call `agent.register_tools()` before invoking `agent.invoke_tool('esp_llm_service_get_session')` locally. Arduino provides `registerTools()` and `invokeTool()`. Xiaozhi remote volume control requires explicit opt-in with `volume_tool`.

Poll after `wifi.scan()` for up to ten networks. To allow browser provisioning, use `adf.Wifi(provision_password=secret)` or `wifi.begin(4, true, secret)` with 8–63 printable ASCII characters. Provisioning can start automatically without saved networks. Read `wifi.info(out)` with `adf_lang_wifi_info_t` or `out = wifi.info()`. Join `out.ap_ssid` with that setup password and enter the router password at `http://<out.ap_ip>/`. Wait for `wifi.isConnected()` or `wifi.isconnected()`, then refresh `out.ip`. Call `wifi.provision(False)` or `wifi.provision(false)` when finished. On S31 Arduino, call `player.bluetooth("ADF")` on a running player to receive phone audio and `player.bluetooth(nullptr)` to close it.

Use `player.setOutputVolume(80)` or `player.set_output_volume(80)` for everyday volume changes (0–100). Initial volume sets both output and stream gain. Adjust individual gains for mixing. Wait for `AUDIO_BEGIN` before speaking on SIP. For Xiaozhi check `isListening()` or `is_listening()`. Keep polling to resume listening after local playback.

For RTSP use `ADFRtspCfg cfg`, set `cfg.role` and `cfg.local_port`, then call `source.begin(cfg)`. In MicroPython use `adf.Rtsp(role=adf.RTSP_ROLE_SERVER, local_port=8554)`. Link a `SRC` to a player to pull, or feed a `SINK` from capture to push. An RTSP `SERVER` also needs a capture link. Try `ffplay rtsp://<board-IP>:8554/live` for a configured /live path. An RTMP `SERVER` relays between remote publishers and readers without a local media link.

### Application updates

1. Check `AdfOta::available()` or `adf.Ota.available()`. On a dual-slot image use `ota.begin()` or `with adf.Ota() as ota:`, then call `ota.update(url, cert)` and keep polling.
2. Use `adf_lang_ota_progress_t p` and `ota.progress(p)` or `p = ota.progress()`. Unknown length gives `p.percent` of -1. Bound the wait and call `ota.abort()` on timeout. Close the service and reboot into the update only when both `p.done` and `p.ready` are true.
3. After reboot check `AdfOta::isPending()` or `adf.Ota.is_pending()`. When rollback is enabled and confirmation is pending, call `confirm()` after board self-tests pass or `rollback()` on failure.
