/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#include <pthread.h>
#include <stdbool.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"

#include "esp_board_manager.h"
#include "esp_board_manager_defs.h"
#include "esp_board_manager_err.h"
#include "esp_board_device.h"
#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
#include "dev_audio_codec.h"
#include "esp_codec_dev.h"
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
#include "dev_fs_fat.h"
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
#include "dev_display_lcd.h"
#if CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT
#include "esp_board_periph.h"
#include "periph_spi.h"
#endif  /* CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT */
#endif  /* CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT */

#include "adf_lang_core.h"

#ifndef CONFIG_ESP_BOARD_NAME
#define CONFIG_ESP_BOARD_NAME  "unknown"
#endif  /* CONFIG_ESP_BOARD_NAME */
#ifndef ADF_LANG_VERSION
#define ADF_LANG_VERSION  "unknown"
#endif  /* ADF_LANG_VERSION */
#ifndef ADF_LANG_REVISION
#define ADF_LANG_REVISION  "unknown"
#endif  /* ADF_LANG_REVISION */
#ifndef IDF_VER
#define IDF_VER  "unknown"
#endif  /* IDF_VER */

#define BOARD_MAX_DEVICES      8
#define BOARD_DEV_NAME_MAX     sizeof(((adf_lang_board_lease_t *)0)->dev_name)
#define BOARD_DEFAULT_VOLUME   60
#define BOARD_VOLUME_MAX       100U
#define LCD_MIN_FRAME_BUFFERS  2
#define KORVO_LCD_DMA_BYTES    (8 * 1024)

/**
 * @brief  Per-device ownership and exclusivity under the board lock
 */
typedef struct {
    char      name[BOARD_DEV_NAME_MAX];  /*!< Board manager device name */
    uint16_t  owned_refs;                /*!< References managed by the binding */
    uint16_t  borrowed_refs;             /*!< References borrowed from the application */
    uint16_t  open_owned_refs;           /*!< Owned references from explicit opens */
    uint16_t  open_borrowed_refs;        /*!< Borrowed references from explicit opens */
    bool      borrowed_ext;              /*!< Device controlled by the application */
    bool      exclusive_held;            /*!< Exclusive access has been granted */
} board_dev_entry_t;

/**
 * @brief  Board leases and cached DAC volume shared by the language bindings.
 */
typedef struct {
    pthread_mutex_t    lock;        /*!< Serializes device access */
    board_dev_entry_t *devices;     /*!< One entry per full device name */
    uint8_t            dac_volume;  /*!< Last successful output volume */
} board_state_t;

static const char *TAG = "ADF_LANG_BOARD";

static board_state_t *board_state(void)
{
    static board_dev_entry_t devices[BOARD_MAX_DEVICES];
    static board_state_t state = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .devices = devices,
        .dac_volume = BOARD_DEFAULT_VOLUME,
    };
    return &state;
}

static bool board_name_valid(const char *dev_name)
{
    return dev_name && dev_name[0] != '\0' && strlen(dev_name) < BOARD_DEV_NAME_MAX;
}

#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
static void sdmmc_use_d0(dev_fs_fat_config_t *cfg)
{
    cfg->sub_cfg.sdmmc.bus_width = 1;
    cfg->sub_cfg.sdmmc.pins.d1 = -1;
    cfg->sub_cfg.sdmmc.pins.d2 = -1;
    cfg->sub_cfg.sdmmc.pins.d3 = -1;
}

#if CONFIG_ESP_BOARD_ESP32_S31_KORVO_1
static esp_err_t prepare_korvo_sd(void)
{
    dev_fs_fat_config_t *cfg = NULL;
    esp_err_t ret = esp_board_device_get_config(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&cfg);
    if (ret != ESP_OK || cfg == NULL || cfg->sub_type == NULL || strcmp(cfg->sub_type, "sdmmc") != 0) {
        return ret;
    }
    // The stock Korvo-1 wiring fails the 4-bit SSR read even at 20 MHz.
    // Keep the configured clock and do not change a custom pin map.
    const dev_fs_fat_sdmmc_sub_config_t *bus = &cfg->sub_cfg.sdmmc;
    if (bus->bus_width != 4 || bus->pins.clk != 24 || bus->pins.cmd != 25 ||
        bus->pins.d0 != 20 || bus->pins.d1 != 21 || bus->pins.d2 != 22 || bus->pins.d3 != 23) {
        return ESP_OK;
    }
    dev_fs_fat_config_t local = *cfg;
    sdmmc_use_d0(&local);
    return esp_board_device_override_config(ESP_BOARD_DEVICE_NAME_FS_SDCARD, &local, sizeof(local));
}
#endif  /* CONFIG_ESP_BOARD_ESP32_S31_KORVO_1 */
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */

