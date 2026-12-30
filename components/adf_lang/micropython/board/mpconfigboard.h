/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#if CONFIG_IDF_TARGET_ESP32P4
#define MICROPY_HW_BOARD_NAME    "ESP32-P4 ADF"
#define MICROPY_HW_MCU_NAME      "ESP32-P4"
#define MICROPY_PY_ESPNOW        (0)
#define MICROPY_PY_BLUETOOTH     (0)
#define MICROPY_PY_NETWORK_WLAN  (0)
#else
#define MICROPY_HW_BOARD_NAME  "ESP32-S3 ADF"
#define MICROPY_HW_MCU_NAME    "ESP32-S3"
#endif  /* CONFIG_IDF_TARGET_ESP32P4 */

#define MICROPY_HW_ENABLE_UART_REPL  (1)
#define MICROPY_PY_ADF_LANG          (1)
#define MICROPY_PY_WEAKREF           (1)

// Split heaps reserve 13/512 of a large allocation for GC metadata. With
// finalisers and weakrefs each block needs four bits (1/32 at 16 bytes).
#define MICROPY_BYTES_PER_GC_BLOCK  (32)

#ifdef __cplusplus
}
#endif  /* __cplusplus */
