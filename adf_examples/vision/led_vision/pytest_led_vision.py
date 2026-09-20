# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

"""The shared S3/S31 smoke test checks the pipeline independently of Wi-Fi.

Enable HTTP checks with LED_VISION_HTTP_TEST=1 only when the test host can reach
the configured device LAN. Connection or protocol errors then fail the test.
"""

import copy
import http.client
import json
import os
import time
from typing import Optional

import pytest

from pytest_embedded import Dut
from pytest_embedded_idf.utils import idf_parametrize


def _request_json(
    host: str, path: str, payload: Optional[dict] = None, statuses: tuple[int, ...] = (200,), timeout: float = 30
) -> dict:
    connection = http.client.HTTPConnection(host, timeout=timeout)
    try:
        body = None if payload is None else json.dumps(payload).encode()
        connection.request('GET' if payload is None else 'POST', path, body, {'Content-Type': 'application/json'})
        response = connection.getresponse()
        data = response.read()
        assert response.status in statuses, f'{path}: HTTP {response.status}: {data!r}'
        result = json.loads(data)
        assert result['ok'] is (response.status == 200), f'{path}: {result!r}'
        return result
    finally:
        connection.close()


def _assert_led_refresh(host: str) -> None:
    deadline = time.monotonic() + 15
    first = None
    while (remaining := deadline - time.monotonic()) > 0:
        state = _request_json(host, '/led_state', statuses=(200, 503), timeout=remaining)
        if time.monotonic() > deadline:
            break
        if state['ok']:
            sequence = state['frame_seq']
            assert type(sequence) is int and 0 <= sequence <= 0xffffffff, state
            assert len(state['rgb']) == state['led_count'] > 0, state
            if first is None:
                first = sequence
            # The driver's 32-bit refresh counter can wrap between reads.
            elif 0 < (sequence - first) % (2**32) < 2**31:
                return
        time.sleep(0.25)
    pytest.fail(f'/led_state did not show two successful LED refreshes within 15 s (first sequence: {first})')


def _assert_points(response: dict, points: list) -> None:
    actual = response['pts']['ctrl_points']
    assert len(actual) == len(points) == 8
    for actual_point, expected_point in zip(actual, points):
        assert actual_point == pytest.approx(expected_point, abs=0.001)


@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32s31'], indirect=['target'])
def test_led_vision(dut: Dut) -> None:
    dut.expect(r'\[ 1 \] Initialize Wi-Fi \(background connection\)', timeout=60)
    dut.expect(r'\[ 3 \] Initialize WS2811 via esp_board_manager', timeout=60)
    dut.expect(r'Successfully initialized LED strip: ambient_led_strip, sub_type: rmt', timeout=60)
    dut.expect(r"Create 'WS2811': RMT ready", timeout=60)
    capture = dut.expect(
        r"Configure 'capture': (\d+)x(\d+) RGB565-BE "
        r'source=(\d+) fps, sink=(\d+) fps, buffers=(\d+), sinks=(\d+)',
        timeout=60,
    )
    assert (int(capture.group(1)), int(capture.group(2))) == (1280, 720)
    assert all(int(capture.group(index)) > 0 for index in range(3, 7))
    dut.expect(
        r"Configure 'startup camera controls': AE=0x[0-9a-fA-F]+, "
        r'AE weights=[0-9a-fA-F]{2}( [0-9a-fA-F]{2}){3}',
        timeout=60,
    )
    dut.expect(r"Create 'esp_ambient_led': ready", timeout=60)
    dut.expect(r"Start 'pipeline': running", timeout=130)
    ready = False
    frame_reports = 0
    previous_frames = 0
    deadline = time.monotonic() + 130
    while not (ready and frame_reports >= 2):
        remaining = deadline - time.monotonic()
        assert remaining > 0, 'Pipeline did not become ready and produce two frame reports without an LED output error'
        match = dut.expect(
            r"(?P<ready>Start 'LED Vision': ready)"
            r"|(?P<led_error>Render LED result failed:|Update 'WS2811': frame skipped"
            r"|Refresh 'WS2811': frame not published)"
            r"|Status 'cam2led': fps=(?P<fps>[0-9]+\.[0-9]{2}), frames=(?P<frames>[0-9]+)(?=[\r\n\x1b])",
            timeout=remaining,
        )
        if match.group('led_error'):
            frame_reports = 0
            continue
        if match.group('ready'):
            ready = True
            continue
        fps = float(match.group('fps'))
        frames = int(match.group('frames'))
        assert fps > 0, f'camera processing stopped: fps={fps:.2f}'
        assert frames > previous_frames, f'processed frame count did not increase: {frames}'
        previous_frames = frames
        frame_reports += 1

    print(f'LED Vision smoke test passed: {previous_frames} processed frames')


@pytest.mark.skipif(
    os.getenv('LED_VISION_HTTP_TEST') != '1',
    reason='Set LED_VISION_HTTP_TEST=1 with configured Wi-Fi and a test host on the device LAN',
)
@pytest.mark.generic
@idf_parametrize('target', ['esp32s3', 'esp32s31'], indirect=['target'])
def test_led_vision_http(dut: Dut) -> None:
    address = dut.expect(r'HTTP configuration UI: http://(\d+\.\d+\.\d+\.\d+)/set', timeout=130)
    host = address.group(1).decode()
    _assert_led_refresh(host)
    ambient = _request_json(host, '/ambient_ctrl')
    ambient.pop('ok')
    camera = _request_json(host, '/camera_ctrl')
    for key in ('ok', 'target_luma', 'ae_weight_registers'):
        camera.pop(key)
    ambient_changed = False
    camera_changed = False
    try:
        invalid = copy.deepcopy(ambient)
        invalid['pts']['ctrl_points'].pop()
        ambient_changed = True
        _request_json(host, '/ambient_ctrl', invalid, statuses=(400,))
        _assert_points(_request_json(host, '/ambient_ctrl'), ambient['pts']['ctrl_points'])

        calibrated = copy.deepcopy(ambient)
        center = [(ambient['image']['width'] - 1) / 2, (ambient['image']['height'] - 1) / 2]
        points = [
            [center[axis] + 0.98 * (point[axis] - center[axis]) for axis in range(2)]
            for point in ambient['pts']['ctrl_points']
        ]
        calibrated['pts']['ctrl_points'] = points
        _assert_points(_request_json(host, '/ambient_ctrl', calibrated), points)
        _assert_points(_request_json(host, '/ambient_ctrl'), points)

        invalid = copy.deepcopy(camera)
        invalid['ae_target'] = 128
        camera_changed = True
        _request_json(host, '/camera_ctrl', invalid, statuses=(400,))
        assert _request_json(host, '/camera_ctrl')['ae_target'] == camera['ae_target']

        adjusted = copy.deepcopy(camera)
        adjusted['ae_target'] ^= 1
        assert _request_json(host, '/camera_ctrl', adjusted)['ae_target'] == adjusted['ae_target']
        assert _request_json(host, '/camera_ctrl')['ae_target'] == adjusted['ae_target']
    finally:
        try:
            if camera_changed:
                assert _request_json(host, '/camera_ctrl', camera)['ae_target'] == camera['ae_target']
                assert _request_json(host, '/camera_ctrl')['ae_target'] == camera['ae_target']
        finally:
            if ambient_changed:
                _assert_points(_request_json(host, '/ambient_ctrl', ambient), ambient['pts']['ctrl_points'])
                _assert_points(_request_json(host, '/ambient_ctrl'), ambient['pts']['ctrl_points'])
