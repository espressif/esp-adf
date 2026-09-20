/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * HTTP request handlers and embedded configuration page.
 *
 * Routes implemented here: /set, /ambient_ctrl, /pcolor_ctrl,
 * /camera_ctrl and /led_state. The /pic JPEG handler is kept in
 * led_vision_web_snapshot.c.
 */

#include <float.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "led_vision_web.h"
#include "led_vision_web_handlers.h"

#define JSON_MAX_DEPTH      8
#define AMBIENT_POST_MAX    3072
#define PCOLOR_POST_MAX     1024
#define LED_STATE_MAX_LEDS  CONFIG_LED_VISION_LED_NUM

static const char *const TAG = "LED_VISION_WEB";

extern const uint8_t s_page_start[] asm("_binary_index_html_start");
extern const uint8_t s_page_end[] asm("_binary_index_html_end");

static bool json_depth_is_valid(const char *body, size_t length)
{
    size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (size_t i = 0; i < length; ++i) {
        const char c = body[i];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '{' || c == '[') {
            if (++depth > JSON_MAX_DEPTH) {
                return false;
            }
        } else if (c == '}' || c == ']') {
            if (depth == 0) {
                return false;
            }
            --depth;
        }
    }
    return depth == 0 && !in_string;
}

static cJSON *parse_complete_json(const char *body, size_t length)
{
    if (body == NULL || length == 0 || !json_depth_is_valid(body, length)) {
        return NULL;
    }
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(body, length + 1, &end, true);
    if (root != NULL && end != body + length) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static inline bool json_int_in_range(const cJSON *item, int min_value, int max_value, int *out)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    double value = cJSON_GetNumberValue(item);
    if (!isfinite(value) || floor(value) != value || value < min_value || value > max_value) {
        return false;
    }
    *out = (int)value;
    return true;
}

static inline bool json_named_int(cJSON *obj, const char *name, int min_value, int max_value, int *out)
{
    return json_int_in_range(cJSON_GetObjectItem(obj, name), min_value, max_value, out);
}

static inline bool json_bool_value(const cJSON *item, int32_t *out)
{
    if (!cJSON_IsBool(item)) {
        return false;
    }
    *out = cJSON_IsTrue(item) ? 1 : 0;
    return true;
}

static inline bool json_float_in_range(const cJSON *item, double min_value, double max_value, double *out)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    double value = cJSON_GetNumberValue(item);
    if (!isfinite(value) || value < min_value || value > max_value) {
        return false;
    }
    *out = value;
    return true;
}

static bool json_object_has_only(const cJSON *obj, const char *const *names, size_t name_count)
{
    if (!cJSON_IsObject(obj)) {
        return false;
    }
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, obj)
    {
        bool known = false;
        for (size_t i = 0; i < name_count; i++) {
            if (item->string != NULL && strcmp(item->string, names[i]) == 0) {
                known = true;
                break;
            }
        }
        if (!known) {
            return false;
        }
    }
    return true;
}

static bool json_object_has_exactly(const cJSON *obj, const char *const *names, size_t name_count)
{
    if (!json_object_has_only(obj, names, name_count) || cJSON_GetArraySize(obj) != (int)name_count) {
        return false;
    }
    for (size_t i = 0; i < name_count; ++i) {
        if (cJSON_GetObjectItemCaseSensitive(obj, names[i]) == NULL) {
            return false;
        }
    }
    return true;
}

static bool json_attach(cJSON *parent, const char *name, cJSON *child)
{
    /* Ownership includes unattached children, even when adding a name fails. */
    if (child != NULL && (name != NULL ? cJSON_AddItemToObject(parent, name, child)
                                       : cJSON_AddItemToArray(parent, child))) {
        return true;
    }
    cJSON_Delete(child);
    return false;
}

static inline bool parse_optional_u8(cJSON *obj, const char *name, int min_value, int max_value, uint8_t *out)
{
    cJSON *item = cJSON_GetObjectItem(obj, name);
    if (item == NULL) {
        return true;
    }
    int value;
    if (!json_int_in_range(item, min_value, max_value, &value)) {
        return false;
    }
    *out = (uint8_t)value;
    return true;
}

static inline bool parse_optional_float(cJSON *obj, const char *name, double min_value, double max_value, float *out)
{
    cJSON *item = cJSON_GetObjectItem(obj, name);
    if (item == NULL) {
        return true;
    }
    double value;
    if (!json_float_in_range(item, min_value, max_value, &value)) {
        return false;
    }
    *out = (float)value;
    return true;
}

static bool parse_optional_u8_array(cJSON *obj, const char *name, uint8_t out[ESP_AMBIENT_LED_EDGE_COUNT])
{
    cJSON *array = cJSON_GetObjectItem(obj, name);
    if (array == NULL) {
        return true;
    }
    if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) != ESP_AMBIENT_LED_EDGE_COUNT) {
        return false;
    }
    for (int i = 0; i < ESP_AMBIENT_LED_EDGE_COUNT; i++) {
        int value;
        if (!json_int_in_range(cJSON_GetArrayItem(array, i), 0, UINT8_MAX, &value)) {
            return false;
        }
        out[i] = (uint8_t)value;
    }
    return true;
}

static bool parse_edge_val_json(cJSON *obj, esp_ambient_led_edges_t *v, double min_value, double max_value)
{
    const char *const names[ESP_AMBIENT_LED_EDGE_COUNT] = {"top", "right", "bottom", "left"};
    if (v == NULL || !json_object_has_exactly(obj, names, ESP_AMBIENT_LED_EDGE_COUNT)) {
        return false;
    }
    double *values[ESP_AMBIENT_LED_EDGE_COUNT] = {&v->top, &v->right, &v->bottom, &v->left};
    for (int i = 0; i < ESP_AMBIENT_LED_EDGE_COUNT; i++) {
        cJSON *item = cJSON_GetObjectItem(obj, names[i]);
        if (item != NULL && !json_float_in_range(item, min_value, max_value, values[i])) {
            return false;
        }
    }
    return true;
}

