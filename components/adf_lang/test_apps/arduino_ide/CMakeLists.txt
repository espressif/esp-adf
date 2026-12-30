cmake_minimum_required(VERSION 3.16)

# CI selects sdkconfig.ci.*. A standalone build uses the audio smoke profile.
if(NOT SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS sdkconfig.defaults sdkconfig.ci.smoke)
endif()
set(board_defaults "${CMAKE_CURRENT_LIST_DIR}/components/gen_bmgr_codes/board_manager.defaults")
if(EXISTS "${board_defaults}" AND NOT board_defaults IN_LIST SDKCONFIG_DEFAULTS)
    list(PREPEND SDKCONFIG_DEFAULTS "${board_defaults}")
endif()

add_compile_options(-Wno-error=missing-field-initializers)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(adf_arduino_bindings)
