/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_capture_sink.h"
#if CONFIG_ESP_CAPTURE_ENABLE_VIDEO_OVERLAY
#include "esp_capture_text_overlay.h"
#endif  /* CONFIG_ESP_CAPTURE_ENABLE_VIDEO_OVERLAY */
#include "esp_log.h"
#include "esp_service.h"
#include "esp_service_scheduler.h"

#include "capture_service_err.h"
#include "esp_video_capture_service_priv.h"

static const char *TAG = "VIDEO_CAPTURE_OVERLAY";

#define OVERLAY_REDRAW_INTERVAL_MS   900
#define OVERLAY_REDRAW_STOP_WAIT_MS  1000

typedef struct video_capture_overlay_node {
    esp_capture_service_t                   *capture;
    esp_capture_overlay_if_t                *overlay;
    esp_video_capture_service_overlay_cfg_t  cfg;
    char                                    *camera_type;  /*!< Owned copy; cfg.camera_type points here */
    esp_capture_rgn_t                        rgn;
    uint16_t                                 font_size;
    QueueHandle_t                            ctrl_queue;
    TaskHandle_t                             task;
    volatile bool                            task_running;
    bool                                     orphaned;  /*!< Unlinked after a stop timeout; redraw task frees it */
    struct video_capture_overlay_node       *next;
} video_capture_overlay_node_t;

/* One critical section for every capture's overlay list and for handing a busy node to its redraw task.
   Never held across a delay or a heap call. */
static portMUX_TYPE s_overlay_lock = portMUX_INITIALIZER_UNLOCKED;

static void free_overlay_node(video_capture_overlay_node_t *node)
{
    if (node->overlay != NULL) {
        if (node->overlay->close != NULL) {
            node->overlay->close(node->overlay);
        }
        free(node->overlay);
    }
    if (node->ctrl_queue != NULL) {
        vQueueDelete(node->ctrl_queue);
    }
    free(node->camera_type);
    free(node);
}

#if CONFIG_ESP_CAPTURE_ENABLE_VIDEO_OVERLAY
static uint16_t prefer_font_size(uint16_t width, uint16_t height)
{
    /* Sized for timestamp like "YYYY-MM-DD HH:MM:SS" (~19 glyphs) on real capture. */
    uint16_t short_edge = width < height ? width : height;
    if (short_edge >= 720) {
        return 32;
    }
    if (short_edge >= 480) {
        return 24;
    }
    if (short_edge >= 360) {
        return 24;
    }
    return 16;
}

static bool font_size_exists(uint16_t font_size)
{
    switch (font_size) {
#if CONFIG_ESP_PAINTER_BASIC_FONT_12
        case 12:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_12 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_16
        case 16:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_16 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_20
        case 20:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_20 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_24
        case 24:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_24 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_28
        case 28:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_28 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_32
        case 32:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_32 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_36
        case 36:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_36 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_40
        case 40:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_40 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_44
        case 44:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_44 */
#if CONFIG_ESP_PAINTER_BASIC_FONT_48
        case 48:
            return true;
#endif  /* CONFIG_ESP_PAINTER_BASIC_FONT_48 */
        default:
            return false;
    }
}

static esp_err_t get_default_font_size(uint16_t *font_size)
{
    /* Prefer 24 for timestamp readability; then nearest compiled-in sizes. */
    static const uint16_t candidates[] = {24, 28, 20, 32, 16, 36, 12, 40, 44, 48};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (font_size_exists(candidates[i])) {
            *font_size = candidates[i];
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t resolve_font_size(uint16_t preferred, uint16_t *font_size)
{
    if (font_size_exists(preferred)) {
        *font_size = preferred;
        return ESP_OK;
    }
    esp_err_t ret = get_default_font_size(font_size);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "No text overlay font size is enabled in menuconfig");
        return ret;
    }
    ESP_LOGW(TAG, "Font size %u not compiled in, fallback to %u", preferred, *font_size);
    return ESP_OK;
}