static bool parse_sample_filter_json(cJSON *obj, esp_ambient_led_sample_filter_cfg_t *filter)
{
    const char *const names[] = {
        "r_min", "r_max", "g_min", "g_max", "b_min", "b_max",
        "rg_ratio_min", "rg_ratio_max", "bg_ratio_min", "bg_ratio_max", "min_ok_percent", "mode",
    };
    uint8_t mode = filter != NULL ? (uint8_t)filter->mode : 0;
    bool valid = obj != NULL;
    valid = valid && filter != NULL;
    valid = valid && json_object_has_exactly(obj, names, sizeof(names) / sizeof(names[0]));
    valid = valid && parse_optional_u8(obj, "r_min", 0, UINT8_MAX, &filter->r_min);
    valid = valid && parse_optional_u8(obj, "r_max", 0, UINT8_MAX, &filter->r_max);
    valid = valid && parse_optional_u8(obj, "g_min", 0, UINT8_MAX, &filter->g_min);
    valid = valid && parse_optional_u8(obj, "g_max", 0, UINT8_MAX, &filter->g_max);
    valid = valid && parse_optional_u8(obj, "b_min", 0, UINT8_MAX, &filter->b_min);
    valid = valid && parse_optional_u8(obj, "b_max", 0, UINT8_MAX, &filter->b_max);
    valid = valid && parse_optional_float(obj, "rg_ratio_min", 0.0, FLT_MAX, &filter->rg_ratio_min);
    valid = valid && parse_optional_float(obj, "rg_ratio_max", 0.0, FLT_MAX, &filter->rg_ratio_max);
    valid = valid && parse_optional_float(obj, "bg_ratio_min", 0.0, FLT_MAX, &filter->bg_ratio_min);
    valid = valid && parse_optional_float(obj, "bg_ratio_max", 0.0, FLT_MAX, &filter->bg_ratio_max);
    valid = valid && parse_optional_u8(obj, "min_ok_percent", 0, 100, &filter->min_ok_percent);
    valid = valid && parse_optional_u8(obj, "mode", 0, 1, &mode);
    if (valid) {
        filter->mode = (esp_ambient_led_sample_mode_t)mode;
    }
    return valid;
}

static inline bool validate_sample_filter(const esp_ambient_led_sample_filter_cfg_t *f)
{
    return f != NULL &&
           (f->r_max == 0 || f->r_min <= f->r_max) &&
           (f->g_max == 0 || f->g_min <= f->g_max) &&
           (f->b_max == 0 || f->b_min <= f->b_max) &&
           isfinite(f->rg_ratio_min) && f->rg_ratio_min >= 0.0f &&
           isfinite(f->rg_ratio_max) && f->rg_ratio_max >= 0.0f &&
           (f->rg_ratio_max == 0.0f || f->rg_ratio_min <= f->rg_ratio_max) &&
           isfinite(f->bg_ratio_min) && f->bg_ratio_min >= 0.0f &&
           isfinite(f->bg_ratio_max) && f->bg_ratio_max >= 0.0f &&
           (f->bg_ratio_max == 0.0f || f->bg_ratio_min <= f->bg_ratio_max) &&
           f->min_ok_percent <= 100 &&
           f->mode <= 1;
}

static inline int shift_max_index(double max_shift, double shift_step)
{
    int index = (int)(max_shift / shift_step + 0.5) - 1;
    return index > 0 ? index : 0;
}

static bool validate_sampler_cfg(const esp_ambient_led_cfg_t *cfg)
{
    if (cfg->pts.start_corner > 3 || cfg->pts.winding > 1 ||
        cfg->roi_number.start_corner > 3 || cfg->roi_number.winding > 1) {
        return false;
    }

    const esp_ambient_led_edges_t *roi = &cfg->roi_number.scale;
    const esp_ambient_led_edges_t *max = &cfg->shift.max_shift;
    const esp_ambient_led_edges_t *step = &cfg->shift.shift_step;
    const esp_ambient_led_edges_t *th = &cfg->shift.roi_th;
    const double roi_values[ESP_AMBIENT_LED_EDGE_COUNT] = {roi->top, roi->right, roi->bottom, roi->left};
    const double max_values[ESP_AMBIENT_LED_EDGE_COUNT] = {max->top, max->right, max->bottom, max->left};
    const double step_values[ESP_AMBIENT_LED_EDGE_COUNT] = {step->top, step->right, step->bottom, step->left};
    const double th_values[ESP_AMBIENT_LED_EDGE_COUNT] = {th->top, th->right, th->bottom, th->left};
    const int counts[ESP_AMBIENT_LED_EDGE_COUNT] = {
        cfg->roi_number.roi_number.top_bottom,
        cfg->roi_number.roi_number.right_left,
        cfg->roi_number.roi_number.top_bottom,
        cfg->roi_number.roi_number.right_left,
    };
    for (int i = 0; i < ESP_AMBIENT_LED_EDGE_COUNT; i++) {
        if (!isfinite(roi_values[i]) || roi_values[i] < 0.05 || roi_values[i] > 1.0 ||
            !isfinite(max_values[i]) || max_values[i] <= 0.0 || max_values[i] > 0.5 ||
            !isfinite(step_values[i]) || step_values[i] <= 0.0 || step_values[i] > 0.5 ||
            !isfinite(th_values[i]) || th_values[i] < 0.0 || th_values[i] > 255.0 ||
            cfg->shift.shift_match_count[i] > counts[i] ||
            cfg->shift.start_index[i] > shift_max_index(max_values[i], step_values[i])) {
            return false;
        }
    }
    if (!isfinite(cfg->shift.rg_ratio_min) || cfg->shift.rg_ratio_min < 0.0f ||
        !isfinite(cfg->shift.rg_ratio_max) ||
        cfg->shift.rg_ratio_max < cfg->shift.rg_ratio_min ||
        !isfinite(cfg->shift.bg_ratio_min) || cfg->shift.bg_ratio_min < 0.0f ||
        !isfinite(cfg->shift.bg_ratio_max) ||
        cfg->shift.bg_ratio_max < cfg->shift.bg_ratio_min ||
        cfg->shift.joint_shift > 1) {
        return false;
    }

    return validate_sample_filter(&cfg->sample_filter);
}

