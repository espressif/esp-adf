#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Exercise layout rejection with real SDK images and the Arduino partition tool."""

import argparse
import hashlib
import json
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
from unittest import TestCase

from validate_layout import validate


def run(args):
    rejects = TestCase().assertRaisesRegex
    validate(args.build, args.sdk)
    with tempfile.TemporaryDirectory(prefix='adf-layout-') as directory:
        root = pathlib.Path(directory)
        build, sdk = root / 'build', root / 'sdk'
        build.mkdir()
        (sdk / 'bin').mkdir(parents=True)
        table = next(args.build.glob('*.partitions.bin'))
        image = args.build / (table.name.removesuffix('.partitions.bin') + '.bin')
        shutil.copy2(image, build / image.name)
        # Arduino's default table offset used to produce a boot-looping image.
        subprocess.run([sys.executable, str(args.partition_tool), '-q',
                        str(args.sdk / 'partitions.csv'), str(build / table.name)], check=True)
        rejects(ValueError, 'differs from the board SDK', validate, build, args.sdk)
        shutil.copy2(table, build / table.name)
        shutil.copy2(args.sdk / 'sdk-profile.json', sdk / 'sdk-profile.json')
        merged = build / (image.stem + '.merged.bin')
        with merged.open('wb') as fp:
            dual = json.loads((args.sdk / 'sdk-profile.json').read_text()).get('dual_slot')
            fp.truncate(0xea0001 if dual else 0x800001)
        rejects(ValueError, 'Merged image overlaps', validate, build, args.sdk)
        merged.unlink()
        # An old, internally consistent SDK can still overwrite the filesystem.
        original = table.read_bytes()
        legacy = bytearray(original)
        struct.pack_into('<I', legacy, 3 * 32 + 4, 0x820000)
        targets = (build / table.name, sdk / 'bin/partition-table.bin')
        # Reject the displaced model with both stale and recalculated table checksums.
        end = (7 if dual else 4) * 32
        for checksum in (original[end+16:end+32], hashlib.md5(legacy[:end]).digest()):
            legacy[end+16:end+32] = checksum
            for target in targets:
                target.write_bytes(legacy)
            rejects(ValueError, 'partition layout', validate, build, sdk)
        for target in targets:
            target.write_bytes(original)
        if dual:
            shutil.copy2(args.sdk / 'bin/ota_data_initial.bin', sdk / 'bin/ota_data_initial.bin')
        model = sdk / 'bin/srmodels.bin'
        shutil.copy2(args.sdk / 'bin/srmodels.bin', model)
        data = bytearray(model.read_bytes())
        data[-1] ^= 1
        model.write_bytes(data)
        rejects(ValueError, 'missing or corrupt', validate, build, sdk)
    print('PASS: valid layout, offset, VFS boundary, merged size and model integrity')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=pathlib.Path, required=True)
    parser.add_argument('--sdk', type=pathlib.Path, required=True)
    parser.add_argument('--partition-tool', type=pathlib.Path, required=True)
    run(parser.parse_args())


if __name__ == '__main__':
    main()
