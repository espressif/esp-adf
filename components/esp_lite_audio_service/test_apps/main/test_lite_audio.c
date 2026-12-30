/**
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "unity.h"
#include "unity_test_runner.h"

#include "dev_audio_codec.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_codec_dev.h"
#include "esp_lite_audio_service.h"
#include "esp_media_provider.h"
#ifdef CONFIG_LITE_AUDIO_TEST_PROMPTS
#include "esp_extractor_defaults.h"
#include "esp_spiffs.h"
#endif  /* CONFIG_LITE_AUDIO_TEST_PROMPTS */

#define TEST_WAIT_MS       (20000U)
#define TEST_OUTPUT_BIT    BIT0
#define TEST_ERROR_BIT     BIT1
#define TEST_WAKE_BIT      BIT2
#define TEST_STREAM_BIT    BIT3
#define TEST_AMPLITUDE     (1000)
#define TEST_OUTPUT_CALLS  (4U)
#define TEST_STRESS_CALLS  (240U)
#define TEST_CODEC_CYCLES  (20U)
#define TEST_STACK_MARGIN  (4096U)
#define TEST_SIGNAL_BLOCK  (12U)
#define TEST_NOISE_FACTOR  (1664525U)
#define TEST_NOISE_OFFSET  (1013904223U)
#define TEST_NOISE_SHIFT   (16U)

#define TEST_XIAOZHI_CODEC_STACK  (28672U)
#define TEST_INVALID_STACK_SIZE   (1024U * 1024U + 1U)

typedef enum {
    TEST_OPUS_DEFAULT = 0,
    TEST_OPUS_CONSTRAINED,
    TEST_OPUS_STRESS,
    TEST_OPUS_XIAOZHI,
} test_opus_profile_t;

typedef enum {
    TEST_SIGNAL_SILENCE = 0,
    TEST_SIGNAL_NOISE,
    TEST_SIGNAL_TONE,
    TEST_SIGNAL_COUNT,
} test_signal_t;

/** @brief  Per-test PCM source/sink and event observations. */
typedef struct {
    EventGroupHandle_t  events;           /*!< Completion and error synchronization */
    unsigned            reads;            /*!< Capture-task-owned source counter */
    unsigned            writes;           /*!< Codec-task output delivery counter */
    unsigned            nonzero;          /*!< Nonzero decoded samples */
    unsigned            unexpected;       /*!< PCM samples changed unexpectedly */
    int16_t             last_sample;      /*!< Last non-zero sample observed */
    bool                exact;            /*!< PCM bypass should preserve samples */
    bool                slow;             /*!< Emulate bounded slow device writes */
    bool                varied;           /*!< Alternate silence, noise and square-wave input */
    bool                ch1_only;         /*!< Generate 2ch ADC data with mic signal on channel 1 */
    bool                sw_volume;        /*!< Force DAC hardware volume unsupported to test software scaling */
    uint32_t            noise;            /*!< Capture-owned deterministic noise state */
    unsigned            target_calls;     /*!< Output writes required for completion */
    TaskHandle_t        capture_task;     /*!< Capture task identity observed in ADC read */
    TaskHandle_t        playback_task;    /*!< Codec task observed in DAC write */
    uint32_t            read_delay_ms;    /*!< Simulated ADC frame duration */
    int                 adc_gain;         /*!< Last microphone gain in dB */
    bool                fail_gain;        /*!< Reject the requested gain after ADC open */
    uint8_t             dac_volume;       /*!< Last hardware DAC volume set */
    atomic_uint         in_sample_rate;   /*!< Active ADC sample rate on mock duplex bus */
    atomic_uint         out_sample_rate;  /*!< Active DAC sample rate on mock duplex bus */
    uint32_t            last_in_rate;     /*!< Last ADC sample rate configured */
    uint32_t            last_out_rate;    /*!< Last DAC sample rate configured */
} test_audio_t;

static test_audio_t *s_mock_audio = NULL;
static dev_audio_codec_config_t s_mock_adc_cfg = {0};
static dev_audio_codec_handles_t s_mock_adc_handles = {0};
static dev_audio_codec_handles_t s_mock_dac_handles = {0};

static bool mock_hw_is_open(const audio_hw_base_t *h)
{
    (void)h;
    return true;
}

static int mock_codec_enable(const audio_codec_if_t *h, bool enable)
{
    (void)h;
    (void)enable;
    return ESP_CODEC_DEV_OK;
}

static int mock_codec_mute(const audio_codec_if_t *h, int ch_mask, bool mute)
{
    (void)h;
    (void)ch_mask;
    (void)mute;
    return ESP_CODEC_DEV_OK;
}

static int mock_adc_set_gain(const audio_codec_if_t *h, int ch_mask, float db)
{
    (void)h;
    (void)ch_mask;
    if (s_mock_audio) {
        s_mock_audio->adc_gain = (int)db;
        if (s_mock_audio->fail_gain && db == 30) {
            return ESP_CODEC_DEV_DRV_ERR;
        }
    }
    return ESP_CODEC_DEV_OK;
}

static int mock_dac_set_vol(const audio_codec_if_t *h, int ch_mask, float db)
{
    (void)h;
    (void)ch_mask;
    if (s_mock_audio != NULL && s_mock_audio->sw_volume) {
        return ESP_CODEC_DEV_NOT_SUPPORT;
    }
    if (s_mock_audio != NULL) {
        s_mock_audio->dac_volume = (uint8_t)(db >= 0.0f ? 100 : (db <= -50.0f ? 0 : 100 + (int)(db * 2.0f)));
    }
    return ESP_CODEC_DEV_OK;
}

static int mock_data_open(const audio_codec_data_if_t *h, void *data_cfg, int cfg_size)
{
    (void)h;
    (void)data_cfg;
    (void)cfg_size;
    return ESP_CODEC_DEV_OK;
}

static bool mock_data_is_open(const audio_codec_data_if_t *h)
{
    (void)h;
    return true;
}

static int mock_data_set_fmt(const audio_codec_data_if_t *h, esp_codec_dev_type_t dev_type,
                             esp_codec_dev_sample_info_t *fs)
{
    (void)h;
    test_audio_t *audio = s_mock_audio;
    if (audio == NULL || fs == NULL) {
        return ESP_CODEC_DEV_OK;
    }
    if ((dev_type & ESP_CODEC_DEV_TYPE_IN) != 0) {
        unsigned peer = atomic_load(&audio->out_sample_rate);
        if (peer != 0 && peer != fs->sample_rate) {
            return ESP_CODEC_DEV_NOT_SUPPORT;
        }
        atomic_store(&audio->in_sample_rate, fs->sample_rate);
        audio->last_in_rate = fs->sample_rate;
    }
    if ((dev_type & ESP_CODEC_DEV_TYPE_OUT) != 0) {
        unsigned peer = atomic_load(&audio->in_sample_rate);
        if (peer != 0 && peer != fs->sample_rate) {
            return ESP_CODEC_DEV_NOT_SUPPORT;
        }
        atomic_store(&audio->out_sample_rate, fs->sample_rate);
        audio->last_out_rate = fs->sample_rate;
    }
    return ESP_CODEC_DEV_OK;
}

