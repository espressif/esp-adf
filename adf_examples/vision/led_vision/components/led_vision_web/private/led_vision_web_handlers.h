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
 * @brief  Serve the embedded configuration page for GET /set
 * @param[in,out]  req  Borrowed HTTP request, valid for this handler call
 * @return
 *       - ESP_OK                     Response sent
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_INVALID_ARG        Request is NULL
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_set_get_handler(httpd_req_t *req);

/**
 * @brief  Return the complete runtime configuration for GET /ambient_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the ambient callbacks
 * @return
 *       - ESP_OK                     Configuration or HTTP error response sent
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_ambient_get_handler(httpd_req_t *req);

/**
 * @brief  Validate and apply a complete configuration via POST /ambient_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the ambient callbacks
 * @return
 *       - ESP_OK                     Configuration or HTTP error response sent
 *       - ESP_FAIL                   Unread request body requires closing the session
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_ambient_post_handler(httpd_req_t *req);

/**
 * @brief  Return application color settings for GET /pcolor_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the color callbacks
 * @return
 *       - ESP_OK                     Settings or HTTP error response sent
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_pcolor_get_handler(httpd_req_t *req);

/**
 * @brief  Apply application color settings from POST /pcolor_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the color callbacks
 * @return
 *       - ESP_OK                     Settings or HTTP error response sent
 *       - ESP_FAIL                   Unread request body requires closing the session
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_pcolor_post_handler(httpd_req_t *req);

/**
 * @brief  Return the SC101IOT image controls for GET /camera_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the camera callbacks
 * @return
 *       - ESP_OK                     Controls or HTTP error response sent
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_camera_ctrl_get_handler(httpd_req_t *req);

/**
 * @brief  Validate and apply SC101IOT image controls from POST /camera_ctrl
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the camera callbacks
 * @return
 *       - ESP_OK                     Controls or HTTP error response sent
 *       - ESP_FAIL                   Unread request body requires closing the session
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_camera_ctrl_post_handler(httpd_req_t *req);

/**
 * @brief  Return the latest successfully refreshed RGB values for GET /led_state
 * @param[in,out]  req  Valid borrowed request; user_ctx borrows the LED-state callbacks
 * @return
 *       - ESP_OK                     LED state or HTTP error response sent
 *       - ESP_ERR_HTTPD_ALLOC_MEM    Response header allocation failed
 *       - ESP_ERR_HTTPD_RESP_HDR     Response headers exceed the HTTPD buffer
 *       - ESP_ERR_HTTPD_RESP_SEND    Response transmission failed
 *       - ESP_ERR_HTTPD_INVALID_REQ  Request is invalid
 */
esp_err_t led_vision_web_led_state_get_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
