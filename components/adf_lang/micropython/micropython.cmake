add_library(usermod_adf_lang INTERFACE)

target_sources(usermod_adf_lang INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/mod_adf.c
    ${CMAKE_CURRENT_LIST_DIR}/adf_mp_sd.c
)
if(ADF_MP_PATCHED_PORT_MAIN)
    set_source_files_properties(${MICROPY_PORT_DIR}/main.c PROPERTIES HEADER_FILE_ONLY TRUE)
    target_sources(usermod_adf_lang INTERFACE
        ${ADF_MP_PATCHED_PORT_MAIN}
    )
endif()

target_include_directories(usermod_adf_lang INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/../include
    ${CMAKE_CURRENT_LIST_DIR}/port
)

target_compile_definitions(usermod_adf_lang INTERFACE
    ESP_PLATFORM=1
)

idf_component_get_property(bmgr_lib espressif__esp_board_manager COMPONENT_LIB)
target_link_libraries(usermod_adf_lang INTERFACE ${bmgr_lib})
target_link_libraries(usermod INTERFACE usermod_adf_lang)

# MicroPython compiles lib/oofatfs. esp_board_manager's SD card driver links
# IDF fatfs, and both export f_open and the rest. Rename the IDF copies inside
# libfatfs.a; vfs code in that archive follows the new names, oofatfs keeps the
# original ones. Runs after project() so the fatfs and elf targets exist.
function(_adf_lang_rename_idf_fatfs)
    idf_component_get_property(_fatfs_lib fatfs COMPONENT_LIB)
    set(_syms
        f_chmod f_close f_closedir f_getfree f_lseek f_mkdir f_mkfs f_mount
        f_open f_opendir f_read f_readdir f_rename f_stat f_sync f_truncate
        f_unlink f_utime f_write get_fattime)
    set(_args)
    foreach(_sym IN LISTS _syms)
        list(APPEND _args --redefine-sym ${_sym}=idf_${_sym})
    endforeach()
    add_custom_target(adf_lang_rename_fatfs
        COMMAND ${CMAKE_OBJCOPY} ${_args} $<TARGET_FILE:${_fatfs_lib}>
        DEPENDS ${_fatfs_lib}
        VERBATIM)
    if(TARGET micropython.elf)
        add_dependencies(micropython.elf adf_lang_rename_fatfs)
    endif()
endfunction()
cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _adf_lang_rename_idf_fatfs)
