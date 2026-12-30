#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0
"""Run each ADF language Python suite once, with isolated imports."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
TESTS = ROOT / 'components/adf_lang/test_apps'


def run(*args):
    print('Running', *args, flush=True)
    subprocess.run([sys.executable, '-B', *args], cwd=ROOT, check=True)


if __name__ == '__main__':
    run('-m', 'unittest', 'discover', '-s', 'tools/adf_lang')
    run('tools/ci/test_package_adf_lang.py')
    run(TESTS / 'micropython/test_adf_api.py')
    run(TESTS / 'micropython/test_mod_adf_contract.py')
    run('-m', 'unittest', 'discover', '-s', TESTS / 'arduino_ide', '-p', 'test_check_media_log.py')
