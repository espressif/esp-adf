# ESP BT Service Unit Test Report

Date:      2026-12-08
Platform:  ESP32-S31 (`esp32_s31_korvo_1`), chip rev v0.0, 16 MB flash, 16 MB PSRAM (riscv32)
Compiler:  riscv32-esp-elf-gcc 16.2.0 (ESP-IDF v6.3-dev-785-gbb130c23d0a)
RTOS:      FreeRTOS (ESP-IDF SMP port)
Framework: Unity (ESP-IDF unity component)
Source:    test_apps/main/test_bt_service_{audio,audio_ctrl,core,mcp,discovery,downlink,pan,stack,stress,uplink}.c

## Overall Summary

| Item | Value |
|---|---|
| Total (Classic Bluedroid build, `sdkconfig.defaults.esp32s31`) | 200 (200 Pass, 0 Fail, 0 Ignored) |
| Total (LE Audio NimBLE build, `sdkconfig.defaults.esp32s31.le`) | 176 (176 Pass, 0 Fail, 0 Ignored) |
| Unique test cases across both configurations | 201 |
| Result | **PASS** |

Both ESP32-S31 configurations ran on the updated sources over `/dev/ttyUSB0` (Classic Bluedroid) and `/dev/ttyUSB1` (LE Audio NimBLE) with zero failures and zero leaks (`Free memory delta: 0` on every case). The Classic configuration covers PAN, MCP dial, and the 4 real Bluedroid stack cases (200 tests); the LE Audio NimBLE configuration covers TMAP `media role` direction mapping and the 7 LE Audio MCP tools gated on `CONFIG_BT_AUDIO && CONFIG_BT_ISO` (176 tests). Two-board mutual hardware tests on `/dev/ttyUSB0` and `/dev/ttyUSB1` also passed across `examples/bt_audio_sink` <-> `examples/bt_audio_source` (A2DP SRC -> SNK, HFP AG -> HF, LE UMS -> UMR, LE BMS -> BMR) and `examples/bt_pan` (GN <-> PANU).

The received-audio cases run the real SBC, mSBC, AAC, and LC3 decoders and the real resampler of `esp_audio_codec` and `esp_audio_effects`. Each case encodes a 997 Hz tone on the board with the matching encoder, queues frames (including `bad_frame` PLC tests and dual-mono Left/Right streams) into the fake `esp_bt_audio` backend, and measures what the test sink receives: frames, bytes, frames with and without signal, zero crossings per channel, peak sample, channel balance/separation, `pts` steps, EOS flags, and provider events.

The audio-to-send cases run the real SBC, mSBC, AAC, and LC3 encoders and the real resampler of `esp_audio_codec` and `esp_audio_effects`. `ut_pcm_source.c` delivers a 997 Hz tone (including stereo with distinct channel content for dual-mono L/R split tests) in the format of `UL_VOICE` or `UL_MEDIA`; the service encodes it and writes packets into the fake backend, where each test decodes the captured packets on the board and verifies packet counts, byte counts, decoder acceptance, decoded sample counts, zero crossings, and peak amplitude.

## Per-group Detail

### Group 1 — Audio module (14 cases)

Covers visibility ownership (including Broadcast Source non-connectable advertising), media role direction mapping (Classic, legacy LE, and TMAP roles), lifecycle and LE Audio event mapping and payloads, queue saturation handling, ring buffer wraparound/alignment, and event names.

| # | Test case name | Result |
|---|---|---|
| 1 | visibility - Classic and LE follow the setup | Pass |
| 2 | media role - reports the directions of the selected audio roles | Pass |
| 3 | event - Classic profile state: published with the address as written | Pass |
| 4 | event - LE peer state: published with the address reversed | Pass |
| 5 | event - stream states: mapped to the service streams | Pass |
| 6 | event - stream end: reported once whether or not STOPPED precedes RELEASED | Pass |
| 7 | event - more than 8 streams started and ended out of order: all report STOPPED | Pass |
| 8 | event - codec types: reported as FourCC | Pass |
| 9 | names - every event has a name and unknown ids have none | Pass |
| 10 | event - stream started when event queue is full: retained reference is released | Pass |
| 11 | event - stream snapshot oversized codec config: dropped without retaining | Pass |
| 12 | ring - alloc and write validation, oversized drop, and wraparound: sample alignment preserved | Pass |
| 13 | event - LE Audio events: service discovery, capabilities, sync lost, unicast rejected, mic mute | Pass |
| 14 | visibility - Broadcast Source role advertises when discoverable even if connectable is false | Pass |

