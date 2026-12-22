/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "esp_log.h"

#include "tongyi_vision.h"

#if CONFIG_TONGYI_APP_MODE_VISION
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_board_manager_includes.h"
#include "esp_capture_service.h"
#include "esp_check.h"
#include "esp_gmf_oal_thread.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_player_service.h"
#include "esp_video_capture_service_setup.h"
#include "esp_video_dec_default.h"
#include "esp_video_enc_default.h"
#include "esp_video_player_service_setup.h"

#define TONGYI_JPEG_STREAM            ESP_MEDIA_DEFAULT_STREAM
#define TONGYI_PREVIEW_STREAM         ((esp_media_stream_id_t)1)
#define TONGYI_CAM_W                  ((uint16_t)(CONFIG_TONGYI_VISION_CAMERA_WIDTH & ~1))
#define TONGYI_CAM_H                  ((uint16_t)(CONFIG_TONGYI_VISION_CAMERA_HEIGHT & ~1))
#define TONGYI_PREVIEW_FPS            ((uint8_t)CONFIG_TONGYI_VISION_CAMERA_FPS)
#define TONGYI_PREVIEW_STACK          (16 * 1024)
#define TONGYI_PREVIEW_PRIO           (7)
#define TONGYI_PREVIEW_STACK_IN_EXT   (true)
#define TONGYI_PREVIEW_CORE_ID        (0)
#define TONGYI_PREVIEW_JOIN_MS        (1000)
#define TONGYI_CAPTURE_WAIT_MS        (1000)
#define TONGYI_V4L2_FB_NUM            (4)

#define VISION_EVENT_TASK_DONE        (1U << 0)
#define VISION_EVENT_JPEG_READY       (1U << 1)

static const char *TAG = "TONGYI_VISION";

enum {
    VISION_HW_LCD       = 1U << 0,
    VISION_HW_BACKLIGHT = 1U << 1,
    VISION_HW_CAMERA    = 1U << 2,
    VISION_HW_VENC      = 1U << 3,
    VISION_HW_VDEC      = 1U << 4,
};

struct tongyi_vision {
    esp_capture_service_t            *video_capture;    /*!< Dual-stream camera capture (JPEG + RGB565) */
    esp_player_service_t             *video_player;     /*!< Owns the LCD render */
    esp_video_render_stream_handle_t  preview_stream;   /*!< RGB565 render stream */
    esp_gmf_oal_thread_t              preview_task;     /*!< Single consumer for JPEG cache + LCD preview */
    EventGroupHandle_t                events;           /*!< Task completion and first-frame notifications */
    SemaphoreHandle_t                 jpeg_lock;        /*!< Guards jpeg_cache and jpeg_cache_size */
    uint8_t                          *jpeg_cache;       /*!< Last complete JPEG for snap / UpdateInfo */
    size_t                            jpeg_cache_size;  /*!< Cached JPEG size in bytes */
    uint8_t                           hw_init;          /*!< Bitmask of initialized board/codec resources */
    bool                              task_started;     /*!< Lifecycle-owned: preview_task was started and not yet joined */
    atomic_bool                       preview_run;      /*!< Preview task stay-alive flag */
    atomic_bool                       task_running;     /*!< True while preview_task is alive */
};

static esp_err_t stop_service_if_present(void *svc, const char *name)
{
    if (svc != NULL) {
        esp_err_t ret = esp_service_stop(ESP_SERVICE_BASE(svc));
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Stop %s failed: %s", name, esp_err_to_name(ret));
        }
        return ret;
    }
    return ESP_OK;
}

static bool jpeg_is_complete(const uint8_t *data, size_t size)
{
    return data != NULL && size >= 4 && data[0] == 0xFF && data[1] == 0xD8 &&
           data[size - 2] == 0xFF && data[size - 1] == 0xD9;
}

static void jpeg_cache_store(tongyi_vision_t *vision, const uint8_t *data, size_t size)
{
    if (vision == NULL || vision->jpeg_lock == NULL || !jpeg_is_complete(data, size)) {
        return;
    }
    uint8_t *copy = malloc(size);
    if (copy == NULL) {
        return;
    }
    memcpy(copy, data, size);
    if (xSemaphoreTake(vision->jpeg_lock, pdMS_TO_TICKS(20)) != pdTRUE) {
        free(copy);
        return;
    }
    free(vision->jpeg_cache);
    vision->jpeg_cache = copy;
    vision->jpeg_cache_size = size;
    xSemaphoreGive(vision->jpeg_lock);
    if (vision->events != NULL) {
        xEventGroupSetBits(vision->events, VISION_EVENT_JPEG_READY);
    }
}

