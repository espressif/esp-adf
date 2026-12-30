/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Default OTA configuration: only upgrade to a newer version
 */
#define ADF_LANG_OTA_CFG_DEFAULT()  {  \
    .check_version = true,             \
}

typedef struct adf_lang_ota *adf_lang_ota_handle_t;

/**
 * @brief  OTA events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_OTA)
 */
typedef enum {
    ADF_LANG_OTA_EVT_BEGIN    = 1,  /*!< Session started */
    ADF_LANG_OTA_EVT_CHECKED  = 2,  /*!< Version check done; `value` 1 when the image is newer, `err` on failure */
    ADF_LANG_OTA_EVT_DOWNLOAD = 3,  /*!< Download started */
    ADF_LANG_OTA_EVT_PROGRESS = 4,  /*!< `value` is the percentage, `text` is "<written>/<total>" bytes */
    ADF_LANG_OTA_EVT_WRITTEN  = 5,  /*!< Image finished; `value` 0 written, 1 skipped, 2 failed; `err` on failure */
    ADF_LANG_OTA_EVT_END      = 6,  /*!< Session finished; `value` 1 when the new image is ready to boot */
} adf_lang_ota_evt_t;

/**
 * @brief  OTA create configuration
 */
typedef struct {
    bool  check_version;  /*!< Skip images whose version is not newer than the running one */
} adf_lang_ota_cfg_t;

/**
 * @brief  Application download status
 */
typedef struct {
    uint32_t  written;  /*!< Bytes written */
    uint32_t  total;    /*!< Expected size, zero or UINT32_MAX if unknown */
    int32_t   percent;  /*!< Download percentage or -1 if unknown */
    bool      done;     /*!< Session ended, including skip or abort */
    bool      ready;    /*!< New image ready to boot */
} adf_lang_ota_progress_t;

/**
 * @brief  Read download progress and the terminal outcome independently of event delivery
 *
 * @param[in]   handle  Service handle
 * @param[out]  out     Current snapshot
 *
 * @return
 *       - ESP_OK               Snapshot available
 *       - ESP_ERR_INVALID_ARG  Invalid handle or output
 */
esp_err_t adf_lang_ota_get_progress(adf_lang_ota_handle_t handle, adf_lang_ota_progress_t *out);

/**
 * @brief  Create an OTA updater that writes the next app partition
 *
 * @note  The partition table needs otadata and two OTA app slots.
 *         Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Output is NULL
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - Others                 Error from the OTA service
 */
esp_err_t adf_lang_ota_create(const adf_lang_ota_cfg_t *cfg, adf_lang_ota_handle_t *out);

/**
 * @brief  Abort any session and free the handle
 *
 * @note  On teardown error the handle remains valid and ownership stays with
 *         the caller; retry destroy after leaving any Event Hub callback.
 *
 * @param[in]  handle  Handle from adf_lang_ota_create(); invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Callback-origin teardown would wait on a foreign publisher
 *       - ESP_ERR_NO_MEM         Event Hub quiescence allocation failed; retry is safe
 *       - Others                 Error from subscription or service teardown
 */
esp_err_t adf_lang_ota_destroy(adf_lang_ota_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(ota);

/**
 * @brief  Set the http(s):// URL of the app image; only while stopped
 *
 * @param[in]  handle    OTA handle
 * @param[in]  url       Image URL, copied
 * @param[in]  cert_pem  Server CA certificate for https, copied; NULL for http
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle or url is NULL
 *       - ESP_ERR_INVALID_STATE  A session is running
 *       - ESP_ERR_NO_MEM         Allocation failed
 */
esp_err_t adf_lang_ota_set_url(adf_lang_ota_handle_t handle, const char *url, const char *cert_pem);

/**
 * @brief  True when the running image has OTA metadata and a separate update slot.
 *
 * @return
 *       - true  When both OTA metadata and a separate update slot exist
 */
bool adf_lang_ota_has_update_slot(void);

/**
 * @brief  Start the update session in the background; the network must be up
 *
 * @note  After ADF_LANG_OTA_EVT_END with `value` 1 the script reboots with esp_restart()
 *         and calls adf_lang_ota_confirm() once the new image runs.
 *
 * @param[in]  handle  OTA handle
 *
 * @return
 *       - ESP_OK                 Session started
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  No URL set, or a session is running
 *       - ESP_ERR_NOT_SUPPORTED  No OTA metadata or inactive app slot
 */
esp_err_t adf_lang_ota_start(adf_lang_ota_handle_t handle);

/**
 * @brief  Abort the running session
 *
 * @param[in]  handle  OTA handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle transition is active or called from Event Hub dispatch
 *       - Others                 Error returned by the service stop hook
 */
esp_err_t adf_lang_ota_stop(adf_lang_ota_handle_t handle);

/**
 * @brief  Mark the running image as good so the bootloader keeps it
 *
 * @return
 *       - ESP_OK                 On success, or when the image is already confirmed
 *       - ESP_ERR_NOT_SUPPORTED  App rollback is disabled in the bootloader config
 *       - Others                 Error from esp_ota_mark_app_valid_cancel_rollback()
 */
esp_err_t adf_lang_ota_confirm(void);

/**
 * @brief  Mark the running image as bad and reboot into the previous one
 *
 * @return
 *       - ESP_ERR_NOT_SUPPORTED  App rollback is disabled in the bootloader config
 *       - Others                 Error from esp_ota_mark_app_invalid_rollback_and_reboot(); does not return on
 *                                success
 */
esp_err_t adf_lang_ota_rollback(void);

/**
 * @brief  Check whether the running image still waits for adf_lang_ota_confirm()
 *
 * @param[out]  out_pending  Receives true while unconfirmed
 *
 * @return
 *       - ESP_OK               On success; out_pending is false when rollback is disabled
 *       - ESP_ERR_INVALID_ARG  out_pending is NULL
 *       - Others               Error from esp_ota_get_state_partition()
 */
esp_err_t adf_lang_ota_is_pending(bool *out_pending);

/**
 * @brief  Underlying esp_ota_service_t *
 *
 * @note  Owned by adf_lang; valid until adf_lang_ota_destroy() returns ESP_OK.
 *
 * @param[in]  handle  OTA handle
 *
 * @return
 *       - Pointer  Borrowed service pointer, or NULL if unavailable
 */
void *adf_lang_ota_native(adf_lang_ota_handle_t handle);

/**
 * @brief  Read the instance generation used to identify ota events
 *
 * @param[in]  handle  OTA handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_ota_get_instance_gen(adf_lang_ota_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
