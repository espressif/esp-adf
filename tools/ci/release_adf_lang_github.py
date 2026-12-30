#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Combine CI-built ADF language artifacts and publish them to GitHub Releases."""

import argparse
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/adf_lang'))
from boards import arduino_profiles, catalog
from package_adf_lang import CN_INDEX, INDEX, arduino_files

ROLLING_TAG = 'arduino-latest'
CORE_URL = 'https://github.com/espressif/arduino-esp32/releases/download/4.0.0/esp32-core-4.0.0.zip'
CORE_SHA256 = '94529fbcec06457dc84f04ce7e5b374e8a82b51b2bdb23ca9a2a719874350d25'
GLOBAL_ESP32_INDEX_URL = 'https://espressif.github.io/arduino-esp32/package_esp32_index.json'
CN_ESP32_INDEX_URL = 'https://espressif.github.io/arduino-esp32/package_esp32_index_cn.json'


def manifest_version(manifest_path=None):
    target = manifest_path or (ROOT / 'components/adf_lang/idf_component.yml')
    match = re.search(r'^version:\s*"([^"]+)"\s*$', target.read_text(encoding='utf-8'), re.M)
    if not match:
        raise ValueError(f'Missing version in {target}')
    return match.group(1)


def parse_release_tag(tag):
    match = re.fullmatch(r'adf-lang-v(\d+)\.(\d+)\.(\d+)(?:-(.+))?', tag)
    if not match:
        raise ValueError(f'Unsupported adf_lang release tag (expected adf-lang-vX.Y.Z): {tag}')
    major, minor, patch, pre = match.groups()
    version = f'{major}.{minor}.{patch}'
    if pre:
        if not re.fullmatch(r'[0-9A-Za-z.-]+', pre):
            raise ValueError(f'Invalid prerelease suffix in tag: {tag}')
        version += f'-{pre}'
    return version, bool(pre)


def parse_github_repo(remote):
    cleaned = remote.strip()
    if cleaned.endswith('.git'):
        cleaned = cleaned[:-4]
    for prefix in ('git@github.com:', 'ssh://git@github.com/', 'https://github.com/'):
        if cleaned.startswith(prefix):
            cleaned = cleaned[len(prefix):]
            break
    if not re.fullmatch(r'[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+', cleaned):
        raise ValueError(f'Invalid GitHub repository specification: {remote}')
    return cleaned


def verify_zip_checksums(zip_path):
    with zipfile.ZipFile(zip_path) as archive:
        if 'SHA256SUMS' not in archive.namelist():
            raise ValueError(f'Missing SHA256SUMS in {zip_path.name}')
        expected = {}
        for line in archive.read('SHA256SUMS').decode('utf-8').splitlines():
            digest_hex, name = line.split('  ', 1)
            expected[name] = digest_hex
        actual = [n for n in archive.namelist() if n != 'SHA256SUMS']
        if set(actual) != set(expected):
            raise ValueError(f'Archive file list mismatch in {zip_path.name}')
        for name in actual:
            sha = hashlib.sha256()
            with archive.open(name) as entry:
                for block in iter(lambda: entry.read(1024 * 1024), b''):
                    sha.update(block)
            if sha.hexdigest() != expected[name]:
                raise ValueError(f'Checksum mismatch for {name} in {zip_path.name}')


