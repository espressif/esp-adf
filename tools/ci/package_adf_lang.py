# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Build self-contained ADF starter archives from the tested CI outputs."""

import argparse
import json
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/adf_lang'))
sys.path.insert(0, str(ROOT / 'tools/arduino'))
from validate_layout import DUAL_PARTITIONS, check_otadata, check_table
from boards import micropython_profile

from samples import digest, inventory, write_archive

INDEX = 'package_esp_adf_index.json'
CN_INDEX = 'package_esp_adf_index_cn.json'


def check_arduino_url(url, archive):
    if url == 'http://127.0.0.1:18189/' + archive:
        return
    pattern = r'https://[A-Za-z0-9.-]+(?:/[\w.+%-]+)+/' + re.escape(archive)
    if not re.fullmatch(pattern, url):
        raise ValueError(f'Invalid Arduino package URL: {url}')


def arduino_files(build):
    index = build / INDEX
    platform = json.loads(index.read_text())['packages'][0]['platforms'][0]
    archive = platform['archiveFileName']
    if not re.fullmatch(r'esp-adf-[\w.+-]+\.tar\.gz', archive):
        raise ValueError('Invalid Arduino archive name')
    check_arduino_url(platform['url'], archive)
    checksum = 'SHA-256:' + digest(build / archive)
    if platform['checksum'] != checksum:
        raise ValueError('Arduino archive checksum mismatch')
    files = {INDEX: index, archive: build / archive}
    cn_index = build / CN_INDEX
    if cn_index.exists():
        cn_platform = json.loads(cn_index.read_text())['packages'][0]['platforms'][0]
        if cn_platform['archiveFileName'] != archive or cn_platform['checksum'] != checksum:
            raise ValueError('China-mirror Arduino index archive or checksum mismatch')
        check_arduino_url(cn_platform['url'], archive)
        files[CN_INDEX] = cn_index
    boards = [b['name'] for b in platform['boards']]
    return 'arduino', '\n'.join(boards), files


# Match the complete ADF MicroPython layout, including the areas preserved
# during an update. Check the actual binary table, not just flasher_args.
PARTITIONS = (
    (1, 2, 0x9000, 0x6000, b'nvs'),
    (1, 1, 0xf000, 0x1000, b'phy_init'),
    (0, 0, 0x10000, 0x770000, b'factory'),
    (1, 0x82, 0x780000, 0x80000, b'model'),
    (1, 0x81, 0x800000, 0x800000, b'vfs'),
)


def validate_layout(files, boot, dual):
    parts = PARTITIONS[:2] + DUAL_PARTITIONS if dual else PARTITIONS
    check_table(files['partition_table/partition-table.bin'].read_bytes(), parts, 'MicroPython partition table')
    if dual:
        check_otadata(files['ota_data_initial.bin'].read_bytes())
    limits = {'bootloader/bootloader.bin': 0x8000 - boot, 'micropython.bin': parts[3 if dual else 2][3]}
    for name, limit in limits.items():
        if not 0 < files[name].stat().st_size <= limit:
            raise ValueError(f'Image outside partition bounds: {name}')


def micropython_files(build):
    config = (build / 'sdkconfig').read_text()
    board = re.search(r'^CONFIG_ESP_BOARD_NAME="([a-zA-Z0-9_-]+)"$', config, re.M)
    target = re.search(r'^CONFIG_IDF_TARGET="([a-z0-9]+)"$', config, re.M)
    if not board or not target:
        raise ValueError('Missing board or unsupported MicroPython target')
    board, target = board[1], target[1]
    profile = micropython_profile(target, board)
    boot = profile['boot_offset']
    args = json.loads((build / 'flasher_args.json').read_text())
    if args['extra_esptool_args']['chip'] != target:
        raise ValueError('Firmware target mismatch')
    files = {'flash_args': build / 'flash_args'}
    lines = files['flash_args'].read_text().splitlines()
    images = args['flash_files']
    # These are the only regions the ADF board profile programs. Reject a
    # partial or stale build before it can overwrite an unrelated partition.
    dual = 'ota_data_initial.bin' in images.values()
    expected = {
        boot: 'bootloader/bootloader.bin',
        '0x8000': 'partition_table/partition-table.bin',
        '0x20000' if dual else '0x10000': 'micropython.bin',
        '0xe20000' if dual else '0x780000': 'srmodels/srmodels.bin',
    }
    if dual:
        expected['0x18000'] = 'ota_data_initial.bin'
    if images != expected or sorted(line.split() for line in lines[1:]) != sorted(map(list, images.items())):
        raise ValueError('Inconsistent flash image list')

    def settings(items):
        if len(items) % 2:
            raise ValueError('Missing flash setting value')
        return sorted(zip(items[::2], items[1::2]))

    if settings(lines[0].split()) != settings(args['write_flash_args']):
        raise ValueError('Inconsistent flash settings')
    for filename in images.values():
        path = build / filename
        if build not in path.resolve().parents:
            raise ValueError('Invalid flash image path')
        files[filename] = path
    validate_layout(files, int(boot, 0), dual)
    model = files['srmodels/srmodels.bin'].read_bytes()
    if not 160 < len(model) <= 0x80000 or model[4:36].rstrip(b'\0') != b'wn9_hilexin':
        raise ValueError('Missing or invalid WakeNet model')
    command = f'esptool --chip {target} --port PORT -b 921600 write-flash @flash_args'
    name = 'micropython-' + board
    if dual:
        name += '-ota'
        command = 'Back up VFS before installing the dual-slot layout.\n' + command
    return name, board + '\n' + profile['name'] + '\n' + command, files


def package(kind, build, output):
    build = build.resolve()
    samples = inventory(ROOT)
    name, info, files = (arduino_files if kind == 'arduino' else micropython_files)(build)
    for filename, source in samples.items():
        if filename.startswith('README') or (kind == 'micropython' and not filename.startswith('arduino/')):
            files[filename] = source
    contents = {'BOARD.txt': (info + '\n').encode(), **dict(sorted(files.items()))}
    dest = output / f'esp-adf-{name}.zip'
    write_archive(dest, contents)
    return dest


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kind', choices=('arduino', 'micropython'))
    parser.add_argument('build', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    print(package(args.kind, args.build, args.output))
