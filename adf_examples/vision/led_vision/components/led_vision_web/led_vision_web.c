/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"

#include "led_vision_web.h"
#include "led_vision_web_handlers.h"
#include "led_vision_web_snapshot.h"

/** @brief  Caller-owned HTTP resources, initialized to zero before first use. */
struct led_vision_web {
    httpd_handle_t        handle;  /*!< Server handle, retained if stop fails */
    atomic_bool           busy;    /*!< Rejects concurrent lifecycle operations */
    led_vision_web_ops_t  ops;     /*!< Business functions and borrowed pipeline context */
};

static const char *const TAG = "LED_VISION_WEB";

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/set");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t register_uri(httpd_handle_t server, const httpd_uri_t *uri)
{
    esp_err_t err = httpd_register_uri_handler(server, uri);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Register HTTP route failed: uri=%s, method=%d, %s", uri->uri, uri->method, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t start_server(led_vision_web_handle_t http, const led_vision_web_ops_t *ops)
{
    if (http->handle != NULL) {
        ESP_LOGW(TAG, "Start 'HTTP server': rejected, already running");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_FALSE(ops != NULL &&
                            ops->ambient.ctx != NULL && ops->ambient.get != NULL && ops->ambient.set != NULL &&
                            ops->pcolor.ctx != NULL && ops->pcolor.get != NULL && ops->pcolor.set != NULL &&
                            ops->camera.ctx != NULL && ops->camera.get != NULL && ops->camera.set != NULL &&
                            ops->snapshot.ctx != NULL &&
                            ops->snapshot.acquire != NULL && ops->snapshot.release != NULL &&
                            ops->led.ctx != NULL && ops->led.get != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "Start 'HTTP server' failed: required route bindings missing");

    http->ops = *ops;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 16;
    config.stack_size = 8192;
    /* Mobile browsers may briefly retain sockets while reloading /set.  Let
     * the server reclaim the least-recently-used connection instead of
     * rejecting the page's first control request. */
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&http->handle, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Start 'HTTP server' failed: %s", esp_err_to_name(err));
        http->handle = NULL;
        memset(&http->ops, 0, sizeof(http->ops));
        return err;
    }

    const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_get_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t set_get_uri = {
        .uri = "/set",
        .method = HTTP_GET,
        .handler = led_vision_web_set_get_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t ambient_get_uri = {
        .uri = "/ambient_ctrl",
        .method = HTTP_GET,
        .handler = led_vision_web_ambient_get_handler,
        .user_ctx = &http->ops.ambient,
    };
    const httpd_uri_t ambient_post_uri = {
        .uri = "/ambient_ctrl",
        .method = HTTP_POST,
        .handler = led_vision_web_ambient_post_handler,
        .user_ctx = &http->ops.ambient,
    };
    const httpd_uri_t pcolor_get_uri = {
        .uri = "/pcolor_ctrl",
        .method = HTTP_GET,
        .handler = led_vision_web_pcolor_get_handler,
        .user_ctx = &http->ops.pcolor,
    };
    const httpd_uri_t pcolor_post_uri = {
        .uri = "/pcolor_ctrl",
        .method = HTTP_POST,
        .handler = led_vision_web_pcolor_post_handler,
        .user_ctx = &http->ops.pcolor,
    };
    const httpd_uri_t camera_ctrl_get_uri = {
        .uri = "/camera_ctrl",
        .method = HTTP_GET,
        .handler = led_vision_web_camera_ctrl_get_handler,
        .user_ctx = &http->ops.camera,
    };
    const httpd_uri_t camera_ctrl_post_uri = {
        .uri = "/camera_ctrl",
        .method = HTTP_POST,
        .handler = led_vision_web_camera_ctrl_post_handler,
        .user_ctx = &http->ops.camera,
    };
    const httpd_uri_t pic_get_uri = {
        .uri = "/pic",
        .method = HTTP_GET,
        .handler = led_vision_web_pic_get_handler,
        .user_ctx = &http->ops.snapshot,
    };
    const httpd_uri_t led_state_get_uri = {
        .uri = "/led_state",
        .method = HTTP_GET,
        .handler = led_vision_web_led_state_get_handler,
        .user_ctx = &http->ops.led,
    };
    const httpd_uri_t *const routes[] = {
        /* Pages. */
        &root_uri,
        &set_get_uri,

        /* Configuration GET/POST pairs. */
        &ambient_get_uri,
        &ambient_post_uri,
        &pcolor_get_uri,
        &pcolor_post_uri,
        &camera_ctrl_get_uri,
        &camera_ctrl_post_uri,

        /* Runtime image and output state. */
        &pic_get_uri,
        &led_state_get_uri,
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        err = register_uri(http->handle, routes[i]);
        if (err != ESP_OK) {
            esp_err_t stop_err = httpd_stop(http->handle);
            if (stop_err == ESP_OK) {
                http->handle = NULL;
                memset(&http->ops, 0, sizeof(http->ops));
            }
            if (stop_err != ESP_OK) {
                ESP_LOGE(TAG, "Stop 'HTTP server' failed: route registration cleanup, %s", esp_err_to_name(stop_err));
            }
            return err;
        }
    }

    ESP_LOGI(TAG, "Start 'HTTP server': port=%u, handlers=%u",
             (unsigned int)config.server_port,
             (unsigned int)(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}

esp_err_t led_vision_web_create(led_vision_web_handle_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "Create HTTP context failed: output is NULL");
    ESP_RETURN_ON_FALSE(*out == NULL, ESP_ERR_INVALID_STATE, TAG, "Create HTTP context failed: already allocated");
    led_vision_web_handle_t http = calloc(1, sizeof(*http));
    ESP_RETURN_ON_FALSE(http != NULL, ESP_ERR_NO_MEM, TAG, "Create HTTP context failed: out of memory");
    atomic_init(&http->busy, false);
    *out = http;
    return ESP_OK;
}

esp_err_t led_vision_web_start(led_vision_web_handle_t http, const led_vision_web_ops_t *ops)
{
    ESP_RETURN_ON_FALSE(http != NULL, ESP_ERR_INVALID_ARG, TAG, "Start 'HTTP server' failed: context is NULL");
    if (atomic_exchange(&http->busy, true)) {
        ESP_LOGW(TAG, "Start 'HTTP server': rejected, lifecycle operation in progress");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = start_server(http, ops);
    atomic_store(&http->busy, false);
    return ret;
}

esp_err_t led_vision_web_stop(led_vision_web_handle_t http)
{
    ESP_RETURN_ON_FALSE(http != NULL, ESP_ERR_INVALID_ARG, TAG, "Stop 'HTTP server' failed: context is NULL");
    if (atomic_exchange(&http->busy, true)) {
        ESP_LOGW(TAG, "Stop 'HTTP server': rejected, lifecycle operation in progress");
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = http->handle != NULL ? httpd_stop(http->handle) : ESP_OK;
    if (ret == ESP_OK) {
        http->handle = NULL;
        memset(&http->ops, 0, sizeof(http->ops));
    } else {
        ESP_LOGE(TAG, "Stop 'HTTP server' failed: %s", esp_err_to_name(ret));
    }
    atomic_store(&http->busy, false);
    return ret;
}

esp_err_t led_vision_web_delete(led_vision_web_handle_t *handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, TAG, "Delete HTTP context failed: handle slot is NULL");
    if (*handle == NULL) {
        return ESP_OK;
    }
    esp_err_t ret = led_vision_web_stop(*handle);
    if (ret != ESP_OK) {
        return ret;  /* Stop already logged; preserve the handle for retry. */
    }
    free(*handle);
    *handle = NULL;
    return ESP_OK;
}
