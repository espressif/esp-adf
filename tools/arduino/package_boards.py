#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Package exported ADF SDK profiles for installation by Arduino Boards Manager."""

import argparse
from contextlib import contextmanager
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading


sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'adf_lang'))
from boards import arduino_profiles
from samples import MEDIA, START, community_bundle, digest
from validate_layout import validate_sdk


def package_tools(boards, upstream):
    compilers = {'xtensa': 'esp-x32', 'riscv32': 'esp-rv32'}
    versions = {
        'esp-x32': ('2512-cn', '2512'),
        'esp-rv32': ('2512-cn', '2512'),
        'esptool_py': ('5.3.1-cn', '5.3.1'),
    }
    needed = sorted({compilers[b['arch']] for b in boards} | {'esptool_py'})
    available = {(t['name'], t['version']): t for t in upstream['tools']}
    selected = []
    missing = []
    for name in needed:
        match = next((available[(name, ver)] for ver in versions[name] if (name, ver) in available), None)
        if match is None:
            missing.append((name, versions[name][0]))
        else:
            selected.append(match)
    if missing:
        raise ValueError(f'Missing Arduino tools in upstream index: {missing}')
    return selected


def build_index(version, boards, archive, checksum, base_url, esp32_index):
    upstream = json.loads(esp32_index.read_text())['packages'][0]
    tools = package_tools(boards, upstream)
    return {'packages': [{
        'name': 'esp_adf', 'maintainer': 'Espressif Systems',
        'websiteURL': 'https://github.com/espressif/esp-adf',
        'email': '', 'help': {'online': 'https://github.com/espressif/esp-adf/issues'},
        'tools': [], 'platforms': [{
            'name': 'ESP-ADF Arduino', 'architecture': 'esp32', 'version': version,
            'category': 'Contributed', 'url': base_url.rstrip('/') + '/' + archive.name,
            'archiveFileName': archive.name, 'size': str(archive.stat().st_size),
            'checksum': 'SHA-256:' + checksum,
            'boards': [{'name': board['name']} for board in boards],
            'toolsDependencies': [{'packager': 'esp32', 'name': item['name'], 'version': item['version']}
                                  for item in tools],
        }],
    }, {key: value for key, value in upstream.items() if key not in ('platforms', 'tools')} | {
        'platforms': [], 'tools': tools,
    }]}


def platform_properties(upstream):
    properties = {}
    for line in (upstream / 'platform.txt').read_text().splitlines():
        if line and not line.startswith('#') and '=' in line:
            key, value = line.split('=', 1)
            properties[key] = value
    properties.update({
        'name': 'ESP-ADF Arduino',
        'compiler.sdk.path': '{runtime.platform.path}/sdk/{build.adf_board}',
        'compiler.cpreprocessor.flags': '"@{compiler.sdk.path}/flags/defines" "-I{build.source.path}" -iprefix "{compiler.sdk.path}/include/" "@{compiler.sdk.path}/flags/includes" "-specs={compiler.sdk.path}/specs/picolibc.specs"',
        'compiler.c.elf.flags': '"-Wl,--Map={build.path}/{build.project_name}.map" "-L{compiler.sdk.path}/lib" "-L{compiler.sdk.path}/ld" "@{compiler.sdk.path}/flags/ld_flags" "@{compiler.sdk.path}/flags/ld_scripts" "-specs={compiler.sdk.path}/specs/picolibc.specs"',
        'compiler.c.elf.libs': '"@{compiler.sdk.path}/flags/link_libs"',
        'recipe.objcopy.partitions.bin.pattern': '{tools.gen_esp32part.cmd} -q --offset 0x10000 "{build.path}/partitions.csv" "{build.path}/{build.project_name}.partitions.bin"',
        'recipe.hooks.prebuild.1.pattern': '/bin/cp -f "{compiler.sdk.path}/partitions.csv" "{build.path}/partitions.csv"',
        'recipe.hooks.prebuild.1.pattern.windows': 'cmd /c COPY /y "{compiler.sdk.path}\\partitions.csv" "{build.path}\\partitions.csv"',
        'recipe.hooks.prebuild.2.pattern': '',
        'recipe.hooks.prebuild.2.pattern.windows': '',
        'recipe.hooks.prebuild.3.pattern': '',
        'recipe.hooks.prebuild.3.pattern.windows': '',
        'recipe.hooks.prebuild.4.pattern': '/bin/cp -f "{compiler.sdk.path}/bin/bootloader.bin" "{build.path}/{build.project_name}.bootloader.bin"',
        'recipe.hooks.prebuild.4.pattern.windows': 'cmd /c COPY /y "{compiler.sdk.path}\\bin\\bootloader.bin" "{build.path}\\{build.project_name}.bootloader.bin"',
        'recipe.hooks.objcopy.postobjcopy.6.pattern': '/usr/bin/env python3 "{runtime.platform.path}/tools/validate_adf_layout.py" --build "{build.path}" --sdk "{compiler.sdk.path}"',
        'recipe.hooks.objcopy.postobjcopy.6.pattern.windows': 'python "{runtime.platform.path}\\tools\\validate_adf_layout.py" --build "{build.path}" --sdk "{compiler.sdk.path}"',
    })
    for key in list(properties):
        if key.startswith(('recipe.hooks.objcopy.postobjcopy.4.', 'recipe.hooks.objcopy.postobjcopy.5.', 'recipe.hooks.linking.prelink.1.')):
            del properties[key]
    layout = '{build.bootloader_addr} "{build.path}/{build.project_name}.bootloader.bin" 0x10000 "{build.path}/{build.project_name}.partitions.bin" 0x20000 "{build.path}/{build.project_name}.bin"'
    # Full-flash padding would overwrite the MicroPython filesystem on shared boards.
    properties['recipe.hooks.objcopy.postobjcopy.3.pattern_args'] = '--chip {build.mcu} merge-bin -o "{build.path}/{build.project_name}.merged.bin" --flash-mode keep --flash-freq keep --flash-size keep ' + layout + ' {upload.extra_flags}'
    properties['tools.esptool_py.upload.pattern_args'] = '--chip {build.mcu} --port "{serial.port}" --baud {upload.speed} {upload.flags} --before default-reset --after hard-reset write-flash {upload.erase_cmd} -z --flash-mode keep --flash-freq keep --flash-size keep ' + layout + ' {upload.extra_flags}'
    return properties


