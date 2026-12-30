# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Exercise ADC, DAC, SD and LCD teardown in one VM. Overwrites adf_demo.wav."""

import gc
import os

import adf


def check_reopen():
    path = '/sdcard/adf_demo.wav'
    for cycle in range(5):
        result = adf.record(path, seconds=3, timeout_ms=10000)
        with adf.SDCard():
            size = os.stat(path)[6]
            assert size == result.bytes and size > 80000
            with open(path, 'rb') as wav:
                assert wav.read(4) == b'RIFF'
                wav.seek(8)
                assert wav.read(4) == b'WAVE'
        adf.play(path, timeout_ms=10000)
        adf.play('/sdcard/test.mp4', timeout_ms=15000)
        gc.collect()
        print('cycle', cycle + 1, 'bytes', size)


if __name__ == '__main__':
    try:
        check_reopen()
    finally:
        adf.deinit()
    print('ADF_MEDIA_REOPEN_OK')
