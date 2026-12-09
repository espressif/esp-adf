/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 *
 * See LICENSE file for details.
 */

#include "esp_check.h"
#include "esp_log.h"

#include "eth_phy.h"

#if CONFIG_EXAMPLE_ETH_PHY_YT8531

static const char *TAG = "BT_PAN_EXAMPLE";

/**
 * @brief  Configure the YT8531 PHY for RGMII after the generic 802.3 driver reset
 *
 *         The reset leaves auto negotiation disabled, and the RGMII Tx/Rx clock delays
 *         need ~2 ns each before the MAC can sample data reliably. Both settings live
 *         in the extended register space selected through the 0x1E address register.
 */
esp_err_t eth_phy_specific_init(esp_eth_handle_t eth_handle)
{
    bool autonego = true;
    uint32_t reg_val = 0;
    esp_eth_phy_reg_rw_data_t phy_reg = {.reg_value_p = &reg_val};

    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_S_AUTONEGO, &autonego), TAG,
                        "set auto negotiation failed");

    /* Rx coarse delay: EXT_CHIP_CONFIG (0xA001) bit[8] */
    reg_val = 0xA001;
    phy_reg.reg_addr = 0x1E;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg), TAG,
                        "select EXT Chip_Config failed");
    phy_reg.reg_addr = 0x1F;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &phy_reg), TAG,
                        "read EXT Chip_Config failed");
    reg_val |= 1U << 8;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg), TAG,
                        "write EXT Chip_Config failed");

    /* Tx delay: EXT_RGMII_CONFIG1 (0xA003), 13 steps x 150 ps ~ 2 ns on copper and FE paths */
    reg_val = 0xA003;
    phy_reg.reg_addr = 0x1E;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg), TAG,
                        "select EXT RGMII_Config1 failed");
    phy_reg.reg_addr = 0x1F;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_READ_PHY_REG, &phy_reg), TAG,
                        "read EXT RGMII_Config1 failed");
    reg_val = (reg_val & ~0xFFU) | (13U << 4) | 13U;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(eth_handle, ETH_CMD_WRITE_PHY_REG, &phy_reg), TAG,
                        "write EXT RGMII_Config1 failed");

    ESP_LOGI(TAG, "YT8531 RGMII delays configured: Rx ~2 ns, Tx ~2 ns");
    return ESP_OK;
}

#endif  /* CONFIG_EXAMPLE_ETH_PHY_YT8531 */
