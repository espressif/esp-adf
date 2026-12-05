/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/param.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_board_manager_includes.h"
#include "esp_capture.h"
#include "esp_capture_defaults.h"
#include "esp_capture_sink.h"
#include "esp_capture_video_src_if.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_enc_default.h"
#include "linux/videodev2.h"
#include "led_strip.h"

#include "led_vision_ambient_config.h"
#include "led_vision_camera_ctrl.h"
#include "led_vision_web.h"
#include "led_vision_pipeline.h"

/* Both board overlays select the SC101IOT 720p mode. */
#define LED_VISION_FRAME_WIDTH   1280
#define LED_VISION_FRAME_HEIGHT  720

/* Keep application processing away from the default Wi-Fi task core. */
#define LED_VISION_CAM_CORE  (1)
#define LED_VISION_LED_CORE  (0)

/**
 * The upstream format preset is named for a 20 MHz XCLK and reports 15 FPS.
 * ESP32-S3-Korvo-2.3 uses an 8 MHz board-level XCLK. The 7 FPS value is an
 * esp_capture source/sink declaration, not a
 * sensor clock or hardware frame-rate limit. ESP32-S31 continues at 15 FPS.
 */
#if CONFIG_IDF_TARGET_ESP32S3
#define LED_VISION_SENSOR_FPS  7
#else
#define LED_VISION_SENSOR_FPS  15
#endif  /* CONFIG_IDF_TARGET_ESP32S3 */

/**
 * Keep enough V4L2 buffers for the asynchronous esp_capture/GMF pipeline.
 * S31 has 16 MiB PSRAM and can cover the three-slot shared queue plus the frame
 * held by camera_task. Keep S3 at two buffers to reserve memory for the
 * on-demand JPEG encoder and its copied output frame.
 */
#if CONFIG_IDF_TARGET_ESP32S31
#define LED_VISION_V4L2_BUF_COUNT  4
#else
#define LED_VISION_V4L2_BUF_COUNT  2
#endif  /* CONFIG_IDF_TARGET_ESP32S31 */

#define LED_VISION_MIN_ROIS_PER_EDGE         2
#define LED_VISION_FRAME_Q_LEN               4
#define LED_VISION_HUE_CENTER_COUNT_DEFAULT  24
#define LED_VISION_HUE_CENTER_COUNT_MIN      2
#define LED_VISION_HUE_CENTER_COUNT_MAX      72
#define LED_VISION_STRIP_DEVICE_NAME         "ambient_led_strip"

/** @brief  Pipeline-owned resources and synchronized runtime state. */
struct led_vision_sys {
    /* Lifecycle and task coordination. */
    atomic_bool        closing;           /*!< Shutdown is in progress */
    atomic_bool        running;           /*!< Camera and LED tasks should run */
    bool               cam_task_started;  /*!< Camera stop acknowledgment is pending */
    bool               led_task_started;  /*!< LED stop acknowledgment is pending */
    SemaphoreHandle_t  cam_stopped;       /*!< Camera task stop acknowledgment */
    SemaphoreHandle_t  led_stopped;       /*!< LED task stop acknowledgment */
    SemaphoreHandle_t  snapshot_lock;     /*!< Serializes complete JPEG transactions only */

    /* Camera and capture ownership. */
    esp_capture_video_src_if_t       *video_src;           /*!< Owned V4L2 source interface */
    esp_capture_handle_t              capture;             /*!< RGB565 and on-demand JPEG capture */
    esp_capture_sink_handle_t         process_sink;        /*!< Continuous RGB565 processing sink */
    esp_capture_sink_handle_t         snapshot_sink;       /*!< JPEG sink disabled between requests */
    led_vision_camera_ctrl_context_t  camera_ctrl;         /*!< Borrowed fd and owned register mutex */
    bool                              capture_started;     /*!< Capture stream has been started */
    bool                              camera_initialized;  /*!< Owns a Board Manager camera reference */

    /* Algorithm resources and complete configuration snapshots. */
    esp_ambient_led_handle_t       ambient_led;      /*!< Active algorithm instance */
    esp_ambient_led_cfg_t          led_cfg;          /*!< Active algorithm configuration */
    esp_ambient_led_sample_t      *samples;          /*!< Algorithm work buffer */
    esp_ambient_led_sample_t      *result_snapshot;  /*!< Latest processed samples */
    int                            result_count;     /*!< Valid snapshot samples, zero until a frame is processed */
    led_vision_color_policy_cfg_t  color_cfg;        /*!< Complete output color configuration */
    SemaphoreHandle_t              processor_lock;   /*!< Protects algorithm, samples and color configuration */
    SemaphoreHandle_t              update_lock;      /*!< Try-lock allowing one candidate algorithm at a time */

    /* LED output and last successfully transmitted state. */
    led_strip_handle_t        led_strip;              /*!< Borrowed Board Manager RMT handle */
    bool                      led_initialized;        /*!< Owns a Board Manager LED reference */
    bool                      led_config_overridden;  /*!< Owns the LED configuration override */
    int                       led_num;                /*!< Effective driver capacity */
    QueueHandle_t             led_queue;              /*!< Latest-result notifications */
    esp_ambient_led_sample_t *led_local;              /*!< LED task render buffer */
    uint8_t                  *pending_output;         /*!< Back buffer awaiting successful refresh */
    uint8_t                  *led_state_rgb;          /*!< Front buffer from the last successful refresh */
    int                       led_state_led_count;    /*!< Number of published controllers */
    uint32_t                  led_state_frame_seq;    /*!< Successful LED refresh count */
    SemaphoreHandle_t         led_state_lock;         /*!< Protects publication and HTTP reader copies */
};

static const char *const TAG = "LED_VISION_PIPE";

static const led_vision_color_policy_cfg_t s_default_cfg = {
    .saturation_percent     = 100,
    .value_percent          = 100,
    .hue_attraction_enabled = false,
    .hue_range_degrees      = 90,
    .hue_strength_percent   = 100,
    .min_saturation_percent = 15,
    .hue_center_count       = LED_VISION_HUE_CENTER_COUNT_DEFAULT,
};

static inline void fill_image_format(esp_ambient_led_cfg_t *cfg)
{
    cfg->image.width = LED_VISION_FRAME_WIDTH;
    cfg->image.height = LED_VISION_FRAME_HEIGHT;
    cfg->image.format = ESP_AMBIENT_LED_FORMAT_RGB565_BE;
}

static inline int sample_count(const esp_ambient_led_cfg_t *cfg)
{
    return 2 * (int)cfg->roi_number.roi_number.top_bottom + 2 * (int)cfg->roi_number.roi_number.right_left;
}

static inline int sample_capacity(int led_num)
{
    return MAX(led_num, ESP_AMBIENT_LED_EDGE_COUNT * LED_VISION_MIN_ROIS_PER_EDGE);
}

static esp_err_t fit_default_layout(esp_ambient_led_cfg_t *cfg, int led_num)
{
    esp_ambient_led_roi_num_t *roi = &cfg->roi_number.roi_number;
    const int min_edge = LED_VISION_MIN_ROIS_PER_EDGE;
    if (roi->top_bottom < min_edge || roi->right_left < min_edge) {
        return ESP_ERR_INVALID_SIZE;
    }
    const int pairs = sample_capacity(led_num) / 2;
    const int preset_pairs = roi->top_bottom + roi->right_left;
    if (preset_pairs > pairs) {
        const int horizontal = (pairs * roi->top_bottom + preset_pairs / 2) / preset_pairs;
        roi->top_bottom = MIN(MAX(horizontal, min_edge), pairs - min_edge);
        roi->right_left = pairs - roi->top_bottom;
        for (int edge = 0; edge < ESP_AMBIENT_LED_EDGE_COUNT; ++edge) {
            const int count = (edge % 2 == 0) ? roi->top_bottom : roi->right_left;
            cfg->shift.shift_match_count[edge] = MIN(cfg->shift.shift_match_count[edge], count);
        }
    }
    return ESP_OK;
}