### Group 2 — Audio control (17 cases)

Covers every Classic and LE Audio/MICP control API with the fake backend: call sequence and discovery stop before connection or broadcast sync, address byte order, argument and state checks, backend error propagation, and playback/volume/call/phonebook event payloads.

| # | Test case name | Result |
|---|---|---|
| 15 | connect - Classic: every role is connected in turn with the address bytes | Pass |
| 16 | connect - Classic inquiry running: the discovery is stopped before the first role | Pass |
| 17 | connect - a Classic role fails: the roles after it are not tried | Pass |
| 18 | connect - LE: the address is reversed and the running LE scan is stopped first | Pass |
| 19 | disconnect - Classic: every role is disconnected in turn | Pass |
| 20 | playback - every command reaches esp_bt_audio | Pass |
| 21 | volume - set, step and notify reach esp_bt_audio | Pass |
| 22 | calls - answer, reject and dial reach esp_bt_audio | Pass |
| 23 | phonebook - fetch passes the list, the first index and the count | Pass |
| 24 | control - invalid arguments: ESP_ERR_INVALID_ARG and no call to esp_bt_audio | Pass |
| 25 | control - stopped service or idle audio module: ESP_ERR_INVALID_STATE and no call to esp_bt_audio | Pass |
| 26 | control - esp_bt_audio fails: every call returns the error | Pass |
| 27 | events - playback: media command, status, position and metadata | Pass |
| 28 | events - volume: absolute volume and volume step | Pass |
| 29 | events - calls: call state and telephony status | Pass |
| 30 | events - phonebook: count, entry and history entry | Pass |
| 31 | le audio control - unicast, broadcast, connect cancel, remote capabilities, mic mute and notifications | Pass |

### Group 3 — Create, setup and lifecycle (33 cases)

Covers create configuration, single-instance guard, argument and state checks, owned/external hub start/stop call ordering, rollback and retry paths, scheduler task reclamation, event flush barriers/timeouts, and address string parsing.

| # | Test case name | Result |
|---|---|---|
| 32 | create - default config: stack untouched and default name used | Pass |
| 33 | create - custom name: used as service name | Pass |
| 34 | create - second instance: rejected until the first is destroyed | Pass |
| 35 | create - NULL out_service: returns ESP_ERR_INVALID_ARG and leaves no instance | Pass |
| 36 | destroy - NULL service: returns ESP_ERR_INVALID_ARG | Pass |
| 37 | apply_setup - NULL service: returns ESP_ERR_INVALID_ARG | Pass |
| 38 | apply_setup - running service: returns ESP_ERR_INVALID_STATE | Pass |
| 39 | get_status - NULL argument: returns ESP_ERR_INVALID_ARG | Pass |
| 40 | start/stop - owned host with Classic audio: brings the stack up in order and reverses it | Pass |
| 41 | start/stop - no module selected: only the hub and the hub client come up | Pass |
| 42 | start - hub start fails: rolled back and reported | Pass |
| 43 | start - hub left in FAULT: stopped on the way out | Pass |
| 44 | start - hub init fails leaving FAULT: deinitialized on teardown and restartable | Pass |
| 45 | start - hub init fails leaving FAULT and deinit fails: retried by subsequent stop | Pass |
| 46 | start - hub init fails cleanly without FAULT: hub deinit not called | Pass |
| 47 | start - hub already in FAULT: returns ESP_ERR_INVALID_STATE and leaves FAULT untouched | Pass |
| 48 | start - audio init fails: rolled back and audio left down | Pass |
| 49 | start - audio rollback fails once: retried by the same teardown | Pass |
| 50 | start - audio rollback keeps failing: finished by a later stop | Pass |
| 51 | stop - audio deinit fails: service kept alive for a retried stop | Pass |
| 52 | stop - client close and hub stop fail: retried without repeating earlier steps | Pass |
| 53 | stop - hub deinit fails leaving FAULT: retried without calling hub_stop | Pass |
| 54 | destroy - hub deinit fails leaving FAULT on stop: retried without calling hub_stop | Pass |
| 55 | start - hub initialized by the application: started but not deinitialized | Pass |
| 56 | start - externally initialized hub fails start leaving FAULT: stopped without deinit | Pass |
| 57 | start - hub already running: used as is | Pass |
| 58 | scheduler - internal stack tasks reclaim memory on stop | Pass |
| 59 | scheduler - external stack tasks reclaim memory on stop | Pass |
| 60 | flush - full queue with zero timeout: returns ESP_ERR_TIMEOUT immediately | Pass |
| 61 | flush - blocked subscriber and full queue: flush and stop time out cleanly | Pass |
| 62 | flush - late ack from timed-out flush: subsequent flush waits for its own marker | Pass |
| 63 | addr_from_str - boundary lengths, invalid syntax, and valid addresses: parsed safely | Pass |
| 64 | flush - concurrent flush while earlier flush completes does not drop ack | Pass |

