# ESP BT Service

- [中文版](./README_CN.md)

ESP BT Service is one service on `esp_service` that owns the Bluetooth host and runs the Bluetooth modules of a product. The audio module wraps `esp_bt_audio` (A2DP, HFP and LE Audio), the optional PAN module wraps `esp_bt_pan`. The application never initializes the stack or the modules itself: it selects what to run through one setup API, starts the service and listens to events. The audio the device receives is offered as PCM media streams, ready for a sink such as `esp_player_service`, and the audio it sends is taken from PCM media streams that a source such as `esp_audio_capture_service` feeds.

## Features

- Lifecycle on `esp_service`: `start` brings up the host and the selected modules in order, `stop` reverses only what `start` did
- Service-owned or application-owned `esp_bt_hub`
- A failed `start` is rolled back; a failed `stop` keeps the instance alive for a retried `stop`
- Device discovery over Classic inquiry and LE scan, with a device table (including LE Audio PACS/BASS/TMAP/Broadcast metadata) and peer connect events
- Audio control: Classic/LE connect, Unicast/Broadcast streaming, playback, volume, MICP mute, calls and phonebook, with matching events
- Received A2DP, HFP and LE Audio (LC3, including dual-mono L/R CIS and BIS streams) as PCM media streams: decoded, resampled and paced for a sink such as `esp_player_service`
- Audio to send as PCM media streams: encoded with the codec negotiated for a call, an A2DP headset, LE Unicast or LE Broadcast (LC3, including dual-mono L/R split) from the PCM of a source
- PAN links by address and PAN events
- Optional MCP tools for an AI agent, and a terminal-friendly way to call the same tools
- Thread resources overridable through `esp_service_scheduler`

## Modules

| Module | Wraps | Kconfig | Setup | Started when |
| --- | --- | --- | --- | --- |
| audio | `esp_bt_audio` | always built | `setup.audio` | a Classic or LE role is selected |
| PAN | `esp_bt_pan` | `ESP_BT_SERVICE_PAN_SUPPORT` | `setup.pan` | a PAN role is selected |

`ESP_BT_SERVICE_PAN_SUPPORT` depends on `BT_PAN_ENABLED`, so PAN needs Classic Bluetooth on IDF 6.2 or newer (ESP32 and ESP32-S31).

## Call Sequence

```mermaid
flowchart TD
    A[esp_bt_service_create] --> B[apply_setup]
    B --> C[esp_service_start]
    C --> C1[hub init / start as needed]
    C1 --> C2[modules start: audio, PAN]
    C2 --> C3[hub client, visibility, GAP subscriptions]
    C3 --> D[discovery, connections, events]
    D --> E[esp_service_stop]
    E --> E1[modules stop: PAN, audio]
    E1 --> E2[discovery leases, hub client, hub stop / deinit as needed]
    E2 --> F[esp_bt_service_destroy]
```

## Typical Usage

### Service-owned hub

The service initializes and starts `esp_bt_hub` itself. Initialize NVS first.

```c
ESP_ERROR_CHECK(nvs_flash_init());

esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
esp_bt_service_t *bt = NULL;
ESP_ERROR_CHECK(esp_bt_service_create(&cfg, &bt));

esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_CT |
                           ESP_BT_AUDIO_CLASSIC_ROLE_AVRC_TG | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF;
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(bt)));

ESP_ERROR_CHECK(esp_service_stop(ESP_SERVICE_BASE(bt)));
ESP_ERROR_CHECK(esp_bt_service_destroy(bt));
```

Select the AVRCP roles together with A2DP. `esp_bt_audio` enables the remote-control features of A2DP only then; without them playback commands, track metadata and absolute volume stay unavailable.

### Discover and connect devices

```c
esp_bt_service_discovery_params_t search = {
    .tech = ESP_BT_SERVICE_TECH_ALL,
    .timeout_ms = 5000,
};
ESP_ERROR_CHECK(esp_bt_service_start_discovery(bt, &search));
/* ESP_BT_SERVICE_EVENT_DEVICE_FOUND arrives for every device once its name is known,
 * ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED once per technology. */

esp_bt_service_device_info_t devices[ESP_BT_SERVICE_MAX_DEVICES];
uint16_t count = 0;
ESP_ERROR_CHECK(esp_bt_service_get_devices(bt, devices, ESP_BT_SERVICE_MAX_DEVICES, &count));

ESP_ERROR_CHECK(esp_bt_service_audio_connect_classic(bt, devices[0].addr,
                                                     ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK |
                                                     ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF));
/* ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE per profile,
 * ESP_BT_SERVICE_EVENT_PEER_CONNECTED once the first link is up. */
```

