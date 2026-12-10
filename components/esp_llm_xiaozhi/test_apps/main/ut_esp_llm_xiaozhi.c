/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <string.h>

#include "unity.h"

#include "esp_event.h"
#include "esp_llm_xiaozhi.h"
#include "esp_media_provider.h"
#include "esp_media_service.h"
#include "esp_netif.h"
#include "nvs_flash.h"

TEST_CASE("esp_llm_xiaozhi create - invalid args and streams", "[esp_llm_xiaozhi]")
{
    esp_llm_service_t *service = NULL;
    esp_llm_xiaozhi_cfg_t cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_create(NULL, &service));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_create(&cfg, NULL));
    TEST_ASSERT_NULL(service);

    cfg.listening_mode = (esp_xiaozhi_chat_listening_mode_t)99;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.transport = (esp_llm_xiaozhi_transport_t)99;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_DN].enabled = false;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_VIDEO_UP].enabled = true;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.info.audio.codec = ESP_FOURCC_AAC;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.info.audio.channel = 2;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_llm_xiaozhi_create(&cfg, &service));

    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_DN].info.info.audio.sample_rate = 48000;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_llm_xiaozhi_create(&cfg, &service));
    TEST_ASSERT_NULL(service);
}

TEST_CASE("esp_llm_xiaozhi lifecycle - singleton, role, and stopped controls", "[esp_llm_xiaozhi]")
{
    esp_llm_service_t *first = NULL;
    esp_llm_service_t *second = NULL;
    esp_llm_xiaozhi_cfg_t cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    esp_media_role_t role = ESP_MEDIA_ROLE_NONE;
    esp_xiaozhi_chat_handle_t chat = 0;

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_begin_voice_session(NULL, "hi"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_start_listening(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_stop_listening(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_service_cancel_response(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_close_audio_channel(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_get_chat(NULL, &chat));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_flush_downlink_eos(NULL));

    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_xiaozhi_create(&cfg, &first));
    TEST_ASSERT_NOT_NULL(first);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_get_role(ESP_SERVICE_BASE(first), &role));
    TEST_ASSERT_EQUAL(ESP_MEDIA_ROLE_SRC_SINK, role);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_create(&cfg, &second));
    TEST_ASSERT_NULL(second);

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_begin_voice_session(first, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_begin_voice_session(first, ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_begin_voice_session(first, "hi"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_start_listening(first));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_stop_listening(first));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_service_cancel_response(first));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_close_audio_channel(first));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_llm_xiaozhi_get_chat(first, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_llm_xiaozhi_get_chat(first, &chat));
    TEST_ASSERT_EQUAL(0, chat);
    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_xiaozhi_flush_downlink_eos(first));

    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_service_destroy(&first));
    TEST_ASSERT_NULL(first);

    /* Singleton slot is released after destroy. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_xiaozhi_create(&cfg, &second));
    TEST_ASSERT_NOT_NULL(second);
    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_service_destroy(&second));
    TEST_ASSERT_NULL(second);

    /* Sample rate 0 normalizes to 16 kHz on both service and provider metadata. */
    cfg = ESP_LLM_XIAOZHI_CFG_DEFAULT();
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_UP].info.info.audio.sample_rate = 0;
    cfg.service.streams[ESP_LLM_MEDIA_STREAM_AUDIO_DN].info.info.audio.sample_rate = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_xiaozhi_create(&cfg, &second));
    esp_media_provider_t provider = {0};
    esp_media_track_info_t track = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_get_provider(ESP_SERVICE_BASE(second),
                                                             ESP_LLM_MEDIA_STREAM_AUDIO_DN, &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_provider_get_track_info(&provider, 0, &track));
    TEST_ASSERT_EQUAL(ESP_LLM_XIAOZHI_DEFAULT_SAMPLE_RATE, track.info.audio.sample_rate);
    TEST_ASSERT_EQUAL(ESP_OK, esp_llm_service_destroy(&second));
    TEST_ASSERT_NULL(second);
}
