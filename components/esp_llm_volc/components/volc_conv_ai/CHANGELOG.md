# Changelog

This directory vendors the Volcengine `volc_conv_ai` C SDK (upstream base `v1.0.0`) inside `components/esp_llm_volc`.
The list below tracks Espressif-maintained patches applied on top of upstream so future SDK upgrades can reconcile them cleanly.

## v1.0.0-esp1 (local patches for `esp_llm_volc` `1.0.0-beta1`)

### Memory Safety & Stability

- `third_party/mbedtls_port/volc_mbedtls_compat.c`: Change `mbedtls_entropy_init()`/`mbedtls_entropy_free()` to no-ops because prebuilt `libVolcEngineRTCLite.a` allocates 420 bytes (`0x1a4`) for `mbedtls_entropy_context`, avoiding a 92-byte heap buffer overflow on ESP-IDF 6 (`mbedtls` 4.x).
- `third_party/webclient/src/webclient.c`, `inc/webclient.h`: Fix 16-byte stack buffer overflow in chunked response parsing (`sizeof(line) - 1`), add `\0` bound check in HTTP status-line parsing, cap un-sized HTTP response buffers at `WEBCLIENT_RESPONSE_MAX_SZ` (16 KB) with exact boundary handling, and return `-WEBCLIENT_NOMEM` on `realloc` failure.
- `src/transports/high_quality/src/volc_rtc.c`:
  - Bound `byte_rtc_fini()` confirmation wait to 5 s in `volc_rtc_destroy()`, check `byte_rtc_create()`/`byte_rtc_init()`/`byte_rtc_fini()` return values, and detach user callbacks under `cb_mutex` before teardown.
  - Validate 8-byte CONV header and big-endian payload length before `cJSON_ParseWithLength()` to prevent out-of-bounds reads on non-NUL-terminated signalling messages.
  - Fix per-session heap leaks (`p_appid`, `p_user_id`, `room_info`, `cJSON_Delete` on `ErrorInfo.Reason`, and `cJSON_free` of printed JSON in `volc_rtc_send_text_to_agent()`), and guard `p_remote_user_id` with `remote_user_mutex`.
  - Reject unsupported audio codecs in `__volc_to_rtc_audio_codec()` instead of silently falling back to OPUS, propagate RTC send errors, map `on_room_error` to `VOLC_MSG_DISCONNECTED`, randomize `task_id`, and downgrade offline per-packet logs to `LOGD`.
- `src/volc_conv_ai.c`: Free `rtc_app_id` in `_iot_info_free()`, destroy allocated transport handles by non-NULL check in `volc_destroy()`, return error codes on JSON/transport create failures, keep prior state on `volc_start()` failure, split `ENABLE_RTC_MODE`/`ENABLE_WS_MODE` preprocessor guards, fix `VOLC_MSG_USER_JOINED` fallthrough, map `USER_OFFLINE`/`TOKEN_EXPIRED`, check `info_ptr` in send APIs, and propagate `volc_send_video_data()` return values.
- `src/base/volc_device_manager.c`: Fix cJSON tree leaks (`cJSON_Delete`), `params_config` and nested object leaks in `volc_get_rtc_config()`, NULL checks on OOM, and fail `volc_device_register()` when AES decryption fails.
- `src/util/volc_auth.c`, `volc_base64.c`, `volc_base64.h`: Validate secret length before AES key/IV copy, check allocation and AES/Base64 return values, and guard against negative/zero decoded lengths.
- `osal/src/espressif/volc_osal.c`, `osal/inc/volc_osal.h`: Check NULL `param` and free handle on task creation failure in `volc_osal_thread_create()`, respect `bind_cpu` bounds, fix `volc_osal_thread_detach()` for FreeRTOS tasks, guard mutex lock/unlock on NULL, select PSRAM caps at compile time via `CONFIG_SPIRAM`, and provide shared `volc_osal_secure_zero()`/`volc_osal_secret_free()` helpers.

### Security & TLS

- `src/util/volc_log.h`, `volc_http.c`, `volc_device_manager.c`, `volc_rtc.c`, `volc_auth.c`: Fix `VOLC_LOG_LEVEL_NONE` enum/macro logic, allow compile-time `VOLC_LOG_LEVEL_DEFAULT` override, stop logging tokens/signatures/secrets/raw responses, replace timestamp nonce with `volc_osal_fill_random()`, and zero sensitive credential buffers before freeing.
- `third_party/mbedtls_port/tls_client.c`, `tls_certificate.c`, `volc_rtc_mbedtls_idf6.c`: Add `CONFIG_ESP_LLM_VOLC_TLS_USE_CRT_BUNDLE` support (`esp_crt_bundle_attach`), pass `mbedtls_net_recv_timeout` to `mbedtls_ssl_set_bio()`, and retry reads on TLS 1.3 `MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET`.
