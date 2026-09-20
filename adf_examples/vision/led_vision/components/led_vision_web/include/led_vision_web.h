/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_ambient_led.h"
#include "esp_err.h"

#include "led_vision_web_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/** @brief  Algorithm configuration callbacks borrowed by /ambient_ctrl. */
typedef struct {
    led_vision_sys_t *ctx;                                                      /*!< Borrowed context */
    esp_err_t (*get)(led_vision_sys_t *ctx, esp_ambient_led_cfg_t *out);        /*!< Read configuration */
    esp_err_t (*set)(led_vision_sys_t *ctx, const esp_ambient_led_cfg_t *cfg);  /*!< Apply configuration */
} led_vision_web_ambient_ops_t;

/** @brief  Color post-processing callbacks borrowed by /pcolor_ctrl. */
typedef struct {
    led_vision_sys_t *ctx;                                                              /*!< Borrowed context */
    esp_err_t (*get)(led_vision_sys_t *ctx, led_vision_color_policy_cfg_t *out);        /*!< Read color settings */
    esp_err_t (*set)(led_vision_sys_t *ctx, const led_vision_color_policy_cfg_t *cfg);  /*!< Apply color settings */
} led_vision_web_pcolor_ops_t;

/** @brief  Sensor control callbacks borrowed by /camera_ctrl. */
typedef struct {
    led_vision_camera_ctrl_context_t *ctx;  /*!< Borrowed camera controls */
    esp_err_t (*get)(led_vision_camera_ctrl_context_t *ctx,
                     led_vision_camera_ctrl_t *out);  /*!< Read sensor controls */
    esp_err_t (*set)(led_vision_camera_ctrl_context_t *ctx,
                     const led_vision_camera_ctrl_t *ctrl);  /*!< Apply sensor controls */
} led_vision_web_camera_ops_t;

/** @brief  JPEG frame ownership callbacks borrowed by /pic. */
typedef struct {
    led_vision_sys_t *ctx;  /*!< Borrowed context */
    esp_err_t (*acquire)(led_vision_sys_t *ctx, led_vision_snapshot_t *out,
                         uint32_t timeout_ms);                                /*!< Copy one JPEG frame */
    void (*release)(led_vision_sys_t *ctx, led_vision_snapshot_t *snapshot);  /*!< Release the copy */
} led_vision_web_snapshot_ops_t;

/** @brief  Successfully transmitted RGB state callback borrowed by /led_state. */
typedef struct {
    led_vision_sys_t *ctx;  /*!< Borrowed context */
    esp_err_t (*get)(led_vision_sys_t *ctx, uint8_t *out_rgb, size_t capacity,
                     int *led_count, uint32_t *frame_seq);  /*!< Read transmitted colors */
} led_vision_web_led_ops_t;

/** @brief  Required per-route bindings copied by start; contexts remain borrowed. */
typedef struct {
    led_vision_web_ambient_ops_t   ambient;   /*!< Algorithm configuration */
    led_vision_web_pcolor_ops_t    pcolor;    /*!< Color post-processing */
    led_vision_web_camera_ops_t    camera;    /*!< Sensor controls */
    led_vision_web_snapshot_ops_t  snapshot;  /*!< JPEG ownership */
    led_vision_web_led_ops_t       led;       /*!< Transmitted LED state */
} led_vision_web_ops_t;

/** @brief  Opaque HTTP server resources owned by the application. */
typedef struct led_vision_web *led_vision_web_handle_t;

/**
 * @brief  Allocate HTTP server state without starting a task or opening sockets
 *
 * @param[out]  out  NULL handle slot; receives an owned handle on success
 *
 * @return
 *       - ESP_OK                 Handle created
 *       - ESP_ERR_INVALID_ARG    out is NULL
 *       - ESP_ERR_INVALID_STATE  out already contains a handle
 *       - ESP_ERR_NO_MEM         Context allocation failed
 *
 * @note  May allocate. The owner serializes create/delete and keeps the handle
 *         alive during all calls. Release it with led_vision_web_delete().
 */
esp_err_t led_vision_web_create(led_vision_web_handle_t *out);

/**
 * @brief  Start the configuration HTTP server
 *
 *         The callback table is copied. The owned handle, borrowed group contexts,
 *         and callback code must remain valid until stop succeeds. Requests run
 *         serially in the HTTP task. Callbacks must not call start or stop.
 *
 * @param[in,out]  http  Handle returned by led_vision_web_create()
 * @param[in]      ops   Required business functions and borrowed context
 *
 * @return
 *       - ESP_OK                        Server and routes started
 *       - ESP_ERR_INVALID_ARG           A required argument or HTTP socket limit is invalid
 *       - ESP_ERR_INVALID_STATE         Already running or lifecycle operation in progress
 *       - ESP_ERR_HTTPD_ALLOC_MEM       HTTP server or route allocation failed
 *       - ESP_ERR_HTTPD_TASK            HTTP server task creation failed
 *       - ESP_FAIL                      HTTP socket startup failed
 *       - ESP_ERR_HTTPD_HANDLERS_FULL   Route table capacity is exhausted
 *       - ESP_ERR_HTTPD_HANDLER_EXISTS  A route is already registered
 *
 * @note  Errors from httpd_start() and httpd_register_uri_handler() are propagated.
 *         If route registration and rollback both fail, stop must be retried before reuse.
 */
esp_err_t led_vision_web_start(led_vision_web_handle_t http, const led_vision_web_ops_t *ops);

/**
 * @brief  Stop HTTP after its current request completes and clear callback bindings
 *
 *         Call from an application control task, never a request callback. On
 *         failure, keep http and all group contexts alive and retry. Already stopped succeeds.
 *
 * @param[in,out]  http  Application-owned server context
 *
 * @return
 *       - ESP_OK                 Server stopped and callback bindings cleared
 *       - ESP_ERR_INVALID_ARG    http is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle operation is in progress
 *       - ESP_FAIL               HTTP shutdown failed
 *
 * @note  Errors from httpd_stop() are propagated unchanged.
 */
esp_err_t led_vision_web_stop(led_vision_web_handle_t http);

/**
 * @brief  Stop HTTP and release its owned handle
 *
 * @param[in,out]  handle  Owned handle slot, set to NULL only after successful release
 *
 * @return
 *       - ESP_OK                 Resources released, including an already NULL handle
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle operation is in progress
 *       - ESP_FAIL               Server shutdown failed
 *
 * @note  The owner must stop other API callers before delete. This joins the
 *         current HTTP request. Shutdown errors are propagated and the handle
 *         remains valid for a retry. Do not invoke delete from an HTTP callback.
 */
esp_err_t led_vision_web_delete(led_vision_web_handle_t *handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
