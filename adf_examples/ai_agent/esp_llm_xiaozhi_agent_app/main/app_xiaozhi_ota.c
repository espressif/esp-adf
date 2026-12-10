/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include "app_xiaozhi_ota.h"

#include <stdio.h>
#include <string.h>

#include "adf_event_hub.h"
#include "xiaozhi_app_display.h"
#include "app_prompt.h"
#include "app_xiaozhi_strings.h"
#include "esp_log.h"
#include "esp_ota_service.h"
#include "esp_ota_service_source_http.h"
#include "esp_ota_service_target_app.h"
#include "esp_service.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "APP_XZ_OTA";

#define OTA_EVT_DONE  BIT0
#define OTA_EVT_FAIL  BIT1
#define OTA_WAIT_MS   (10 * 60 * 1000)

typedef struct {
    EventGroupHandle_t  events;
} ota_wait_t;

esp_err_t app_xiaozhi_ota_confirm_if_pending(void)
{
    bool pending = false;
    esp_err_t ret = esp_ota_service_is_pending_verify(&pending);
    if (ret == ESP_ERR_NOT_SUPPORTED || ret == ESP_ERR_NOT_FOUND) {
        return ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Check pending OTA failed: %s", esp_err_to_name(ret));
        return ret;
    }
    if (!pending) {
        return ESP_OK;
    }
    ESP_LOGD(TAG, "Confirm update: image is pending verification");
    ret = esp_ota_service_confirm_update();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Confirm update failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

static void on_ota_event(const adf_event_t *event, void *ctx)
{
    ota_wait_t *wait = (ota_wait_t *)ctx;
    if (event == NULL || event->payload == NULL ||
        event->payload_len < sizeof(esp_ota_service_event_t) || wait == NULL) {
        return;
    }
    const esp_ota_service_event_t *evt = (const esp_ota_service_event_t *)event->payload;
    switch (evt->id) {
        case ESP_OTA_SERVICE_EVT_ITEM_PROGRESS: {
            char line[48];
            if (evt->progress.total_bytes != 0 && evt->progress.total_bytes != UINT32_MAX) {
                unsigned pct = (unsigned)((evt->progress.bytes_written * 100ULL) / evt->progress.total_bytes);
                snprintf(line, sizeof(line), "%u%%", pct);
            } else {
                snprintf(line, sizeof(line), "%lu KB", (unsigned long)(evt->progress.bytes_written / 1024));
            }
            xiaozhi_app_display_set_message(line);
            break;
        }
        case ESP_OTA_SERVICE_EVT_SESSION_END:
            if (evt->session_end.aborted || evt->session_end.failed_count > 0) {
                xEventGroupSetBits(wait->events, OTA_EVT_DONE | OTA_EVT_FAIL);
            } else {
                xEventGroupSetBits(wait->events, OTA_EVT_DONE);
            }
            break;
        default:
            break;
    }
}

esp_err_t app_xiaozhi_ota_upgrade(esp_player_service_t *player,
                                  const char *firmware_url,
                                  const char *firmware_version)
{
    if (firmware_url == NULL || firmware_url[0] == '\0') {
        ESP_LOGE(TAG, "OTA failed: firmware URL is empty");
        return ESP_ERR_INVALID_ARG;
    }
    if (strncmp(firmware_url, "https://", 8) != 0) {
        ESP_LOGE(TAG, "OTA failed: only HTTPS URLs are supported");
        return ESP_ERR_INVALID_ARG;
    }

    char hint[96];
    snprintf(hint, sizeof(hint), "%s%s", XZ_STR_NEW_VERSION,
             firmware_version != NULL ? firmware_version : "");
    xiaozhi_app_display_set_status(XZ_STR_UPGRADING);
    xiaozhi_app_display_set_message(hint);
    xiaozhi_app_display_set_emotion("thinking");
    if (player != NULL) {
        (void)app_prompt_play(player, XZ_SOUND_UPGRADE, true);
    }
    xiaozhi_app_display_set_message(XZ_STR_PLEASE_WAIT);

    esp_ota_service_cfg_t svc_cfg = ESP_OTA_SERVICE_CFG_DEFAULT();
    esp_ota_service_t *svc = NULL;
    esp_err_t ret = esp_ota_service_create(&svc_cfg, &svc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ota_wait_t wait = {
        .events = xEventGroupCreate(),
    };
    if (wait.events == NULL) {
        ESP_LOGE(TAG, "OTA failed: no memory");
        esp_ota_service_destroy(svc);
        return ESP_ERR_NO_MEM;
    }

    adf_event_subscribe_info_t sub = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    sub.handler = on_ota_event;
    sub.handler_ctx = &wait;
    ret = esp_service_event_subscribe((esp_service_t *)svc, &sub);
    if (ret != ESP_OK) {
        goto fail;
    }

    esp_ota_service_source_t *src = NULL;
    esp_ota_service_target_t *tgt = NULL;
    esp_ota_service_source_http_cfg_t http_cfg = {
        .timeout_ms = 15000,
        .buf_size = 4096,
    };
    ret = esp_ota_service_source_http_create(&http_cfg, &src);
    if (ret == ESP_OK) {
        esp_ota_service_target_app_cfg_t app_cfg = {
            .bulk_flash_erase = true,
        };
        ret = esp_ota_service_target_app_create(&app_cfg, &tgt);
    }
    if (ret != ESP_OK) {
        if (src != NULL && src->destroy != NULL) {
            src->destroy(src);
        }
        if (tgt != NULL && tgt->destroy != NULL) {
            tgt->destroy(tgt);
        }
        goto fail;
    }

    esp_ota_upgrade_item_t item = {
        .uri = firmware_url,
        .partition_label = NULL,
        .source = src,
        .target = tgt,
        .verifier = NULL,
        .checker = NULL,
        .skip_on_fail = false,
        .resumable = true,
    };
    ret = esp_ota_service_set_upgrade_list(svc, &item, 1);
    if (ret != ESP_OK) {
        goto fail;
    }

    ESP_LOGI(TAG, "Start 'ota': %s", firmware_url);
    ret = esp_service_start((esp_service_t *)svc);
    if (ret != ESP_OK) {
        goto fail;
    }

    EventBits_t bits = xEventGroupWaitBits(wait.events, OTA_EVT_DONE | OTA_EVT_FAIL,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(OTA_WAIT_MS));
    if (bits == 0) {
        ESP_LOGE(TAG, "OTA timed out after %u ms; restarting to protect active OTA task",
                 (unsigned)OTA_WAIT_MS);
        esp_restart();
        return ESP_ERR_TIMEOUT;
    }
    if ((bits & OTA_EVT_FAIL) != 0) {
        ret = ESP_FAIL;
        goto fail;
    }

    ESP_LOGI(TAG, "OTA complete: written, rebooting");
    if (esp_ota_service_destroy(svc) == ESP_OK) {
        vEventGroupDelete(wait.events);
    }
    esp_restart();
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(ret));
    if (esp_ota_service_destroy(svc) != ESP_OK) {
        ESP_LOGE(TAG, "Destroy OTA service failed; restarting to protect active OTA task");
        esp_restart();
        return ret;
    }
    vEventGroupDelete(wait.events);
    xiaozhi_app_display_set_status(XZ_STR_ERROR);
    xiaozhi_app_display_set_message("升级失败");
    return ret;
}
