# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Run host fault injection against the P4 board package's compiled driver sources."""

import argparse
import json
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory


def function(source, name):
    # The released drivers keep the closing brace at column zero. Fail on source
    # changes so that an upgrade also reviews the corresponding workaround.
    match = re.search(rf'^(?:static )?(?:int|void) {name}\([^)]*\)\s*\{{.*?^\}}',
                      source, re.MULTILINE | re.DOTALL)
    if not match:
        raise ValueError(f'Review the compatibility test for {name}')
    return match.group() + '\n'


def run(build):
    fixes = build / 'adf_lang_compat'
    board = fixes / 'esp_board_manager'
    compiled = {Path(entry['file']) for entry in json.loads((build / 'compile_commands.json').read_text())}

    def driver(path):
        if path not in compiled:
            raise ValueError(f'{path} is not in this build. Review the dependency version and fix.')
        return path.read_text()

    sd = driver(board / 'dev_fs_fat_sub_sdmmc.c')
    codec_path, = (path for path in compiled if path.name == 'esp_codec_dev.c')
    functions = function(sd, 'dev_fs_fat_sub_sdmmc_deinit')
    functions += function(driver(codec_path), 'codec_dev_apply_vol_mute')
    with TemporaryDirectory() as tmp:
        out = Path(tmp)
        (out / 'drivers.inc').write_text(functions)
        test = Path(__file__).with_name('driver_faults.c')
        binary = out / 'driver_faults'
        subprocess.run(['cc', '-std=c11', '-g', '-O1', '-Wall', '-Werror', '-no-pie',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', tmp, str(test), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    run(parser.parse_args().build.resolve())