static esp_err_t hw_open_device(const char *dev_name)
{
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_RGB_SUPPORT || CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_DSI_SUPPORT ||  \
    (CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT)
    if (strcmp(dev_name, "display_lcd") == 0) {
        dev_display_lcd_config_t *lcd_cfg = NULL;
        if (esp_board_device_get_config("display_lcd", (void **)&lcd_cfg) == ESP_OK && lcd_cfg != NULL) {
            dev_display_lcd_config_t override_cfg = *lcd_cfg;
#if CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT
            if (lcd_cfg->sub_type && strcmp(lcd_cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_SPI) == 0) {
                // Each queued PSRAM transfer requires contiguous internal DMA memory.
                // Even one default 32000-byte chunk can fail during S3 video playback.
                const char *bus = lcd_cfg->sub_cfg.spi.spi_name;
                periph_spi_config_t *spi = NULL;
                ESP_RETURN_ON_ERROR(esp_board_periph_get_config(bus, (void **)&spi), TAG, "Get LCD SPI config");
                if (spi->spi_bus_config.max_transfer_sz > KORVO_LCD_DMA_BYTES) {
                    periph_spi_config_t limited = *spi;
                    limited.spi_bus_config.max_transfer_sz = KORVO_LCD_DMA_BYTES;
                    ESP_RETURN_ON_ERROR(esp_board_periph_override_config(bus, &limited, sizeof(limited)),
                                        TAG, "Limit LCD DMA transfer");
                }
                if (override_cfg.sub_cfg.spi.io_spi_config.trans_queue_depth > 1) {
                    override_cfg.sub_cfg.spi.io_spi_config.trans_queue_depth = 1;
                    ESP_RETURN_ON_ERROR(esp_board_device_override_config(dev_name, &override_cfg, sizeof(override_cfg)),
                                        TAG, "Limit LCD DMA queue");
                }
            }
#endif  /* CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 && CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_SPI_SUPPORT */
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_RGB_SUPPORT
            if (lcd_cfg->sub_type != NULL && strcmp(lcd_cfg->sub_type, "rgb") == 0 &&
                override_cfg.sub_cfg.rgb.panel_config.num_fbs < LCD_MIN_FRAME_BUFFERS) {
                override_cfg.sub_cfg.rgb.panel_config.num_fbs = LCD_MIN_FRAME_BUFFERS;
                (void)esp_board_device_override_config("display_lcd", &override_cfg, sizeof(override_cfg));
            }
#endif  /* CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_RGB_SUPPORT */
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_DSI_SUPPORT
            if (lcd_cfg->sub_type != NULL && strcmp(lcd_cfg->sub_type, "dsi") == 0 &&
                override_cfg.sub_cfg.dsi.dpi_config.num_fbs < LCD_MIN_FRAME_BUFFERS) {
                override_cfg.sub_cfg.dsi.dpi_config.num_fbs = LCD_MIN_FRAME_BUFFERS;
                (void)esp_board_device_override_config("display_lcd", &override_cfg, sizeof(override_cfg));
            }
#endif  /* CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_DSI_SUPPORT */
        }
    }
#endif  /* CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_RGB_SUPPORT || CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUB_DSI_SUPPORT ||  \ */
#endif  /* CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT */
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT && CONFIG_ESP_BOARD_ESP32_S31_KORVO_1
    if (strcmp(dev_name, ESP_BOARD_DEVICE_NAME_FS_SDCARD) == 0) {
        ESP_RETURN_ON_ERROR(prepare_korvo_sd(), TAG, "Failed to prepare Korvo-1 SD slot");
    }
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT && CONFIG_ESP_BOARD_ESP32_S31_KORVO_1 */
    esp_err_t ret = esp_board_manager_init_device_by_name(dev_name);
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
    if (ret != ESP_OK && strcmp(dev_name, ESP_BOARD_DEVICE_NAME_FS_SDCARD) == 0) {
        // Board Manager owns the supply and rolls it back on failed initialization.
        dev_fs_fat_config_t *cfg = NULL;
        dev_fs_fat_config_t original;
        bool changed = false;
        if (esp_board_device_get_config(dev_name, (void **)&cfg) == ESP_OK && cfg &&
            cfg->sub_type && strcmp(cfg->sub_type, "sdmmc") == 0) {
            original = *cfg;
            dev_fs_fat_config_t fallback = original;
            fallback.frequency = SDMMC_FREQ_DEFAULT;
            sdmmc_use_d0(&fallback);
            changed = esp_board_device_override_config(dev_name, &fallback, sizeof(fallback)) == ESP_OK;
        }
        ret = esp_board_manager_init_device_by_name(dev_name);
        if (ret != ESP_OK && changed) {
            (void)esp_board_device_override_config(dev_name, &original, sizeof(original));
        }
    }
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */
    if (ret == ESP_BOARD_ERR_MANAGER_DEVICE_NOT_FOUND) {
        ESP_LOGE(TAG, "Open '%s' failed: device not in the generated board config", dev_name);
        return ESP_ERR_NOT_FOUND;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Open '%s' failed: init returned 0x%x", dev_name, (unsigned)ret);
    }
    return ret;
}

