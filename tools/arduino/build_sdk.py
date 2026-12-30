#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Build reproducible native SDK profiles for the ADF Arduino board package."""

import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'adf_lang'))
from boards import arduino_profiles

from export_sdk import export


def sdk_defaults(repo, target):
    inputs = (repo / 'tools/arduino/sdkconfig.defaults',
              repo / 'components/adf_lang/sdkconfig.features',
              repo / f'components/adf_lang/test_apps/sdkconfig.defaults.{target}')
    values = {}
    for path in inputs:
        for line in path.read_text().splitlines():
            match = re.fullmatch(r'(CONFIG_\w+)=(.+)|# (CONFIG_\w+) is not set', line)
            if not match:
                continue
            key, value = match[1] or match[3], match[2] or 'n'
            if values.setdefault(key, value) != value:
                raise ValueError(f'Conflicting SDK setting {key} in {path}')
    return ''.join(f'{key}={value}\n' for key, value in values.items())


def build(args):
    repo = pathlib.Path(__file__).resolve().parents[2]
    idf = pathlib.Path(os.environ['IDF_PATH']).resolve()
    version = subprocess.check_output([sys.executable, str(idf / 'tools/idf.py'), '--version'], text=True)
    if 'ESP-IDF v6.1.1' not in version:
        raise ValueError('Export the ESP-IDF v6.1.1 environment before building this package')
    if 'version=4.0.0\n' not in (args.arduino_core / 'platform.txt').read_text():
        raise ValueError('Arduino core 4.0.0 source is required')
    boards = arduino_profiles(args.board)
    for board in boards:
        app = args.work / board['id']
        main = app / 'main'
        main.mkdir(parents=True, exist_ok=True)
        (app / 'CMakeLists.txt').write_text(
            'cmake_minimum_required(VERSION 3.16)\n'
            'include($ENV{IDF_PATH}/tools/cmake/project.cmake)\n'
            'project(adf_arduino_sdk)\n'
        )
        (main / 'CMakeLists.txt').write_text('idf_component_register(SRCS "app_main.c" INCLUDE_DIRS ".")\n')
        (main / 'app_main.c').write_text('/* SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD\n * SPDX-License-Identifier: Apache-2.0 */\n\nvoid app_main(void) {}\n')
        target = board['target']
        with (main / 'idf_component.yml').open('w') as manifest:
            manifest.write('dependencies:\n  idf: ">=6.1.1"\n  espressif/esp_board_manager: "~1.0.0-beta1"\n')
            # Resolve the shared Bluetooth hub once for Wi-Fi, BT service and BT audio.
            local = ['adf_lang', 'esp_bt_hub'] if target == 'esp32s31' else ['adf_lang']
            for name in local:
                path = repo / 'components' / name
                manifest.write(f'  espressif/{name}:\n    version: "*"\n    override_path: "{path}"\n')
            if target == 'esp32p4':
                manifest.write('  espressif/esp_hosted: "2.13.1"\n')
        config = app / 'components/arduino_config'
        config.mkdir(parents=True, exist_ok=True)
        (config / 'CMakeLists.txt').write_text('idf_component_register()\n')
        shutil.copy2(args.arduino_core / 'Kconfig.projbuild', config / 'Kconfig.projbuild')
        defaults = sdk_defaults(repo, target)
        (app / 'sdkconfig.defaults').write_text(defaults)
        layout = os.getenv('ADF_LANG_OTA_LAYOUT', 'factory')
        if layout not in ('factory', 'dual'):
            raise ValueError('ADF_LANG_OTA_LAYOUT must be factory or dual')
        table = (repo / 'components/adf_lang/partitions_ota.csv' if layout == 'dual'
                 else pathlib.Path(__file__).with_name('partitions.csv'))
        shutil.copy2(table, app / 'partitions.csv')
        directory = args.work / (board['id'] + '-build')
        command = [sys.executable, str(idf / 'tools/idf.py'), '-C', str(app), '-B', str(directory), '-DIDF_TARGET=' + target]
        subprocess.run(command + ['bmgr', '-b', board['id']], check=True)
        subprocess.run(command + ['build'], check=True)
        export(directory, args.sdk / board['id'], repo, idf)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--arduino-core', type=pathlib.Path, required=True)
    parser.add_argument('--work', type=pathlib.Path, required=True)
    parser.add_argument('--sdk', type=pathlib.Path, required=True)
    parser.add_argument('--board', action='append')
    build(parser.parse_args())


if __name__ == '__main__':
    main()
