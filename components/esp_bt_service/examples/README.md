# ESP BT Service Examples Guide

- [中文版本](./README_CN.md)

`components/esp_bt_service/examples/` provides three examples for testing and demonstrating `esp_bt_service` audio receiving, audio sending, and PAN networking:

| Example | Roles and Profiles | Board Peripherals and Media | Terminal Prompt | Docs |
| --- | --- | --- | --- | --- |
| [`bt_audio_sink`](./bt_audio_sink/README.md) | A2DP Sink, AVRCP, HFP HF, PBAP PCE, LE Audio `CT \| UMR \| BMR` | `esp_board_manager_init()` initializes board DAC (`DL_MEDIA`/`DL_VOICE`) and ADC (`UL_VOICE`) | `sink>` | [README.md](./bt_audio_sink/README.md) |
| [`bt_audio_source`](./bt_audio_source/README.md) | A2DP Source, AVRCP, HFP AG, LE Audio `UMS` or `BMS` | `esp_board_manager_init()` initializes board SD card (`/sdcard/media0.mp3` for `UL_MEDIA`), ADC (`UL_VOICE`), and DAC (`DL_VOICE`) | `src>` | [README.md](./bt_audio_source/README.md) |
| [`bt_pan`](./bt_pan/README.md) | Classic PAN (`PANU` / `NAP` / `GN`) | No `esp_board_manager`; integrates `esp_netif` | `pan>` | [README.md](./bt_pan/README.md) |

---

## 1. Audio Data Flows and Constraints

`bt_audio_sink` and `bt_audio_source` target audio boards managed by `esp_board_manager` (`esp32_s31_korvo_1` is used below):

1. **Single board initialization**: Both audio examples call `esp_board_manager_init()` once on startup, obtain `audio_dac` and `audio_adc` handles via `esp_board_manager_get_device_handle()`, and call `esp_board_manager_deinit()` on teardown.
2. **Fail fast**: There is no generated test tone or PCM counter fallback. If `esp_board_manager_init()`, DAC, ADC, or `/sdcard/media0.mp3` on the source board is missing or fails, startup aborts with an error.
3. **Media vs. call paths**:
   - **Media (A2DP / LE Unicast / LE Broadcast)**: `bt_audio_source` decodes `/sdcard/media0.mp3` into 48 kHz stereo PCM on `UL_MEDIA`; `bt_audio_sink` plays `DL_MEDIA` through the board speaker DAC. For dual-mono CIS/BIS, `esp_bt_service` splits stereo media into Left/Right LC3 streams or merges them on the sink.
   - **Voice calls (HFP AG <-> HF)**: Both Source (AG) and Sink (HF) capture 16 kHz mono microphone audio from the board ADC for `UL_VOICE` and play received `DL_VOICE` audio through the board DAC.

---

## 2. Console Command Mechanisms (MCP vs. Static Helpers)

The audio examples expose three command groups in the local serial console:

| Prefix | Mechanism | Notes |
| --- | --- | --- |
| `tool call <tool> ...` | **Local MCP tools** | `esp_bt_service` registers `esp_bt_service_mcp_schema_get()` / `esp_bt_service_tool_invoke()` into `esp_service_manager`, and `esp_cli_service` invokes them locally from the serial terminal (HTTP/SSE/WS/UART/STDIO/SDIO transports are disabled by default) |
| `bt ...` | **Static CLI helpers** | Registered via `esp_cli_service_register_static_command()`, calling `esp_bt_service_audio_*` C APIs or example helpers directly (`bt media start/stop`, `bt le ch`, `bt sd ls`) |
| `svc ...` | **`esp_cli_service` lifecycle** | Starts or stops registered services, such as `svc start bt` and `svc stop bt` |

> `esp_console` only parses double quotes and does not support single-quoted JSON strings. Escape inner double quotes when passing `--json`, for example: `tool call esp_bt_service_audio_connect --json "{\"addr\":\"AA:BB:CC:DD:EE:FF\"}"`.

---

## 3. Hardware Setup, Build, and Flash

### Hardware

- Two `esp32_s31_korvo_1` boards, each connected to a speaker and serial ports (e.g. `/dev/ttyUSB0` and `/dev/ttyUSB1`).
- A microSD card containing `/sdcard/media0.mp3` inserted into the source board.

### Environment Setup

Source the ESP-IDF environment in every shell:

```bash
. $IDF_PATH/export.sh
pip install esp-bmgr-assist
```

### Build and Flash Sink (default stereo + Classic + LE)