static inline const char *operation_error_status(esp_err_t err)
{
    return err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_STATE ? "503 Service Unavailable"
                                                                  : "500 Internal Server Error";
}

static esp_err_t send_json(httpd_req_t *req, bool ok, const char *err)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (ok) {
        return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    if (err && err[0]) {
        char b[160];
        snprintf(b, sizeof(b), "{\"ok\":false,\"err\":\"%.120s\"}", err);
        return httpd_resp_send(req, b, HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send(req, "{\"ok\":false}", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t reject_post_body(httpd_req_t *req, size_t unread, const char *status, const char *reason)
{
    ESP_LOG_LEVEL_LOCAL(status[0] == '5' ? ESP_LOG_ERROR : ESP_LOG_WARN, TAG, "Reject POST body: %s, unread=%u",
                        reason, (unsigned)unread);
    httpd_resp_set_status(req, status);
    esp_err_t ret = send_json(req, false, reason);
    /* A handler error closes the session before HTTPD tries to drain the remaining body. */
    return unread > 0 ? ESP_FAIL : ret;
}

static esp_err_t read_post_body(httpd_req_t *req, char *body)
{
    size_t received = 0;
    while (received < req->content_len) {
        size_t unread = req->content_len - received;
        int n = httpd_req_recv(req, body + received, unread);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            return reject_post_body(req, unread, "408 Request Timeout", "receive timeout");
        }
        if (n <= 0) {
            return reject_post_body(req, unread, "500 Internal Server Error", "recv");
        }
        received += (size_t)n;
    }
    body[received] = '\0';
    return ESP_OK;
}

static esp_err_t send_json_object(httpd_req_t *req, cJSON *root)
{
    char *body = root != NULL ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (body == NULL) {
        ESP_LOGE(TAG, "Build configuration response failed: out of memory");
        httpd_resp_set_status(req, "500 Internal Server Error");
        return send_json(req, false, "oom");
    }
    esp_err_t ret = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    cJSON_free(body);
    return ret;
}

static cJSON *edge_val_to_json(const esp_ambient_led_edges_t *v)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return NULL;
    }
    if (!(cJSON_AddNumberToObject(o, "top", v->top)
          && cJSON_AddNumberToObject(o, "right", v->right)
          && cJSON_AddNumberToObject(o, "bottom", v->bottom)
          && cJSON_AddNumberToObject(o, "left", v->left))) {
        cJSON_Delete(o);
        return NULL;
    }
    return o;
}

static cJSON *sample_filter_to_json(const esp_ambient_led_sample_filter_cfg_t *v)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return NULL;
    }
    if (!(cJSON_AddNumberToObject(o, "r_min", v->r_min)
          && cJSON_AddNumberToObject(o, "r_max", v->r_max)
          && cJSON_AddNumberToObject(o, "g_min", v->g_min)
          && cJSON_AddNumberToObject(o, "g_max", v->g_max)
          && cJSON_AddNumberToObject(o, "b_min", v->b_min)
          && cJSON_AddNumberToObject(o, "b_max", v->b_max)
          && cJSON_AddNumberToObject(o, "rg_ratio_min", (double)v->rg_ratio_min)
          && cJSON_AddNumberToObject(o, "rg_ratio_max", (double)v->rg_ratio_max)
          && cJSON_AddNumberToObject(o, "bg_ratio_min", (double)v->bg_ratio_min)
          && cJSON_AddNumberToObject(o, "bg_ratio_max", (double)v->bg_ratio_max)
          && cJSON_AddNumberToObject(o, "min_ok_percent", v->min_ok_percent)
          && cJSON_AddNumberToObject(o, "mode", v->mode))) {
        cJSON_Delete(o);
        return NULL;
    }
    return o;
}

static esp_err_t send_pcolor_json(httpd_req_t *req, const led_vision_color_policy_cfg_t *ctrl)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_json_object(req, NULL);
    }
    if (!(cJSON_AddBoolToObject(root, "ok", true)
          && cJSON_AddNumberToObject(root, "saturation_percent", ctrl->saturation_percent)
          && cJSON_AddNumberToObject(root, "value_percent", ctrl->value_percent)
          && cJSON_AddBoolToObject(root, "hue_attraction_enabled", ctrl->hue_attraction_enabled)
          && cJSON_AddNumberToObject(root, "hue_range_degrees", ctrl->hue_range_degrees)
          && cJSON_AddNumberToObject(root, "hue_strength_percent", ctrl->hue_strength_percent)
          && cJSON_AddNumberToObject(root, "min_saturation_percent", ctrl->min_saturation_percent)
          && cJSON_AddNumberToObject(root, "hue_center_count", ctrl->hue_center_count))) {
        goto oom;
    }

    return send_json_object(req, root);

oom:
    cJSON_Delete(root);
    return send_json_object(req, NULL);
}