static int mock_data_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t dev_type, bool enable)
{
    (void)h;
    test_audio_t *audio = s_mock_audio;
    if (audio != NULL && !enable) {
        if ((dev_type & ESP_CODEC_DEV_TYPE_IN) != 0) {
            atomic_store(&audio->in_sample_rate, 0);
        }
        if ((dev_type & ESP_CODEC_DEV_TYPE_OUT) != 0) {
            atomic_store(&audio->out_sample_rate, 0);
        }
    }
    return ESP_CODEC_DEV_OK;
}

static int mock_data_close(const audio_codec_data_if_t *h)
{
    (void)h;
    return ESP_CODEC_DEV_OK;
}

static int mock_data_read(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    test_audio_t *audio = s_mock_audio;
    if (audio == NULL || data == NULL || size <= 0) {
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    audio->capture_task = xTaskGetCurrentTaskHandle();
    int16_t *samples = (int16_t *)data;
    if (audio->ch1_only) {
        size_t frames = (size_t)size / (2 * sizeof(*samples));
        for (size_t i = 0; i < frames; i++) {
            samples[i * 2] = 0;
            samples[i * 2 + 1] = i % 32 < 16 ? TEST_AMPLITUDE : -TEST_AMPLITUDE;
        }
    } else {
        size_t count = (size_t)size / sizeof(*samples);
        for (size_t i = 0; i < count; i++) {
            samples[i] = i % 32 < 16 ? TEST_AMPLITUDE : -TEST_AMPLITUDE;
            if (audio->varied) {
                unsigned phase = audio->reads / TEST_SIGNAL_BLOCK % TEST_SIGNAL_COUNT;
                if (phase == TEST_SIGNAL_SILENCE) {
                    samples[i] = 0;
                } else if (phase == TEST_SIGNAL_NOISE) {
                    audio->noise = audio->noise * TEST_NOISE_FACTOR + TEST_NOISE_OFFSET;
                    samples[i] = (int16_t)(audio->noise >> TEST_NOISE_SHIFT);
                }
            }
        }
    }
    audio->reads++;
    vTaskDelay(pdMS_TO_TICKS(audio->read_delay_ms > 0 ? audio->read_delay_ms : 20U));
    return ESP_CODEC_DEV_OK;
}

static int mock_data_write(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    test_audio_t *audio = s_mock_audio;
    if (audio == NULL || data == NULL || size <= 0) {
        return ESP_CODEC_DEV_INVALID_ARG;
    }
    audio->playback_task = xTaskGetCurrentTaskHandle();
    const int16_t *samples = (const int16_t *)data;
    size_t count = (size_t)size / sizeof(*samples);
    for (size_t i = 0; i < count; i++) {
        if (samples[i] != 0) {
            audio->nonzero++;
            audio->last_sample = samples[i];
        }
        if (audio->exact && samples[i] != TEST_AMPLITUDE && samples[i] != -TEST_AMPLITUDE) {
            audio->unexpected++;
        }
    }
    if (audio->slow) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (++audio->writes >= audio->target_calls && audio->nonzero != 0) {
        xEventGroupSetBits(audio->events, TEST_OUTPUT_BIT);
    }
    return ESP_CODEC_DEV_OK;
}

static const audio_hw_adc_if_t s_mock_adc_hw = {
    .ops = {
        .enable  = mock_codec_enable,
        .mute    = mock_codec_mute,
        .set_vol = mock_adc_set_gain,
    },
};

static const audio_hw_dac_if_t s_mock_dac_hw = {
    .ops = {
        .enable  = mock_codec_enable,
        .mute    = mock_codec_mute,
        .set_vol = mock_dac_set_vol,
    },
};

static const audio_codec_if_t s_mock_adc_codec_if = {
    .hw_base = {.is_open = mock_hw_is_open},
    .adc_if  = &s_mock_adc_hw,
};

static const audio_codec_if_t s_mock_dac_codec_if = {
    .hw_base = {.is_open = mock_hw_is_open},
    .dac_if  = &s_mock_dac_hw,
};

static const audio_codec_data_if_t s_mock_data_if = {
    .open    = mock_data_open,
    .is_open = mock_data_is_open,
    .set_fmt = mock_data_set_fmt,
    .enable  = mock_data_enable,
    .read    = mock_data_read,
    .write   = mock_data_write,
    .close   = mock_data_close,
};

static void ensure_mock_devices(void)
{
    if (s_mock_adc_handles.codec_dev == NULL) {
        esp_codec_dev_cfg_t adc_dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN,
            .codec_if = &s_mock_adc_codec_if,
            .data_if = &s_mock_data_if,
        };
        s_mock_adc_handles.codec_dev = esp_codec_dev_new(&adc_dev_cfg);
        TEST_ASSERT_NOT_NULL(s_mock_adc_handles.codec_dev);
    }
    if (s_mock_dac_handles.codec_dev == NULL) {
        esp_codec_dev_cfg_t dac_dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_OUT,
            .codec_if = &s_mock_dac_codec_if,
            .data_if = &s_mock_data_if,
        };
        s_mock_dac_handles.codec_dev = esp_codec_dev_new(&dac_dev_cfg);
        TEST_ASSERT_NOT_NULL(s_mock_dac_handles.codec_dev);
    }
}

