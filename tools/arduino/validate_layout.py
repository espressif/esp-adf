#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Reject Arduino images whose partition layout differs from their native SDK."""

import argparse
import hashlib
import json
import pathlib
import struct

DUAL_PARTITIONS = (
    (1, 0, 0x18000, 0x2000, b'otadata'),
    (0, 0x10, 0x20000, 0x700000, b'ota_0'),
    (0, 0x11, 0x720000, 0x700000, b'ota_1'),
    (1, 0x82, 0xe20000, 0x80000, b'model'),
    (1, 0x81, 0xea0000, 0x160000, b'vfs'),
)


def check_table(table, partitions, label):
    records = b''.join(struct.pack('<HBBII16sI', 0x50aa, *part, 0) for part in partitions)
    footer = b'\xeb\xeb' + b'\xff' * 14 + hashlib.md5(records).digest()
    if not len(records) + len(footer) <= len(table) <= 0x1000 or table != (records + footer).ljust(len(table), b'\xff'):
        raise ValueError(f'Unexpected {label} or checksum')


def check_otadata(data):
    if data != b'\xff' * 0x2000:
        raise ValueError('Invalid initial OTA selection data')


def validate_sdk(sdk, metadata):
    reference = (sdk / 'bin/partition-table.bin').read_bytes()
    dual = metadata.get('dual_slot', False)
    parts = (
        (1, 2, 0x11000, 0x6000, b'nvs'),
        (1, 1, 0x17000, 0x1000, b'phy_init'),
    ) + (DUAL_PARTITIONS if dual else (
        (0, 0, 0x20000, 0x760000, b'factory'),
        (1, 0x82, 0x780000, 0x80000, b'model'),
    ))
    check_table(reference, parts, 'Arduino partition layout')
    expected = {'bin/srmodels.bin': '0xe20000' if dual else '0x780000'}
    if dual:
        expected['bin/ota_data_initial.bin'] = '0x18000'
    for item in metadata['extra_flash']:
        if item['file'] not in expected or expected.pop(item['file']) != item['offset']:
            raise ValueError('Unexpected flash payload for model partition or otadata')
        data = (sdk / item['file']).read_bytes()
        if len(data) != item['bytes'] or hashlib.sha256(data).hexdigest() != item['sha256']:
            raise ValueError('SDK flash payload is missing or corrupt')
        if item['file'] == 'bin/ota_data_initial.bin':
            check_otadata(data)
        elif not 160 < len(data) <= 0x80000 or data[4:36].rstrip(b'\0') != b'wn9_hilexin':
            raise ValueError('Invalid WakeNet model')
    if expected:
        raise ValueError('Missing required flash payload for model partition or otadata')
    return (parts[3][3], parts[-1][2]) if dual else (parts[2][3], 0x800000)


def validate(build, sdk):
    tables = list(build.glob('*.partitions.bin'))
    if len(tables) != 1:
        raise ValueError('Expected one generated partition table')
    table = tables[0]
    if table.read_bytes() != (sdk / 'bin/partition-table.bin').read_bytes():
        raise ValueError('Generated partition table differs from the board SDK; upload blocked')
    app_size, vfs_start = validate_sdk(sdk, json.loads((sdk / 'sdk-profile.json').read_text()))
    name = table.name.removesuffix('.partitions.bin')
    image = build / (name + '.bin')
    merged = build / (name + '.merged.bin')
    if merged.exists() and merged.stat().st_size > vfs_start:
        raise ValueError('Merged image overlaps the MicroPython filesystem')
    if not 0 < image.stat().st_size <= app_size:
        raise ValueError('Sketch exceeds the application partition')
    print(f'ADF SDK image layout verified: app=0x20000, size={image.stat().st_size}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=pathlib.Path, required=True)
    parser.add_argument('--sdk', type=pathlib.Path, required=True)
    args = parser.parse_args()
    validate(args.build, args.sdk)


if __name__ == '__main__':
    main()