static esp_err_t allocate_buffers(int count, esp_ambient_led_sample_t **samples, esp_ambient_led_sample_t **snapshot)
{
    *samples = calloc((size_t)count, sizeof(**samples));
    *snapshot = calloc((size_t)count, sizeof(**snapshot));
    if (*samples == NULL || *snapshot == NULL) {
        free(*samples);
        free(*snapshot);
        *samples = NULL;
        *snapshot = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static inline esp_err_t ambient_result(esp_ambient_led_err_t err)
{
    switch (err) {
        case ESP_AMBIENT_LED_OK:
            return ESP_OK;
        case ESP_AMBIENT_LED_ERR_NO_MEM:
            return ESP_ERR_NO_MEM;
        case ESP_AMBIENT_LED_ERR_INVALID_ARG:
        case ESP_AMBIENT_LED_ERR_DEGENERATE:
            return ESP_ERR_INVALID_ARG;
        default:
            return ESP_FAIL;
    }
}

static esp_ambient_led_err_t build_ambient_for_update(const esp_ambient_led_cfg_t *cfg,
                                                      esp_ambient_led_handle_t *handle)
{
    const UBaseType_t original_priority = uxTaskPriorityGet(NULL);
    const int64_t start_us = esp_timer_get_time();
    if (original_priority > tskIDLE_PRIORITY) {
        /**
         * Partition construction is CPU-bound and does not yield internally.
         * Run it at idle priority so the per-core idle task can continue to
         * service the task watchdog while the active pipeline keeps running.
         */
        vTaskPrioritySet(NULL, tskIDLE_PRIORITY);
    }
    esp_ambient_led_err_t err = esp_ambient_led_init(cfg, handle);
    if (original_priority > tskIDLE_PRIORITY) {
        vTaskPrioritySet(NULL, original_priority);
    }
    ESP_LOGD(TAG, "Build 'esp_ambient_led': elapsed=%" PRIi64 " ms, result=%d",
             (esp_timer_get_time() - start_us) / 1000, err);
    return err;
}

static inline bool config_valid(const led_vision_color_policy_cfg_t *cfg)
{
    return cfg != NULL && cfg->saturation_percent >= 0 && cfg->value_percent >= 0 &&
           cfg->hue_range_degrees >= 0 && cfg->hue_range_degrees <= 90 &&
           cfg->hue_strength_percent >= 0 && cfg->hue_strength_percent <= 100 &&
           cfg->min_saturation_percent >= 0 && cfg->min_saturation_percent <= 100 &&
           cfg->hue_center_count >= LED_VISION_HUE_CENTER_COUNT_MIN &&
           cfg->hue_center_count <= LED_VISION_HUE_CENTER_COUNT_MAX;
}

static inline int32_t scale_percent_255(int32_t value, int32_t percent)
{
    int64_t adjusted = ((int64_t)value * percent + 50) / 100;
    return adjusted > 255 ? 255 : (int32_t)adjusted;
}

static inline int32_t divide_255_rounded(int32_t value)
{
    return (value + 127) / 255;
}

static inline int32_t signed_divide_rounded(int64_t numerator, int32_t denominator)
{
    return numerator >= 0 ? (int32_t)((numerator + denominator / 2) / denominator) :
                          (int32_t)((numerator - denominator / 2) / denominator);
}

static void adjust_sample(esp_ambient_led_sample_t *sample, const led_vision_color_policy_cfg_t *cfg)
{
    int32_t red = sample->rgb[0];
    int32_t green = sample->rgb[1];
    int32_t blue = sample->rgb[2];
    int32_t maximum = red > green ? red : green;
    if (blue > maximum) {
        maximum = blue;
    }
    int32_t minimum = red < green ? red : green;
    if (blue < minimum) {
        minimum = blue;
    }
    const int32_t delta = maximum - minimum;
    int32_t saturation = maximum == 0 ? 0 : (delta * 255 + maximum / 2) / maximum;
    int32_t hue;
    if (delta == 0) {
        hue = 0;
    } else if (maximum == red) {
        hue = 256 * (green - blue) / delta;
        if (hue < 0) {
            hue += 1536;
        }
    } else if (maximum == green) {
        hue = 512 + 256 * (blue - red) / delta;
    } else {
        hue = 1024 + 256 * (red - green) / delta;
    }

    if (cfg->hue_attraction_enabled && cfg->hue_range_degrees > 0 && cfg->hue_strength_percent > 0 && delta != 0) {
        const int32_t min_saturation = (cfg->min_saturation_percent * 255 + 50) / 100;
        if (saturation >= min_saturation) {
            const int32_t center_count = cfg->hue_center_count;
            const int32_t nearest = ((hue * center_count + 768) / 1536) % center_count;
            const int32_t center = (nearest * 1536 + center_count / 2) / center_count;
            const int32_t range = (cfg->hue_range_degrees * 64 + 7) / 15;
            int32_t difference = center - hue;
            if (difference > 768) {
                difference -= 1536;
            } else if (difference < -768) {
                difference += 1536;
            }
            const int32_t distance = difference < 0 ? -difference : difference;
            if (distance <= range) {
                hue += signed_divide_rounded((int64_t)difference * cfg->hue_strength_percent, 100);
                hue %= 1536;
                if (hue < 0) {
                    hue += 1536;
                }
            }
        }
    }

    const int32_t value = scale_percent_255(maximum, cfg->value_percent);
    saturation = scale_percent_255(saturation, cfg->saturation_percent);
    if (saturation == 0) {
        sample->rgb[0] = value;
        sample->rgb[1] = value;
        sample->rgb[2] = value;
        return;
    }

    const int32_t region = hue / 256;
    const int32_t fraction = hue % 256;
    const int32_t p = divide_255_rounded(value * (255 - saturation));
    const int32_t q = divide_255_rounded(value * (255 - (saturation * fraction + 128) / 256));
    const int32_t t = divide_255_rounded(value * (255 - (saturation * (256 - fraction) + 128) / 256));
    switch (region) {
        case 0:
            red = value;
            green = t;
            blue = p;
            break;
        case 1:
            red = q;
            green = value;
            blue = p;
            break;
        case 2:
            red = p;
            green = value;
            blue = t;
            break;
        case 3:
            red = p;
            green = q;
            blue = value;
            break;
        case 4:
            red = t;
            green = p;
            blue = value;
            break;
        default:
            red = value;
            green = p;
            blue = q;
            break;
    }
    sample->rgb[0] = (uint8_t)red;
    sample->rgb[1] = (uint8_t)green;
    sample->rgb[2] = (uint8_t)blue;
}

static esp_err_t color_policy_apply(esp_ambient_led_sample_t *samples, int count,
                                    const led_vision_color_policy_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(samples != NULL && count >= 0 && config_valid(cfg),
                        ESP_ERR_INVALID_ARG, TAG, "Apply color policy failed: invalid samples, count or configuration");
    for (int i = 0; i < count; ++i) {
        adjust_sample(&samples[i], cfg);
    }
    return ESP_OK;
}

static void processor_deinit(led_vision_sys_t *sys)
{
    if (sys == NULL) {
        return;
    }
    if (sys->ambient_led != NULL) {
        esp_ambient_led_deinit(sys->ambient_led);
        sys->ambient_led = NULL;
    }
    free(sys->samples);
    sys->samples = NULL;
    sys->result_count = 0;
    free(sys->result_snapshot);
    sys->result_snapshot = NULL;
    if (sys->processor_lock != NULL) {
        vSemaphoreDelete(sys->processor_lock);
        sys->processor_lock = NULL;
    }
    if (sys->update_lock != NULL) {
        vSemaphoreDelete(sys->update_lock);
        sys->update_lock = NULL;
    }
}

static esp_err_t processor_init(led_vision_sys_t *sys)
{
    ESP_RETURN_ON_FALSE(sys != NULL && sys->led_num > 0,
                        ESP_ERR_INVALID_ARG, TAG, "Initialize processor failed: invalid context or LED capacity");
    ESP_RETURN_ON_FALSE(sys->ambient_led == NULL && sys->processor_lock == NULL && sys->update_lock == NULL,
                        ESP_ERR_INVALID_STATE, TAG, "Initialize processor failed: already initialized");
    /* gui_led exports s_vertical_cfg as a read-only native configuration. */
    esp_ambient_led_cfg_t config = s_vertical_cfg;
    ESP_RETURN_ON_FALSE(config.image.width == LED_VISION_FRAME_WIDTH && config.image.height == LED_VISION_FRAME_HEIGHT,
                        ESP_ERR_INVALID_SIZE, TAG, "Initialize processor failed: calibration must be %dx%d",
                        LED_VISION_FRAME_WIDTH, LED_VISION_FRAME_HEIGHT);
    fill_image_format(&config);
    ESP_RETURN_ON_ERROR(fit_default_layout(&config, sys->led_num), TAG,
                        "Initialize layout failed: expected at least %d ROIs per edge", LED_VISION_MIN_ROIS_PER_EDGE);
    const int count = sample_count(&config);

    sys->processor_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(sys->processor_lock != NULL, ESP_ERR_NO_MEM, TAG,
                        "Create 'processor_lock' mutex failed: out of memory");
    sys->update_lock = xSemaphoreCreateMutex();
    if (sys->update_lock == NULL) {
        processor_deinit(sys);
        ESP_LOGE(TAG, "Create 'update_lock' mutex failed: out of memory");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = allocate_buffers(count, &sys->samples, &sys->result_snapshot);
    if (ret != ESP_OK) {
        processor_deinit(sys);
        ESP_LOGE(TAG, "Allocate ambient sample buffers failed: samples=%d, %s", count, esp_err_to_name(ret));
        return ret;
    }
    esp_ambient_led_err_t err = esp_ambient_led_init(&config, &sys->ambient_led);
    ESP_GOTO_ON_FALSE(err == ESP_AMBIENT_LED_OK, ambient_result(err), fail, TAG,
                      "Call esp_ambient_led_init failed: %d", err);
    sys->color_cfg = s_default_cfg;
    sys->led_cfg = config;
    ESP_LOGI(TAG, "Create 'esp_ambient_led': ready, samples=%d", count);
    return ESP_OK;

fail:
    processor_deinit(sys);
    return ret;
}

static esp_err_t processor_get_cfg(led_vision_sys_t *sys, esp_ambient_led_cfg_t *out)
{
    ESP_RETURN_ON_FALSE(sys != NULL && out != NULL && sys->processor_lock != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Read ambient configuration failed: invalid context or output");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(1000)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Read ambient configuration failed: processor lock timed out");
    *out = sys->led_cfg;
    xSemaphoreGive(sys->processor_lock);
    return ESP_OK;
}

static esp_err_t processor_apply_cfg(led_vision_sys_t *sys, const esp_ambient_led_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(sys != NULL && cfg != NULL && sys->update_lock != NULL && sys->processor_lock != NULL,
                        ESP_ERR_INVALID_ARG, TAG,
                        "Apply ambient configuration failed: invalid context or configuration");
    esp_ambient_led_cfg_t next = *cfg;
    fill_image_format(&next);
    const int count = sample_count(&next);
    ESP_RETURN_ON_FALSE(count > 0 && count <= sample_capacity(sys->led_num),
                        ESP_ERR_INVALID_SIZE, TAG,
                        "Apply ambient configuration failed: sample count %d is outside strip capacity", count);
    /* A blocking waiter could boost the idle-priority builder through mutex inheritance. */
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->update_lock, 0) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Apply ambient configuration failed: another update is in progress");

    esp_ambient_led_handle_t next_handle = NULL;
    esp_ambient_led_sample_t *next_samples = NULL;
    esp_ambient_led_sample_t *next_snapshot = NULL;
    esp_err_t ret = allocate_buffers(count, &next_samples, &next_snapshot);
    if (ret != ESP_OK) {
        goto fail;
    }
    esp_ambient_led_err_t led_err = build_ambient_for_update(&next, &next_handle);
    ret = ambient_result(led_err);
    if (led_err != ESP_AMBIENT_LED_OK) {
        goto fail;
    }
    ret = ESP_ERR_TIMEOUT;
    if (xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        goto fail;
    }

    esp_ambient_led_handle_t old_handle = sys->ambient_led;
    esp_ambient_led_sample_t *old_samples = sys->samples;
    esp_ambient_led_sample_t *old_snapshot = sys->result_snapshot;
    sys->ambient_led = next_handle;
    sys->samples = next_samples;
    sys->result_snapshot = next_snapshot;
    sys->result_count = 0;
    sys->led_cfg = next;
    xSemaphoreGive(sys->processor_lock);

    esp_ambient_led_deinit(old_handle);
    free(old_samples);
    free(old_snapshot);
    xSemaphoreGive(sys->update_lock);
    ESP_LOGD(TAG, "Configure 'esp_ambient_led': applied, samples=%d", count);
    return ESP_OK;

fail:
    if (next_handle != NULL) {
        esp_ambient_led_deinit(next_handle);
    }
    free(next_samples);
    free(next_snapshot);
    xSemaphoreGive(sys->update_lock);
    ESP_LOGE(TAG, "Apply ambient configuration failed: %s", esp_err_to_name(ret));
    return ret;
}

static esp_err_t processor_get_color_cfg(led_vision_sys_t *sys, led_vision_color_policy_cfg_t *out)
{
    ESP_RETURN_ON_FALSE(sys != NULL && sys->processor_lock != NULL && out != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Read color policy failed: invalid context or output");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(200)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Read color policy failed: processor lock timed out");
    *out = sys->color_cfg;
    xSemaphoreGive(sys->processor_lock);
    return ESP_OK;
}

static esp_err_t processor_set_color_cfg(led_vision_sys_t *sys, const led_vision_color_policy_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(sys != NULL && sys->processor_lock != NULL && config_valid(cfg),
                        ESP_ERR_INVALID_ARG, TAG, "Set color policy failed: invalid context or configuration");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(200)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Set color policy failed: processor lock timed out");
    sys->color_cfg = *cfg;
    xSemaphoreGive(sys->processor_lock);
    ESP_LOGD(TAG, "Configure 'color policy': saturation=%" PRIi32 "%% value=%" PRIi32
                  "%% attraction=%d", cfg->saturation_percent, cfg->value_percent,
             (int)cfg->hue_attraction_enabled);
    return ESP_OK;
}

static esp_err_t processor_process(led_vision_sys_t *sys, const uint8_t *rgb565_be)
{
    ESP_RETURN_ON_FALSE(sys != NULL && rgb565_be != NULL && sys->processor_lock != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Process camera frame failed: invalid context or image");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(100)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Process camera frame failed: processor lock timed out");

    esp_ambient_led_err_t led_err = esp_ambient_led_process(sys->ambient_led, rgb565_be, sys->samples);
    if (led_err != ESP_AMBIENT_LED_OK) {
        xSemaphoreGive(sys->processor_lock);
        ESP_LOGW(TAG, "Call esp_ambient_led_process failed: %d", led_err);
        return ESP_FAIL;
    }

    sys->result_count = sample_count(&sys->led_cfg);
    memcpy(sys->result_snapshot, sys->samples, (size_t)sys->result_count * sizeof(*sys->result_snapshot));
    xSemaphoreGive(sys->processor_lock);
    return ESP_OK;
}

static esp_err_t processor_render(led_vision_sys_t *sys, esp_ambient_led_sample_t *out, int capacity, int *out_count)
{
    ESP_RETURN_ON_FALSE(sys != NULL && out != NULL && out_count != NULL &&
                            sys->processor_lock != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Render LED result failed: invalid context or output");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->processor_lock, pdMS_TO_TICKS(200)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Render LED result failed: processor lock timed out");
    const int count = sys->result_count;
    if (count == 0) {
        /* A notification from before a layout change can still be queued. */
        xSemaphoreGive(sys->processor_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (capacity <= 0 || count > sample_capacity(capacity) || sys->result_snapshot == NULL) {
        xSemaphoreGive(sys->processor_lock);
        ESP_LOGE(TAG, "Render LED result failed: capacity=%d, samples=%d", capacity, count);
        return ESP_ERR_INVALID_SIZE;
    }
    const int output_count = MIN(count, capacity);
    if (count <= capacity) {
        memcpy(out, sys->result_snapshot, (size_t)count * sizeof(*out));
    } else {
        /* Fewer than eight ICs: average adjacent ROIs in strip order. */
        for (int i = 0; i < output_count; ++i) {
            const int begin = i * count / output_count;
            const int end = (i + 1) * count / output_count;
            for (int channel = 0; channel < 3; ++channel) {
                int sum = 0;
                for (int j = begin; j < end; ++j) {
                    sum += sys->result_snapshot[j].rgb[channel];
                }
                out[i].rgb[channel] = sum / (end - begin);
            }
        }
    }
    const led_vision_color_policy_cfg_t color_cfg = sys->color_cfg;
    xSemaphoreGive(sys->processor_lock);
    esp_err_t ret = color_policy_apply(out, output_count, &color_cfg);
    if (ret == ESP_OK) {
        *out_count = output_count;
    }
    return ret;
}

static esp_err_t board_deinit(led_vision_sys_t *sys)
{
    ESP_RETURN_ON_FALSE(sys != NULL, ESP_ERR_INVALID_ARG, TAG, "Deinitialize board failed: context is NULL");
    esp_err_t ret = ESP_OK;
    if (sys->led_initialized) {
        esp_err_t err = esp_board_manager_deinit_device_by_name(LED_VISION_STRIP_DEVICE_NAME);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Deinitialize LED strip failed: %s", esp_err_to_name(err));
            ret = err;
        }
        if (err == ESP_OK) {
            sys->led_initialized = false;
            sys->led_strip = NULL;
            sys->led_num = 0;
        }
    }
    if (!sys->led_initialized && sys->led_config_overridden) {
        esp_err_t err = esp_board_device_restore_config(LED_VISION_STRIP_DEVICE_NAME);
        if (err == ESP_OK) {
            sys->led_config_overridden = false;
        } else {
            ESP_LOGE(TAG, "Restore LED strip configuration failed: %s", esp_err_to_name(err));
            ret = err;
        }
    }

    if (sys->camera_initialized) {
        esp_err_t err = esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
        if (err == ESP_OK) {
            sys->camera_initialized = false;
        } else {
            ESP_LOGE(TAG, "Deinitialize camera failed: %s", esp_err_to_name(err));
            if (ret == ESP_OK) {
                ret = err;
            }
        }
    }
    return ret;
}

static esp_err_t board_init(led_vision_sys_t *sys)
{
    ESP_RETURN_ON_FALSE(sys != NULL, ESP_ERR_INVALID_ARG, TAG, "Initialize board failed: context is NULL");

    ESP_LOGI(TAG, "[ 2 ] Initialize camera via esp_board_manager");
    esp_err_t ret = ESP_OK;
    ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
    ESP_RETURN_ON_ERROR(ret, TAG, "Initialize camera failed");
    sys->camera_initialized = true;

    ESP_LOGI(TAG, "[ 3 ] Initialize WS2811 via esp_board_manager (gpio=%d, ICs=%d)",
             CONFIG_LED_VISION_LED_GPIO, CONFIG_LED_VISION_LED_NUM);
    dev_led_strip_config_t *board_config = NULL;
    ESP_GOTO_ON_ERROR(esp_board_manager_get_device_config(LED_VISION_STRIP_DEVICE_NAME,
                                                          (void **)&board_config), fail, TAG,
                      "Read LED strip configuration failed");
    ESP_GOTO_ON_FALSE(board_config != NULL,
                      ESP_ERR_INVALID_STATE, fail, TAG, "Initialize LED strip failed: board configuration is NULL");
    dev_led_strip_config_t strip_config = *board_config;
    strip_config.strip_config.strip_gpio_num = CONFIG_LED_VISION_LED_GPIO;
    strip_config.strip_config.max_leds = CONFIG_LED_VISION_LED_NUM;
    ESP_GOTO_ON_ERROR(esp_board_device_override_config(LED_VISION_STRIP_DEVICE_NAME,
                                                       &strip_config, sizeof(strip_config)), fail, TAG,
                      "Override LED strip configuration failed");
    sys->led_config_overridden = true;
    /* Board Manager creates the RMT device and transmits the initial clear frame. */
    ESP_GOTO_ON_ERROR(esp_board_manager_init_device_by_name(LED_VISION_STRIP_DEVICE_NAME),
                      fail, TAG, "Initialize LED strip failed");
    sys->led_initialized = true;
    dev_led_strip_handles_t *handles = NULL;
    ESP_GOTO_ON_ERROR(esp_board_manager_get_device_handle(LED_VISION_STRIP_DEVICE_NAME,
                                                          (void **)&handles), fail, TAG,
                      "Get LED strip handle failed");
    ESP_GOTO_ON_FALSE(handles != NULL && handles->strip_handle != NULL,
                      ESP_ERR_INVALID_STATE, fail, TAG, "Initialize LED strip failed: device handle is NULL");
    ESP_GOTO_ON_ERROR(esp_board_manager_get_device_config(LED_VISION_STRIP_DEVICE_NAME,
                                                          (void **)&board_config), fail, TAG,
                      "Read effective LED strip configuration failed");
    ESP_GOTO_ON_FALSE(board_config != NULL && board_config->strip_config.max_leds > 0 &&
                          board_config->strip_config.max_leds == CONFIG_LED_VISION_LED_NUM,
                      ESP_ERR_INVALID_SIZE, fail, TAG,
                      "Initialize LED strip failed: effective capacity is invalid or differs from menuconfig");
    sys->led_strip = handles->strip_handle;
    sys->led_num = (int)board_config->strip_config.max_leds;
    ESP_GOTO_ON_ERROR(gpio_set_drive_capability((gpio_num_t)board_config->strip_config.strip_gpio_num,
                                                GPIO_DRIVE_CAP_3), fail, TAG,
                      "Set LED GPIO drive capability failed");

    ESP_LOGI(TAG, "Create 'WS2811': RMT ready, gpio=%d, ICs=%d, RGB, %" PRIu32 " Hz, DMA=%s",
             board_config->strip_config.strip_gpio_num, sys->led_num,
             board_config->sub_cfg.rmt.rmt_config.resolution_hz,
             board_config->sub_cfg.rmt.rmt_config.flags.with_dma ? "on" : "off");
    return ESP_OK;

fail:
    (void)board_deinit(sys);
    return ret;
}

static inline esp_err_t capture_result(esp_capture_err_t ret)
{
    if (ret == ESP_CAPTURE_ERR_OK) {
        return ESP_OK;
    }
    return ret == ESP_CAPTURE_ERR_NO_MEM ? ESP_ERR_NO_MEM : ESP_FAIL;
}

static void close_capture_stream(led_vision_sys_t *sys)
{
    if (sys->capture_started && sys->capture != NULL) {
        (void)esp_capture_stop(sys->capture);
        sys->capture_started = false;
    }
    if (sys->capture != NULL) {
        (void)esp_capture_close(sys->capture);
        sys->capture = NULL;
        sys->process_sink = NULL;
        sys->snapshot_sink = NULL;
    }
    /* The application owns the source interface passed to esp_capture_open(). */
    free(sys->video_src);
    sys->video_src = NULL;
}

static esp_err_t configure_capture_stream(led_vision_sys_t *sys, const char *dev_path)
{
    esp_err_t ret = ESP_FAIL;
    ESP_RETURN_ON_FALSE(dev_path != NULL && dev_path[0] != '\0' &&
                            strlen(dev_path) < sizeof(((esp_capture_video_v4l2_src_cfg_t *)0)->dev_name),
                        ESP_ERR_INVALID_ARG, TAG, "Configure capture failed: camera device path is invalid");

    ESP_RETURN_ON_FALSE(CONFIG_ESP_CAPTURE_MAX_SINK_NUM >= 2, ESP_ERR_INVALID_ARG, TAG,
                        "Configure capture failed: at least two sinks are required");
    esp_vc_err_t codec_ret = esp_video_enc_register_default();
    ESP_RETURN_ON_FALSE(codec_ret == ESP_VC_ERR_OK, codec_ret == ESP_VC_ERR_NO_MEMORY ? ESP_ERR_NO_MEM : ESP_FAIL,
                        TAG, "Register video encoders failed: %d", codec_ret);

    esp_capture_video_v4l2_src_cfg_t source_cfg = {
        .buf_count = LED_VISION_V4L2_BUF_COUNT,
    };
    strlcpy(source_cfg.dev_name, dev_path, sizeof(source_cfg.dev_name));
    sys->video_src = esp_capture_new_video_v4l2_src(&source_cfg);
    ESP_GOTO_ON_FALSE(sys->video_src != NULL, ESP_ERR_NO_MEM, fail, TAG, "Create V4L2 source failed: out of memory");

    const esp_capture_video_info_t source_info = {
        .format_id = ESP_CAPTURE_FMT_ID_RGB565_BE,
        .width = LED_VISION_FRAME_WIDTH,
        .height = LED_VISION_FRAME_HEIGHT,
        .fps = LED_VISION_SENSOR_FPS,
    };
    esp_capture_err_t capture_ret = sys->video_src->set_fixed_caps(sys->video_src, &source_info);
    ESP_GOTO_ON_FALSE(capture_ret == ESP_CAPTURE_ERR_OK,
                      capture_result(capture_ret), fail, TAG,
                      "Set fixed video capability failed: %d", capture_ret);

    esp_capture_cfg_t capture_cfg = {
        .sync_mode = ESP_CAPTURE_SYNC_MODE_NONE,
        .video_src = sys->video_src,
    };
    capture_ret = esp_capture_open(&capture_cfg, &sys->capture);
    ESP_GOTO_ON_FALSE(capture_ret == ESP_CAPTURE_ERR_OK && sys->capture != NULL,
                      capture_ret == ESP_CAPTURE_ERR_OK ? ESP_FAIL : capture_result(capture_ret),
                      fail, TAG,
                      "Call esp_capture_open failed: %d", capture_ret);

    esp_capture_sink_cfg_t sink_cfg = {
        .video_info = {
            .format_id = ESP_CAPTURE_FMT_ID_RGB565_BE,
            .width = LED_VISION_FRAME_WIDTH,
            .height = LED_VISION_FRAME_HEIGHT,
            .fps = CONFIG_LED_VISION_FPS,
        },
    };
    capture_ret = esp_capture_sink_setup(sys->capture, 0, &sink_cfg, &sys->process_sink);
    ESP_GOTO_ON_FALSE(capture_ret == ESP_CAPTURE_ERR_OK && sys->process_sink != NULL,
                      capture_ret == ESP_CAPTURE_ERR_OK ? ESP_FAIL : capture_result(capture_ret),
                      fail, TAG,
                      "Video sink setup failed: %d", capture_ret);

    capture_ret = esp_capture_sink_enable(sys->process_sink, ESP_CAPTURE_RUN_MODE_ALWAYS);
    ESP_GOTO_ON_FALSE(capture_ret == ESP_CAPTURE_ERR_OK,
                      capture_result(capture_ret), fail, TAG,
                      "Video sink enable failed: %d", capture_ret);

    esp_capture_sink_cfg_t snapshot_cfg = {
        .video_info = {
            .format_id = ESP_CAPTURE_FMT_ID_MJPEG,
            .width = LED_VISION_FRAME_WIDTH,
            .height = LED_VISION_FRAME_HEIGHT,
            .fps = CONFIG_LED_VISION_FPS,
        },
    };
    capture_ret = esp_capture_sink_setup(sys->capture, 1, &snapshot_cfg, &sys->snapshot_sink);
    ESP_GOTO_ON_FALSE(capture_ret == ESP_CAPTURE_ERR_OK && sys->snapshot_sink != NULL,
                      capture_ret == ESP_CAPTURE_ERR_OK ? ESP_FAIL : capture_result(capture_ret),
                      fail, TAG, "JPEG snapshot sink setup failed: %d", capture_ret);

    ESP_LOGI(TAG, "Configure 'capture': %dx%d RGB565-BE source=%d fps, sink=%d fps, buffers=%d, sinks=%d",
             LED_VISION_FRAME_WIDTH, LED_VISION_FRAME_HEIGHT, LED_VISION_SENSOR_FPS, CONFIG_LED_VISION_FPS,
             LED_VISION_V4L2_BUF_COUNT, sys->snapshot_sink != NULL ? 2 : 1);
    ESP_LOGI(TAG, "Configure 'JPEG snapshot': ready on demand");
    return ESP_OK;

fail:
    close_capture_stream(sys);
    return ret;
}

static inline esp_err_t acquire_frame(led_vision_sys_t *sys, esp_capture_stream_frame_t *frame)
{
    memset(frame, 0, sizeof(*frame));
    frame->stream_type = ESP_CAPTURE_STREAM_TYPE_VIDEO;
    esp_capture_err_t ret = esp_capture_sink_acquire_frame(sys->process_sink, frame, true);
    if (ret == ESP_CAPTURE_ERR_OK) {
        return ESP_OK;
    }
    return ret == ESP_CAPTURE_ERR_NOT_FOUND ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

static inline esp_err_t release_frame(led_vision_sys_t *sys, esp_capture_stream_frame_t *frame)
{
    return capture_result(esp_capture_sink_release_frame(sys->process_sink, frame));
}

static void log_negotiated_capture_format(int fd)
{
    /* Report the negotiated V4L2 FourCC, which may differ from the sink format. */
    struct v4l2_format format = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
    };
    if (ioctl(fd, VIDIOC_G_FMT, &format) != 0) {
        ESP_LOGW(TAG, "VIDIOC_G_FMT diagnostic failed: errno=%d", errno);
        return;
    }

    const struct v4l2_pix_format *pix = &format.fmt.pix;
    ESP_LOGD(TAG, "Capture diagnostic: negotiated FourCC=%c%c%c%c (%" PRIu32 "x%" PRIu32
                  "), bytesperline=%" PRIu32 ", sizeimage=%" PRIu32,
             (char)(pix->pixelformat & 0xff),
             (char)((pix->pixelformat >> 8) & 0xff),
             (char)((pix->pixelformat >> 16) & 0xff),
             (char)((pix->pixelformat >> 24) & 0xff),
             pix->width, pix->height, pix->bytesperline, pix->sizeimage);
}

static esp_err_t open_capture_stream(led_vision_sys_t *sys)
{
    dev_camera_handle_t *camera_handle = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_CAMERA, (void **)&camera_handle);
    ESP_RETURN_ON_FALSE(ret == ESP_OK && camera_handle && camera_handle->dev_path,
                        ESP_FAIL, TAG, "Open capture failed: camera device or path is unavailable");

    ESP_LOGI(TAG, "[ 4 ] Configure esp_capture source %s", camera_handle->dev_path);
    const size_t psram_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ret = configure_capture_stream(sys, camera_handle->dev_path);
    if (ret != ESP_OK) {
        return ret;
    }

    /* Preserve the startup order validated on both S3 and S31: Board Manager
     * initializes the sensor once, then esp_capture owns the first device open
     * and completes stream configuration before this control-only reference is
     * added. Do not reset or replay the sensor format from this second fd. */
    sys->camera_ctrl.fd = open(camera_handle->dev_path, O_RDWR);
    if (sys->camera_ctrl.fd < 0) {
        ESP_LOGE(TAG, "Open camera control failed: device=%s, errno=%d", camera_handle->dev_path, errno);
        close_capture_stream(sys);
        return ESP_FAIL;
    }

    /* esp_capture owns the streaming descriptor and all MMAP queue operations;
     * camera_ctrl.fd is deliberately restricted to sensor controls. */
    const size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGD(TAG, "Call esp_capture configured for %dx%d RGB565X: sensor=%d fps, processing=%d fps",
             LED_VISION_FRAME_WIDTH, LED_VISION_FRAME_HEIGHT,
             LED_VISION_SENSOR_FPS, CONFIG_LED_VISION_FPS);
    ESP_LOGD(TAG, "Capture buffers=%d, PSRAM used=%u, free=%u, largest=%u",
             LED_VISION_V4L2_BUF_COUNT,
             (unsigned)(psram_before >= psram_after ? psram_before - psram_after : 0),
             (unsigned)psram_after,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    return ESP_OK;
}

static void post_frame_signal(led_vision_sys_t *sys)
{
    uint8_t token = 1;
    if (xQueueSend(sys->led_queue, &token, 0) != pdPASS) {
        uint8_t drop;
        (void)xQueueReceive(sys->led_queue, &drop, 0);
        (void)xQueueSend(sys->led_queue, &token, 0);
    }
}

static void camera_task(void *arg)
{
    led_vision_sys_t *sys = (led_vision_sys_t *)arg;
    uint32_t frame_count = 0;
    int64_t last_report_us = esp_timer_get_time();
    uint32_t last_report_frames = 0;
    const uint32_t expected_size = (uint32_t)LED_VISION_FRAME_WIDTH * (uint32_t)LED_VISION_FRAME_HEIGHT * 2U;

    ESP_LOGI(TAG, "Start 'cam2led': task ready");
    while (atomic_load(&sys->running)) {
        esp_capture_stream_frame_t frame;
        esp_err_t acquire_ret = acquire_frame(sys, &frame);
        if (acquire_ret == ESP_ERR_NOT_FOUND) {
            vTaskDelay(1);
            continue;
        }
        if (acquire_ret != ESP_OK) {
            ESP_LOGW(TAG, "Call esp_capture acquire failed: %s", esp_err_to_name(acquire_ret));
            vTaskDelay(MAX(pdMS_TO_TICKS(5), 1U));
            continue;
        }

        if (frame.data != NULL && frame.size > 0 && (uint32_t)frame.size >= expected_size) {
            const uint8_t *rgb565_be = frame.data;
            esp_err_t process_ret = processor_process(sys, rgb565_be);
            if (process_ret == ESP_OK) {
                post_frame_signal(sys);
                frame_count++;
            }  /* Processor already logs any failure. */
        } else {
            ESP_LOGW(TAG, "Acquire 'capture': invalid frame, data=%s, size=%d, expected=%" PRIu32,
                     frame.data != NULL ? "present" : "NULL", frame.size, expected_size);
        }

        esp_err_t release_ret = release_frame(sys, &frame);
        if (release_ret != ESP_OK) {
            ESP_LOGW(TAG, "Call esp_capture release failed: %s", esp_err_to_name(release_ret));
        }

        int64_t now = esp_timer_get_time();
        if (now - last_report_us >= 1000000) {
            uint32_t interval_frames = frame_count - last_report_frames;
            float fps = (float)interval_frames * 1000000.0f / (float)(now - last_report_us);
            ESP_LOGI(TAG, "Status 'cam2led': fps=%.2f, frames=%" PRIu32, fps, frame_count);
            last_report_us = now;
            last_report_frames = frame_count;
        }

        /**
         * camera_task has a higher priority than IDLE1 and can immediately
         * dequeue the next completed DVP buffer.  A taskYIELD() would not run
         * the lower-priority idle task, so block for one tick after every
         * completed frame.  This services the CPU1 task watchdog without
         * changing camera capture or pixel-conversion correctness.
         */
        vTaskDelay(1);
    }
    (void)xSemaphoreGive(sys->cam_stopped);
    vTaskDelete(NULL);
}

static void led_refresh_task(void *arg)
{
    led_vision_sys_t *sys = (led_vision_sys_t *)arg;
    /* Buffers were allocated for the configured IC count during pipeline_open(). */
    esp_ambient_led_sample_t *local = sys->led_local;
    uint8_t *pending_output = sys->pending_output;

    ESP_LOGI(TAG, "Start 'led_refresh': task ready");
    while (atomic_load(&sys->running)) {
        uint8_t token;
        if (xQueueReceive(sys->led_queue, &token, MAX(pdMS_TO_TICKS(100), 1U)) != pdTRUE) {
            continue;
        }
        while (xQueueReceive(sys->led_queue, &token, 0) == pdTRUE) {
        }

        if (sys->led_strip == NULL) {
            continue;
        }
        int n = 0;
        esp_err_t render_ret = processor_render(sys, local, sys->led_num, &n);
        if (render_ret != ESP_OK) {
            continue;
        }
        esp_err_t pixel_ret = ESP_OK;
        for (int i = 0; i < n; i++) {
            const uint8_t out_r = local[i].rgb[0];
            const uint8_t out_g = local[i].rgb[1];
            const uint8_t out_b = local[i].rgb[2];
            pixel_ret = led_strip_set_pixel(sys->led_strip, (uint32_t)i, out_r, out_g, out_b);
            if (pixel_ret != ESP_OK) {
                break;
            }
            pending_output[(size_t)i * 3U + 0U] = out_r;
            pending_output[(size_t)i * 3U + 1U] = out_g;
            pending_output[(size_t)i * 3U + 2U] = out_b;
        }
        for (int i = n; i < sys->led_num && pixel_ret == ESP_OK; i++) {
            pixel_ret = led_strip_set_pixel(sys->led_strip, (uint32_t)i, 0, 0, 0);
            if (pixel_ret != ESP_OK) {
                break;
            }
            pending_output[(size_t)i * 3U + 0U] = 0;
            pending_output[(size_t)i * 3U + 1U] = 0;
            pending_output[(size_t)i * 3U + 2U] = 0;
        }
        if (pixel_ret != ESP_OK) {
            ESP_LOGW(TAG, "Update 'WS2811': frame skipped, pixel update failed (%s)", esp_err_to_name(pixel_ret));
            continue;
        }
        esp_err_t rret = led_strip_refresh(sys->led_strip);
        if (rret != ESP_OK) {
            ESP_LOGW(TAG, "Refresh 'WS2811': frame not published, %s", esp_err_to_name(rret));
        } else {
            /* Readers finish their copy before the old front buffer is reused. */
            (void)xSemaphoreTake(sys->led_state_lock, portMAX_DELAY);
            sys->pending_output = sys->led_state_rgb;
            sys->led_state_rgb = pending_output;
            pending_output = sys->pending_output;
            sys->led_state_led_count = sys->led_num;
            sys->led_state_frame_seq++;
            xSemaphoreGive(sys->led_state_lock);
        }
    }
    (void)xSemaphoreGive(sys->led_stopped);
    vTaskDelete(NULL);
}

static inline TickType_t remaining_timeout_ticks(TickType_t start_ticks, TickType_t total_ticks)
{
    const TickType_t elapsed_ticks = xTaskGetTickCount() - start_ticks;
    return elapsed_ticks >= total_ticks ? 0 : total_ticks - elapsed_ticks;
}

esp_err_t led_vision_pipeline_open(led_vision_sys_t **out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Open pipeline failed: output handle slot is NULL");
    ESP_RETURN_ON_FALSE(*out == NULL, ESP_ERR_INVALID_STATE, TAG, "Open pipeline failed: handle already owned");
    led_vision_sys_t *sys = calloc(1, sizeof(*sys));
    ESP_RETURN_ON_FALSE(sys != NULL, ESP_ERR_NO_MEM, TAG, "Allocate pipeline context failed: out of memory");
    atomic_init(&sys->closing, false);
    atomic_init(&sys->running, false);
    sys->camera_ctrl.fd = -1;
    *out = sys;

    esp_err_t ret = board_init(sys);
    if (ret != ESP_OK) {
        goto fail;
    }
    ret = open_capture_stream(sys);
    if (ret != ESP_OK) {
        goto fail;
    }

    ret = led_vision_camera_ctrl_init(&sys->camera_ctrl);
    if (ret != ESP_OK) {
        goto fail;
    }

    ret = led_vision_camera_ctrl_apply_defaults(&sys->camera_ctrl);
    if (ret != ESP_OK) {
        goto fail;
    }

    ESP_LOGI(TAG, "[ 5 ] Initialize esp_ambient_led");
    ret = processor_init(sys);
    if (ret != ESP_OK) {
        goto fail;
    }

    /* Allocate before task startup so failure cannot masquerade as a running pipeline. */
    sys->led_local = calloc((size_t)sys->led_num, sizeof(*sys->led_local));
    sys->pending_output = calloc((size_t)sys->led_num, 3);
    sys->led_state_rgb = calloc((size_t)sys->led_num, 3);
    if (sys->led_local == NULL || sys->pending_output == NULL || sys->led_state_rgb == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Allocate LED output buffers failed: out of memory, ICs=%d", sys->led_num);
        goto fail;
    }

    sys->led_queue = xQueueCreate(LED_VISION_FRAME_Q_LEN, sizeof(uint8_t));
    if (sys->led_queue == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Create 'led_queue' failed: out of memory, length=%d", LED_VISION_FRAME_Q_LEN);
        goto fail;
    }
    sys->cam_stopped = xSemaphoreCreateBinary();
    if (sys->cam_stopped == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Create 'cam_stopped' semaphore failed: out of memory");
        goto fail;
    }
    sys->led_stopped = xSemaphoreCreateBinary();
    if (sys->led_stopped == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Create 'led_stopped' semaphore failed: out of memory");
        goto fail;
    }
    sys->snapshot_lock = xSemaphoreCreateMutex();
    if (sys->snapshot_lock == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Create 'snapshot_lock' mutex failed: out of memory");
        goto fail;
    }
    sys->led_state_lock = xSemaphoreCreateMutex();
    if (sys->led_state_lock == NULL) {
        ret = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Create 'led_state_lock' mutex failed: out of memory");
        goto fail;
    }
    return ESP_OK;

fail:
    (void)led_vision_pipeline_close(out);
    return ret;
}

esp_err_t led_vision_pipeline_run(led_vision_sys_t *sys)
{
    ESP_RETURN_ON_FALSE(sys != NULL, ESP_ERR_INVALID_ARG, TAG, "Run pipeline failed: context is NULL");
    ESP_RETURN_ON_FALSE(!atomic_load(&sys->closing) && !atomic_load(&sys->running) &&
                            !sys->capture_started && !sys->cam_task_started && !sys->led_task_started &&
                            sys->capture != NULL && sys->camera_ctrl.fd >= 0 && sys->led_queue != NULL &&
                            sys->cam_stopped != NULL && sys->led_stopped != NULL && sys->led_state_lock != NULL &&
                            sys->snapshot_lock != NULL && sys->processor_lock != NULL && sys->update_lock != NULL &&
                            sys->led_local != NULL && sys->pending_output != NULL && sys->led_state_rgb != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "Run pipeline failed: pipeline is not ready or is already running");

    ESP_LOGI(TAG, "[ 6 ] Start tasks 'cam2led' and 'led_refresh'");
    /* Start only when consumers are about to run, avoiding a stale DVP backlog. */
    esp_err_t ret = capture_result(esp_capture_start(sys->capture));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start capture failed: %s", esp_err_to_name(ret));
        return ret;
    }
    sys->capture_started = true;
    log_negotiated_capture_format(sys->camera_ctrl.fd);
    atomic_store(&sys->running, true);
#if CONFIG_FREERTOS_NUMBER_OF_CORES > 1
    const BaseType_t cam_core = LED_VISION_CAM_CORE;
    const BaseType_t led_core = LED_VISION_LED_CORE;
#else
    const BaseType_t cam_core = 0;
    const BaseType_t led_core = 0;
#endif  /* CONFIG_FREERTOS_NUMBER_OF_CORES > 1 */

    BaseType_t ok = xTaskCreatePinnedToCore(led_refresh_task, "led_refresh", 4096, sys, 5, NULL, led_core);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Start 'led_refresh' failed: task allocation failed");
        atomic_store(&sys->running, false);
        return ESP_ERR_NO_MEM;
    }
    sys->led_task_started = true;
    ok = xTaskCreatePinnedToCore(camera_task, "cam2led", 8192, sys, 6, NULL, cam_core);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Start 'cam2led' failed: task allocation failed");
        atomic_store(&sys->running, false);
        return ESP_ERR_NO_MEM;
    }
    sys->cam_task_started = true;

    ESP_LOGI(TAG, "Start 'pipeline': running");
    return ESP_OK;
}

