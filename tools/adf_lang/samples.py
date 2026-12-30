# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Community example inventory, shared by the two packages and CI."""

import argparse
import hashlib
import json
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZIP_STORED, ZipFile

ROOT = Path(__file__).resolve().parents[2]
START = ROOT / 'adf_examples/lang'
CATEGORIES = {
    'basic': ('BoardInfo', 'FirstTone'),
    'audio': ('PlayAudio', 'PlaybackControls', 'Playlist', 'RecordAndPlay'),
    'video': ('PlayMP4', 'CameraPreview'),
    'network': ('InternetRadio', 'LiveAV', 'SipCall'),
    'ai': ('WakeWord', 'AgentChat'),
}
PAIRED = {name: group for group, names in CATEGORIES.items() for name in names}
MEDIA = ('tone.wav', 'vad_trigger.mp3', 'clip.mp4')


def digest(path):
    sha = hashlib.sha256()
    with path.open('rb') as src:
        for block in iter(lambda: src.read(1024 * 1024), b''):
            sha.update(block)
    return sha.hexdigest()


def inventory(repo=ROOT):
    start = repo / 'adf_examples/lang'
    for ext in ('ino', 'py'):
        expected = {start / group / name / f'{name}.{ext}' for name, group in PAIRED.items()}
        actual = set(start.glob(f'*/*/*.{ext}'))
        if actual != expected:
            raise ValueError(f'Starter inventory mismatch: {sorted(map(str, expected ^ actual))}')
    files = {}
    for guide in ('README.md', 'README_CN.md'):
        text = (start / guide).read_text(encoding='utf-8')
        missing = [name for name in PAIRED if name not in text]
        if missing:
            raise ValueError(f'{guide} is missing {missing}')
        files[guide] = start / guide
    files['stubs/adf.pyi'] = repo / 'components/adf_lang/micropython/adf.pyi'
    files['live_streams.sh'] = repo / 'tools/adf_lang/live_streams.sh'
    for name, group in PAIRED.items():
        folder = start / group / name
        sketch = folder / (name + '.ino')
        files[f'arduino/{group}/{name}/{name}.ino'] = sketch
        if '#include "ADFExampleSerial.h"' in sketch.read_text(encoding='utf-8'):
            files[f'arduino/{group}/{name}/ADFExampleSerial.h'] = repo / 'components/adf_lang/arduino/ADFExampleSerial.h'
        files[f'examples/{group}/{name}.py'] = folder / (name + '.py')
    for name, path in files.items():
        if not path.stat().st_size:
            raise ValueError(f'Empty file: {name}')
    return files


def write_archive(dest, files):
    """Stream large firmware images from disk and include generated metadata as bytes."""
    for name, source in files.items():
        if not isinstance(source, bytes) and not source.stat().st_size:
            raise ValueError(f'Empty file: {name}')
    dest.parent.mkdir(parents=True, exist_ok=True)
    sums = {}
    with ZipFile(dest, 'w', ZIP_DEFLATED) as archive:
        for name, source in files.items():
            if isinstance(source, bytes):
                archive.writestr(name, source)
                sums[name] = hashlib.sha256(source).hexdigest()
            else:
                archive.write(source, name, ZIP_STORED if name.endswith('.gz') else ZIP_DEFLATED)
                sums[name] = digest(source)
        manifest = ''.join(f'{sums[name]}  {name}\n' for name in sorted(sums)).encode()
        archive.writestr('SHA256SUMS', manifest)
    return manifest


def community_bundle(repo, output):
    files = {name: path.read_bytes() for name, path in inventory(repo).items()}
    catalog = {'categories': CATEGORIES, 'paired': list(PAIRED), 'paired_count': len(PAIRED),
               'arduino_package_only': [], 'arduino_total': len(PAIRED)}
    files['examples.json'] = (json.dumps(catalog, indent=2) + '\n').encode()
    files['SHA256SUMS'] = write_archive(output / 'esp-adf-samples.zip', files)
    return files


def verify_installed(folder):
    sources = {Path(name.removeprefix('arduino/')): path for name, path in inventory().items()
               if name.startswith('arduino/')}
    if {p.relative_to(folder) for p in folder.rglob('*') if p.suffix in ('.ino', '.h')} != set(sources):
        raise ValueError('Unexpected Arduino example inventory')
    for relative, source in sources.items():
        if digest(source) != digest(folder / relative):
            raise ValueError(f'Installed sketch differs from source: {relative}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--installed', type=Path)
    args = parser.parse_args()
    if args.installed:
        verify_installed(args.installed)
    else:
        inventory()
        for name, group in PAIRED.items():
            print(f'{group}/{name}')