def extract_board_sdks(arduino_zips, sdk_root, expected_boards=None):
    if expected_boards is None:
        expected_boards = {b['id'] for b in arduino_profiles()}
    seen = set()
    sdk_root.mkdir(parents=True, exist_ok=True)
    for zip_path in sorted(arduino_zips):
        verify_zip_checksums(zip_path)
        with zipfile.ZipFile(zip_path) as outer:
            tar_names = [n for n in outer.namelist() if n.endswith('.tar.gz')]
            if len(tar_names) != 1:
                raise ValueError(f'Expected one .tar.gz inside {zip_path.name}')
            with outer.open(tar_names[0]) as tar_stream, tarfile.open(fileobj=tar_stream, mode='r|gz') as tar:
                root_name = None
                boards_in_zip = set()
                for member in tar:
                    parts = pathlib.PurePosixPath(member.name).parts
                    if not parts or '..' in parts or member.name.startswith('/'):
                        raise ValueError(f'Unsafe tar path in {zip_path.name}: {member.name}')
                    if root_name is None:
                        root_name = parts[0]
                    if len(parts) < 3 or parts[:2] != (root_name, 'sdk'):
                        continue
                    rel = pathlib.Path(*parts[2:])
                    boards_in_zip.add(rel.parts[0])
                    target = sdk_root / rel
                    if member.isdir():
                        target.mkdir(parents=True, exist_ok=True)
                    elif member.isfile():
                        target.parent.mkdir(parents=True, exist_ok=True)
                        src = tar.extractfile(member)
                        if src is None:
                            raise ValueError(f'Unreadable tar entry: {member.name}')
                        with src, target.open('wb') as dst:
                            for block in iter(lambda: src.read(1024 * 1024), b''):
                                dst.write(block)
                    else:
                        raise ValueError(f'Unsupported tar entry type in SDK: {member.name}')
                if len(boards_in_zip) != 1:
                    raise ValueError(f'Expected one SDK board in {zip_path.name}, got {sorted(boards_in_zip)}')
                board_id = next(iter(boards_in_zip))
                if board_id in seen:
                    raise ValueError(f'Duplicate SDK board archive: {board_id}')
                seen.add(board_id)
    if seen != set(expected_boards):
        raise ValueError(f'Board SDK set {sorted(seen)} does not match expected {sorted(expected_boards)}')
    return seen


def merge_index(existing_doc, new_doc):
    if not existing_doc:
        return new_doc
    merged = json.loads(json.dumps(new_doc))
    new_pkg = merged['packages'][0]
    new_version = new_pkg['platforms'][0]['version']
    old_adf = next((p for p in existing_doc.get('packages', []) if p.get('name') == 'esp_adf'), None)
    if old_adf:
        prior = [p for p in old_adf.get('platforms', []) if p.get('version') != new_version]
        new_pkg['platforms'].extend(prior)
    if len(merged['packages']) > 1:
        tool_pkg = merged['packages'][1]
        known = {(t['name'], t['version']) for t in tool_pkg.get('tools', [])}
        old_tools = next((p for p in existing_doc.get('packages', []) if p.get('name') == tool_pkg.get('name')), None)
        if old_tools:
            for item in old_tools.get('tools', []):
                key = (item.get('name'), item.get('version'))
                if key not in known and all(key):
                    tool_pkg['tools'].append(item)
                    known.add(key)
    return merged


def download_file(url, dest, expected_sha256=None):
    if not dest.exists():
        req = urllib.request.Request(url, headers={'User-Agent': 'esp-adf-ci'})
        with urllib.request.urlopen(req, timeout=120) as resp, dest.open('wb') as out:
            for block in iter(lambda: resp.read(1024 * 1024), b''):
                out.write(block)
    if expected_sha256:
        sha = hashlib.sha256(dest.read_bytes()).hexdigest()
        if sha != expected_sha256:
            raise ValueError(f'Checksum mismatch for {dest.name}: {sha}')


