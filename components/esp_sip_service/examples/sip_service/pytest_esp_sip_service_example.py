# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_sip_service_example(dut: IdfDut) -> None:
    dut.expect(r'SIP service example is ready', timeout=120)
    dut.expect(r'SIP_SERVICE_EXAMPLE_PASSED', timeout=60)
    dut.expect(r'SIP_SERVICE_EXAMPLE_DONE', timeout=30)