esp_err_t __wrap_esp_board_manager_get_device_handle(const char *dev_name, void **device_handle)
{
    if (dev_name == NULL || device_handle == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    ensure_mock_devices();
    if (strcmp(dev_name, ESP_BOARD_DEVICE_NAME_AUDIO_ADC) == 0) {
        *device_handle = &s_mock_adc_handles;
        return ESP_OK;
    }
    if (strcmp(dev_name, ESP_BOARD_DEVICE_NAME_AUDIO_DAC) == 0) {
        *device_handle = &s_mock_dac_handles;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t __wrap_esp_board_manager_get_device_config(const char *dev_name, void **config)
{
    if (dev_name == NULL || config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(dev_name, ESP_BOARD_DEVICE_NAME_AUDIO_ADC) == 0) {
        *config = &s_mock_adc_cfg;
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

static void audio_event(const adf_event_t *event, void *ctx)
{
    test_audio_t *audio = ctx;
    EventBits_t bit = 0;
    switch (event->event_id) {
        case ESP_LITE_AUDIO_EVENT_ERROR:
            bit = TEST_ERROR_BIT;
            break;
        case ESP_LITE_AUDIO_EVENT_WAKEUP:
            bit = TEST_WAKE_BIT;
            break;
        case ESP_LITE_AUDIO_EVENT_STREAM_FINISHED:
            bit = TEST_STREAM_BIT;
            break;
        default:
            break;
    }
    if (bit != 0) {
        xEventGroupSetBits(audio->events, bit);
    }
}

static esp_lite_audio_service_t *s_tracked_service = NULL;
static EventGroupHandle_t s_tracked_events = NULL;
#ifdef CONFIG_LITE_AUDIO_TEST_PROMPTS
static bool s_prompts_mounted = false;
#endif  /* CONFIG_LITE_AUDIO_TEST_PROMPTS */

void tearDown(void)
{
    if (s_tracked_service != NULL) {
        (void)esp_service_stop(ESP_SERVICE_BASE(s_tracked_service));
        (void)esp_media_service_set_provider(ESP_SERVICE_BASE(s_tracked_service),
                                             ESP_LITE_AUDIO_STREAM_PLAYBACK, NULL);
        (void)esp_lite_audio_service_destroy(&s_tracked_service);
    }
    if (s_tracked_events != NULL) {
        vEventGroupDelete(s_tracked_events);
        s_tracked_events = NULL;
    }
    s_mock_audio = NULL;
#ifdef CONFIG_LITE_AUDIO_TEST_PROMPTS
    if (s_prompts_mounted) {
        (void)esp_vfs_spiffs_unregister("test_prompts");
        s_prompts_mounted = false;
    }
#endif  /* CONFIG_LITE_AUDIO_TEST_PROMPTS */
}

static void prepare(test_audio_t *audio, esp_lite_audio_service_cfg_t *cfg)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_audio_enc_register_default());
    TEST_ASSERT_EQUAL(ESP_OK, esp_audio_dec_register_default());
    TEST_ASSERT_EQUAL(ESP_OK, esp_audio_simple_dec_register_default());
    ensure_mock_devices();
    *audio = (test_audio_t) {0};
    audio->target_calls = TEST_OUTPUT_CALLS;
    audio->events = xEventGroupCreate();
    TEST_ASSERT_NOT_NULL(audio->events);
    s_tracked_events = audio->events;
    s_mock_audio = audio;
    s_mock_adc_cfg = (dev_audio_codec_config_t) {
        .codec_adc_cfg = {.label = "FL"},
    };
    *cfg = (esp_lite_audio_service_cfg_t)ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
    cfg->playback.volume = 100;
}

static void observe(esp_lite_audio_service_t *service, test_audio_t *audio)
{
    s_tracked_service = service;
    adf_event_subscribe_info_t info = ADF_EVENT_SUBSCRIBE_INFO_DEFAULT();
    info.handler = audio_event;
    info.handler_ctx = audio;
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_event_subscribe(ESP_SERVICE_BASE(service), &info));
}

static void finish(esp_lite_audio_service_t **service, test_audio_t *audio)
{
    esp_err_t stopped = esp_service_stop(ESP_SERVICE_BASE(*service));
    esp_err_t unlinked =
        esp_media_service_set_provider(ESP_SERVICE_BASE(*service), ESP_LITE_AUDIO_STREAM_PLAYBACK, NULL);
    esp_err_t destroyed = esp_lite_audio_service_destroy(service);
    s_tracked_service = NULL;
    vEventGroupDelete(audio->events);
    s_tracked_events = NULL;
    s_mock_audio = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, stopped);
    TEST_ASSERT_EQUAL(ESP_OK, unlinked);
    TEST_ASSERT_EQUAL(ESP_OK, destroyed);
    TEST_ASSERT_NULL(*service);
}

static void loopback(esp_lite_audio_service_cfg_t *cfg, test_audio_t *audio)
{
    esp_lite_audio_service_t *service = NULL;
    size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(cfg, &service));
    observe(service, audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                     ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK));
    esp_err_t started = esp_service_start(ESP_SERVICE_BASE(service));
    EventBits_t bits = started == ESP_OK ? xEventGroupWaitBits(audio->events, TEST_OUTPUT_BIT | TEST_ERROR_BIT, pdFALSE,
                                                               pdFALSE, pdMS_TO_TICKS(TEST_WAIT_MS))
                                         : 0;
    size_t active = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    TaskHandle_t codec_task = xTaskGetHandle(ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME);
    unsigned codec_spare = codec_task != NULL ? (unsigned)uxTaskGetStackHighWaterMark(codec_task) : 0;
    unsigned capture_spare =
        audio->capture_task != NULL ? (unsigned)uxTaskGetStackHighWaterMark(audio->capture_task) : 0;
    finish(&service, audio);
    printf("Codec %" PRIu32 ": active heap delta %u bytes, capture reads %u, playback writes %u\n",
           cfg->record.audio_info.codec, (unsigned)(before - active), audio->reads, audio->writes);
    printf("Minimum free stack: capture %u bytes, codec %u of %" PRIu32 " bytes\n",
           capture_spare, codec_spare, cfg->codec_task.stack_size);
    TEST_ASSERT_EQUAL(ESP_OK, started);
    TEST_ASSERT_BITS(TEST_OUTPUT_BIT | TEST_ERROR_BIT, TEST_OUTPUT_BIT, bits);
    TEST_ASSERT_GREATER_THAN(0, audio->nonzero);
    TEST_ASSERT_EQUAL(0, audio->unexpected);
    TEST_ASSERT_NOT_NULL(codec_task);
    TEST_ASSERT_EQUAL_PTR(codec_task, audio->playback_task);
    TEST_ASSERT_NOT_EQUAL(audio->capture_task, audio->playback_task);
}

TEST_CASE("create - invalid buffers, afe and stacks: no handle escapes", "[lite_audio]")
{
    esp_lite_audio_service_cfg_t cfg = ESP_LITE_AUDIO_SERVICE_CFG_DEFAULT();
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(-1, cfg.record.mic_gain_db);
    cfg.record.mic_gain_db = -2;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.mic_gain_db = 61;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.mic_gain_db = 0;
    cfg.queue_bytes = 1024;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.queue_bytes = 8192;
    cfg.audio_info.channel = 3;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.audio_info.channel = 1;
    cfg.record.afe.mask = 0x2U;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.afe.mask = ESP_LITE_AUDIO_AFE_NONE;
    cfg.record.afe.wake.model_partition = "";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.afe.wake.model_partition = NULL;
    cfg.record_task.stack_size = 2047;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record_task.stack_size = TEST_INVALID_STACK_SIZE;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record_task.stack_size = 0;

    cfg.record.audio_info.codec = ESP_AUDIO_TYPE_MP3;
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
    cfg.record.frame_ms = 30;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    cfg.record.frame_ms = 60;
    cfg.record.audio_info.sample_rate = 44100;
    cfg.audio_info.sample_rate = 44100;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(&cfg, &service));
    TEST_ASSERT_NULL(service);
}