static uint16_t text_width_limit(uint16_t width, uint16_t font_size)
{
    uint16_t max_width = width > 32 ? width - 32 : width;
    uint16_t preferred = font_size * 24;
    return preferred < max_width ? preferred : max_width;
}

static esp_err_t calc_overlay_region(const esp_media_video_info_t *video,
                                     uint8_t line_num, esp_capture_rgn_t *rgn, uint16_t *font_size)
{
    esp_err_t ret = resolve_font_size(prefer_font_size(video->width, video->height), font_size);
    if (ret != ESP_OK) {
        return ret;
    }
    uint16_t pad = *font_size / 2;
    if (pad < 4) {
        pad = 4;
    }
    rgn->x = pad;
    rgn->y = pad;
    rgn->width = text_width_limit(video->width, *font_size);
    rgn->height = (uint16_t)(pad * 2 + *font_size * line_num);
    if (rgn->width > video->width) {
        rgn->width = video->width;
    }
    if (rgn->height > video->height) {
        rgn->height = video->height;
    }
    return ESP_OK;
}

/* Frame size the overlay is mixed on. With more than one video stream apply_setup shares the overlay
   on the source pipeline, whose resolution esp_capture negotiates from the per-axis maximum of all
   video sinks, so size the text for that frame rather than for the first stream. */
static void overlay_frame_info(const esp_video_capture_service_setup_t *cfg,
                               const esp_video_capture_service_stream_cfg_t *stream_cfg,
                               esp_media_video_info_t *frame)
{
    *frame = stream_cfg->video_info;
    uint16_t video_stream_num = 0;
    esp_media_video_info_t max_info = stream_cfg->video_info;
    for (uint16_t i = 0; i < cfg->stream_num; i++) {
        const esp_media_video_info_t *video = &cfg->streams[i].video_info;
        if (video->codec == 0 || video->width == 0 || video->height == 0) {
            continue;
        }
        video_stream_num++;
        if (video->width > max_info.width) {
            max_info.width = video->width;
        }
        if (video->height > max_info.height) {
            max_info.height = video->height;
        }
    }
    if (video_stream_num > 1) {
        *frame = max_info;
    }
}

static const esp_video_capture_service_stream_cfg_t *find_overlay_stream(const esp_video_capture_service_setup_t *cfg,
                                                                         uint16_t *out_stream_idx)
{
    for (uint16_t i = 0; i < cfg->stream_num; i++) {
        const esp_video_capture_service_stream_cfg_t *stream = &cfg->streams[i];
        if (stream->enabled && stream->video_info.codec != 0 &&
            stream->video_info.width > 0 && stream->video_info.height > 0) {
            *out_stream_idx = i;
            return stream;
        }
    }
    return NULL;
}

static uint8_t overlay_line_num(const esp_video_capture_service_overlay_cfg_t *cfg)
{
    uint8_t lines = 0;
    if (cfg->show_camera_type) {
        lines++;
    }
    if (cfg->show_datetime) {
        lines++;
    }
    return lines;
}

