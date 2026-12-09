# ESP BT Service Agent Guide

Use this when implementing or reviewing `esp_bt_service`. Read `../esp_service/agent.md` style guides and `../esp_sip_service/src/esp_sip_service.c` first: this service follows the same lifecycle and media-service pattern.

## What It Is

`esp_bt_service` is one service with a small core and one module per Bluetooth component: audio wraps `esp_bt_audio`, PAN wraps `esp_bt_pan`. The core owns the hub, the hub client, the Classic scan mode, device discovery with the device table, and the event task; each module owns its component's lifecycle, control and events. The application selects modules through one setup API.

Core files:

- `include/esp_bt_service.h` — handle, create configuration, the one event enum, device information
- `include/esp_bt_service_ops.h` — setup of all modules, status query, discovery, visibility, device table
- `include/esp_bt_service_audio.h`, `include/esp_bt_service_pan.h` — module payloads and control APIs
- `include/esp_bt_service_mcp.h` — MCP tool descriptions and invocation, with `ESP_BT_SERVICE_MCP_ENABLE`
- `include/esp_bt_service_scheduler.h` — names of the event task and of the tasks of the two data paths
- `private_inc/esp_bt_service_priv.h` — object layout, module interface `bt_service_module_ops_t`, event queue item, hub backend vtable, discovery state
- `src/esp_bt_service.c` — create/destroy, lifecycle ops, the module table, the media role, the media ops that find the module of a stream
- `src/esp_bt_service_host.c` — hub ownership, hub client, Classic visibility
- `src/esp_bt_service_discovery.c` — inquiry and scan leases, device table, peer tracking, discovery timers
- `src/esp_bt_service_event.c` — event queue, the event task, the flush barrier and `bt_service_task_start()`
- `src/esp_bt_service_addr.c` — address text helpers shared by the modules
- `src/mcp/` — tool handler and the embedded tool descriptions

Module files, each with its own private header and backend vtable:

- `src/audio/` — audio module: lifecycle, the downlink of received audio (`esp_bt_service_downlink.c`), the uplink of audio to send (`esp_bt_service_uplink.c`), the PCM ring both use (`esp_bt_service_ring.c`), control calls, event snapshots
- `src/pan/` — PAN module, built only with `ESP_BT_SERVICE_PAN_SUPPORT`

## Adding a Module

1. Take the next free value in `bt_service_module_id_t` and the matching `1UL << id` bit in the public `esp_bt_service_module_t`.
2. Write the module: state struct in `private_inc/<module>/`, a `bt_service_module_ops_t` with the hooks it needs, a backend vtable for the calls into its component, and a test setter for a fake backend.
3. Add the module to `s_modules[]` in `src/esp_bt_service.c` behind its Kconfig option, and extend `esp_bt_service_setup_t`.
4. Queue events with `bt_service_post()` from the component callback and publish them from `dispatch`; add the names to `event_to_name`.
5. Take the next free identifiers in `esp_bt_service_event_t`; identifiers are never reused and do not depend on Kconfig.

The core includes no module header outside the setup struct; modules never include each other. Never call a component's API from the core, and never call `esp_bt_audio_*` or `esp_bt_pan_*` from a module outside its backend.

## Lifecycle Order

start, in order: event task, hub bring-up, modules in table order (audio, PAN), hub client and Classic visibility, module visibility, GAP subscriptions.
stop, in order: modules in reverse order (PAN, audio), discovery leases, GAP subscriptions, hub client, hub stop, hub deinit, event task.

Per module, `is_up` decides what stop repeats. A module whose init fails deinitializes itself at once when its component may hold resources, and stays up when even that fails. A failed stop returns early and leaves the module up, so the next stop retries exactly that module and the core leaves the hub alone.

Flags `hub_inited_here` and `hub_started_here` decide what the hub teardown repeats.

## Discovery

- One lease per technology: a Classic inquiry lease from `esp_bt_hub_classic_discovery_start()` and the LE scan lease from `esp_bt_hub_le_external_scan_acquire()`. Both block the hub client from closing, so stop releases them before the hub teardown and a failed release fails the stop.
- `discovering` in the object is the only record of what runs. It is set when a lease is taken and cleared exactly once, by whoever ends that technology: the timer, the stack's inquiry-complete event, an explicit stop or the teardown. Every path is idempotent through this bit, because the host also reports the end of a cancelled inquiry.
- The end of a technology is signalled to the event task with `bt_service_core_signal()`: the bit in `core_signals` is set before the message is queued, and the event task drains the bits after every message, so a signal lost to a full queue is still handled.
- Classic GAP reports belong to the service only while its own inquiry runs; the hub delivers the reports of every client's inquiry to every subscriber.
- The native GAP events are decoded in the backend (`classic_gap_result`, `adv_report_parse` with the event number). The core sees no Bluedroid or NimBLE type and the same tests run on every host.
- A connection request stops a running discovery of that technology first.

