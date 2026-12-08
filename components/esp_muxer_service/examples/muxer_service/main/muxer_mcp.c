/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sdkconfig.h"

#include "muxer_mcp.h"

#if CONFIG_ESP_MUXER_SERVICE_MCP_ENABLE

#include <inttypes.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_fourcc.h"
#include "esp_log.h"
#include "esp_media_dummy_service.h"
#include "esp_media_service.h"
#include "esp_muxer_service.h"
#include "esp_muxer_service_mcp.h"
#include "esp_muxer_service_ops.h"
#include "esp_service.h"
#include "esp_service_manager.h"
#include "esp_service_mcp_server.h"
#if CONFIG_ESP_MCP_TRANSPORT_UART
#include "esp_service_mcp_trans_uart.h"
#endif  /* CONFIG_ESP_MCP_TRANSPORT_UART */
#if CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE
#include "esp_media_service_mcp.h"
#endif  /* CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE */
#include "settings.h"

static const char *TAG = "MUXER_MCP";

#if CONFIG_ESP_MCP_TRANSPORT_UART
#ifndef CONFIG_MUXER_MCP_UART_PORT
#define CONFIG_MUXER_MCP_UART_PORT  1
#endif  /* CONFIG_MUXER_MCP_UART_PORT */
#ifndef CONFIG_MUXER_MCP_UART_TX_IO
#define CONFIG_MUXER_MCP_UART_TX_IO  21
#endif  /* CONFIG_MUXER_MCP_UART_TX_IO */
#ifndef CONFIG_MUXER_MCP_UART_RX_IO
#define CONFIG_MUXER_MCP_UART_RX_IO  22
#endif  /* CONFIG_MUXER_MCP_UART_RX_IO */
#ifndef CONFIG_MUXER_MCP_UART_BAUD
#define CONFIG_MUXER_MCP_UART_BAUD  115200
#endif  /* CONFIG_MUXER_MCP_UART_BAUD */
#endif  /* CONFIG_ESP_MCP_TRANSPORT_UART */

#define MUXER_MCP_DRAIN_TASK_STACK  3072
#define MUXER_MCP_DRAIN_TASK_PRIO   5
#define MUXER_MCP_DRAIN_POLL_MS     200

static esp_muxer_service_t *s_muxer;
static esp_media_dummy_service_t *s_src;

static void muxer_mcp_delete_muxer(void)
{
    if (s_muxer == NULL) {
        return;
    }
    /* A failed deinit keeps the service registered, so the handle must stay for a retry */
    if (esp_media_service_deinit(ESP_SERVICE_BASE(s_muxer)) != ESP_OK) {
        ESP_LOGE(TAG, "Deinit muxer failed; keeping the handle");
        return;
    }
    free(s_muxer);
    s_muxer = NULL;
}

/* MCP never carries muxed bytes, so discard streaming output in C to keep the queue from filling up */
static void muxer_mcp_drain_task(void *arg)
{
    (void)arg;
    static uint8_t buffer[1024];
    bool no_stream = false;
    uint64_t drained = 0;
    while (true) {
        esp_service_state_t state = ESP_SERVICE_STATE_UNINITIALIZED;
        (void)esp_service_get_state(ESP_SERVICE_BASE(s_muxer), &state);
        if (state != ESP_SERVICE_STATE_RUNNING && state != ESP_SERVICE_STATE_PAUSED) {
            /* A new run may use another mode; probe the stream again after the next start */
            if (drained > 0) {
                ESP_LOGI(TAG, "Discarded %" PRIu64 " streaming bytes", drained);
                drained = 0;
            }
            no_stream = false;
            vTaskDelay(pdMS_TO_TICKS(MUXER_MCP_DRAIN_POLL_MS));
            continue;
        }
        if (no_stream) {
            vTaskDelay(pdMS_TO_TICKS(MUXER_MCP_DRAIN_POLL_MS));
            continue;
        }
        size_t size = sizeof(buffer);
        esp_err_t ret = esp_muxer_service_read_streaming_data(s_muxer, buffer, &size, MUXER_MCP_DRAIN_POLL_MS);
        if (ret == ESP_OK) {
            drained += size;
        } else if (ret == ESP_ERR_INVALID_SIZE) {
            /* The block stays queued when the buffer is too small; drop it so the queue keeps draining */
            const uint8_t *block = NULL;
            size_t block_size = 0;
            if (esp_muxer_service_acquire_streaming_data(s_muxer, &block, &block_size, 0) == ESP_OK) {
                drained += block_size;
                (void)esp_muxer_service_release_streaming_data(s_muxer);
            }
        } else if (ret != ESP_ERR_TIMEOUT) {
            /* Storage-only run or queue already torn down by stop: wait instead of spinning */
            no_stream = true;
            vTaskDelay(pdMS_TO_TICKS(MUXER_MCP_DRAIN_POLL_MS));
        }
    }
}