static esp_err_t draw_overlay_text(esp_capture_overlay_if_t *overlay,
                                   const esp_video_capture_service_overlay_cfg_t *cfg,
                                   const esp_capture_rgn_t *rgn,
                                   uint16_t font_size)
{
    esp_capture_rgn_t clear_rgn = {
        .x = 0,
        .y = 0,
        .width = rgn->width,
        .height = rgn->height,
    };
    const uint8_t trans_rgb[] = {0, 255, 0};
    esp_err_t ret = capture_err_to_esp(overlay->set_trans_color(overlay, trans_rgb));
    if (ret != ESP_OK) {
        return ret;
    }
    ret = capture_err_to_esp(esp_capture_text_overlay_draw_start(overlay));
    if (ret != ESP_OK) {
        return ret;
    }
    ret = capture_err_to_esp(esp_capture_text_overlay_clear(overlay, &clear_rgn, COLOR_RGB565_GREEN));
    if (ret == ESP_OK) {
        esp_capture_text_overlay_draw_info_t font_info = {
            .color = COLOR_RGB565_WHITE,
            .font_size = font_size,
            .x = 0,
            .y = 0,
        };
        const char *camera_type = cfg->camera_type ? cfg->camera_type : "Espressif";
        if (cfg->show_camera_type) {
            ret = capture_err_to_esp(esp_capture_text_overlay_draw_text_fmt(overlay, &font_info,
                                                                            "%s", camera_type));
            font_info.y += font_size;
        }
        if (ret == ESP_OK && cfg->show_datetime) {
            struct timeval tv = {0};
            struct tm timeinfo = {0};
            gettimeofday(&tv, NULL);
            localtime_r(&tv.tv_sec, &timeinfo);
            ret = capture_err_to_esp(esp_capture_text_overlay_draw_text_fmt(overlay, &font_info,
                                                                            "%04d-%02d-%02d %02d:%02d:%02d",
                                                                            timeinfo.tm_year + 1900,
                                                                            timeinfo.tm_mon + 1,
                                                                            timeinfo.tm_mday,
                                                                            timeinfo.tm_hour,
                                                                            timeinfo.tm_min,
                                                                            timeinfo.tm_sec));
        }
    }
    esp_err_t finish_ret = capture_err_to_esp(esp_capture_text_overlay_draw_finished(overlay));
    return ret == ESP_OK ? finish_ret : ret;
}

static bool overlay_capture_running(esp_capture_service_t *capture)
{
    esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
    return capture != NULL &&
           esp_service_get_state(ESP_SERVICE_BASE(capture), &state) == ESP_OK &&
           state == ESP_SERVICE_STATE_RUNNING;
}

static void overlay_redraw_task(void *arg)
{
    video_capture_overlay_node_t *node = (video_capture_overlay_node_t *)arg;
    uint8_t cmd = 0;
    while (xQueueReceive(node->ctrl_queue, &cmd, pdMS_TO_TICKS(OVERLAY_REDRAW_INTERVAL_MS)) != pdTRUE) {
        if (!overlay_capture_running(node->capture)) {
            continue;
        }
        esp_err_t ret = draw_overlay_text(node->overlay, &node->cfg, &node->rgn, node->font_size);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Overlay redraw failed: %s", esp_err_to_name(ret));
        }
    }
    portENTER_CRITICAL(&s_overlay_lock);
    bool orphaned = node->orphaned;
    node->task_running = false;
    portEXIT_CRITICAL(&s_overlay_lock);
    /* Cleanup gave up waiting and left the node to this task; nothing else references it now */
    if (orphaned) {
        free_overlay_node(node);
    }
    vTaskDelete(NULL);
}