static esp_err_t send_camera_ctrl_json(httpd_req_t *req, const led_vision_camera_ctrl_t *ctrl)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_json_object(req, NULL);
    }
    if (!(cJSON_AddBoolToObject(root, "ok", true)
          && cJSON_AddBoolToObject(root, "exposure_auto", ctrl->exposure_auto)
          && cJSON_AddNumberToObject(root, "integration_time", ctrl->integration_time)
          && cJSON_AddNumberToObject(root, "global_gain", ctrl->global_gain)
          && cJSON_AddNumberToObject(root, "ae_target", ctrl->ae_target)
          && cJSON_AddNumberToObject(root, "target_luma", ctrl->ae_target * 2)
          && cJSON_AddBoolToObject(root, "front_light_mode", ctrl->front_light_mode)
          && cJSON_AddBoolToObject(root, "back_light_mode", ctrl->back_light_mode))) {
        goto oom;
    }
    cJSON *weights = cJSON_AddArrayToObject(root, "ae_weights");
    if (weights == NULL) {
        goto oom;
    }
    for (int i = 0; i < 16; ++i) {
        if (!json_attach(weights, NULL, cJSON_CreateNumber(ctrl->ae_weights[i]))) {
            goto oom;
        }
    }
    cJSON *weight_registers = cJSON_AddArrayToObject(root, "ae_weight_registers");
    if (weight_registers == NULL) {
        goto oom;
    }
    for (int group = 0; group < 4; ++group) {
        uint8_t packed = 0;
        for (int item = 0; item < 4; ++item) {
            packed |= (uint8_t)ctrl->ae_weights[group * 4 + item] << (item * 2);
        }
        char text[5];
        snprintf(text, sizeof(text), "0x%02x", packed);
        if (!json_attach(weight_registers, NULL, cJSON_CreateString(text))) {
            goto oom;
        }
    }
    if (!(cJSON_AddBoolToObject(root, "gamma_enabled", ctrl->gamma_enabled)
          && cJSON_AddBoolToObject(root, "color_correction_enabled",
                                   ctrl->color_correction_enabled)
          && cJSON_AddBoolToObject(root, "saturation_enabled", ctrl->saturation_enabled)
          && cJSON_AddNumberToObject(root, "blue_saturation", ctrl->blue_saturation)
          && cJSON_AddNumberToObject(root, "red_saturation", ctrl->red_saturation)
          && cJSON_AddBoolToObject(root, "contrast_enabled", ctrl->contrast_enabled)
          && cJSON_AddNumberToObject(root, "contrast", ctrl->contrast)
          && cJSON_AddBoolToObject(root, "awb_enabled", ctrl->awb_enabled)
          && cJSON_AddNumberToObject(root, "awb_red_gain", ctrl->awb_red_gain)
          && cJSON_AddNumberToObject(root, "awb_blue_gain", ctrl->awb_blue_gain))) {
        goto oom;
    }
    return send_json_object(req, root);

oom:
    cJSON_Delete(root);
    return send_json_object(req, NULL);
}

esp_err_t led_vision_web_set_get_handler(httpd_req_t *req)
{
    ESP_LOGD(TAG, "GET /set");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)s_page_start, (ssize_t)(s_page_end - s_page_start));
}

esp_err_t led_vision_web_ambient_get_handler(httpd_req_t *req)
{
    const led_vision_web_ambient_ops_t *ops = req->user_ctx;
    httpd_resp_set_type(req, "application/json; charset=utf-8");

    if (ops == NULL || ops->ctx == NULL || ops->get == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"ok\":false,\"err\":\"pipeline not bound\"}", HTTPD_RESP_USE_STRLEN);
    }

    esp_ambient_led_cfg_t cfg = {0};
    esp_err_t err = ops->get(ops->ctx, &cfg);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL || cJSON_AddBoolToObject(root, "ok", true) == NULL) {
        goto oom;
    }
    cJSON *image = cJSON_AddObjectToObject(root, "image");
    if (image == NULL ||
        !cJSON_AddNumberToObject(image, "width", cfg.image.width) ||
        !cJSON_AddNumberToObject(image, "height", cfg.image.height) ||
        !cJSON_AddNumberToObject(image, "format", cfg.image.format)) {
        goto oom;
    }
    cJSON *pts = cJSON_AddObjectToObject(root, "pts");
    cJSON *points = pts != NULL ? cJSON_AddArrayToObject(pts, "ctrl_points") : NULL;
    if (points == NULL) {
        goto oom;
    }
    for (int i = 0; i < ESP_AMBIENT_LED_CTRL_POINT_COUNT; ++i) {
        const double xy[] = {cfg.pts.ctrl_points[i].x, cfg.pts.ctrl_points[i].y};
        if (!json_attach(points, NULL, cJSON_CreateDoubleArray(xy, 2))) {
            goto oom;
        }
    }
    if (!cJSON_AddNumberToObject(pts, "start_corner", cfg.pts.start_corner) ||
        !cJSON_AddNumberToObject(pts, "winding", cfg.pts.winding)) {
        goto oom;
    }
    cJSON *roi = cJSON_AddObjectToObject(root, "roi_number");
    cJSON *roi_count = roi != NULL ? cJSON_AddObjectToObject(roi, "roi_number") : NULL;
    if (roi_count == NULL ||
        !cJSON_AddNumberToObject(roi_count, "top_bottom", cfg.roi_number.roi_number.top_bottom) ||
        !cJSON_AddNumberToObject(roi_count, "right_left", cfg.roi_number.roi_number.right_left) ||
        !json_attach(roi, "scale", edge_val_to_json(&cfg.roi_number.scale)) ||
        !cJSON_AddNumberToObject(roi, "start_corner", cfg.roi_number.start_corner) ||
        !cJSON_AddNumberToObject(roi, "winding", cfg.roi_number.winding)) {
        goto oom;
    }
    cJSON *shift = cJSON_AddObjectToObject(root, "shift");
    if (shift == NULL ||
        !json_attach(shift, "max_shift", edge_val_to_json(&cfg.shift.max_shift)) ||
        !json_attach(shift, "shift_step", edge_val_to_json(&cfg.shift.shift_step)) ||
        !json_attach(shift, "roi_th", edge_val_to_json(&cfg.shift.roi_th)) ||
        !cJSON_AddNumberToObject(shift, "delay_frames", cfg.shift.delay_frames) ||
        !cJSON_AddNumberToObject(shift, "recover_frames", cfg.shift.recover_frames) ||
        !cJSON_AddNumberToObject(shift, "rg_ratio_min", cfg.shift.rg_ratio_min) ||
        !cJSON_AddNumberToObject(shift, "rg_ratio_max", cfg.shift.rg_ratio_max) ||
        !cJSON_AddNumberToObject(shift, "bg_ratio_min", cfg.shift.bg_ratio_min) ||
        !cJSON_AddNumberToObject(shift, "bg_ratio_max", cfg.shift.bg_ratio_max) ||
        !cJSON_AddNumberToObject(shift, "joint_shift", cfg.shift.joint_shift)) {
        goto oom;
    }
    cJSON *mc = cJSON_AddArrayToObject(shift, "shift_match_count");
    cJSON *si = cJSON_AddArrayToObject(shift, "start_index");
    if (mc == NULL || si == NULL) {
        goto oom;
    }
    for (int i = 0; i < ESP_AMBIENT_LED_EDGE_COUNT; ++i) {
        if (!json_attach(mc, NULL, cJSON_CreateNumber(cfg.shift.shift_match_count[i])) ||
            !json_attach(si, NULL, cJSON_CreateNumber(cfg.shift.start_index[i]))) {
            goto oom;
        }
    }
    if (!json_attach(root, "sample_filter", sample_filter_to_json(&cfg.sample_filter))) {
        goto oom;
    }
    return send_json_object(req, root);

