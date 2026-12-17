# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded import Dut


@pytest.mark.parametrize('target', ['esp32', 'esp32s31'], indirect=True)
def test_bt_pan_console(dut: Dut) -> None:
    # The console prints this line after esp_bt_pan_init succeeds and the
    # netif lease is acquired; no DHCP or link exists until a peer connects.
    dut.expect(r'PAN profile and role ready', timeout=60)
