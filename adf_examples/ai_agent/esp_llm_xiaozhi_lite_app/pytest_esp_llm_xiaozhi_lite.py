# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32', 'esp32c3', 'esp32c5', 'esp32c6', 'esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
def test_esp_llm_xiaozhi_lite(dut: Dut) -> None:
    # The screen path is up. Provisioning, activation, and the cloud session stay out of this check.
    dut.expect(r"XZ_UI: Create 'ui': ready", timeout=120)
