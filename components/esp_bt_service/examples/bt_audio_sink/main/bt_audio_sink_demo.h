/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

typedef struct bt_audio_sink_demo bt_audio_sink_demo_t;

/**
 * @brief  Bring the Bluetooth service up, register its MCP tools and run one discovery
 *
 *         The service, the player and the terminal stay up when the function returns.
 *         A failed step is logged as `BT_SERVICE_EXAMPLE_FAILED` and what was brought up is stopped again.
 *
 * @return
 *       - Demo  The service runs and the discovery ended
 *       - NULL  A step failed
 */
bt_audio_sink_demo_t *bt_audio_sink_demo_start(void);

#ifdef __cplusplus
}
#endif /* __cplusplus */