def load_sdk(sdk, board):
    profile = sdk / board['id']
    metadata = json.loads((profile / 'sdk-profile.json').read_text())
    if (metadata['board'], metadata['target']) != (board['id'], board['target']):
        raise ValueError('SDK board or chip does not match board profile')
    metadata['app_size'], _ = validate_sdk(profile, metadata)
    return metadata


def board_properties(boards, sdk):
    lines = ['menu.UploadSpeed=Upload Speed']
    for board in boards:
        prefix = board['id'] + '.'
        metadata = load_sdk(sdk, board)
        extra = ' '.join(item['offset'] + ' "{compiler.sdk.path}/' + item['file'] + '"'
                         for item in metadata['extra_flash'])
        values = {
            'name': board['name'] + (' [OTA dual-slot]' if metadata.get('dual_slot') else ''),
            'upload.tool': 'esptool_py',
            'upload.tool.default': 'esptool_py',
            'upload.maximum_size': metadata['app_size'],
            'upload.maximum_data_size': 327680,
            'upload.speed': 921600,
            'upload.flags': '',
            'upload.extra_flags': extra,
            'upload.erase_cmd': '',
            'upload.use_1200bps_touch': 'false',
            'upload.wait_for_upload_port': 'false',
            'serial.disableDTR': 'false',
            'serial.disableRTS': 'false',
            'build.tarch': board['arch'],
            'build.target': board['target'] if board['arch'] == 'xtensa' else 'esp',
            'build.mcu': board['target'],
            'build.chip_variant': board['target'],
            'build.adf_board': board['id'],
            'build.core': 'esp32',
            'build.variant': board['variant'],
            'build.board': board['target'].upper() + '_DEV',
            'build.f_cpu': str(board['cpu_hz']) + 'L',
            'build.bootloader_addr': board['boot_offset'],
            'build.flash_size': '16MB',
            'build.flash_freq': '80m',
            'build.img_freq': '80m',
            'build.flash_mode': board['flash_mode'],
            'build.boot': 'qio',
            'build.boot_freq': '80m',
            'build.memory_type': '.',
            'build.partitions': 'adf',
            'build.defines': '-DBOARD_HAS_PSRAM',
            'build.loop_core': '-DARDUINO_RUNNING_CORE=1',
            'build.event_core': '-DARDUINO_EVENT_RUNNING_CORE=1',
            'build.usb_mode': 1,
            'build.cdc_on_boot': board['usb_cdc'],
            'build.msc_on_boot': 0,
            'build.dfu_on_boot': 0,
        }
        for speed in (921600, 460800, 115200):
            values[f'menu.UploadSpeed.{speed}'] = speed
            values[f'menu.UploadSpeed.{speed}.upload.speed'] = speed
        lines += [prefix + key + '=' + str(value) for key, value in values.items()]
    return '\n'.join(lines) + '\n'


@contextmanager
def installation_index(output):
    """Serve a job-local index without changing the port in the downloadable bundle."""
    filename = 'package_esp_adf_index.json'
    index = json.loads((output / filename).read_text())
    platform = index['packages'][0]['platforms'][0]
    archive = platform['archiveFileName']
    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        (root / archive).symlink_to((output / archive).resolve())
        handler = partial(SimpleHTTPRequestHandler, directory=folder)
        with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
            url = f'http://127.0.0.1:{server.server_port}'
            platform['url'] = f'{url}/{archive}'
            (root / filename).write_text(json.dumps(index))
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            try:
                yield f'{url}/{filename}'
            finally:
                server.shutdown()
                thread.join()


