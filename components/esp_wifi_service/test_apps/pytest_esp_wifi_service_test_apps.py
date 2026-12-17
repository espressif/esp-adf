# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.fixture
def config(request: pytest.FixtureRequest) -> str:
    return request.param


@pytest.mark.generic
@pytest.mark.parametrize('config', ['default', 'blufi', 'network'], indirect=True)
@idf_parametrize('target', ['esp32', 'esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
def test_esp_wifi_service_ut(dut: IdfDut) -> None:
    res = dut.expect(r'(\d+) Tests (\d+) Failures (\d+) Ignored', timeout=240)
    assert int(res.group(2)) == 0 and int(res.group(3)) == 0, f'Unity test failed: {res.group(0).decode()}'
    dut.expect(r'ESP_WIFI_SERVICE_UT_DONE', timeout=30)
