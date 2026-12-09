/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>

#include "esp_bt_pan.h"

#include "esp_bt_service_priv.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Operations backed by esp_bt_pan
 */
typedef struct {
    esp_err_t (*init)(const esp_bt_pan_config_t *config);
    esp_err_t (*deinit)(void);
    esp_err_t (*get_state)(esp_bt_pan_state_t *out_state);
    esp_err_t (*get_stats)(esp_bt_pan_stats_t *out_stats);
    esp_err_t (*connect)(const esp_bd_addr_t remote_bda, esp_pan_role_t local_role, esp_pan_role_t peer_role);
    esp_err_t (*disconnect)(uint16_t handle);
} bt_service_pan_backend_t;

/**
 * @brief  PAN module state
 */
typedef struct {
    esp_bt_pan_config_t             cfg;  /*!< Roles in effect; lives until esp_bt_pan is deinitialized */
    const bt_service_pan_backend_t *backend;
    esp_bt_service_t               *service;
    _Atomic bool                    up;        /*!< esp_bt_pan holds resources that a later stop has to release */
    _Atomic bool                    stopping;  /*!< The module's own deinit is running */
} bt_service_pan_t;

/**
 * @brief  esp_bt_pan event callback; queues what the event carries
 *
 *         Runs on the PAN worker task and never blocks. The STOPPED event that the
 *         module's own deinit raises is dropped: a requested stop is not news.
 *
 * @param[in]  event  PAN event
 * @param[in]  data   PAN event data, valid until the callback returns
 * @param[in]  ctx    PAN module state
 */
void bt_service_pan_event_cb(esp_bt_pan_event_t event, const esp_bt_pan_event_data_t *data, void *ctx);

/**
 * @brief  Real esp_bt_pan backend
 */
const bt_service_pan_backend_t *bt_service_pan_backend_default(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