TEST_CASE("control - NULL and stopped handles: errors preserve ownership", "[lite_audio]")
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_create(NULL, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_destroy(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_service_start(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_service_stop(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_enable_record(NULL, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_enable_playback(NULL, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_set_volume(NULL, 101));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(NULL, "/prompt.ogg"));

    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    s_tracked_service = service;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lite_audio_service_enable_record(service, true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "file://"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "file://spiffs"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lite_audio_service_play_tone(service, "file://sdcard/a.ogg"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lite_audio_service_play_tone(service, "file://spiffs/popup.ogg"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lite_audio_service_play_tone(service, "/a.ogg"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "popup.ogg"));
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_destroy(&service));
    s_tracked_service = NULL;
    vEventGroupDelete(audio.events);
    s_tracked_events = NULL;
    s_mock_audio = NULL;
    TEST_ASSERT_NULL(service);
}

TEST_CASE("capture - board ADC layout label auto-detects multi-channel mic", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.exact = true;
    audio.ch1_only = true;
    s_mock_adc_cfg.codec_adc_cfg.label = "RE,FL";
    loopback(&cfg, &audio);
}

TEST_CASE("capture - ADC gain failure releases device for retry", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.mic_gain_db = 30;
    audio.fail_gain = true;
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_NOT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(30, audio.adc_gain);
    finish(&service, &audio);

    prepare(&audio, &cfg);
    cfg.record.mic_gain_db = 30;
    loopback(&cfg, &audio);
    TEST_ASSERT_EQUAL(30, audio.adc_gain);
}

TEST_CASE("duplex - PCM loopback: samples preserved", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.exact = true;
    loopback(&cfg, &audio);
}

static void g711_loopback(esp_audio_type_t type)
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.audio_info.codec = type;
    loopback(&cfg, &audio);
}

TEST_CASE("duplex - G711A loopback: decoded PCM delivered", "[lite_audio]")
{
    g711_loopback(ESP_AUDIO_TYPE_G711A);
}

TEST_CASE("duplex - G711U loopback: decoded PCM delivered", "[lite_audio]")
{
    g711_loopback(ESP_AUDIO_TYPE_G711U);
}

static void opus_loopback(test_opus_profile_t profile)
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    if (profile != TEST_OPUS_DEFAULT) {
        cfg.queue_bytes = 2048;
        cfg.max_frame_bytes = 4096;
        cfg.record_task.stack_size = 4096;
    }
    if (profile == TEST_OPUS_XIAOZHI) {
        cfg.codec_task.stack_size = TEST_XIAOZHI_CODEC_STACK;
    }
    cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
    cfg.record.audio_info.bitrate = 24000;
    cfg.record.frame_ms = 60;
    if (profile == TEST_OPUS_DEFAULT || profile == TEST_OPUS_CONSTRAINED) {
        loopback(&cfg, &audio);
        return;
    }
    audio.varied = true;
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                     ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK));
    uint32_t expected_stack = cfg.codec_task.stack_size != 0 ? cfg.codec_task.stack_size : 32768U;
    unsigned minimum_spare = expected_stack;
    unsigned completed = 0;
    esp_err_t result = ESP_OK;
    EventBits_t bits = 0;
    for (unsigned cycle = 0; cycle < TEST_CODEC_CYCLES; cycle++) {
        audio.writes = 0;
        audio.nonzero = 0;
        audio.target_calls = cycle == 0 ? TEST_STRESS_CALLS : TEST_OUTPUT_CALLS;
        xEventGroupClearBits(audio.events, TEST_OUTPUT_BIT | TEST_ERROR_BIT);
        result = esp_service_start(ESP_SERVICE_BASE(service));
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_playback(service, false);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_playback(service, true);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_record(service, false);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_record(service, true);
        }
        if (result != ESP_OK) {
            break;
        }
        bits = xEventGroupWaitBits(audio.events, TEST_OUTPUT_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                   pdMS_TO_TICKS(TEST_WAIT_MS));
        TaskHandle_t task = xTaskGetHandle(ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME);
        unsigned spare = task != NULL ? (unsigned)uxTaskGetStackHighWaterMark(task) : 0;
        if (spare < minimum_spare) {
            minimum_spare = spare;
        }
        result = esp_service_stop(ESP_SERVICE_BASE(service));
        if (result != ESP_OK || (bits & (TEST_OUTPUT_BIT | TEST_ERROR_BIT)) != TEST_OUTPUT_BIT) {
            break;
        }
        completed++;
    }
    finish(&service, &audio);
    printf("Opus stress: %u cycles, minimum free codec stack %u of %" PRIu32 " bytes\n",
           completed, minimum_spare, expected_stack);
    TEST_ASSERT_EQUAL(ESP_OK, result);
    TEST_ASSERT_BITS(TEST_OUTPUT_BIT | TEST_ERROR_BIT, TEST_OUTPUT_BIT, bits);
    TEST_ASSERT_EQUAL(TEST_CODEC_CYCLES, completed);
    TEST_ASSERT_GREATER_OR_EQUAL(TEST_STACK_MARGIN, minimum_spare);
}

TEST_CASE("duplex - Opus 60ms from 20ms reads: packet boundaries retained", "[lite_audio]")
{
    opus_loopback(TEST_OPUS_DEFAULT);
}

TEST_CASE("duplex - constrained Opus buffers: PCM delivered with smaller allocation", "[lite_audio]")
{
    opus_loopback(TEST_OPUS_CONSTRAINED);
}

TEST_CASE("duplex - Opus with cancel and restart: codec stack margin retained", "[lite_audio][stress]")
{
    opus_loopback(TEST_OPUS_STRESS);
}

TEST_CASE("duplex - Xiaozhi Opus with smaller stacks: repeated PCM delivery retains margin", "[lite_audio][stress]")
{
    opus_loopback(TEST_OPUS_XIAOZHI);
}

TEST_CASE("duplex - AAC ADTS loopback: decoded PCM delivered", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.audio_info.codec = ESP_AUDIO_TYPE_AAC;
    cfg.record.audio_info.bitrate = 32000;
    loopback(&cfg, &audio);
}

TEST_CASE("playback - rate and channel conversion: stereo PCM delivered", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.audio_info.sample_rate = cfg.audio_info.sample_rate;
    cfg.audio_info.sample_rate *= 2;
    cfg.audio_info.channel = 2;
    loopback(&cfg, &audio);
    TEST_ASSERT_EQUAL(cfg.audio_info.sample_rate, audio.last_in_rate);
    TEST_ASSERT_EQUAL(cfg.audio_info.sample_rate, audio.last_out_rate);
}