static esp_err_t hw_close_device(const char *dev_name)
{
    esp_err_t ret = esp_board_manager_deinit_device_by_name(dev_name);
    if (ret == ESP_BOARD_ERR_MANAGER_DEVICE_NOT_FOUND || ret == ESP_BOARD_ERR_DEVICE_NOT_FOUND) {
        ESP_LOGE(TAG, "Close '%s' failed: device not in the generated board config", dev_name);
        return ESP_ERR_NOT_FOUND;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Close '%s' failed: deinit returned 0x%x", dev_name, (unsigned)ret);
    }
    return ret;
}

static board_dev_entry_t *find_or_alloc_entry_locked(const char *dev_name, bool alloc)
{
    board_state_t *board = board_state();
    board_dev_entry_t *empty = NULL;
    for (size_t i = 0; i < BOARD_MAX_DEVICES; i++) {
        if (board->devices[i].name[0] != '\0' && strcmp(board->devices[i].name, dev_name) == 0) {
            return &board->devices[i];
        }
        if (empty == NULL && board->devices[i].name[0] == '\0') {
            empty = &board->devices[i];
        }
    }
    if (alloc && empty != NULL) {
        memset(empty, 0, sizeof(*empty));
        strncpy(empty->name, dev_name, sizeof(empty->name) - 1);
        empty->name[sizeof(empty->name) - 1] = '\0';
        return empty;
    }
    return NULL;
}

static void clear_unused_entry_locked(board_dev_entry_t *entry)
{
    if (!entry->borrowed_ext && !entry->owned_refs && !entry->borrowed_refs) {
        memset(entry, 0, sizeof(*entry));
    }
}

