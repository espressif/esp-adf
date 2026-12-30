# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Run with mpremote after copying audio_files/ut/test.wav to the SD root and running RecordAndPlay."""

import errno
import gc
import os

import adf


def check_file_operations(root):
    stem = 'adf%05x' % (int.from_bytes(os.urandom(3), 'little') & 0xfffff)
    src = root + '/' + stem + '.tmp'
    dst = root + '/' + stem + '.dat'
    assert stem + '.dat' not in [name.lower() for name in os.listdir(root)]
    with open(src, 'xb') as f:
        f.write(b'adf')
    owned = src
    try:
        os.rename(src, dst)
        owned = dst
        with open(dst, 'rb') as f:
            assert f.read() == b'adf'
        try:
            os.stat(src)
        except OSError as exc:
            assert exc.errno == errno.ENOENT
        else:
            raise AssertionError('old name survived rename')
    finally:
        os.remove(owned)
    try:
        os.remove(dst)
    except OSError as exc:
        assert exc.errno == errno.ENOENT
    else:
        raise AssertionError('removed missing file')


def check_sd():
    with adf.SDCard() as root:
        check_file_operations(root)
        assert 'test.wav' in os.listdir(root)
        path = root + '/adf_demo.wav'
        wav = open(path, 'rb')
        assert wav.read(4) == b'RIFF'
        wav.seek(8)
        assert wav.read(4) == b'WAVE'
        assert os.stat(path)[6] > 80000
        for _ in range(25):
            media = open(root + '/test.wav', 'rb')
            assert media.read(4) == b'RIFF'
            del media
            gc.collect()
    try:
        wav.read(1)
    except OSError:
        return
    raise AssertionError('file survived unmount')


def check_playback():
    for path, timeout in (('/sdcard/adf_missing_test_file.wav', 3000), ('/sdcard/test.wav', 1)):
        try:
            adf.play(path, timeout_ms=timeout)
        except OSError as exc:
            if timeout == 1:
                assert 'timed out' in str(exc)
        else:
            raise AssertionError('expected failure')
    result = adf.play('/sdcard/test.wav', timeout_ms=30000)
    assert result.state == result[1] == adf.OP_STATE_COMPLETED and result.err == 0


if __name__ == '__main__':
    for _ in range(3):
        check_sd()
    check_playback()
    adf.deinit()
    print('ADF_STARTER_SD_OK')