TEST_CASE("capture - acquired frame across stop: destroy waits for release", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.playback.enable = false;
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    esp_media_provider_t provider;
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_get_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    esp_err_t acquired = esp_media_provider_acquire_frame(&provider, &frame, TEST_WAIT_MS);
    size_t frame_size = acquired == ESP_OK ? frame.size : 0;
    uintptr_t frame_align = acquired == ESP_OK ? (uintptr_t)frame.data % sizeof(int16_t) : 0;
    esp_err_t stopped = esp_service_stop(ESP_SERVICE_BASE(service));
    esp_err_t refused = esp_lite_audio_service_destroy(&service);
    int16_t sample = (acquired == ESP_OK && frame.data != NULL && frame.size >= sizeof(int16_t))
                         ? ((int16_t *)frame.data)[0]
                         : 0;
    esp_err_t released = acquired == ESP_OK ? esp_media_provider_release_frame(&provider, &frame) : ESP_OK;
    esp_err_t destroyed = esp_lite_audio_service_destroy(&service);
    s_tracked_service = NULL;
    vEventGroupDelete(audio.events);
    s_tracked_events = NULL;
    s_mock_audio = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, acquired);
    TEST_ASSERT_GREATER_THAN(0, frame_size);
    TEST_ASSERT_EQUAL(0, frame_align);
    TEST_ASSERT_EQUAL(ESP_OK, stopped);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, refused);
    TEST_ASSERT_EQUAL(TEST_AMPLITUDE, sample);
    TEST_ASSERT_EQUAL(ESP_OK, released);
    TEST_ASSERT_EQUAL(ESP_OK, destroyed);
    TEST_ASSERT_NULL(service);
}

TEST_CASE("lifecycle - repeated start and cancel: new PCM resumes", "[lite_audio][stress]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_link(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                     ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK));
    esp_err_t result = ESP_OK;
    EventBits_t bits = TEST_OUTPUT_BIT;
    unsigned completed = 0;
    for (unsigned i = 0; i < 20; i++) {
        xEventGroupClearBits(audio.events, TEST_OUTPUT_BIT | TEST_ERROR_BIT);
        result = esp_service_start(ESP_SERVICE_BASE(service));
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_playback(service, false);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_playback(service, true);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_record(service, false);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_enable_record(service, true);
        }
        if (result == ESP_OK) {
            result = esp_lite_audio_service_set_volume(service, 50);
        }
        if (result != ESP_OK) {
            break;
        }
        bits = xEventGroupWaitBits(audio.events, TEST_OUTPUT_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                   pdMS_TO_TICKS(TEST_WAIT_MS));
        result = esp_service_stop(ESP_SERVICE_BASE(service));
        if (result != ESP_OK || (bits & (TEST_OUTPUT_BIT | TEST_ERROR_BIT)) != TEST_OUTPUT_BIT) {
            break;
        }
        completed++;
    }
    finish(&service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, result);
    TEST_ASSERT_BITS(TEST_OUTPUT_BIT | TEST_ERROR_BIT, TEST_OUTPUT_BIT, bits);
    TEST_ASSERT_EQUAL(20U, completed);
}

TEST_CASE("duplex - slow output with small queues: both directions progress", "[lite_audio][stress]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.slow = true;
    cfg.queue_bytes = 2048;
    loopback(&cfg, &audio);
    TEST_ASSERT_GREATER_THAN(TEST_OUTPUT_CALLS, audio.reads);
}

TEST_CASE("duplex - slow output with G711A: capture encoding completes without stalling", "[lite_audio][stress]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.slow = true;
    cfg.queue_bytes = 2048;
    cfg.record.audio_info.codec = ESP_AUDIO_TYPE_G711A;
    loopback(&cfg, &audio);
}

typedef struct {
    esp_media_audio_info_t  format;
    int16_t                 pcm[320];
    const void             *data;
    size_t                  data_size;
    unsigned                total_frames;
    bool                    trailing_eos;
    unsigned                acquired;
    unsigned                released;
} test_stream_t;

static esp_err_t stream_track_num(void *ctx, uint16_t *count)
{
    (void)ctx;
    *count = 1;
    return ESP_OK;
}

static esp_err_t stream_track_info(void *ctx, uint16_t index, esp_media_track_info_t *info)
{
    (void)index;
    test_stream_t *stream = ctx;
    *info = (esp_media_track_info_t) {.type = ESP_MEDIA_TRACK_TYPE_AUDIO, .info.audio = stream->format};
    return ESP_OK;
}

static esp_err_t stream_acquire(void *ctx, esp_media_frame_t *frame, uint32_t timeout_ms)
{
    (void)timeout_ms;
    test_stream_t *stream = ctx;
    unsigned data_frames = stream->total_frames != 0 ? stream->total_frames : 1U;
    unsigned total = data_frames + (stream->trailing_eos ? 1U : 0U);
    if (stream->acquired >= total) {
        return ESP_ERR_TIMEOUT;
    }
    bool is_trailing_eos = stream->trailing_eos && stream->acquired == data_frames;
    stream->acquired++;
    if (is_trailing_eos) {
        *frame = (esp_media_frame_t) {
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = NULL,
            .size = 0,
            .flags = ESP_MEDIA_FRAME_FLAG_EOS,
        };
    } else {
        *frame = (esp_media_frame_t) {
            .type = ESP_MEDIA_TRACK_TYPE_AUDIO,
            .data = (void *)(stream->data != NULL ? stream->data : stream->pcm),
            .size = stream->data != NULL ? stream->data_size : sizeof(stream->pcm),
            .flags = (!stream->trailing_eos && stream->acquired == data_frames) ? ESP_MEDIA_FRAME_FLAG_EOS : 0,
        };
    }
    return ESP_OK;
}

static esp_err_t stream_release(void *ctx, esp_media_frame_t *frame)
{
    (void)frame;
    test_stream_t *stream = ctx;
    stream->released++;
    return ESP_OK;
}

TEST_CASE("stream - final payload with EOS: completion follows write and release", "[lite_audio]")
{
    static const esp_media_provider_ops_t ops = {
        .get_track_num = stream_track_num,
        .get_track_info = stream_track_info,
        .acquire_frame = stream_acquire,
        .release_frame = stream_release,
    };
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.enable = false;
    test_stream_t stream = {
        .format = {
            .codec = ESP_AUDIO_TYPE_PCM,
            .sample_rate = cfg.audio_info.sample_rate,
            .bits_per_sample = cfg.audio_info.bits_per_sample,
            .channel = cfg.audio_info.channel,
        },
    };
    for (size_t i = 0; i < sizeof(stream.pcm) / sizeof(stream.pcm[0]); i++) {
        stream.pcm[i] = TEST_AMPLITUDE;
    }
    esp_media_provider_t provider = {.ops = &ops, .ctx = &stream};
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_set_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    EventBits_t bits = xEventGroupWaitBits(audio.events, TEST_STREAM_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TEST_WAIT_MS));
    finish(&service, &audio);
    TEST_ASSERT_BITS(TEST_STREAM_BIT | TEST_ERROR_BIT, TEST_STREAM_BIT, bits);
    TEST_ASSERT_EQUAL(1, stream.acquired);
    TEST_ASSERT_EQUAL(1, stream.released);
    TEST_ASSERT_EQUAL(1, audio.writes);
    TEST_ASSERT_EQUAL(320, audio.nonzero);
}

