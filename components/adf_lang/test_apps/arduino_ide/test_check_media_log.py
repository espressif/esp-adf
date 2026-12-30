# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

import unittest

from check_media_log import check


LIVE = '\n'.join(f'Live t={(i + 1) * 1000} state=2 ms={i * 1000} audio=1 video=1' for i in range(15)) + """
Live progress=1 stop=1 unlink=1 playerClosed=1 sourceClosed=1
"""


class TestSerialCapture(unittest.TestCase):
    def test_live(self):
        check('s31', 'LiveAV', LIVE, min_samples=15)
        with self.assertRaises(ValueError):
            check('s31', 'LiveAV', LIVE, min_samples=180)

    def test_false_success(self):
        for bad in (
            LIVE.replace('t=5000 ', 't=6000 '),
            LIVE.replace('ms=9000', 'ms=1'),
            LIVE.replace('ms=9000 audio=1', 'ms=9000 audio=0'),
            LIVE.replace('t=15000 ', 't=19188 '),
            LIVE.replace('stop=1', 'stop=0'),
            LIVE.replace('sourceClosed=1', 'sourceClosed=0'),
            LIVE.replace('state=2', 'state=6', 1),
            LIVE + 'W (800) RTSP dropped video=0 audio=2\n',
            LIVE + LIVE,
        ):
            with self.subTest(log=bad), self.assertRaises(ValueError):
                check('p4', 'LiveAV', bad)

    def test_recovery_does_not_hide_a_stall(self):
        stalled = LIVE
        for i in range(2, 7):
            stalled = stalled.replace(f'ms={i * 1000} ', 'ms=1000 ')
        with self.assertRaisesRegex(ValueError, 'stalled'):
            check('p4', 'LiveAV', stalled)

    def test_playback_required(self):
        for demo, start, end in [('Playlist', 'Audio files: 2', 'Playlist finished'),
                                 ('RecordAndPlay', 'Saved /sdcard/adf_demo.wav', 'Playback finished')]:
            with self.assertRaises(ValueError):
                check('p4', demo, start, summary_only=True)
            check('p4', demo, start + '\n' + end, summary_only=True)
        check('s31', 'PlayAudio', '/sdcard/vad_trigger.mp3 finished', summary_only=True)

    def test_board(self):
        log = """Board esp32_s31_korvo_1
Configured DAC=1 ADC=1 SD=1 LCD=1 camera=1
Compiled Player Video Recorder Voice WiFi RTMP RTSP SIP Agent OTA (available=0)
"""
        check('s31', 'BoardInfo', log)
        with self.assertRaises(ValueError):
            check('s31', 'BoardInfo', log.replace(' Video', ''))
        check('s3', 'BoardInfo', log.replace('esp32_s31_korvo_1', 'esp32_s3_korvo_2_3'))
        with self.assertRaises(ValueError):
            check('s3', 'BoardInfo', log)
        with self.assertRaises(ValueError):
            check('p4', 'BoardInfo', log)
        check('p4', 'BoardInfo', 'DAC=1 ADC=1 SD=1 LCD=1 camera=1\nPlayer=1 video=1 recorder=1\n')

    def test_s3_card_width(self):
        log = """DEV_FS_FAT_SUB_SDMMC: slot_config:
SSR: bus_width=1
/sdcard/tone.wav finished
Device audio_dac deinitialized
Device fs_sdcard deinitialized
"""
        check('s3', 'PlayAudio', log)
        with self.assertRaisesRegex(ValueError, 'bus_width'):
            check('s3', 'PlayAudio', log.replace('width=1', 'width=4'))

    def test_quiet_requires_explicit_opt_in(self):
        check('p4', 'PlayAudio', '/sdcard/tone.wav finished', summary_only=True)
        with self.assertRaises(ValueError):
            check('p4', 'PlayAudio', '/sdcard/tone.wav finished')
        with self.assertRaises(ValueError):
            check('p4', 'PlayAudio', '/sdcard/tone.wav finished\nClose failed (1)', summary_only=True)
