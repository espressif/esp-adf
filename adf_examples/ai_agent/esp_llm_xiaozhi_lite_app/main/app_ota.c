/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_system.h"
#include "sdkconfig.h"
#include "app_priv.h"

#include "esp_ota_service.h"
#include "esp_ota_service_source_http.h"
#include "esp_ota_service_target_app.h"

#define APP_OTA_HTTP_TIMEOUT_MS  (15000U)
#define APP_OTA_BUFFER_BYTES     (4096U)
#define APP_OTA_SESSION_MS       (600000U)
#define APP_OTA_RESULT_COUNT     (1U)
#define APP_OTA_ITEM_COUNT       (1U)
#define APP_OTA_PROGRESS_BYTES   (24U)

static const char *const TAG = "XZ_OTA";

#ifdef CONFIG_XIAOZHI_LITE_OTA
static void ota_event(const adf_event_t *event, void *ctx)
{
    if (event == NULL || event->event_id != ESP_OTA_SERVICE_EVT_SESSION_END || event->payload == NULL ||
        event->payload_len < sizeof(esp_ota_service_event_t)) {
        return;
    }
    const esp_ota_service_event_t *ota = event->payload;
    esp_err_t result = ota->error;
    if (result == ESP_OK &&
        (ota->session_end.aborted || ota->session_end.failed_count != 0 || ota->session_end.skipped_count != 0 ||
         ota->session_end.success_count != APP_OTA_ITEM_COUNT)) {
        result = ESP_FAIL;
    }
    /* Only the terminal session event completes the caller's wait. */
    xQueueOverwrite((QueueHandle_t)ctx, &result);
}

static esp_err_t install_firmware(app_t *app, const char *uri)
{
    QueueHandle_t result_queue = xQueueCreate(APP_OTA_RESULT_COUNT, sizeof(esp_err_t));
    if (result_queue == NULL) {
        ESP_LOGE(TAG, "Install firmware failed: no memory for completion queue");
        return ESP_ERR_NO_MEM;
    }
    esp_ota_service_cfg_t cfg = ESP_OTA_SERVICE_CFG_DEFAULT();
    cfg.write_chunk_size = APP_OTA_BUFFER_BYTES;
    esp_ota_service_t *service = NULL;
    esp_ota_service_source_t *source = NULL;
    esp_ota_service_target_t *target = NULL;
    esp_err_t ret = esp_ota_service_create(&cfg, &service);
    if (ret != ESP_OK) {
        goto cleanup;  /* Service helper already logged. */
    }
    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.event_id = ESP_OTA_SERVICE_EVT_SESSION_END;
    sub.handler = ota_event;
    sub.handler_ctx = result_queue;
    ret = esp_service_event_subscribe((esp_service_t *)service, &sub);
    if (ret != ESP_OK) {
        goto cleanup;  /* Event helper already logged. */
    }
    esp_ota_service_source_http_cfg_t http = {
        .timeout_ms = APP_OTA_HTTP_TIMEOUT_MS,
        .buf_size = APP_OTA_BUFFER_BYTES,
    };
    ret = esp_ota_service_source_http_create(&http, &source);
    if (ret != ESP_OK) {
        goto cleanup;  /* Source helper already logged. */
    }
    ret = esp_ota_service_target_app_create(NULL, &target);
    if (ret != ESP_OK) {
        goto cleanup;  /* Target helper already logged. */
    }
    /* The activation response already selected the firmware version. */
    esp_ota_upgrade_item_t item = {
        .uri = uri,
        .source = source,
        .target = target,
    };
    ret = esp_ota_service_set_upgrade_list(service, &item, APP_OTA_ITEM_COUNT);
    /* Ownership transfers on entry, including when setting the list fails. */
    source = NULL;
    target = NULL;
    if (ret != ESP_OK) {
        goto cleanup;  /* Upgrade-list helper already logged. */
    }
    ret = esp_service_start((esp_service_t *)service);
    if (ret != ESP_OK) {
        goto cleanup;  /* Service helper already logged. */
    }
    TickType_t started = xTaskGetTickCount();
    int32_t last_percent = -1;
    while (xQueueReceive(result_queue, &ret, pdMS_TO_TICKS(APP_POLL_MS)) != pdTRUE) {
        if ((TickType_t)(xTaskGetTickCount() - started) >= pdMS_TO_TICKS(APP_OTA_SESSION_MS)) {
            /* Do not free source or callback state while a worker may still be using it. */
            ESP_LOGE(TAG, "Install firmware failed: session timeout, restarting");
            esp_restart();
        }
        int32_t percent = -1;
        esp_err_t progress_ret = esp_ota_service_get_progress(service, NULL, NULL, &percent);
        if (progress_ret == ESP_OK && percent >= 0 && percent != last_percent) {
            char progress[APP_OTA_PROGRESS_BYTES];
            snprintf(progress, sizeof(progress), "%" PRId32 "%%", percent);
            app_ui_set(app, NULL, NULL, progress);
            last_percent = percent;
        }
    }

cleanup:
    /* The service stops its worker before removing subscriptions and owned IO. */
    if (service != NULL) {
        esp_err_t destroy_ret = esp_ota_service_destroy(service);
        if (destroy_ret != ESP_OK) {
            ESP_LOGE(TAG, "Destroy OTA service failed: %s; restarting", esp_err_to_name(destroy_ret));
            esp_restart();
        }
    }
    if (source != NULL) {
        source->destroy(source);
    }
    if (target != NULL) {
        target->destroy(target);
    }
    vQueueDelete(result_queue);
    return ret;
}
#endif  /* CONFIG_XIAOZHI_LITE_OTA */