### Group 4 — MCP tools (22 cases across Classic + LE builds)

Covers tool schema generation and concurrency, `esp_service_manager` registration, argument parsing, buffer-size checks, Classic/PAN tools, LE Audio metadata/event serialization, UTF-8/URI sanitization, journal overflow handling, and LE Audio/MICP control tools.

| # | Test case name | Result |
|---|---|---|
| 65 | mcp schema - lists every tool of this build once, with a description and a schema | Pass |
| 66 | mcp schema - concurrent get on fresh service: all tasks get identical valid schema | Pass |
| 67 | mcp registration - the manager accepts the descriptions and lists the tools | Pass |
| 68 | mcp invoke - rejects what is not a call of this service | Pass |
| 69 | mcp get_status - reports the state of a stopped and of a running service | Pass |
| 70 | mcp start and stop - drive the service and report the outcome | Pass |
| 71 | mcp start_discovery - the arguments select the technology and the time | Pass |
| 72 | mcp set_visibility - a value that is left out keeps its current state | Pass |
| 73 | mcp get_devices - lists the device table and says so when the buffer is too small | Pass |
| 74 | mcp get_events - returns what was raised since the last call and keeps the newest | Pass |
| 75 | mcp get_events - serializes boolean event fields as JSON booleans | Pass |
| 76 | mcp get_events - masks call URIs across digit-count and UTF-8 edge cases | Pass |
| 77 | mcp utf8 - valid multi-byte UTF-8 in device names, broadcast names and metadata is preserved | Pass |
| 78 | mcp utf8 - ill-formed octets and truncated sequences become '?' in get_devices and get_events | Pass |
| 79 | mcp get_events - journal overflow and final brace overflow produce valid closed JSON | Pass |
| 80 | mcp audio_connect - the arguments choose the technology, the address and the profiles | Pass |
| 81 | mcp audio commands - playback, metadata, volume and calls reach the audio module | Pass |
| 82 | mcp audio_dial - dials the number, or redials without one (Classic dial build) | Pass |
| 83 | mcp pan - status, connect and disconnect (PAN build) | Pass |
| 84 | mcp pan get_events - serializes link booleans as JSON booleans (PAN build) | Pass |
| 85 | mcp le audio get_events and get_devices - serialize LE Audio metadata and events | Pass |
| 86 | mcp le audio tools - unicast, broadcast and mic mute reach audio module (LE Audio build) | Pass |

### Group 5 — Discovery, device table and peers (29 cases)

Covers Classic inquiry and LE scan leases, timers and cancellation, immediate stop/restart clearing, queue-full stop preservation, error rollback and concurrency, runtime visibility updates, dual-mode peer connection events, device table eviction, and LE Audio advertising parsing (PACS, BASS, TMAP, Broadcast ID, and Broadcast Name).

