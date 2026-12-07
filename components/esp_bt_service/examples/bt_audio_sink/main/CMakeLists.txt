# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
idf_component_register(
    SRCS
        "app_main.c"
        "bt_audio_sink_demo.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash console
)
