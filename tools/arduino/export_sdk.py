#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO., LTD
# SPDX-License-Identifier: Apache-2.0

"""Export a built native ADF SDK as a relocatable Arduino board profile."""

import argparse
import json
import pathlib
import shlex
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'adf_lang'))
from samples import digest


def response(path, arguments):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(json.dumps(arg) for arg in arguments) + '\n')


def link_fields(build):
    lines = (build / 'build.ninja').read_text().splitlines()
    start = next(i for i, line in enumerate(lines) if line.startswith('build adf_arduino_sdk.elf:'))
    result = {}
    for line in lines[start + 1:]:
        if not line.startswith('  '):
            break
        if ' = ' in line:
            key, value = line.strip().split(' = ', 1)
            result[key] = value
    return result


def export(build, output, repo, idf):
    build, output, repo, idf = (p.resolve() for p in (build, output, repo, idf))
    config = json.loads((build / 'config/sdkconfig.json').read_text())
    description = json.loads((build / 'project_description.json').read_text())
    project = pathlib.Path(description['project_path'])
    board_metadata = (project / 'components/gen_bmgr_codes/gen_board_metadata.yaml').read_text()
    board_name = next(line.split(':', 1)[1].strip() for line in board_metadata.splitlines() if line.startswith('board:'))
    if board_name != output.name:
        raise ValueError(f'Generated board {board_name} does not match SDK profile {output.name}')
    if output.exists():
        raise ValueError(f'Output already exists: {output}')
    for directory in ('include', 'lib', 'ld', 'flags', 'specs', 'bin'):
        (output / directory).mkdir(parents=True, exist_ok=True)

    commands = json.loads((build / 'compile_commands.json').read_text())
    main = next(item for item in commands if item['file'] in (str(project / 'main/main.c'), str(project / 'main/app_main.c')))
    arguments = shlex.split(main['command'])
    includes = []
    bt = idf / 'components/bt/include'
    copied_headers = set()
    roots = [(build, 'generated'), (project, 'project'), (idf, 'idf'), (repo, 'adf')]
    for argument in arguments:
        if not argument.startswith('-I'):
            continue
        source = pathlib.Path(argument[2:]).resolve()
        if not source.exists() or source == (project / 'main') or source == (repo / 'components/adf_lang/arduino'):
            continue
        for root, prefix in roots:
            if source.is_relative_to(root):
                relative = pathlib.Path(prefix) / source.relative_to(root)
                break
        else:
            raise ValueError(f'Include directory has no portable root: {source}')
        destination = output / 'include' / relative
        destination.mkdir(parents=True, exist_ok=True)
        # IDF chip headers include siblings with relative paths (e.g. BT common).
        includes += ['-iwithprefixbefore', relative.as_posix() + '/']
        headers = bt if source.is_relative_to(bt) else source
        if headers in copied_headers:
            continue
        copied_headers.add(headers)
        for header in headers.rglob('*'):
            if header.is_file() and header.suffix in ('.h', '.hpp', '.inc', '.def', '.S', '.s'):
                target = output / 'include' / prefix / header.relative_to(root)
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(header, target)
    response(output / 'flags/includes', includes)
    response(output / 'flags/defines', [arg for arg in arguments if arg.startswith('-D') and not arg.startswith('-DIDF_VER=')])

    cpu = [arg for arg in shlex.split((build / 'toolchain/cflags').read_text()) if not arg.startswith('-specs=')]
    common = ['-Os', '-g3', '-ffunction-sections', '-fdata-sections', '-fstrict-volatile-bitfields',
              '-fstack-protector', '-fno-jump-tables', '-fno-tree-switch-conversion']
    response(output / 'flags/c_flags', cpu + common + ['-std=gnu17'])
    response(output / 'flags/cpp_flags', cpu + common + ['-std=gnu++2b', '-fno-rtti', '-fno-exceptions', '-fuse-cxa-atexit'])
    response(output / 'flags/S_flags', cpu + ['-x', 'assembler-with-cpp'])
    shutil.copytree(build / 'specs', output / 'specs', dirs_exist_ok=True)

    fields = link_fields(build)
    search_paths = []
    for source in (fields['LINK_PATH'], fields['LINK_LIBRARIES']):
        tokens = iter(shlex.split(source))
        for argument in tokens:
            if argument == '-L':
                search_paths.append(pathlib.Path(next(tokens)))
            elif argument.startswith('-L'):
                search_paths.append(pathlib.Path(argument[2:]))
    copied_libraries = {}

    def library(source):
        if not source.is_absolute():
            source = build / source
        source = source.resolve()
        if source.name in ('libmain.a', 'libespressif__arduino-esp32.a'):
            return None
        checksum = digest(source)
        # IDF linker fragments match archive basenames for IRAM/DRAM placement.
        # Preserve those names and distinguish collisions with directories.
        name = checksum[:12] + '/' + source.name
        previous = copied_libraries.get(name)
        if not previous:
            (output / 'lib' / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, output / 'lib' / name)
            copied_libraries[name] = checksum
        return '-l:' + name

    libraries = []
    tokens = iter(shlex.split(fields['LINK_LIBRARIES']))
    for argument in tokens:
        if argument.endswith('.a'):
            replacement = library(pathlib.Path(argument))
            if replacement:
                libraries.append(replacement)
        elif argument == '-L':
            next(tokens)
        elif argument.startswith('-L'):
            continue
        elif argument.startswith('-l'):
            name = 'lib' + argument[2:] + '.a'
            found = next((directory / name for directory in search_paths if (directory / name).exists()), None)
            libraries.append(library(found) if found else argument)
        else:
            if argument.startswith('/'):
                raise ValueError(f'Unmapped link argument: {argument}')
            libraries.append(argument)
    response(output / 'flags/link_libs', libraries)

    for directory in search_paths:
        for source in directory.glob('*.ld'):
            target = output / 'ld' / source.name
            if target.exists() and target.read_bytes() != source.read_bytes():
                raise ValueError(f'Conflicting linker scripts: {source.name}')
            shutil.copy2(source, target)
    raw = []
    for argument in shlex.split(fields['LINK_FLAGS']):
        if argument.startswith('@'):
            raw.extend(shlex.split(pathlib.Path(argument[1:]).read_text()))
        else:
            raw.append(argument)
    ld_flags, ld_scripts = [], []
    tokens = iter(raw)
    for argument in tokens:
        if argument.startswith(('-Wl,--Map=', '-Wl,--dependency-file=')):
            continue
        if argument.startswith('-T'):
            script = next(tokens) if argument == '-T' else argument[2:]
            ld_scripts += ['-T', pathlib.Path(script).name]
        elif any(str(root) in argument for root in (build, idf, repo)):
            raise ValueError(f'Nonportable linker flag: {argument}')
        else:
            ld_flags.append(argument)
    response(output / 'flags/ld_flags', cpu + ld_flags)
    response(output / 'flags/ld_scripts', ld_scripts)

    shutil.copy2(build / 'bootloader/bootloader.bin', output / 'bin/bootloader.bin')
    shutil.copy2(build / 'partition_table/partition-table.bin', output / 'bin/partition-table.bin')
    shutil.copy2(project / 'partitions.csv', output / 'partitions.csv')
    shutil.copy2(project / 'sdkconfig', output / 'sdkconfig')
    flash = json.loads((build / 'flasher_args.json').read_text())
    extra_flash = []
    excluded = {flash[key]['file'] for key in ('app', 'bootloader', 'partition-table')}
    for offset, filename in flash['flash_files'].items():
        if filename in excluded:
            continue
        source = build / filename
        target = output / 'bin' / source.name
        if target.exists():
            raise ValueError(f'Duplicate flash payload: {source.name}')
        shutil.copy2(source, target)
        extra_flash.append({'offset': offset, 'file': 'bin/' + source.name,
                            'bytes': source.stat().st_size,
                            'sha256': digest(source)})
    metadata = {
        'target': config['IDF_TARGET'],
        'board': board_name,
        'idf_commit': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=idf, text=True).strip(),
        'adf_commit': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=repo, text=True).strip(),
        'native_archives': copied_libraries,
        'dual_slot': 'ota_data_initial.bin' in flash['flash_files'].values(),
        'extra_flash': extra_flash,
        'config': {key: value for key, value in config.items() if key.startswith('ADF_LANG_')},
    }
    (output / 'sdk-profile.json').write_text(json.dumps(metadata, indent=2) + '\n')
    for path in (output / 'flags').iterdir():
        text = path.read_text()
        if '/home/' in text or '/tmp/' in text:
            raise ValueError(f'Host path leaked into exported compiler flags: {path}')
    target = config['IDF_TARGET']
    print(f'Exported {target}: {len(copied_libraries)} native archives, {len(includes) // 2} include roots')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=pathlib.Path, required=True)
    parser.add_argument('--output', type=pathlib.Path, required=True)
    parser.add_argument('--idf', type=pathlib.Path, required=True)
    parser.add_argument('--repo', type=pathlib.Path, default=pathlib.Path(__file__).resolve().parents[2])
    args = parser.parse_args()
    export(args.build, args.output, args.repo, args.idf)


if __name__ == '__main__':
    main()
