/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <sys/ioctl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_cam_sensor_types.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_video_ioctl.h"
#include "linux/videodev2.h"

#include "led_vision_camera_ctrl.h"

#define LED_VISION_CAMERA_REG_LOCK_TIMEOUT_MS  1000
#define LED_VISION_SC101IOT_AE_TARGET_MIN      0
#define LED_VISION_SC101IOT_AE_TARGET_MAX      0x7f
#define LED_VISION_SC101IOT_PAGE_SELECT        0xf0
#define LED_VISION_SC101IOT_AE_TARGET_REG      0x0072
#define LED_VISION_SC101IOT_AE_CTRL_REG        0x0070
#define LED_VISION_SC101IOT_AE_BACK_REG        0x0086
#define LED_VISION_SC101IOT_AE_WEIGHT_REG      0x0068
#define LED_VISION_SC101IOT_GLOBAL_GAIN_H_REG  0x008b
#define LED_VISION_SC101IOT_GLOBAL_GAIN_L_REG  0x008c
#define LED_VISION_SC101IOT_INTEGRATION_H_REG  0x008d
#define LED_VISION_SC101IOT_INTEGRATION_L_REG  0x008e
#define LED_VISION_SC101IOT_AEC_AGC_MASK       0x03
#define LED_VISION_SC101IOT_GAIN_MODE_MASK     0x80
#define LED_VISION_SC101IOT_IMAGE_CTRL_REG     0x00f5
#define LED_VISION_SC101IOT_SAT_BLUE_REG       0x0149
#define LED_VISION_SC101IOT_SAT_RED_REG        0x014a
#define LED_VISION_SC101IOT_CONTRAST_REG       0x014b
#define LED_VISION_SC101IOT_AWB_CTRL_REG       0x00b0
#define LED_VISION_SC101IOT_AWB_BLUE_REG       0x00c8
#define LED_VISION_SC101IOT_AWB_RED_REG        0x00c9
#define LED_VISION_SC101IOT_AWB_ENABLE_BIT     0
#define LED_VISION_SC101IOT_FRONT_LIGHT_BIT    6
#define LED_VISION_SC101IOT_BACK_LIGHT_BIT     7
#define LED_VISION_SC101IOT_GAMMA_BIT          1
#define LED_VISION_SC101IOT_COLOR_MATRIX_BIT   2
#define LED_VISION_SC101IOT_SATURATION_BIT     5
#define LED_VISION_SC101IOT_CONTRAST_BIT       6
#define LED_VISION_BIT(bit)                    (1U << (bit))

static const char *const TAG = "LED_VISION_CAMERA_CTRL";

/**
 * Deterministic application startup policy.  The selected SC101IOT format
 * table already uses AE target 0x30, front-light compensation and automatic
 * AWB.  The sensor's observed cold-boot AE weights are 60 FF FF FF, while the
 * v0.6 datasheet specifies 00 FF FF FF.  Write the documented values here so
 * power-on and MCU-reset startup paths behave identically.
 */
static const led_vision_camera_ctrl_t s_camera_default_ctrl = {
    .exposure_auto = true,
    .ae_target     = 0x30,
    .ae_weights    = {
        0, 0, 0, 0,
        3, 3, 3, 3,
        3, 3, 3, 3,
        3, 3, 3, 3,
    },
    .front_light_mode         = true,
    .back_light_mode          = false,
    .awb_enabled              = true,
    .awb_red_gain             = 0x10,
    .awb_blue_gain            = 0x10,
    .gamma_enabled            = true,
    .color_correction_enabled = true,
    .saturation_enabled       = true,
    .blue_saturation          = 0xe0,
    .red_saturation           = 0xe0,
    .contrast_enabled         = true,
    .contrast                 = 0x48,
};

