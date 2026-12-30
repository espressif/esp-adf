#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

set -euo pipefail

adf_project_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
adf_mp_revision=424cb8d7a61bf4f7e37bd64bf3d7edc1897cc8b3
adf_mp_source=${ADF_LANG_MP_SOURCE:-${adf_project_root}/build/adf_lang_micropython/source}
adf_mp_build=${ADF_LANG_MP_BUILD:-${adf_project_root}/build/adf_lang_micropython/firmware}
adf_mp_bootstrap=${adf_mp_build}/board-bootstrap
adf_mp_target=${ADF_LANG_MP_TARGET:-esp32s3}
adf_mp_board=$(python3 "${adf_project_root}/tools/adf_lang/boards.py" \
    --micropython-target "${adf_mp_target}" --board "${ADF_LANG_MP_BOARD:-}")
adf_mp_cmake_args="-DADF_LANG_MICROPY_EXTRA_SDKCONFIG=${adf_project_root}/components/adf_lang/sdkconfig.features"

: "${IDF_PATH:?Export the ESP-IDF environment before running this script}"
source "${IDF_PATH}/export.sh"
# The repository's SDK fetch helper exports the git ref (e.g. v5.5.3).
# Component Manager expects a numeric version; let it query the actual SDK.
unset IDF_VERSION

if [[ ! -d "${adf_mp_source}/.git" ]]; then
    mkdir -p "${adf_mp_source}"
    git -C "${adf_mp_source}" init
    git -C "${adf_mp_source}" remote add origin https://github.com/micropython/micropython.git
    git -C "${adf_mp_source}" fetch --depth 1 origin "${adf_mp_revision}"
    git -C "${adf_mp_source}" checkout --detach FETCH_HEAD
fi
if [[ "$(git -C "${adf_mp_source}" rev-parse HEAD)" != "${adf_mp_revision}" ]]; then
    echo "MicroPython checkout must be at ${adf_mp_revision}" >&2
    exit 1
fi

mkdir -p "${adf_mp_bootstrap}/main"
cat > "${adf_mp_bootstrap}/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(adf_lang_board_bootstrap)
EOF
cat > "${adf_mp_bootstrap}/main/CMakeLists.txt" <<'EOF'
idf_component_register(SRCS "main.c")
EOF
cat > "${adf_mp_bootstrap}/main/main.c" <<'EOF'
void app_main(void) {}
EOF
cat > "${adf_mp_bootstrap}/main/idf_component.yml" <<'EOF'
dependencies:
  espressif/esp_board_manager: "~1.0.0-beta1"
EOF

idf.py -C "${adf_mp_bootstrap}" "-DIDF_TARGET=${adf_mp_target}" bmgr -b "${adf_mp_board}"
mkdir -p "${adf_mp_source}/ports/esp32/components" "${adf_mp_source}/ports/esp32/managed_components"
cp -a "${adf_mp_bootstrap}/components/gen_bmgr_codes" "${adf_mp_source}/ports/esp32/components/"
cp -a "${adf_mp_bootstrap}/managed_components/espressif__esp_boards" "${adf_mp_source}/ports/esp32/managed_components/"

make -C "${adf_mp_source}/mpy-cross" -j5
idf.py -C "${adf_mp_source}/ports/esp32" -B "${adf_mp_build}/submodules" \
    -DSDKCONFIG="${adf_mp_build}/submodules/sdkconfig" \
    -DMICROPY_BOARD=ADF -DMICROPY_BOARD_DIR="${adf_project_root}/components/adf_lang/micropython/board" \
    "-DIDF_TARGET=${adf_mp_target}" "-DADF_LANG_MICROPY_TARGET=${adf_mp_target}" \
    "${adf_mp_cmake_args}" -DUPDATE_SUBMODULES=1 reconfigure
idf.py -C "${adf_mp_source}/ports/esp32" -B "${adf_mp_build}" \
    -DSDKCONFIG="${adf_mp_build}/sdkconfig" \
    -DMICROPY_BOARD=ADF -DMICROPY_BOARD_DIR="${adf_project_root}/components/adf_lang/micropython/board" \
    "-DIDF_TARGET=${adf_mp_target}" "-DADF_LANG_MICROPY_TARGET=${adf_mp_target}" \
    "${adf_mp_cmake_args}" build
test -s "${adf_mp_build}/micropython.bin"
python "${adf_project_root}/tools/adf_lang/boards.py" --board "${adf_mp_board}" --sdkconfig "${adf_mp_build}/sdkconfig"
python "${adf_project_root}/tools/adf_lang/samples.py" > "${adf_mp_build}/starters.txt"
while IFS=/ read -r category demo; do
    script="${adf_project_root}/adf_examples/lang/$category/$demo/$demo.py"
    "${adf_mp_source}/mpy-cross/build/mpy-cross" -o "${adf_mp_build}/$demo.mpy" "$script"
    test -s "${adf_mp_build}/$demo.mpy"
done < "${adf_mp_build}/starters.txt"
for test in test_mp_boundaries test_mp_lifecycle test_ota_layout; do
    "${adf_mp_source}/mpy-cross/build/mpy-cross" -o "${adf_mp_build}/$test.mpy" \
        "${adf_project_root}/components/adf_lang/test_apps/micropython/$test.py"
done
python "${adf_project_root}/tools/ci/package_adf_lang.py" micropython \
    "${adf_mp_build}" "${adf_mp_build}/dist"