## Device Table

- The table lives in the object and is guarded by `lock`; only the event task writes it, `get_devices` and `get_status` read it under the lock.
- `DEVICE_FOUND` is published when an entry has a name and was not yet announced with that technology in the running discovery. The announce bits are cleared per technology when a discovery starts.
- A full table reuses the entry without a name and without a connection that was seen longest ago, then any idle entry; a connected peer is never dropped.
- The table is cleared when the event task starts, so a restarted service begins empty.
- Peer links are tracked per Classic role; the peer is connected while any role is up.

## Audio Control and Events

- `src/audio/esp_bt_service_ctrl.c` holds the public control calls: argument checks, the running check, then one backend call. A Classic connect iterates the roles and stops at the first that fails.
- The package callback (`esp_bt_service_audio_event.c`) turns every event into the public payload at once, including the strings, and queues that; the event task publishes the queued bytes as they are. Events with pointers are copied there because the package data is gone when the callback returns.
- Phonebook entries carry personal data: they are events only, never kept for MCP, and a call number is cut to its last digits in the MCP journal.
- The AVRCP roles must be selected with A2DP, otherwise `esp_bt_audio` enables A2DP without remote control; start logs a warning then.

## Received Audio

- `src/audio/esp_bt_service_downlink.c` owns one downlink per source stream, `DL_MEDIA` and `DL_VOICE`, each with its own track manager. The managers are created in the init of the audio module, so a sink can link before the service starts; the track is announced at the link or at the first stream.
- Stream handles in package events are borrowed. The package callback retains the stream on `STARTED` with `esp_bt_audio_stream_retain()` and queues its snapshot; `STOPPED` and `RELEASED` carry the handle only. The event task hands the snapshot of a SINK stream to `bt_service_downlink_stream_started()` and any other to `bt_service_uplink_stream_started()`, which start a `bt_dl` task on demand. The downlink task gives the handle back when it reads the `is_done` packet, 300 ms of wall-clock time after the last packet of a `STOPPED` stream that never queued `is_done`, when a newer stream replaces it or preempts an unpaired slot, or at stop. A stream that arrives while stopping is released at once.
- The task decodes with `esp_audio_codec` (SBC, AAC and LC3), resamples with `esp_ae_rate_cvt` when the rate differs (complexity `ESP_BT_SERVICE_RESAMPLE_QUALITY`; the perf type made no difference to the CPU time on the ESP32-S31), duplicates a mono stream to stereo for media, merges a paired dual-mono LE Audio stream into stereo `DL_MEDIA` and keeps the result in a ring of `ESP_BT_SERVICE_AUDIO_BUFFER_MS`. It sends one frame of 10 ms per 10 ms; what fell behind is sent two frames at a time. The preroll is 100 ms for media and 60 ms for call audio; after an underrun it waits for that again behind silence.
- `DL_MEDIA` keeps both slots only when they share one LE Audio profile, both are mono, slot 0 is strictly Front Left and slot 1 is strictly Front Right. Any other new stream takes its own slot and the opposite slot is released at once, so A2DP is never mixed with a single Front Right LE stream. `STOPPED` without `is_done` is timed per slot from that slot's last packet (`END_WAIT_MS`, 300 ms). Packets on the other slot do not extend the wait.
- A stream that ends starts the hold: the ring is drained, silence follows until 1.5 s for media and 300 ms for call audio have passed, then one frame carries `ESP_MEDIA_FRAME_FLAG_EOS`. A stream that starts inside the hold goes on with the same ring and track, so the tail of the previous stream is kept. The decoder and the resampler are reset instead of reopened when the next stream has the same codec settings, because `esp_ae_rate_cvt_open()` takes about 70 ms.
- `write_frame()` counts a full cache of the sink as a dropped frame. Any other failure means the sink aborted the track: `aborted` is set, frames are discarded, and `reannounce_track()` resets and adds the track again half a second later, since a sink that stopped may come back without a new link.
- `bt_service_downlink_get_provider()` clears the abort of the manager first: a sink aborts the manager when it stops or unlinks and does not tell the source. `set_request` applies the cache request of the sink and announces the track again. `esp_media_service_link()` calls `set_request` only when the sink implements `get_request`; `esp_player_service` does not, so everything a link needs happens in `get_provider`.
- `audio_stop` runs `bt_service_downlink_stop()` (tasks joined, handles released, track aborted so the sink gets `TRACKS_ABORT`, abort cleared again) and then `bt_service_event_flush()` before the package is deinitialized: a stream event still in the queue carries a handle that the deinitialized package cannot release. A flush that times out fails the stop with `ESP_ERR_TIMEOUT` and leaves the package up for a retried stop.
- LC3 of LE Audio is decoded via `s_lc3`. Dual-mono CIS/BIS streams are merged in `downlink_task` only for the Front Left / Front Right pair above.

