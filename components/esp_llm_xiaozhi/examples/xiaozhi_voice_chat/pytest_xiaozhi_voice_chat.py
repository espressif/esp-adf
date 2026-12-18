# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
def test_xiaozhi_voice_chat(dut: Dut) -> None:
    dut.expect(r"XIAOZHI_AUDIO: Start 'wifi': connected", timeout=60)
