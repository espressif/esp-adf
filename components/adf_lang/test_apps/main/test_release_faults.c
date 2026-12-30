/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if ADF_TEST_SHARED_SDMMC
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
#endif  /* ADF_TEST_SHARED_SDMMC */
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_enc_default.h"
#include "esp_capture_service_ops.h"
#include "esp_config_storage.h"
#include "esp_media_service.h"
#include "esp_ota_service.h"
#include "esp_ota_service_checker_app.h"
#include "esp_wifi_service_profile_mgr.h"
#include "esp_player_service_playback.h"
#include "esp_playlist.h"
#include "esp_rtsp_service_ops.h"
#include "unity.h"
#include "esp_board_manager.h"
#include "dev_audio_codec.h"
#include "adf_lang.h"
#include "adf_lang_core.h"

// Only the Unity runner task injects faults. Service tasks still call the real drivers.
typedef enum {
    FAULT_NONE,
    FAULT_SYNC,
    FAULT_SEMAPHORE,
    FAULT_ALLOC,
    FAULT_SD_INIT,
    FAULT_DAC_IO,
    FAULT_VOLUME,
    FAULT_ENCODER,
    FAULT_RTSP_SETUP,
    FAULT_STOP,
    FAULT_DEINIT,
    FAULT_TRACK,
    FAULT_DISCONNECT,
    FAULT_CHECKER,
    FAULT_NVS,
    FAULT_PLAYLIST
} fault_t;

static _Thread_local struct {
    fault_t                   fault;
    unsigned                  step;
    const char               *device;
    int                       failures, closes, sd_closes;
    unsigned                  registrations, deletes;
    unsigned                  tracks, frames;
    esp_media_track_type_t    last_track;
    esp_rtsp_service_setup_t  rtsp;
#if ADF_TEST_SHARED_SDMMC
    unsigned  card_failures;
#endif  /* ADF_TEST_SHARED_SDMMC */
} s_test;

void setUp(void)
{
    memset(&s_test, 0, sizeof(s_test));
}

__typeof__(xQueueGenericCreate) adf_test_create_queue;
__typeof__(strdup) adf_test_strdup;
__typeof__(realloc) adf_test_realloc;
__typeof__(esp_media_service_unlink) adf_test_unlink;
__typeof__(esp_player_service_set_playlist) adf_test_set_playlist;
__typeof__(esp_ota_service_checker_app_create) __real_esp_ota_service_checker_app_create;
__typeof__(esp_ota_service_checker_app_create) __wrap_esp_ota_service_checker_app_create;
__typeof__(esp_config_storage_init_nvs) __real_esp_config_storage_init_nvs;
__typeof__(esp_config_storage_init_nvs) __wrap_esp_config_storage_init_nvs;
__typeof__(esp_service_stop) adf_test_service_stop;
__typeof__(esp_media_service_deinit) adf_test_media_deinit;
__typeof__(esp_rtsp_service_setup) adf_test_rtsp_setup;
__typeof__(esp_audio_dec_register_default) adf_test_register_decoder;
__typeof__(esp_audio_enc_register_default) adf_test_register_encoder;
__typeof__(esp_playlist_del) adf_test_playlist_del;
__typeof__(esp_player_service_get_stream_info) adf_test_busy_stream_info;
__typeof__(esp_player_service_set_track) adf_test_set_track;
__typeof__(esp_player_service_write_frame) adf_test_write_frame;
__typeof__(esp_player_service_set_output_volume) adf_test_player_volume;
__typeof__(esp_codec_dev_get_out_vol) adf_test_get_volume;
__typeof__(esp_codec_dev_set_out_vol) adf_test_set_volume;
__typeof__(pthread_mutex_init) adf_test_mutex_init;
__typeof__(pthread_cond_init) adf_test_cond_init;
void adf_test_fail_close(const char *device, int failures);

static void fail_on_call(fault_t fault, unsigned step)
{
    s_test.fault = fault;
    s_test.step = step;
}

static bool fail_step(fault_t fault)
{
    return s_test.fault == fault && s_test.step && --s_test.step == 0;
}

esp_err_t adf_test_unlink(esp_service_t *src_service, esp_media_stream_id_t src_stream,
                          esp_service_t *sink_service, esp_media_stream_id_t sink_stream)
{
    return fail_step(FAULT_DISCONNECT) ? ESP_ERR_TIMEOUT
                                       : esp_media_service_unlink(src_service, src_stream, sink_service, sink_stream);
}

esp_err_t adf_test_set_playlist(esp_player_service_t *service, esp_media_stream_id_t stream,
                                esp_playlist_handle_t playlist)
{
    return fail_step(FAULT_PLAYLIST) ? ESP_ERR_NO_MEM : esp_player_service_set_playlist(service, stream, playlist);
}

esp_ota_service_checker_t *__wrap_esp_ota_service_checker_app_create(const esp_ota_service_checker_app_cfg_t *cfg)
{
    return fail_step(FAULT_CHECKER) ? NULL : __real_esp_ota_service_checker_app_create(cfg);
}

esp_err_t __wrap_esp_config_storage_init_nvs(const esp_config_storage_nvs_t *nvs, esp_config_storage_t *out)
{
    return fail_step(FAULT_NVS) ? ESP_ERR_NO_MEM : __real_esp_config_storage_init_nvs(nvs, out);
}