TEST_CASE("playback - 24-bit PCM with ch_cvt and rate_cvt: stereo PCM delivered", "[lite_audio]")
{
    static const esp_media_provider_ops_t ops = {
        .get_track_num = stream_track_num,
        .get_track_info = stream_track_info,
        .acquire_frame = stream_acquire,
        .release_frame = stream_release,
    };
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.enable = false;
    cfg.audio_info.sample_rate *= 2;
    cfg.audio_info.channel = 2;

    uint8_t pcm24[160 * 3];
    for (size_t i = 0; i < 160; i++) {
        int32_t s = ((int32_t)TEST_AMPLITUDE) << 8;
        pcm24[i * 3 + 0] = (uint8_t)(s & 0xFF);
        pcm24[i * 3 + 1] = (uint8_t)((s >> 8) & 0xFF);
        pcm24[i * 3 + 2] = (uint8_t)((s >> 16) & 0xFF);
    }
    test_stream_t stream = {
        .format = {
            .codec = ESP_AUDIO_TYPE_PCM,
            .sample_rate = 16000U,
            .bits_per_sample = 24,
            .channel = 1,
        },
        .data = pcm24,
        .data_size = sizeof(pcm24),
    };
    esp_media_provider_t provider = {.ops = &ops, .ctx = &stream};
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_set_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    EventBits_t bits = xEventGroupWaitBits(audio.events, TEST_STREAM_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TEST_WAIT_MS));
    finish(&service, &audio);
    TEST_ASSERT_BITS(TEST_STREAM_BIT | TEST_ERROR_BIT, TEST_STREAM_BIT, bits);
    TEST_ASSERT_EQUAL(1, stream.acquired);
    TEST_ASSERT_EQUAL(1, stream.released);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    TEST_ASSERT_GREATER_THAN(0, audio.nonzero);
    TEST_ASSERT_INT_WITHIN(50, TEST_AMPLITUDE, audio.last_sample);
}

TEST_CASE("playback - 32-bit PCM with wildcard config and software volume: exact amplitude", "[lite_audio]")
{
    static const esp_media_provider_ops_t ops = {
        .get_track_num = stream_track_num,
        .get_track_info = stream_track_info,
        .acquire_frame = stream_acquire,
        .release_frame = stream_release,
    };
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.sw_volume = true;
    cfg.record.enable = false;
    cfg.playback.volume = 50;

    int32_t pcm32[160];
    for (size_t i = 0; i < 160; i++) {
        pcm32[i] = ((int32_t)TEST_AMPLITUDE) << 16;
    }
    test_stream_t stream = {
        .format = {
            .codec = ESP_AUDIO_TYPE_PCM,
            .sample_rate = 16000U,
            .bits_per_sample = 32,
            .channel = 1,
        },
        .data = pcm32,
        .data_size = sizeof(pcm32),
    };
    esp_media_provider_t provider = {.ops = &ops, .ctx = &stream};
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_set_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    EventBits_t bits = xEventGroupWaitBits(audio.events, TEST_STREAM_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TEST_WAIT_MS));
    finish(&service, &audio);
    TEST_ASSERT_BITS(TEST_STREAM_BIT | TEST_ERROR_BIT, TEST_STREAM_BIT, bits);
    TEST_ASSERT_EQUAL(1, stream.acquired);
    TEST_ASSERT_EQUAL(1, stream.released);
    TEST_ASSERT_EQUAL(1, audio.writes);
    TEST_ASSERT_EQUAL(160, audio.nonzero);
    TEST_ASSERT_EQUAL(TEST_AMPLITUDE / 2, audio.last_sample);
}

TEST_CASE("stream - full playback queue retains all downlink frames and trailing EOS", "[lite_audio][stress]")
{
    static const esp_media_provider_ops_t ops = {
        .get_track_num = stream_track_num,
        .get_track_info = stream_track_info,
        .acquire_frame = stream_acquire,
        .release_frame = stream_release,
    };
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.slow = true;
    cfg.record.enable = false;
    cfg.queue_bytes = 2048;

    test_stream_t stream = {
        .format = {
            .codec = ESP_AUDIO_TYPE_PCM,
            .sample_rate = cfg.audio_info.sample_rate,
            .bits_per_sample = cfg.audio_info.bits_per_sample,
            .channel = cfg.audio_info.channel,
        },
        .total_frames = 12,
        .trailing_eos = true,
    };
    for (size_t i = 0; i < sizeof(stream.pcm) / sizeof(stream.pcm[0]); i++) {
        stream.pcm[i] = TEST_AMPLITUDE;
    }
    esp_media_provider_t provider = {.ops = &ops, .ctx = &stream};
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_set_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    EventBits_t bits = xEventGroupWaitBits(audio.events, TEST_STREAM_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TEST_WAIT_MS));
    finish(&service, &audio);
    TEST_ASSERT_BITS(TEST_STREAM_BIT | TEST_ERROR_BIT, TEST_STREAM_BIT, bits);
    TEST_ASSERT_EQUAL(13, stream.acquired);
    TEST_ASSERT_EQUAL(13, stream.released);
    TEST_ASSERT_EQUAL(12, audio.writes);
    TEST_ASSERT_EQUAL(12U * 320U, audio.nonzero);
}

TEST_CASE("stream - enable_playback(false) drains more than 32 buffered downlink frames", "[lite_audio]")
{
    static const esp_media_provider_ops_t ops = {
        .get_track_num = stream_track_num,
        .get_track_info = stream_track_info,
        .acquire_frame = stream_acquire,
        .release_frame = stream_release,
    };
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    audio.slow = true;
    audio.target_calls = 1;
    cfg.record.enable = false;

    test_stream_t stream = {
        .format = {
            .codec = ESP_AUDIO_TYPE_PCM,
            .sample_rate = cfg.audio_info.sample_rate,
            .bits_per_sample = cfg.audio_info.bits_per_sample,
            .channel = cfg.audio_info.channel,
        },
        .total_frames = 64,
    };
    for (size_t i = 0; i < sizeof(stream.pcm) / sizeof(stream.pcm[0]); i++) {
        stream.pcm[i] = TEST_AMPLITUDE;
    }
    esp_media_provider_t provider = {.ops = &ops, .ctx = &stream};
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_set_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK,
                                                             &provider));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    EventBits_t bits = xEventGroupWaitBits(audio.events, TEST_OUTPUT_BIT | TEST_ERROR_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TEST_WAIT_MS));
    esp_err_t playback_disabled = (bits & (TEST_OUTPUT_BIT | TEST_ERROR_BIT)) == TEST_OUTPUT_BIT
                                      ? esp_lite_audio_service_enable_playback(service, false)
                                      : ESP_FAIL;
    if (playback_disabled == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    EventBits_t end_bits = xEventGroupGetBits(audio.events);
    finish(&service, &audio);
    TEST_ASSERT_BITS(TEST_OUTPUT_BIT | TEST_ERROR_BIT, TEST_OUTPUT_BIT, bits);
    TEST_ASSERT_EQUAL(ESP_OK, playback_disabled);
    TEST_ASSERT_EQUAL(0, end_bits & TEST_STREAM_BIT);
    TEST_ASSERT_LESS_THAN(64, audio.writes);
    TEST_ASSERT_EQUAL(64, stream.acquired);
    TEST_ASSERT_EQUAL(64, stream.released);
}

