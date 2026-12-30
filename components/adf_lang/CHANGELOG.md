# Changelog

## v1.0.0-beta1

### Features

- Initial version of `adf_lang` providing C (`adf_lang.h`), Arduino (`ESPADF.h`, `AdfLang.h`), and MicroPython (`adf`) APIs over ESP-ADF media, network, AI, and platform services
- Board device lease management, non-blocking event inbox (`adf_lang_event_poll`), and tracked asynchronous operations (`adf_lang_op_id_t`)
- Audio and video playback, playlist navigation, PCM/frame feeding, and Bluetooth A2DP sink (`adf_lang_player_*`)
- Microphone and camera capture, WAV/MP4 file recording, WakeNet/VAD events, and Live Photo support (`adf_lang_capture_*`, `adf_lang_camera_preview`)
- Zero-copy media linking across RTSP, RTMP, SIP, capture, and player endpoints (`adf_lang_media_link`)
- Wi-Fi profile management and browser SoftAP provisioning (`adf_lang_wifi_*`), button events (`adf_lang_button_*`), dual-slot OTA updates (`adf_lang_ota_*`), and LLM voice/vision sessions for Tongyi, Xiaozhi, and Coze (`adf_lang_agent_*`)
