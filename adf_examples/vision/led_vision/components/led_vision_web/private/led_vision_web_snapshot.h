/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/* Private HTTP-task entry points. Callbacks are provided by req->user_ctx.
 * Requests borrow req for the duration of the handler. Return values describe
 * transport success/failure; business errors are sent as HTTP/JSON responses. */

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Return one copied capture JPEG for GET /pic
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the snapshot callbacks
 * @return
 *       - ESP_OK                     Response sent or the JPEG client disconnected
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_pic_get_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