int adf_test_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr)
{
    return fail_step(FAULT_SYNC) ? ENOMEM : pthread_mutex_init(mutex, attr);
}

int adf_test_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr)
{
    return fail_step(FAULT_SYNC) ? ENOMEM : pthread_cond_init(cond, attr);
}

QueueHandle_t adf_test_create_queue(UBaseType_t length, UBaseType_t size, uint8_t type)
{
    if (type == queueQUEUE_TYPE_BINARY_SEMAPHORE && fail_step(FAULT_SEMAPHORE)) {
        return NULL;
    }
    return xQueueGenericCreate(length, size, type);
}

char *adf_test_strdup(const char *str)
{
    return fail_step(FAULT_ALLOC) ? NULL : strdup(str);
}

void *adf_test_realloc(void *ptr, size_t size)
{
    return fail_step(FAULT_ALLOC) ? NULL : realloc(ptr, size);
}

void adf_test_fail_close(const char *device, int failures)
{
    s_test.device = device;
    s_test.failures = failures;
    s_test.closes = 0;
}

esp_err_t __real_esp_board_manager_init_device_by_name(const char *name);
esp_err_t __real_esp_board_manager_deinit_device_by_name(const char *name);

esp_err_t __wrap_esp_board_manager_init_device_by_name(const char *name)
{
    if (s_test.fault == FAULT_SD_INIT && strcmp(name, "fs_sdcard") == 0) {
        s_test.step++;
        return ESP_FAIL;
    }
    return __real_esp_board_manager_init_device_by_name(name);
}

esp_err_t __wrap_esp_board_manager_deinit_device_by_name(const char *name)
{
    if (s_test.fault == FAULT_SD_INIT) {
        TEST_ASSERT_NOT_EQUAL(0, strcmp(name, "sdcard_power_ctrl"));
    }
    if (strcmp(name, "fs_sdcard") == 0) {
        s_test.sd_closes++;
    }
    if (s_test.device != NULL && strcmp(name, s_test.device) == 0) {
        s_test.closes++;
        if (s_test.failures > 0) {
            s_test.failures--;
            return ESP_ERR_TIMEOUT;
        }
    }
    return __real_esp_board_manager_deinit_device_by_name(name);
}

int adf_test_get_volume(esp_codec_dev_handle_t codec, int *volume)
{
    return s_test.fault == FAULT_DAC_IO ? ESP_CODEC_DEV_DRV_ERR : esp_codec_dev_get_out_vol(codec, volume);
}

int adf_test_set_volume(esp_codec_dev_handle_t codec, int volume)
{
    return s_test.fault == FAULT_DAC_IO ? ESP_CODEC_DEV_DRV_ERR : esp_codec_dev_set_out_vol(codec, volume);
}

esp_audio_err_t adf_test_register_decoder(void)
{
    s_test.registrations++;
    return esp_audio_dec_register_default();
}

esp_audio_err_t adf_test_register_encoder(void)
{
    return s_test.fault == FAULT_ENCODER ? ESP_AUDIO_ERR_FAIL : esp_audio_enc_register_default();
}

esp_err_t adf_test_playlist_del(esp_playlist_handle_t list)
{
    s_test.deletes++;
    return esp_playlist_del(list);
}

// Simulate stop holding the control lock. Metadata callbacks must still report the video dimensions.
esp_err_t adf_test_busy_stream_info(esp_player_service_t *service, esp_media_stream_id_t stream,
                                    esp_player_service_stream_info_t *info)
{
    return ESP_ERR_TIMEOUT;
}

esp_err_t adf_test_set_track(esp_player_service_t *service, esp_media_stream_id_t stream,
                             const esp_media_track_info_t *track)
{
    if (s_test.fault != FAULT_TRACK) {
        return esp_player_service_set_track(service, stream, track);
    }
    s_test.tracks++;
    s_test.last_track = track->type;
    return fail_step(FAULT_TRACK) ? ESP_ERR_TIMEOUT : ESP_OK;
}

esp_err_t adf_test_write_frame(esp_player_service_t *service, esp_media_stream_id_t stream,
                               const esp_media_frame_t *frame)
{
    if (s_test.fault != FAULT_TRACK) {
        return esp_player_service_write_frame(service, stream, frame);
    }
    s_test.frames++;
    return ESP_OK;
}

esp_err_t adf_test_player_volume(esp_player_service_t *service, uint8_t volume)
{
    return s_test.fault == FAULT_VOLUME ? ESP_ERR_TIMEOUT : esp_player_service_set_output_volume(service, volume);
}

esp_err_t adf_test_rtsp_setup(esp_rtsp_service_t *service, const esp_rtsp_service_setup_t *setup)
{
    s_test.rtsp = *setup;
    return s_test.fault == FAULT_RTSP_SETUP ? ESP_FAIL : esp_rtsp_service_setup(service, setup);
}

esp_err_t adf_test_service_stop(esp_service_t *service)
{
    return s_test.fault == FAULT_STOP ? ESP_ERR_TIMEOUT : esp_service_stop(service);
}

esp_err_t adf_test_media_deinit(esp_service_t *service)
{
    return s_test.fault == FAULT_DEINIT || s_test.fault == FAULT_RTSP_SETUP
               ? ESP_ERR_TIMEOUT
               : esp_media_service_deinit(service);
}