| # | Test case name | Result |
|---|---|---|
| 87 | discovery - Classic inquiry: a device is reported once per run and again when its name arrives | Pass |
| 88 | discovery - LE scan: the name comes from the advertisement and the address is reversed | Pass |
| 89 | discovery - idle service: reports of inquiries and scans on the host are ignored | Pass |
| 90 | discovery - stop on request: the lease is released and the end is reported once | Pass |
| 91 | discovery - parameters: NULL searches both technologies, a bad mask or a long timeout is rejected | Pass |
| 92 | discovery - a start fails: what the call started is rolled back and no lease stays | Pass |
| 93 | discovery - Classic inquiry stop fails: the end carries the error and the next call releases the lease | Pass |
| 94 | discovery - both technologies at once: each one ends on its own | Pass |
| 95 | visibility - changed at runtime: the Classic vote and the LE advertising follow and stay for the next start | Pass |
| 96 | visibility - LE only: the Classic vote is skipped; a NULL or stopped service is rejected | Pass |
| 97 | visibility - failed update rolls back host and retains prior setup | Pass |
| 98 | peer events - a profile link publishes PEER_CONNECTED once and PEER_DISCONNECTED once | Pass |
| 99 | peer events - an LE peer is connected from the ACL event and gone after the disconnect | Pass |
| 100 | peer events - dual-mode same address stays connected until both Classic and LE disconnect | Pass |
| 101 | device table - a full table drops the oldest device without a name first and keeps a connected peer | Pass |
| 102 | device table - a connected peer is never dropped, even when it is the oldest entry | Pass |
| 103 | discovery - teardown races with short LE timer: stop and destroy stay clean across cycles | Pass |
| 104 | discovery - early Classic completion disarms timer so next run does not end early | Pass |
| 105 | discovery - pre-armed timer returns ESP_ERR_INVALID_STATE and rolls back cleanly | Pass |
| 106 | discovery - stale DONE signal from an earlier run does not terminate a new run | Pass |
| 107 | discovery - concurrent start from two tasks: serialized without rollback | Pass |
| 108 | discovery - start_discovery while end_discovery stops lease: serialized until teardown completes | Pass |
| 109 | discovery - LE Audio advertising fields: PACS, BASS, TMAP, Broadcast ID and Broadcast Name are parsed | Pass |
| 110 | discovery - rapid stop and start with quiesced timer and late DONE: new run stays active | Pass |
| 111 | discovery - foreign idle Classic DONE before start: new run stays active | Pass |
| 112 | discovery - zero generation Classic DONE while active: active run stays untouched | Pass |
| 113 | discovery - rapid Classic stop and immediate restart keeps new run active across cycles | Pass |
| 114 | discovery - blocked event task: old report does not suppress the restarted run | Pass |
| 115 | discovery - event queue full: each stop keeps its own reason and the new run stays active | Pass |

### Group 6 — Received audio (26 cases)

Covers the provider side of `DL_MEDIA` and `DL_VOICE`: tracks, SBC/mSBC/AAC/LC3 (7.5 ms and 10 ms) decoding, LC3 PLC, dual-mono Left/Right CIS/BIS merge and preemption invariants, held-frame synchronization, EOS/hold continuity, sink abort recovery, and release-read error handling.