## Audio to Send

- `src/audio/esp_bt_service_uplink.c` owns one uplink per sink stream, `UL_VOICE` and `UL_MEDIA`, each with a task that exists while a source is linked and the audio module runs. `bt_service_uplink_set_provider()` and `bt_service_uplink_start()` create it. It reads the source in every state, also while no stream is active, because a capture source blocks its pipeline when nobody reads.
- `set_provider` with the provider that is linked again only wakes the task: sources that clear abort in `get_provider` recover on relink, whereas `esp_audio_capture_service` clears abort when its service starts again (with the stream enabled and a sink linked) or when `esp_capture_service_enable_stream(..., true)` succeeds. Another provider or NULL stops the task, and the provider the task read is aborted before the task exits, as every sink of the framework does. `bt_service_uplink_stop()` aborts and joins for the service stop. `get_request` asks for no global cache.
- A started stream goes to `pending` and the task takes it under the uplink mutex. A stream that is active when the task exits because its source was unlinked or replaced goes back to `pending`, so the task of the next link feeds it.
- The task checks the track of the source before it feeds: PCM, 16 bit and the rate and channels of the stream. Anything else is `AUDIO_STREAM_ERROR` with `FORMAT` and nothing is sent. The encoder comes from `codec_cfg` of the stream: `esp_sbc_enc_config_t` for SBC and mSBC, with a `bits_per_sample` of 0 from the package set to 16, `esp_aac_enc_config_t`, or `esp_lc3_enc_config_t`; another codec is `ENCODE`. The encoder is reset instead of reopened when the next stream has the same settings.
- PCM path: frames of the source go into the ring in the format of the stream, 120 ms for call audio and 200 ms for media with the oldest dropped in chunks of 20 ms; `convert_slots()` moves chunks to the format of each feeding slot in lockstep, splitting stereo into Left/Right only when both feeding `UL_MEDIA` slots are the same Front Left / Front Right LE mono pair, or averaging two channels to one when a single mono stream runs, and running `esp_ae_rate_cvt` when the rate differs; `feed_frame()` encodes from `ready` straight into the packet of `stream_acquire_write()` and hands it to `stream_release_write()`. Audio that is not converted leaves the ring in whole samples, so a frame never starts in the middle of a sample.
- `UL_MEDIA` uses the same two-slot rule as `DL_MEDIA`. `UL_VOICE` still runs two mono LE Audio streams of one profile together, including streams that carry no audio location. A new uplink stream that does not pair with the other slot drops that slot at once.
- Pacing: Classic HFP call audio follows the link via `bt_service_uplink_pulse()` from `downlink_task`. LE Audio streams (media and conversational) and A2DP media use `esp_bt_audio` TX pacing inside `release_write()`. Pulses and control wakes are two semaphores, so a control wake never counts as a packet. A stream start keeps the last 40 ms of the ring and clears the pulses; a pulse without a frame leaves the packet unsent.
- Failures: `acquire_write` or `release_write` refusing is `SEND`, and the stream is tried again every 200 ms; an encoder error is `ENCODE` and is not tried again until the stream ends; a source that stops, reported through `TRACKS_ABORT` or `TRACK_REMOVED` or by acquire returning `ESP_ERR_INVALID_STATE`, stops the feeding with `NO_SOURCE` and is tried again every 200 ms or at once when woken. A cause is published only when it changes for the stream. The handle stays until the stream ends.
- Both data paths use `bt_service_ring_t` of `esp_bt_service_ring.c`. `bt_service_ring_reserve()` and `bt_service_ring_commit()` let the downlink write its upmix in place.

## MCP Tools

- The descriptions are three embedded JSON files: the main list, the dial tool and the PAN tools. CMake embeds a fragment only when its Kconfig option is on, and `esp_bt_service_mcp_schema_get()` joins them into one array per service instance.
- `esp_bt_service_tool_invoke()` parses the arguments once, finds the tool in `s_tools[]`, calls it, and writes one JSON object: `{"ok":true,...}` for data, or `operation`, `ok`, `error` and `error_name` when the call only reports its outcome. A failure is returned as its `esp_err_t` as well.
- The event journal is attached in create and released in deinit; without memory for it the tools still work and `get_events` reports nothing.
- Lists that may not fit (`get_devices`, `get_events`) are written straight into the result buffer and report `truncated` or `remaining`.

## Invariants

