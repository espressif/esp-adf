# ESP RTSP Service

- [![Component Registry](https://components.espressif.com/components/espressif/esp_rtsp_service/badge.svg)](https://components.espressif.com/components/espressif/esp_rtsp_service)
- [中文版](./README_CN.md)

RTSP service is a high-level wrapper over `esp_rtsp`: link it with capture, dummy, or playback services and avoid handling RTSP sessions and A/V frame plumbing directly.

It supports three roles:

- **Server** — accepts linked elementary frames and serves one remote RTSP client
- **Pusher (SINK)** — publishes linked audio/video to an RTSP server
- **Puller (SRC)** — plays an RTSP URL and provides received audio/video

## Features

- URL-based setup (`rtsp://`)
- UDP and TCP transport
- H264 or MJPEG video and AAC or G.711 audio, subject to peer support
- One service instance per role: SERVER, SRC (puller), or SINK (pusher)
- Media-service links instead of application-managed frame callbacks
- Thread resources overridable through `esp_service_scheduler`

## Data Flow

```mermaid
flowchart LR
    Capture["dummy / capture SRC"] -->|"link"| Push["RTSP SINK pusher"]
    Push --> URL["rtsp://host:port/path"]
    URL2["rtsp://host:port/path"] --> Pull["RTSP SRC puller"]
    Pull -->|"link"| Render["dummy / render SINK"]
    Capture2["dummy / capture SRC"] -->|"link"| Server["RTSP SERVER"]
    Server --> Client["ffplay / VLC"]
```

Short rules:

- SINK and SERVER consume elementary audio/video frames, not container bytes
- SRC produces elementary frames for a linked sink
- Start consuming sinks before producing sources; an RTSP SINK or SERVER is the exception when its source only creates tracks at runtime (for example an RTSP SRC after DESCRIBE): start it once the source has published its tracks
- SERVER currently serves one remote puller
- A client-push destination must support RTSP `ANNOUNCE`, `SETUP`, and `RECORD`

## Call Sequence

```mermaid
flowchart TD
    A[esp_rtsp_service_create role] --> B[setup / set_url / set_ip]
    B --> C[optional esp_media_service_link]
    C --> D[esp_service_start]
    D --> E[esp_service_stop]
    E --> F[unlink / media deinit / free on success]
```

## Typical Usage

### Pusher (SINK)

```c
esp_rtsp_service_cfg_t cfg = ESP_RTSP_SERVICE_CFG_DEFAULT(ESP_RTSP_SERVICE_ROLE_SINK);
esp_rtsp_service_t *rtsp = NULL;
ESP_ERROR_CHECK(esp_rtsp_service_create(&cfg, &rtsp));
esp_rtsp_service_setup_t setup = ESP_RTSP_SERVICE_SETUP_DEFAULT();
ESP_ERROR_CHECK(esp_rtsp_service_setup(rtsp, &setup));
ESP_ERROR_CHECK(esp_rtsp_service_set_url(rtsp, "rtsp://192.168.1.10:8554/live"));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(rtsp), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(rtsp)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(src)));
```

### Puller (SRC)

```c
esp_rtsp_service_cfg_t cfg = ESP_RTSP_SERVICE_CFG_DEFAULT(ESP_RTSP_SERVICE_ROLE_SRC);
esp_rtsp_service_t *rtsp = NULL;
ESP_ERROR_CHECK(esp_rtsp_service_create(&cfg, &rtsp));
esp_rtsp_service_setup_t setup = ESP_RTSP_SERVICE_SETUP_DEFAULT();
ESP_ERROR_CHECK(esp_rtsp_service_setup(rtsp, &setup));
ESP_ERROR_CHECK(esp_rtsp_service_set_url(rtsp, "rtsp://192.168.1.10:8554/live"));
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(rtsp), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(sink), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(sink)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(rtsp)));
```

### Server

```c
esp_rtsp_service_cfg_t cfg = ESP_RTSP_SERVICE_CFG_DEFAULT(ESP_RTSP_SERVICE_ROLE_SERVER);
esp_rtsp_service_t *rtsp = NULL;
ESP_ERROR_CHECK(esp_rtsp_service_create(&cfg, &rtsp));
ESP_ERROR_CHECK(esp_rtsp_service_set_url(rtsp, "rtsp://0.0.0.0:554/live"));
ESP_ERROR_CHECK(esp_rtsp_service_set_ip(rtsp, "192.168.1.10"));  /* optional */
ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(rtsp), ESP_MEDIA_DEFAULT_STREAM));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(rtsp)));
ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(src)));
```

Remote players use `rtsp://<device-ip>:554/live`.

## Setup and URL

Arduino and MicroPython enable `setup.live_h264` for pull sessions. C applications can opt in after `ESP_RTSP_SERVICE_SETUP_DEFAULT()`. The default is off. This receiver accepts IPv4 unicast H.264 with optional mono G.711 at 8 kHz (static payload type 0 or 8). URLs containing user information, explicit local IP addresses and unsupported SDP codecs use the existing client. Push and server behavior stays unchanged.

One task reads RTSP responses and interleaved RTP and RTCP over TCP. For UDP it drains both sockets for each track so control packets release their receive buffers. After fragment loss the receiver discards the partial frame and resumes at a complete IDR. Budget at least 6144 bytes of task stack, protocol buffers and one `vid_frame_size` assembly buffer. The task sends OPTIONS every 15 seconds. Connection and individual request timeouts are 4.5 seconds each.

For dual-track playback the language bindings reserve 64 KiB for audio over TCP and 32 KiB over UDP. Native C callers can set `audio_cache_size`. Queue writes wait up to 20 ms per attempt. The first failure logs the track, elapsed time and error code. The final warning lists discards, RTP sequence gaps and failed writes in video/audio order. Discards include damaged pictures and pictures skipped during recovery after playback starts. Predicted pictures skipped before the initial IDR are excluded. These counters cannot measure network packet loss or display frame rate.

`esp_rtsp_service_setup()` configures the server port, client transport, SRC track preferences, receive cache sizes, and RTP frame buffers (`aud_frame_size` / `vid_frame_size`). Leave those sizes at 0 to keep the defaults (4 KB audio, 64 KB video). SINK and SERVER derive enabled tracks and codecs from the linked provider when starting.

Call `esp_rtsp_service_set_url()` before starting. Use `esp_rtsp_service_set_ip()` for the address put in SDP / bind; it is not taken from the URL. If unset, SINK and SERVER pass `0.0.0.0` and SRC passes no address so the stack uses its own default. The conventional local-server URL is `rtsp://0.0.0.0:554/live`; port 554 is used when the setup port is zero. For SRC, the audio and video cache sizes, after 0 is replaced by the default, must sum to at most `INT32_MAX`.

## Scheduler

| Role | Thread name macro | Default name |
| --- | --- | --- |
| SINK | `ESP_RTSP_SERVICE_PUSH_TASK_NAME` | `rtsp_push` |
| SRC | `ESP_RTSP_SERVICE_SRC_TASK_NAME` | `rtsp_src` |
| SERVER | `ESP_RTSP_SERVICE_SERVER_TASK_NAME` | `rtsp_server` |

Match the create `name` and worker thread name in `esp_service_scheduler_set_cb()`. `stack_size` and `priority` are applied; `core_id` is ignored because the RTSP protocol stack has no core option.

## Configuration

Role switches are `ESP_RTSP_SERVICE_SRC_SUPPORT`, `ESP_RTSP_SERVICE_SINK_SUPPORT`, and `ESP_RTSP_SERVICE_SERVER_SUPPORT`.

## Events

Subscribe with `esp_service_event_subscribe()` on `ESP_SERVICE_BASE(rtsp)`. Native RTSP session states are published as `ESP_RTSP_SERVICE_EVENT_OPTIONS` through `ESP_RTSP_SERVICE_EVENT_TEARDOWN`; each carries `esp_rtsp_service_event_payload_t` with the service role and mapped state. A successful client push publishes `RECORD` even though the underlying protocol callback reports `PLAY`.

Base lifecycle transitions continue to use `ESP_SERVICE_EVENT_STATE_CHANGED`.

## Points of Attention

- `setup`, `set_url`, and `set_ip` require the service to be stopped; they are also accepted in `ERROR` after a failed start, and `esp_service_stop()` returns it to `INITIALIZED` before the next start
- Pause/resume are not implemented: `esp_service_pause()` only changes the base state while the RTSP session keeps streaming; use stop/start instead
- `esp_media_service_link()` and `esp_media_service_unlink()` on an RTSP service return `ESP_ERR_INVALID_STATE` while that RTSP service is running; stop it first
- SINK and SERVER read the linked provider's tracks once at start: `esp_service_start()` returns `ESP_ERR_INVALID_STATE` when no provider is linked or it has no tracks yet, and `ESP_ERR_NOT_SUPPORTED` when no track is AAC, G.711, H.264, or MJPEG
- Stop producers before their consuming service during teardown
- Call `esp_media_service_deinit()` from the owner task and free only after `ESP_OK`. On failure retain the handle for cleanup retry. Stop external/MCP callers and unlink media endpoints first. Do not deinitialize from callbacks.

## Example

See [`examples/rtsp_service`](./examples/rtsp_service/README.md) for pusher, puller, server, console, Wi-Fi reconnect, and MCP UART walkthroughs.

## MCP Tools

When `CONFIG_ESP_RTSP_SERVICE_MCP_ENABLE=y` (depends on `CONFIG_ESP_MCP_ENABLE`):

- Setup/control tools cover `setup`, `set_url`, `set_ip`, `start`, and `stop`
- Register with `esp_rtsp_service_mcp_schema_get()` and `esp_rtsp_service_tool_invoke()`
- Media link/unlink remains in `esp_media_service` MCP; frames never go over MCP

See the example MCP Operation Guide for UART verification.

## Technical Support

- Technical support: [esp32.com](https://esp32.com/viewforum.php?f=20) forum
- Issue reports and feature requests: [GitHub issue](https://github.com/espressif/esp-adf/issues)
