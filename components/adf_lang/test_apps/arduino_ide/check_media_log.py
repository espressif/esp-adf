# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Check one complete 115200-baud Arduino serial capture, including teardown."""

import argparse
from pathlib import Path
import re


BOARDS = {
    's3': ('esp32_s3_korvo_2_3', 1),
    's31': ('esp32_s31_korvo_1', 1),
    'p4': ('esp32_p4x_function_ev_board', 4),
}

DONE = {
    'BoardInfo': r'^(?:Compiled Player Video Recorder\b.*|(?:Compiled player|Player)=1 video=1 recorder=1)$',
    'FirstTone': r'^FirstTone sent\. If silent, check speaker and volume$',
    'CameraPreview': r'^Camera preview finished \(100 frames\)$',
    'LiveAV': r'^Live progress=1 stop=1 unlink=1 playerClosed=1 sourceClosed=1$',
    'Playlist': r'^Playlist finished$',
    'PlayAudio': r'^/sdcard/(?:tone\.wav|vad_trigger\.mp3) finished$',
    'PlayMP4': r'^/sdcard/clip\.mp4 finished$',
    'RecordAndPlay': r'^Playback finished$',
    'LongVideo': r'^LONG CLOSE 1$',
}


def check_live(log, min_samples):
    # Derive progress from the stream itself. A catch-up at the end can hide a long freeze.
    samples = re.findall(r'^Live t=(\d+) state=(\d+) ms=(\d+) audio=(\d+) video=(\d+)$', log, re.MULTILINE)
    first = last = None
    ready = elapsed = last_move = 0
    for sample in samples:
        now, state, pos, audio, video = map(int, sample)
        if now <= elapsed or (elapsed and now - elapsed >= 5000):
            raise ValueError('non-monotonic or incomplete LiveAV capture')
        elapsed = now
        if state == 1 and not ready:
            continue
        if (state, audio, video) != (2, 1, 1) or pos == 0xffffffff:
            raise ValueError('player error or missing tracks or clock')
        if not ready:
            first = pos
        elif pos < last:
            raise ValueError('regressing playback clock')
        if pos != last:
            last_move = now
        if now - last_move >= 5000:
            raise ValueError('LiveAV stalled')
        last = pos
        ready += 1
    if ready < max(10, min_samples) or elapsed < ready * 1000 or (last - first) * 4 < elapsed * 3:
        raise ValueError('incomplete LiveAV capture or insufficient progress')


def check(board, example, capture, *, summary_only=False, min_samples=10):
    name, width = BOARDS[board]
    log = re.sub(r'\x1b\[[0-9;]*m', '', capture).replace('\r', '')
    failure = re.search(
        r'^E \(\d+\)|task_wdt|watchdog got triggered|Guru Meditation|assert failed|'
        r'abort\(\)|conflict found for GPIO|^LONG (?:FAIL|ERROR)|Failed to (?:swap|turn on) LCD|'
        r'Input mute control is not supported|channel has not been enabled|sdmmc_init_sd_ssr|'
        r'RTSP dropped video=|RTSP stream ended|^Live .*failed|^Live .*stalled|^Close failed|'
        r'^Playlist .*failed|^Video .*failed|^/sdcard/.* failed|^FirstTone .*failed|^Camera preview failed|^Board query failed|^Wi-Fi failed',
        log, re.MULTILINE | re.IGNORECASE)
    if failure:
        line = log.count('\n', 0, failure.start()) + 1
        raise ValueError(f'{failure.group()} at line {line}')

    def expect(pattern, count=1):
        found = len(re.findall(pattern, log, re.MULTILINE))
        if found != count:
            raise ValueError(f'{pattern!r} occurred {found} times, expected {count}')

    if example == 'Playlist':
        expect(r'^Audio files: [1-9]\d*$')
    if example == 'RecordAndPlay':
        expect(r'^Saved /sdcard/adf_demo\.wav$')
    expect(DONE[example])
    if example == 'BoardInfo':
        if 'Compiled ' in log:
            expect(rf'^Board {name}$')
            expect(r'^Configured DAC=1 ADC=1 SD=1 LCD=1 camera=1$')
        else:
            expect(r'^DAC=1 ADC=1 SD=1 LCD=1 camera=1$')
        return
    if example == 'LiveAV':
        check_live(log, min_samples)
        return
    if example in ('FirstTone', 'CameraPreview') or (summary_only and example != 'LongVideo'):
        return
    mounts = 2 if example == 'RecordAndPlay' else 1
    expect(r'DEV_FS_FAT_SUB_SDMMC: slot_config:', mounts)
    expect(rf'^SSR: bus_width={width}$', mounts)
    expect(r'Device fs_sdcard deinitialized', mounts)
    if example == 'RecordAndPlay':
        expect(r'Device audio_adc deinitialized')
    expect(r'Device audio_dac deinitialized')
    if example in ('PlayMP4', 'LongVideo'):
        expect(r'Video render stream opened')
        expect(r'Device display_lcd deinitialized')
        if board == 'p4':
            expect(r'Device lcd_brightness initialized')
            expect(r'Device lcd_brightness deinitialized')
    if example == 'LongVideo':
        expect(r'^LONG START 40537082$')
        expect(r'^LONG FINISHED elapsed=\d+$')
        progress = re.findall(r'^LONG PROGRESS elapsed=(\d+) pos=(\d+) dur=(\d+)$', log, re.MULTILINE)
        # The fixture lasts 784241 ms. Allow one 10 s reporting interval plus jitter.
        if len(progress) < 75:
            raise ValueError('missing progress samples for the 13-minute capture')
        if any(int(b[0]) <= int(a[0]) or int(b[1]) <= int(a[1]) for a, b in zip(progress, progress[1:])):
            raise ValueError('playback stalled or restarted')
        elapsed, pos, duration = map(int, progress[-1])
        if duration != 784241 or pos < duration - 12000 or elapsed < duration - 12000:
            raise ValueError('long video stopped early or the wrong fixture was used')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('board', choices=BOARDS)
    parser.add_argument('example', choices=DONE)
    parser.add_argument('log', type=Path)
    parser.add_argument('--min-samples', type=int, default=10, help='required dual-track LiveAV samples')
    parser.add_argument('--summary-only', action='store_true',
                        help='check quiet SD examples without verifying driver teardown')
    args = parser.parse_args()
    try:
        check(args.board, args.example, args.log.read_text(errors='replace'),
              summary_only=args.summary_only, min_samples=args.min_samples)
    except ValueError as error:
        parser.exit(1, f'{args.board} {args.example} failed: {error}\n')
    print(args.board, args.example, 'serial summary OK' if args.summary_only else 'OK')