static void create_player(adf_lang_player_handle_t *player, bool video)
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    cfg.video = video;
    TEST_ESP_OK(adf_lang_player_create(&cfg, player));
}

#if CONFIG_ADF_LANG_PLAYER_VIDEO
TEST_CASE("player - format changes restore the other track before retrying a failed update", "[adf_lang][fault]")
{
    if (!esp_board_manager_check_name("display_lcd")) {
        TEST_IGNORE_MESSAGE("Video requires a display");
    }
    adf_lang_player_handle_t player = NULL;
    create_player(&player, true);
    TEST_ESP_OK(adf_lang_player_start(player));
    s_test.fault = FAULT_TRACK;
    int16_t sample = 0;
    TEST_ESP_OK(adf_lang_player_write_pcm(player, 0, &sample, sizeof(sample), 16000, 1, 16));
    TEST_ESP_OK(adf_lang_player_write_video_frame(player, 0, ADF_LANG_PLAYER_VCODEC_MJPEG,
                                                  &sample, sizeof(sample), 0, 320, 240, 25));
    s_test.step = 2;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_player_write_pcm(player, 0, &sample, sizeof(sample), 8000, 1, 16));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, s_test.last_track);
    TEST_ASSERT_EQUAL_UINT32(4, s_test.tracks);
    TEST_ASSERT_EQUAL_UINT32(2, s_test.frames);
    TEST_ESP_OK(adf_lang_player_write_pcm(player, 0, &sample, sizeof(sample), 8000, 1, 16));
    TEST_ASSERT_EQUAL_UINT32(5, s_test.tracks);
    s_test.step = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_player_write_video_frame(
                                           player, 0, ADF_LANG_PLAYER_VCODEC_MJPEG, &sample, sizeof(sample), 0,
                                           320, 240, 15));
    TEST_ASSERT_EQUAL(ESP_MEDIA_TRACK_TYPE_AUDIO, s_test.last_track);
    TEST_ASSERT_EQUAL_UINT32(3, s_test.frames);
    TEST_ESP_OK(adf_lang_player_write_pcm(player, 0, &sample, sizeof(sample), 8000, 1, 16));
    TEST_ASSERT_EQUAL_UINT32(7, s_test.tracks);
    s_test.fault = FAULT_NONE;
    TEST_ESP_OK(adf_lang_player_destroy(player));
}
#endif  /* CONFIG_ADF_LANG_PLAYER_VIDEO */

TEST_CASE("create - lock and semaphore failures do not publish handles", "[adf_lang][fault]")
{
    fail_on_call(FAULT_SEMAPHORE, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_core_acquire(0));
    TEST_ASSERT_FALSE(adf_lang_event_ready());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    TEST_ESP_OK(adf_lang_event_init());

    adf_lang_capture_handle_t capture = NULL;
    adf_lang_player_handle_t player = NULL;
    for (unsigned step = 1; step <= 3; step++) {
        fail_on_call(FAULT_SYNC, step);
        TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_capture_create(NULL, &capture));
        TEST_ASSERT_NULL(capture);
        if (step <= 2) {
            s_test.step = step;
            TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_player_create(NULL, &player));
            TEST_ASSERT_NULL(player);
            fail_on_call(FAULT_SEMAPHORE, step);
            TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_capture_create(NULL, &capture));
            TEST_ASSERT_NULL(capture);
        }
        TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
        TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    }
    adf_lang_playlist_handle_t list = NULL;
    fail_on_call(FAULT_ALLOC, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_playlist_create(NULL, &list));
    TEST_ASSERT_NULL(list);
    TEST_ESP_OK(adf_lang_playlist_create(NULL, &list));
    TEST_ESP_OK(adf_lang_playlist_destroy(list));
}

TEST_CASE("board - unknown device returns NOT_FOUND, mount point needs an open SD card", "[adf_lang]")
{
    char path[16];
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, adf_lang_board_open("no_such_device"));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_board_get_mount_point(path, sizeof(path)));
}

TEST_CASE("board borrow - external DAC survives lease release and volume is restored", "[adf_lang]")
{
    TEST_ESP_OK(esp_board_manager_init_device_by_name("audio_dac"));
    void *before = NULL;
    TEST_ESP_OK(esp_board_manager_get_device_handle("audio_dac", &before));
    TEST_ASSERT_NOT_NULL(before);
    TEST_ESP_OK(adf_lang_board_mark_borrowed("audio_dac", true));
    adf_lang_board_lease_t lease = {0};
    TEST_ESP_OK(adf_lang_board_acquire_lease("audio_dac", false, &lease));
    TEST_ASSERT_TRUE(lease.borrowed);
    uint8_t original = 0;
    TEST_ESP_OK(adf_lang_board_get_dac_volume(&original));
    TEST_ESP_OK(adf_lang_board_set_dac_volume(37));
    uint8_t actual = 0;
    TEST_ESP_OK(adf_lang_board_get_dac_volume(&actual));
    TEST_ASSERT_EQUAL_UINT8(37, actual);
    // An external owner can change the codec without going through the binding.
    dev_audio_codec_handles_t *dac = before;
    TEST_ASSERT_EQUAL(ESP_CODEC_DEV_OK, esp_codec_dev_set_out_vol(dac->codec_dev, 68));
    TEST_ESP_OK(adf_lang_board_get_dac_volume(&actual));
    TEST_ASSERT_EQUAL_UINT8(68, actual);
    TEST_ASSERT_EQUAL(ESP_CODEC_DEV_OK, esp_codec_dev_set_out_vol(dac->codec_dev, 70));
    s_test.fault = FAULT_DAC_IO;
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_board_set_dac_volume(90));
    TEST_ESP_OK(adf_lang_board_get_dac_volume(&actual));
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_EQUAL(ESP_CODEC_DEV_OK, esp_codec_dev_set_out_vol(dac->codec_dev, original));
    TEST_ASSERT_EQUAL_UINT8(68, actual);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_board_set_dac_volume(101));
    TEST_ESP_OK(adf_lang_board_release_lease(&lease));
    void *after = NULL;
    TEST_ESP_OK(esp_board_manager_get_device_handle("audio_dac", &after));
    TEST_ASSERT_EQUAL_PTR(before, after);
    TEST_ESP_OK(adf_lang_board_mark_borrowed("audio_dac", false));
    TEST_ESP_OK(esp_board_manager_deinit_device_by_name("audio_dac"));
    TEST_ESP_OK(adf_lang_board_get_dac_volume(&actual));
    TEST_ESP_OK(adf_lang_board_set_dac_volume(original));
    TEST_ASSERT_EQUAL_UINT8(68, actual);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_board_get_dac_volume(NULL));
}

