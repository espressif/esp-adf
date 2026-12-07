/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

typedef struct esp_button_service esp_button_service_t;

/**
 * @brief  Button event IDs — which iot_button action occurred.
 *
 *         These are published via the service event hub.  Subscribers can
 *         filter on a specific event_id or use ADF_EVENT_ANY_ID to receive all.
 *
 * @note  Event IDs start at 1; 0 is reserved as "no event".
 */
enum {
    ESP_BUTTON_SERVICE_EVT_PRESS_DOWN        = 1,   /*!< Button physically pressed */
    ESP_BUTTON_SERVICE_EVT_PRESS_UP          = 2,   /*!< Button physically released */
    ESP_BUTTON_SERVICE_EVT_SINGLE_CLICK      = 3,   /*!< Single click detected */
    ESP_BUTTON_SERVICE_EVT_DOUBLE_CLICK      = 4,   /*!< Double click detected */
    ESP_BUTTON_SERVICE_EVT_LONG_PRESS_START  = 5,   /*!< Long press threshold reached */
    ESP_BUTTON_SERVICE_EVT_LONG_PRESS_HOLD   = 6,   /*!< Long press hold tick */
    ESP_BUTTON_SERVICE_EVT_LONG_PRESS_UP     = 7,   /*!< Long press released */
    ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT      = 8,   /*!< Repeat press tick */
    ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT_DONE = 9,   /*!< Repeat press sequence ended */
    ESP_BUTTON_SERVICE_EVT_PRESS_END         = 10,  /*!< Press sequence complete */
};

/**
 * @brief  Bitmask constants for selecting which iot_button events to register.
 *
 *         Pass an OR of these values in esp_button_service_cfg_t::event_mask.
 *         iot_button's BUTTON_MULTIPLE_CLICK (needs per-count event_args) is not
 *         supported; use PRESS_REPEAT / PRESS_REPEAT_DONE to count clicks.
 */
#define ESP_BUTTON_SERVICE_EVT_MASK_PRESS_DOWN         (1u << ESP_BUTTON_SERVICE_EVT_PRESS_DOWN)
#define ESP_BUTTON_SERVICE_EVT_MASK_PRESS_UP           (1u << ESP_BUTTON_SERVICE_EVT_PRESS_UP)
#define ESP_BUTTON_SERVICE_EVT_MASK_SINGLE_CLICK       (1u << ESP_BUTTON_SERVICE_EVT_SINGLE_CLICK)
#define ESP_BUTTON_SERVICE_EVT_MASK_DOUBLE_CLICK       (1u << ESP_BUTTON_SERVICE_EVT_DOUBLE_CLICK)
#define ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_START   (1u << ESP_BUTTON_SERVICE_EVT_LONG_PRESS_START)
/**
 * @note  LONG_PRESS_HOLD is published every CONFIG_BUTTON_LONG_PRESS_HOLD_SERIAL_TIME_MS
 *        (iot_button Kconfig, 20 ms by default) while a key is held, each with one
 *        heap allocation.  Queue-mode subscribers must size their queue for this
 *        rate: delivery to a full queue is dropped, not blocked.
 */
#define ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_HOLD    (1u << ESP_BUTTON_SERVICE_EVT_LONG_PRESS_HOLD)
#define ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_UP      (1u << ESP_BUTTON_SERVICE_EVT_LONG_PRESS_UP)
#define ESP_BUTTON_SERVICE_EVT_MASK_PRESS_REPEAT       (1u << ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT)
#define ESP_BUTTON_SERVICE_EVT_MASK_PRESS_REPEAT_DONE  (1u << ESP_BUTTON_SERVICE_EVT_PRESS_REPEAT_DONE)
#define ESP_BUTTON_SERVICE_EVT_MASK_PRESS_END          (1u << ESP_BUTTON_SERVICE_EVT_PRESS_END)