esp_err_t muxer_mcp_start(void)
{
    esp_err_t ret = ESP_OK;
    esp_service_manager_t *mgr = NULL;
#if CONFIG_ESP_MCP_TRANSPORT_UART
    esp_service_mcp_trans_t *transport = NULL;
    esp_service_mcp_server_t *server = NULL;
#endif  /* CONFIG_ESP_MCP_TRANSPORT_UART */

    esp_media_dummy_service_cfg_t src_cfg = ESP_MEDIA_DUMMY_SERVICE_CONFIG_DEFAULT();
    src_cfg.role = ESP_MEDIA_ROLE_SRC;
    src_cfg.max_stream_num = 1;
    ESP_GOTO_ON_ERROR(esp_media_dummy_service_create(&src_cfg, &s_src), cleanup, TAG, "Create dummy src failed");

    esp_media_track_info_t audio = {
        .id = 1,
        .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
        .info.audio.codec = ESP_FOURCC_AAC,
    };
    esp_media_track_info_t video = {
        .id = 2,
        .type = ESP_MEDIA_TRACK_TYPE_VIDEO,
        .info.video.codec = ESP_FOURCC_H264,
    };
    ESP_GOTO_ON_ERROR(esp_media_dummy_service_add_track(s_src, ESP_MEDIA_DEFAULT_STREAM, &audio),
                      cleanup, TAG, "Add dummy audio failed");
    ESP_GOTO_ON_ERROR(esp_media_dummy_service_add_track(s_src, ESP_MEDIA_DEFAULT_STREAM, &video),
                      cleanup, TAG, "Add dummy video failed");

    esp_muxer_service_cfg_t muxer_cfg = ESP_MUXER_SERVICE_CFG_DEFAULT();
    muxer_cfg.name = ESP_MUXER_SERVICE_NAME "_mcp";
    ESP_GOTO_ON_ERROR(esp_muxer_service_create(&muxer_cfg, &s_muxer), cleanup, TAG, "Create muxer failed");

    esp_muxer_service_setup_t setup = ESP_MUXER_SERVICE_SETUP_DEFAULT();
    setup.muxer_type = ESP_MUXER_TYPE_TS;
    setup.mode = ESP_MUXER_SERVICE_MODE_STREAMING_ONLY;
    setup.ram_cache_size = MUXER_EXAMPLE_RAM_CACHE;
    ESP_GOTO_ON_ERROR(esp_muxer_service_setup(s_muxer, &setup), cleanup, TAG, "Muxer setup failed");

#if !CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE
    /* Without media MCP there is no link tool, and the muxer refuses to start without a linked source */
    ESP_GOTO_ON_ERROR(esp_media_service_link(ESP_SERVICE_BASE(s_src), ESP_MEDIA_DEFAULT_STREAM,
                                             ESP_SERVICE_BASE(s_muxer), ESP_MEDIA_DEFAULT_STREAM),
                      cleanup, TAG, "Link dummy src to muxer failed");
#endif  /* !CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE */

    esp_service_manager_config_t mgr_cfg = ESP_SERVICE_MANAGER_CONFIG_DEFAULT();
    ESP_GOTO_ON_ERROR(esp_service_manager_create(&mgr_cfg, &mgr), cleanup, TAG, "Create service manager failed");

#if CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE
    ESP_GOTO_ON_ERROR(esp_media_service_mcp_register(mgr), cleanup, TAG, "Register media MCP failed");
#endif  /* CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE */

    const char *muxer_schema = NULL;
    ESP_GOTO_ON_ERROR(esp_muxer_service_mcp_schema_get(&muxer_schema), cleanup, TAG, "Get muxer schema failed");
    esp_service_registration_t muxer_reg = {
        .service = ESP_SERVICE_BASE(s_muxer),
        .category = "muxer",
        .flags = ESP_SERVICE_REG_FLAG_SKIP_BATCH_START | ESP_SERVICE_REG_FLAG_SKIP_BATCH_STOP,
        .tool_desc = muxer_schema,
        .tool_invoke = esp_muxer_service_tool_invoke,
    };
    ESP_GOTO_ON_ERROR(esp_service_manager_register(mgr, &muxer_reg), cleanup, TAG, "Register muxer MCP failed");

#if CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE
    const char *src_schema = NULL;
    ESP_GOTO_ON_ERROR(esp_media_dummy_service_mcp_schema_get(&src_schema), cleanup, TAG, "Get dummy schema failed");
    esp_service_registration_t src_reg = {
        .service = ESP_SERVICE_BASE(s_src),
        .category = "media",
        .flags = ESP_SERVICE_REG_FLAG_SKIP_BATCH_START | ESP_SERVICE_REG_FLAG_SKIP_BATCH_STOP,
        .tool_desc = src_schema,
        .tool_invoke = esp_media_dummy_service_tool_invoke,
    };
    ESP_GOTO_ON_ERROR(esp_service_manager_register(mgr, &src_reg), cleanup, TAG, "Register dummy MCP failed");
#endif  /* CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE */
    ESP_LOGI(TAG, "Muxer + dummy src MCP tools registered");

#if CONFIG_ESP_MCP_TRANSPORT_UART
    esp_service_mcp_uart_config_t uart_cfg = ESP_SERVICE_MCP_UART_CONFIG_DEFAULT();
    uart_cfg.uart_port = CONFIG_MUXER_MCP_UART_PORT;
    uart_cfg.tx_pin = CONFIG_MUXER_MCP_UART_TX_IO;
    uart_cfg.rx_pin = CONFIG_MUXER_MCP_UART_RX_IO;
    uart_cfg.baud_rate = CONFIG_MUXER_MCP_UART_BAUD;
    ESP_GOTO_ON_ERROR(esp_service_mcp_trans_uart_create(&uart_cfg, &transport), cleanup, TAG,
                      "Create UART transport failed");

    esp_service_mcp_server_config_t server_cfg = ESP_SERVICE_MCP_SERVER_CONFIG_DEFAULT();
    ESP_GOTO_ON_ERROR(esp_service_manager_as_tool_provider(mgr, &server_cfg.tool_provider), cleanup, TAG,
                      "Create tool provider failed");
    server_cfg.transport = transport;
    server_cfg.server_name = "muxer-service-example";
    ESP_GOTO_ON_ERROR(esp_service_mcp_server_create(&server_cfg, &server), cleanup, TAG, "Create MCP server failed");
    ESP_GOTO_ON_ERROR(esp_service_mcp_server_start(server), cleanup, TAG, "Start MCP server failed");
    ESP_LOGI(TAG, "MCP UART started: port=%d tx=%d rx=%d baud=%d",
             CONFIG_MUXER_MCP_UART_PORT, CONFIG_MUXER_MCP_UART_TX_IO,
             CONFIG_MUXER_MCP_UART_RX_IO, CONFIG_MUXER_MCP_UART_BAUD);
#else
    ESP_LOGI(TAG, "MCP tools registered; enable CONFIG_ESP_MCP_TRANSPORT_UART to expose them over UART");
#endif  /* CONFIG_ESP_MCP_TRANSPORT_UART */

    /* Created last: the task uses s_muxer for the rest of the program and is never deleted */
    if (xTaskCreate(muxer_mcp_drain_task, "muxer_mcp_drain", MUXER_MCP_DRAIN_TASK_STACK, NULL,
                    MUXER_MCP_DRAIN_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Create streaming drain task failed; read streaming data elsewhere");
    }
    return ESP_OK;

cleanup:
#if CONFIG_ESP_MCP_TRANSPORT_UART
    if (server != NULL) {
        (void)esp_service_mcp_server_destroy(server);
    }
    if (transport != NULL) {
        (void)esp_service_mcp_trans_destroy(transport);
    }
#endif  /* CONFIG_ESP_MCP_TRANSPORT_UART */
    if (mgr != NULL) {
        (void)esp_service_manager_destroy(mgr);
    }
#if !CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE
    if (s_src != NULL && s_muxer != NULL) {
        /* Unlink fails harmlessly if the link step was not reached */
        (void)esp_media_service_unlink(ESP_SERVICE_BASE(s_src), ESP_MEDIA_DEFAULT_STREAM,
                                       ESP_SERVICE_BASE(s_muxer), ESP_MEDIA_DEFAULT_STREAM);
    }
#endif  /* !CONFIG_ESP_MEDIA_SERVICE_MCP_ENABLE */
    muxer_mcp_delete_muxer();
    if (s_src != NULL) {
        (void)esp_media_dummy_service_destroy(s_src);
        s_src = NULL;
    }
    return ret;
}

#else  /* !CONFIG_ESP_MUXER_SERVICE_MCP_ENABLE */

esp_err_t muxer_mcp_start(void)
{
    return ESP_OK;
}

#endif  /* CONFIG_ESP_MUXER_SERVICE_MCP_ENABLE */
