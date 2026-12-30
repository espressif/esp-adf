/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Firmware identity independent of live peripheral detection
 */
typedef struct {
    const char *board;     /*!< Board selected at build time */
    const char *version;   /*!< ADF version */
    const char *revision;  /*!< Source revision */
    const char *idf;       /*!< ESP-IDF version */
} adf_lang_build_info_t;

/**
 * @brief  Acquisition lease held by a binding object on one board device
 */
typedef struct {
    char  dev_name[24];  /*!< Board manager device name */
    bool  active;        /*!< True while the lease is held (idempotent release) */
    bool  borrowed;      /*!< True when borrowed from external app; close does not deinit hardware */
    bool  exclusive;     /*!< True when exclusive lock is held on this device */
} adf_lang_board_lease_t;

/**
 * @brief  Get the board and firmware identity selected at build time
 *
 * @note  The static strings describe the firmware build. They do not report attached peripherals.
 *
 * @return
 *       - Pointer  Borrowed pointer to immutable process-lifetime data
 */
const adf_lang_build_info_t *adf_lang_board_build_info(void);

/**
 * @brief  Open one device of the board selected at build time (shared ownership)
 *
 * @note  Balance each successful open with adf_lang_board_close() using the same device name.
 *
 * @param[in]  dev_name  Device name in the selected board configuration
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or invalid device name or output argument
 *       - ESP_ERR_NOT_FOUND      A required device is absent from the board configuration
 *       - ESP_ERR_INVALID_STATE  Device is busy or incompatible with the requested lease
 *       - ESP_ERR_NO_MEM         No free board device entry
 *       - Others                 Error propagated from the board device
 */
esp_err_t adf_lang_board_open(const char *dev_name);

/**
 * @brief  Close one reference taken by adf_lang_board_open()
 *
 *         On failure, the reference is retained for a subsequent close retry.
 *
 * @param[in]  dev_name  Device name in the selected board configuration
 *
 * @return
 *       - ESP_OK               Reference released or already inactive
 *       - ESP_ERR_INVALID_ARG  Missing or invalid device name or output argument
 *       - ESP_ERR_NOT_FOUND    Unknown device name
 *       - ESP_ERR_TIMEOUT      Shutdown timed out, retain the object for retry
 *       - Others               Error propagated from the board device
 */
esp_err_t adf_lang_board_close(const char *dev_name);

/**
 * @brief  Acquire a board device lease with owned/borrowed and exclusive/shared semantics
 *
 *         - If the device was marked borrowed via adf_lang_board_mark_borrowed(),
 *         does not re-init hardware and marks the lease as borrowed so
 *         adf_lang_board_release_lease() will not deinit the external device.
 *         - If @p exclusive is true and another lease already holds the device,
 *         or if another lease holds the device exclusively, returns
 *         ESP_ERR_INVALID_STATE (busy) without reconfiguring hardware.
 *
 * @param[in]   dev_name   Device name in the selected board configuration
 * @param[in]   exclusive  Require the device to have no other active leases
 * @param[out]  out_lease  Receives the active lease on success
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Missing or invalid device name or output argument
 *       - ESP_ERR_INVALID_STATE  Device is busy or incompatible with the requested lease
 *       - ESP_ERR_NOT_FOUND      Unknown device name
 *       - ESP_ERR_NO_MEM         No free board device entry
 *       - Others                 Error propagated from the board device
 */
esp_err_t adf_lang_board_acquire_lease(const char *dev_name,
                                       bool exclusive,
                                       adf_lang_board_lease_t *out_lease);

/**
 * @brief  Idempotently release a lease acquired by adf_lang_board_acquire_lease()
 *
 *         On failure, the lease remains active and retains its ownership and
 *         exclusivity so the caller can retry releasing it.
 *
 * @param[in,out]  lease  Active lease, cleared on success and retained on failure
 *
 * @return
 *       - ESP_OK               Reference released or already inactive
 *       - ESP_ERR_INVALID_ARG  Lease pointer is NULL
 *       - ESP_ERR_TIMEOUT      Shutdown timed out, retain the lease for retry
 *       - Others               Device release error, retain the lease for retry
 */
esp_err_t adf_lang_board_release_lease(adf_lang_board_lease_t *lease);

/**
 * @brief  Mark or unmark a board device as externally owned (borrowed by adf_lang)
 *
 *         Borrowed devices are never closed in esp_board_manager when adf_lang
 *         handles are destroyed.
 *
 * @param[in]  dev_name  Device name in the selected board configuration
 * @param[in]  borrowed  True when another owner controls device initialization and shutdown
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Missing or invalid device name or output argument
 *       - ESP_ERR_NOT_FOUND    Unknown device name
 *       - ESP_ERR_NO_MEM       Insufficient memory or no free resource slot
 */
esp_err_t adf_lang_board_mark_borrowed(const char *dev_name, bool borrowed);

/**
 * @brief  Set the cached DAC master volume and apply it to the open codec
 *
 * @param[in]  volume  Volume percentage from 0 to 100
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Volume exceeds 100 percent
 *       - ESP_FAIL             Codec rejected the volume change
 */
esp_err_t adf_lang_board_set_dac_volume(uint8_t volume);

/**
 * @brief  Read the open DAC's output volume, falling back to the last known value
 *
 * @param[out]  out_volume  Receives the volume percentage
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  Output pointer is NULL
 */
esp_err_t adf_lang_board_get_dac_volume(uint8_t *out_volume);

/**
 * @brief  Copy the mount point of the open SD card into caller storage
 *
 * @note  A short buffer receives a truncated, NUL-terminated prefix. Only use the path on success.
 *
 * @param[out]  buf   Caller-owned destination buffer
 * @param[in]   size  Buffer capacity in bytes including the terminating NUL
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Destination is NULL or size is zero
 *       - ESP_ERR_INVALID_SIZE   Buffer too small for the full path and terminating NUL
 *       - ESP_ERR_INVALID_STATE  The SD device is not open
 *       - ESP_ERR_NOT_SUPPORTED  FAT device support is disabled
 */
esp_err_t adf_lang_board_get_mount_point(char *buf, size_t size);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
