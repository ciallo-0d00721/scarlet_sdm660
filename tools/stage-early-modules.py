#!/usr/bin/env python3
"""Validate and stage the Wayne early modules for an Android vendor ramdisk."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'out/wayne-early-modules'
GKI = json.loads((ROOT / 'sources.lock.json').read_text())['gki']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=OUT)
    parser.add_argument('--additional-list', type=Path, action='append', default=[],
                        help='add modules built in the same mixed tree (repeatable)')
    args = parser.parse_args()
    output = args.build_dir.resolve()
    release = GKI['kernel_release']
    compiler = ROOT / 'prebuilts/clang-r536225/bin'
    requested = (ROOT / 'vendor/wayne/early-modules.list').read_text().splitlines()
    for module_list in args.additional_list:
        requested += module_list.read_text().splitlines()
    if len({Path(module).name for module in requested}) != len(requested):
        raise ValueError('Duplicate module names in the requested lists')
    versions = {}
    for line in (output / 'Module.symvers').read_text().splitlines():
        crc, name, *_ = line.split()
        if name in versions and versions[name] != crc:
            raise ValueError(f'Conflicting symbol CRCs for {name}')
        versions[name] = crc

    with tempfile.TemporaryDirectory(prefix='prepare-', dir=output) as temporary:
        stage = Path(temporary)
        directory = stage / 'lib/modules' / release
        directory.mkdir(parents=True)
        load = []
        verified = {}
        for path in map(Path, requested):
            source = output / path
            target = directory / path.name
            subprocess.run([str(compiler / 'llvm-strip'), '--strip-debug', '-o', str(target), str(source)],
                           check=True)
            vermagic = subprocess.check_output(['modinfo', '-F', 'vermagic', str(target)], text=True)
            if not vermagic.split() or vermagic.split()[0] != release:
                raise ValueError(f'{path.name} has unexpected vermagic {vermagic!r}')
            used = subprocess.check_output(['modprobe', '--show-modversions', str(target)], text=True)
            matches = [line.split() for line in used.splitlines()]
            if not matches or any(versions.get(name) != crc for crc, name in matches):
                raise ValueError(f'{path.name} has a missing or mismatched import CRC')
            verified[path.name] = {'versions': len(matches), 'sha256': hashlib.sha256(target.read_bytes()).hexdigest()}
            load.append(path.name)

        (directory / 'modules.order').write_text('\n'.join(load) + '\n')
        shutil.copyfile(ROOT / 'cache/modules.builtin', directory / 'modules.builtin')
        subprocess.run(['depmod', '-b', str(stage), release], check=True, capture_output=True)
        deps = {}
        for line in (directory / 'modules.dep').read_text().splitlines():
            name, _, required = line.partition(':')
            deps[name] = required.split()
        if set(load) != deps.keys():
            raise ValueError('Module dependency index differs from the Wayne module list')
        ordered = []

        def add(name):
            for provider in deps[name]:
                if provider not in ordered:
                    add(provider)
            if name not in ordered:
                ordered.append(name)

        for name in ('qcom-wdt.ko', *load):
            add(name)

        flat = output / 'vendor-ramdisk-modules'
        flat.mkdir(exist_ok=True)
        allowed = set(load) | {'modules.dep', 'modules.alias', 'modules.softdep', 'modules.load', 'modules.options'}
        unexpected = {path.name for path in flat.iterdir()} - allowed
        if unexpected:
            raise ValueError(f'Remove stale staged modules: {sorted(unexpected)}')
        for name in (*load, 'modules.dep', 'modules.alias', 'modules.softdep'):
            shutil.copyfile(directory / name, flat / name)
        (flat / 'modules.options').write_text('')
        (flat / 'modules.load').write_text('\n'.join(ordered) + '\n')

    report = {'release': release, 'load_order': ordered, 'modules': verified}
    (output / 'vendor-module-versions.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Verified {len(ordered)} module release strings and import CRC tables')


if __name__ == '__main__':
    main()
