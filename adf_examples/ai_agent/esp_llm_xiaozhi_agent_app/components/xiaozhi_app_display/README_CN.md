[English](./README.md)

# 小智屏幕

`xiaozhi_app_display` 负责本示例的 LCD 显示。`main/` 只调用线程安全的 `xiaozhi_app_display_*()` 接口，不直接操作 LVGL 或 `esp_lcd`。

## 结构

```
xiaozhi_app_display/
├── include/xiaozhi_app_display.h   唯一对外接口、配置与自定义后端 ops
└── src/
    ├── xiaozhi_display_priv.h      内部共享类型声明
    ├── xiaozhi_display.c           线程安全门面、custom_ops 分发、板级 LCD 辅助
    ├── xiaozhi_display_lvgl.c      内置带文字 LVGL 后端
    ├── xiaozhi_display_direct.c    内置纯图片 esp_lcd 直刷后端
    ├── xiaozhi_emotion_player.c    唯一 FreeRTOS 播放线程与默认表情表
    └── xiaozhi_emotion_codec.c     统一 EFC / MJPEG / JPEG / RGB565 解码器
```

- **带文字（`CONFIG_XIAOZHI_APP_DISPLAY_TEXT`）**：顶栏状态、底栏句子、中间表情。静态 `IMAGE` 与 `RGB565` 零拷贝上屏；动态 `EFC` / `MJPEG` / `JPEG` 在 `xz_emotion` 线程解码后通过双槽缓冲交由 LVGL 显示。
- **纯图片（`CONFIG_XIAOZHI_APP_DISPLAY_PICTURE`）**：不链接 LVGL，使用 16 行内部 DMA 条带缓冲直接通过 `esp_lcd_panel_draw_bitmap()` 刷屏，自动按板级 `frame_format` 处理 RGB565 字节序，切换更小尺寸表情时自动清理旧边。
- **无屏模式**：开发板没有配置 LCD 时记日志并返回 `ESP_OK`，后续 `set_*` 调用自动忽略。
- **自定义后端**：通过 `cfg.custom_ops` 注入自定义回调，可接入 OLED、墨水屏或自绘 UI，无需修改组件代码。

## 使用

默认界面（自动使用内置小智 21 项表情表）：

```c
ESP_ERROR_CHECK(xiaozhi_app_display_init(NULL));
xiaozhi_app_display_set_status("待命");
xiaozhi_app_display_set_emotion("neutral");
xiaozhi_app_display_set_message("");
```

自定义表情表或复用外部 LVGL 父对象：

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

接入自定义后端（例如 OLED 或自绘界面）：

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

卸载 SPIFFS 之前调用 `xiaozhi_app_display_deinit()`。

## 说明

- 所有 `xiaozhi_app_display_*()` 接口均为线程安全（内部互斥锁保护），不可在中断中调用。
- 动态表情在单一 `xz_emotion` 线程（核 0，优先级 5，8 KB 栈）中解码并按帧间隔节拍播放。
- 未知、NULL 或空表情名回退到表情表的第一项。