oom:
    cJSON_Delete(root);
    return send_json_object(req, NULL);
}

esp_err_t led_vision_web_ambient_post_handler(httpd_req_t *req)
{
    const led_vision_web_ambient_ops_t *ops = req->user_ctx;
    httpd_resp_set_type(req, "application/json; charset=utf-8");

    size_t content_length = req->content_len;
    if (content_length == 0 || content_length > AMBIENT_POST_MAX) {
        return reject_post_body(req, content_length, "400 Bad Request", "bad body");
    }
    char *buf = malloc(content_length + 1);
    if (buf == NULL) {
        return reject_post_body(req, content_length, "500 Internal Server Error", "oom");
    }
    esp_err_t read_ret = read_post_body(req, buf);
    if (read_ret != ESP_OK) {
        free(buf);
        return read_ret;
    }
    cJSON *root = parse_complete_json(buf, content_length);
    free(buf);
    const char *const root_names[] = {
        "image", "pts", "roi_number", "shift", "sample_filter",
    };
    if (!json_object_has_exactly(root, root_names, sizeof(root_names) / sizeof(root_names[0]))) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_send(req, "{\"ok\":false,\"err\":\"bad json\"}", HTTPD_RESP_USE_STRLEN);
    }

    if (ops == NULL || ops->ctx == NULL || ops->get == NULL || ops->set == NULL) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "{\"ok\":false,\"err\":\"pipeline not bound\"}", HTTPD_RESP_USE_STRLEN);
    }

    esp_ambient_led_cfg_t current = {0};
    esp_err_t err = ops->get(ops->ctx, &current);
    if (err != ESP_OK) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }

    esp_ambient_led_cfg_t cfg = {0};
    bool valid = true;
    cJSON *jimage = cJSON_GetObjectItem(root, "image");
    const char *const image_names[] = {"width", "height", "format"};
    int width = 0;
    int height = 0;
    int format = 0;
    valid = json_object_has_exactly(jimage, image_names, 3);
    valid = valid && json_named_int(jimage, "width", 1, INT32_MAX, &width);
    valid = valid && json_named_int(jimage, "height", 1, INT32_MAX, &height);
    valid = valid && json_named_int(jimage, "format", 0, INT32_MAX, &format);
    valid = valid && width == current.image.width;
    valid = valid && height == current.image.height;
    valid = valid && format == (int)current.image.format;
    cfg.image = current.image;

    cJSON *jpts = cJSON_GetObjectItem(root, "pts");
    const char *const pts_names[] = {"ctrl_points", "start_corner", "winding"};
    valid = valid && json_object_has_exactly(jpts, pts_names, 3);
    cJSON *jpoints = cJSON_GetObjectItem(jpts, "ctrl_points");
    valid = valid && cJSON_IsArray(jpoints);
    valid = valid && cJSON_GetArraySize(jpoints) == ESP_AMBIENT_LED_CTRL_POINT_COUNT;
    for (int i = 0; valid && i < ESP_AMBIENT_LED_CTRL_POINT_COUNT; ++i) {
        cJSON *point = cJSON_GetArrayItem(jpoints, i);
        valid = cJSON_IsArray(point);
        valid = valid && cJSON_GetArraySize(point) == 2;
        esp_ambient_led_pt2_t *xy = &cfg.pts.ctrl_points[i];
        const double xmax = (double)cfg.image.width - 1.0;
        const double ymax = (double)cfg.image.height - 1.0;
        valid = valid && json_float_in_range(cJSON_GetArrayItem(point, 0), 0.0, xmax, &xy->x);
        valid = valid && json_float_in_range(cJSON_GetArrayItem(point, 1), 0.0, ymax, &xy->y);
    }
    int pts_corner = 0;
    int pts_winding = 0;
    valid = valid && json_named_int(jpts, "start_corner", 0, 3, &pts_corner);
    valid = valid && json_named_int(jpts, "winding", 0, 1, &pts_winding);
    cfg.pts.start_corner = (esp_ambient_led_corner_t)pts_corner;
    cfg.pts.winding = (esp_ambient_led_winding_t)pts_winding;

    cJSON *jroi = cJSON_GetObjectItem(root, "roi_number");
    const char *const roi_names[] = {"roi_number", "scale", "start_corner", "winding"};
    valid = valid && json_object_has_exactly(jroi, roi_names, 4);
    cJSON *jroi_count = cJSON_GetObjectItem(jroi, "roi_number");
    const char *const roi_count_names[] = {"top_bottom", "right_left"};
    valid = valid && json_object_has_exactly(jroi_count, roi_count_names, 2);
    valid = valid && parse_optional_u8(jroi_count, "top_bottom", 2, UINT8_MAX, &cfg.roi_number.roi_number.top_bottom);
    valid = valid && parse_optional_u8(jroi_count, "right_left", 2, UINT8_MAX, &cfg.roi_number.roi_number.right_left);
    valid = valid && parse_edge_val_json(cJSON_GetObjectItem(jroi, "scale"), &cfg.roi_number.scale, 0.05, 1.0);
    int roi_corner = 0;
    int roi_winding = 0;
    valid = valid && json_named_int(jroi, "start_corner", 0, 3, &roi_corner);
    valid = valid && json_named_int(jroi, "winding", 0, 1, &roi_winding);
    cfg.roi_number.start_corner = (esp_ambient_led_corner_t)roi_corner;
    cfg.roi_number.winding = (esp_ambient_led_winding_t)roi_winding;

    cJSON *jsh = cJSON_GetObjectItem(root, "shift");
    const char *const shift_names[] = {
        "max_shift", "shift_step", "roi_th", "delay_frames", "recover_frames",
        "rg_ratio_min", "rg_ratio_max", "bg_ratio_min", "bg_ratio_max", "joint_shift",
        "shift_match_count", "start_index",
    };
    valid = valid && json_object_has_exactly(jsh, shift_names, sizeof(shift_names) / sizeof(shift_names[0]));
    valid = valid && parse_edge_val_json(cJSON_GetObjectItem(jsh, "max_shift"), &cfg.shift.max_shift, 0.000001, 0.5);
    valid = valid && parse_edge_val_json(cJSON_GetObjectItem(jsh, "shift_step"), &cfg.shift.shift_step, 0.000001, 0.5);
    valid = valid && parse_edge_val_json(cJSON_GetObjectItem(jsh, "roi_th"), &cfg.shift.roi_th, 0.0, 255.0);
    valid = valid && parse_optional_u8(jsh, "delay_frames", 0, UINT8_MAX, &cfg.shift.delay_frames);
    valid = valid && parse_optional_u8(jsh, "recover_frames", 0, UINT8_MAX, &cfg.shift.recover_frames);
    valid = valid && parse_optional_float(jsh, "rg_ratio_min", 0.0, FLT_MAX, &cfg.shift.rg_ratio_min);
    valid = valid && parse_optional_float(jsh, "rg_ratio_max", 0.0, FLT_MAX, &cfg.shift.rg_ratio_max);
    valid = valid && parse_optional_float(jsh, "bg_ratio_min", 0.0, FLT_MAX, &cfg.shift.bg_ratio_min);
    valid = valid && parse_optional_float(jsh, "bg_ratio_max", 0.0, FLT_MAX, &cfg.shift.bg_ratio_max);
    valid = valid && parse_optional_u8(jsh, "joint_shift", 0, 1, &cfg.shift.joint_shift);
    valid = valid && parse_optional_u8_array(jsh, "shift_match_count", cfg.shift.shift_match_count);
    valid = valid && parse_optional_u8_array(jsh, "start_index", cfg.shift.start_index);

    cJSON *jsf = cJSON_GetObjectItem(root, "sample_filter");
    valid = valid && parse_sample_filter_json(jsf, &cfg.sample_filter);
    valid = valid && validate_sampler_cfg(&cfg);
    cJSON_Delete(root);

    if (!valid) {
        httpd_resp_set_status(req, "400 Bad Request");
        return send_json(req, false, "invalid or unsupported config");
    }

    err = ops->set(ops->ctx, &cfg);
    if (err != ESP_OK) {
        const bool client_error = err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE;
        httpd_resp_set_status(req, client_error ? "400 Bad Request" : operation_error_status(err));
        char msg[96];
        snprintf(msg, sizeof(msg), "apply_cfg: %s", esp_err_to_name(err));
        return send_json(req, false, msg);
    }
    ESP_LOGI(TAG, "Configure 'esp_ambient_led': applied via POST /ambient_ctrl");
    return led_vision_web_ambient_get_handler(req);
}

