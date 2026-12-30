/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// The host supplies the IDF calls. run_driver_tests.py supplies the driver code.
#define ESP_OK                        0
#define ESP_FAIL                      (-1)
#define ESP_LOGE(...)                 (++errors)
#define SOC_GP_LDO_SUPPORTED          1
#define SDMMC_HOST_SLOT_0             0
#define SDMMC_SLOT0_IOMUX_PIN_NUM_D3  42

typedef int esp_err_t;
static int errors;

typedef struct {
    void       *card;
    const char *mount_point;
    struct {
        int  slot;
        size_t (*get_bus_width)(int);
        void *pwr_ctrl_handle;
    } host;
} dev_fs_fat_handle_t;
static int ldo_deletes, unmounts, resets, width, unmount_error;

static size_t get_width(int slot)
{
    assert(slot == 0 && !unmounts);
    return width;
}

static int esp_vfs_fat_sdcard_unmount(const char *path, void *card)
{
    assert(path && !unmounts);
    unmounts++;
    free(card);  // IDF can report an error from VFS unregister after this point.
    return unmount_error;
}

static void gpio_reset_pin(int pin)
{
    assert(pin == 42 && unmounts && !unmount_error);
    resets++;
}

static int sd_pwr_ctrl_del_on_chip_ldo(void *p)
{
    assert(p);
    ldo_deletes++;
    return ESP_OK;
}

#define ESP_CODEC_DEV_OK                    0
#define ESP_CODEC_DEV_NOT_SUPPORT           (-1)
#define ESP_CODEC_DEV_ADC_CHANNEL_MAX       2
#define ESP_CODEC_DEV_ALL_ADC_CHANNEL_MASK  3
typedef struct {
    struct {
        bool  mute, set_vol;
    } ops;
} codec_controls_t;
typedef struct {
    codec_controls_t *adc_if, *dac_if;
} audio_codec_if_t;
typedef struct {
    bool              output_opened, input_opened, sw_vol;
    audio_codec_if_t *codec_if;
    float             mic_ch_gain[ESP_CODEC_DEV_ADC_CHANNEL_MAX];
} codec_dev_t;
typedef codec_dev_t *esp_codec_dev_handle_t;
static int gains, mutes, volumes;
static int count_call(int *calls)
{
    ++*calls;
    return ESP_CODEC_DEV_OK;
}

#define esp_codec_dev_set_out_vol(h, v)                ((void)(h), count_call(&volumes))
#define esp_codec_dev_set_out_mute(h, v)               count_call(&volumes)
#define esp_codec_dev_set_in_gain(h, v)                count_call(&gains)
#define esp_codec_dev_set_in_channel_gain(h, mask, v)  ESP_CODEC_DEV_OK
#define esp_codec_dev_set_in_mute(h, v)                count_call(&mutes)

#include "drivers.inc"

static void test_sd(void)
{
    for (int slot = 0; slot <= 1; slot++) {
        for (width = 1; width <= 4; width += 3) {
            for (unmount_error = 0; unmount_error <= 1; unmount_error++) {
                resets = unmounts = ldo_deletes = errors = 0;
                dev_fs_fat_handle_t *h = calloc(1, sizeof(*h));
                h->card = malloc(32);
                h->mount_point = "/sdcard";
                h->host.slot = slot;
                h->host.get_bus_width = get_width;
                h->host.pwr_ctrl_handle = h;
                assert(dev_fs_fat_sub_sdmmc_deinit(h) == (unmount_error ? ESP_FAIL : ESP_OK));
                if (unmount_error) {
                    assert(!h->card && !h->mount_point && !ldo_deletes);
                    assert(dev_fs_fat_sub_sdmmc_deinit(h) == ESP_OK);
                }
                assert(ldo_deletes == 1 && unmounts == 1);
                assert(resets == (!slot && !unmount_error && width == 4));
                assert(errors == unmount_error);
            }
        }
    }
}

static void test_mute(void)
{
    codec_dev_t dev = {.input_opened = true, .output_opened = true, .sw_vol = true};
    audio_codec_if_t codec = {0};
    codec_controls_t adc = {.ops.set_vol = true};
    codec_dev_apply_vol_mute(&dev);
    dev.codec_if = &codec;
    codec_dev_apply_vol_mute(&dev);
    codec.adc_if = &adc;
    codec_dev_apply_vol_mute(&dev);
    assert(!mutes);
    gains = 0;
    adc.ops.mute = true;
    codec_dev_apply_vol_mute(&dev);
    assert(mutes == 1 && gains == 1 && volumes == 8);
}

int main(void)
{
    test_sd();
    test_mute();
    puts("ADF driver fault tests passed");
    return 0;
}
