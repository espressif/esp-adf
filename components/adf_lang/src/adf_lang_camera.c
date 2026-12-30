/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>
#include <sys/param.h>

#include "esp_check.h"

#include "esp_board_manager.h"
#include "esp_video_capture_service_setup.h"
#include "esp_video_player_service_setup.h"

#include "adf_lang_board.h"
#include "adf_lang_capture.h"
#include "adf_lang_core.h"

#define PREVIEW_WIDTH   320
#define PREVIEW_HEIGHT  240
#define PREVIEW_FPS     10
#define PREVIEW_CODECS  (ADF_LANG_CODEC_VIDEO_DEC | ADF_LANG_CODEC_VIDEO_ENC)

/**
 * @brief  Camera preview resources retained until close succeeds
 */
typedef struct {
    adf_lang_board_lease_t            lcd;      /*!< Display lease */
    adf_lang_board_lease_t            light;    /*!< Backlight lease */
    adf_lang_board_lease_t            camera;   /*!< Camera device lease */
    esp_capture_service_t            *capture;  /*!< Native camera capture service */
    esp_player_service_t             *player;   /*!< Native player rendering the preview */
    esp_video_render_stream_handle_t  stream;   /*!< Video renderer stream */
    adf_lang_cleanup_entry_t          cleanup;  /*!< Deferred rollback entry */
} preview_t;

static const char *TAG = "ADF_CAMERA";

static esp_err_t preview_close(void *handle)
{
    preview_t *p = handle;
    if (p->capture) {
        ESP_RETURN_ON_ERROR(esp_capture_service_destroy(p->capture), TAG, "Close capture");
        p->capture = NULL;
    }
    if (p->stream) {
        if (esp_video_render_stream_close(p->stream) != ESP_VIDEO_RENDER_ERR_OK) {
            return ESP_FAIL;
        }
        p->stream = NULL;
    }
    if (p->player) {
        ESP_RETURN_ON_ERROR(esp_player_service_destroy(p->player), TAG, "Close display");
        p->player = NULL;
    }
    adf_lang_board_lease_t *leases[] = {&p->camera, &p->light, &p->lcd};
    ESP_RETURN_ON_ERROR(adf_lang_board_release_leases(leases, sizeof(leases) / sizeof(leases[0])), TAG,
                        "Release preview devices");
    adf_lang_core_release(PREVIEW_CODECS);
    free(p);
    return ESP_OK;
}