esp_err_t led_vision_web_pcolor_get_handler(httpd_req_t *req)
{
    const led_vision_web_pcolor_ops_t *ops = req->user_ctx;
    if (ops == NULL || ops->ctx == NULL || ops->get == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_json(req, false, "post color control not bound");
    }
    led_vision_color_policy_cfg_t ctrl = {0};
    esp_err_t err = ops->get(ops->ctx, &ctrl);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    return send_pcolor_json(req, &ctrl);
}

esp_err_t led_vision_web_pcolor_post_handler(httpd_req_t *req)
{
    const led_vision_web_pcolor_ops_t *ops = req->user_ctx;
    if (ops == NULL || ops->ctx == NULL || ops->set == NULL || ops->get == NULL) {
        return reject_post_body(req, req->content_len, "503 Service Unavailable", "post color control not bound");
    }
    if (req->content_len == 0 || req->content_len > PCOLOR_POST_MAX) {
        return reject_post_body(req, req->content_len, "400 Bad Request", "bad body");
    }
    char body[PCOLOR_POST_MAX + 1];
    esp_err_t read_ret = read_post_body(req, body);
    if (read_ret != ESP_OK) {
        return read_ret;
    }
    cJSON *root = parse_complete_json(body, req->content_len);
    const char *const names[] = {
        "saturation_percent", "value_percent", "hue_attraction_enabled",
        "hue_range_degrees", "hue_strength_percent", "min_saturation_percent",
        "hue_center_count",
    };
    led_vision_color_policy_cfg_t ctrl = {0};
    int saturation_percent;
    int value_percent;
    int hue_range_degrees;
    int hue_strength_percent;
    int min_saturation_percent;
    int hue_center_count;
    bool valid = json_object_has_exactly(root, names, sizeof(names) / sizeof(names[0]));
    valid = valid && json_named_int(root, "saturation_percent", 0, INT32_MAX, &saturation_percent);
    valid = valid && json_named_int(root, "value_percent", 0, INT32_MAX, &value_percent);
    valid = valid && json_named_int(root, "hue_range_degrees", 0, 90, &hue_range_degrees);
    valid = valid && json_named_int(root, "hue_strength_percent", 0, 100, &hue_strength_percent);
    valid = valid && json_named_int(root, "min_saturation_percent", 0, 100, &min_saturation_percent);
    valid = valid && json_named_int(root, "hue_center_count", 2, 72, &hue_center_count);
    valid = valid && cJSON_IsBool(cJSON_GetObjectItem(root, "hue_attraction_enabled"));
    if (valid) {
        ctrl.saturation_percent = saturation_percent;
        ctrl.value_percent = value_percent;
        ctrl.hue_attraction_enabled =
            cJSON_IsTrue(cJSON_GetObjectItem(root, "hue_attraction_enabled"));
        ctrl.hue_range_degrees = hue_range_degrees;
        ctrl.hue_strength_percent = hue_strength_percent;
        ctrl.min_saturation_percent = min_saturation_percent;
        ctrl.hue_center_count = hue_center_count;
    }
    cJSON_Delete(root);
    if (!valid) {
        httpd_resp_set_status(req, "400 Bad Request");
        return send_json(req, false, "invalid post color control");
    }

    esp_err_t err = ops->set(ops->ctx, &ctrl);
    if (err != ESP_OK) {
        const bool client_error = err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE;
        httpd_resp_set_status(req, client_error ? "400 Bad Request" : operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    err = ops->get(ops->ctx, &ctrl);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    return send_pcolor_json(req, &ctrl);
}

esp_err_t led_vision_web_camera_ctrl_get_handler(httpd_req_t *req)
{
    const led_vision_web_camera_ops_t *ops = req->user_ctx;
    if (ops == NULL || ops->ctx == NULL || ops->get == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_json(req, false, "camera control not bound");
    }
    led_vision_camera_ctrl_t ctrl = {0};
    esp_err_t err = ops->get(ops->ctx, &ctrl);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    return send_camera_ctrl_json(req, &ctrl);
}

esp_err_t led_vision_web_camera_ctrl_post_handler(httpd_req_t *req)
{
    const led_vision_web_camera_ops_t *ops = req->user_ctx;
    static const char *const names[] = {
        "exposure_auto", "integration_time", "global_gain",
        "ae_target", "ae_weights", "front_light_mode", "back_light_mode",
        "gamma_enabled", "color_correction_enabled", "saturation_enabled",
        "blue_saturation", "red_saturation", "contrast_enabled", "contrast",
        "awb_enabled", "awb_red_gain", "awb_blue_gain",
    };
    if (ops == NULL || ops->ctx == NULL || ops->set == NULL || ops->get == NULL) {
        return reject_post_body(req, req->content_len, "503 Service Unavailable", "camera control not bound");
    }
    if (req->content_len == 0 || req->content_len > 1024) {
        return reject_post_body(req, req->content_len, "400 Bad Request", "bad body");
    }
    char body[1025];
    esp_err_t read_ret = read_post_body(req, body);
    if (read_ret != ESP_OK) {
        return read_ret;
    }
    cJSON *root = parse_complete_json(body, req->content_len);
    led_vision_camera_ctrl_t ctrl = {0};
    int target = 0;
    int integration_time = 0;
    int global_gain = 0;
    int blue_saturation = 0;
    int red_saturation = 0;
    int contrast = 0;
    int awb_red_gain = 0;
    int awb_blue_gain = 0;
    int32_t front_light = 0;
    int32_t back_light = 0;
    int32_t gamma = 0;
    int32_t color_correction = 0;
    int32_t saturation = 0;
    int32_t contrast_enable = 0;
    int32_t awb_enable = 0;
    int32_t exposure_auto = 0;
    cJSON *weights = root ? cJSON_GetObjectItem(root, "ae_weights") : NULL;
    bool valid = json_object_has_exactly(root, names, sizeof(names) / sizeof(names[0]));
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "exposure_auto"), &exposure_auto);
    valid = valid && json_named_int(root, "integration_time", 0, UINT16_MAX, &integration_time);
    valid = valid && json_named_int(root, "global_gain", 0, 0x0fff, &global_gain);
    valid = valid && json_named_int(root, "ae_target", 0, 0x7f, &target);
    valid = valid && cJSON_IsArray(weights);
    valid = valid && cJSON_GetArraySize(weights) == 16;
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "front_light_mode"), &front_light);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "back_light_mode"), &back_light);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "gamma_enabled"), &gamma);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "color_correction_enabled"), &color_correction);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "saturation_enabled"), &saturation);
    valid = valid && json_named_int(root, "blue_saturation", 0, UINT8_MAX, &blue_saturation);
    valid = valid && json_named_int(root, "red_saturation", 0, UINT8_MAX, &red_saturation);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "contrast_enabled"), &contrast_enable);
    valid = valid && json_named_int(root, "contrast", 0, UINT8_MAX, &contrast);
    valid = valid && json_bool_value(cJSON_GetObjectItem(root, "awb_enabled"), &awb_enable);
    valid = valid && json_named_int(root, "awb_red_gain", 0, UINT8_MAX, &awb_red_gain);
    valid = valid && json_named_int(root, "awb_blue_gain", 0, UINT8_MAX, &awb_blue_gain);
    for (int i = 0; valid && i < 16; ++i) {
        int weight = 0;
        valid = json_int_in_range(cJSON_GetArrayItem(weights, i), 0, 3, &weight);
        ctrl.ae_weights[i] = weight;
    }
    ctrl.ae_target = target;
    ctrl.exposure_auto = exposure_auto != 0;
    ctrl.integration_time = integration_time;
    ctrl.global_gain = global_gain;
    ctrl.front_light_mode = front_light != 0;
    ctrl.back_light_mode = back_light != 0;
    ctrl.gamma_enabled = gamma != 0;
    ctrl.color_correction_enabled = color_correction != 0;
    ctrl.saturation_enabled = saturation != 0;
    ctrl.blue_saturation = blue_saturation;
    ctrl.red_saturation = red_saturation;
    ctrl.contrast_enabled = contrast_enable != 0;
    ctrl.contrast = contrast;
    ctrl.awb_enabled = awb_enable != 0;
    ctrl.awb_red_gain = awb_red_gain;
    ctrl.awb_blue_gain = awb_blue_gain;
    cJSON_Delete(root);
    if (!valid) {
        httpd_resp_set_status(req, "400 Bad Request");
        return send_json(req, false, "invalid camera control");
    }
    esp_err_t err = ops->set(ops->ctx, &ctrl);
    if (err != ESP_OK) {
        const bool client_error = err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_SIZE;
        httpd_resp_set_status(req, client_error ? "400 Bad Request" : operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    /* SC101IOT latches manual integration time on a later frame.  Wait for
     * actual readback before replacing the submitted values in the page. */
    const bool manual_exposure = !ctrl.exposure_auto;
    const int32_t requested_integration = ctrl.integration_time;
    const int32_t requested_gain = ctrl.global_gain;
    for (int attempt = 0; attempt < 16; ++attempt) {
        err = ops->get(ops->ctx, &ctrl);
        if (err != ESP_OK) {
            httpd_resp_set_status(req, operation_error_status(err));
            return send_json(req, false, esp_err_to_name(err));
        }
        if (!manual_exposure || (!ctrl.exposure_auto &&
                                 ctrl.integration_time == requested_integration &&
                                 ctrl.global_gain == requested_gain)) {
            return send_camera_ctrl_json(req, &ctrl);
        }
        if (attempt < 15) {
            vTaskDelay(MAX(pdMS_TO_TICKS(100), 1U));
        }
    }
    httpd_resp_set_status(req, "500 Internal Server Error");
    return send_json(req, false, "manual exposure readback did not settle");
}

esp_err_t led_vision_web_led_state_get_handler(httpd_req_t *req)
{
    const led_vision_web_led_ops_t *ops = req->user_ctx;
    if (ops == NULL || ops->ctx == NULL || ops->get == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return send_json(req, false, "LED state not bound");
    }

    uint8_t rgb[LED_STATE_MAX_LEDS * 3];
    int led_count = 0;
    uint32_t frame_seq = 0;
    esp_err_t err = ops->get(ops->ctx, rgb, sizeof(rgb), &led_count, &frame_seq);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, operation_error_status(err));
        return send_json(req, false, esp_err_to_name(err));
    }
    if (led_count <= 0 || led_count > LED_STATE_MAX_LEDS) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return send_json(req, false, "invalid LED state");
    }

    /* A bounded response avoids allocating four cJSON nodes per controller. */
    const size_t body_capacity = (size_t)led_count * 16U + 128U;
    char *body = malloc(body_capacity);
    if (body == NULL) {
        goto response_failed;
    }
    int written = snprintf(body, body_capacity,
                           "{\"ok\":true,\"frame_seq\":%u,\"led_count\":%d,"
                           "\"order\":\"physical_ws2811_index\",\"rgb\":[",
                           (unsigned)frame_seq, led_count);
    if (written < 0 || (size_t)written >= body_capacity) {
        goto response_failed;
    }
    size_t used = (size_t)written;
    for (int i = 0; i < led_count; ++i) {
        const uint8_t *pixel = &rgb[(size_t)i * 3U];
        written = snprintf(body + used, body_capacity - used, "%s[%u,%u,%u]",
                           i == 0 ? "" : ",", (unsigned)pixel[0], (unsigned)pixel[1],
                           (unsigned)pixel[2]);
        if (written < 0 || (size_t)written >= body_capacity - used) {
            goto response_failed;
        }
        used += (size_t)written;
    }
    written = snprintf(body + used, body_capacity - used, "]}");
    if (written < 0 || (size_t)written >= body_capacity - used) {
        goto response_failed;
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t ret = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    free(body);
    return ret;

response_failed:
    free(body);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return send_json(req, false, "LED state response unavailable");
}
