cmake_minimum_required(VERSION 3.16)

set(SUPPORTED_TARGETS esp32s3 esp32s31 esp32p4)

if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS
        "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    )
endif()

set(EXTRA_COMPONENT_DIRS "")
if(EXISTS "$ENV{IDF_PATH}/tools/unit-test-app/components")
    list(APPEND EXTRA_COMPONENT_DIRS "$ENV{IDF_PATH}/tools/unit-test-app/components")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp_llm_xiaozhi_test_app)
