[中文](./README_CN.md)

# Xiaozhi display

`xiaozhi_app_display` owns the LCD for this example. `main/` only calls the thread-safe `xiaozhi_app_display_*()` facade and never operates LVGL or `esp_lcd` directly.

## Architecture

```
xiaozhi_app_display/
├── include/xiaozhi_app_display.h   Public API, config, and custom backend ops
└── src/
    ├── xiaozhi_display_priv.h      Shared internal types
    ├── xiaozhi_display.c           Thread-safe facade, custom_ops dispatch, board LCD helper
    ├── xiaozhi_display_lvgl.c      Built-in LVGL screen (with-text mode)
    ├── xiaozhi_display_direct.c    Built-in direct esp_lcd screen (picture-only mode)
    ├── xiaozhi_emotion_player.c    Single FreeRTOS animation worker & built-in emotion table
    └── xiaozhi_emotion_codec.c     Unified EFC / MJPEG / JPEG / RGB565 decoder
```

- **With text (`CONFIG_XIAOZHI_APP_DISPLAY_TEXT`)**: Status at the top, sentence at the bottom, animated face in the center on LVGL. Static `IMAGE` and `RGB565` entries are rendered zero-copy; dynamic `EFC` / `MJPEG` / `JPEG` assets decode on the `xz_emotion` worker and publish via a lock-protected double slot.
- **Picture only (`CONFIG_XIAOZHI_APP_DISPLAY_PICTURE`)**: Draws RGB565 directly to `esp_lcd` using a 16-line internal DMA strip buffer with automatic RGB565 byte-order adaptation (`frame_format`). LVGL is not linked.
- **Headless**: A board without an LCD logs a warning and returns `ESP_OK`; subsequent `set_*` calls become no-ops.
- **Custom backend**: Provide `cfg.custom_ops` to plug in an OLED, e-paper, or custom UI without modifying this component.

## Usage

Default screen (uses the built-in 21-entry Xiaozhi emotion table):

```c
ESP_ERROR_CHECK(xiaozhi_app_display_init(NULL));
xiaozhi_app_display_set_status("待命");
xiaozhi_app_display_set_emotion("neutral");
xiaozhi_app_display_set_message("");
```

Custom emotion table or external LVGL parent:

```c
static const xiaozhi_app_display_emotion_t emotions[] = {
    {"happy", XIAOZHI_APP_DISPLAY_EMOTION_EFC, "/spiffs/happy.efc", "🙂"},
    {"loop",  XIAOZHI_APP_DISPLAY_EMOTION_MJPEG, "/spiffs/happy.mjpeg", "🙂"},
    {"still", XIAOZHI_APP_DISPLAY_EMOTION_JPEG, "/spiffs/happy.jpg", "🙂"},
    {"raw",   XIAOZHI_APP_DISPLAY_EMOTION_RGB565, &my_happy_rgb565, "🙂"},
};

xiaozhi_app_display_cfg_t cfg = XIAOZHI_APP_DISPLAY_CFG_DEFAULT();
cfg.emotions = emotions;
cfg.emotion_count = sizeof(emotions) / sizeof(emotions[0]);
ESP_ERROR_CHECK(xiaozhi_app_display_init(&cfg));
```

Custom backend (e.g., OLED or custom UI):

```c
static const xiaozhi_app_display_ops_t my_ops = {
    .set_status = my_set_status,
    .set_emotion = my_set_emotion,
    .set_message = my_set_message,
    .deinit = my_deinit,
};
xiaozhi_app_display_cfg_t cfg = XIAOZHI_APP_DISPLAY_CFG_DEFAULT();
cfg.custom_ops = &my_ops;
cfg.custom_ctx = my_ctx;
ESP_ERROR_CHECK(xiaozhi_app_display_init(&cfg));
```

Call `xiaozhi_app_display_deinit()` before unmounting SPIFFS.

## Notes

- All `xiaozhi_app_display_*()` APIs are thread-safe (protected by an internal mutex) and not ISR-safe.
- Dynamic decoding runs on `xz_emotion` (FreeRTOS task, core 0, priority 5, 8 KB stack) with frame-interval compensation.
- Unknown, NULL, or empty emotion names fall back to the first entry in the emotion table.
