/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "sdkconfig.h"

#if CONFIG_XIAOZHI_ENABLE_CAMERA

#include <stdlib.h>
#include <string.h>

#ifdef CONFIG_ESP_BOARD_DEV_CAMERA_SUPPORT
#include "dev_camera.h"
#endif  /* CONFIG_ESP_BOARD_DEV_CAMERA_SUPPORT */
#include "esp_board_manager_includes.h"
#include "esp_capture_service.h"
#include "esp_capture_service_setup.h"
#include "esp_capture_types.h"
#include "esp_capture_video_v4l2_src.h"
#include "esp_log.h"
#include "esp_media_service.h"
#include "esp_service.h"
#include "esp_video_enc_default.h"

#include "app_camera.h"

static const char *TAG = "APP_CAMERA";

typedef struct {
    esp_capture_service_t      *cap;
    esp_capture_video_src_if_t *video_src;
    bool                        started;
    bool                        enc_registered;
    bool                        camera_inited;
} camera_resources_t;

static camera_resources_t s_retained;

static bool jpeg_is_complete(const uint8_t *data, size_t size)
{
    return data != NULL && size >= 4 && data[0] == 0xFF && data[1] == 0xD8 &&
           data[size - 2] == 0xFF && data[size - 1] == 0xD9;
}

static esp_err_t release_camera_resources(camera_resources_t *res)
{
    if (res->cap != NULL) {
        if (res->started) {
            esp_err_t stop_ret = esp_service_stop(ESP_SERVICE_BASE(res->cap));
            if (stop_ret != ESP_OK) {
                ESP_LOGE(TAG, "Stop video capture failed: %s; retaining camera resources",
                         esp_err_to_name(stop_ret));
                return stop_ret;
            }
            res->started = false;
        }
        esp_err_t destroy_ret = esp_capture_service_destroy(res->cap);
        if (destroy_ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy video capture failed: %s; retaining camera resources",
                     esp_err_to_name(destroy_ret));
            return destroy_ret;
        }
        res->cap = NULL;
    }
    if (res->video_src != NULL) {
        free(res->video_src);
        res->video_src = NULL;
    }
    if (res->enc_registered) {
        esp_video_enc_unregister_default();
        res->enc_registered = false;
    }
    if (res->camera_inited) {
        (void)esp_board_manager_deinit_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
        res->camera_inited = false;
    }
    return ESP_OK;
}

