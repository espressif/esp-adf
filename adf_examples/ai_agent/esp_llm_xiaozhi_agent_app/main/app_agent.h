/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 *
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "esp_err.h"
#include "esp_player_service.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

typedef struct app_agent app_agent_t;

/**
 * @brief  Create the Xiaozhi agent and start the local prompt player
 *
 *         The chat graph stays unlinked until app_agent_start(). Only one agent
 *         may exist. The control thread is pinned to core 0. Not thread-safe.
 *         Not ISR-safe.
 *
 * @param[out]  out_agent  Receives the agent; must point to NULL
 *
 * @return
 *       - ESP_OK                 On success
 *       - ESP_ERR_INVALID_ARG    If out_agent is NULL or *out_agent is not NULL
 *       - ESP_ERR_INVALID_STATE  If an agent already exists
 *       - ESP_ERR_NO_MEM         If allocation fails
 *       - Others                 Error returned by media, MCP, or the LLM adapter
 */
esp_err_t app_agent_create(app_agent_t **out_agent);

/**
 * @brief  Borrow the agent player
 *
 *         The pointer is valid until app_agent_destroy(). Not thread-safe.
 *         Not ISR-safe.
 *
 * @param[in]  agent  Agent from app_agent_create(); NULL returns NULL
 *
 * @return
 *       - Player  handle  On success
 *       - NULL    If agent is NULL or the player was not created
 */
esp_player_service_t *app_agent_get_player(app_agent_t *agent);

/**
 * @brief  Link and start the chat media graph
 *
 *         Not thread-safe. Not ISR-safe.
 *
 * @param[in]  agent  Agent from app_agent_create()
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If agent is NULL
 *       - Others               Error returned by app_media_start()
 */
esp_err_t app_agent_start(app_agent_t *agent);

/**
 * @brief  Stop and unlink the chat media graph
 *
 *         A NULL agent is already stopped. Not thread-safe. Not ISR-safe.
 *
 * @param[in]  agent  Agent from app_agent_create()
 *
 * @return
 *       - ESP_OK  On success, including when agent is NULL
 *       - Others  First error returned by app_media_stop()
 */
esp_err_t app_agent_stop(app_agent_t *agent);

/**
 * @brief  Stop the agent and release it
 *
 *         On success @p *agent is NULL. Not thread-safe. Not ISR-safe.
 *         Do not use the handle after this call.
 *
 * @param[in,out]  agent  Address of the agent from app_agent_create()
 *
 * @return
 *       - ESP_OK               On success
 *       - ESP_ERR_INVALID_ARG  If agent or *agent is NULL
 *       - Others               First error returned while stopping media or the LLM
 */
esp_err_t app_agent_destroy(app_agent_t **agent);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