static esp_err_t jpeg_cache_copy(tongyi_vision_t *vision, uint8_t **out_data, size_t *out_size)
{
    if (vision->jpeg_lock == NULL ||
        xSemaphoreTake(vision->jpeg_lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    if (vision->jpeg_cache != NULL && vision->jpeg_cache_size > 0) {
        uint8_t *copy = malloc(vision->jpeg_cache_size);
        if (copy == NULL) {
            ESP_LOGE(TAG, "Capture JPEG failed: no memory for %u bytes",
                     (unsigned)vision->jpeg_cache_size);
            ret = ESP_ERR_NO_MEM;
        } else {
            memcpy(copy, vision->jpeg_cache, vision->jpeg_cache_size);
            *out_data = copy;
            *out_size = vision->jpeg_cache_size;
            ret = ESP_OK;
        }
    }
    xSemaphoreGive(vision->jpeg_lock);
    return ret;
}

static void abort_stream_provider(esp_capture_service_t *cap, esp_media_stream_id_t stream)
{
    esp_media_provider_t provider = {0};
    if (cap != NULL &&
        esp_media_service_get_provider(ESP_SERVICE_BASE(cap), stream, &provider) == ESP_OK) {
        (void)esp_media_provider_abort(&provider);
    }
}

static void vision_preview_task(void *arg)
{
    tongyi_vision_t *vision = (tongyi_vision_t *)arg;
    esp_media_provider_t jpeg = {0};
    esp_media_provider_t preview = {0};
    uint8_t *rgb_copy = NULL;

    if (esp_media_service_get_provider(ESP_SERVICE_BASE(vision->video_capture), TONGYI_JPEG_STREAM,
                                       &jpeg) != ESP_OK ||
        esp_media_service_get_provider(ESP_SERVICE_BASE(vision->video_capture), TONGYI_PREVIEW_STREAM,
                                       &preview) != ESP_OK) {
        ESP_LOGE(TAG, "Get vision providers failed");
        goto exit;
    }

    const size_t rgb_copy_bytes = (size_t)TONGYI_CAM_W * (size_t)TONGYI_CAM_H * 2U;
    rgb_copy = malloc(rgb_copy_bytes);
    if (rgb_copy == NULL) {
        ESP_LOGE(TAG, "No memory for RGB565 preview copy");
        goto exit;
    }

    uint32_t shown = 0;
    TickType_t fps_tick = xTaskGetTickCount();
    while (atomic_load(&vision->preview_run)) {
        /* Sole consumer of JPEG: drain into latest-frame cache so RGB never stalls. */
        for (;;) {
            esp_media_frame_t jpeg_frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
            if (esp_media_provider_acquire_frame(&jpeg, &jpeg_frame, 0) != ESP_OK) {
                break;
            }
            if (jpeg_frame.data != NULL && jpeg_frame.size > 0) {
                jpeg_cache_store(vision, jpeg_frame.data, jpeg_frame.size);
            }
            (void)esp_media_provider_release_frame(&jpeg, &jpeg_frame);
        }

        esp_media_frame_t rgb = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
        if (esp_media_provider_acquire_frame(&preview, &rgb, 200) != ESP_OK) {
            continue;
        }
        size_t rgb_size = rgb.size;
        bool have_copy = false;
        if (rgb.data != NULL && rgb_size > 0 && rgb_size <= rgb_copy_bytes) {
            memcpy(rgb_copy, rgb.data, rgb_size);
            have_copy = true;
        }
        (void)esp_media_provider_release_frame(&preview, &rgb);

        if (vision->preview_stream != NULL && have_copy) {
            esp_video_render_frame_t render = {
                .format = ESP_VIDEO_RENDER_FORMAT_RGB565,
                .width = TONGYI_CAM_W,
                .height = TONGYI_CAM_H,
                .data = rgb_copy,
                .size = rgb_size,
            };
            if (esp_video_render_stream_write(vision->preview_stream, &render) != ESP_VIDEO_RENDER_ERR_OK) {
                ESP_LOGW(TAG, "LCD write failed");
            } else {
                shown++;
            }
        }
        TickType_t now = xTaskGetTickCount();
        if ((now - fps_tick) >= pdMS_TO_TICKS(2000)) {
            ESP_LOGI(TAG, "LCD preview %lu fps (target %u)",
                     (unsigned long)(shown * 1000 / 2000), (unsigned)TONGYI_PREVIEW_FPS);
            shown = 0;
            fps_tick = now;
        }
    }

exit:
    free(rgb_copy);
    atomic_store(&vision->task_running, false);
    if (vision->events != NULL) {
        xEventGroupSetBits(vision->events, VISION_EVENT_TASK_DONE);
    }
    esp_gmf_oal_thread_delete(NULL);
}

#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
static bool init_board_lcd_backlight(void)
{
    if (!esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS)) {
        return false;
    }
    if (esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS) != ESP_OK) {
        ESP_LOGW(TAG, "Init LCD backlight skipped");
        return false;
    }
    periph_ledc_handle_t *ledc = NULL;
    dev_ledc_ctrl_config_t *cfg = NULL;
    periph_ledc_config_t *periph_cfg = NULL;
    if (esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS, (void **)&ledc) != ESP_OK ||
        esp_board_manager_get_device_config(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS, (void **)&cfg) != ESP_OK ||
        ledc == NULL || cfg == NULL ||
        esp_board_manager_get_periph_config(cfg->ledc_name, (void **)&periph_cfg) != ESP_OK ||
        periph_cfg == NULL) {
        ESP_LOGW(TAG, "LCD backlight handle missing");
        return true;
    }
    uint32_t duty = (1U << (uint32_t)periph_cfg->duty_resolution) - 1U;
    if (ledc_set_duty(ledc->speed_mode, ledc->channel, duty) != ESP_OK ||
        ledc_update_duty(ledc->speed_mode, ledc->channel) != ESP_OK) {
        ESP_LOGW(TAG, "Set LCD backlight failed");
    }
    return true;
}