### Control the audio session

```c
ESP_ERROR_CHECK(esp_bt_service_audio_playback_cmd(bt, ESP_BT_AUDIO_MEDIA_CTRL_CMD_NEXT));
ESP_ERROR_CHECK(esp_bt_service_audio_set_volume(bt, 96));
ESP_ERROR_CHECK(esp_bt_service_audio_request_metadata(bt, ESP_BT_AUDIO_PLAYBACK_METADATA_TITLE));
ESP_ERROR_CHECK(esp_bt_service_audio_answer_call(bt, 1));
```

Each change is reported as an `ESP_BT_SERVICE_EVENT_AUDIO_*` event, whether it was requested here or on the peer.

### Play the received audio

The two streams that carry received audio are sources of `esp_media_service`. Link them to a sink; the sink needs one stream per link.

```c
esp_player_service_cfg_t player_cfg = ESP_PLAYER_SERVICE_CFG_DEFAULT();
player_cfg.max_stream_num = 2;
esp_player_service_t *player = NULL;
ESP_ERROR_CHECK(esp_player_service_create(&player_cfg, &player));
/* The output of the player service is set up as described by esp_player_service. */

ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA,
                                       ESP_SERVICE_BASE(player), 0));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE,
                                       ESP_SERVICE_BASE(player), 1));
/* Audio plays as soon as the phone sends it; ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED and
 * ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED report what the streams carry. */
```

### Send the audio of a call and to a headset

The two streams that carry audio to send are sinks of `esp_media_service`. Link a PCM source to them; the source delivers 16 kHz mono for calls and 48 kHz stereo for media.

```c
/* capture is an esp_audio_capture_service whose stream 0 delivers 16 kHz mono
 * and whose stream 1 delivers 48 kHz stereo. */
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(capture), 0,
                                       ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(capture), 1,
                                       ESP_SERVICE_BASE(bt), ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA));
/* The microphone goes out as soon as a call is up. Media needs the A2DP source role,
 * a headset connected with esp_bt_service_audio_connect_classic() and: */
ESP_ERROR_CHECK(esp_bt_service_audio_media_start(bt));
```

### Audio and PAN together

```c
esp_bt_service_setup_t setup = ESP_BT_SERVICE_SETUP_DEFAULT();
setup.audio.classic.roles = ESP_BT_AUDIO_CLASSIC_ROLE_A2DP_SNK | ESP_BT_AUDIO_CLASSIC_ROLE_HFP_HF;
setup.pan.role = ESP_PAN_ROLE_NAP;
setup.pan.netif.mode = ESP_BT_PAN_NETIF_NAP;
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));
```

PAN links are controlled with `esp_bt_service_pan_connect()`, `esp_bt_service_pan_disconnect()`, `esp_bt_service_pan_get_state()` and `esp_bt_service_pan_get_stats()`. The network interface itself is reached through the `esp_bt_pan` lease API.

### Application-owned hub

When other modules also use `esp_bt_hub`, the application owns it and creates the service between `esp_bt_hub_init()` and `esp_bt_hub_start()`.

```c
esp_bt_hub_config_t hub_cfg = ESP_BT_HUB_CONFIG_DEFAULT();
ESP_ERROR_CHECK(esp_bt_hub_init(&hub_cfg));

esp_bt_service_cfg_t cfg = ESP_BT_SERVICE_CFG_DEFAULT();
cfg.host_mode = ESP_BT_SERVICE_HOST_EXTERNAL;
esp_bt_service_t *bt = NULL;
ESP_ERROR_CHECK(esp_bt_service_create(&cfg, &bt));
ESP_ERROR_CHECK(esp_bt_service_apply_setup(bt, &setup));

ESP_ERROR_CHECK(esp_bt_hub_start());
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(bt)));

ESP_ERROR_CHECK(esp_service_stop(ESP_SERVICE_BASE(bt)));
ESP_ERROR_CHECK(esp_bt_service_destroy(bt));
ESP_ERROR_CHECK(esp_bt_hub_stop());
ESP_ERROR_CHECK(esp_bt_hub_deinit());
```