TEST_CASE("board release - two DAC deinit faults: retain exclusive lease until real hardware closes",
          "[adf_lang][fault]")
{
    adf_test_fail_close("audio_dac", 2);
    adf_lang_board_lease_t lease = {0};
    adf_lang_board_lease_t competing = {0};
    TEST_ESP_OK(adf_lang_board_acquire_lease("audio_dac", true, &lease));
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_board_release_lease(&lease));
        TEST_ASSERT_TRUE(lease.active);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_board_acquire_lease("audio_dac", false, &competing));
    }
    TEST_ESP_OK(adf_lang_board_release_lease(&lease));
    TEST_ASSERT_FALSE(lease.active);
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);
    TEST_ESP_OK(adf_lang_board_release_lease(&lease));
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);
}

TEST_CASE("SD init rollback - deinit and poll retry failed audio closes", "[adf_lang][fault]")
{
    adf_lang_player_handle_t player = NULL;
    adf_test_fail_close("audio_dac", 2);
    s_test.fault = FAULT_SD_INIT;
    TEST_ASSERT_TRUE(esp_board_manager_check_name("fs_sdcard"));
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_player_create(NULL, &player));
    TEST_ASSERT_EQUAL_UINT(2, s_test.step);
    TEST_ASSERT_NULL(player);
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_event_deinit());
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    TEST_ESP_OK(adf_lang_event_deinit());
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);

    adf_lang_capture_handle_t capture = NULL;
    adf_test_fail_close("audio_adc", 2);
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_capture_create(NULL, &capture));
    TEST_ASSERT_NULL(capture);
    adf_lang_event_t event;
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    (void)adf_lang_event_poll(&event, 0);
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    (void)adf_lang_event_poll(&event, 0);
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);
}

#if ADF_TEST_SHARED_SDMMC
esp_err_t __real_sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *card);

esp_err_t __wrap_sdmmc_card_init(const sdmmc_host_t *host, sdmmc_card_t *card)
{
    if (host->slot == SDMMC_HOST_SLOT_0 && s_test.card_failures > 0) {
        s_test.card_failures--;
        return ESP_ERR_TIMEOUT;
    }
    return __real_sdmmc_card_init(host, card);
}

TEST_CASE("SDMMC - card probe failures and remount preserve the hosted SDIO slot", "[adf_lang][sd][fault]")
{
    sdmmc_host_state_t state = {0};
    TEST_ESP_OK(sdmmc_host_get_state(&state));
    TEST_ASSERT_EQUAL_INT(1, state.num_of_init_slots);

    /* Fail both the initial probe and the one-bit fallback after slot allocation. */
    s_test.card_failures = 2;
    esp_err_t ret = adf_lang_board_open("fs_sdcard");
    TEST_ASSERT_NOT_EQUAL(ESP_OK, ret);
    TEST_ASSERT_EQUAL_UINT(0, s_test.card_failures);
    TEST_ESP_OK(sdmmc_host_get_state(&state));
    TEST_ASSERT_EQUAL_INT(1, state.num_of_init_slots);

    TEST_ESP_OK(adf_lang_board_open("fs_sdcard"));
    TEST_ESP_OK(sdmmc_host_get_state(&state));
    TEST_ASSERT_EQUAL_INT(2, state.num_of_init_slots);
    TEST_ESP_OK(adf_lang_board_close("fs_sdcard"));
    TEST_ESP_OK(sdmmc_host_get_state(&state));
    TEST_ASSERT_EQUAL_INT(1, state.num_of_init_slots);
}
#endif  /* ADF_TEST_SHARED_SDMMC */