/** Default event mask: the most common button interactions */
#define ESP_BUTTON_SERVICE_EVT_MASK_DEFAULT          \
    (ESP_BUTTON_SERVICE_EVT_MASK_PRESS_DOWN        | \
     ESP_BUTTON_SERVICE_EVT_MASK_PRESS_UP          | \
     ESP_BUTTON_SERVICE_EVT_MASK_SINGLE_CLICK      | \
     ESP_BUTTON_SERVICE_EVT_MASK_DOUBLE_CLICK      | \
     ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_START  | \
     ESP_BUTTON_SERVICE_EVT_MASK_LONG_PRESS_UP)

/**
 * @brief  Payload carried by every ESP_BUTTON_SERVICE_EVT_* event.
 *
 *         Heap-allocated per event; freed automatically after all subscribers
 *         have received it.
 *
 * @note  label points to a static string from the board-manager configuration
 *         and is valid for the lifetime of the process.
 */
typedef struct {
    const char *label;  /*!< Button label: the board-manager device name, or for an
                             adc_multi group the per-button button_labels[i] entry
                             (falls back to the device name when it is not set) */
} esp_button_service_payload_t;

/**
 * @brief  Button service creation configuration.
 */
typedef struct {
    const char *name;        /*!< Service name used as event hub domain; NULL → "esp_button_service" */
    uint32_t    event_mask;  /*!< OR of ESP_BUTTON_SERVICE_EVT_MASK_xxx; 0 → ESP_BUTTON_SERVICE_EVT_MASK_DEFAULT.
                              Unknown bits are ignored (with a warning); a mask with no
                              supported bit is rejected with ESP_ERR_INVALID_ARG */
} esp_button_service_cfg_t;

/**
 * @brief  Create a button service backed by esp_board_manager devices.
 *
 *         Discovers all registered board-manager devices of type
 *         ESP_BOARD_DEVICE_TYPE_BUTTON and initializes them,
 *         registers iot_button callbacks for the events selected by cfg->event_mask,
 *         and places the service in the INITIALIZED state.
 *         A device, handle, or event that fails is skipped with a warning.
 *         A button is kept when at least one selected event is registered.
 *         Create fails with ESP_ERR_NOT_FOUND only when no button remains usable.
 *
 *         Call esp_service_start() to begin forwarding events, and
 *         esp_service_event_subscribe() to receive them.
 *
 * @note  Events are published from the iot_button callback, in whichever task
 *        that library uses.  Callback-mode subscribers (adf_event_subscribe_info_t::handler)
 *        run in that same context: they must be short and must not block, and
 *        must not call stop, pause, low-power enter, or destroy.  Use a
 *        queue-mode subscription (target_queue) for any non-trivial processing.
 *
 * @param[in]   cfg      Configuration.
 * @param[out]  out_svc  Output: allocated service instance; set to NULL on failure.
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  cfg or out_svc is NULL, or cfg->event_mask selects no supported event
 *       - ESP_ERR_NOT_FOUND    No usable button device remains
 *       - ESP_ERR_NO_MEM       Allocation failed
 *       - other                Board-manager iteration failed
 */
esp_err_t esp_button_service_create(const esp_button_service_cfg_t *cfg, esp_button_service_t **out_svc);

/**
 * @brief  Stop, deinitialize, and free the button service.
 *
 *         Stops forwarding, unregisters the iot_button callbacks this service
 *         registered, waits until a callback already inside has returned, then
 *         releases the board-manager device references taken by
 *         esp_button_service_create(). iot_button_unregister_cb() clears every
 *         callback of that event. The button object is deleted when its
 *         reference count drops to zero. Stop and pause leave the callbacks
 *         registered and only suspend forwarding.
 *
 * @note  On ESP_OK the pointer is invalid: set it to NULL and never pass it to
 *        this function (or any esp_service_* API) again; a second destroy is
 *        a use-after-free.  On any other return value svc is left untouched.
 *
 * @param[in]  svc  Service instance returned by esp_button_service_create().
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  svc is NULL
 *       - other                esp_service_deinit() failed; svc was not freed
 */
esp_err_t esp_button_service_destroy(esp_button_service_t *svc);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