#ifdef CONFIG_LITE_AUDIO_TEST_WAKEWORD
TEST_CASE("WakeNet - model and ADC capture: processing survives stop", "[lite_audio]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.playback.enable = false;
    cfg.record.afe.mask = ESP_LITE_AUDIO_AFE_WAKEWORD;
    cfg.record_task.stack_size = 4096;
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    esp_media_provider_t provider;
    TEST_ASSERT_EQUAL(ESP_OK, esp_media_service_get_provider(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                             &provider));
    esp_err_t started = esp_service_start(ESP_SERVICE_BASE(service));
    esp_media_frame_t frame = {.type = ESP_MEDIA_TRACK_TYPE_AUDIO};
    esp_err_t acquired =
        started == ESP_OK ? esp_media_provider_acquire_frame(&provider, &frame, TEST_WAIT_MS) : ESP_FAIL;
    size_t bytes = acquired == ESP_OK ? frame.size : 0;
    esp_err_t released =
        acquired == ESP_OK ? esp_media_provider_release_frame(&provider, &frame) : ESP_OK;
    esp_err_t stopped = esp_service_stop(ESP_SERVICE_BASE(service));
    EventBits_t bits = xEventGroupGetBits(audio.events);
    esp_err_t destroyed = esp_lite_audio_service_destroy(&service);
    s_tracked_service = NULL;
    vEventGroupDelete(audio.events);
    s_tracked_events = NULL;
    s_mock_audio = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, started);
    TEST_ASSERT_EQUAL(ESP_OK, acquired);
    TEST_ASSERT_EQUAL(ESP_OK, released);
    TEST_ASSERT_GREATER_THAN(0, bytes);
    TEST_ASSERT_EQUAL(0, bits & TEST_ERROR_BIT);
    TEST_ASSERT_EQUAL(ESP_OK, stopped);
    TEST_ASSERT_EQUAL(ESP_OK, destroyed);
}
#endif  /* CONFIG_LITE_AUDIO_TEST_WAKEWORD */

#ifdef CONFIG_LITE_AUDIO_TEST_PROMPTS
static void mount_prompts(void)
{
    esp_vfs_spiffs_conf_t mount = {
        .base_path = "/test_prompts",
        .partition_label = "test_prompts",
        .max_files = 2,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_vfs_spiffs_register(&mount));
    s_prompts_mounted = true;
    TEST_ASSERT_EQUAL(ESP_EXTRACTOR_ERR_OK, esp_extractor_register_default());
}

static void unmount_prompts(void)
{
    esp_err_t err = esp_vfs_spiffs_unregister("test_prompts");
    s_prompts_mounted = false;
    TEST_ASSERT_EQUAL(ESP_OK, err);
}

static void play_spiffs_ogg(bool duplex)
{
    mount_prompts();

    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    if (!duplex) {
        cfg.record.enable = false;
    } else {
        cfg.record.audio_info.codec = ESP_AUDIO_TYPE_OPUS;
        cfg.record.audio_info.bitrate = 24000;
        cfg.record.frame_ms = 60;
    }
    cfg.queue_bytes = 2048;
    cfg.max_frame_bytes = 4096;
    cfg.record_task.stack_size = 4096;
    esp_lite_audio_service_t *service = NULL;
    size_t before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    if (duplex) {
        TEST_ASSERT_EQUAL(ESP_OK,
                          esp_media_service_link(ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_RECORD,
                                                 ESP_SERVICE_BASE(service), ESP_LITE_AUDIO_STREAM_PLAYBACK));
    }
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    esp_err_t played = esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg");
    size_t after_first = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    esp_err_t repeated = played == ESP_OK
                             ? esp_lite_audio_service_play_tone(service, "file:///test_prompts/popup.ogg")
                             : ESP_FAIL;
    printf("play_tone SPIFFS OGG (duplex=%d): active heap delta %u bytes\n", duplex,
           (unsigned)(before - after_first));
    EventBits_t err_bits = xEventGroupGetBits(audio.events);
    finish(&service, &audio);
    unmount_prompts();
    TEST_ASSERT_EQUAL(ESP_OK, played);
    TEST_ASSERT_EQUAL(ESP_OK, repeated);
    TEST_ASSERT_EQUAL(0, err_bits & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    TEST_ASSERT_GREATER_THAN(0, audio.nonzero);
}

TEST_CASE("play_tone - SPIFFS OGG twice on shared worker: completion follows PCM writes", "[lite_audio][prompt]")
{
    play_spiffs_ogg(false);
}

TEST_CASE("play_tone - duplex Opus stream + SPIFFS OGG: restores stream decoder", "[lite_audio][prompt]")
{
    play_spiffs_ogg(true);
}

static void prepare_prompt(test_audio_t *audio, esp_lite_audio_service_cfg_t *cfg,
                           esp_lite_audio_service_t **service)
{
    mount_prompts();
    prepare(audio, cfg);
    cfg->record.enable = false;
    cfg->queue_bytes = 2048;
    cfg->max_frame_bytes = 4096;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(cfg, service));
    observe(*service, audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(*service)));
}

TEST_CASE("play_tone - null and invalid paths: reject before starting playback", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(NULL, "/a"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, ""));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "a"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "/"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "file:///"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "file://"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "file://spiffs"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_lite_audio_service_play_tone(service, "http://127.0.0.1/a.ogg"));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lite_audio_service_play_tone(service, "/a"));
    finish(&service, &audio);
    unmount_prompts();
}