esp_err_t app_ota_confirm(void)
{
    bool pending = false;
    esp_err_t ret = esp_ota_service_is_pending_verify(&pending);
    if (ret == ESP_ERR_NOT_SUPPORTED || ret == ESP_ERR_NOT_FOUND) {
        return ESP_OK;  /* Rollback disabled or running a factory image without OTA state. */
    }
    if (ret != ESP_OK) {
        return ret;  /* Service helper already logged. */
    }
    if (pending) {
        ret = esp_ota_service_confirm_update();
        if (ret != ESP_OK) {
            return ret;  /* Service helper already logged. */
        }
    }
    return ESP_OK;
}

esp_err_t app_ota_install_url(app_t *app, const char *url)
{
    if (app == NULL || url == NULL || url[0] == '\0') {
        ESP_LOGE(TAG, "Install firmware failed: invalid argument");
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(url, "https://", 8) != 0) {
        ESP_LOGE(TAG, "Install firmware failed: only HTTPS URLs are supported");
        return ESP_ERR_INVALID_ARG;
    }
#ifdef CONFIG_XIAOZHI_LITE_OTA
    esp_err_t ret = install_firmware(app, url);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Firmware installed, restarting");
        esp_restart();
    }
    return ret;
#else
    (void)app;
    (void)url;
    ESP_LOGW(TAG, "Firmware update disabled by CONFIG_XIAOZHI_LITE_OTA");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_XIAOZHI_LITE_OTA */
}

esp_err_t app_ota_install_and_recover(app_t *app, const char *url)
{
    esp_err_t ota_ret = app_ota_install_url(app, url);
    ESP_LOGW(TAG, "Firmware upgrade failed: %s; continuing with current firmware", esp_err_to_name(ota_ret));
    app_ui_set(app, "升级失败", "warning", "继续使用当前固件");
    esp_err_t ret = app_audio_create(app, false);
    if (ret == ESP_OK) {
        (void)app_prompt(app, "exclamation.ogg");
    }
    return ret;
}

esp_err_t app_ota_update(app_t *app, const esp_xiaozhi_chat_info_t *info)
{
    if (app == NULL || info == NULL) {
        ESP_LOGE(TAG, "Update firmware failed: application or activation info is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (!info->has_new_version || info->firmware_url == NULL || info->firmware_url[0] == '\0') {
        return ESP_OK;
    }
    if (strncmp(info->firmware_url, "https://", 8) != 0) {
        ESP_LOGW(TAG, "Update firmware skipped: only HTTPS URLs are supported");
        return ESP_OK;
    }
#ifdef CONFIG_XIAOZHI_LITE_OTA
    app_ui_set(app, "升级中…", "download", "");
    if (app_prompt(app, "upgrade.ogg") != ESP_OK) {
        ESP_LOGW(TAG, "Play upgrade prompt: playback failed, continuing update");
    }
    /* Release the shared audio codec before allocating the TLS download resources. */
    esp_err_t ret = app_audio_destroy(app);
    if (ret != ESP_OK) {
        return ret;  /* Audio service helper already logged. */
    }
    return app_ota_install_and_recover(app, info->firmware_url);
#else
    ESP_LOGD(TAG, "Firmware update available, installation disabled");
    return ESP_OK;
#endif  /* CONFIG_XIAOZHI_LITE_OTA */
}
