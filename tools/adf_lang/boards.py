#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0
"""List language profiles and resolve a MicroPython build to a Board Manager ID."""

import argparse
import json
from pathlib import Path


def catalog():
    boards = json.loads(Path(__file__).with_name('boards.json').read_text())
    if len({b['id'] for b in boards}) != len(boards):
        raise ValueError('Duplicate Board Manager ID')
    return boards


def arduino_profiles(selected=None):
    profiles = []
    for board in catalog():
        if board.get('arduino') and (not selected or board['id'] in selected):
            profiles.append(dict(board['arduino'], id=board['id'], target=board['target'], boot_offset=board['boot_offset'],
                                 name=board['name'] + ' (ADF)'))
    if not profiles or (selected and len(profiles) != len(set(selected))):
        raise ValueError('Unknown or unsupported Arduino board. Run tools/adf_lang/boards.py')
    return profiles


def micropython_profile(target, selected=None):
    matches = [item for item in catalog() if item['target'] == target and item.get('micropython')
               and (not selected or item['id'] == selected)]
    if len(matches) != 1:
        raise ValueError(f'Expected one MicroPython board for {target}. Set ADF_LANG_MP_BOARD to a supported ID.')
    return matches[0]


def check_config(path, board):
    """Verify the full community firmware profile in the resolved sdkconfig."""
    required = {f'CONFIG_ESP_BOARD_NAME="{board}"'}
    required.update(f'CONFIG_ADF_LANG_{name}=y' for name in (
        'PLAYER', 'PLAYER_VIDEO', 'CAPTURE', 'CAPTURE_VIDEO', 'AGENT', 'PLAYLIST', 'LIVE_PHOTO',
        'RTSP', 'RTMP', 'SIP', 'WIFI', 'BUTTON', 'OTA'))
    required.update(f'CONFIG_{name}=y' for name in (
        'ESP_LLM_SERVICE_MCP_ENABLE', 'WIFI_SERVICE_PROV_HTTP_ENABLE', 'ESP_PLAYER_ENABLE_HTTP_IO',
        'ESP_BOARD_DEV_CAMERA_SUPPORT', 'ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT', 'SR_WN_WN9_HILEXIN'))
    missing = required.difference(path.read_text().splitlines())
    if missing:
        raise ValueError(f'{board} sdkconfig missing {sorted(missing)}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--micropython-target')
    parser.add_argument('--board')
    parser.add_argument('--sdkconfig', type=Path)
    args = parser.parse_args()
    try:
        if args.sdkconfig:
            if not args.board:
                parser.error('--sdkconfig requires --board')
            check_config(args.sdkconfig, args.board)
        elif args.micropython_target:
            print(micropython_profile(args.micropython_target, args.board)['id'])
        else:
            for item in catalog():
                print(item['id'], item['target'], item['name'], 'Arduino' if item.get('arduino') else '-',
                      item.get('micropython', '-'), sep=' | ')
    except ValueError as error:
        parser.error(str(error))