TEST_CASE("SD - borrowed, explicit and shared owners keep independent retry rights", "[adf_lang][sd][fault]")
{
    adf_lang_board_lease_t first = {0}, second = {0}, exclusive = {0};
    TEST_ESP_OK(adf_lang_board_acquire_lease("fs_sdcard", false, &first));
    TEST_ESP_OK(adf_lang_board_acquire_lease("fs_sdcard", false, &second));
    TEST_ESP_OK(adf_lang_board_open("fs_sdcard"));
    TEST_ESP_OK(adf_lang_board_mark_borrowed("fs_sdcard", true));
    TEST_ESP_OK(adf_lang_board_open("fs_sdcard"));
    adf_test_fail_close("fs_sdcard", 2);
    TEST_ESP_OK(adf_lang_board_close("fs_sdcard"));
    TEST_ASSERT_EQUAL_INT(0, s_test.closes);
    TEST_ESP_OK(adf_lang_board_mark_borrowed("fs_sdcard", false));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_board_close("fs_sdcard"));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_board_release_lease(&first));
    TEST_ASSERT_TRUE(first.active);
    TEST_ESP_OK(adf_lang_board_close("fs_sdcard"));
    TEST_ESP_OK(adf_lang_board_close("fs_sdcard"));
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);
    TEST_ESP_OK(adf_lang_board_release_lease(&second));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_board_acquire_lease("fs_sdcard", true, &exclusive));
    TEST_ESP_OK(adf_lang_board_release_lease(&first));
    TEST_ASSERT_FALSE(first.active);
    TEST_ESP_OK(adf_lang_board_release_lease(&first));
    TEST_ASSERT_EQUAL_INT(5, s_test.closes);
}

TEST_CASE("destroy - device retries preserve the handle and skip previously released devices", "[adf_lang][sd][fault]")
{
    adf_lang_player_handle_t player = NULL;
    TEST_ESP_OK(adf_lang_player_create(NULL, &player));
    TEST_ESP_OK(adf_lang_player_set_output_volume(player, 35));
    s_test.fault = FAULT_VOLUME;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_player_set_output_volume(player, 80));
    s_test.fault = FAULT_NONE;
    uint8_t volume;
    TEST_ESP_OK(adf_lang_player_get_output_volume(player, &volume));
    TEST_ASSERT_EQUAL_UINT8(35, volume);
    adf_test_fail_close("fs_sdcard", 1);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_player_destroy(player));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_event_deinit());
    adf_test_fail_close("audio_dac", 1);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_player_destroy(player));
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    TEST_ESP_OK(adf_lang_player_destroy(player));
    TEST_ASSERT_EQUAL_INT(2, s_test.sd_closes);
    TEST_ASSERT_EQUAL_INT(2, s_test.closes);

    adf_lang_capture_handle_t capture = NULL;
    TEST_ESP_OK(adf_lang_capture_create(NULL, &capture));
    s_test.sd_closes = 0;
    adf_test_fail_close("audio_adc", 2);
    for (int i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_capture_destroy(capture));
        TEST_ASSERT_NULL(adf_lang_capture_node(capture));
        TEST_ASSERT_NULL(adf_lang_capture_native(capture));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_start(capture));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_set_gain(capture, 30));
        TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    }
    TEST_ESP_OK(adf_lang_capture_destroy(capture));
    TEST_ASSERT_EQUAL_INT(1, s_test.sd_closes);
    TEST_ASSERT_EQUAL_INT(3, s_test.closes);
}

TEST_CASE("codecs - encoder failure rolls back the decoder reference before retry", "[adf_lang][fault]")
{
    const uint32_t codecs = ADF_LANG_CODEC_AUDIO_DEC | ADF_LANG_CODEC_AUDIO_ENC;
    s_test.fault = FAULT_ENCODER;
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_core_acquire(codecs));
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    TEST_ESP_OK(adf_lang_core_acquire(codecs));
    adf_lang_core_release(codecs);
    TEST_ASSERT_EQUAL_UINT32(2, s_test.registrations);
}

TEST_CASE("player - failed open retains prepared lists, retry releases each list once", "[adf_lang][playlist][fault]")
{
    adf_lang_player_cfg_t cfg = ADF_LANG_PLAYER_CFG_DEFAULT();
    cfg.open_sdcard = false;
    adf_lang_player_handle_t player = NULL;
    adf_lang_playlist_handle_t lists[ADF_LANG_PLAYER_MAX_STREAMS] = {0};
    fail_on_call(FAULT_ALLOC, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_player_playlist(&player, 0, &lists[0]));
    TEST_ASSERT_NULL(player);
    for (unsigned i = 0; i < ADF_LANG_PLAYER_MAX_STREAMS; i++) {
        TEST_ESP_OK(adf_lang_player_playlist(&player, i, &lists[i]));
        TEST_ESP_OK(adf_lang_playlist_add(lists[i], "file:///one.mp3", "one"));
        TEST_ESP_OK(adf_lang_playlist_add(lists[i], "file:///two.mp3", "two"));
    }
    TEST_ASSERT_NULL(adf_lang_player_native(player));
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_player_open(&cfg, &player));
    TEST_ASSERT_NULL(adf_lang_player_native(player));
    TEST_ASSERT_EQUAL_UINT32(0, s_test.deletes);
    cfg.stream_num = ADF_LANG_PLAYER_MAX_STREAMS;
    fail_on_call(FAULT_PLAYLIST, 2);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_player_open(&cfg, &player));
    TEST_ASSERT_NULL(adf_lang_player_native(player));
    TEST_ASSERT_EQUAL_UINT32(0, s_test.deletes);
    TEST_ESP_OK(adf_lang_player_open(&cfg, &player));
    TEST_ESP_OK(adf_lang_player_start(player));
    for (unsigned i = 0; i < cfg.stream_num; i++) {
        adf_lang_playlist_handle_t current = NULL;
        TEST_ESP_OK(adf_lang_player_playlist(&player, i, &current));
        TEST_ASSERT_EQUAL_PTR(lists[i], current);
        TEST_ESP_OK(adf_lang_player_set_repeat(player, i, ADF_LANG_PLAYER_REPEAT_ALL));
        esp_playlist_handle_t native = adf_lang_playlist_native(current);
        esp_playlist_info_t item = {0};
        TEST_ESP_OK(esp_playlist_set_curr_index(native, 1));
        TEST_ESP_OK(esp_playlist_next(native, &item));
        TEST_ASSERT_EQUAL_STRING("file:///one.mp3", item.media_url);
    }
    TEST_ESP_OK(adf_lang_player_destroy(player));
    TEST_ASSERT_EQUAL_UINT32(cfg.stream_num, s_test.deletes);
}

