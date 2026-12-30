# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Board profiles, component versions and SDK fixtures checked before cross-compilation."""

import hashlib
import json
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from urllib.request import urlopen

import yaml

import boards
import samples

sys.path.insert(0, str(samples.ROOT / 'tools/arduino'))
from build_sdk import sdk_defaults
from package_boards import board_properties, installation_index, load_sdk, package_tools


COMPONENTS = samples.ROOT / 'components'


def manifest(component):
    return yaml.safe_load((COMPONENTS / component / 'idf_component.yml').read_text())


class ComponentVersions(unittest.TestCase):
    @staticmethod
    def _parse_beta(version):
        major, minor, rest = version.split('.', 2)
        patch, *pre = rest.split('-', 1)
        return (int(major), int(minor), int(patch), pre[0] if pre else '~')

    def test_declared_dependencies(self):
        self.assertIn('## v' + manifest('adf_lang')['version'],
                      (COMPONENTS / 'adf_lang/CHANGELOG.md').read_text().splitlines())
        deps = manifest('adf_lang')['dependencies']
        for name, dep in deps.items():
            if 'override_path' not in dep:
                continue
            component = name.split('/')[-1]
            with self.subTest(component=component):
                self.assertEqual('../' + component, dep['override_path'])
                ver = manifest(component)['version']
                spec = dep['version']
                self.assertIn('## v' + ver,
                              (COMPONENTS / component / 'CHANGELOG.md').read_text().splitlines())
                self.assertTrue(spec.startswith(('~', '^')))
                floor = self._parse_beta(spec[1:])
                target = self._parse_beta(ver)
                ceiling = (floor[0], floor[1] + 1, 0, '') if spec[0] == '~' or floor[0] == 0 else (floor[0] + 1, 0, 0, '')
                self.assertTrue(floor <= target < ceiling)