- One instance per process: the components are singletons. The instance pointer is claimed in create and released in the deinit hook.
- `ESP_BT_SERVICE_HOST_OWNED` touches the hub only as far as it went itself: a hub the application initialized is started but not deinitialized, a running hub is used as is.
- `ESP_BT_SERVICE_HOST_EXTERNAL` never calls hub init, start, stop or deinit; start requires the hub to be running.
- A module with nothing selected in the setup is not started at all.
- Component callbacks run on Bluetooth stack tasks. They copy what the event needs into `bt_service_msg_t` and queue it. No blocking, no publishing, no API calls beyond the snapshot getter.
- Events are published from the event task, with a heap copy released through the Event Hub.
- The event queue is finite. A full queue drops the event and counts it in `dropped_events`.
- The Classic scan mode is voted through the core's hub client, only when a module reports `uses_classic`; LE advertising belongs to the audio module.
- PAN in `ESP_BT_PAN_STATE_FAULT` after a failed init is deinitialized before the hub can stop.
- `apply_setup` is rejected while a lifecycle operation is active; `starting` covers the window in which the base state is still INITIALIZED.
- The media role follows the selected audio roles. `DL_MEDIA` and `DL_VOICE` have a provider and `UL_VOICE` and `UL_MEDIA` take one; any other stream id is refused with `ESP_ERR_NOT_SUPPORTED`.
- A source is never read after it was unlinked, and never aborted after it was unlinked: `stop_task()` aborts it before it joins the task that reads it.
- The event task never waits for the downlink: it hands a snapshot to it under the mutex of the downlink and returns. The downlink task never publishes events.

## Build Notes

- Requirements in `CMakeLists.txt` cannot depend on Kconfig: the build expands them before the configuration exists. Module dependencies go into `idf_component.yml`.
- `ESP_BT_SERVICE_PAN_SUPPORT` depends on `BT_PAN_ENABLED`.
- The test app links `main` with `WHOLE_ARCHIVE`; test cases register through constructors and unreferenced object files would be dropped.
- User-facing docs assume `esp_bt_audio`, `esp_bt_pan` and the other dependencies are published. Do not document `EXTRA_COMPONENT_DIRS`, a missing registry component, or release order there. Release order is decided outside these docs.
- While this tree is ahead of the registry, `idf_component.yml` pins in-tree components with `override_path`. An application that takes this component through `override_path` also has to pin `esp_bt_hub` to this repository, otherwise the component manager adds the registry copy that `esp_bt_audio` depends on and the build refuses the two. The examples do this in their manifests, not in the READMEs. `esp_bt_pan` is pinned here to `../esp_bt_pan`; do not add another path for it.
- The test app lists this component in `EXTRA_COMPONENT_DIRS` and pins the same directory with `override_path`. It must not pin `esp_bt_hub` or `esp_bt_pan` again: a name declared from two different root paths is an error.
- On an IDF that still lists esp32s31 as a preview target, `idf.py set-target esp32s31` needs `--preview`. Do not put that in the READMEs.
- `espressif/esp_audio_effects` is a private dependency for the resampler and `espressif/esp_audio_codec` for the encoders; the decoders come with `esp_bt_audio` through `esp_audio_codec`.
- An encoder of `esp_audio_codec` writes into a buffer of the size its `get_frame_size()` reports: 57 bytes for mSBC, 1736 bytes for AAC although its frames are about 370 bytes. Always ask `stream_acquire_write()` for `out_size`.
- The test source of the uplink tests, `ut_pcm_source.c`, is a relink-recoverable test double: it clears `aborted` in `get_provider()`, so a stream a sink aborted delivers nothing until a link asks for its provider again (unlike `esp_audio_capture_service`, which recovers on service start or `esp_capture_service_enable_stream(..., true)`). `ut_tone.c` holds the tone encoders both data paths test with.
- The test app ships `partitions.csv` with a 3 MB app partition: with the decoders linked, the app no longer fits the default 1.5 MB.
- The test app is not in CI: CI has unit test jobs for esp32s3 and esp32p4 only, and it is not known which boards the runners have. Run the suite on a local board as described in `test_apps/README.md`; esp32 and esp32s31 are the targets with Classic Bluetooth.

## Review Checklist

- New component calls go through the module's backend and have a fake in the tests
- Start and stop keep the order above
- A failed step returns early with its flag still set
- No blocking or publishing in a component callback
- New events take the next free identifier and are listed in the module's `event_to_name`
- Payloads are fixed-size snapshots; addresses are written with `bt_service_addr_to_str()`
- A new tool is in the JSON list, in `s_tools[]`, and covered in `test_bt_service_mcp.c`
- A new event says whether the MCP journal keeps it
- A new codec is an entry of the decoder table with the size of its decoder configuration and has a case in `test_bt_service_downlink.c`; an encoder goes into the encoder table of the uplink with a case in `test_bt_service_uplink.c`
- A stream handle is released before `esp_bt_audio_deinit()`: stop goes through `bt_service_downlink_stop()`, `bt_service_uplink_stop()` and then the flush barrier