| # | Test case name | Result |
|---|---|---|
| 116 | provider - both received-audio streams carry a PCM track; uplink streams and other ids do not | Pass |
| 117 | link - a sink that links before any audio gets the A2DP stream as 48 kHz stereo, then EOS | Pass |
| 118 | track - a stream that starts inside the hold continues the audio; after EOS the next stream uses the track again | Pass |
| 119 | voice - call audio of HFP reaches DL_VOICE as 16 kHz mono and a lost frame leaves no gap | Pass |
| 120 | codec - AAC frames without ADTS header are decoded and resampled like SBC | Pass |
| 121 | not decoded - unknown codec and a broken codec configuration give the handle back at once; a stream to send waits | Pass |
| 122 | codec - LC3 stereo 48 kHz 10 ms and 7.5 ms frames are decoded and PLC conceals lost frames | Pass |
| 123 | codec - LC3 conversational 16 kHz mono reaches DL_VOICE and PLC conceals lost frames | Pass |
| 124 | dual - two mono LC3 sink streams (Left and Right) merge into stereo DL_MEDIA | Pass |
| 125 | dual - A2DP stereo then LE mono keeps only the LE stream on DL_MEDIA | Pass |
| 126 | dual - A2DP media then LE Front Right mono releases A2DP and plays equal stereo | Pass |
| 127 | dual - LE Front Right mono then A2DP mono releases the LE stream | Pass |
| 128 | dual - A2DP stereo preempts paired LE mono streams and drops queued Right audio | Pass |
| 129 | dual - one LE mono STOPPED without is_done times out while the other keeps packets | Pass |
| 130 | stop - a playing stream is given back before the package is deinitialized, and a new run plays again | Pass |
| 131 | sink - a sink that stopped hears the stream again when it runs, links again, or the next stream starts | Pass |
| 132 | stress - ten streams back to back are all given back and end as one track | Pass |
| 133 | lifecycle - five runs with a playing stream leave no handle behind and the sink recovers every time | Pass |
| 134 | mono - an A2DP stream in mono is played as stereo with both channels alike | Pass |
| 135 | downlink - stream_release_read failure: ends stream and stops decoding queued packets | Pass |
| 136 | downlink - same-handle STOP then START during release: keeps new stream active and delivers audio | Pass |
| 137 | downlink - same-handle STOP, START, STOP during release: releases both refs via ending timeout | Pass |
| 138 | downlink - queued same-handle STOP, START, STOP: releases both refs via ending timeout | Pass |
| 139 | downlink - held frame across set_request: waits until release_frame then resumes delivery | Pass |
| 140 | downlink - held frame across live link without unlink: waits until release_frame then sink receives frames | Pass |
| 141 | downlink - held frame across concurrent abort and set_request: both return and a later frame is acquired | Pass |

### Group 7 — Real stack (4 cases, Classic Bluedroid build)

Covers the lifecycle on the real Bluedroid stack of the ESP32-S31 with the real backends, including audio and PAN together.

| # | Test case name | Result |
|---|---|---|
| 142 | stack: owned host is brought up and down on every start and stop | Pass |
| 143 | stack: destroying a running service tears the stack down | Pass |
| 144 | stack: external host is required running and left running | Pass |
| 145 | stack: audio and PAN come up together and go down cleanly | Pass |

### Group 8 — Stress (2 cases)

| # | Test case name | Parameters | Result |
|---|---|---|---|
| 146 | stress - 20 create, start, stop and destroy cycles: every cycle is clean | 20 cycles | Pass |
| 147 | stress - 200 module events one after another: every one is delivered | 200 events | Pass |

### Group 9 — Audio to send (35 cases)

Covers `UL_VOICE` and `UL_MEDIA`: source linking/unlinking, mSBC/SBC/AAC/LC3 (7.5 ms and 10 ms) encoding, dual-mono Left/Right split and preemption, Classic HFP pulse pacing vs. LE Audio ISO TX pacing, format mismatches, error reporting and re-reporting after recovery, and teardown races.

