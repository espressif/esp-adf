/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

typedef struct bt_pan_demo bt_pan_demo_t;

/**
 * @brief  Bring up esp_bt_service with PAN, register MCP tools, and run Classic discovery
 *
 * @return
 *       - Demo  The service runs and discovery ended
 *       - NULL  A step failed
 */
bt_pan_demo_t *bt_pan_demo_start(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
