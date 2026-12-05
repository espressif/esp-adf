/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <limits.h>

#include "esp_http_server.h"
#include "esp_log.h"

#include "led_vision_web.h"
#include "led_vision_web_snapshot.h"

#define PIC_SNAPSHOT_TIMEOUT_MS  8000

static const char *const TAG = "LED_VISION_WEB";

esp_err_t led_vision_web_pic_get_handler(httpd_req_t *req)
{
    const led_vision_web_snapshot_ops_t *ops = req->user_ctx;
    if (ops == NULL || ops->ctx == NULL || ops->acquire == NULL || ops->release == NULL) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "pipeline not bound", HTTPD_RESP_USE_STRLEN);
    }
    led_vision_snapshot_t snapshot = {0};
    esp_err_t ret = ops->acquire(ops->ctx, &snapshot, PIC_SNAPSHOT_TIMEOUT_MS);
    if (ret != ESP_OK || snapshot.data == NULL || snapshot.size < 4 || snapshot.size > INT_MAX) {
        ops->release(ops->ctx, &snapshot);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "no frame", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    errno = 0;
    ret = httpd_resp_send(req, (const char *)snapshot.data, (ssize_t)snapshot.size);
    const int send_errno = ret == ESP_ERR_HTTPD_RESP_SEND ? errno : 0;
    ops->release(ops->ctx, &snapshot);
    if (send_errno == ECONNRESET || send_errno == EPIPE || send_errno == ENOTCONN) {
        ESP_LOGD(TAG, "Send '/pic': client disconnected (errno=%d)", send_errno);
        return ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Send '/pic': JPEG response failed, %s, errno=%d", esp_err_to_name(ret), send_errno);
    }
    return ret;
}
