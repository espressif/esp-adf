# ESP32-S3 / ESP32-P4 board definition for the adf_lang MicroPython firmware.
# From the ADF checkout with ESP-IDF 5.5, generate the board and build with
#   ADF_LANG_MP_TARGET=esp32p4 bash tools/ci/build_adf_lang_micropython.sh

set(ADF_LANG_MICROPY_TARGET esp32s3 CACHE STRING "ADF MicroPython chip target")
if(NOT ADF_LANG_MICROPY_TARGET MATCHES "^(esp32s3|esp32p4)$")
    message(FATAL_ERROR "Unsupported ADF MicroPython target: ${ADF_LANG_MICROPY_TARGET}")
endif()
include(boards/mpconfigboard_${ADF_LANG_MICROPY_TARGET}_common.cmake)

# Xiaozhi compares dotted numeric versions. A shallow checkout only has a Git hash.
foreach(part MAJOR MINOR MICRO)
    file(STRINGS "${CMAKE_SOURCE_DIR}/../../py/mpconfig.h" line REGEX "^#define MICROPY_VERSION_${part} +[0-9]+")
    string(REGEX MATCH "[0-9]+" mp_${part} "${line}")
endforeach()
set(PROJECT_VER "${mp_MAJOR}.${mp_MINOR}.${mp_MICRO}")

get_filename_component(ADF_COMPONENTS "${MICROPY_BOARD_DIR}/../../.." ABSOLUTE)

set(ADF_MP_PATCHED_PORT_MAIN "${CMAKE_BINARY_DIR}/adf_mp_esp32_main.c"
    CACHE INTERNAL "Generated ESP32 port source with ADF soft-reset cleanup")
execute_process(
    COMMAND ${CMAKE_COMMAND}
        -DPORT_MAIN=${CMAKE_CURRENT_SOURCE_DIR}/main.c
        -DOUTPUT_MAIN=${ADF_MP_PATCHED_PORT_MAIN}
        -P ${MICROPY_BOARD_DIR}/../port/check_soft_reset_hook.cmake
    RESULT_VARIABLE _ADF_PORT_PATCH_RESULT
)
if(NOT _ADF_PORT_PATCH_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to integrate ADF cleanup into the MicroPython ESP32 soft-reset path")
endif()
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/main.c PROPERTIES HEADER_FILE_ONLY TRUE)

list(REMOVE_ITEM SDKCONFIG_DEFAULTS boards/sdkconfig.spiram_quad)
set(_ADF_PART_DEFAULTS "${CMAKE_BINARY_DIR}/sdkconfig.adf_partition")
set(_ADF_TABLE "${MICROPY_BOARD_DIR}/partitions.csv")
if("$ENV{ADF_LANG_OTA_LAYOUT}" STREQUAL "dual")
    set(_ADF_TABLE "${ADF_COMPONENTS}/adf_lang/partitions_ota.csv")
elseif(NOT "$ENV{ADF_LANG_OTA_LAYOUT}" MATCHES "^(factory|)$")
    message(FATAL_ERROR "ADF_LANG_OTA_LAYOUT must be factory or dual")
endif()
file(WRITE "${_ADF_PART_DEFAULTS}"
"CONFIG_PARTITION_TABLE_CUSTOM=y\nCONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"${_ADF_TABLE}\"\n")
# The port concatenates these files and the last assignment wins. sdkconfig.base
# selects 4 MB flash and turns the certificate bundle off, so the Korvo-2
# settings are appended after it. board_manager.defaults is not picked up by
# the port on its own; it enables the codec esp_audio_capture_service includes.
# Place it last so it has the priority the board manager documents.
set(_BMGR_DEFAULTS "${CMAKE_SOURCE_DIR}/components/gen_bmgr_codes/board_manager.defaults")
if(NOT EXISTS "${_BMGR_DEFAULTS}")
    message(FATAL_ERROR
        "Missing ${_BMGR_DEFAULTS}. Run `idf.py ... bmgr -b <board_name>` "
        "before building the MicroPython firmware.")
endif()
if(ADF_LANG_MICROPY_TARGET STREQUAL "esp32s3")
    list(APPEND SDKCONFIG_DEFAULTS boards/sdkconfig.240mhz boards/sdkconfig.spiram_oct)
endif()
list(APPEND SDKCONFIG_DEFAULTS
    ${_ADF_PART_DEFAULTS}
    ${MICROPY_BOARD_DIR}/sdkconfig.adf
)
if(ADF_LANG_MICROPY_TARGET STREQUAL "esp32p4")
    list(APPEND SDKCONFIG_DEFAULTS ${MICROPY_BOARD_DIR}/sdkconfig.adf_p4)
endif()
if(ADF_LANG_MICROPY_EXTRA_SDKCONFIG)
    list(APPEND SDKCONFIG_DEFAULTS ${ADF_LANG_MICROPY_EXTRA_SDKCONFIG})
endif()
list(APPEND SDKCONFIG_DEFAULTS ${_BMGR_DEFAULTS})

# Only the bindings and their manifest dependencies. The whole components tree would register the local
# esp_codec_dev 1.6.2 and hide the 2.x release esp_board_manager requires.
set(EXTRA_COMPONENT_DIRS ${ADF_COMPONENTS}/adf_lang)
if(ADF_LANG_MICROPY_TARGET STREQUAL "esp32p4")
    # The pinned MicroPython port requests ESP-Hosted 2.7.0, whose STA_START
    # callback allocates a second, asynchronous connect request on every open.
    # Give IDF an out-of-tree main manifest. Leave the port checkout untouched.
    include(${MICROPY_BOARD_DIR}/p4_main.cmake)
endif()
list(APPEND IDF_COMPONENTS adf_lang)
set(USER_C_MODULES ${ADF_COMPONENTS}/adf_lang/micropython/micropython.cmake)
set(MICROPY_FROZEN_MANIFEST ${MICROPY_BOARD_DIR}/manifest.py)
