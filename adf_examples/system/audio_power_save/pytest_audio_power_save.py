# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
#
# SPDX-License-Identifier: Apache-2.0

import logging
import re
import socket
import struct
import time
from typing import Optional, Union
from urllib.parse import urlparse

import pytest
from pytest_embedded import Dut


MQTT_WAKE_TOPIC = '/gmf/audio_power_save/wakeup'
MQTT_WAKE_PAYLOAD = 'pytest_mqtt_wakeup'
ANSI_ESCAPE_RE = re.compile(r'\x1b\[[0-9;]*[A-Za-z]')


def _strip_ansi(value: Optional[Union[str, bytes]]) -> str:
    if value is None:
        return ''
    if isinstance(value, bytes):
        value = value.decode(errors='ignore')
    return ANSI_ESCAPE_RE.sub('', value).strip()


def _mqtt_remaining_length(length: int) -> bytes:
    encoded = bytearray()
    while True:
        digit = length % 128
        length //= 128
        if length > 0:
            digit |= 0x80
        encoded.append(digit)
        if length == 0:
            return bytes(encoded)


def _mqtt_string(value: str) -> bytes:
    data = value.encode()
    return struct.pack('!H', len(data)) + data


def mqtt_publish(uri: str, topic: str, payload: str) -> None:
    parsed = urlparse(uri)
    host = parsed.hostname
    port = parsed.port or 1883
    client_id = f'audio_power_save_pytest_{int(time.time())}'

    variable_header = _mqtt_string('MQTT') + bytes([4, 2, 0, 30])
    connect_payload = _mqtt_string(client_id)
    connect = b'\x10' + _mqtt_remaining_length(len(variable_header) + len(connect_payload))
    connect += variable_header + connect_payload

    topic_bytes = _mqtt_string(topic)
    packet_id = b'\x00\x01'
    payload_bytes = payload.encode()
    publish_body = topic_bytes + packet_id + payload_bytes
    publish = b'\x32' + _mqtt_remaining_length(len(publish_body)) + publish_body

    last_err: Optional[Exception] = None
    for attempt in range(3):
        try:
            with socket.create_connection((host, port), timeout=10) as sock:
                sock.sendall(connect)
                connack = sock.recv(4)
                if connack != b'\x20\x02\x00\x00':
                    raise RuntimeError(f'MQTT CONNACK failed: {connack!r}')
                sock.sendall(publish)
                puback = sock.recv(4)
                if puback != b'\x40\x02\x00\x01':
                    raise RuntimeError(f'MQTT PUBACK failed: {puback!r}')
                sock.sendall(b'\xe0\x00')
                return
        except OSError as err:
            last_err = err
            if attempt < 2:
                time.sleep(1)
    assert last_err is not None
    raise last_err


def _run_wakeup_flow(dut: Dut) -> None:
    dut.expect(r'Connect Wi-Fi, ssid:.*, listen_interval:10', timeout=60)
    matched = dut.expect(
        r'MQTT connected, broker=([^\s,\x1b]+), keepalive=\d+ s, wake_topic=([^\s\x1b\r\n]+)(?:\x1b\[[0-9;]*[A-Za-z])*[\r\n]',
        timeout=60,
    )
    broker_uri = _strip_ansi(matched.group(1))
    wake_topic = _strip_ansi(matched.group(2)) or MQTT_WAKE_TOPIC

    dut.expect(r'Player idle; waiting for wakeup \(UART/MQTT/GPIO/timer\) in automatic light sleep', timeout=30)
    time.sleep(3)
    dut.write('123456789ABCDE\r\n')
    dut.expect(r'Wakeup handled by UART', timeout=30)
    dut.expect(r'Player idle; waiting for wakeup \(UART/MQTT/GPIO/timer\) in automatic light sleep', timeout=30)
    time.sleep(3)
    logging.info('Publishing MQTT wakeup to broker=%s topic=%s', broker_uri, wake_topic)
    mqtt_publish(broker_uri, wake_topic, MQTT_WAKE_PAYLOAD)
    dut.expect(r'Wakeup handled by MQTT', timeout=30)
    dut.expect(r'Wakeup validation done', timeout=30)
    dut.expect(r'Example finished', timeout=30)


@pytest.mark.parametrize('target', ['esp32s3', 'esp32s31'], indirect=['target'])
def test_audio_power_save_wakeup(dut: Dut) -> None:
    _run_wakeup_flow(dut)