static esp_err_t release_device_locked(board_dev_entry_t *entry, const adf_lang_board_lease_t *lease)
{
    bool borrowed = lease ? lease->borrowed : entry->open_borrowed_refs > 0;
    if (!borrowed) {
        esp_err_t ret = hw_close_device(entry->name);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    if (lease && lease->exclusive) {
        entry->exclusive_held = false;
    }
    uint16_t *refs = borrowed ? &entry->borrowed_refs : &entry->owned_refs;
    if (*refs) {
        (*refs)--;
    }
    if (!lease) {
        uint16_t *opens = borrowed ? &entry->open_borrowed_refs : &entry->open_owned_refs;
        (*opens)--;
    }
    clear_unused_entry_locked(entry);
    return ESP_OK;
}

static esp_err_t acquire_device(const char *dev_name, bool exclusive, adf_lang_board_lease_t *lease)
{
    board_state_t *board = board_state();
    if (!board_name_valid(dev_name)) {
        ESP_LOGE(TAG, "Acquire failed: invalid device name");
        return ESP_ERR_INVALID_ARG;
    }
    if (lease) {
        memset(lease, 0, sizeof(*lease));
    }

    pthread_mutex_lock(&board->lock);
    if (!esp_board_manager_check_name(dev_name)) {
        pthread_mutex_unlock(&board->lock);
        return ESP_ERR_NOT_FOUND;
    }
    board_dev_entry_t *entry = find_or_alloc_entry_locked(dev_name, true);
    if (entry == NULL) {
        pthread_mutex_unlock(&board->lock);
        ESP_LOGE(TAG, "Acquire failed: no free device entry");
        return ESP_ERR_NO_MEM;
    }

    uint32_t total_refs = (uint32_t)entry->owned_refs + (uint32_t)entry->borrowed_refs;
    if (entry->exclusive_held || (exclusive && total_refs > 0)) {
        pthread_mutex_unlock(&board->lock);
        ESP_LOGW(TAG, "Acquire '%s' failed: device busy", dev_name);
        return ESP_ERR_INVALID_STATE;
    }

    if (entry->borrowed_ext) {
        entry->borrowed_refs++;
        if (!lease) {
            entry->open_borrowed_refs++;
        }
    } else {
        esp_err_t ret = hw_open_device(dev_name);
        if (ret != ESP_OK) {
            clear_unused_entry_locked(entry);
            pthread_mutex_unlock(&board->lock);
            return ret;
        }
        entry->owned_refs++;
        if (!lease) {
            entry->open_owned_refs++;
        }
    }
    entry->exclusive_held = exclusive;
    if (lease) {
        memcpy(lease->dev_name, entry->name, sizeof(lease->dev_name));
        lease->active = true;
        lease->borrowed = entry->borrowed_ext;
        lease->exclusive = exclusive;
    }
    pthread_mutex_unlock(&board->lock);
    return ESP_OK;
}

#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
static esp_codec_dev_handle_t dac_handle_locked(void)
{
    dev_audio_codec_handles_t *dac = NULL;
    if (esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, (void **)&dac) != ESP_OK || !dac) {
        return NULL;
    }
    return dac->codec_dev;
}
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */

const adf_lang_build_info_t *adf_lang_board_build_info(void)
{
    static const adf_lang_build_info_t info = {
        .board = CONFIG_ESP_BOARD_NAME,
        .version = ADF_LANG_VERSION,
        .revision = ADF_LANG_REVISION,
        .idf = IDF_VER,
    };
    return &info;
}

esp_err_t adf_lang_board_mark_borrowed(const char *dev_name, bool borrowed)
{
    board_state_t *board = board_state();
    if (!board_name_valid(dev_name)) {
        ESP_LOGE(TAG, "Mark borrowed failed: invalid device name");
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&board->lock);
    if (!esp_board_manager_check_name(dev_name)) {
        pthread_mutex_unlock(&board->lock);
        return ESP_ERR_NOT_FOUND;
    }
    board_dev_entry_t *entry = find_or_alloc_entry_locked(dev_name, true);
    if (entry == NULL) {
        pthread_mutex_unlock(&board->lock);
        ESP_LOGE(TAG, "Mark borrowed failed: no free device entry");
        return ESP_ERR_NO_MEM;
    }
    entry->borrowed_ext = borrowed;
    clear_unused_entry_locked(entry);
    pthread_mutex_unlock(&board->lock);
    return ESP_OK;
}

esp_err_t adf_lang_board_acquire_lease(const char *dev_name,
                                       bool exclusive,
                                       adf_lang_board_lease_t *out_lease)
{
    if (!out_lease) {
        ESP_LOGE(TAG, "Acquire failed: null lease");
        return ESP_ERR_INVALID_ARG;
    }
    return acquire_device(dev_name, exclusive, out_lease);
}

esp_err_t adf_lang_board_release_lease(adf_lang_board_lease_t *lease)
{
    if (!lease) {
        ESP_LOGE(TAG, "Release failed: null lease");
        return ESP_ERR_INVALID_ARG;
    }
    board_state_t *board = board_state();
    pthread_mutex_lock(&board->lock);
    esp_err_t ret = ESP_OK;
    if (lease->active) {
        board_dev_entry_t *entry = find_or_alloc_entry_locked(lease->dev_name, false);
        ret = entry ? release_device_locked(entry, lease) : ESP_OK;
        lease->active = ret != ESP_OK;
    }
    pthread_mutex_unlock(&board->lock);
    return ret;
}

esp_err_t adf_lang_board_acquire_display(bool exclusive, adf_lang_board_lease_t *lcd, adf_lang_board_lease_t *light)
{
    ESP_RETURN_ON_ERROR(adf_lang_board_acquire_lease(ESP_BOARD_DEVICE_NAME_DISPLAY_LCD, exclusive, lcd),
                        TAG, "Open LCD");
    if (!lcd->borrowed && esp_board_manager_check_name(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS)) {
        return adf_lang_board_acquire_lease(ESP_BOARD_DEVICE_NAME_LCD_BRIGHTNESS, false, light);
    }
    return ESP_OK;
}

