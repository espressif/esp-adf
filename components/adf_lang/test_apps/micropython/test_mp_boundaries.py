# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Run with mpremote on ADF firmware. No SD card or network required."""

import _adf
import adf


def rejects(error, method, *args):
    try:
        method(*args)
    except error:
        return
    raise AssertionError('expected ' + error.__name__)


def check_boundaries():
    with adf.Player(sdcard=False) as player:
        for volume in (0, 100):
            player.set_volume(volume)
            assert player.volume() == volume
        assert adf.VCODEC_H264 != adf.VIDEO_H264
        frame = (b'frame', 0, 320, 240)
        rejects(ValueError, player.write_video_frame, adf.VIDEO_H264, *frame)
        # Both playback constants pass argument checks on an audio-only player.
        for codec in (adf.VCODEC_H264, adf.VCODEC_MJPEG):
            rejects(OSError, player.write_video_frame, codec, *frame)
        rejects(TypeError, player.set_volume, '50')
        for volume in (-1, 101, 256, (1 << 64) + 50, 50 - (1 << 64)):
            rejects(ValueError, player.set_volume, volume)
        for stream in (-1, 1 << 16):
            rejects(ValueError, player.play, 'file:///sdcard/missing.wav', stream)
        for position in (-1, 1 << 32, 1 << 80):
            rejects(ValueError, player.seek, position)
        rejects(ValueError, player.set_mix, 0, 1 << 32)
        rejects(ValueError, player.set_mix, 0, adf.PRIO_BACKGROUND, False, False, 100, 30, 65536)
        assert player.volume() == 100
        rejects(ValueError, player.set_output_volume, 101)
        assert hasattr(player, 'bluetooth') == hasattr(_adf.Player, 'bluetooth')
    with adf.Player(sdcard=False, out_sample_rate=16000) as player:
        player.set_output_volume(25)
        assert player.output_volume() == 25
        player.stop_all()
    for gain in (float('nan'), float('inf'), float('-inf'), -0.5, 61):
        rejects(ValueError, adf.Recorder(sdcard=False, mic_gain_db=gain).begin)
    with adf.Recorder(sdcard=False, mic_gain_db=-1) as recorder:
        rejects(ValueError, recorder.set_gain, float('nan'))
    print('MicroPython argument boundaries PASS')


def check_agents():
    import json
    adf.set_verbose(False)
    rejects(ValueError, lambda: adf.Agent.xiaozhi(volume=101))
    rejects(ValueError, lambda: adf.Agent.xiaozhi(mic_gain_db=-2))
    for name, agent in (
        ('tongyi', adf.Agent('offline', 'offline', 'offline')),
        ('xiaozhi', adf.Agent.xiaozhi()),
        ('lite', adf.Agent.xiaozhi(lite=True, volume_tool=True, volume=60, mic_gain_db=30)),
        ('coze', adf.Agent.coze('offline', 'offline', subtitles=True, downlink_cache_size=32768)),
        ('wake', adf.Agent('offline', 'offline', 'offline', vad=True, wakeword=True)),
    ):
        print('Preparing', name)
        with agent:
            assert agent.state() == adf.AGENT_IDLE
            assert not agent.is_listening()
            assert agent.capabilities() & adf.AGENT_CAP_AUDIO_INPUT
            for uplink in (True, False):
                info = agent.stream_info(uplink)
                assert info['sample_rate'] and info['channels'] and info['codec']
            assert not agent.capabilities() & adf.AGENT_CAP_VISION
            assert bool(agent.capabilities() & adf.AGENT_CAP_TEXT_INPUT) == (name == 'coze')
            if name in ('tongyi', 'coze'):
                rejects(OSError, agent.activate)
            rejects(OSError, agent.send_text, 'offline')
            rejects(OSError, agent.invoke_tool, 'esp_llm_service_list')
            agent.register_tools()
            assert json.loads(agent.invoke_tool('esp_llm_service_get_session'))
            rejects(OSError, agent.invoke_tool, 'esp_llm_service_start')
            assert agent.state() == adf.AGENT_IDLE
            rejects(OSError, adf.Agent.xiaozhi().begin)
        agent.close()
    print('ADF_AGENT_OFFLINE_OK')


def check_wifi():
    """Opt-in radio test. Never print nearby SSIDs or the temporary AP password."""
    import binascii
    import os
    import time

    events = []

    def wait_for(event):
        for _ in range(300):
            adf.poll()
            if event in events:
                return
            time.sleep_ms(50)
        raise AssertionError(event)

    with adf.Wifi() as wifi:
        assert all(len(profile) == 3 for profile in wifi.profiles())
        wifi.on_event(lambda ev: events.append(ev[1]))
        wifi.scan()
        wait_for(adf.WIFI_EVT_SCAN_DONE)
        assert events.count(adf.WIFI_EVT_SCAN_RESULT) <= 10
    password = binascii.hexlify(os.urandom(16)).decode()
    with adf.Wifi(provision_password=password) as wifi:
        wifi.on_event(lambda ev: events.append(ev[1]))
        wifi.provision()
        wait_for(adf.WIFI_EVT_PROV_STARTED)
        assert wifi.is_provisioning()
        info = wifi.info()
        assert info.ap_ssid.startswith('ESP_SVC_') and info.ap_ip and wifi.isconnected() == bool(info.ip)
        wifi.provision(False)
        wait_for(adf.WIFI_EVT_PROV_STOPPED)
        assert not wifi.is_provisioning()
        assert not wifi.info().ap_ssid
    print('ADF_WIFI_OK')


if __name__ == '__main__':
    check_boundaries()
    check_agents()
    adf.reset_event_stats()
    stats = adf.event_stats()
    assert stats['high_watermark'] >= stats['queued'] and stats['dropped_count'] == 0
    if globals().get('TEST_RADIO'):
        check_wifi()
