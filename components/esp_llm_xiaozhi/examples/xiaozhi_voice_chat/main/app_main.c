/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "adf_event_hub.h"
#include "esp_audio_capture_service.h"
#include "esp_audio_capture_service_setup.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_audio_player_service.h"
#include "esp_audio_player_service_setup.h"
#include "esp_board_manager.h"
#include "esp_board_manager_includes.h"
#include "esp_event.h"
#include "esp_extractor_defaults.h"
#include "esp_llm_xiaozhi.h"
#include "esp_log.h"
#include "esp_media_service.h"
#include "esp_mcp_engine.h"
#include "esp_netif.h"
#include "esp_service.h"
#include "esp_wifi.h"
#include "esp_xiaozhi_info.h"
#include "nvs_flash.h"

#include "sdkconfig.h"

static const char *TAG = "XIAOZHI_AUDIO";

#define WIFI_CONNECTED_BIT  BIT0
#define LLM_CONNECTED_BIT   BIT1

static EventGroupHandle_t s_events;

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi connect request failed: %s", esp_err_to_name(ret));
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi link: disconnected, reconnecting");
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Wi-Fi reconnect request failed: %s", esp_err_to_name(ret));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    }
}

static void llm_event_handler(const adf_event_t *event, void *ctx)
{
    (void)ctx;
    if (event != NULL && event->payload != NULL && event->payload_len == sizeof(esp_llm_event_t)) {
        const esp_llm_event_t *llm_event = event->payload;
        if (llm_event->common_id == ESP_LLM_EVENT_CONNECTED) {
            ESP_LOGD(TAG, "Connect 'xiaozhi': ready");
            xEventGroupSetBits(s_events, LLM_CONNECTED_BIT);
        }
    }
}

