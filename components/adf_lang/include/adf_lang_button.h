/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdint.h>

#include "adf_lang_types.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Bit of one event in adf_lang_button_cfg_t::events
 */
#define ADF_LANG_BUTTON_EVT_BIT(evt)  (1U << (evt))

/**
 * @brief  Default button configuration
 */
#define ADF_LANG_BUTTON_CFG_DEFAULT()  {  \
    .events = 0,                          \
}

typedef struct adf_lang_button *adf_lang_button_handle_t;

/**
 * @brief  Button events (adf_lang_event_t::src is ADF_LANG_EVENT_SRC_BUTTON, `text` is the button label)
 */
typedef enum {
    ADF_LANG_BUTTON_EVT_PRESS_DOWN        = 1,   /*!< Pressed */
    ADF_LANG_BUTTON_EVT_PRESS_UP          = 2,   /*!< Released */
    ADF_LANG_BUTTON_EVT_SINGLE_CLICK      = 3,   /*!< Single click */
    ADF_LANG_BUTTON_EVT_DOUBLE_CLICK      = 4,   /*!< Double click */
    ADF_LANG_BUTTON_EVT_LONG_PRESS_START  = 5,   /*!< Long press threshold reached */
    ADF_LANG_BUTTON_EVT_LONG_PRESS_HOLD   = 6,   /*!< Long press still held */
    ADF_LANG_BUTTON_EVT_LONG_PRESS_UP     = 7,   /*!< Released after a long press */
    ADF_LANG_BUTTON_EVT_PRESS_REPEAT      = 8,   /*!< Repeated press */
    ADF_LANG_BUTTON_EVT_PRESS_REPEAT_DONE = 9,   /*!< Repeated presses ended */
    ADF_LANG_BUTTON_EVT_PRESS_END         = 10,  /*!< Press sequence finished */
} adf_lang_button_evt_t;

/**
 * @brief  Button create configuration
 */
typedef struct {
    uint32_t  events;  /*!< OR of ADF_LANG_BUTTON_EVT_BIT(); 0 delivers down, up, clicks and long press */
} adf_lang_button_cfg_t;

/**
 * @brief  Bring up every button of the board and report them as events
 *
 * @note  Not thread-safe; call from the script thread. Allocates memory.
 *
 * @param[in]   cfg  Configuration, or NULL for defaults
 * @param[out]  out  Receives the handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    Output is NULL
 *       - ESP_ERR_NOT_FOUND      The board has no button device
 *       - ESP_ERR_NO_MEM         Allocation failed
 *       - ESP_ERR_INVALID_STATE  Another instance is still active
 *       - Others                 Error from the button service
 */
esp_err_t adf_lang_button_create(const adf_lang_button_cfg_t *cfg, adf_lang_button_handle_t *out);

/**
 * @brief  Release the buttons and free the handle
 *
 * @note  On teardown error the handle remains valid and ownership stays with
 *         the caller; retry destroy after leaving any Event Hub callback.
 *
 * @param[in]  handle  Handle from adf_lang_button_create(); invalid only after ESP_OK
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Callback-origin teardown would wait on a foreign publisher
 *       - ESP_ERR_NO_MEM         Event Hub quiescence allocation failed; retry is safe
 *       - Others                 Error from subscription or service teardown
 */
esp_err_t adf_lang_button_destroy(adf_lang_button_handle_t handle);

ADF_LANG_DECLARE_DEFERRED_DESTROY(button);

/**
 * @brief  Start reporting button events
 *
 * @param[in]  handle  Button handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  Already started
 */
esp_err_t adf_lang_button_start(adf_lang_button_handle_t handle);

/**
 * @brief  Stop reporting button events
 *
 * @param[in]  handle  Button handle
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    handle is NULL
 *       - ESP_ERR_INVALID_STATE  A lifecycle transition is active or called from Event Hub dispatch
 *       - Others                 Error returned by the service stop hook
 */
esp_err_t adf_lang_button_stop(adf_lang_button_handle_t handle);

/**
 * @brief  Underlying esp_button_service_t *
 *
 * @note  Owned by adf_lang; valid until adf_lang_button_destroy() returns ESP_OK.
 *
 * @param[in]  handle  Button handle
 *
 * @return
 *       - Pointer  Borrowed service pointer, or NULL if unavailable
 */
void *adf_lang_button_native(adf_lang_button_handle_t handle);

/**
 * @brief  Read the instance generation used to identify button events
 *
 * @param[in]  handle  Button handle
 *
 * @return
 *       - Generation  Instance generation, or zero for an unavailable handle
 */
uint32_t adf_lang_button_get_instance_gen(adf_lang_button_handle_t handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
