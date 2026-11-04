/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#pragma once

#include "esp_err.h"
#include "esp_eth.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Run the chip-specific setup of the PHY selected by `Ethernet PHY`
 *
 *         Exactly one implementation is compiled in, from the eth_phy_<chip>.c file
 *         that matches the selected `CONFIG_EXAMPLE_ETH_PHY_*` choice option. To
 *         support another PHY, add a choice option in Kconfig.projbuild and a new
 *         eth_phy_<chip>.c implementing this hook.
 *
 * @param[in]  eth_handle  Ethernet driver handle after `esp_eth_driver_install`
 *
 * @return
 *       - ESP_OK  on success
 *       - any     driver error otherwise
 */
esp_err_t eth_phy_specific_init(esp_eth_handle_t eth_handle);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