| # | Test case name | Result |
|---|---|---|
| 148 | link - the streams that carry audio to send take a source and ask for track caches; other streams do not | Pass |
| 149 | link - a source that is linked while running is read at once, and is left alone once it is unlinked | Pass |
| 150 | voice - an mSBC call answers every received packet with one 57-byte frame and the tone survives | Pass |
| 151 | voice - a source that falls behind leaves the packets of the link unsent and does not catch up with a burst | Pass |
| 152 | media - SBC at 48 kHz stereo takes the PCM as it comes: one packet a frame of 128 samples | Pass |
| 153 | media - SBC at 44.1 kHz in mono is resampled and mixed down, and the tone survives | Pass |
| 154 | media - AAC at 44.1 kHz in stereo is resampled and sent as raw frames | Pass |
| 155 | format - a source of another format is reported once and nothing is sent | Pass |
| 156 | format - a stream that starts without a source is reported, and a source linked later is sent at once | Pass |
| 157 | codec - unknown codec and a broken codec configuration are reported, and the handle waits for the end of the stream | Pass |
| 158 | stream - a call that ended gives its handle back, and the next call is sent with the same encoder | Pass |
| 159 | stream - audio the package refuses is reported once and nothing is written | Pass |
| 160 | stream - recurring SEND error after frame recovery on the same stream: reported again | Pass |
| 161 | stop - the service stops in a call: the source is told, the task goes and the handle is back | Pass |
| 162 | link - the source unlinked in a call is told and missed; linked again the call goes on | Pass |
| 163 | source - a source that stops in a call is reported, and is read again after the next link | Pass |
| 164 | source - recurring NO_SOURCE after recovery on the same stream: reported again | Pass |
| 165 | lifecycle - five runs with a call in each leave no handle and no source behind | Pass |
| 166 | media control - start and stop reach the package once the service runs | Pass |
| 167 | both - a call and media are sent at the same time, each from its own stream | Pass |
| 168 | link - unlink and replace clear dropped provider callback: stopping source after destroy is safe | Pass |
| 169 | stop - stopping while release_handle runs: stop_task waits before audio_deinit | Pass |
| 170 | media - LC3 mono 48 kHz 10 ms and 7.5 ms frames downmix stereo source and survive decode | Pass |
| 171 | dual - two mono LC3 source streams (Left and Right) split stereo UL_MEDIA and survive single fallback | Pass |
| 172 | dual - UL_MEDIA A2DP mono and LE Front Right mono release each other | Pass |
| 173 | dual - mixed non-converting and resampling LC3 streams on UL_VOICE do not overflow ready buffer | Pass |
| 174 | voice - LE Unicast conversational 16 kHz mono LC3 uses ISO pacing without downlink pulse | Pass |
| 175 | uplink - same-handle STOP then START during release: keeps new stream active and delivers audio | Pass |
| 176 | uplink - same-handle STOP, START, STOP during release: releases both refs cleanly | Pass |
| 177 | uplink - queued same-handle STOP, START, STOP: releases both refs cleanly | Pass |
| 178 | uplink - STARTED during task restart window: retains stream and feeds audio from new provider | Pass |
| 179 | uplink - STARTED then STOPPED during task restart window and while unlinked: releases stream cleanly | Pass |
| 180 | uplink - set_provider races service stop: both succeed and no task or stream remains | Pass |
| 181 | event - AUDIO_STREAM_ERROR handler runs on the service event task, not the test or uplink task | Pass |
| 182 | source - set_provider from inside AUDIO_STREAM_ERROR handler succeeds without timeout and resumes audio | Pass |

### Group 10 — PAN module (19 cases, PAN-enabled Classic build)

| # | Test case name | Result |
|---|---|---|
| 183 | setup - default macro: initializes PAN defaults | Pass |
| 184 | start/stop - PAN role selected: PAN starts after audio and stops before it | Pass |
| 185 | start/stop - PAN role only: runs without audio | Pass |
| 186 | start - no PAN role: PAN is left out | Pass |
| 187 | restart - PAN cleared to LE-only audio: PAN stays down and no Classic scan vote | Pass |
| 188 | start - PAN init fails in FAULT: deinit runs at once and the start is rolled back | Pass |
| 189 | start - PAN init fails without resources: no deinit | Pass |
| 190 | start - PAN FAULT rollback fails once: retried by the same teardown | Pass |
| 191 | stop - PAN deinit fails: service kept alive for a retried stop | Pass |
| 192 | event - PAN state: ready, stopped and fault are published | Pass |
| 193 | event - PAN link: opened, closed and rejected carry address and roles | Pass |
| 194 | event - PAN link: open failed and nonzero-status open report opened false | Pass |
| 195 | event - congestion and dropped packets: published | Pass |
| 196 | event - PAN stopped by a requested stop: not published | Pass |
| 197 | connect - address string: parsed and passed on with the roles | Pass |
| 198 | connect - malformed address: returns ESP_ERR_INVALID_ARG | Pass |
| 199 | pan api - NULL arguments: return ESP_ERR_INVALID_ARG | Pass |
| 200 | pan api - PAN not started: connect and disconnect return ESP_ERR_INVALID_STATE | Pass |
| 201 | get_state and get_stats - reflect the PAN module | Pass |