`start` requires the hub to be running and returns `ESP_ERR_INVALID_STATE` otherwise. The service never stops or deinitializes the hub in this mode.

## Setup

`esp_bt_service_apply_setup()` takes effect on the next `start` and requires the service to be stopped.

| Field | Meaning |
| --- | --- |
| `audio.classic.roles` | `ESP_BT_AUDIO_CLASSIC_ROLE_*` bits. A2DP source and sink are exclusive, as are HFP HF and AG |
| `audio.le` | LE Audio configuration, see `esp_bt_audio` |
| `pan.role` | `ESP_PAN_ROLE_*` bits; with several roles set, `pan.netif.mode` has to name one of them |
| `pan.netif` | `esp_bt_pan_netif_config_t` passed to `esp_bt_pan_init()`; the application owns every other interface, including a NAP uplink |
| `connectable` | Service vote to accept incoming connections |
| `discoverable` | Service vote to be discoverable by remote devices |

Nothing is enabled by default: a module with no role selected is not started. `connectable` and `discoverable` are this service's visibility request (and what `esp_bt_service_get_status()` reports): Classic scan mode is cast as this service's `esp_bt_hub` client vote whenever a Classic module runs, and LE advertising follows `connectable` whenever an LE role is selected. `esp_bt_hub` merges all client votes upward, so another hub client can keep the controller more visible—in particular, while PAN `GN` or `NAP` runs, `esp_bt_pan` independently votes connectable and general-discoverable until PAN stops (`PANU` casts no scan-mode vote). `esp_bt_service_set_visibility()` updates this service's vote while running and keeps it for the following starts. A role that is not built into `esp_bt_audio` makes `start` fail with `ESP_ERR_NOT_SUPPORTED`.

## Discovery and Device Table

`esp_bt_service_start_discovery()` runs a Classic inquiry and an LE scan side by side, each for `timeout_ms`; NULL searches both for `ESP_BT_SERVICE_DISCOVERY_DEFAULT_MS`. A Classic inquiry is rounded up to units of 1.28 s. `esp_bt_service_stop_discovery()` ends it earlier. The end of each technology is one `ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED`; stopping the service ends a running discovery without that event.

Every device seen or connected stays in the device table, most recently seen first in `esp_bt_service_get_devices()`. A device is announced as `ESP_BT_SERVICE_EVENT_DEVICE_FOUND` once its name is known, once per run and technology; devices without a name are only listed. When the table is full, the device without a name and without a connection that was seen longest ago is dropped. The table is cleared on the next `start`.

`ESP_BT_SERVICE_EVENT_PEER_CONNECTED` and `ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED` follow the links of a device: a phone that connects A2DP and HFP is announced once, and again when its last profile is gone.

## Audio Control

| Call | Effect |
| --- | --- |
| `esp_bt_service_audio_connect_classic()`, `_disconnect_classic()` | Connect or disconnect the given Classic profiles of a device, one role after the other |
| `esp_bt_service_audio_connect_le()`, `_le_connect_cancel()`, `_disconnect_le()` | Connect, cancel a pending connection, or disconnect an LE Audio device |
| `esp_bt_service_audio_le_get_remote_capabilities()` | Read the remote capability discovery snapshot for a connected LE peer |
| `esp_bt_service_audio_le_unicast_start()`, `_le_unicast_stop()` | Start or stop LE Audio Unicast Client streaming to connected acceptors |
| `esp_bt_service_audio_le_broadcast_source_start()`, `_le_broadcast_source_stop()` | Start or stop LE Audio Broadcast Source streaming |
| `esp_bt_service_audio_le_broadcast_sync()`, `_le_broadcast_sync_stop()` | Sync to an LE Audio broadcast as Broadcast Sink, or terminate sync |
| `esp_bt_service_audio_mic_set_mute()`, `_mic_get_mute()` | Mute/unmute or read the local LE Audio MICP microphone state |
| `esp_bt_service_audio_playback_cmd()`, `_request_metadata()`, `_reg_playback_notifications()` | Send play, pause, stop, next or previous; ask for track metadata; subscribe to playback notifications |
| `esp_bt_service_audio_set_volume()`, `_step_volume()`, `_notify_volume()` | Absolute and relative volume towards the peer, and the local volume to the peer |
| `esp_bt_service_audio_answer_call()`, `_reject_call()`, `_dial()` | Answer, reject or hang up, and dial or redial |
| `esp_bt_service_audio_fetch_phonebook()` | Fetch the phonebook or a call history; the entries arrive as events |
| `esp_bt_service_audio_media_start()`, `_media_stop()` | Start or stop sending media to the A2DP headset that is connected |

