/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_config_storage.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define WIFI_SERVICE_TEST_STORAGE_CAP  1024

/**
 * @brief  One-shot hook invoked before a primary-slot image is stored
 *
 *         Cleared before it is called, so the hook runs at most once.
 *
 * @param[in]  ctx  Context supplied with the hook. The store does not own it.
 *
 * @return
 *       - ESP_OK  Store the image after the hook returns
 *       - Other   Skip the store and return this error
 */
typedef esp_err_t (*wifi_service_test_storage_write_fn_t)(void *ctx);

/**
 * @brief  In-memory profile store for Wi-Fi service tests
 */
typedef struct {
    uint8_t                               blob[2][WIFI_SERVICE_TEST_STORAGE_CAP];  /*!< Primary and backup images */
    size_t                                len[2];                                  /*!< Image length per slot */
    bool                                  fail_write_primary;                      /*!< Fail a primary write */
    bool                                  fail_write_backup;                       /*!< Fail a backup write */
    bool                                  fail_read_primary;                       /*!< Fail a primary read */
    bool                                  fail_read_backup;                        /*!< Fail a backup read */
    wifi_service_test_storage_write_fn_t  on_primary_write;                        /*!< One-shot primary write hook */
    void                                 *on_primary_write_ctx;                    /*!< Context for that hook */
} wifi_service_test_storage_ctx_t;

void wifi_service_test_storage_reset(wifi_service_test_storage_ctx_t *ctx);
esp_err_t wifi_service_test_storage_open(wifi_service_test_storage_ctx_t *ctx, esp_config_storage_t *out_storage);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