## Code Path Coverage

Covered:

| Code path / branch | Covered by test # |
|---|---|
| create: NULL out argument, second instance, default/custom name, BLE ISO config lifetime copy | 32–35, 142 |
| media role: no role, Classic roles, legacy LE roles, TMAP roles (`CT`, `CG`, `UMS`, `UMR`, `BMS`, `BMR`), NULL arguments | 2 |
| lifecycle: owned/external hub, hub FAULT retry, rollback/retry, scheduler tasks, flush barriers/timeouts, address validation | 36–64 |
| audio control: Classic connect/disconnect, LE connect/cancel, remote capabilities, unicast/broadcast start/stop, broadcast sync/stop, MICP mute, playback/volume/calls/phonebook | 15–31 |
| audio events: Classic/LE peer states, stream started/stopped/locations, all 7 LE Audio events, zero-length event payloads, queue overflow drop/release | 3–14, 27–30 |
| visibility: Classic scan mode, LE connectable/discoverable, Broadcast Source non-connectable advertising | 1, 14, 95–97 |
| discovery: Classic inquiry, LE scan, PACS/BASS/TMAP/Broadcast ID/Broadcast Name parsing, timers/cancellation, synchronous stop-clear, queue-full stop FIFO, concurrent calls, dual-mode peer state, eviction rules | 87–115 |
| MCP: schema generation/concurrency, Classic/PAN/LE Audio tools, URI masking, UTF-8 sanitization, journal overflow, `get_devices` LE Audio fields | 65–86 |
| downlink: SBC, mSBC, AAC, LC3 (7.5 ms and 10 ms, stereo and mono), LC3 PLC, dual-mono L/R merge and cross-profile preemption, held-frame sync, EOS/hold, abort recovery, `release_read` error | 116–141 |
| uplink: mSBC, SBC, AAC, LC3 (7.5 ms and 10 ms), dual-mono L/R split and cross-profile preemption, HFP pulse vs. LE ISO pacing, format/codec errors, recurring error re-reporting, event-task error callback, teardown race | 148–182 |
| PAN module: default macro, lifecycle, LE-only restart, fault/rollback/retry, link/congestion/drop events, address parsing, stats/state | 183–201 |

Uncovered:

| Path | Reason | Injection needed |
|---|---|---|
| Allocation failures in create, module init, event queue, task creation, stop note, and MCP journal | `calloc`, `xQueueCreate`, and `xTaskCreate` cannot be forced to fail from the test app | Heap allocation failure injection |
| `esp_bt_audio_le_playback_sync` hardware ETM/I2S clock sync | Audio I/O is decoupled through `esp_media_service`; out of scope of `esp_bt_service` | Direct I2S/ETM integration layer |

## Build Configuration

| Option | Classic Build (`build_esp32s31`) | LE Audio NimBLE Build (`build_esp32s31_le`) |
|---|---|---|
| Target | `esp32s31`, IDF v6.3-dev-785 | `esp32s31`, IDF v6.3-dev-785 |
| Host | Bluedroid, Classic + BLE 5.0, `CONFIG_BT_PAN_ENABLED=y` | NimBLE, BLE 5.0 + ISO (`CONFIG_BT_AUDIO=y`, `CONFIG_BT_ISO=y`, `CONFIG_BT_TMAP=y`, `CONFIG_BT_MICP_MIC_DEV=y`) |
| `CONFIG_ESP_BT_SERVICE_PAN_SUPPORT` | y | n |
| `CONFIG_ESP_BT_SERVICE_MCP_ENABLE`, `CONFIG_ESP_BT_SERVICE_MCP_DIAL_ENABLE` | y, y | y, n |
| `CONFIG_ESP_BT_SERVICE_MAX_DEVICES` | 32 | 32 |
| Event queue | 24 items of 196 bytes | 24 items of 196 bytes |
| Downlink / Uplink tasks | 8192 bytes stack, priority 10 | 8192 bytes stack, priority 10 |
| Optimisation | `-Og`, warnings as errors (`-Wall -Werror`) | `-Og`, warnings as errors (`-Wall -Werror`) |