TEST_CASE("playlist - failed append or import preserves the current item and count", "[adf_lang][playlist][fault]")
{
    adf_lang_playlist_handle_t list = NULL;
    TEST_ESP_OK(adf_lang_playlist_create(NULL, &list));
    for (int i = 0; i < 8; i++) {
        char url[32];
        snprintf(url, sizeof(url), "file:///%d.mp3", i);
        TEST_ESP_OK(adf_lang_playlist_add(list, url, "item"));
    }
    esp_playlist_handle_t native = adf_lang_playlist_native(list);
    TEST_ESP_OK(esp_playlist_set_curr_index(native, 7));
    char url[ADF_LANG_PLAYLIST_URL_MAX + 1];
    memset(url, 'x', sizeof(url) - 1);
    url[sizeof(url) - 1] = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, adf_lang_playlist_add(list, url, "long"));
    char json[sizeof(url) + 96];
    snprintf(json, sizeof(json), "{\"playlist_name\":\"long\",\"items\":[{\"name\":\"item\",\"url\":\"%s\"}]}", url);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, adf_lang_playlist_import_json(list, json));

    // Item nine copies the name and URL and grows the initial eight-slot array.
    s_test.fault = FAULT_ALLOC;
    for (unsigned step = 1; step <= 4; step++) {
        bool retry = step == 4;
        s_test.step = retry ? 0 : step;
        esp_err_t ret = adf_lang_playlist_add(list, "file:///8.mp3", "next");
        TEST_ASSERT_EQUAL(retry ? ESP_OK : ESP_ERR_NO_MEM, ret);
        int count;
        esp_playlist_info_t item = {0};
        TEST_ESP_OK(adf_lang_playlist_get_count(list, &count));
        TEST_ASSERT_EQUAL_INT(retry ? 9 : 8, count);
        TEST_ESP_OK(esp_playlist_curr(native, &item));
        TEST_ASSERT_EQUAL_INT(7, item.index);
        TEST_ASSERT_EQUAL_STRING("file:///7.mp3", item.media_url);
    }
    TEST_ESP_OK(adf_lang_playlist_destroy(list));
}

TEST_CASE("publisher - runtime failure releases only the reserved event domain", "[adf_lang][fault]")
{
    adf_lang_rtmp_handle_t first = NULL, other = NULL;
    adf_lang_rtsp_handle_t peer = NULL;
    fail_on_call(FAULT_SEMAPHORE, 1);
    esp_err_t ret = adf_lang_rtmp_create(NULL, &first);
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, ret);
    TEST_ASSERT_NULL(first);
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());

    TEST_ESP_OK(adf_lang_rtmp_create(NULL, &first));
    TEST_ESP_OK(adf_lang_rtsp_create(NULL, &peer));
    TEST_ESP_OK(adf_lang_rtsp_destroy(peer));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_rtmp_create(NULL, &other));
    TEST_ASSERT_NULL(other);
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    TEST_ESP_OK(adf_lang_rtmp_destroy(first));
}

TEST_CASE("RTSP - create rollback recovers the singleton and configures source audio cache", "[adf_lang][rtsp][fault]")
{
    adf_lang_rtsp_handle_t rtsp = NULL, other = NULL;
    // Fail both setup and its rollback so the next create must reclaim the singleton.
    s_test.fault = FAULT_RTSP_SETUP;
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_rtsp_create(NULL, &rtsp));
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_NULL(rtsp);
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_pending_cleanup_count());
    for (int i = 0; i < 3; i++) {
        adf_lang_rtsp_cfg_t cfg = ADF_LANG_RTSP_CFG_DEFAULT();
        cfg.tcp = i != 0;
        cfg.video_only = i == 2;
        TEST_ESP_OK(adf_lang_rtsp_create(&cfg, &rtsp));
        TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_pending_cleanup_count());
        TEST_ASSERT_EQUAL(cfg.tcp, s_test.rtsp.transport == RTSP_TRANSPORT_TCP);
        TEST_ASSERT_EQUAL(!cfg.video_only, s_test.rtsp.audio_enable);
        TEST_ASSERT_EQUAL_UINT32(cfg.video_only ? 0 : (cfg.tcp ? 64 : 32) * 1024, s_test.rtsp.audio_cache_size);
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_rtsp_create(NULL, &other));
        TEST_ESP_OK(adf_lang_rtsp_destroy(rtsp));
    }
}