A connection request ends a running discovery of that technology first. Cover art is not reported. A2DP source and sink cannot run at the same time: `esp_bt_service_audio_media_start()` needs the A2DP source role in the setup and a headset connected with it.

## MCP Tools

With `ESP_BT_SERVICE_MCP_ENABLE` the service describes its tools for `esp_service_manager`, so an AI agent or the `esp_cli_service` terminal can drive it:

```c
esp_service_registration_t reg = {
    .service = ESP_SERVICE_BASE(bt),
    .category = "bluetooth",
    .tool_invoke = esp_bt_service_tool_invoke,
};
ESP_ERROR_CHECK(esp_bt_service_mcp_schema_get(bt, &reg.tool_desc));
ESP_ERROR_CHECK(esp_service_manager_register(manager, &reg));
```

| Tools | Scope |
| --- | --- |
| `esp_bt_service_get_status`, `_start`, `_stop` | Lifecycle and visibility of the service |
| `esp_bt_service_start_discovery`, `_stop_discovery`, `_get_devices` | Discovery and the device table |
| `esp_bt_service_set_visibility` | Connectable and discoverable while running |
| `esp_bt_service_get_events` | The events since the previous call, as JSON |
| `esp_bt_service_audio_*` | Connect, disconnect, playback, metadata, volume, calls |
| `esp_bt_service_pan_*` | With the PAN module: status, connect, disconnect |

`esp_bt_service_audio_dial` is built only with `ESP_BT_SERVICE_MCP_DIAL_ENABLE`. The event journal behind `esp_bt_service_get_events` keeps the last events; phonebook entries are never kept and a called number is reduced to its last digits. A tool call that fails returns its error code and names it. See `examples/bt_audio_sink`, `examples/bt_audio_source`, and `examples/bt_pan`.

## Media Streams

An audio stream of `esp_bt_audio` maps to one service media stream by direction and audio context. A stream is reported started and stopped once, whether or not the stack reports `STOPPED` before `RELEASED`. Every stream carries 16 bit PCM in interleaved order, and the service converts between PCM and the codec negotiated with the peer, so neither side has to know the codec.

| Stream | Role for `esp_media_service` | PCM format | Converted |
| --- | --- | --- | --- |
| `ESP_BT_SERVICE_AUDIO_STREAM_DL_MEDIA` | source | 48 kHz, stereo | From A2DP SBC/AAC and LE Audio LC3 (stereo or dual-mono L/R CIS/BIS) of any sample rate |
| `ESP_BT_SERVICE_AUDIO_STREAM_DL_VOICE` | source | 16 kHz, mono | From HFP mSBC and LE Audio LC3 conversational; lost frames are concealed |
| `ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE` | sink | 16 kHz, mono | To HFP mSBC and LE Audio LC3 conversational |
| `ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA` | sink | 48 kHz, stereo | To A2DP SBC/AAC and LE Audio LC3 (stereo or split across dual-mono L/R CIS/BIS); mixed down when mono |

Link the two source streams to a sink and the two sink streams to a PCM source with `esp_media_service_link()`.

Received audio is decoded and handed to the sink as PCM frames of 10 ms.

Each stream owns its track manager, so a sink may link between `create` and `destroy`: the track is announced at the link and the sink waits for its first frame instead of polling. The downlink keeps up to `ESP_BT_SERVICE_AUDIO_BUFFER_MS` of decoded media audio, 250 ms by default, to absorb the bursts of a phone; call audio keeps the smaller of this value and 120 ms. When that buffer is full, the oldest audio is dropped at once. `ESP_BT_SERVICE_RESAMPLE_QUALITY` selects the quality of the resampler, 2 by default; audio that already has the output sample rate is not resampled.

