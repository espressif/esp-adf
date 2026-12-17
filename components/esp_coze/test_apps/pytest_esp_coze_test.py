import pytest
from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


@pytest.mark.generic
@pytest.mark.ADF_EXAMPLE_GENERIC
@pytest.mark.parametrize(
    'config',
    [
        'defaults',
    ],
    indirect=True,
)
@idf_parametrize('target', ['esp32s3', 'esp32p4', 'esp32s31'], indirect=['target'])
def test_esp_coze(dut: Dut) -> None:
    dut.run_all_single_board_cases(timeout=120)
