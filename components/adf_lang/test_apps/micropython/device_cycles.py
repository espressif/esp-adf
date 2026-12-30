# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""On-device SD/audio and Wi-Fi lifecycle checks. Pass Wi-Fi settings in memory only."""

import gc
import os
import time

import adf
import esp32


def report(step, n):
    gc.collect()
    print('Cycles', step, n, 'python_free', gc.mem_free(), 'data_free',
          sum(region[1] for region in esp32.idf_heap_info(esp32.HEAP_DATA)))


def audio_cycles(count=100):
    adf.set_verbose(False)
    pcm = bytes(640)
    for n in range(1, count + 1):
        with adf.SDCard() as root:
            assert os.stat(root)[0]
        with adf.Player(volume=1, sdcard=False) as player:
            player.write_pcm(pcm)
            time.sleep_ms(40)
        if n == 1 or n % 10 == 0 or n == count:
            report('SD/audio', n)


def wifi_cycles(ssid, password, count=20, idle_seconds=140):
    adf.set_verbose(False)
    for n in range(1, count + 1):
        start = time.ticks_ms()
        with adf.Wifi() as wifi:
            wifi.connect(ssid, password, 25)
            print('Cycles connected', n, time.ticks_diff(time.ticks_ms(), start))
        time.sleep_ms(300)
        report('Wi-Fi', n)
    # Compare again after ESP-NETIF's delayed lost-IP timers have expired.
    for elapsed in range(10, idle_seconds + 1, 10):
        time.sleep(10)
        report('idle seconds', elapsed)
