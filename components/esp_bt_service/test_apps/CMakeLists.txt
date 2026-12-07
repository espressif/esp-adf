# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT
cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/.."
    ${EXTRA_COMPONENT_DIRS}
)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp_bt_service_test_app)