class BoardTests(unittest.TestCase):
    def test_support_and_wrong_language(self):
        self.assertEqual({'esp32s3', 'esp32s31', 'esp32p4'}, {b['target'] for b in boards.arduino_profiles()})
        self.assertEqual('esp32_s3_korvo_2_3', boards.micropython_profile('esp32s3')['id'])
        with self.assertRaises(ValueError):
            boards.micropython_profile('esp32s31')
        with self.assertRaises(ValueError):
            boards.arduino_profiles(['unknown_board'])

    def test_community_config_checks_board_and_enabled_features(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'sdkconfig'
            path.write_text('CONFIG_ESP_BOARD_NAME="other"\n# CONFIG_ADF_LANG_CAPTURE is not set\n')
            with self.assertRaises(ValueError) as caught:
                boards.check_config(path, 'lab')
            self.assertIn('CONFIG_ADF_LANG_CAPTURE=y', str(caught.exception))
            self.assertIn('CONFIG_ESP_BOARD_NAME="lab"', str(caught.exception))

    def test_agent_clock_fallback(self):
        for board in boards.arduino_profiles():
            defaults = sdk_defaults(samples.ROOT, board['target'])
            self.assertIn('CONFIG_LWIP_SNTP_MAX_SERVERS=3', defaults.splitlines())

    def test_arduino_toolchains(self):
        profiles = boards.arduino_profiles()
        upstream = {'tools': [dict(name='esp-rv32', version='2512-cn'), dict(name='esp-x32', version='2512-cn'),
                              dict(name='esptool_py', version='5.3.1-cn')]}
        self.assertCountEqual(package_tools(profiles, upstream), upstream['tools'])
        global_upstream = {'tools': [dict(name='esp-rv32', version='2512'), dict(name='esp-x32', version='2512'),
                                     dict(name='esptool_py', version='5.3.1')]}
        self.assertCountEqual(package_tools(profiles, global_upstream), global_upstream['tools'])
        with patch('package_boards.load_sdk', return_value={'extra_flash': [], 'app_size': 0x760000}):
            props = dict(line.split('=', 1) for line in board_properties(profiles, None).splitlines())
        for board in profiles:
            with self.subTest(board=board['id']):
                s3 = board['target'] == 'esp32s3'
                prefix = board['id'] + '.build.'
                self.assertEqual('xtensa' if s3 else 'riscv32', props[prefix + 'tarch'])
                self.assertEqual('esp32s3' if s3 else 'esp', props[prefix + 'target'])
                self.assertEqual(board['boot_offset'], props[prefix + 'bootloader_addr'])
                self.assertCountEqual(['esp-x32' if s3 else 'esp-rv32', 'esptool_py'],
                                      [t['name'] for t in package_tools([board], upstream)])
        upstream['tools'].pop(1)
        with self.assertRaisesRegex(ValueError, 'esp-x32'):
            package_tools(profiles, upstream)

    def test_ci_matrix(self):
        source = samples.ROOT / '.gitlab/ci/adf-lang.yml'
        pipeline = yaml.safe_load((samples.ROOT / '.gitlab-ci.yml').read_text())
        self.assertIn({'local': '/.gitlab/ci/adf-lang.yml'}, pipeline['include'])
        apps = yaml.safe_load((samples.ROOT / 'tools/ci/apps.yaml').read_text())
        unity = next(app for app in apps['TEST_APPS'] if app['app_dir'] == 'components/adf_lang/test_apps')
        self.assertEqual({b['target'] for b in boards.catalog()}, set(unity['board']))
        jobs = yaml.load(source.read_text(), Loader=yaml.BaseLoader)
        package = jobs['adf_lang_arduino_board_package']
        arduino = package['parallel']['matrix']
        self.assertIn('fetch_idf_branch "v6.1.1"', package['script'])
        artifacts = package['artifacts']['paths']
        self.assertIn('build/adf_lang_arduino/dist/esp-adf-arduino.zip', artifacts)
        self.assertFalse(any('/sketches/' in path for path in artifacts))
        mp = jobs['adf_lang_micropython_build']['parallel']['matrix']
        self.assertCountEqual([b['id'] for b in boards.arduino_profiles()],
                              [board for row in arduino for board in row['ADF_LANG_ARDUINO_BOARD']])
        self.assertCountEqual([b['id'] for b in boards.catalog() if b.get('micropython')],
                              [boards.micropython_profile(row['ADF_LANG_MP_TARGET'],
                                                          row.get('ADF_LANG_MP_BOARD'))['id'] for row in mp])
        self.assertEqual({'esp32s3': 'v5.5.3', 'esp32p4': 'v5.5.5'},
                         {row['ADF_LANG_MP_TARGET']: row['ADF_LANG_MP_IDF'] for row in mp})
        gh_wf = yaml.load((samples.ROOT / '.github/workflows/release_adf_lang.yml').read_text(), Loader=yaml.BaseLoader)
        self.assertEqual(['master'], gh_wf['on']['push']['branches'])
        self.assertNotIn('tags', gh_wf['on']['push'])
        self.assertIn('components/adf_lang/idf_component.yml', gh_wf['on']['push']['paths'])
        gh_jobs = gh_wf['jobs']
        self.assertEqual('write', gh_jobs['publish_release']['permissions']['contents'])
        self.assertIn("github.ref == 'refs/heads/master'", gh_jobs['publish_release']['if'])
        gh_ard = gh_jobs['build_arduino']['strategy']['matrix']['include']
        self.assertEqual({b['id']: b['target'] for b in boards.arduino_profiles()},
                         {row['board']: row['target'] for row in gh_ard})
        gh_mp = gh_jobs['build_micropython']['strategy']['matrix']['include']
        self.assertEqual({'esp32s3': 'v5.5.3', 'esp32p4': 'v5.5.5'},
                         {row['target']: row['idf'] for row in gh_mp})

    def test_profile_boot_offsets(self):
        self.assertEqual({'esp32s3': '0x0', 'esp32p4': '0x2000', 'esp32s31': '0x2000'},
                         {b['target']: b['boot_offset'] for b in boards.catalog()})

    def test_explicit_choice_for_shared_target(self):
        items = boards.catalog()
        items.append(dict(boards.micropython_profile('esp32p4'), id='lab_p4'))
        with patch.object(boards, 'catalog', return_value=items):
            with self.assertRaises(ValueError):
                boards.micropython_profile('esp32p4')
            self.assertEqual('lab_p4', boards.micropython_profile('esp32p4', 'lab_p4')['id'])


class PackagingTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def test_parallel_installations_keep_their_own_index_and_archive(self):
        filename = 'package_esp_adf_index.json'
        archive = 'esp-adf-test.tar.gz'
        url = 'http://127.0.0.1:18189/' + archive
        for board in ('p4', 's31'):
            output = self.root / board
            output.mkdir()
            platform = {'archiveFileName': archive, 'url': url, 'version': board}
            (output / filename).write_text(json.dumps({'packages': [{'platforms': [platform]}]}))
            (output / archive).write_bytes(board.encode())
        with installation_index(self.root / 'p4') as p4, installation_index(self.root / 's31') as s31:
            self.assertNotEqual(p4, s31)
            for board, endpoint in [('p4', p4), ('s31', s31)]:
                with urlopen(endpoint, timeout=5) as response:
                    platform = json.load(response)['packages'][0]['platforms'][0]
                self.assertEqual(board, platform['version'])
                with urlopen(platform['url'], timeout=5) as response:
                    self.assertEqual(board.encode(), response.read())
                original = json.loads((self.root / board / filename).read_text())
                self.assertEqual(url, original['packages'][0]['platforms'][0]['url'])

    def test_wrong_board_and_misdirected_models(self):
        board = boards.arduino_profiles(['esp32_p4x_function_ev_board'])[0]
        sdk = self.root / board['id']
        (sdk / 'bin').mkdir(parents=True)
        layout = [(1, 2, 0x11000, 0x6000, b'nvs'), (1, 1, 0x17000, 0x1000, b'phy_init'),
                  (0, 0, 0x20000, 0x760000, b'factory'), (1, 0x82, 0x780000, 0x80000, b'model')]

        def write_table():
            data = b''.join(struct.pack('<HBBII16sI', 0x50aa, *item, 0) for item in layout)
            footer = b'\xeb\xeb' + b'\xff' * 14 + hashlib.md5(data).digest()
            (sdk / 'bin/partition-table.bin').write_bytes((data + footer).ljust(3072, b'\xff'))

        write_table()
        data = b'\0' * 4 + b'wn9_hilexin' + b'\0' * 160
        (sdk / 'bin/srmodels.bin').write_bytes(data)
        model = dict(file='bin/srmodels.bin', bytes=len(data), offset='0x780000',
                     sha256=hashlib.sha256(data).hexdigest())

        def load(payloads, name=board['id']):
            profile = dict(board=name, target='esp32p4', extra_flash=payloads)
            (sdk / 'sdk-profile.json').write_text(json.dumps(profile))
            return load_sdk(self.root, board)

        self.assertEqual(board['id'], load([model])['board'])
        with self.assertRaisesRegex(ValueError, 'board or chip'):
            load([model], 'another_p4')
        for payloads in ([], [model, model], [dict(model, offset='0x11000')], [dict(model, offset='0x20000')]):
            with self.subTest(payloads=payloads), self.assertRaisesRegex(ValueError, 'model partition'):
                load(payloads)
        original = layout[-1]
        for change in ({1: 0x81}, {3: 0x81000}, {4: b'other'}):
            layout[-1] = tuple(change.get(i, v) for i, v in enumerate(original))
            write_table()
            with self.assertRaisesRegex(ValueError, 'partition layout'):
                load([model])

    def test_sdk_defaults_reject_conflicting_values(self):
        for name in ('tools/arduino/sdkconfig.defaults', 'components/adf_lang/sdkconfig.features',
                     'components/adf_lang/test_apps/sdkconfig.defaults.esp32p4'):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('CONFIG_AUDIO=y\n')
        self.assertEqual('CONFIG_AUDIO=y\n', sdk_defaults(self.root, 'esp32p4'))
        path.write_text('# CONFIG_AUDIO is not set\n')
        with self.assertRaisesRegex(ValueError, 'CONFIG_AUDIO'):
            sdk_defaults(self.root, 'esp32p4')

    def test_installed_sketches_match_categories_and_sources(self):
        for name, source in samples.inventory().items():
            if name.startswith('arduino/'):
                dest = self.root / name.removeprefix('arduino/')
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, dest)
        samples.verify_installed(self.root)
        header = self.root / 'network/LiveAV/ADFExampleSerial.h'
        header.rename(self.root / header.name)
        with self.assertRaisesRegex(ValueError, 'inventory'):
            samples.verify_installed(self.root)
        (self.root / header.name).rename(header)
        sketch = self.root / 'basic/FirstTone/FirstTone.ino'
        sketch.rename(self.root / sketch.name)
        with self.assertRaisesRegex(ValueError, 'inventory'):
            samples.verify_installed(self.root)
        (self.root / sketch.name).rename(sketch)
        sketch.write_text('void setup() {}')
        with self.assertRaisesRegex(ValueError, 'differs'):
            samples.verify_installed(self.root)

    def test_missing_one_or_both_examples_and_empty_file(self):
        for src in samples.inventory().values():
            dest = self.root / src.relative_to(samples.ROOT)
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dest)
        samples.inventory(self.root)
        folder = self.root / samples.START.relative_to(samples.ROOT) / 'basic/FirstTone'
        (folder / 'FirstTone.py').write_bytes(b'')
        with self.assertRaisesRegex(ValueError, 'Empty file'):
            samples.inventory(self.root)
        for name in ('FirstTone.py', 'FirstTone.ino'):
            (folder / name).unlink()
            with self.assertRaisesRegex(ValueError, 'FirstTone'):
                samples.inventory(self.root)


if __name__ == '__main__':
    unittest.main()