class GitHubReleases:
    def __init__(self, repo, token, api_base='https://api.github.com', upload_base='https://uploads.github.com'):
        self.repo = repo
        self.token = token
        self.api_base = api_base.rstrip('/')
        self.upload_base = upload_base.rstrip('/')

    def _headers(self, accept='application/vnd.github+json', extra=None):
        headers = {
            'Authorization': f'Bearer {self.token}',
            'Accept': accept,
            'X-GitHub-Api-Version': '2022-11-28',
            'User-Agent': 'esp-adf-ci',
        }
        if extra:
            headers.update(extra)
        return headers

    def _request_json(self, method, url, payload=None):
        data = None if payload is None else json.dumps(payload).encode('utf-8')
        extra = {'Content-Type': 'application/json'} if data is not None else None
        req = urllib.request.Request(url, data=data, method=method, headers=self._headers(extra=extra))
        with urllib.request.urlopen(req, timeout=60) as resp:
            raw = resp.read()
            return json.loads(raw.decode('utf-8')) if raw else None

    def ensure_release(self, tag, commit_sha, title, notes, prerelease):
        tag_q = urllib.parse.quote(tag, safe='')
        url = f'{self.api_base}/repos/{self.repo}/releases/tags/{tag_q}'
        try:
            return self._request_json('GET', url)
        except urllib.error.HTTPError as err:
            if err.code != 404:
                raise
        create_url = f'{self.api_base}/repos/{self.repo}/releases'
        body = {
            'tag_name': tag,
            'name': title,
            'body': notes,
            'draft': False,
            'prerelease': bool(prerelease),
            'make_latest': 'false',
        }
        if commit_sha:
            body['target_commitish'] = commit_sha
        return self._request_json('POST', create_url, body)

    def download_asset(self, release, filename):
        asset = next((a for a in release.get('assets', []) if a.get('name') == filename), None)
        if not asset:
            return None
        url = f"{self.api_base}/repos/{self.repo}/releases/assets/{asset['id']}"
        req = urllib.request.Request(url, headers=self._headers(accept='application/octet-stream'))
        with urllib.request.urlopen(req, timeout=60) as resp:
            return resp.read()

    def upload_asset(self, release, file_path, content_type='application/octet-stream'):
        existing = next((a for a in release.get('assets', []) if a.get('name') == file_path.name), None)
        if existing:
            del_url = f"{self.api_base}/repos/{self.repo}/releases/assets/{existing['id']}"
            self._request_json('DELETE', del_url)
            release['assets'] = [a for a in release.get('assets', []) if a.get('id') != existing['id']]
        size = file_path.stat().st_size
        name_q = urllib.parse.quote(file_path.name, safe='')
        url = f"{self.upload_base}/repos/{self.repo}/releases/{release['id']}/assets?name={name_q}"
        headers = self._headers(extra={'Content-Type': content_type, 'Content-Length': str(size)})
        for attempt in range(3):
            try:
                with file_path.open('rb') as stream:
                    req = urllib.request.Request(url, data=stream, method='POST', headers=headers)
                    with urllib.request.urlopen(req, timeout=600) as resp:
                        uploaded = json.loads(resp.read().decode('utf-8'))
                release.setdefault('assets', []).append(uploaded)
                return uploaded
            except (urllib.error.URLError, TimeoutError):
                if attempt == 2:
                    raise
                time.sleep(2 * (attempt + 1))


def build_combined_arduino(work_dir, arduino_zips, version, repo_slug, tag, cn_base_url=''):
    sdk_dir = work_dir / 'sdk'
    extract_board_sdks(arduino_zips, sdk_dir)
    core_zip = work_dir / 'core.zip'
    core_url = os.environ.get('ADF_LANG_ARDUINO_CORE_URL', '').strip() or CORE_URL
    download_file(core_url, core_zip, CORE_SHA256)
    core_dir = work_dir / 'esp32-core-4.0.0'
    if not core_dir.exists():
        with zipfile.ZipFile(core_zip) as archive:
            archive.extractall(work_dir)
    global_idx = work_dir / 'package_esp32_index.json'
    cn_idx = work_dir / 'package_esp32_index_cn.json'
    download_file(GLOBAL_ESP32_INDEX_URL, global_idx)
    download_file(CN_ESP32_INDEX_URL, cn_idx)

    dist_dir = work_dir / 'dist'
    base_url = f'https://github.com/{repo_slug}/releases/download/{tag}'
    effective_cn_url = cn_base_url or os.environ.get('ADF_LANG_ARDUINO_CN_BASE_URL', '').strip() or base_url
    subprocess.run([
        sys.executable, str(ROOT / 'tools/arduino/package_boards.py'),
        '--arduino-core', str(core_dir),
        '--sdk', str(sdk_dir),
        '--output', str(dist_dir),
        '--esp32-index', str(global_idx),
        '--cn-esp32-index', str(cn_idx),
        '--base-url', base_url,
        '--cn-base-url', effective_cn_url,
        '--version', version,
    ], check=True)
    arduino_files(dist_dir)
    return dist_dir


def collect_micropython_zips(mp_zips):
    expected = {f"esp-adf-micropython-{b['id']}.zip" for b in catalog() if b.get('micropython')}
    by_name = {}
    for path in sorted(mp_zips):
        verify_zip_checksums(path)
        if path.name in by_name:
            raise ValueError(f'Duplicate MicroPython archive: {path.name}')
        by_name[path.name] = path
    if set(by_name) != expected:
        raise ValueError(f'MicroPython archives {sorted(by_name)} do not match expected {sorted(expected)}')
    return list(by_name.values())