static void deinit_board_lcd_backlight(void)
{
    if (esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS)) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS);
    }
}
#endif  /* CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT */

static esp_err_t open_preview_stream(tongyi_vision_t *vision, esp_video_render_handle_t render)
{
    esp_video_render_disp_info_t disp = {0};
    ESP_RETURN_ON_FALSE(esp_video_render_get_display_info(render, &disp) == ESP_VIDEO_RENDER_ERR_OK &&
                            disp.width > 0 && disp.height > 0,
                        ESP_FAIL, TAG, "Get LCD display info failed");

    /* fps=0: do not pace stream_write at CAMERA_FPS. S3 SW JPEG + SPI LCD
       lands a little under 15; the render rate-control would then reset
       every second with "Write too slow". One stream writes the panel
       directly — skip render_async so a blender thread is not also
       redrawing at render_fps and logging "Render too slow". */
    esp_video_render_stream_info_t stream_info = {
        .info = {
            .format = ESP_VIDEO_RENDER_FORMAT_RGB565,
            .width = TONGYI_CAM_W,
            .height = TONGYI_CAM_H,
            .fps = 0,
        },
    };
    ESP_RETURN_ON_FALSE(esp_video_render_stream_open(render, &stream_info,
                                                     &vision->preview_stream) == ESP_VIDEO_RENDER_ERR_OK,
                        ESP_FAIL, TAG, "Open preview stream failed");
    esp_video_render_rect_t rect = {
        .x = 0,
        .y = 0,
        .width = disp.width,
        .height = disp.height,
    };
    if (esp_video_render_stream_set_disp_rect(vision->preview_stream, &rect) != ESP_VIDEO_RENDER_ERR_OK) {
        ESP_LOGE(TAG, "Set LCD dest rect %ux%u failed", (unsigned)disp.width, (unsigned)disp.height);
        (void)esp_video_render_stream_close(vision->preview_stream);
        vision->preview_stream = NULL;
        return ESP_FAIL;
    }
    (void)esp_video_render_stream_set_zorder(vision->preview_stream, 0);
    ESP_LOGI(TAG, "Vision ready: camera RGB565 %ux%u @ %u fps -> LCD %ux%u (direct write)",
             TONGYI_CAM_W, TONGYI_CAM_H, (unsigned)TONGYI_PREVIEW_FPS,
             (unsigned)disp.width, (unsigned)disp.height);
    return ESP_OK;
}

