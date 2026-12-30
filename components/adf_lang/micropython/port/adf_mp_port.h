/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Release native services and subscriptions before MicroPython sweeps the old VM heap
 */
void adf_mp_soft_reset_cleanup(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
