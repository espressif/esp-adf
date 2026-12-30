#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail

adf_arduino_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
adf_arduino_work=${ADF_LANG_ARDUINO_WORK:-${adf_arduino_root}/build/adf_lang_arduino}
adf_arduino_board=${ADF_LANG_ARDUINO_BOARD:?Select a board profile}
# Each CI job serves a different archive. Use a unique version so IDE caches
# cannot silently reuse a package for a different board or revision.
adf_arduino_version="0.1.0-ci.${CI_JOB_ID:-$(date +%s)}"
mkdir -p "${adf_arduino_work}"
adf_arduino_work=$(cd "${adf_arduino_work}" && pwd)
: "${IDF_PATH:?Export ESP-IDF v6.1.1 before running this script}"
source "${IDF_PATH}/export.sh"
unset IDF_VERSION
export IDF_CCACHE_ENABLE=1

python - "${adf_arduino_work}" <<'PY'
import hashlib
import os
import pathlib
import tarfile
import urllib.request
import zipfile
import sys

root = pathlib.Path(sys.argv[1])

def download(url, path, checksum=None):
    if not path.exists():
        urllib.request.urlretrieve(url, path)
    if checksum and hashlib.sha256(path.read_bytes()).hexdigest() != checksum:
        raise ValueError('Download checksum mismatch: ' + path.name)

index_url = os.environ.get('ADF_LANG_ARDUINO_INDEX_URL',
                           'https://espressif.github.io/arduino-esp32/package_esp32_index_cn.json')
core_url = os.environ.get(
    'ADF_LANG_ARDUINO_CORE_URL',
    'https://dl.espressif.cn/github_assets/espressif/arduino-esp32/releases/download/4.0.0/esp32-core-4.0.0.zip',
)
index = root / 'package_esp32_index.json'
download(index_url, index)
core = root / 'core.zip'
download(core_url, core, '94529fbcec06457dc84f04ce7e5b374e8a82b51b2bdb23ca9a2a719874350d25')
if not (root / 'esp32-core-4.0.0').exists():
    with zipfile.ZipFile(core) as archive:
        archive.extractall(root)
cli_name = 'arduino-cli_1.6.0_Linux_64bit.tar.gz'
release = 'https://github.com/arduino/arduino-cli/releases/download/v1.6.0/'
archive = root / cli_name
download(release + cli_name, archive, '321ee249f44c78053234fec0f36101092bc6021bf24939e15e0cc2449c5ed250')
if not (root / 'arduino-cli').exists():
    with tarfile.open(archive) as compressed:
        member = compressed.getmember('arduino-cli')
        compressed.extract(member, root, filter='data')
    (root / 'arduino-cli').chmod(0o755)
PY

python "${adf_arduino_root}/tools/arduino/build_sdk.py" \
    --arduino-core "${adf_arduino_work}/esp32-core-4.0.0" \
    --work "${adf_arduino_work}/native" --sdk "${adf_arduino_work}/sdk" \
    --board "${adf_arduino_board}"
adf_config="${adf_arduino_work}/sdk/${adf_arduino_board}/sdkconfig"
python "${adf_arduino_root}/tools/adf_lang/boards.py" --board "${adf_arduino_board}" --sdkconfig "$adf_config"
if [[ "${adf_arduino_board}" == esp32_s3_korvo_2_3 ]]; then
    for feature in IDF_TARGET_ARCH_XTENSA SPIRAM_MODE_OCT ESPTOOLPY_FLASHSIZE_16MB \
                   CAMERA_SENSOR_MOTOR_DETECT_METHOD_STATIC_STORE; do
        grep -qx "CONFIG_${feature}=y" "$adf_config"
    done
fi
if [[ "${adf_arduino_board}" == esp32_p4x_function_ev_board ]]; then
    grep -qx 'CONFIG_ESP_HOSTED_ENABLED=y' "$adf_config"
    python "${adf_arduino_root}/components/adf_lang/test_apps/arduino_ide/run_driver_tests.py" \
        "${adf_arduino_work}/native/${adf_arduino_board}-build"
fi
export ARDUINO_DIRECTORIES_DATA="${adf_arduino_work}/data"
export ARDUINO_DIRECTORIES_DOWNLOADS="${adf_arduino_work}/downloads"
export ARDUINO_DIRECTORIES_USER="${adf_arduino_work}/sketchbook"
adf_arduino_cli="${adf_arduino_work}/arduino-cli"
python "${adf_arduino_root}/tools/arduino/package_boards.py" \
    --arduino-core "${adf_arduino_work}/esp32-core-4.0.0" \
    --sdk "${adf_arduino_work}/sdk" --output "${adf_arduino_work}/dist" \
    --esp32-index "${adf_arduino_work}/package_esp32_index.json" \
    --base-url http://127.0.0.1:18189 --version "${adf_arduino_version}" --board "${adf_arduino_board}" \
    --install-with "${adf_arduino_cli}"
adf_arduino_examples="${ARDUINO_DIRECTORIES_DATA}/packages/esp_adf/hardware/esp32/${adf_arduino_version}/libraries/ESPADF/examples"
python "${adf_arduino_root}/tools/adf_lang/samples.py" --installed "${adf_arduino_examples}"
compile_sketch() {
    local sketch=$1 name
    name=$(basename "$sketch")
    test -s "$sketch/$name.ino"
    "${adf_arduino_cli}" compile --fqbn "esp_adf:esp32:${adf_arduino_board}" \
        --build-path "${adf_arduino_work}/sketches/$name" "$sketch"
}
for adf_arduino_path in "${adf_arduino_examples}"/*/*/; do
    compile_sketch "${adf_arduino_path%/}"
done
adf_arduino_tests="${adf_arduino_root}/components/adf_lang/test_apps/arduino_ide"
compile_sketch "${adf_arduino_tests}/Bindings"
compile_sketch "${adf_arduino_tests}/DeviceCycles"
if [[ "${adf_arduino_board}" == esp32_s31_korvo_1 ]]; then
    grep -qx 'CONFIG_ADF_LANG_BT_AUDIO=y' "$adf_config"
    compile_sketch "${adf_arduino_tests}/LongVideo"
fi
python "${adf_arduino_root}/tools/arduino/test_layout.py" \
    --build "${adf_arduino_work}/sketches/PlayMP4" \
    --sdk "${adf_arduino_work}/sdk/${adf_arduino_board}" \
    --partition-tool "${adf_arduino_work}/esp32-core-4.0.0/tools/gen_esp32part.py"
python "${adf_arduino_root}/tools/ci/package_adf_lang.py" arduino \
    "${adf_arduino_work}/dist" "${adf_arduino_work}/dist"
if [[ -n "${ADF_LANG_ARDUINO_OUT_NAME:-}" ]]; then
    mv "${adf_arduino_work}/dist/esp-adf-arduino.zip" \
        "${adf_arduino_work}/dist/${ADF_LANG_ARDUINO_OUT_NAME}"
fi
