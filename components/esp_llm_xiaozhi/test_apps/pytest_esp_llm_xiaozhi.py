# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_llm_xiaozhi(dut: IdfDut) -> None:
    dut.expect(r'Running esp_llm_xiaozhi unit tests', timeout=60)
    dut.expect(r'\d+ Tests 0 Failures 0 Ignored', timeout=300)
    dut.expect(r'esp_llm_xiaozhi tests complete', timeout=30)