def publish_release(client, tag, commit_sha, version, prerelease, dist_dir, mp_zips):
    archive = dist_dir / f'esp-adf-{version}.tar.gz'
    samples_zip = dist_dir / 'esp-adf-samples.zip'
    global_idx = dist_dir / INDEX
    cn_idx = dist_dir / CN_INDEX
    assets = [archive, global_idx, cn_idx, samples_zip, *mp_zips]

    sums_path = dist_dir / 'SHA256SUMS'
    sums_lines = [f'{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n' for p in sorted(assets, key=lambda p: p.name)]
    sums_path.write_text(''.join(sums_lines), encoding='utf-8')
    assets.append(sums_path)

    rolling_base = f'https://github.com/{client.repo}/releases/download/{ROLLING_TAG}'
    notes = (
        f'ESP-ADF Arduino and MicroPython packages for `{version}`.\n\n'
        f'- Arduino Boards Manager URL (Global): `{rolling_base}/{INDEX}`\n'
        f'- Arduino Boards Manager URL (China mirror): `{rolling_base}/{CN_INDEX}`\n'
    )
    release = client.ensure_release(tag, commit_sha, f'ADF Language Packages {tag}', notes, prerelease)
    for item in assets:
        ctype = 'application/json' if item.suffix == '.json' else 'application/octet-stream'
        client.upload_asset(release, item, ctype)

    rolling_notes = (
        'Rolling Arduino Boards Manager index for ESP-ADF (`esp_adf:esp32`).\n\n'
        f'- Global URL: `{rolling_base}/{INDEX}`\n'
        f'- China mirror URL: `{rolling_base}/{CN_INDEX}`\n'
    )
    rolling = client.ensure_release(ROLLING_TAG, commit_sha, 'ESP-ADF Arduino Boards Manager Index', rolling_notes, True)
    rolling_dir = dist_dir / 'rolling'
    rolling_dir.mkdir(exist_ok=True)
    for name, src in ((INDEX, global_idx), (CN_INDEX, cn_idx)):
        prior_bytes = client.download_asset(rolling, name)
        prior_doc = None
        if prior_bytes:
            parsed = json.loads(prior_bytes.decode('utf-8'))
            if isinstance(parsed, dict) and isinstance(parsed.get('packages'), list):
                prior_doc = parsed
        merged = merge_index(prior_doc, json.loads(src.read_text(encoding='utf-8')))
        out_file = rolling_dir / name
        out_file.write_text(json.dumps(merged, indent=2) + '\n', encoding='utf-8')
        client.upload_asset(rolling, out_file, 'application/json')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tag', default='', help='Release tag (defaults to adf-lang-v<manifest version>)')
    parser.add_argument('--commit', default='')
    parser.add_argument('--repo', required=True, help='GitHub owner/repo or remote URL')
    parser.add_argument('--work', type=pathlib.Path, required=True)
    parser.add_argument('--arduino-zip', type=pathlib.Path, action='append', required=True)
    parser.add_argument('--micropython-zip', type=pathlib.Path, action='append', required=True)
    parser.add_argument('--cn-base-url', default='')
    parser.add_argument('--token-env', default='GH_PUSH_TOKEN')
    parser.add_argument('--dry-run', action='store_true')
    args = parser.parse_args()

    expected_ver = manifest_version()
    tag = args.tag or f'adf-lang-v{expected_ver}'
    version, prerelease = parse_release_tag(tag)
    if version != expected_ver:
        raise ValueError(f'Release tag {tag} does not match adf_lang manifest version {expected_ver}')
    repo_slug = parse_github_repo(args.repo)
    mp_zips = collect_micropython_zips(args.micropython_zip)
    args.work.mkdir(parents=True, exist_ok=True)
    dist_dir = build_combined_arduino(args.work.resolve(), args.arduino_zip, version, repo_slug,
                                      tag, args.cn_base_url)
    if args.dry_run:
        print(f'Prepared release {version} for {repo_slug}@{tag} in {dist_dir}')
        return
    token = os.environ.get(args.token_env, '').strip()
    if not token:
        raise RuntimeError(f'Missing GitHub API token in environment variable {args.token_env}')
    client = GitHubReleases(repo_slug, token)
    publish_release(client, tag, args.commit, version, prerelease, dist_dir, mp_zips)
    print(f'Published {version} to https://github.com/{repo_slug}/releases/tag/{tag}')


if __name__ == '__main__':
    main()
