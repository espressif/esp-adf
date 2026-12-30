/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

#include "py/obj.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

MP_DECLARE_CONST_FUN_OBJ_2(adf_sd_open_obj);
MP_DECLARE_CONST_FUN_OBJ_1(adf_sd_list_obj);
MP_DECLARE_CONST_FUN_OBJ_1(adf_sd_stat_obj);
MP_DECLARE_CONST_FUN_OBJ_1(adf_sd_remove_obj);
MP_DECLARE_CONST_FUN_OBJ_2(adf_sd_rename_obj);
MP_DECLARE_CONST_FUN_OBJ_0(adf_sd_close_files_obj);

/**
 * @brief  Close surviving files before releasing the SD device on soft reset
 */
void adf_mp_sd_close_all(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