```bash
cd components/esp_bt_service/examples/bt_audio_sink
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

### Build and Flash Source (default UMS unicast + Classic)

```bash
cd components/esp_bt_service/examples/bt_audio_source
idf.py bmgr -l
idf.py bmgr -b esp32_s31_korvo_1
idf.py build
idf.py -p /dev/ttyUSB1 flash monitor
```

---

## 4. Startup Verification

After booting both boards, wait for discovery to finish and verify these logs and prompts:

- **Sink (`/dev/ttyUSB0`)**:
  - `Mic capture uses audio_adc (48000 Hz -> 16000 Hz mono)`
  - `BT_SERVICE_EXAMPLE_RUNNING`
  - `BT_SERVICE_EXAMPLE_DISCOVERY_DONE`
  - `sink>` prompt ready
- **Source (`/dev/ttyUSB1`)**:
  - `Mic capture uses audio_adc (48000 Hz -> 16000 Hz mono)`
  - `Found /sdcard/media0.mp3 (... bytes), starting media stream`
  - `Streaming file:///sdcard/media0.mp3 on UL_MEDIA`
  - `BT_AUDIO_SOURCE_EXAMPLE_RUNNING`
  - `BT_AUDIO_SOURCE_EXAMPLE_DISCOVERY_DONE`
  - `src>` prompt ready

Query each board's Bluetooth address and peripheral status (use the Sink address as `<SINK_MAC>` below):

```text
sink> bt addr
sink> bt player

src>  bt addr
src>  bt player
src>  bt sd status
```

Expected output includes `player: output=speaker vol=75` and `sd: active=1 frames=... peak=...`.

---

## 5. Dual-Board Testing Flows

### 5.1 A2DP Media Streaming (Source -> Sink)

```text
# 1. Connect Source a2dp_src to Sink
src> tool call esp_bt_service_audio_connect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"a2dp_src\"]}"

# 2. After AUDIO_PROFILE_STATE reports connected (profile=0x1/0x2 state=2), start media
src> bt media start
```

- **Expected**: Sink plays `/sdcard/media0.mp3`; Source logs `AUDIO_STREAM_STARTED stream=3 profile=1` and Sink logs `AUDIO_STREAM_STARTED stream=0 profile=1` plus `PLAYER_PLAYED stream=0`.
- **Stop and disconnect**:

```text
src> bt sd status
src> bt media stop
src> tool call esp_bt_service_audio_disconnect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"a2dp_src\"]}"
```

### 5.2 HFP Bidirectional Voice Call (AG <-> HF)

```text
# 1. Connect Source hfp_ag to Sink
src> tool call esp_bt_service_audio_connect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"hfp_ag\"]}"

# 2. After HFP SLC connects (profile=0x8/0x4 state=2), dial to open SCO audio
src> tool call esp_bt_service_audio_dial number=10086
```

- **Expected**: Both boards start `stream=1` (`DL_VOICE`) and `stream=2` (`UL_VOICE`, `profile=2`, `rate=16000`) and play audio; speaking into either microphone plays out of the peer speaker.
- **Hang up and disconnect**:

```text
src> tool call esp_bt_service_audio_reject_call index=1
src> tool call esp_bt_service_audio_disconnect --json "{\"addr\":\"<SINK_MAC>\",\"roles\":[\"hfp_ag\"]}"
```

### 5.3 LE Audio Unicast (UMS -> UMR, Stereo and Mono Left/Right)

Sink starts in stereo (`snk_cnt=2, loc=0x3`) by default and can switch channel layouts at runtime with `bt le ch` without rebuilding:

```text
sink> bt le ch stereo   # Stereo: 2 ASEs, loc=0x3
sink> bt le ch left     # Mono Left: 1 ASE, loc=0x1
sink> bt le ch right    # Mono Right: 1 ASE, loc=0x2
```

Once the desired Sink layout is active, connect and stream from **Source (`src>`)**:

```text
src> tool call esp_bt_service_audio_connect --json "{\"tech\":\"le\",\"addr\":\"<SINK_MAC>\"}"

# After AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE appears on Source:
src> bt le unicast start
```

- **Expected**:
  - `stereo`: Sink logs `AUDIO_STREAM_STARTED stream=0 profile=3 codec=0x3033434c rate=48000 loc=0x3` and plays stereo audio.
  - `left` / `right`: Source downmixes stereo to the single selected channel; Sink logs `loc=0x1` or `loc=0x2` and plays audio.
- **Stop and disconnect** (always stop and disconnect LE before switching `bt le ch`):

