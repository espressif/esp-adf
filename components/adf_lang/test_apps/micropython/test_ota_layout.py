# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Check the selected ADF partition layout. No network or firmware is needed."""

import adf


def check_ota():
    dual = globals().get('TEST_DUAL_SLOT', False)
    assert adf.Ota.available() == dual
    if dual:
        return
    url = 'http://127.0.0.1:9/test.bin'
    for direct in (False, True):
        with adf.Ota() as ota:
            try:
                if direct:
                    ota.update(url)
                else:
                    ota.set_url(url)
                    ota.start()
            except OSError as exc:
                assert 'inactive app slot' in str(exc)
                status = ota.progress()
                assert not status.done and not status.ready
            else:
                raise AssertionError('OTA started on a factory-only board')


if __name__ == '__main__':
    check_ota()
    adf.deinit()
    print('ADF_OTA_LAYOUT_OK')
