/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

typedef struct bt_audio_source_demo bt_audio_source_demo_t;

/**
 * @brief  Bring up esp_bt_service as an audio source/initiator/broadcaster and run discovery
 *
 * @return
 *       - Demo  The service runs and discovery ended
 *       - NULL  A step failed
 */
bt_audio_source_demo_t *bt_audio_source_demo_start(void);

#ifdef __cplusplus
}
#endif /* __cplusplus */
