# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_live_photo_ut(dut: IdfDut) -> None:
    dut.expect(r'Running esp_live_photo unit tests', timeout=60)
    dut.expect(r'[1-9]\d* Tests 0 Failures 0 Ignored', timeout=600)
    dut.expect(r'ESP_LIVE_PHOTO_UT_DONE', timeout=30)
