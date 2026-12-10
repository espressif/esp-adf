/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_board_manager.h"
#include "esp_event.h"
#include "esp_extractor_defaults.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_service_scheduler.h"
#include "esp_spiffs.h"
#include "nvs_flash.h"

#include "app_priv.h"

#define APP_UPLINK_STACK_BYTES  (4096U)
#define APP_AGENT_STACK_BYTES   (8192U)
#define APP_AGENT_PRIO          (5U)
#define APP_PROMPT_OPEN_FILES   (2U)

static const char *const TAG = "XZ_LITE";

static esp_err_t scheduler(const esp_service_thread_request_t *request, esp_service_thread_cfg_t *cfg, void *ctx)
{
    (void)ctx;
    if (ESP_SERVICE_SCHEDULER_SERVICE_NAME_IS(request, "xiaozhi_lite") &&
        ESP_SERVICE_SCHEDULER_THREAD_NAME_IS(request, ESP_LLM_SERVICE_AUDIO_UP_TASK_NAME)) {
        cfg->is_ext = false;
        cfg->stack_size = APP_UPLINK_STACK_BYTES;
        cfg->core_id = 0;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static void init_nvs(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

static void register_codecs(void)
{
    ESP_ERROR_CHECK(esp_audio_enc_register_default() == ESP_AUDIO_ERR_OK ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_audio_dec_register_default() == ESP_AUDIO_ERR_OK ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_audio_simple_dec_register_default() == ESP_AUDIO_ERR_OK ? ESP_OK : ESP_FAIL);
    /* A positive code means an extractor was already registered. */
    ESP_ERROR_CHECK(esp_extractor_register_default() >= 0 ? ESP_OK : ESP_FAIL);
}

static void cleanup_app(app_t *app, esp_err_t result)
{
    esp_err_t stopped = app_agent_stop(app);
    if (stopped != ESP_OK) {
        ESP_LOGE(TAG, "Stop agent failed: %s", esp_err_to_name(stopped));
    }
    stopped = app_network_stop(app);
    if (stopped != ESP_OK) {
        ESP_LOGE(TAG, "Stop network failed: %s", esp_err_to_name(stopped));
    }
    stopped = app_ui_stop(app);
    if (stopped != ESP_OK) {
        ESP_LOGE(TAG, "Stop UI failed: %s", esp_err_to_name(stopped));
    }

    if (app->llm != NULL || app->audio != NULL || app->network.service != NULL || app->mcp != NULL) {
        ESP_LOGE(TAG, "Cleanup incomplete: retaining app context while services remain active");
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "Run application failed: %s", esp_err_to_name(result));
        }
        return;
    }

    app_event_t pending;
    while (xQueueReceive(app->commands, &pending, 0) == pdTRUE) {
        free(pending.text);
    }
    esp_extractor_unregister_default();
    esp_audio_simple_dec_unregister_default();
    esp_audio_dec_unregister_default();
    esp_audio_enc_unregister_default();
    esp_err_t ret = esp_vfs_spiffs_unregister("prompts");
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Unregister SPIFFS failed: %s", esp_err_to_name(ret));
    }
    ret = esp_board_manager_deinit();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Deinit board manager failed: %s", esp_err_to_name(ret));
    }
    ret = esp_service_scheduler_set_cb(NULL, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Clear scheduler callback failed: %s", esp_err_to_name(ret));
    }
    vEventGroupDelete(app->events);
    vQueueDelete(app->commands);
    free(app);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Run application failed: %s", esp_err_to_name(result));
    }
}

static void agent_task(void *arg)
{
    app_t *app = arg;
    esp_err_t result = app_agent_run(app);
    cleanup_app(app, result);
    vTaskDelete(NULL);
}

void app_main(void)
{
    app_t *app = calloc(1, sizeof(*app));
    if (app == NULL) {
        ESP_LOGE(TAG, "Create application failed: no memory");
        return;
    }
    atomic_init(&app->queue_failed, false);
    atomic_init(&app->agent_running, false);
    atomic_init(&app->volume, CONFIG_XIAOZHI_LITE_VOLUME);
    app->commands = xQueueCreate(APP_EVENT_COUNT, sizeof(app_event_t));
    app->events = xEventGroupCreate();
    if (app->commands == NULL || app->events == NULL) {
        ESP_LOGE(TAG, "Create application failed: no memory for queues");
        if (app->commands != NULL) {
            vQueueDelete(app->commands);
        }
        if (app->events != NULL) {
            vEventGroupDelete(app->events);
        }
        free(app);
        return;
    }

    init_nvs();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_board_manager_init());
    register_codecs();
    esp_vfs_spiffs_conf_t spiffs = {
        .base_path = "/prompts",
        .partition_label = "prompts",
        .max_files = APP_PROMPT_OPEN_FILES,
        .format_if_mount_failed = false,
    };
    ESP_ERROR_CHECK(esp_vfs_spiffs_register(&spiffs));
    ESP_ERROR_CHECK(esp_service_scheduler_set_cb(scheduler, NULL));

    esp_err_t result = app_ui_start(app);
    if (result == ESP_OK) {
        result = app_audio_create(app, false);
    }
    if (result == ESP_OK) {
        /* Confirm pending OTA image once local self-checks pass, before blocking on network/provisioning. */
        esp_err_t confirm_ret = app_ota_confirm();
        if (confirm_ret != ESP_OK) {
            ESP_LOGW(TAG, "Confirm OTA version failed: %s", esp_err_to_name(confirm_ret));
        }
        result = app_network_start(app);
    }
    if (result == ESP_OK) {
        result = app_activation(app);
    }
    if (result == ESP_OK) {
        result = app_agent_start(app);
    }
    if (result == ESP_OK) {
        if (xTaskCreate(agent_task, "xz_agent", APP_AGENT_STACK_BYTES, app, APP_AGENT_PRIO, NULL) == pdPASS) {
            return;
        }
        ESP_LOGE(TAG, "Start agent failed: no memory for task");
        result = ESP_ERR_NO_MEM;
    }

    cleanup_app(app, result);
}