```text
src> bt le unicast stop
src> tool call esp_bt_service_audio_disconnect --json "{\"tech\":\"le\",\"addr\":\"<SINK_MAC>\"}"
```

### 5.4 LE Audio Broadcast (BMS -> BMR, Single and Dual BIS)

Because `UMS` and `BMS` are mutually exclusive in `esp_bt_audio`, switch `bt_audio_source` to `BMS` before testing broadcast:

1. Run `idf.py menuconfig` in `components/esp_bt_service/examples/bt_audio_source`:
   - `BT Audio Source Example` > `LE Audio sender role`
   - Select `Broadcast Source: BMS (Auracast dual-BIS stereo broadcast)`
2. Rebuild and flash Source:

```bash
idf.py -p /dev/ttyUSB1 build flash monitor
```

3. Start the broadcast source on **Source (`src>`)** (default broadcast name `ESP_BT_Source`, two BIS streams `loc=0x1` + `loc=0x2`):

```text
src> bt le bcast start
```

4. Sync **Sink (`sink>`)** to both BIS or a specific BIS:

```text
# Case A: Stereo Sink syncing both BIS (Left + Right)
sink> bt le ch stereo
sink> bt le sync ESP_BT_Source

# Case B: Mono Left Sink syncing BIS 1 only
sink> bt le sync stop
sink> bt le ch left
sink> tool call esp_bt_service_audio_le_broadcast_sync --json "{\"broadcast_name\":\"ESP_BT_Source\",\"bis_sync\":1}"

# Case C: Mono Right Sink syncing BIS 2 only
sink> bt le sync stop
sink> bt le ch right
sink> tool call esp_bt_service_audio_le_broadcast_sync --json "{\"broadcast_name\":\"ESP_BT_Source\",\"bis_sync\":2}"
```

5. Stop broadcast sync and source:

```text
sink> bt le sync stop
src>  bt le bcast stop
```

---

## 6. Command Reference

### MCP Tools (`tool call <name> ...`)

- Lifecycle and discovery: `esp_bt_service_get_status`, `esp_bt_service_get_devices`, `esp_bt_service_get_events`, `esp_bt_service_start_discovery`, `esp_bt_service_stop_discovery`, `esp_bt_service_set_visibility`
- Connection control: `esp_bt_service_audio_connect`, `esp_bt_service_audio_disconnect`
- Playback and volume: `esp_bt_service_audio_playback`, `esp_bt_service_audio_request_metadata`, `esp_bt_service_audio_set_volume`, `esp_bt_service_audio_step_volume`
- Call control: `esp_bt_service_audio_dial`, `esp_bt_service_audio_answer_call`, `esp_bt_service_audio_reject_call`
- LE Audio: `esp_bt_service_audio_le_unicast_start`, `esp_bt_service_audio_le_unicast_stop`, `esp_bt_service_audio_le_broadcast_source_start`, `esp_bt_service_audio_le_broadcast_source_stop`, `esp_bt_service_audio_le_broadcast_sync`, `esp_bt_service_audio_le_broadcast_sync_stop`, `esp_bt_service_audio_mic_mute`

### Static (`bt ...`) and Service (`svc ...`) Commands

| Command | Example | Purpose |
| --- | --- | --- |
| `bt addr` | Sink / Source | Print local Bluetooth MAC address |
| `bt player` | Sink / Source | Show speaker output and current volume |
| `bt vol <0-100>` | Sink / Source | Notify volume and adjust Sink speaker volume |
| `bt pbap <all\|in\|out\|missed\|combined> [start] [count]` | Sink | Fetch remote phonebook or call history |
| `bt le ch <stereo\|left\|right>` | Sink | Switch LE Audio sink channel layout at runtime and restart BT service |
| `bt le sync [name\|stop]` | Sink | Sync to or stop syncing an LE Audio broadcast by name |
| `bt le notify <mask>` | Sink / Source | Register LE playback notifications |
| `bt media start\|stop` | Source | Start or stop A2DP Source media streaming |
| `bt le unicast start\|stop` | Source | Start or stop LE Unicast media streaming |
| `bt le bcast start\|stop` | Source | Start or stop LE Broadcast media streaming |
| `bt le caps <conn_handle>` / `bt le cancel` | Source | Print discovered LE Audio capabilities / cancel pending LE connect |
| `bt sd ls` / `bt sd status` | Source | List `/sdcard` files / show MP3 decoder and stream counters |
| `bt pan stats` | PAN | Print PAN link state and packet statistics |
| `svc stop bt` / `svc start bt` | All | Stop or restart `esp_bt_service` |
