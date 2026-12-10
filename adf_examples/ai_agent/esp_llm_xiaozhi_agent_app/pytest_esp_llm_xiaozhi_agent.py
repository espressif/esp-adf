# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32s31', 'esp32p4'], indirect=['target'])
def test_esp_llm_xiaozhi_agent(dut: Dut) -> None:
    # Local objects are up. Wi-Fi, activation, and the cloud session stay out of this check.
    dut.expect(r"APP_AGENT: Create 'xiaozhi_agent': ready", timeout=120)