After a stream ends, the downlink sends silence for 1.5 s, for call audio 300 ms, and then a frame with `ESP_MEDIA_FRAME_FLAG_EOS`: the sink learns that the track ended, and a stream that starts within that time continues the same track without a gap marker. A codec the service does not decode is reported as started all the same but gives no audio.

Audio to send reads its source as soon as the service runs and the source is linked, also while no stream is active: a capture pipeline blocks when nobody reads it. Each of the two streams keeps up to 120 ms of call audio and 200 ms of media; when the buffer is full the oldest audio is dropped, and a stream starts with the last 40 ms of it. The source of a stream has to deliver its PCM format above; a source of another format is reported and not sent.

Call audio follows the link: the service sends one mSBC frame for every packet it receives, so a source that falls behind leaves frames unsent instead of piling them up. `esp_bt_audio` paces the media of an A2DP headset, one batch every 20 ms.

Whatever keeps a stream from being sent is reported once per stream while the failure cause lasts as `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR` (and reported again if the stream recovers and the same cause recurs): no source linked, a source of another format, a codec that is not encoded or whose encoder failed, or audio `esp_bt_audio` refused.

The service aborts its PCM sources when it stops or when a source is unlinked, as every sink of the framework does. Recovery depends on the source: `esp_audio_capture_service` clears its abort state when its service is started again (provided the stream is enabled and has a sink) or when `esp_capture_service_enable_stream(..., true)` succeeds—relinking alone does not revive it—whereas custom sources (such as the example's `audio_source`) may clear it on link.

## Scheduler

The service creates one thread, which turns the queued events of every module into service events, one per stream that carries received audio while audio flows, and one per stream that carries audio to send while a source is linked. Their settings come from `esp_service_scheduler_get_thread_cfg()`; match the create `name` and the thread name in `esp_service_scheduler_set_cb()`:

| Thread name macro | Default name | Default stack / priority / core |
| --- | --- | --- |
| `ESP_BT_SERVICE_SCHED_TASK_EVENT` | `bt_evt` | 4K / 8 / no affinity |
| `ESP_BT_SERVICE_SCHED_TASK_DOWNLINK` | `bt_dl` | 8K / 10 / no affinity |
| `ESP_BT_SERVICE_SCHED_TASK_UPLINK_VOICE` | `bt_ul_v` | 8K / 10 / no affinity |
| `ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA` | `bt_ul_m` | 8K / 10 / no affinity |

## Events

Subscribe with `esp_service_event_subscribe()` on `ESP_SERVICE_BASE(bt)`. Base lifecycle transitions continue to use `ESP_SERVICE_EVENT_STATE_CHANGED`.

| Event | Payload | When |
| --- | --- | --- |
| `ESP_BT_SERVICE_EVENT_AUDIO_PROFILE_STATE` | `esp_bt_service_audio_profile_state_payload_t` | A Classic profile changed its connection state |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_PEER_STATE` | `esp_bt_service_audio_le_peer_payload_t` | An LE peer connected, secured or disconnected |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STARTED` | `esp_bt_service_audio_stream_payload_t` | A phone or peer started sending or requesting audio |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_STOPPED` | `esp_bt_service_audio_stream_payload_t` | That stream ended |
| `ESP_BT_SERVICE_EVENT_PAN_STATE` | `esp_bt_service_pan_state_payload_t` | PAN became ready, stopped or failed on its own |
| `ESP_BT_SERVICE_EVENT_PAN_LINK` | `esp_bt_service_pan_link_payload_t` | A PAN link opened, closed or was rejected |
| `ESP_BT_SERVICE_EVENT_PAN_CONGESTION` | `esp_bt_service_pan_congestion_payload_t` | A PAN link changed its congestion state |
| `ESP_BT_SERVICE_EVENT_PAN_RX_DROPPED` | `esp_bt_service_pan_rx_dropped_payload_t` | PAN dropped a received packet |
| `ESP_BT_SERVICE_EVENT_DEVICE_FOUND` | `esp_bt_service_device_found_payload_t` | Discovery learned the name of a device |
| `ESP_BT_SERVICE_EVENT_DISCOVERY_STOPPED` | `esp_bt_service_discovery_stopped_payload_t` | The discovery of a technology ended |
| `ESP_BT_SERVICE_EVENT_PEER_CONNECTED` | `esp_bt_service_peer_payload_t` | The first link of a device came up |
| `ESP_BT_SERVICE_EVENT_PEER_DISCONNECTED` | `esp_bt_service_peer_payload_t` | The last link of a device went down |
| `ESP_BT_SERVICE_EVENT_AUDIO_MEDIA_CMD` | `esp_bt_service_audio_media_cmd_payload_t` | The peer sent a playback command |
| `ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_STATUS` | `esp_bt_service_audio_playback_payload_t` | Playback status or track position changed |
| `ESP_BT_SERVICE_EVENT_AUDIO_PLAYBACK_METADATA` | `esp_bt_service_audio_metadata_payload_t` | A text field of the current track arrived |
| `ESP_BT_SERVICE_EVENT_AUDIO_VOLUME` | `esp_bt_service_audio_volume_payload_t` | The peer set the absolute volume |
| `ESP_BT_SERVICE_EVENT_AUDIO_VOLUME_STEP` | `esp_bt_service_audio_volume_step_payload_t` | The peer asked for one volume step |
| `ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE` | `esp_bt_service_audio_call_payload_t` | A call changed state |
| `ESP_BT_SERVICE_EVENT_AUDIO_TEL_STATUS` | `esp_bt_service_audio_tel_status_payload_t` | Battery, signal, roaming, network or operator changed |
| `ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_COUNT` | `esp_bt_service_audio_phonebook_count_payload_t` | The number of entries about to arrive |
| `ESP_BT_SERVICE_EVENT_AUDIO_PHONEBOOK_ENTRY` | `esp_bt_service_audio_phonebook_entry_payload_t` | One phonebook or call history entry |
| `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR` | `esp_bt_service_audio_stream_error_payload_t` | Audio to send is not encoded or not sent, once per stream while the cause lasts (and again after recovery if it recurs) |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_SERVICE_DISCOVERY` | `esp_bt_service_audio_le_service_discovery_payload_t` | LE GATT audio service discovery state changed |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITY` | `esp_bt_service_audio_le_remote_capability_payload_t` | One remote LE Audio capability changed state |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_REMOTE_CAPABILITIES_COMPLETE` | `esp_bt_service_audio_le_remote_capabilities_payload_t` | Remote LE Audio capability discovery finished |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_BIG_SYNC_LOST` | none | Broadcast Isochronous Group sync was lost |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_PA_SYNC_LOST` | none | Periodic Advertising sync was lost |
| `ESP_BT_SERVICE_EVENT_AUDIO_LE_UNICAST_REJECTED` | `esp_bt_service_audio_le_unicast_rejected_payload_t` | Unicast start rejected a connected acceptor |
| `ESP_BT_SERVICE_EVENT_AUDIO_MIC_MUTE` | `esp_bt_service_audio_mic_mute_payload_t` | Local MICP microphone mute state changed |

```c
static void on_bt_event(const adf_event_t *event, void *ctx)
{
    if (event->event_id == ESP_BT_SERVICE_EVENT_DEVICE_FOUND) {
        const esp_bt_service_device_found_payload_t *found = event->payload;
        printf("Found %s %s\n", found->addr, found->name);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_AUDIO_CALL_STATE) {
        const esp_bt_service_audio_call_payload_t *call = event->payload;
        printf("Call %u state %d\n", call->index, call->state);
    } else if (event->event_id == ESP_BT_SERVICE_EVENT_PAN_LINK) {
        const esp_bt_service_pan_link_payload_t *link = event->payload;
        printf("PAN link %u %s %s\n", link->handle, link->opened ? "opened" : "closed", link->addr);
    }
}

adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
info.handler = on_bt_event;
ESP_ERROR_CHECK(esp_service_event_subscribe(ESP_SERVICE_BASE(bt), &info));
```

Every address is written as `AA:BB:CC:DD:EE:FF` whatever the host order. A PAN stop requested through the service raises no `ESP_BT_SERVICE_EVENT_PAN_STATE`.

## Resource Footprint

Measured on ESP32-S31 with the test app, no peer connected:

| Step | Time | Internal heap | PSRAM |
| --- | --- | --- | --- |
| `create` | under 10 ms | 6 KB | 9 KB |
| `start`, Classic audio (A2DP sink, AVRCP, HFP HF) | 50–120 ms | 60 KB | 40 KB |
| `start`, A2DP sink and PAN NAP without network interface | 50 ms | 62 KB | 53 KB |
| `esp_media_service_link()` of both received-audio streams | under 1 ms | under 1 KB | 20 KB |
| SBC media audio flowing, 44.1 kHz | | 8 KB | 73 KB |
| AAC media audio flowing, 44.1 kHz | | 8 KB | 121 KB |
| Call audio flowing, mSBC | | 8 KB | 11 KB |
| `esp_media_service_link()` of both sent-audio streams | under 1 ms | 17 KB | 52 KB |
| Sending media to an A2DP headset, AAC | | 0 | 100 KB |
| Sending media to an A2DP headset, SBC | | 0 | 27 KB |
| Sending call audio, mSBC | | 0 | 27 KB |
| `stop` | about 270 ms | returned | returned |

`create` includes the device table of `ESP_BT_SERVICE_MAX_DEVICES` entries, the event queue, the track managers of the two received-audio streams and, with the MCP tools, the event journal. The link adds the frame caches of the tracks. The audio rows add the decode task, which exists from the first frame of a stream until its track ended, with the decoder, the resampler and the buffer of `ESP_BT_SERVICE_AUDIO_BUFFER_MS`: 48 KB of the 73 KB are that buffer. The link of the sent-audio streams adds two tasks that exist while the source is linked, with the PCM kept for them: 38 KB of the 52 KB are the media buffer. The sending rows add the encoder of the stream, from its start to its end. The figures come from the test app with the package replaced by a fake, so they hold for any sink and any source.

## Points of Attention

- One instance per process: `esp_bt_audio` and `esp_bt_pan` are singletons
- Classic Bluetooth needs ESP32 or ESP32-S31; LE Audio needs ESP32-S31; LE discovery needs a host with extended scan reports
- `start` and `stop` block; longer while connected devices are disconnected
- Handlers run on the service event task: do not block and do not call lifecycle APIs from them
- Event payloads are snapshots; copy anything needed after the handler returns
- `esp_bt_service_destroy()` from the owner task only; on error retain the handle and retry
- A discovery holds the inquiry or scan lease of `esp_bt_hub`; another holder makes `esp_bt_service_start_discovery()` fail with `ESP_ERR_INVALID_STATE`
- Phonebook entries and call numbers are personal data: an application that stores them is responsible for them
- A PAN link counts against the `ESP_BT_PAN_MAX_LINKS` table of `esp_bt_pan`
- A sink that stops or unlinks aborts the track of its stream. Audio flows again with the next stream, or at once when the sink links the stream again: link after the sink stopped and before it starts again, as the example does. While a stream is active, the track is announced again by itself half a second after the sink refused a frame
- Resampling is the expensive step: on an ESP32-S31 at 320 MHz, 44.1 kHz stereo takes about 2.2 ms per 11.6 ms of audio at resampler quality 2 and about 0.9 ms at quality 1, in a debug build. A phone that sends 48 kHz needs none
- The source of `ESP_BT_SERVICE_AUDIO_STREAM_UL_VOICE` has to deliver 16 kHz mono and the source of `ESP_BT_SERVICE_AUDIO_STREAM_UL_MEDIA` 48 kHz stereo, 16 bit each; anything else is reported as `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR` and not sent
- The service aborts its PCM sources when it stops, and recovery depends on the source: restart `esp_audio_capture_service` (with the stream enabled and a sink linked) or call `esp_capture_service_enable_stream(..., true)` rather than only relinking, while custom sources such as the example's `audio_source` may recover on link
- Encoding is cheap for mSBC and SBC and not for AAC: on an ESP32-S31 at 320 MHz, in a debug build, an mSBC frame takes about 0.06 ms per 7.5 ms of audio and an SBC frame 0.12 ms per 2.7 ms, an AAC frame about 4.5 ms per 23 ms, plus the resampler when the codec has another sample rate: an A2DP headset that negotiates AAC at 44.1 kHz takes about 40 % of a core

## Technical Support

If you have any questions or need help, please raise an issue at [Espressif's ADF repository](https://github.com/espressif/esp-adf/issues). We will reply as soon as possible.