esp_err_t led_vision_pipeline_start_http(led_vision_sys_t *sys, led_vision_web_handle_t http)
{
    ESP_RETURN_ON_FALSE(sys != NULL && http != NULL, ESP_ERR_INVALID_ARG, TAG, "Start HTTP failed: context is NULL");
    ESP_RETURN_ON_FALSE(!atomic_load(&sys->closing) && atomic_load(&sys->running),
                        ESP_ERR_INVALID_STATE, TAG, "Start HTTP failed: pipeline is not running or is closing");
    const led_vision_web_ops_t ops = {
        .ambient = {
            .ctx = sys,
            .get = processor_get_cfg,
            .set = led_vision_pipeline_apply_cfg,
        },
        .pcolor = {
            .ctx = sys,
            .get = processor_get_color_cfg,
            .set = processor_set_color_cfg,
        },
        .camera = {
            .ctx = &sys->camera_ctrl,
            .get = led_vision_camera_ctrl_get,
            .set = led_vision_camera_ctrl_set,
        },
        .snapshot = {
            .ctx = sys,
            .acquire = led_vision_pipeline_snapshot_acquire,
            .release = led_vision_pipeline_snapshot_release,
        },
        .led = {
            .ctx = sys,
            .get = led_vision_pipeline_get_led_state,
        },
    };

    return led_vision_web_start(http, &ops);  /* HTTP start logs failures. */
}