esp_err_t tongyi_vision_create(tongyi_vision_t **out_vision)
{
    if (out_vision == NULL || *out_vision != NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    bool have_lcd = esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    bool have_camera = esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_CAMERA);
    if (!have_lcd || !have_camera) {
        ESP_LOGW(TAG, "Vision skipped: LCD %s, camera %s",
                 have_lcd ? "present" : "missing", have_camera ? "present" : "missing");
        return ESP_ERR_NOT_FOUND;
    }
    if (TONGYI_CAM_W == 0 || TONGYI_CAM_H == 0) {
        ESP_LOGE(TAG, "Invalid camera size");
        return ESP_ERR_INVALID_ARG;
    }

    tongyi_vision_t *vision = calloc(1, sizeof(*vision));
    if (vision == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = ESP_OK;

    vision->events = xEventGroupCreate();
    vision->jpeg_lock = xSemaphoreCreateMutex();
    if (vision->events == NULL || vision->jpeg_lock == NULL) {
        ESP_LOGE(TAG, "No memory for vision synchronization primitives");
        ret = ESP_ERR_NO_MEM;
        goto fail;
    }

#if CONFIG_IDF_TARGET_ESP32P4
    (void)esp_board_periph_init(ESP_BOARD_PERIPH_NAME_LDO_MIPI);
#endif  /* CONFIG_IDF_TARGET_ESP32P4 */
    ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Init LCD skipped: %s", esp_err_to_name(ret));
        goto fail;
    }
    vision->hw_init |= VISION_HW_LCD;
#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
    if (init_board_lcd_backlight()) {
        vision->hw_init |= VISION_HW_BACKLIGHT;
    }
#endif  /* CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT */

    ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Init camera skipped: %s", esp_err_to_name(ret));
        goto fail;
    }
    vision->hw_init |= VISION_HW_CAMERA;

    if (esp_video_enc_register_default() != ESP_VC_ERR_OK) {
        ESP_LOGE(TAG, "Register video encoders failed");
        ret = ESP_FAIL;
        goto fail;
    }
    vision->hw_init |= VISION_HW_VENC;
    if (esp_video_dec_register_default() != ESP_VC_ERR_OK) {
        ESP_LOGE(TAG, "Register video decoders failed");
        ret = ESP_FAIL;
        goto fail;
    }
    vision->hw_init |= VISION_HW_VDEC;

    esp_video_capture_service_cfg_t cap_cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
    cap_cfg.video_dev_name = ESP_BOARD_DEVICE_NAME_CAMERA;
    cap_cfg.max_stream_num = 2;
    ret = esp_video_capture_service_create(&cap_cfg, &vision->video_capture);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create video capture failed: %s", esp_err_to_name(ret));
        goto fail;
    }

    esp_capture_video_info_t default_fmt = {0};
    ret = esp_video_capture_service_get_default_format(vision->video_capture, &default_fmt);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera source is not usable by current capture: %s", esp_err_to_name(ret));
        goto fail;
    }
    ESP_LOGI(TAG, "Camera default format 0x%x %ux%u @ %u fps",
             (unsigned)default_fmt.format_id, (unsigned)default_fmt.width,
             (unsigned)default_fmt.height, (unsigned)default_fmt.fps);

    esp_video_capture_service_setup_t cap_setup = {.stream_num = 2, .fb_num = TONGYI_V4L2_FB_NUM};
    cap_setup.streams[0].enabled = true;
    /* Product sinks stay JPEG + RGB565; GMF converts from the native source. */
    cap_setup.streams[0].video_info = (esp_media_video_info_t) {
        .codec = ESP_CAPTURE_FMT_ID_MJPEG,
        .width = TONGYI_CAM_W,
        .height = TONGYI_CAM_H,
        .fps = TONGYI_PREVIEW_FPS,
    };
    cap_setup.streams[1].enabled = true;
    cap_setup.streams[1].video_info = (esp_media_video_info_t) {
        .codec = ESP_CAPTURE_FMT_ID_RGB565,
        .width = TONGYI_CAM_W,
        .height = TONGYI_CAM_H,
        .fps = TONGYI_PREVIEW_FPS,
    };
    ret = esp_video_capture_service_apply_setup(vision->video_capture, &cap_setup);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Configure video capture failed: %s", esp_err_to_name(ret));
        goto fail;
    }

    esp_video_player_service_cfg_t play_cfg = ESP_VIDEO_PLAYER_SERVICE_CFG_DEFAULT();
    play_cfg.max_stream_num = 1;
    play_cfg.render_fps = TONGYI_PREVIEW_FPS;
    ret = esp_video_player_service_create(&play_cfg, &vision->video_player);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create LCD player failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    esp_video_player_service_setup_t play_setup = ESP_VIDEO_PLAYER_SERVICE_SETUP_DEFAULT();
    play_setup.display_dev_name = ESP_BOARD_DEVICE_NAME_DISPLAY_LCD;
    /* Audio DAC already belongs to audio_player; do not reopen it at 48 kHz. */
    play_setup.audio_dev_name = NULL;
    ret = esp_video_player_service_apply_setup(vision->video_player, &play_setup);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Configure LCD player failed: %s", esp_err_to_name(ret));
        goto fail;
    }

    esp_player_service_info_t info = {0};
    ret = esp_player_service_get_info(vision->video_player, &info);
    if (ret != ESP_OK || info.video_render == NULL) {
        ESP_LOGE(TAG, "Get LCD render failed: %s", esp_err_to_name(ret));
        ret = ret != ESP_OK ? ret : ESP_ERR_INVALID_STATE;
        goto fail;
    }
    ret = open_preview_stream(vision, (esp_video_render_handle_t)info.video_render);
    if (ret != ESP_OK) {
        goto fail;
    }

    *out_vision = vision;
    return ESP_OK;

