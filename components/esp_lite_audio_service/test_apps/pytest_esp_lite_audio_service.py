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
@pytest.mark.timeout(1800)
@pytest.mark.parametrize('config', ['default', 'minimal', 'prompts', 'wakeword'], indirect=True)
@idf_parametrize('target', ['esp32s3', 'esp32p4'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_lite_audio_service(dut: IdfDut) -> None:
    dut.expect(r'\d+ Tests 0 Failures 0 Ignored', timeout=600)
    dut.expect(r'esp_lite_audio_service tests complete', timeout=30)