esp_err_t adf_lang_board_release_leases(adf_lang_board_lease_t *const leases[], size_t count)
{
    for (size_t i = 0; i < count; i++) {
        ESP_RETURN_ON_ERROR(adf_lang_board_release_lease(leases[i]), TAG, "Release '%s' failed, retry close",
                            leases[i]->dev_name);
    }
    return ESP_OK;
}

esp_err_t adf_lang_board_open(const char *dev_name)
{
    return acquire_device(dev_name, false, NULL);
}

esp_err_t adf_lang_board_close(const char *dev_name)
{
    board_state_t *board = board_state();
    if (!board_name_valid(dev_name)) {
        ESP_LOGE(TAG, "Close failed: dev_name is NULL, empty or longer than the device-name field");
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_board_manager_check_name(dev_name)) {
        return ESP_ERR_NOT_FOUND;
    }
    pthread_mutex_lock(&board->lock);
    board_dev_entry_t *entry = find_or_alloc_entry_locked(dev_name, false);
    esp_err_t ret = ESP_OK;
    if (entry && (entry->open_owned_refs || entry->open_borrowed_refs)) {
        ret = release_device_locked(entry, NULL);
    }
    pthread_mutex_unlock(&board->lock);
    return ret;
}

esp_err_t adf_lang_board_set_dac_volume(uint8_t volume)
{
    board_state_t *board = board_state();
    if (volume > BOARD_VOLUME_MAX) {
        ESP_LOGE(TAG, "Set DAC volume failed: value exceeds 100");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = ESP_OK;
    pthread_mutex_lock(&board->lock);
#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    esp_codec_dev_handle_t dac = dac_handle_locked();
    if (dac && esp_codec_dev_set_out_vol(dac, volume) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Set DAC volume %u failed", (unsigned)volume);
        ret = ESP_FAIL;
    }
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */
    if (ret == ESP_OK) {
        board->dac_volume = volume;
    }
    pthread_mutex_unlock(&board->lock);
    return ret;
}

esp_err_t adf_lang_board_get_dac_volume(uint8_t *out_volume)
{
    board_state_t *board = board_state();
    if (out_volume == NULL) {
        ESP_LOGE(TAG, "Get DAC volume failed: null output");
        return ESP_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&board->lock);
#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    // Lite Audio also changes the codec directly. Keep the last value after close.
    if (find_or_alloc_entry_locked(ESP_BOARD_DEVICE_NAME_AUDIO_DAC, false)) {
        esp_codec_dev_handle_t dac = dac_handle_locked();
        int volume;
        if (dac && esp_codec_dev_get_out_vol(dac, &volume) == ESP_CODEC_DEV_OK &&
            (unsigned)volume <= BOARD_VOLUME_MAX) {
            board->dac_volume = volume;
        }
    }
#endif  /* CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT */
    *out_volume = board->dac_volume;
    pthread_mutex_unlock(&board->lock);
    return ESP_OK;
}

esp_err_t adf_lang_board_get_mount_point(char *buf, size_t size)
{
    if (buf == NULL || size == 0) {
        ESP_LOGE(TAG, "Get mount point failed: bad buffer");
        return ESP_ERR_INVALID_ARG;
    }
#if CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT
    dev_fs_fat_handle_t *sd = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle(ESP_BOARD_DEVICE_NAME_FS_SDCARD, (void **)&sd);
    if (ret != ESP_OK || sd == NULL || sd->mount_point == NULL) {
        ESP_LOGE(TAG, "Get mount point failed: '%s' is not open", ESP_BOARD_DEVICE_NAME_FS_SDCARD);
        return ESP_ERR_INVALID_STATE;
    }
    size_t need = strlen(sd->mount_point) + 1;
    strncpy(buf, sd->mount_point, size - 1);
    buf[size - 1] = '\0';
    if (need > size) {
        ESP_LOGE(TAG, "Get mount point failed: '%s' needs %u bytes", sd->mount_point, (unsigned)need);
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
#else
    ESP_LOGE(TAG, "Get mount point failed: board has no FAT file system device");
    return ESP_ERR_NOT_SUPPORTED;
#endif  /* CONFIG_ESP_BOARD_DEV_FS_FAT_SUPPORT */
}