static esp_err_t start_overlay_redraw(video_capture_overlay_node_t *node)
{
    if (node == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!node->cfg.show_datetime || node->task != NULL) {
        return ESP_OK;
    }
    node->ctrl_queue = xQueueCreate(1, sizeof(uint8_t));
    if (node->ctrl_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const char *service_name = NULL;
    (void)esp_service_get_name(ESP_SERVICE_BASE(node->capture), &service_name);
    esp_service_thread_cfg_t default_cfg = {
        .stack_size = 4 * 1024,
        .priority = 5,
        .core_id = ESP_SERVICE_THREAD_CORE_NO_AFFINITY,
    };
    esp_service_thread_cfg_t task_cfg = default_cfg;
    esp_service_thread_request_t request = {
        .service_name = service_name ? service_name : ESP_VIDEO_CAPTURE_SERVICE_NAME,
        .thread_name = ESP_VIDEO_CAPTURE_TASK_OVL_REDRAW,
    };
    esp_err_t ret = esp_service_scheduler_get_thread_cfg(&request, &default_cfg, &task_cfg);
    if (ret != ESP_OK) {
        vQueueDelete(node->ctrl_queue);
        node->ctrl_queue = NULL;
        return ret;
    }
    portENTER_CRITICAL(&s_overlay_lock);
    node->task_running = true;
    portEXIT_CRITICAL(&s_overlay_lock);
    BaseType_t ok = xTaskCreatePinnedToCore(overlay_redraw_task,
                                            ESP_VIDEO_CAPTURE_TASK_OVL_REDRAW,
                                            task_cfg.stack_size,
                                            node,
                                            task_cfg.priority,
                                            &node->task,
                                            task_cfg.core_id < 0 ? tskNO_AFFINITY : task_cfg.core_id);
    if (ok != pdPASS) {
        portENTER_CRITICAL(&s_overlay_lock);
        node->task_running = false;
        portEXIT_CRITICAL(&s_overlay_lock);
        vQueueDelete(node->ctrl_queue);
        node->ctrl_queue = NULL;
        node->task = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t stop_overlay_redraw(video_capture_overlay_node_t *node)
{
    if (node == NULL || node->task == NULL) {
        return ESP_OK;
    }
    uint8_t cmd = 1;
    xQueueOverwrite(node->ctrl_queue, &cmd);
    uint16_t wait_ms = 0;
    bool running = true;
    while (running && wait_ms < OVERLAY_REDRAW_STOP_WAIT_MS) {
        portENTER_CRITICAL(&s_overlay_lock);
        running = node->task_running;
        portEXIT_CRITICAL(&s_overlay_lock);
        if (!running) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        wait_ms += 10;
    }
    if (node->task_running) {
        ESP_LOGE(TAG, "Overlay stop timeout");
        return ESP_ERR_TIMEOUT;
    }
    node->task = NULL;
    if (node->ctrl_queue != NULL) {
        vQueueDelete(node->ctrl_queue);
        node->ctrl_queue = NULL;
    }
    return ESP_OK;
}

static esp_err_t register_overlay(esp_capture_service_t *capture,
                                  esp_capture_overlay_if_t *overlay,
                                  const esp_video_capture_service_overlay_cfg_t *cfg,
                                  const esp_capture_rgn_t *rgn,
                                  uint16_t font_size,
                                  video_capture_overlay_node_t **out_node)
{
    video_capture_overlay_node_t *node = calloc(1, sizeof(*node));
    if (node == NULL) {
        return ESP_ERR_NO_MEM;
    }
    /* The redraw task reads camera_type long after apply returns; do not borrow the caller's string. */
    if (cfg->camera_type != NULL) {
        node->camera_type = strdup(cfg->camera_type);
        if (node->camera_type == NULL) {
            free(node);
            return ESP_ERR_NO_MEM;
        }
    }
    node->capture = capture;
    node->overlay = overlay;
    node->cfg = *cfg;
    node->cfg.camera_type = node->camera_type;
    node->rgn = *rgn;
    node->font_size = font_size;
    esp_video_capture_service_ctx_t *ctx = esp_video_capture_service_ctx_find(capture);
    if (ctx == NULL) {
        free(node->camera_type);
        free(node);
        return ESP_ERR_NOT_SUPPORTED;
    }
    portENTER_CRITICAL(&s_overlay_lock);
    node->next = ctx->overlay_list;
    ctx->overlay_list = node;
    portEXIT_CRITICAL(&s_overlay_lock);
    *out_node = node;
    return ESP_OK;
}

/* Drop a node whose overlay never reached a sink; the caller still owns and frees the overlay. */
static void unregister_overlay(video_capture_overlay_node_t *node)
{
    esp_video_capture_service_ctx_t *ctx = esp_video_capture_service_ctx_find(node->capture);
    if (ctx != NULL) {
        portENTER_CRITICAL(&s_overlay_lock);
        for (video_capture_overlay_node_t **cur = &ctx->overlay_list; *cur != NULL; cur = &(*cur)->next) {
            if (*cur == node) {
                *cur = node->next;
                break;
            }
        }
        portEXIT_CRITICAL(&s_overlay_lock);
    }
    free(node->camera_type);
    free(node);
}

esp_err_t esp_video_capture_service_check_overlay(const esp_video_capture_service_setup_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t line_num = overlay_line_num(&cfg->overlay);
    if (!cfg->overlay.enabled || line_num == 0) {
        return ESP_OK;
    }
    uint16_t stream_idx = 0;
    const esp_video_capture_service_stream_cfg_t *stream_cfg = find_overlay_stream(cfg, &stream_idx);
    if (stream_cfg == NULL) {
        ESP_LOGE(TAG, "Overlay needs an enabled video stream");
        return ESP_ERR_INVALID_ARG;
    }
    esp_capture_rgn_t rgn = {0};
    uint16_t font_size = 0;
    esp_media_video_info_t frame = {0};
    overlay_frame_info(cfg, stream_cfg, &frame);
    return calc_overlay_region(&frame, line_num, &rgn, &font_size);
}

esp_err_t esp_video_capture_service_apply_overlay(esp_capture_service_t *capture,
                                                  const esp_video_capture_service_setup_t *cfg)
{
    if (capture == NULL || cfg == NULL || !cfg->overlay.enabled) {
        return ESP_OK;
    }
    if (esp_video_capture_service_ctx_find(capture) == NULL) {
        ESP_LOGE(TAG, "Template overlay requires esp_video_capture_service_create");
        return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t line_num = overlay_line_num(&cfg->overlay);
    if (line_num == 0) {
        return ESP_OK;
    }

    uint16_t stream_idx = 0;
    const esp_video_capture_service_stream_cfg_t *stream_cfg = find_overlay_stream(cfg, &stream_idx);
    if (stream_cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_capture_rgn_t rgn = {0};
    uint16_t font_size = 0;
    esp_media_video_info_t frame = {0};
    overlay_frame_info(cfg, stream_cfg, &frame);
    esp_err_t ret = calc_overlay_region(&frame, line_num, &rgn, &font_size);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to select overlay font ret=%s", esp_err_to_name(ret));
        return ret;
    }
    esp_capture_overlay_if_t *overlay = esp_capture_new_text_overlay(&rgn);
    if (overlay == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ret = capture_err_to_esp(overlay->open(overlay));
    if (ret == ESP_OK) {
        ret = draw_overlay_text(overlay, &cfg->overlay, &rgn, font_size);
    }
    esp_capture_sink_handle_t sink = NULL;
    if (ret == ESP_OK) {
        ret = esp_capture_service_get_sink_handle(capture, stream_idx, &sink);
    }
    /* Track the overlay before the sink can reference it: once added, the sink keeps using it until
       the capture is torn down, so from then on only esp_video_capture_service_cleanup_overlays frees it. */
    video_capture_overlay_node_t *node = NULL;
    if (ret == ESP_OK) {
        ret = register_overlay(capture, overlay, &cfg->overlay, &rgn, font_size, &node);
    }
    if (ret == ESP_OK) {
        ret = capture_err_to_esp(esp_capture_sink_add_overlay(sink, overlay));
        if (ret != ESP_OK) {
            unregister_overlay(node);
            node = NULL;
        }
    }
    if (node == NULL) {
        if (overlay->close != NULL) {
            overlay->close(overlay);
        }
        free(overlay);
        ESP_LOGE(TAG, "Failed to apply overlay ret=%s", esp_err_to_name(ret));
        return ret;
    }
    ret = capture_err_to_esp(esp_capture_sink_enable_overlay(sink, true));
    if (ret != ESP_OK) {
        /* Keep the sink from mixing it; the overlay stays registered and is freed at capture teardown. */
        (void)esp_capture_sink_enable_overlay(sink, false);
        ESP_LOGE(TAG, "Failed to enable overlay ret=%s", esp_err_to_name(ret));
    }
    return ret;
}

static int collect_capture_overlays(esp_video_capture_service_ctx_t *ctx,
                                    video_capture_overlay_node_t **out, int max_nodes)
{
    int count = 0;
    portENTER_CRITICAL(&s_overlay_lock);
    for (video_capture_overlay_node_t *node = ctx->overlay_list; node != NULL && count < max_nodes;
         node = node->next) {
        out[count++] = node;
    }
    portEXIT_CRITICAL(&s_overlay_lock);
    return count;
}

esp_err_t esp_video_capture_service_overlay_enable_redraw(esp_capture_service_t *capture, bool enable)
{
    if (capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid capture");
    }
    esp_video_capture_service_ctx_t *ctx = esp_video_capture_service_ctx_find(capture);
    if (ctx == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_SUPPORTED, "Template overlay belongs to esp_video_capture_service_create");
    }
    video_capture_overlay_node_t *nodes[ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM];
    int count = collect_capture_overlays(ctx, nodes, ESP_VIDEO_CAPTURE_SERVICE_MAX_STREAM_NUM);
    bool found = count > 0;
    esp_err_t ret = ESP_OK;
    for (int i = 0; i < count; i++) {
        esp_err_t op_ret = enable ? start_overlay_redraw(nodes[i]) : stop_overlay_redraw(nodes[i]);
        if (op_ret != ESP_OK && ret == ESP_OK) {
            ret = op_ret;
        }
    }
    if (!found && enable) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_FOUND, "Overlay not found");
    }
    if (ret != ESP_OK) {
        CAPTURE_SERVICE_RET_FOR(ret, "Failed to %s redraw", enable ? "enable" : "disable");
    }
    return ESP_OK;
}
#else
esp_err_t esp_video_capture_service_apply_overlay(esp_capture_service_t *capture,
                                                  const esp_video_capture_service_setup_t *cfg)
{
    (void)capture;
    return (cfg != NULL && cfg->overlay.enabled) ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t esp_video_capture_service_check_overlay(const esp_video_capture_service_setup_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return cfg->overlay.enabled ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t esp_video_capture_service_overlay_enable_redraw(esp_capture_service_t *capture, bool enable)
{
    if (capture == NULL) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_INVALID_ARG, "Invalid capture");
    }
    if (enable) {
        CAPTURE_SERVICE_RET_FOR(ESP_ERR_NOT_SUPPORTED, "Overlay support disabled");
    }
    return ESP_OK;
}
#endif  /* CONFIG_ESP_CAPTURE_ENABLE_VIDEO_OVERLAY */

esp_err_t esp_video_capture_service_cleanup_overlays(esp_capture_service_t *capture)
{
    if (capture == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_video_capture_service_ctx_t *ctx = esp_video_capture_service_ctx_find(capture);
    if (ctx == NULL) {
        return ESP_OK;
    }
    (void)esp_video_capture_service_overlay_enable_redraw(capture, false);
    video_capture_overlay_node_t *removed = NULL;
    portENTER_CRITICAL(&s_overlay_lock);
    video_capture_overlay_node_t **cur = &ctx->overlay_list;
    while (*cur != NULL) {
        video_capture_overlay_node_t *node = *cur;
        *cur = node->next;
        node->next = removed;
        removed = node;
    }
    portEXIT_CRITICAL(&s_overlay_lock);
    while (removed != NULL) {
        video_capture_overlay_node_t *node = removed;
        removed = node->next;
        node->next = NULL;
        if (node->task != NULL) {
            /* Redraw stop timed out. The task may still draw into this overlay, so it frees the node. */
            bool handed_over = false;
            portENTER_CRITICAL(&s_overlay_lock);
            if (node->task_running) {
                node->orphaned = true;
                handed_over = true;
            }
            portEXIT_CRITICAL(&s_overlay_lock);
            if (handed_over) {
                ESP_LOGW(TAG, "Overlay redraw task still busy, it releases the overlay on exit");
                continue;
            }
        }
        free_overlay_node(node);
    }
    return ESP_OK;
}
