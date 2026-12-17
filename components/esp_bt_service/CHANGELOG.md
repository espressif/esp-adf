# Changelog

## v1.0.0-beta2

### Bug Fixes

- Hold fake stream reads during A2DP preemption tests to avoid cross-core races

### Changes

- Add ESP32-S31 BT examples, update `bt_audio_source` default media path to `/sdcard/test.mp3`, and align example docs

## v1.0.0-beta1

### Features

- Initial version of `esp_bt_service`
  - One service with a core and one module per Bluetooth component
  - Lifecycle on `esp_service`: start brings up the Bluetooth host and the selected modules, stop reverses only what start did
  - Service-owned or application-owned `esp_bt_hub`
  - Failed starts are rolled back, failed stops keep the instance alive for a retried stop
  - Audio module wrapping `esp_bt_audio`: events for Classic profile state, LE peer state and stream start/stop
  - Device discovery over Classic inquiry and LE scan with a device table; `DEVICE_FOUND` and `DISCOVERY_STOPPED` events
  - Peer connect and disconnect events that follow the links of a device
  - Audio control: Classic and LE connect and disconnect by address, Unicast and Broadcast streaming, playback, track metadata, volume, MICP mute, calls and phonebook, with matching events
  - Runtime visibility and a media role reported to `esp_media_service`
  - Optional MCP tools behind `ESP_BT_SERVICE_MCP_ENABLE` (including LE Audio and PAN tools when enabled), with an event journal for `get_events`; the dial tool behind `ESP_BT_SERVICE_MCP_DIAL_ENABLE`
  - Examples `examples/bt_audio_sink`, `examples/bt_audio_source` and `examples/bt_pan`
  - PAN module wrapping `esp_bt_pan` behind `ESP_BT_SERVICE_PAN_SUPPORT`: lifecycle, link, congestion and dropped-packet events, connect and disconnect by address
  - Scheduler support for the event task
  - Received audio as PCM media streams: `DL_MEDIA` and `DL_VOICE` decode A2DP SBC and AAC, HFP mSBC and LE Audio LC3 (including paired Front Left/Right dual-mono streams), resample to 48 kHz stereo and 16 kHz mono, and link to a sink such as `esp_player_service`; `ESP_BT_SERVICE_AUDIO_BUFFER_MS` sets the decoded audio kept for a sink, `ESP_BT_SERVICE_RESAMPLE_QUALITY` the quality of the resampler, and the downlink task is known to the scheduler as `ESP_BT_SERVICE_SCHED_TASK_DOWNLINK`
  - Audio to send as PCM media streams: `UL_VOICE` and `UL_MEDIA` take PCM from a source such as `esp_audio_capture_service` and encode it with the codec negotiated for a call (mSBC or LC3), an A2DP headset (SBC, AAC), or LE Unicast/Broadcast (LC3, including paired Front Left/Right dual-mono split); `esp_bt_service_audio_media_start()` and `_media_stop()` control A2DP media; `ESP_BT_SERVICE_EVENT_AUDIO_STREAM_ERROR` reports what keeps a stream from being sent; the uplink tasks are known to the scheduler as `ESP_BT_SERVICE_SCHED_TASK_UPLINK_VOICE` and `ESP_BT_SERVICE_SCHED_TASK_UPLINK_MEDIA`
