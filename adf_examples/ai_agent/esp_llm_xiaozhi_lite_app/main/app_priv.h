/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdatomic.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"

#include "sdkconfig.h"

#include "esp_config_storage.h"
#include "esp_lite_audio_service.h"
#include "esp_llm_xiaozhi.h"
#include "esp_wifi_service.h"
#include "esp_xiaozhi_info.h"

#ifdef CONFIG_XIAOZHI_LITE_DISPLAY
struct app_screen;
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define APP_WIFI_SSID_BYTES  (32U)
#define APP_NET_READY        BIT0
#define APP_CONFIG_REQUEST   BIT1
#define APP_EVENT_COUNT      (16U)
#define APP_POLL_MS          (1000U)

typedef enum {
    APP_EVENT_WAKE = 0,
    APP_EVENT_TOGGLE,
    APP_EVENT_EMOTION,
    APP_EVENT_TEXT,
    APP_EVENT_CONNECTED,
    APP_EVENT_DISCONNECTED,
    APP_EVENT_MEDIA_READY,
    APP_EVENT_SPEAKING,
    APP_EVENT_PLAYED,
    APP_EVENT_CHANNEL_CLOSED,
    APP_EVENT_SESSION_ERROR,
    APP_EVENT_ERROR,
    APP_EVENT_REBOOT,
    APP_EVENT_UPGRADE,
} app_event_id_t;

typedef struct {
    app_event_id_t  id;
    esp_err_t       error;
    unsigned int    epoch;
    char           *text;  /*!< Optional owned payload, freed by the main loop */
} app_event_t;

typedef struct {
    esp_config_storage_t            storage;
    esp_wifi_service_profile_mgr_t  profiles;
    esp_wifi_service_t             *service;
    esp_wifi_service_prov_t         provisioning;
    char                            ap_ssid[APP_WIFI_SSID_BYTES];
} app_network_t;

typedef struct {
    esp_lite_audio_service_t *audio;
    esp_llm_service_t        *llm;
    esp_mcp_t                *mcp;
    QueueHandle_t             commands;
    EventGroupHandle_t        events;
    atomic_bool               queue_failed;
    app_network_t             network;
    atomic_bool               agent_running;
    void                     *boot_button;
#ifdef  CONFIG_XIAOZHI_LITE_DISPLAY
    struct app_screen *screen;
#endif  /* CONFIG_XIAOZHI_LITE_DISPLAY */
    bool                         connected;
    bool                         channel;
    bool                         speaking;
    bool                         ready_announced;
    bool                         error_shown;
    bool                         linked_up;
    bool                         linked_down;
    esp_llm_xiaozhi_transport_t  transport;
    atomic_int                   volume;
    atomic_uint                  session_epoch;
} app_t;

void app_notify(app_t *app, app_event_id_t id, esp_err_t error);

esp_err_t app_network_start(app_t *app);
esp_err_t app_network_stop(app_t *app);

esp_err_t app_audio_create(app_t *app, bool record);
esp_err_t app_audio_destroy(app_t *app);
esp_err_t app_prompt(app_t *app, const char *name);
esp_err_t app_activation(app_t *app);

esp_err_t app_ota_confirm(void);
esp_err_t app_ota_update(app_t *app, const esp_xiaozhi_chat_info_t *info);
esp_err_t app_ota_install_url(app_t *app, const char *url);
esp_err_t app_ota_install_and_recover(app_t *app, const char *url);

esp_err_t app_agent_start(app_t *app);
esp_err_t app_agent_run(app_t *app);
esp_err_t app_agent_stop(app_t *app);

esp_err_t app_ui_start(app_t *app);
esp_err_t app_ui_stop(app_t *app);
void app_ui_set(app_t *app, const char *status, const char *emotion, const char *message);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
