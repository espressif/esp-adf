# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Use test.mp4 from audio_files/ut at the SD root. Board binding tests also use test.mp3 and test.wav."""

import pytest
from pytest_embedded_idf.dut import IdfDut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
@pytest.mark.ADF_EXAMPLE_GENERIC
def test_adf_lang(dut: IdfDut) -> None:
    dut.run_all_single_board_cases(timeout=900)
