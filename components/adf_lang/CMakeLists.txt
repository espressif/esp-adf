set(srcs
    "src/adf_lang_core.c"
    "src/adf_lang_event.c"
    "src/adf_lang_operation.c"
    "src/adf_lang_board.c"
    "src/adf_lang_media.c"
)

if(CONFIG_ADF_LANG_AGENT)
    list(APPEND srcs "src/adf_lang_agent.c")
endif()
if(CONFIG_ADF_LANG_BUTTON)
    list(APPEND srcs "src/adf_lang_button.c")
endif()
if(CONFIG_ADF_LANG_PLAYER)
    list(APPEND srcs "src/adf_lang_player.c")
endif()
if(CONFIG_ADF_LANG_CAPTURE)
    list(APPEND srcs "src/adf_lang_capture.c")
endif()
if(CONFIG_ADF_LANG_CAPTURE_VIDEO AND CONFIG_ADF_LANG_PLAYER_VIDEO)
    list(APPEND srcs "src/adf_lang_camera.c")
endif()
if(CONFIG_ADF_LANG_PLAYLIST)
    list(APPEND srcs "src/adf_lang_playlist.c")
endif()
if(CONFIG_ADF_LANG_RTSP OR CONFIG_ADF_LANG_RTMP OR CONFIG_ADF_LANG_SIP)
    list(APPEND srcs "src/adf_lang_stream.c")
endif()
if(CONFIG_ADF_LANG_WIFI)
    list(APPEND srcs "src/adf_lang_wifi.c")
endif()
if(CONFIG_ADF_LANG_OTA)
    list(APPEND srcs "src/adf_lang_ota.c")
endif()

# Service components come from idf_component.yml; only IDF components are listed here.
idf_component_register(
    SRCS              ${srcs}
    INCLUDE_DIRS      "include" "arduino"
    PRIV_INCLUDE_DIRS "private_inc"
    PRIV_REQUIRES     pthread nvs_flash esp_netif esp_timer app_update
)

# Report the binding revision, even when the parent application is MicroPython.
idf_component_get_property(adf_lang_version ${COMPONENT_NAME} COMPONENT_VERSION)
execute_process(COMMAND git describe --always --dirty --exclude "*"
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                OUTPUT_VARIABLE adf_lang_revision OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT adf_lang_revision)
    set(adf_lang_revision "unknown")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    ADF_LANG_VERSION="${adf_lang_version}" ADF_LANG_REVISION="${adf_lang_revision}")

include(compat/dependencies.cmake)