static esp_err_t preview_open(preview_t *p)
{
    ESP_RETURN_ON_ERROR(adf_lang_board_acquire_display(true, &p->lcd, &p->light), TAG, "Open display");
    ESP_RETURN_ON_ERROR(adf_lang_board_acquire_lease(ESP_BOARD_DEVICE_NAME_CAMERA, true, &p->camera),
                        TAG, "Open camera");

    // Keep the microphone, DAC and SD card free. No audio track or muxer is required.
    esp_video_capture_service_setup_t input = {.stream_num = 1, .fb_num = 3};
    input.streams[0].enabled = true;
    input.streams[0].video_info = (esp_media_video_info_t) {
        .codec = ESP_CAPTURE_FMT_ID_RGB565,
        .width = PREVIEW_WIDTH,
        .height = PREVIEW_HEIGHT,
        .fps = PREVIEW_FPS,
    };
    esp_video_capture_service_cfg_t camera_cfg = ESP_VIDEO_CAPTURE_SERVICE_CFG_DEFAULT();
    camera_cfg.video_only = true;
    ESP_RETURN_ON_ERROR(esp_video_capture_service_create(&camera_cfg, &p->capture), TAG, "Create capture");
    ESP_RETURN_ON_ERROR(esp_video_capture_service_apply_setup(p->capture, &input), TAG, "Configure camera");

    esp_video_player_service_cfg_t cfg = ESP_VIDEO_PLAYER_SERVICE_CFG_DEFAULT();
    cfg.max_stream_num = 1;
    cfg.render_fps = PREVIEW_FPS;
    esp_video_player_service_setup_t output = {.display_dev_name = ESP_BOARD_DEVICE_NAME_DISPLAY_LCD};
    ESP_RETURN_ON_ERROR(esp_video_player_service_create(&cfg, &p->player), TAG, "Create display");
    ESP_RETURN_ON_ERROR(esp_video_player_service_apply_setup(p->player, &output), TAG, "Configure LCD");
    esp_player_service_info_t info = {0};
    ESP_RETURN_ON_ERROR(esp_player_service_get_info(p->player, &info), TAG, "Get renderer");
    esp_video_render_disp_info_t disp = {0};
    ESP_RETURN_ON_FALSE(info.video_render &&
                            esp_video_render_get_display_info(info.video_render, &disp) == ESP_VIDEO_RENDER_ERR_OK &&
                            disp.width && disp.height, ESP_ERR_INVALID_STATE, TAG, "Get display size");
    esp_video_render_stream_info_t stream = {
        .info = {.format = ESP_VIDEO_RENDER_FORMAT_RGB565, .width = PREVIEW_WIDTH, .height = PREVIEW_HEIGHT},
    };
    ESP_RETURN_ON_FALSE(esp_video_render_stream_open(info.video_render, &stream, &p->stream) == ESP_VIDEO_RENDER_ERR_OK,
                        ESP_FAIL, TAG, "Open RGB stream");
    // Fit the 4:3 image without stretching it on a widescreen or portrait LCD.
    unsigned unit = MIN(disp.width / 4, disp.height / 3);
    esp_video_render_rect_t rect = {
        .x = (disp.width - 4 * unit) / 2,
        .y = (disp.height - 3 * unit) / 2,
        .width = 4 * unit,
        .height = 3 * unit,
    };
    ESP_RETURN_ON_FALSE(esp_video_render_stream_set_disp_rect(p->stream, &rect) == ESP_VIDEO_RENDER_ERR_OK,
                        ESP_FAIL, TAG, "Set preview area");
    ESP_RETURN_ON_ERROR(esp_service_start(ESP_SERVICE_BASE(p->player)), TAG, "Start display");
    return esp_service_start(ESP_SERVICE_BASE(p->capture));
}

static esp_err_t preview_frame(preview_t *p, bool first)
{
    esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
    esp_err_t ret = esp_capture_service_acquire_frame(p->capture, 0, &frame, 3000);
    if (ret == ESP_ERR_TIMEOUT && first) {
        // A cold sensor can still be starting. No frame is owned on timeout.
        ESP_LOGW(TAG, "Waiting for the first camera frame again");
        ret = esp_capture_service_acquire_frame(p->capture, 0, &frame, 3000);
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "Read camera");
    esp_video_render_frame_t rgb = {
        .format = ESP_VIDEO_RENDER_FORMAT_RGB565,
        .width = PREVIEW_WIDTH,
        .height = PREVIEW_HEIGHT,
        .data = frame.data,
        .size = frame.size,
    };
    // The synchronous stream consumes the pixels before the capture buffer is returned.
    bool valid = frame.data && frame.size == PREVIEW_WIDTH * PREVIEW_HEIGHT * 2;
    bool shown = valid && esp_video_render_stream_write(p->stream, &rgb) == ESP_VIDEO_RENDER_ERR_OK;
    ESP_RETURN_ON_ERROR(esp_capture_service_release_frame(p->capture, 0, &frame), TAG, "Return frame");
    ESP_RETURN_ON_FALSE(shown, ESP_FAIL, TAG, "Write LCD frame");
    return ESP_OK;
}

esp_err_t adf_lang_camera_preview(uint16_t frames)
{
    if (frames == 0) {
        ESP_LOGE(TAG, "Preview failed: zero frames requested");
        return ESP_ERR_INVALID_ARG;
    }
    (void)adf_lang_core_reap_cleanup();
    preview_t *p = calloc(1, sizeof(*p));
    if (!p) {
        ESP_LOGE(TAG, "Preview failed: no memory for session");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = adf_lang_core_acquire(PREVIEW_CODECS);
    if (ret != ESP_OK) {
        free(p);
        return ret;
    }
    ret = preview_open(p);
    for (unsigned i = 0; ret == ESP_OK && i < frames; ++i) {
        ret = preview_frame(p, i == 0);
    }
    esp_err_t close_ret = preview_close(p);
    if (close_ret != ESP_OK) {
        adf_lang_core_defer_cleanup(&p->cleanup, p, preview_close);
    }
    return ret == ESP_OK ? close_ret : ret;
}