esp_err_t app_camera_capture_jpeg(uint8_t **out_data, size_t *out_size)
{
    if (out_data == NULL || out_size == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = NULL;
    *out_size = 0;
#ifndef CONFIG_ESP_BOARD_DEV_CAMERA_SUPPORT
    ESP_LOGE(TAG, "Capture JPEG failed: camera support is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#else
    if (!esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_CAMERA)) {
        ESP_LOGE(TAG, "Capture JPEG failed: board has no camera");
        return ESP_ERR_NOT_FOUND;
    }

    if (s_retained.cap != NULL || s_retained.video_src != NULL ||
        s_retained.enc_registered || s_retained.camera_inited) {
        esp_err_t retry_ret = release_camera_resources(&s_retained);
        if (retry_ret != ESP_OK) {
            return retry_ret;
        }
    }

    camera_resources_t res = {0};
    esp_err_t ret = esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_CAMERA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Init camera failed: %s", esp_err_to_name(ret));
        return ret;
    }
    res.camera_inited = true;

    dev_camera_handle_t *cam_handle = NULL;
    ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_CAMERA, (void **)&cam_handle);
    if (ret != ESP_OK || cam_handle == NULL || cam_handle->dev_path == NULL) {
        ESP_LOGE(TAG, "Get camera handle failed: %s",
                 ret != ESP_OK ? esp_err_to_name(ret) : "device path unavailable");
        if (ret == ESP_OK) {
            ret = ESP_ERR_NOT_FOUND;
        }
        goto done;
    }

    if (esp_video_enc_register_default() != ESP_VC_ERR_OK) {
        ESP_LOGE(TAG, "Register video encoders failed");
        ret = ESP_FAIL;
        goto done;
    }
    res.enc_registered = true;

    esp_capture_video_v4l2_src_cfg_t v4l2_cfg = {
        .buf_count = 2,
    };
    strncpy(v4l2_cfg.dev_name, cam_handle->dev_path, sizeof(v4l2_cfg.dev_name) - 1);
    v4l2_cfg.dev_name[sizeof(v4l2_cfg.dev_name) - 1] = '\0';
    res.video_src = esp_capture_new_video_v4l2_src(&v4l2_cfg);
    if (res.video_src == NULL) {
        ESP_LOGE(TAG, "Create V4L2 source failed: no memory");
        ret = ESP_ERR_NO_MEM;
        goto done;
    }

    esp_capture_video_info_t default_fmt = {0};
    if (res.video_src->get_default_format == NULL ||
        res.video_src->get_default_format(res.video_src, &default_fmt) != ESP_CAPTURE_ERR_OK) {
        ESP_LOGE(TAG, "Open camera source failed");
        ret = ESP_FAIL;
        goto done;
    }

    /* Use esp_capture_service directly so snapshot capture never touches the active mic ADC. */
    esp_capture_service_cfg_t cap_cfg = {
        .name = "app_camera",
        .max_stream_num = 1,
    };
    ret = esp_capture_service_create(&cap_cfg, &res.cap);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Create video capture failed: %s", esp_err_to_name(ret));
        goto done;
    }

    esp_capture_service_setup_t *setup = esp_capture_service_setup_create(&cap_cfg);
    if (setup == NULL) {
        ESP_LOGE(TAG, "Allocate video capture setup failed");
        ret = ESP_ERR_NO_MEM;
        goto done;
    }
    esp_capture_service_src_cfg_t src_cfg = {
        .video_src = res.video_src,
    };
    ret = esp_capture_service_setup_src(setup, &src_cfg);
    if (ret == ESP_OK) {
        esp_media_track_info_t track = {
            .id = 1,
            .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
            .info.video = {
                .codec = ESP_CAPTURE_FMT_ID_MJPEG,
                .width = default_fmt.width != 0 ? default_fmt.width : 640,
                .height = default_fmt.height != 0 ? default_fmt.height : 480,
                .fps = default_fmt.fps != 0 ? default_fmt.fps : 10,
            },
        };
        ret = esp_capture_service_setup_add_track(setup, ESP_MEDIA_DEFAULT_STREAM, &track);
    }
    if (ret == ESP_OK) {
        ret = esp_capture_service_setup_apply(res.cap, setup);
    }
    (void)esp_capture_service_setup_destroy(setup);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Configure video capture failed: %s", esp_err_to_name(ret));
        goto done;
    }
    ret = esp_service_start(ESP_SERVICE_BASE(res.cap));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Start video capture failed: %s", esp_err_to_name(ret));
        goto done;
    }
    res.started = true;

    esp_media_provider_t jpeg = {0};
    ret = esp_media_service_get_provider(ESP_SERVICE_BASE(res.cap), ESP_MEDIA_DEFAULT_STREAM, &jpeg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get JPEG provider failed: %s", esp_err_to_name(ret));
        goto done;
    }

    ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < 6; i++) {
        esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_VIDEO};
        esp_err_t acquire = esp_media_provider_acquire_frame(&jpeg, &frame, 2000);
        if (acquire != ESP_OK) {
            ESP_LOGE(TAG, "Acquire JPEG failed: %s", esp_err_to_name(acquire));
            ret = acquire;
            break;
        }
        if (!jpeg_is_complete(frame.data, frame.size)) {
            (void)esp_media_provider_release_frame(&jpeg, &frame);
            continue;
        }
        uint8_t *copy = malloc(frame.size);
        if (copy == NULL) {
            (void)esp_media_provider_release_frame(&jpeg, &frame);
            ret = ESP_ERR_NO_MEM;
            break;
        }
        memcpy(copy, frame.data, frame.size);
        *out_data = copy;
        *out_size = frame.size;
        (void)esp_media_provider_release_frame(&jpeg, &frame);
        ret = ESP_OK;
        break;
    }

done: {
    esp_err_t rel_ret = release_camera_resources(&res);
    if (rel_ret != ESP_OK) {
        s_retained = res;
        free(*out_data);
        *out_data = NULL;
        *out_size = 0;
        if (ret == ESP_OK) {
            ret = rel_ret;
        }
    }
    return ret;
}
#endif  /* CONFIG_ESP_BOARD_DEV_CAMERA_SUPPORT */
}

#endif  /* CONFIG_XIAOZHI_ENABLE_CAMERA */
