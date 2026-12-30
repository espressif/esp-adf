# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

set(_adf_port_manifest "${CMAKE_SOURCE_DIR}/main/idf_component.yml")
set(_adf_main "${CMAKE_BINARY_DIR}/adf_port/main")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_adf_port_manifest}")
file(READ "${_adf_port_manifest}" _adf_manifest)
string(REGEX REPLACE "(  espressif/esp_hosted:[^:]*rules:[^:]*if:[^:]*version: )\"2\\.7\\.0\""
       "\\1\"2.13.1\"" _adf_p4_manifest "${_adf_manifest}")
if(_adf_manifest STREQUAL _adf_p4_manifest)
    message(FATAL_ERROR "Recheck the pinned MicroPython esp_hosted version for P4")
endif()
file(MAKE_DIRECTORY "${_adf_main}")
file(WRITE "${_adf_main}/idf_component.yml" "${_adf_p4_manifest}")
file(WRITE "${_adf_main}/CMakeLists.txt" "include(\"${CMAKE_SOURCE_DIR}/esp32_common.cmake\")\n")
list(APPEND EXTRA_COMPONENT_DIRS "${_adf_main}")