esp_err_t led_vision_pipeline_close(led_vision_sys_t **handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Close pipeline failed: handle slot is NULL");
    if (*handle == NULL) {
        return ESP_OK;
    }
    led_vision_sys_t *sys = *handle;
    ESP_RETURN_ON_FALSE(!atomic_exchange(&sys->closing, true),
                        ESP_ERR_INVALID_STATE, TAG, "Close pipeline failed: already closing");
    esp_err_t ret = ESP_OK;
    const bool was_running = atomic_load(&sys->running);
    const bool wait_for_camera = sys->cam_task_started;
    const bool wait_for_led = sys->led_task_started;
    atomic_store(&sys->running, false);

    if (was_running && sys->led_queue != NULL) {
        post_frame_signal(sys);
    }
    if (wait_for_camera) {
        if (sys->cam_stopped == NULL || xSemaphoreTake(sys->cam_stopped, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGW(TAG, "Stop 'cam2led': timeout, resources retained");
            ret = ESP_ERR_TIMEOUT;
            goto done;
        }
        sys->cam_task_started = false;
    }
    if (wait_for_led) {
        if (sys->led_stopped == NULL || xSemaphoreTake(sys->led_stopped, pdMS_TO_TICKS(1000)) != pdTRUE) {
            ESP_LOGW(TAG, "Stop 'led_refresh': timeout, strip handle retained");
            ret = ESP_ERR_TIMEOUT;
            goto done;
        }
        sys->led_task_started = false;
    }

    /* Consumers are gone before esp_capture invalidates borrowed MMAP frames. */
    close_capture_stream(sys);
    if (sys->camera_ctrl.fd >= 0) {
        close(sys->camera_ctrl.fd);
        sys->camera_ctrl.fd = -1;
    }
    led_vision_camera_ctrl_deinit(&sys->camera_ctrl);
    processor_deinit(sys);
    if (sys->led_queue) {
        vQueueDelete(sys->led_queue);
        sys->led_queue = NULL;
    }
    if (sys->cam_stopped) {
        vSemaphoreDelete(sys->cam_stopped);
        sys->cam_stopped = NULL;
    }
    if (sys->led_stopped) {
        vSemaphoreDelete(sys->led_stopped);
        sys->led_stopped = NULL;
    }
    if (sys->snapshot_lock) {
        vSemaphoreDelete(sys->snapshot_lock);
        sys->snapshot_lock = NULL;
    }
    esp_err_t board_ret = board_deinit(sys);
    ret = board_ret;
    if (ret == ESP_OK) {
        if (sys->led_state_lock != NULL) {
            vSemaphoreDelete(sys->led_state_lock);
        }
        free(sys->led_local);
        free(sys->pending_output);
        free(sys->led_state_rgb);
        free(sys);
        *handle = NULL;
        return ESP_OK;
    }

done:
    atomic_store(&sys->closing, false);
    return ret;
}

esp_err_t led_vision_pipeline_apply_cfg(led_vision_sys_t *sys, const esp_ambient_led_cfg_t *cfg)
{
    ESP_RETURN_ON_FALSE(sys != NULL && cfg != NULL,
                        ESP_ERR_INVALID_ARG, TAG,
                        "Apply ambient configuration failed: context or configuration is NULL");
    ESP_RETURN_ON_FALSE(!atomic_load(&sys->closing) &&
                            sys->update_lock != NULL && sys->processor_lock != NULL && atomic_load(&sys->running),
                        ESP_ERR_INVALID_STATE, TAG,
                        "Apply ambient configuration failed: pipeline is not ready or is closing");
    return processor_apply_cfg(sys, cfg);
}

esp_err_t led_vision_pipeline_snapshot_acquire(led_vision_sys_t *sys,
                                               led_vision_snapshot_t *snapshot,
                                               uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(sys != NULL && snapshot != NULL && timeout_ms > 0,
                        ESP_ERR_INVALID_ARG, TAG, "Capture JPEG snapshot failed: invalid context, output or timeout");
    ESP_RETURN_ON_FALSE(!atomic_load(&sys->closing) &&
                            sys->capture_started && atomic_load(&sys->running) && sys->snapshot_sink != NULL &&
                            sys->snapshot_lock != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "Capture JPEG snapshot failed: snapshot sink is not ready or pipeline is closing");
    memset(snapshot, 0, sizeof(*snapshot));
    TickType_t total_ticks = pdMS_TO_TICKS(timeout_ms);
    if (total_ticks == 0) {
        total_ticks = 1;
    }
    const TickType_t start_ticks = xTaskGetTickCount();
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->snapshot_lock, total_ticks) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Capture JPEG snapshot failed: snapshot lock timed out");

    esp_capture_stream_frame_t frame = {.stream_type = ESP_CAPTURE_STREAM_TYPE_VIDEO};
    uint8_t *copy = NULL;
    size_t jpeg_size = 0;
    bool acquired = false;
    esp_err_t ret = capture_result(esp_capture_sink_enable(sys->snapshot_sink, ESP_CAPTURE_RUN_MODE_ONESHOT));
    if (ret != ESP_OK) {
        goto cleanup;
    }
    ret = ESP_ERR_TIMEOUT;
    while (remaining_timeout_ticks(start_ticks, total_ticks) > 0) {
        esp_capture_err_t capture_ret = esp_capture_sink_acquire_frame(sys->snapshot_sink, &frame, true);
        if (capture_ret == ESP_CAPTURE_ERR_OK) {
            acquired = true;
            ret = ESP_OK;
            break;
        }
        if (capture_ret != ESP_CAPTURE_ERR_NOT_FOUND) {
            ret = capture_result(capture_ret);
            break;
        }
        vTaskDelay(1);
    }
    if (ret != ESP_OK) {
        goto cleanup;
    }
    if (frame.data == NULL || frame.size < 4 || frame.data[0] != 0xff || frame.data[1] != 0xd8) {
        ret = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    jpeg_size = frame.size;
    copy = heap_caps_malloc(jpeg_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    memcpy(copy, frame.data, jpeg_size);

cleanup:
    if (acquired) {
        esp_err_t release_ret = capture_result(esp_capture_sink_release_frame(sys->snapshot_sink, &frame));
        if (ret == ESP_OK) {
            ret = release_ret;
        }
    }
    esp_err_t disable_ret = capture_result(esp_capture_sink_enable(sys->snapshot_sink, ESP_CAPTURE_RUN_MODE_DISABLE));
    if (ret == ESP_OK) {
        ret = disable_ret;
    }
    (void)xSemaphoreGive(sys->snapshot_lock);
    if (ret != ESP_OK) {
        heap_caps_free(copy);
        ESP_LOGE(TAG, "Capture JPEG snapshot failed: %s (disable: %s)",
                 esp_err_to_name(ret), esp_err_to_name(disable_ret));
        return ret;
    }
    snapshot->data = copy;
    snapshot->handle = copy;
    snapshot->size = jpeg_size;
    snapshot->width = LED_VISION_FRAME_WIDTH;
    snapshot->height = LED_VISION_FRAME_HEIGHT;
    return ESP_OK;
}

void led_vision_pipeline_snapshot_release(led_vision_sys_t *sys, led_vision_snapshot_t *snapshot)
{
    (void)sys;
    if (snapshot == NULL || snapshot->handle == NULL) {
        return;
    }
    heap_caps_free(snapshot->handle);
    memset(snapshot, 0, sizeof(*snapshot));
}

esp_err_t led_vision_pipeline_get_led_state(led_vision_sys_t *sys, uint8_t *out_rgb,
                                            size_t capacity, int *led_count,
                                            uint32_t *frame_seq)
{
    ESP_RETURN_ON_FALSE(sys != NULL && out_rgb != NULL && led_count != NULL && frame_seq != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Read LED state failed: context or output is NULL");
    ESP_RETURN_ON_FALSE(!atomic_load(&sys->closing) && atomic_load(&sys->running) &&
                            sys->led_state_lock != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "Read LED state failed: pipeline unavailable");
    ESP_RETURN_ON_FALSE(capacity >= (size_t)sys->led_num * 3U,
                        ESP_ERR_INVALID_SIZE, TAG, "Read LED state failed: output buffer is too small");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(sys->led_state_lock, pdMS_TO_TICKS(200)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Read LED state failed: state lock timed out");
    const int count = sys->led_state_led_count;
    const uint32_t sequence = sys->led_state_frame_seq;
    memcpy(out_rgb, sys->led_state_rgb, (size_t)sys->led_num * 3U);
    xSemaphoreGive(sys->led_state_lock);
    ESP_RETURN_ON_FALSE(count == sys->led_num,
                        ESP_ERR_INVALID_STATE, TAG, "Read LED state failed: no successful output is available");
    *led_count = count;
    *frame_seq = sequence;
    return ESP_OK;
}
