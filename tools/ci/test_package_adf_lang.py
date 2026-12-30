# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: LicenseRef-Espressif-Modified-MIT

"""Exercise the same archive builder invoked by both release jobs."""

from contextlib import nullcontext
import hashlib
import io
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch
from zipfile import ZipFile

import package_adf_lang as packages
import release_adf_lang_github as gh_release
from samples import inventory, MEDIA, PAIRED, write_archive


# Independent reference layout shared with the on-device filesystem.
MP_LAYOUT = (
    (1, 2, 0x9000, 0x6000, b'nvs'),
    (1, 1, 0xf000, 0x1000, b'phy_init'),
    (0, 0, 0x10000, 0x770000, b'factory'),
    (1, 0x82, 0x780000, 0x80000, b'model'),
    (1, 0x81, 0x800000, 0x800000, b'vfs'),
)


class StarterPackageTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.build = Path(work.name)

    def firmware(self, chip, board, offset, dual=False):
        (self.build / 'sdkconfig').write_text(f'CONFIG_IDF_TARGET="{chip}"\nCONFIG_ESP_BOARD_NAME="{board}"\n')
        images = {offset: 'bootloader/bootloader.bin', '0x8000': 'partition_table/partition-table.bin',
                  '0x20000' if dual else '0x10000': 'micropython.bin',
                  '0xe20000' if dual else '0x780000': 'srmodels/srmodels.bin'}
        layout = MP_LAYOUT
        if dual:
            images['0x18000'] = 'ota_data_initial.bin'
            layout = MP_LAYOUT[:2] + packages.DUAL_PARTITIONS
        for name in images.values():
            path = self.build / name
            path.parent.mkdir(exist_ok=True)
            path.write_bytes(b'firmware')
        if dual:
            (self.build / 'ota_data_initial.bin').write_bytes(b'\xff' * 0x2000)
        table = b''.join(struct.pack('<HBBII16sI', 0x50aa, *part, 0) for part in layout)
        table += b'\xeb\xeb' + b'\xff' * 14 + hashlib.md5(table).digest()
        (self.build / 'partition_table/partition-table.bin').write_bytes(table.ljust(0xc00, b'\xff'))
        (self.build / 'srmodels/srmodels.bin').write_bytes(b'\x01\0\0\0wn9_hilexin' + bytes(200))
        (self.build / 'flasher_args.json').write_text(json.dumps({
            'flash_files': images, 'extra_esptool_args': {'chip': chip},
            'write_flash_args': ['--flash_size', '16MB'],
        }))
        lines = ['--flash_size 16MB'] + [f'{key} {value}' for key, value in images.items()]
        (self.build / 'flash_args').write_text('\n'.join(lines) + '\n')

    def check_samples(self, archive, *, paired=False):
        self.assertEqual(13, len(PAIRED))
        self.assertFalse(any(n.startswith('sdcard/') for n in archive.namelist()))
        expected = {name: path for name, path in inventory().items() if paired or not name.startswith('arduino/')}
        self.assertEqual(set(expected), {n for n in archive.namelist() if n in expected
                                         or n.startswith(('examples/', 'arduino/'))})
        checksums = [f'{hashlib.sha256(archive.read(name)).hexdigest()}  {name}'
                     for name in archive.namelist() if name != 'SHA256SUMS']
        self.assertCountEqual(checksums, archive.read('SHA256SUMS').decode().splitlines())
        for name, source in expected.items():
            self.assertEqual(source.read_bytes(), archive.read(name), name)
        self.assertEqual({f'examples/{group}/{name}.py' for name, group in PAIRED.items()},
                         {name for name in archive.namelist() if name.endswith('.py')})
        for guide in ('README.md', 'README_CN.md'):
            commands = re.findall(r'\brun (examples/[\w/]+\.py)', archive.read(guide).decode())
            self.assertIn('examples/basic/BoardInfo.py', commands)
            for path in commands:
                self.assertIn(path, archive.namelist(), guide)

    def test_usb_instructions_copy_missing_samples_only(self):
        files = inventory()

        def command(guide):
            return files[guide].read_text().split('mount sdcard + exec "', 1)[1].split('"', 1)[0]

        source = self.build / 'sdcard'
        source.mkdir()
        for name in MEDIA:
            (source / name).write_bytes(name.encode())

        def sd_open(name, mode):
            return open(source / name, mode)

        code = command('README.md')
        self.assertEqual(code, command('README_CN.md'))
        card = self.build / 'card'
        card.mkdir()
        (card / 'TONE.WAV').write_bytes(b'keep')
        adf = Mock()
        adf.SDCard.return_value = nullcontext(str(card))
        with patch.dict(sys.modules, adf=adf):
            env = dict(open=sd_open, print=lambda *args: None)
            adf.board_info.return_value = {'board': 'other'}
            with self.assertRaises(AssertionError):
                exec(code, env)
            adf.SDCard.assert_not_called()
            adf.board_info.return_value = {'board': 'BOARD_ID'}
            exec(code, env)
        self.assertEqual((card / 'TONE.WAV').read_bytes(), b'keep')
        self.assertEqual({p.name for p in card.iterdir()}, {'TONE.WAV', 'vad_trigger.mp3', 'clip.mp4'})
        for name in ('vad_trigger.mp3', 'clip.mp4'):
            self.assertEqual((card / name).read_bytes(), (source / name).read_bytes())

    def test_network_examples_consume_settings_before_wifi_even_on_failure(self):
        files = inventory()
        adf = Mock()
        adf.Wifi.side_effect = OSError('offline')
        for name, scheme in [('InternetRadio', 'http'), ('LiveAV', 'rtsp')]:
            script = files[f'examples/network/{name}.py'].read_text()
            for url in ('https://example.invalid', scheme + '://', scheme + '://user@example.invalid',
                        scheme + '://example.invalid/live'):
                valid = url.endswith('/live')
                env = dict(__name__='__main__', SSID='test', PASSWORD='test', URL=url, print=Mock())
                adf.Wifi.reset_mock()
                with self.subTest(name=name, url=url), patch.dict(sys.modules, adf=adf, time=Mock()):
                    with self.assertRaises(OSError if valid else ValueError):
                        exec(script, env)
                    self.assertEqual(valid, adf.Wifi.called)
                    self.assertFalse({'SSID', 'PASSWORD', 'URL'} & env.keys())

    def test_community_zip(self):
        output = self.build / 'out'
        subprocess.run([sys.executable, 'tools/arduino/package_samples.py', '--output', output],
                       cwd=packages.ROOT, check=True)
        with ZipFile(output / 'esp-adf-samples.zip') as archive:
            self.check_samples(archive, paired=True)
            catalog = json.loads(archive.read('examples.json'))
            self.assertEqual(set(catalog['categories']), {'basic', 'audio', 'video', 'network', 'ai'})
            self.assertEqual(catalog['paired_count'], catalog['arduino_total'])
            for group, names in catalog['categories'].items():
                for name in names:
                    self.assertIn(f'arduino/{group}/{name}/{name}.ino', archive.namelist())
                    self.assertIn(f'examples/{group}/{name}.py', archive.namelist())

    def test_reject_wrong_board_for_chip(self):
        self.firmware('esp32p4', 'esp32_s3_korvo_2_3', '0x2000')
        with self.assertRaisesRegex(ValueError, 'MicroPython board'):
            packages.micropython_files(self.build)

    def test_firmware_bundle(self):
        for chip, board, offset in [('esp32p4', 'esp32_p4x_function_ev_board', '0x2000'),
                                    ('esp32s3', 'esp32_s3_korvo_2_3', '0x0')]:
            self.firmware(chip, board, offset)
            path = packages.package('micropython', self.build, self.build)
            self.assertIn(board, path.name)
            with ZipFile(path) as archive:
                self.assertIn('--chip ' + chip, archive.read('BOARD.txt').decode())
                for line in archive.read('flash_args').decode().splitlines()[1:]:
                    self.assertIn(line.split()[1], archive.namelist())
                self.check_samples(archive)

    def test_dual_slot_bundle_rejects_stale_boot_selection(self):
        self.firmware('esp32s3', 'esp32_s3_korvo_2_3', '0x0', dual=True)
        path = packages.package('micropython', self.build, self.build)
        self.assertIn('-ota', path.name)
        with ZipFile(path) as archive:
            self.assertIn('0x18000 ota_data_initial.bin', archive.read('flash_args').decode())
            guide = archive.read('BOARD.txt').decode()
            self.assertEqual(guide.splitlines()[0], 'esp32_s3_korvo_2_3')
            self.assertIn('Back up VFS', guide)
        (self.build / 'ota_data_initial.bin').write_bytes(bytes(0x2000))
        with self.assertRaisesRegex(ValueError, 'OTA selection'):
            packages.package('micropython', self.build, self.build)

    def test_reject_stale_offsets_and_missing_files(self):
        self.firmware('esp32p4', 'esp32_p4x_function_ev_board', '0x0')
        with self.assertRaisesRegex(ValueError, 'image list'):
            packages.package('micropython', self.build, self.build)
        self.firmware('esp32p4', 'esp32_p4x_function_ev_board', '0x2000')
        (self.build / 'micropython.bin').unlink()
        with self.assertRaises(FileNotFoundError):
            packages.package('micropython', self.build, self.build)

    def test_reject_overlap_and_invalid_partition_table(self):
        for name, size in [('micropython.bin', 0x770001), ('bootloader/bootloader.bin', 0x6001)]:
            self.firmware('esp32p4', 'esp32_p4x_function_ev_board', '0x2000')
            with (self.build / name).open('wb') as image:
                image.truncate(size)
            with self.assertRaisesRegex(ValueError, 'partition bounds'):
                packages.micropython_files(self.build)
        self.firmware('esp32s3', 'esp32_s3_korvo_2_3', '0x0')
        path = self.build / 'partition_table/partition-table.bin'
        table = path.read_bytes()
        for bad in (table[:120], table[:80] + b'x' + table[81:], table[:177] + b'X' + table[178:]):
            path.write_bytes(bad)
            with self.assertRaisesRegex(ValueError, 'partition table'):
                packages.micropython_files(self.build)

    def test_reject_shifted_vfs_with_valid_checksum(self):
        self.firmware('esp32s3', 'esp32_s3_korvo_2_3', '0x0')
        table = self.build / 'partition_table/partition-table.bin'
        data = bytearray(table.read_bytes())
        struct.pack_into('<I', data, 4 * 32 + 4, 0x900000)
        data[176:192] = hashlib.md5(data[:160]).digest()
        table.write_bytes(data)
        with self.assertRaisesRegex(ValueError, 'partition table'):
            packages.micropython_files(self.build)

    def test_wakeword_needs_a_model_that_fits_before_vfs(self):
        self.firmware('esp32p4', 'esp32_p4x_function_ev_board', '0x2000')
        model = self.build / 'srmodels/srmodels.bin'
        for invalid in (b'', b'wrong' + bytes(200), model.read_bytes() + bytes(0x80000)):
            model.write_bytes(invalid)
            with self.assertRaisesRegex(ValueError, 'WakeNet'):
                packages.package('micropython', self.build, self.build)

    def test_arduino_bundle_and_checksum(self):
        name = 'esp-adf-0.1.0-ci.42.tar.gz'
        archive = self.build / name
        archive.write_bytes(b'board-package')
        digest_val = 'SHA-256:' + packages.digest(archive)
        platform = {'archiveFileName': name, 'url': 'http://127.0.0.1:18189/' + name,
                    'boards': [{'name': 'Test board'}], 'checksum': digest_val}
        (self.build / packages.INDEX).write_text(json.dumps({'packages': [{'platforms': [platform]}]}))
        with ZipFile(packages.package('arduino', self.build, self.build)) as bundle:
            self.assertFalse(any(n.startswith('sdcard/') for n in bundle.namelist()))
            self.assertIn(packages.INDEX, bundle.namelist())
            self.assertIn(name, bundle.namelist())
            for filename, source in inventory().items():
                if filename.startswith('README'):
                    self.assertEqual(source.read_bytes(), bundle.read(filename))
            self.assertIn('Test board', bundle.read('BOARD.txt').decode())
        release_url = 'https://github.com/espressif/esp-adf/releases/download/v3.0.0-beta1/' + name
        platform['url'] = release_url
        cn_platform = dict(platform, url='https://dl.espressif.cn/github_assets/espressif/esp-adf/releases/download/v3.0.0-beta1/' + name)
        (self.build / packages.INDEX).write_text(json.dumps({'packages': [{'platforms': [platform]}]}))
        (self.build / packages.CN_INDEX).write_text(json.dumps({'packages': [{'platforms': [cn_platform]}]}))
        with ZipFile(packages.package('arduino', self.build, self.build)) as bundle:
            self.assertIn(packages.CN_INDEX, bundle.namelist())
        for bad_url in ('http://example.org/' + name, 'https://user@github.com/org/repo/' + name,
                        'https://github.com/' + name):
            platform['url'] = bad_url
            (self.build / packages.INDEX).write_text(json.dumps({'packages': [{'platforms': [platform]}]}))
            with self.assertRaisesRegex(ValueError, 'URL'):
                packages.package('arduino', self.build, self.build)
        platform['url'] = release_url
        (self.build / packages.INDEX).write_text(json.dumps({'packages': [{'platforms': [platform]}]}))
        archive.write_bytes(b'wrong-package')
        with self.assertRaisesRegex(ValueError, 'checksum'):
            packages.package('arduino', self.build, self.build)

    def test_release_tag_repo_and_rolling_index_merge(self):
        self.assertEqual('1.0.0-beta1', gh_release.manifest_version())
        self.assertEqual(('1.0.0', False), gh_release.parse_release_tag('adf-lang-v1.0.0'))
        self.assertEqual(('1.0.0-beta1', True), gh_release.parse_release_tag('adf-lang-v1.0.0-beta1'))
        for invalid in ('3.0.0', 'v3.0', 'v3.0.0-beta1', 'adf-lang-v1.0', 'adf-lang-v1.0.0-bad/tag'):
            with self.assertRaises(ValueError):
                gh_release.parse_release_tag(invalid)
        for remote in ('git@github.com:espressif/esp-adf.git', 'https://github.com/espressif/esp-adf.git',
                       'espressif/esp-adf'):
            self.assertEqual('espressif/esp-adf', gh_release.parse_github_repo(remote))

        old_doc = {'packages': [
            {'name': 'esp_adf', 'platforms': [{'version': '1.0.0-beta1', 'url': 'u1'},
                                              {'version': '0.9.0', 'url': 'u0'}]},
            {'name': 'esp32', 'platforms': [], 'tools': [{'name': 'esp-rv32', 'version': '2510'}]},
        ]}
        new_doc = {'packages': [
            {'name': 'esp_adf', 'platforms': [{'version': '1.0.0-beta1', 'url': 'u1-updated'}]},
            {'name': 'esp32', 'platforms': [], 'tools': [{'name': 'esp-rv32', 'version': '2512'}]},
        ]}
        merged = gh_release.merge_index(old_doc, new_doc)
        self.assertEqual([('1.0.0-beta1', 'u1-updated'), ('0.9.0', 'u0')],
                         [(p['version'], p['url']) for p in merged['packages'][0]['platforms']])
        self.assertEqual([('esp-rv32', '2512'), ('esp-rv32', '2510')],
                         [(t['name'], t['version']) for t in merged['packages'][1]['tools']])

    def test_extract_board_sdks_and_publish_rolling_release(self):
        def make_board_zip(board_id):
            tgz_path = self.build / f'{board_id}.tar.gz'
            with tarfile.open(tgz_path, 'w:gz') as tf:
                payload = board_id.encode()
                info = tarfile.TarInfo(f'esp-adf-0.1.0/sdk/{board_id}/sdk-profile.json')
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))
                ignored = tarfile.TarInfo('esp-adf-0.1.0/platform.txt')
                ignored.size = 4
                tf.addfile(ignored, io.BytesIO(b'core'))
            zip_dest = self.build / f'esp-adf-arduino-{board_id}.zip'
            write_archive(zip_dest, {f'esp-adf-{board_id}.tar.gz': tgz_path, 'BOARD.txt': board_id.encode()})
            return zip_dest

        zips = [make_board_zip('b1'), make_board_zip('b2')]
        sdk_out = self.build / 'merged_sdk'
        self.assertEqual({'b1', 'b2'}, gh_release.extract_board_sdks(zips, sdk_out, {'b1', 'b2'}))
        self.assertEqual(b'b1', (sdk_out / 'b1/sdk-profile.json').read_bytes())
        self.assertEqual(b'b2', (sdk_out / 'b2/sdk-profile.json').read_bytes())
        self.assertFalse((sdk_out / 'platform.txt').exists())
        with self.assertRaisesRegex(ValueError, 'Duplicate'):
            gh_release.extract_board_sdks([zips[0], zips[0]], self.build / 'dup', {'b1'})

        dist = self.build / 'dist'
        dist.mkdir()
        (dist / 'esp-adf-1.0.0-beta1.tar.gz').write_bytes(b'combined-tar')
        (dist / 'esp-adf-samples.zip').write_bytes(b'samples')
        for idx_name, tool_ver in [(packages.INDEX, '2512'), (packages.CN_INDEX, '2512-cn')]:
            (dist / idx_name).write_text(json.dumps({'packages': [
                {'name': 'esp_adf', 'platforms': [{'version': '1.0.0-beta1'}]},
                {'name': 'esp32', 'platforms': [], 'tools': [{'name': 'esp-rv32', 'version': tool_ver}]},
            ]}))
        mp_zip = self.build / 'esp-adf-micropython-esp32_p4x_function_ev_board.zip'
        write_archive(mp_zip, {'BOARD.txt': b'p4'})

        uploaded = {}

        class FakeClient:
            repo = 'espressif/esp-adf'

            def ensure_release(self, tag, commit_sha, title, notes, prerelease):
                return {'tag': tag, 'prerelease': prerelease, 'assets': []}

            def download_asset(self, release, filename):
                if release['tag'] == gh_release.ROLLING_TAG and filename == packages.INDEX:
                    return json.dumps({'packages': [
                        {'name': 'esp_adf', 'platforms': [{'version': '0.9.0'}]},
                        {'name': 'esp32', 'platforms': [], 'tools': [{'name': 'esp-rv32', 'version': '2510'}]},
                    ]}).encode()
                return None

            def upload_asset(self, release, file_path, content_type='application/octet-stream'):
                uploaded.setdefault(release['tag'], {})[file_path.name] = file_path.read_bytes()

        gh_release.publish_release(FakeClient(), 'adf-lang-v1.0.0-beta1', 'deadbeef', '1.0.0-beta1',
                                   True, dist, [mp_zip])
        tag_assets = uploaded['adf-lang-v1.0.0-beta1']
        self.assertIn('esp-adf-1.0.0-beta1.tar.gz', tag_assets)
        self.assertIn('SHA256SUMS', tag_assets)
        self.assertIn(mp_zip.name, tag_assets)
        rolling_global = json.loads(uploaded[gh_release.ROLLING_TAG][packages.INDEX].decode())
        self.assertEqual(['1.0.0-beta1', '0.9.0'],
                         [p['version'] for p in rolling_global['packages'][0]['platforms']])


if __name__ == '__main__':
    unittest.main()