static esp_err_t camera_reg_lock(led_vision_camera_ctrl_context_t *ctx)
{
    ESP_RETURN_ON_FALSE(ctx != NULL && ctx->reg_lock != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "Lock camera registers failed: context or mutex is not initialized");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(
                            ctx->reg_lock,
                            pdMS_TO_TICKS(LED_VISION_CAMERA_REG_LOCK_TIMEOUT_MS)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "Lock camera registers failed: mutex timed out");
    return ESP_OK;
}

static inline void camera_reg_unlock(led_vision_camera_ctrl_context_t *ctx)
{
    BaseType_t released = xSemaphoreGive(ctx->reg_lock);
    assert(released == pdTRUE);
    (void)released;
}

static esp_err_t camera_reg_ioctl(led_vision_camera_ctrl_context_t *ctx, unsigned int request,
                                  uint32_t id, esp_cam_sensor_reg_val_t *sensor_reg)
{
    if (ctx == NULL || sensor_reg == NULL || ctx->fd < 0) {
        return ESP_ERR_INVALID_STATE;
    }
    struct v4l2_ext_control ctrl = {
        .id = id,
        .p_u8 = (uint8_t *)sensor_reg,
        .size = sizeof(*sensor_reg),
    };
    struct v4l2_ext_controls ctrls = {
        .ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL,
        .count = 1,
        .controls = &ctrl,
    };
    if (ioctl(ctx->fd, request, &ctrls) != 0) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

static inline esp_err_t sc101iot_write_reg8(led_vision_camera_ctrl_context_t *ctx, uint8_t reg, uint8_t value)
{
    esp_cam_sensor_reg_val_t sensor_reg = {
        .regaddr = reg,
        .value = value,
    };
    return camera_reg_ioctl(ctx, VIDIOC_S_EXT_CTRLS, ESP_CAM_SENSOR_IOC_S_REG, &sensor_reg);
}

static esp_err_t sc101iot_read_reg8(led_vision_camera_ctrl_context_t *ctx, uint8_t reg, uint8_t *value)
{
    ESP_RETURN_ON_FALSE(value != NULL, ESP_ERR_INVALID_ARG, TAG, "Read camera register failed: output is NULL");
    esp_cam_sensor_reg_val_t sensor_reg = {
        .regaddr = reg,
    };
    esp_err_t ret = camera_reg_ioctl(ctx, VIDIOC_G_EXT_CTRLS, ESP_CAM_SENSOR_IOC_G_REG, &sensor_reg);
    if (ret != ESP_OK) {
        return ret;
    }
    *value = (uint8_t)sensor_reg.value;
    return ESP_OK;
}

static inline esp_err_t sc101iot_select_page(led_vision_camera_ctrl_context_t *ctx, uint16_t reg)
{
    return sc101iot_write_reg8(ctx, LED_VISION_SC101IOT_PAGE_SELECT, (uint8_t)(reg >> 8));
}

static esp_err_t sc101iot_write_reg16(led_vision_camera_ctrl_context_t *ctx, uint16_t reg, uint8_t value)
{
    /* Public get/set serialize page selection and register access together. */
    esp_err_t ret = sc101iot_select_page(ctx, reg);
    if (ret == ESP_OK) {
        ret = sc101iot_write_reg8(ctx, (uint8_t)reg, value);
    }
    return ret;
}

static esp_err_t sc101iot_read_reg16(led_vision_camera_ctrl_context_t *ctx, uint16_t reg, uint8_t *value)
{
    esp_err_t ret = sc101iot_select_page(ctx, reg);
    if (ret == ESP_OK) {
        ret = sc101iot_read_reg8(ctx, (uint8_t)reg, value);
    }
    return ret;
}

static esp_err_t sc101iot_update_reg16(led_vision_camera_ctrl_context_t *ctx, uint16_t reg, uint8_t mask, uint8_t value)
{
    uint8_t current;
    esp_err_t ret = sc101iot_read_reg16(ctx, reg, &current);
    if (ret == ESP_OK) {
        current = (current & ~mask) | (value & mask);
        ret = sc101iot_write_reg16(ctx, reg, current);
    }
    return ret;
}

esp_err_t led_vision_camera_ctrl_init(led_vision_camera_ctrl_context_t *ctx)
{
    ESP_RETURN_ON_FALSE(ctx != NULL, ESP_ERR_INVALID_ARG, TAG, "Initialize camera controls failed: context is NULL");
    if (ctx->reg_lock != NULL) {
        return ESP_OK;
    }
    ctx->reg_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(ctx->reg_lock != NULL,
                        ESP_ERR_NO_MEM, TAG, "Create camera register lock failed: out of memory");
    return ESP_OK;
}

void led_vision_camera_ctrl_deinit(led_vision_camera_ctrl_context_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->reg_lock != NULL) {
        vSemaphoreDelete(ctx->reg_lock);
        ctx->reg_lock = NULL;
    }
}