TEST_CASE("RTMP - retry deinit without exposing a closing node or freeing its slot", "[adf_lang][rtmp][fault]")
{
    adf_lang_rtmp_handle_t stream = NULL;
    adf_lang_rtmp_handle_t other = NULL;
    TEST_ESP_OK(adf_lang_rtmp_create(NULL, &stream));
    void *native = adf_lang_rtmp_native(stream);
    TEST_ASSERT_NOT_NULL(native);
    TEST_ASSERT_NOT_NULL(adf_lang_rtmp_node(stream));
    TEST_ASSERT_NOT_EQUAL(0, adf_lang_rtmp_get_instance_gen(stream));
    for (int i = 0; i < 2; i++) {
        s_test.fault = FAULT_DEINIT;
        esp_err_t ret = adf_lang_rtmp_destroy(stream);
        s_test.fault = FAULT_NONE;
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ret);
        TEST_ASSERT_NULL(adf_lang_rtmp_node(stream));
        TEST_ASSERT_EQUAL_UINT32(0, adf_lang_rtmp_get_instance_gen(stream));
        TEST_ASSERT_EQUAL_PTR(native, adf_lang_rtmp_native(stream));
        TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, adf_lang_rtmp_create(NULL, &other));
        TEST_ASSERT_NULL(other);
    }
    TEST_ESP_OK(adf_lang_rtmp_destroy(stream));
    TEST_ESP_OK(adf_lang_rtmp_create(NULL, &other));
    TEST_ESP_OK(adf_lang_rtmp_destroy(other));
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
}

TEST_CASE("RTSP - failed stop keeps the link and failed deinit hides the closing node", "[adf_lang][rtsp][fault]")
{
    adf_lang_rtsp_handle_t rtsp = NULL;
    adf_lang_player_handle_t player = NULL;
    create_player(&player, false);
    TEST_ESP_OK(adf_lang_rtsp_create(NULL, &rtsp));
    adf_lang_node_handle_t sink = adf_lang_player_node(player);
    TEST_ESP_OK(adf_lang_media_link(adf_lang_rtsp_node(rtsp), 0, sink, 0));
    for (int i = 0; i < 2; i++) {
        s_test.fault = FAULT_STOP;
        TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_rtsp_destroy(rtsp));
        s_test.fault = FAULT_NONE;
        TEST_ASSERT_NOT_NULL(adf_lang_rtsp_node(rtsp));
        TEST_ASSERT_TRUE(adf_lang_media_is_sink_linked(sink, 0));
    }
    fail_on_call(FAULT_DISCONNECT, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_rtsp_destroy(rtsp));
    TEST_ASSERT_TRUE(adf_lang_media_is_src_linked(adf_lang_rtsp_node(rtsp), 0));
    TEST_ASSERT_TRUE(adf_lang_media_is_sink_linked(sink, 0));
    s_test.fault = FAULT_DEINIT;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_rtsp_destroy(rtsp));
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_NULL(adf_lang_rtsp_node(rtsp));
    TEST_ASSERT_NOT_NULL(adf_lang_rtsp_native(rtsp));
    TEST_ASSERT_FALSE(adf_lang_media_is_sink_linked(sink, 0));
    TEST_ESP_OK(adf_lang_rtsp_destroy(rtsp));
    TEST_ESP_OK(adf_lang_player_destroy(player));
}

#if CONFIG_ESP_BOARD_ESP32_S31_KORVO_1
#include "esp_board_device.h"
#include "dev_fs_fat.h"

TEST_CASE("Korvo-1 - SD mount uses D0 and keeps the configured clock", "[adf_lang][sd]")
{
    dev_fs_fat_config_t *cfg = NULL;
    TEST_ESP_OK(esp_board_device_get_config("fs_sdcard", (void **)&cfg));
    int frequency = cfg->frequency;
    TEST_ESP_OK(adf_lang_board_open("fs_sdcard"));
    TEST_ESP_OK(esp_board_device_get_config("fs_sdcard", (void **)&cfg));
    TEST_ASSERT_EQUAL_INT(frequency, cfg->frequency);
    TEST_ASSERT_EQUAL_INT(1, cfg->sub_cfg.sdmmc.bus_width);
    TEST_ASSERT_EQUAL_INT(20, cfg->sub_cfg.sdmmc.pins.d0);
    TEST_ASSERT_EQUAL_INT(-1, cfg->sub_cfg.sdmmc.pins.d1);
    TEST_ASSERT_EQUAL_INT(-1, cfg->sub_cfg.sdmmc.pins.d2);
    TEST_ASSERT_EQUAL_INT(-1, cfg->sub_cfg.sdmmc.pins.d3);
    TEST_ESP_OK(adf_lang_board_close("fs_sdcard"));
}
#elif CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT
#include "esp_board_device.h"
#include "esp_board_periph.h"
#include "dev_display_lcd.h"
#include "periph_spi.h"

TEST_CASE("Korvo-2 - LCD limits queued SPI transfers and internal DMA memory", "[adf_lang][board]")
{
    dev_display_lcd_config_t *lcd = NULL;
    periph_spi_config_t *spi = NULL;
    TEST_ESP_OK(adf_lang_board_open("display_lcd"));
    TEST_ESP_OK(esp_board_device_get_config("display_lcd", (void **)&lcd));
    TEST_ESP_OK(esp_board_periph_get_config(lcd->sub_cfg.spi.spi_name, (void **)&spi));
    TEST_ASSERT_EQUAL_INT(1, lcd->sub_cfg.spi.io_spi_config.trans_queue_depth);
    TEST_ASSERT_LESS_OR_EQUAL_INT(8192, spi->spi_bus_config.max_transfer_sz);
    TEST_ESP_OK(adf_lang_board_close("display_lcd"));
}
#endif  /* CONFIG_ESP_BOARD_ESP32_S31_KORVO_1 */

