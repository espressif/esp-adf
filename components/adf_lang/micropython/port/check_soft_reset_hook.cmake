# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

if(NOT DEFINED PORT_MAIN OR NOT EXISTS "${PORT_MAIN}")
    message(FATAL_ERROR "PORT_MAIN must name the MicroPython ESP32 main.c")
endif()
if(NOT DEFINED OUTPUT_MAIN)
    message(FATAL_ERROR "OUTPUT_MAIN must name the generated port source")
endif()

file(READ "${PORT_MAIN}" _port_source)
set(_hook_include
"#if MICROPY_PY_ADF_LANG
#include \"adf_mp_port.h\"
#endif
")
set(_hook_call
"    #if MICROPY_PY_ADF_LANG
    adf_mp_soft_reset_cleanup();
    #endif

")

string(FIND "${_port_source}" "adf_mp_soft_reset_cleanup();" _existing_hook)
if(_existing_hook EQUAL -1)
    set(_include_anchor "#include \"py/mphal.h\"\n")
    string(FIND "${_port_source}" "${_include_anchor}" _include_position)
    if(_include_position EQUAL -1)
        message(FATAL_ERROR "Unsupported MicroPython ESP32 main.c: py/mphal.h include anchor is missing.")
    endif()
    string(REPLACE
        "${_include_anchor}"
        "${_include_anchor}${_hook_include}"
        _port_source
        "${_port_source}")

    set(_sweep_anchor "    gc_sweep_all();")
    string(FIND "${_port_source}" "${_sweep_anchor}" _sweep_position)
    if(_sweep_position EQUAL -1)
        message(FATAL_ERROR "Unsupported MicroPython ESP32 main.c: gc_sweep_all() anchor is missing.")
    endif()
    string(REPLACE
        "${_sweep_anchor}"
        "${_hook_call}${_sweep_anchor}"
        _port_source
        "${_port_source}")
endif()

string(FIND "${_port_source}" "adf_mp_soft_reset_cleanup();" _hook_position)
string(FIND "${_port_source}" "gc_sweep_all();" _sweep_position)
string(FIND "${_port_source}" "#include \"adf_mp_port.h\"" _header_position)
if(_header_position EQUAL -1 OR _hook_position EQUAL -1 OR _sweep_position EQUAL -1)
    message(FATAL_ERROR "Generated MicroPython port source is missing the ADF cleanup hook")
endif()
if(_hook_position GREATER _sweep_position)
    message(FATAL_ERROR "ADF cleanup hook must run before gc_sweep_all()")
endif()

file(WRITE "${OUTPUT_MAIN}" "${_port_source}")
