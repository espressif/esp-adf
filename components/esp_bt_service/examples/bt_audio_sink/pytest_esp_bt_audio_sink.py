# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s31'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_esp_bt_audio_sink_example(dut: IdfDut) -> None:
    dut.expect(r'BT service example is ready', timeout=120)
    dut.expect(r'Mic capture uses audio_adc', timeout=60)
    dut.expect(r'BT_SERVICE_EXAMPLE_RUNNING', timeout=60)
    dut.expect(r'BT_SERVICE_EXAMPLE_DISCOVERY_DONE', timeout=90)

    dut.write('tool call esp_bt_service_get_status')
    dut.expect(r'"ok":true', timeout=15)
    dut.expect(r'"state":"RUNNING"', timeout=15)
    dut.write('tool call esp_bt_service_get_events')
    dut.expect(r'"ok":true', timeout=15)
    dut.write('tool call esp_bt_service_get_devices')
    dut.expect(r'"ok":true', timeout=15)

    dut.write('svc stop bt')
    dut.expect(r'svc stop bt: OK', timeout=60)
    dut.write('tool call esp_bt_service_get_status')
    dut.expect(r'"state":"INITIALIZED"', timeout=15)
    dut.write('svc start bt')
    dut.expect(r'svc start bt: OK', timeout=60)
    dut.write('tool call esp_bt_service_get_status')
    dut.expect(r'"state":"RUNNING"', timeout=15)
