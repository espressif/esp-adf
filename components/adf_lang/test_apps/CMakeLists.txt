cmake_minimum_required(VERSION 3.16)

# CI passes Board Manager defaults last, using the shared Function EV profile for rev 1.x.
# Keep the rev 3.1 minimum required by the P4 audio libraries.
if(IDF_TARGET STREQUAL "esp32p4" AND SDKCONFIG_DEFAULTS)
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults.esp32p4")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(adf_lang_test)