fail:
    (void)tongyi_vision_destroy(&vision);
    return ret;
}

esp_err_t tongyi_vision_start(tongyi_vision_t *vision)
{
    if (vision == NULL || vision->video_capture == NULL || vision->video_player == NULL) {
        return ESP_OK;
    }
    if (vision->task_started || atomic_load(&vision->task_running)) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(esp_service_start(ESP_SERVICE_BASE(vision->video_player)), TAG, "Start LCD failed");
    esp_err_t ret = esp_service_start(ESP_SERVICE_BASE(vision->video_capture));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start camera failed: %s", esp_err_to_name(ret));
        stop_service_if_present(vision->video_player, "LCD player");
        return ret;
    }

    xEventGroupClearBits(vision->events, VISION_EVENT_TASK_DONE | VISION_EVENT_JPEG_READY);
    atomic_store(&vision->preview_run, true);
    atomic_store(&vision->task_running, true);
    if (esp_gmf_oal_thread_create(&vision->preview_task, "tongyi_prev", vision_preview_task, vision,
                                  TONGYI_PREVIEW_STACK, TONGYI_PREVIEW_PRIO,
                                  TONGYI_PREVIEW_STACK_IN_EXT, TONGYI_PREVIEW_CORE_ID) != ESP_GMF_ERR_OK) {
        atomic_store(&vision->preview_run, false);
        atomic_store(&vision->task_running, false);
        vision->preview_task = NULL;
        stop_service_if_present(vision->video_capture, "video capture");
        stop_service_if_present(vision->video_player, "LCD player");
        ESP_LOGE(TAG, "Create preview thread failed: GMF thread create failed");
        return ESP_ERR_NO_MEM;
    }
    vision->task_started = true;
    return ESP_OK;
}

esp_err_t tongyi_vision_stop(tongyi_vision_t *vision)
{
    if (vision == NULL) {
        return ESP_OK;
    }

    atomic_store(&vision->preview_run, false);
    abort_stream_provider(vision->video_capture, TONGYI_PREVIEW_STREAM);
    abort_stream_provider(vision->video_capture, TONGYI_JPEG_STREAM);

    if (vision->task_started && vision->events != NULL) {
        EventBits_t bits = xEventGroupWaitBits(vision->events, VISION_EVENT_TASK_DONE,
                                               pdFALSE, pdTRUE, pdMS_TO_TICKS(TONGYI_PREVIEW_JOIN_MS));
        if ((bits & VISION_EVENT_TASK_DONE) == 0) {
            ESP_LOGE(TAG, "Stop vision timed out waiting for preview task");
            return ESP_ERR_TIMEOUT;
        }
        vision->task_started = false;
        vision->preview_task = NULL;
    }

    if (vision->jpeg_lock != NULL) {
        xSemaphoreTake(vision->jpeg_lock, portMAX_DELAY);
        vision->jpeg_cache_size = 0;
        xSemaphoreGive(vision->jpeg_lock);
    }
    esp_err_t ret = stop_service_if_present(vision->video_capture, "video capture");
    esp_err_t player_ret = stop_service_if_present(vision->video_player, "LCD player");
    return ret != ESP_OK ? ret : player_ret;
}