esp_err_t led_vision_camera_ctrl_apply_defaults(led_vision_camera_ctrl_context_t *ctx)
{
    esp_err_t ret = led_vision_camera_ctrl_set(ctx, &s_camera_default_ctrl);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Configure 'startup camera controls': AE=0x%02" PRIx32
                      ", AE weights=00 FF FF FF",
                 (uint32_t)s_camera_default_ctrl.ae_target);
    }
    return ret;
}

esp_err_t led_vision_camera_ctrl_get(led_vision_camera_ctrl_context_t *ctx, led_vision_camera_ctrl_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Read camera controls failed: output is NULL");
    esp_err_t lock_ret = camera_reg_lock(ctx);
    if (lock_ret != ESP_OK) {
        return lock_ret;  /* Lock helper already logged. */
    }

    esp_err_t ret = ESP_OK;
    uint8_t target;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG,
                                          &target), cleanup, TAG, "Read AE target failed");
    out->ae_target = target & LED_VISION_SC101IOT_AE_TARGET_MAX;

    uint8_t ae_ctrl;
    uint8_t back_ctrl;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AE_CTRL_REG,
                                          &ae_ctrl), cleanup, TAG, "Read AE mode failed");
    if ((ae_ctrl & LED_VISION_SC101IOT_AEC_AGC_MASK) != 0 &&
        (ae_ctrl & LED_VISION_SC101IOT_AEC_AGC_MASK) != LED_VISION_SC101IOT_AEC_AGC_MASK) {
        ESP_LOGE(TAG, "Read camera controls failed: unsupported mixed AEC/AGC mode 0x%02x", ae_ctrl);
        ret = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    out->exposure_auto = (ae_ctrl & LED_VISION_SC101IOT_AEC_AGC_MASK) != 0;
    uint8_t integration_h;
    uint8_t integration_l;
    uint8_t gain_h;
    uint8_t gain_l;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_INTEGRATION_H_REG,
                                          &integration_h), cleanup, TAG, "Read integration high failed");
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_INTEGRATION_L_REG,
                                          &integration_l), cleanup, TAG, "Read integration low failed");
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_GLOBAL_GAIN_H_REG,
                                          &gain_h), cleanup, TAG, "Read global gain high failed");
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_GLOBAL_GAIN_L_REG,
                                          &gain_l), cleanup, TAG, "Read global gain low failed");
    out->integration_time = ((uint16_t)integration_h << 8) | integration_l;
    out->global_gain = ((uint16_t)(gain_h & 0x0f) << 8) | gain_l;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AE_BACK_REG,
                                          &back_ctrl), cleanup, TAG, "Read back-light mode failed");
    out->front_light_mode = (ae_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_FRONT_LIGHT_BIT)) != 0;
    out->back_light_mode = (back_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_BACK_LIGHT_BIT)) != 0;

    for (int group = 0; group < 4; ++group) {
        uint8_t packed;
        ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx,
                                              LED_VISION_SC101IOT_AE_WEIGHT_REG + group,
                                              &packed), cleanup, TAG, "Read AE weights failed");
        for (int item = 0; item < 4; ++item) {
            out->ae_weights[group * 4 + item] = (packed >> (item * 2)) & 0x03;
        }
    }

    uint8_t image_ctrl;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_IMAGE_CTRL_REG,
                                          &image_ctrl), cleanup, TAG, "Read image control failed");
    out->gamma_enabled = (image_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_GAMMA_BIT)) == 0;
    out->color_correction_enabled =
        (image_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_COLOR_MATRIX_BIT)) == 0;
    out->saturation_enabled =
        (image_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_SATURATION_BIT)) == 0;
    out->contrast_enabled = (image_ctrl & LED_VISION_BIT(LED_VISION_SC101IOT_CONTRAST_BIT)) == 0;

    uint8_t value;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_SAT_BLUE_REG,
                                          &value), cleanup, TAG, "Read blue saturation failed");
    out->blue_saturation = value;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_SAT_RED_REG,
                                          &value), cleanup, TAG, "Read red saturation failed");
    out->red_saturation = value;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_CONTRAST_REG,
                                          &value), cleanup, TAG, "Read contrast failed");
    out->contrast = value;

    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AWB_CTRL_REG,
                                          &value), cleanup, TAG, "Read AWB state failed");
    out->awb_enabled = (value & LED_VISION_BIT(LED_VISION_SC101IOT_AWB_ENABLE_BIT)) != 0;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AWB_RED_REG,
                                          &value), cleanup, TAG, "Read AWB red gain failed");
    out->awb_red_gain = value;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AWB_BLUE_REG,
                                          &value), cleanup, TAG, "Read AWB blue gain failed");
    out->awb_blue_gain = value;