TEST_CASE("play_tone - OGG repeated and immediate replay: completes synchronously", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    audio.slow = true;
    UBaseType_t tasks = uxTaskGetNumberOfTasks();
    TaskHandle_t worker = xTaskGetHandle(ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME);
    TEST_ASSERT_NOT_NULL(worker);
    for (unsigned run = 0; run < 3; run++) {
        const char *path = run == 0 ? "/test_prompts/popup.ogg" : run == 1 ? "file:///test_prompts/popup.ogg"
                                                                           : "file://test_prompts/popup.ogg";
        unsigned writes_before = audio.writes;
        TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, path));
        TEST_ASSERT_GREATER_THAN(writes_before, audio.writes);
        writes_before = audio.writes;
        TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
        TEST_ASSERT_GREATER_THAN(writes_before, audio.writes);
        TEST_ASSERT_LESS_OR_EQUAL(tasks, uxTaskGetNumberOfTasks());
        TEST_ASSERT_EQUAL_PTR(worker, xTaskGetHandle(ESP_LITE_AUDIO_SERVICE_CODEC_TASK_NAME));
    }
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    TEST_ASSERT_GREATER_THAN(0, audio.nonzero);
    finish(&service, &audio);
    unmount_prompts();
}

TEST_CASE("play_tone - missing or invalid file: synchronous rejection permits replay", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND,
                      esp_lite_audio_service_play_tone(service, "/test_prompts/missing.ogg"));
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED,
                      esp_lite_audio_service_play_tone(service, "/test_prompts/invalid.ogg"));
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    finish(&service, &audio);
    unmount_prompts();
}

TEST_CASE("play_tone - stop after tone: restart accepts new tone", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_stop(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    unsigned writes_before = audio.writes;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    TEST_ASSERT_GREATER_THAN(writes_before, audio.writes);
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    finish(&service, &audio);
    unmount_prompts();
}

TEST_CASE("play_tone - standalone PCM service plays OGG without Opus hack", "[lite_audio][prompt]")
{
    mount_prompts();
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    prepare(&audio, &cfg);
    cfg.record.enable = false;
    cfg.queue_bytes = 2048;
    cfg.max_frame_bytes = 4096;
    esp_lite_audio_service_t *service = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    TEST_ASSERT_GREATER_THAN(0, audio.nonzero);
    finish(&service, &audio);
    unmount_prompts();
}

TEST_CASE("play_tone - 10 consecutive prompts on disabled idle service: reuses decoder cleanly", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_enable_playback(service, false));
    vTaskDelay(pdMS_TO_TICKS(50));
    for (unsigned i = 0; i < 10; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    }
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    TEST_ASSERT_GREATER_THAN(0, audio.nonzero);
    finish(&service, &audio);
    unmount_prompts();
}

typedef struct {
    esp_lite_audio_service_t *service;
    const char               *path;
    SemaphoreHandle_t         done;
    esp_err_t                 result;
} test_tone_caller_t;

static void concurrent_tone_task(void *arg)
{
    test_tone_caller_t *caller = arg;
    caller->result = esp_lite_audio_service_play_tone(caller->service, caller->path);
    xSemaphoreGive(caller->done);
    vTaskDelete(NULL);
}

TEST_CASE("play_tone - concurrent callers: serialize cleanly in order", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    audio.slow = true;

    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    unsigned single_writes = audio.writes;
    TEST_ASSERT_GREATER_THAN(0, single_writes);

    audio.writes = 0;
    test_tone_caller_t caller = {
        .service = service,
        .path = "/test_prompts/popup.ogg",
        .done = xSemaphoreCreateBinary(),
        .result = ESP_FAIL,
    };
    TEST_ASSERT_NOT_NULL(caller.done);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(concurrent_tone_task, "tone_q", 4096, &caller, 4, NULL));
    vTaskDelay(pdMS_TO_TICKS(10));
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/popup.ogg"));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(caller.done, pdMS_TO_TICKS(5000)));
    TEST_ASSERT_EQUAL(ESP_OK, caller.result);
    TEST_ASSERT_EQUAL(single_writes * 2, audio.writes);
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);

    vSemaphoreDelete(caller.done);
    finish(&service, &audio);
    unmount_prompts();
}

#if defined(CONFIG_AUDIO_DECODER_MP3_SUPPORT) && defined(CONFIG_AUDIO_ES_EXTRACTOR_SUPPORT)
static void write_synthetic_mp3(const char *path, bool stereo)
{
    uint8_t frame[417] = {0xFF, 0xFB, 0x90, stereo ? 0x00 : 0xC0};
    FILE *f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQUAL(sizeof(frame), fwrite(frame, 1, sizeof(frame), f));
    TEST_ASSERT_EQUAL(sizeof(frame), fwrite(frame, 1, sizeof(frame), f));
    fclose(f);
}

TEST_CASE("play_tone - MP3 mono and stereo buffer check: decodes within frame budget", "[lite_audio][prompt]")
{
    test_audio_t audio;
    esp_lite_audio_service_cfg_t cfg;
    esp_lite_audio_service_t *service = NULL;
    prepare_prompt(&audio, &cfg, &service);
    write_synthetic_mp3("/test_prompts/mono.mp3", false);
    write_synthetic_mp3("/test_prompts/stereo.mp3", true);

    /* Stereo MPEG-1 MP3 needs 4608 B; 4096 B budget rejects synchronously without async error. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE,
                      esp_lite_audio_service_play_tone(service, "/test_prompts/stereo.mp3"));
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);

    /* Mono MPEG-1 MP3 needs 2304 B and plays within 4096 B budget. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/mono.mp3"));
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    finish(&service, &audio);

    /* Stereo MPEG-1 MP3 succeeds when max_frame_bytes >= 4608. */
    prepare(&audio, &cfg);
    cfg.record.enable = false;
    cfg.queue_bytes = 2048;
    cfg.max_frame_bytes = 4608;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_create(&cfg, &service));
    observe(service, &audio);
    TEST_ASSERT_EQUAL(ESP_OK, esp_service_start(ESP_SERVICE_BASE(service)));
    TEST_ASSERT_EQUAL(ESP_OK, esp_lite_audio_service_play_tone(service, "/test_prompts/stereo.mp3"));
    TEST_ASSERT_EQUAL(0, xEventGroupGetBits(audio.events) & TEST_ERROR_BIT);
    TEST_ASSERT_GREATER_THAN(0, audio.writes);
    finish(&service, &audio);

    (void)remove("/test_prompts/mono.mp3");
    (void)remove("/test_prompts/stereo.mp3");
    unmount_prompts();
}
#endif  /* defined(CONFIG_AUDIO_DECODER_MP3_SUPPORT) && defined(CONFIG_AUDIO_ES_EXTRACTOR_SUPPORT) */
#endif  /* CONFIG_LITE_AUDIO_TEST_PROMPTS */

void app_main(void)
{
    ESP_ERROR_CHECK(esp_audio_enc_register_default());
    ESP_ERROR_CHECK(esp_audio_dec_register_default());
    ESP_ERROR_CHECK(esp_audio_simple_dec_register_default());
    UNITY_BEGIN();
    unity_run_all_tests();
    UNITY_END();
    esp_audio_simple_dec_unregister_default();
    esp_audio_dec_unregister_default();
    esp_audio_enc_unregister_default();
    printf("esp_lite_audio_service tests complete\n");
}
