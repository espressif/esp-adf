# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize

UNITY_TIMEOUT_SEC = 480
UNITY_SUMMARY = r'(\d+) Tests (\d+) Failures (\d+) Ignored'
UNITY_ERROR = r'(?:assert failed:|Guru Meditation Error|abort\(\) was called|Brownout detector|:FAIL:)[^\r\n]*'


@pytest.fixture
def config(request: pytest.FixtureRequest) -> str:
    return request.param


@pytest.mark.generic
@pytest.mark.parametrize('config', ['default', 'blufi', 'network'], indirect=True)
@idf_parametrize('target', ['esp32', 'esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
def test_esp_wifi_service_ut(dut: IdfDut) -> None:
    res = dut.expect(f'{UNITY_SUMMARY}|{UNITY_ERROR}', timeout=UNITY_TIMEOUT_SEC)
    status = res.group(0).decode(errors='replace')
    assert res.group(1) is not None, f'Unity run interrupted: {status}'
    assert int(res.group(1)) > 0 and int(res.group(2)) == 0 and int(res.group(3)) == 0, f'Unity test failed: {status}'
    dut.expect(r'ESP_WIFI_SERVICE_UT_DONE', timeout=30)