def package(args):
    repo = pathlib.Path(__file__).resolve().parents[2]
    boards = arduino_profiles(args.board)
    # Fail early before copying hundreds of megabytes if a tool index is incomplete.
    package_tools(boards, json.loads(args.esp32_index.read_text())['packages'][0])
    if args.cn_esp32_index:
        package_tools(boards, json.loads(args.cn_esp32_index.read_text())['packages'][0])
    destination = args.output / ('esp-adf-' + args.version)
    if destination.exists():
        raise ValueError(f'Package staging directory already exists: {destination}')
    destination.mkdir(parents=True)
    for folder in ('cores', 'variants', 'tools', 'libraries'):
        shutil.copytree(args.arduino_core / folder, destination / folder, symlinks=True)
    shutil.copy2(pathlib.Path(__file__).with_name('validate_layout.py'), destination / 'tools/validate_adf_layout.py')
    for filename in ('programmers.txt', 'LICENSE.md', 'LICENSE'):
        source = args.arduino_core / filename
        if source.exists():
            shutil.copy2(source, destination / filename)
    properties = platform_properties(args.arduino_core)
    properties['version'] = args.version
    (destination / 'platform.txt').write_text('\n'.join(key + '=' + value for key, value in properties.items()) + '\n')
    (destination / 'boards.txt').write_text(board_properties(boards, args.sdk))
    for board in boards:
        source = args.sdk / board['id']
        shutil.copytree(source, destination / 'sdk' / board['id'])
    library = destination / 'libraries/ESPADF'
    (library / 'src').mkdir(parents=True)
    shutil.copy2(pathlib.Path(__file__).with_name('adf_board_compat.cpp'), library / 'src')
    for folder in ('arduino', 'include'):
        for path in (repo / 'components/adf_lang' / folder).glob('*.h'):
            shutil.copy2(path, library / 'src')
    content = (repo / 'components/adf_lang/arduino/library.properties').read_text()
    content = content.replace('architectures=esp32,esp32s3,esp32p4,esp32s31', 'architectures=esp32')
    (library / 'library.properties').write_text(content)
    files = community_bundle(repo, args.output)
    for name, data in files.items():
        if name.startswith('arduino/'):
            path = library / 'examples' / name.split('/', 1)[1]
        elif name.startswith(('examples/', 'stubs/')) or name == 'SHA256SUMS':
            continue
        else:
            path = library / 'extras' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    if args.export_sdcard:
        card = args.output / 'sdcard'
        card.mkdir(exist_ok=True)
        for name in MEDIA:
            shutil.copy2(START / 'sdcard' / name, card / name)
    archive = args.output / (destination.name + '.tar.gz')
    with tarfile.open(archive, 'w:gz', compresslevel=1) as output:
        output.add(destination, arcname=destination.name)
    checksum = digest(archive)
    index = build_index(args.version, boards, archive, checksum, args.base_url, args.esp32_index)
    (args.output / 'package_esp_adf_index.json').write_text(json.dumps(index, indent=2) + '\n')
    if args.cn_esp32_index:
        cn_url = args.cn_base_url or args.base_url
        cn_index = build_index(args.version, boards, archive, checksum, cn_url, args.cn_esp32_index)
        (args.output / 'package_esp_adf_index_cn.json').write_text(json.dumps(cn_index, indent=2) + '\n')
    print(f'Created {archive} ({archive.stat().st_size // 1024 // 1024} MiB)')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--arduino-core', type=pathlib.Path, required=True)
    parser.add_argument('--sdk', type=pathlib.Path, required=True)
    parser.add_argument('--output', type=pathlib.Path, required=True)
    parser.add_argument('--esp32-index', type=pathlib.Path, required=True)
    parser.add_argument('--cn-esp32-index', type=pathlib.Path)
    parser.add_argument('--base-url', required=True)
    parser.add_argument('--cn-base-url')
    parser.add_argument('--version', default='0.1.0-dev.20261211')
    parser.add_argument('--board', action='append')
    parser.add_argument('--export-sdcard', action='store_true',
                        help='Copy local adf_examples/lang/sdcard media outside the package')
    parser.add_argument('--install-with', type=pathlib.Path, help='Install the generated package with Arduino CLI')
    args = parser.parse_args()
    package(args)
    if args.install_with:
        with installation_index(args.output) as url:
            cli = [args.install_with, 'core']
            for attempt in range(3):
                try:
                    subprocess.run([*cli, 'update-index', '--additional-urls', url], check=True)
                    subprocess.run([*cli, 'install', f'esp_adf:esp32@{args.version}', '--additional-urls', url],
                                   check=True)
                    break
                except subprocess.CalledProcessError:
                    if attempt == 2:
                        raise


if __name__ == '__main__':
    main()
