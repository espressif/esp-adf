# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.fixture
def config(request: pytest.FixtureRequest) -> str:
    return request.param


@pytest.mark.generic
@pytest.mark.timeout(1800)
@pytest.mark.parametrize('config', ['default', 'lfn_none'], indirect=True)
@idf_parametrize('target', ['esp32s3', 'esp32s31', 'esp32p4'], indirect=['target'])
def test_esp_playlist(dut: Dut) -> None:
    dut.run_all_single_board_cases(timeout=120)
