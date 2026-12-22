/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stddef.h>

#include "esp_llm_service.h"

typedef struct esp_player_service esp_player_service_t;

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Parse a Baidu FunctionCall payload and apply volume changes
 *
 *         Recognizes `adjust_volume` with mode `up`, `down`, or `set`.
 *         Reads the current volume from the player, applies the new volume,
 *         and only speaks a confirmation such as "音量已调到80" when the
 *         player update succeeds. Other function names are ignored.
 *
 * @param[in]  llm       Running Baidu LLM service
 * @param[in]  player    Application-owned audio player
 * @param[in]  json_str  FunctionCall JSON bytes from the agent; ignored if NULL
 * @param[in]  json_len  Length of @p json_str in bytes
 */
void app_agent_parse_fc_volume_adjust(esp_llm_service_t *llm,
                                      esp_player_service_t *player,
                                      const char *json_str,
                                      size_t json_len);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
