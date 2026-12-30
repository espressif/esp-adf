/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
 * SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
 */

#pragma once

/* Every binding is declared here; calling one whose CONFIG_ADF_LANG_* option is off fails to link */
#include "adf_lang_agent.h"
#include "adf_lang_board.h"
#include "adf_lang_button.h"
#include "adf_lang_capture.h"
#include "adf_lang_event.h"
#include "adf_lang_ota.h"
#include "adf_lang_player.h"
#include "adf_lang_stream.h"
#include "adf_lang_types.h"
#include "adf_lang_wifi.h"