esp_err_t tongyi_vision_capture_jpeg(tongyi_vision_t *vision, uint8_t **out_data, size_t *out_size)
{
    if (out_data == NULL || out_size == NULL) {
        ESP_LOGE(TAG, "Capture JPEG failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_size = 0;

    if (vision == NULL || vision->video_capture == NULL) {
        ESP_LOGE(TAG, "Capture JPEG failed: camera is not running");
        return ESP_ERR_INVALID_STATE;
    }
    if (!atomic_load(&vision->task_running) || vision->events == NULL) {
        ESP_LOGE(TAG, "Capture JPEG failed: preview task is not running");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = jpeg_cache_copy(vision, out_data, out_size);
    if (ret == ESP_OK || ret == ESP_ERR_NO_MEM) {
        return ret;
    }

    /* Wait for the sole reader task to populate the cache with the first frame. */
    EventBits_t bits = xEventGroupWaitBits(vision->events,
                                           VISION_EVENT_JPEG_READY | VISION_EVENT_TASK_DONE,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(TONGYI_CAPTURE_WAIT_MS));
    if ((bits & VISION_EVENT_JPEG_READY) == 0) {
        ESP_LOGE(TAG, "Capture JPEG failed: no cached frame ready");
        return (bits & VISION_EVENT_TASK_DONE) != 0 ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }

    ret = jpeg_cache_copy(vision, out_data, out_size);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Capture JPEG failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t tongyi_vision_destroy(tongyi_vision_t **vision_ptr)
{
    if (vision_ptr == NULL || *vision_ptr == NULL) {
        return ESP_OK;
    }

    tongyi_vision_t *vision = *vision_ptr;
    esp_err_t ret = tongyi_vision_stop(vision);
    if (ret != ESP_OK) {
        return ret;
    }

    if (vision->preview_stream != NULL) {
        (void)esp_video_render_stream_close(vision->preview_stream);
        vision->preview_stream = NULL;
    }
    if (vision->video_player != NULL) {
        ret = esp_player_service_destroy(vision->video_player);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy LCD player failed: %s", esp_err_to_name(ret));
            return ret;
        }
        vision->video_player = NULL;
    }
    if (vision->video_capture != NULL) {
        ret = esp_capture_service_destroy(vision->video_capture);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy video capture failed: %s", esp_err_to_name(ret));
            return ret;
        }
        vision->video_capture = NULL;
    }

    if (vision->jpeg_lock != NULL) {
        free(vision->jpeg_cache);
        vision->jpeg_cache = NULL;
        vision->jpeg_cache_size = 0;
        vSemaphoreDelete(vision->jpeg_lock);
        vision->jpeg_lock = NULL;
    }
    if (vision->events != NULL) {
        vEventGroupDelete(vision->events);
        vision->events = NULL;
    }
    if (vision->hw_init & VISION_HW_VDEC) {
        esp_video_dec_unregister_default();
        vision->hw_init &= ~VISION_HW_VDEC;
    }
    if (vision->hw_init & VISION_HW_VENC) {
        esp_video_enc_unregister_default();
        vision->hw_init &= ~VISION_HW_VENC;
    }
#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
    if (vision->hw_init & VISION_HW_BACKLIGHT) {
        deinit_board_lcd_backlight();
        vision->hw_init &= ~VISION_HW_BACKLIGHT;
    }
#endif  /* CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT */
    if (vision->hw_init & VISION_HW_LCD) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD);
        vision->hw_init &= ~VISION_HW_LCD;
    }
    if (vision->hw_init & VISION_HW_CAMERA) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
        vision->hw_init &= ~VISION_HW_CAMERA;
    }

    free(vision);
    *vision_ptr = NULL;
    return ESP_OK;
}
#else
esp_err_t tongyi_vision_create(tongyi_vision_t **out_vision)
{
    (void)out_vision;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t tongyi_vision_start(tongyi_vision_t *vision)
{
    (void)vision;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t tongyi_vision_stop(tongyi_vision_t *vision)
{
    (void)vision;
    return ESP_OK;
}

esp_err_t tongyi_vision_capture_jpeg(tongyi_vision_t *vision, uint8_t **out_data, size_t *out_size)
{
    (void)vision;
    if (out_data == NULL || out_size == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_size = 0;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t tongyi_vision_destroy(tongyi_vision_t **vision)
{
    (void)vision;
    return ESP_OK;
}
#endif  /* CONFIG_TONGYI_APP_MODE_VISION */