static void connect_wifi(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t wifi_cfg = {0};
    strlcpy((char *)wifi_cfg.sta.ssid, CONFIG_XIAOZHI_WIFI_SSID, sizeof(wifi_cfg.sta.ssid));
    strlcpy((char *)wifi_cfg.sta.password, CONFIG_XIAOZHI_WIFI_PASSWORD, sizeof(wifi_cfg.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "Start 'wifi': connected");
}

static void activate_device(esp_llm_xiaozhi_transport_t *out_transport)
{
    char last_code[32] = {0};
    for (;;) {
        esp_xiaozhi_chat_info_t info = {0};
        esp_err_t ret = esp_xiaozhi_chat_get_info(&info);
        if (ret != ESP_OK) {
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGW(TAG, "Get activation info failed: %s; retrying in 5s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        bool pending = info.has_activation_code || info.has_activation_challenge;
        if (!pending) {
            if (info.has_mqtt_config) {
                *out_transport = ESP_LLM_XIAOZHI_TRANSPORT_MQTT;
            } else if (info.has_websocket_config) {
                *out_transport = ESP_LLM_XIAOZHI_TRANSPORT_WEBSOCKET;
            } else {
                *out_transport = ESP_LLM_XIAOZHI_TRANSPORT_AUTO;
            }
            esp_xiaozhi_chat_free_info(&info);
            ESP_LOGI(TAG, "Activate 'device': ready");
            return;
        }
        const char *code = info.activation_code != NULL ? info.activation_code : "";
        if (info.has_activation_code && strcmp(last_code, code) != 0) {
            strlcpy(last_code, code, sizeof(last_code));
            ESP_LOGI(TAG, "Activate 'device': %s, code %s",
                     info.activation_message != NULL ? info.activation_message : "enter code in Xiaozhi console",
                     code);
        }
        if (info.has_activation_challenge) {
            for (int attempt = 0; attempt < 6; attempt++) {
                esp_err_t act_ret = esp_xiaozhi_chat_activate(&info, NULL);
                if (act_ret == ESP_OK) {
                    break;
                }
                if (act_ret == ESP_ERR_TIMEOUT) {
                    vTaskDelay(pdMS_TO_TICKS(5000));
                } else {
                    ESP_LOGW(TAG, "Activate device failed: %s", esp_err_to_name(act_ret));
                    vTaskDelay(pdMS_TO_TICKS(10000));
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
        esp_xiaozhi_chat_free_info(&info);
    }
}

void app_main(void)
{
    s_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_events != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    connect_wifi();

    esp_llm_xiaozhi_cfg_t xiaozhi_cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    activate_device(&xiaozhi_cfg.transport);

    ESP_ERROR_CHECK(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_ADC));
    ESP_ERROR_CHECK(esp_board_manager_init_device_by_name(ESP_BOARD_DEVICE_NAME_AUDIO_DAC));
    ESP_ERROR_CHECK(esp_audio_enc_register_default());
    ESP_ERROR_CHECK(esp_audio_dec_register_default());
    esp_extractor_err_t extractor_ret = esp_extractor_register_default();
    ESP_ERROR_CHECK(extractor_ret < 0 ? ESP_FAIL : ESP_OK);

    esp_mcp_t *mcp = NULL;
    ESP_ERROR_CHECK(esp_mcp_create(&mcp));

    xiaozhi_cfg.mcp_engine = mcp;

    esp_audio_capture_service_cfg_t capture_cfg = ESP_AUDIO_CAPTURE_SERVICE_CFG_DEFAULT();
    esp_capture_service_t *capture = NULL;
    ESP_ERROR_CHECK(esp_audio_capture_service_create(&capture_cfg, &capture));
    esp_audio_capture_service_setup_t capture_setup = {
        .stream_num = 1,
        .fixed_src_sample_rate = xiaozhi_cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.info.audio.sample_rate,
        .streams[0] = {
            .enabled = true,
            .audio_info = xiaozhi_cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.info.audio,
        },
    };
    ESP_ERROR_CHECK(esp_audio_capture_service_apply_setup(capture, &capture_setup));
    xiaozhi_cfg.service.audio_ai_cfg.capture = capture;

    esp_audio_player_service_cfg_t player_cfg = ESP_AUDIO_PLAYER_SERVICE_CFG_DEFAULT();
    esp_player_service_t *player = NULL;
    ESP_ERROR_CHECK(esp_audio_player_service_create(&player_cfg, &player));
    esp_audio_player_service_setup_t player_setup = ESP_AUDIO_PLAYER_SERVICE_SETUP_DEFAULT();
    player_setup.dev_name = ESP_BOARD_DEVICE_NAME_AUDIO_DAC;
    player_setup.fixed_out_sample_info.sample_rate = 16000;
    player_setup.fixed_out_sample_info.bits_per_sample = 16;
    player_setup.fixed_out_sample_info.channel = 1;
    ESP_ERROR_CHECK(esp_audio_player_service_apply_setup(player, &player_setup));

    esp_llm_service_t *llm = NULL;
    ESP_ERROR_CHECK(esp_llm_xiaozhi_create(&xiaozhi_cfg, &llm));
    adf_event_subscribe_info_t subscription = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    subscription.handler = llm_event_handler;
    ESP_ERROR_CHECK(esp_service_event_subscribe(ESP_SERVICE_BASE(llm), &subscription));

    ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(capture), ESP_MEDIA_DEFAULT_STREAM,
                                           ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_UP));
    ESP_ERROR_CHECK(esp_media_service_link(ESP_SERVICE_BASE(llm), ESP_LLM_MEDIA_STREAM_AUDIO_DN,
                                           ESP_SERVICE_BASE(player), ESP_MEDIA_DEFAULT_STREAM));
    ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(player)));
    ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(llm)));

    xEventGroupWaitBits(s_events, LLM_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    ESP_ERROR_CHECK(esp_service_start(ESP_SERVICE_BASE(capture)));
    ESP_ERROR_CHECK(esp_llm_xiaozhi_begin_voice_session(llm, CONFIG_XIAOZHI_WAKE_WORD));
    ESP_LOGI(TAG, "Start 'voice': ready");

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
