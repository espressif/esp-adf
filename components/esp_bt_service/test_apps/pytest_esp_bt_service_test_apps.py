# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


# esp32s3 has no Classic Bluetooth and runs the fake-backend cases without PAN;
# esp32 runs those cases and the ones that drive the real stack;
# esp32s31 additionally builds the PAN module.
@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32', 'esp32s31'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_bt_service_ut(dut: IdfDut) -> None:
    dut.expect(r'Running esp_bt_service unit tests', timeout=60)
    res = dut.expect(r'(\d+) Tests (\d+) Failures (\d+) Ignored', timeout=240)
    assert int(res.group(2)) == 0 and int(res.group(3)) == 0, f'Unity test failed: {res.group(0).decode()}'
    dut.expect(r'ESP_BT_SERVICE_UT_DONE', timeout=30)