cleanup:
    camera_reg_unlock(ctx);
    return ret;
}

esp_err_t led_vision_camera_ctrl_set(led_vision_camera_ctrl_context_t *ctx, const led_vision_camera_ctrl_t *ctrl)
{
    ESP_RETURN_ON_FALSE(ctrl != NULL, ESP_ERR_INVALID_ARG, TAG, "Set camera controls failed: configuration is NULL");
    ESP_RETURN_ON_FALSE(ctrl->ae_target >= LED_VISION_SC101IOT_AE_TARGET_MIN &&
                            ctrl->ae_target <= LED_VISION_SC101IOT_AE_TARGET_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "Set camera controls failed: AE target is out of range");
    ESP_RETURN_ON_FALSE(ctrl->integration_time >= 0 && ctrl->integration_time <= UINT16_MAX &&
                            ctrl->global_gain >= 0 && ctrl->global_gain <= 0x0fff,
                        ESP_ERR_INVALID_ARG, TAG, "Set camera controls failed: manual exposure is out of range");
    ESP_RETURN_ON_FALSE(ctrl->blue_saturation >= 0 && ctrl->blue_saturation <= UINT8_MAX &&
                            ctrl->red_saturation >= 0 && ctrl->red_saturation <= UINT8_MAX &&
                            ctrl->contrast >= 0 && ctrl->contrast <= UINT8_MAX &&
                            ctrl->awb_red_gain >= 0 && ctrl->awb_red_gain <= UINT8_MAX &&
                            ctrl->awb_blue_gain >= 0 && ctrl->awb_blue_gain <= UINT8_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "Set camera controls failed: color parameter is out of range");
    for (int i = 0; i < 16; ++i) {
        ESP_RETURN_ON_FALSE(ctrl->ae_weights[i] >= 0 && ctrl->ae_weights[i] <= 3,
                            ESP_ERR_INVALID_ARG, TAG, "Set camera controls failed: AE weight is out of range");
    }
    esp_err_t lock_ret = camera_reg_lock(ctx);
    if (lock_ret != ESP_OK) {
        return lock_ret;  /* Lock helper already logged. */
    }

    esp_err_t ret = ESP_OK;
    ESP_GOTO_ON_ERROR(sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG,
                                            LED_VISION_SC101IOT_AE_TARGET_MAX,
                                            (uint8_t)ctrl->ae_target),
                      cleanup, TAG, "Set AE target failed");
    ESP_GOTO_ON_ERROR(sc101iot_update_reg16(
                          ctx, LED_VISION_SC101IOT_AE_CTRL_REG,
                          LED_VISION_BIT(LED_VISION_SC101IOT_FRONT_LIGHT_BIT),
                          ctrl->front_light_mode ? LED_VISION_BIT(LED_VISION_SC101IOT_FRONT_LIGHT_BIT) : 0),
                      cleanup, TAG, "Set front-light mode failed");
    ESP_GOTO_ON_ERROR(sc101iot_update_reg16(
                          ctx, LED_VISION_SC101IOT_AE_BACK_REG,
                          LED_VISION_BIT(LED_VISION_SC101IOT_BACK_LIGHT_BIT),
                          ctrl->back_light_mode ? LED_VISION_BIT(LED_VISION_SC101IOT_BACK_LIGHT_BIT) : 0),
                      cleanup, TAG, "Set back-light mode failed");
    for (int group = 0; group < 4; ++group) {
        uint8_t packed = 0;
        for (int item = 0; item < 4; ++item) {
            packed |= (uint8_t)ctrl->ae_weights[group * 4 + item] << (item * 2);
        }
        ESP_GOTO_ON_ERROR(sc101iot_write_reg16(
                              ctx, LED_VISION_SC101IOT_AE_WEIGHT_REG + group, packed),
                          cleanup, TAG, "Set AE weights failed");
    }

    ESP_GOTO_ON_ERROR(sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_SAT_BLUE_REG,
                                           (uint8_t)ctrl->blue_saturation),
                      cleanup, TAG, "Set blue saturation failed");
    ESP_GOTO_ON_ERROR(sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_SAT_RED_REG,
                                           (uint8_t)ctrl->red_saturation),
                      cleanup, TAG, "Set red saturation failed");
    ESP_GOTO_ON_ERROR(sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_CONTRAST_REG,
                                           (uint8_t)ctrl->contrast),
                      cleanup, TAG, "Set contrast failed");
    uint8_t image_mask = 0;
    image_mask |= LED_VISION_BIT(LED_VISION_SC101IOT_GAMMA_BIT);
    image_mask |= LED_VISION_BIT(LED_VISION_SC101IOT_COLOR_MATRIX_BIT);
    image_mask |= LED_VISION_BIT(LED_VISION_SC101IOT_SATURATION_BIT);
    image_mask |= LED_VISION_BIT(LED_VISION_SC101IOT_CONTRAST_BIT);

    uint8_t disabled = 0;
    disabled |= ctrl->gamma_enabled ? 0 : LED_VISION_BIT(LED_VISION_SC101IOT_GAMMA_BIT);
    disabled |= ctrl->color_correction_enabled ? 0 : LED_VISION_BIT(LED_VISION_SC101IOT_COLOR_MATRIX_BIT);
    disabled |= ctrl->saturation_enabled ? 0 : LED_VISION_BIT(LED_VISION_SC101IOT_SATURATION_BIT);
    disabled |= ctrl->contrast_enabled ? 0 : LED_VISION_BIT(LED_VISION_SC101IOT_CONTRAST_BIT);
    ESP_GOTO_ON_ERROR(sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_IMAGE_CTRL_REG,
                                            image_mask, disabled),
                      cleanup, TAG, "Set image processing controls failed");

    const uint8_t awb_mask = LED_VISION_BIT(LED_VISION_SC101IOT_AWB_ENABLE_BIT);
    uint8_t prior_awb_ctrl;
    ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AWB_CTRL_REG, &prior_awb_ctrl),
                      cleanup, TAG, "Read prior AWB mode failed");
    uint8_t awb_ctrl = ctrl->awb_enabled ? (prior_awb_ctrl | awb_mask) : (prior_awb_ctrl & ~awb_mask);
    if (awb_ctrl != prior_awb_ctrl) {
        ESP_GOTO_ON_ERROR(sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_AWB_CTRL_REG, awb_ctrl),
                          cleanup, TAG, "Set AWB mode failed");
    }
    if (!ctrl->awb_enabled) {
        ret = sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_AWB_RED_REG, (uint8_t)ctrl->awb_red_gain);
        if (ret == ESP_OK) {
            ret = sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_AWB_BLUE_REG, (uint8_t)ctrl->awb_blue_gain);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Set manual AWB gains failed: %s", esp_err_to_name(ret));
            if (prior_awb_ctrl & awb_mask) {
                esp_err_t restore_ret = sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AWB_CTRL_REG,
                                                              awb_mask, awb_mask);
                if (restore_ret != ESP_OK) {
                    ESP_LOGW(TAG, "Restore automatic AWB failed: %s", esp_err_to_name(restore_ret));
                }
            }
            goto cleanup;
        }
    }
    /* AEC and AGC are one user-facing mode.  Preserve unrelated bits in
     * 0x0070/0x0072, including front-light and the AE target. */
    if (ctrl->exposure_auto) {
        ESP_GOTO_ON_ERROR(sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG,
                                                LED_VISION_SC101IOT_GAIN_MODE_MASK, 0),
                          cleanup, TAG, "Select combined gain mode failed");
        ESP_GOTO_ON_ERROR(sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_CTRL_REG,
                                                LED_VISION_SC101IOT_AEC_AGC_MASK,
                                                LED_VISION_SC101IOT_AEC_AGC_MASK),
                          cleanup, TAG, "Enable AEC/AGC failed");
    } else {
        uint8_t prior_ae_ctrl;
        uint8_t prior_target;
        ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AE_CTRL_REG,
                                              &prior_ae_ctrl), cleanup, TAG, "Read prior AE mode failed");
        ESP_GOTO_ON_ERROR(sc101iot_read_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG,
                                              &prior_target), cleanup, TAG, "Read prior gain mode failed");
        ret = sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_CTRL_REG, LED_VISION_SC101IOT_AEC_AGC_MASK, 0);
        /* In combined mode the sensor derives digital gain from global gain. */
        if (ret == ESP_OK) {
            ret = sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG, LED_VISION_SC101IOT_GAIN_MODE_MASK, 0);
        }
        if (ret == ESP_OK) {
            ret = sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_INTEGRATION_H_REG,
                                       (uint8_t)(ctrl->integration_time >> 8));
        }
        if (ret == ESP_OK) {
            ret = sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_INTEGRATION_L_REG, (uint8_t)ctrl->integration_time);
        }
        if (ret == ESP_OK) {
            ret = sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_GLOBAL_GAIN_H_REG,
                                        0x0f, (uint8_t)(ctrl->global_gain >> 8));
        }
        if (ret == ESP_OK) {
            ret = sc101iot_write_reg16(ctx, LED_VISION_SC101IOT_GLOBAL_GAIN_L_REG, (uint8_t)ctrl->global_gain);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Set manual exposure failed: %s", esp_err_to_name(ret));
            /* The register group is not hardware-atomic.  Restore the prior
             * mode on a best-effort basis; the caller must read back state. */
            (void)sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_TARGET_REG,
                                        LED_VISION_SC101IOT_GAIN_MODE_MASK,
                                        prior_target & LED_VISION_SC101IOT_GAIN_MODE_MASK);
            (void)sc101iot_update_reg16(ctx, LED_VISION_SC101IOT_AE_CTRL_REG,
                                        LED_VISION_SC101IOT_AEC_AGC_MASK,
                                        prior_ae_ctrl & LED_VISION_SC101IOT_AEC_AGC_MASK);
            goto cleanup;
        }
    }
    ESP_LOGD(TAG, "SC101IOT image controls applied: AE=%" PRIi32 ", luma=%" PRIi32,
             ctrl->ae_target, ctrl->ae_target * 2);

cleanup:
    camera_reg_unlock(ctx);
    return ret;
}
