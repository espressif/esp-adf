# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

# Patch only known dependency releases in the build tree. Keep the originals intact.
function(adf_lang_patch_source component version relative)
    set(name "espressif__${component}")
    idf_build_get_property(components BUILD_COMPONENTS)
    if(NOT name IN_LIST components)
        return()
    endif()
    idf_component_get_property(dir ${name} COMPONENT_DIR)
    idf_component_get_property(lib ${name} COMPONENT_LIB)
    get_target_property(sources ${lib} SOURCES)
    set(source "${dir}/${relative}")
    if(NOT source IN_LIST sources OR NOT EXISTS "${dir}/.component_hash")
        return()
    endif()
    file(STRINGS "${dir}/idf_component.yml" release REGEX "^version:")
    string(REGEX REPLACE "^version:[ \t]*\"?([^\"]+)\"?$" "\\1" found_version "${release}")
    if(NOT found_version IN_LIST version)
        message(STATUS "adf_lang: review ${relative} workaround for ${component} ${release}")
        return()
    endif()

    adf_lang_patch_copy("${lib}" "${component}" "${found_version}" "${source}")
endfunction()

function(adf_lang_patch_copy lib component version source)
    get_target_property(sources ${lib} SOURCES)
    get_filename_component(filename "${source}" NAME)
    get_filename_component(stem "${source}" NAME_WE)
    set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${stem}.patch")
    set(work "${CMAKE_BINARY_DIR}/adf_lang_compat/${component}")
    file(MAKE_DIRECTORY "${work}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}" "${source}")
    configure_file("${source}" "${work}/${filename}" COPYONLY)
    find_package(Git REQUIRED)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${CMAKE_BINARY_DIR}"
                "${GIT_EXECUTABLE}" apply --no-index "${patch}"
        WORKING_DIRECTORY "${work}" COMMAND_ERROR_IS_FATAL ANY)
    list(REMOVE_ITEM sources "${source}")
    list(APPEND sources "${work}/${filename}")
    set_property(TARGET ${lib} PROPERTY SOURCES "${sources}")
    message(STATUS "adf_lang: applied ${component} ${version} compatibility fix to ${filename}")
endfunction()

function(adf_lang_dependency_fixes)
    if(CONFIG_ESP_BOARD_ESP32_S3_KORVO_2_3 AND CONFIG_CAM_CTRL_DVP_ENABLE)
        adf_lang_patch_source(esp_cam_sensor 2.6.0 src/driver_dvp/esp_cam_ctlr_dvp_cam.c)
        if(TARGET __idf_espressif__esp_cam_sensor)
            target_compile_definitions(__idf_espressif__esp_cam_sensor PRIVATE
                DVP_GPIO_ISR_PREINSTALLED=$<BOOL:${ADF_LANG_MICROPY_TARGET}>)
        endif()
    endif()
    if(CONFIG_IDF_TARGET_ESP32S31 AND CONFIG_ADF_LANG_PLAYER_VIDEO)
        adf_lang_patch_source(gmf_video 1.2.0 src/esp_gmf_video_dec.c)
    endif()
    if(NOT (CONFIG_ESP_BOARD_ESP32_P4_FUNCTION_EV_BOARD OR CONFIG_ESP_BOARD_ESP32_P4X_FUNCTION_EV_BOARD)
       OR NOT CONFIG_ESP_BOARD_DEV_FS_FAT_SUB_SDMMC_SUPPORT)
        return()
    endif()
    # IDF 6.0 through 6.0.2 allocate a second controller when SDIO already owns slot 1.
    if(IDF_VERSION_MAJOR EQUAL 6 AND IDF_VERSION_MINOR EQUAL 0 AND IDF_VERSION_PATCH LESS_EQUAL 2 AND
       CONFIG_ESP_HOSTED_SDIO_SLOT_1)
        idf_component_get_property(lib esp_driver_sdmmc COMPONENT_LIB)
        idf_component_get_property(dir esp_driver_sdmmc COMPONENT_DIR)
        set(source "${dir}/legacy/src/sdmmc_host.c")
        file(SHA256 "${source}" digest)
        if(digest STREQUAL "556d6649ec05a2d69926990633a03a85d1369e66ffeac8d8a1f08ee60bb0d91b")
            adf_lang_patch_copy("${lib}" esp_driver_sdmmc "6.0.${IDF_VERSION_PATCH}" "${source}")
            target_include_directories(${lib} PRIVATE "${dir}/legacy/src")
        else()
            message(WARNING "adf_lang: unexpected SDMMC host SHA256 ${digest} on IDF 6.0.${IDF_VERSION_PATCH}. "
                            "Skipped the shared-controller fix. Verify concurrent P4 SD card and ESP-Hosted Wi-Fi use.")
        endif()
    endif()
    # IDF 6.1.1 disables the P4 slot outputs but does not release its D3 GPIO reservation.
    if(IDF_VERSION_MAJOR EQUAL 6 AND IDF_VERSION_MINOR EQUAL 1 AND IDF_VERSION_PATCH EQUAL 1)
        adf_lang_patch_source(esp_board_manager "1.0.0-beta1;1.0.0-beta2" devices/dev_fs_fat/dev_fs_fat_sub_sdmmc.c)
    endif()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL adf_lang_dependency_fixes)