TEST_CASE("player - RTSP setup failure: cancel operation and release publisher on retry", "[adf_lang][fault]")
{
    adf_lang_player_handle_t player = NULL;
    create_player(&player, false);
    TEST_ESP_OK(adf_lang_player_start(player));
    adf_lang_op_id_t op = 1;
    s_test.fault = FAULT_RTSP_SETUP;
    TEST_ASSERT_EQUAL(ESP_FAIL, adf_lang_player_play_url_op(player, 0, "rtsp://127.0.0.1/live", &op));
    TEST_ASSERT_EQUAL(ADF_LANG_OP_INVALID, op);
    TEST_ASSERT_EQUAL(ADF_LANG_OP_INVALID, adf_lang_player_get_current_op(player, 0));
    TEST_ASSERT_EQUAL(RTSP_TRANSPORT_TCP, s_test.rtsp.transport);
    TEST_ASSERT_FALSE(adf_lang_media_is_sink_linked(adf_lang_player_node(player), 0));
    s_test.fault = FAULT_NONE;
    adf_lang_rtsp_handle_t source = NULL;
    TEST_ESP_OK(adf_lang_rtsp_create(NULL, &source));
    TEST_ESP_OK(adf_lang_player_destroy(player));
    TEST_ASSERT_NOT_NULL(adf_lang_rtsp_node(source));
    TEST_ESP_OK(adf_lang_rtsp_destroy(source));
}

TEST_CASE("SIP - speaker setup failure: release microphone and preserve manual endpoint", "[adf_lang][fault]")
{
    adf_lang_sip_handle_t sip = NULL;
    TEST_ESP_OK(adf_lang_sip_create(NULL, &sip));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_sip_start_audio(sip, 101, false));
    s_test.fault = FAULT_VOLUME;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, adf_lang_sip_start_audio(sip, 80, false));
    s_test.fault = FAULT_NONE;
    TEST_ASSERT_FALSE(adf_lang_media_is_sink_linked(adf_lang_sip_node(sip), ADF_LANG_SIP_STREAM_UPLINK));
    TEST_ASSERT_EQUAL_UINT32(1, adf_lang_core_handle_count());
    TEST_ESP_OK(adf_lang_sip_destroy(sip));
}

TEST_CASE("OTA - checker allocation failure: retry on the same endpoint without flashing", "[adf_lang][fault]")
{
    adf_lang_ota_handle_t ota = NULL;
    const char *url = "https://example.invalid/image.bin";
    TEST_ESP_OK(adf_lang_ota_create(NULL, &ota));
    fail_on_call(FAULT_CHECKER, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_ota_set_url(ota, url, NULL));
    adf_lang_ota_progress_t progress;
    TEST_ESP_OK(adf_lang_ota_get_progress(ota, &progress));
    TEST_ASSERT_FALSE(progress.done || progress.ready);
    TEST_ESP_OK(adf_lang_ota_set_url(ota, url, NULL));
    esp_ota_service_event_t end = {.id = ESP_OTA_SERVICE_EVT_SESSION_END};
    end.session_end.success_count = 1;
    for (int aborted = 0; aborted <= 1; ++aborted) {
        end.session_end.aborted = aborted;
        TEST_ESP_OK(esp_service_publish_event(adf_lang_ota_native(ota), end.id, &end, sizeof(end), NULL, NULL));
        TEST_ESP_OK(adf_lang_ota_get_progress(ota, &progress));
        TEST_ASSERT_TRUE(progress.done);
        TEST_ASSERT_EQUAL(!aborted, progress.ready);
    }
    TEST_ESP_OK(adf_lang_ota_destroy(ota));
}

TEST_CASE("Wi-Fi - failed NVS open: profile storage can be reopened", "[adf_lang][fault]")
{
    adf_lang_wifi_handle_t wifi = NULL;
    fail_on_call(FAULT_NVS, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, adf_lang_wifi_create(NULL, &wifi));
    TEST_ASSERT_NULL(wifi);
    TEST_ASSERT_EQUAL_UINT32(0, adf_lang_core_handle_count());
    esp_err_t ret = adf_lang_wifi_create(NULL, &wifi);
#if !CONFIG_SOC_WIFI_SUPPORTED
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        return;
    }
#endif  /* !CONFIG_SOC_WIFI_SUPPORTED */
    TEST_ESP_OK(ret);
    TEST_ESP_OK(adf_lang_wifi_destroy(wifi));
}

TEST_CASE("capture - signed PCM limits: saturate without overflow and reject empty input", "[adf_lang][fault]")
{
    const int16_t samples[] = {INT16_MIN, INT16_MAX};
    uint16_t peak = 0;
    uint16_t rms = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, adf_lang_capture_measure_pcm16(samples, 0, &peak, &rms));
    TEST_ESP_OK(adf_lang_capture_measure_pcm16(samples, 2, &peak, &rms));
    TEST_ASSERT_EQUAL_UINT16(INT16_MAX, peak);
    TEST_ASSERT_EQUAL_UINT16(INT16_MAX, rms);
}
