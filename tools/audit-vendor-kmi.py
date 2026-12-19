#!/usr/bin/env python3
"""Locate dependencies in the existing vendor modules against pinned GKI exports."""
import argparse
import hashlib
import json
import pathlib
import subprocess
import tarfile
import tempfile


def verified_artifact(cache, locked, name):
    path = cache / name
    with path.open('rb') as stream:
        actual = hashlib.file_digest(stream, 'sha256').hexdigest()
    if actual != locked[name]['sha256']:
        raise ValueError(f'{name} differs from the pinned build')
    return path


def inspect_module(path, nm):
    imports = set()
    exports = set()
    output = subprocess.check_output([nm, '--format=posix', str(path)], text=True)
    for line in output.splitlines():
        name, kind, *_ = line.split()
        if kind == 'U':
            imports.add(name)
        elif name.startswith('__ksymtab_'):
            exports.add(name.removeprefix('__ksymtab_'))
    return imports, exports


def signed_module_exports(path, nm):
    names = set()
    with tempfile.TemporaryDirectory(prefix='wayne-kmi-') as directory:
        module = pathlib.Path(directory) / 'module.ko'
        with tarfile.open(path, 'r:gz') as archive:
            for member in archive:
                if not member.isfile() or not member.name.startswith('./flatten/lib/modules/'):
                    continue
                if not member.name.endswith('.ko'):
                    continue
                with archive.extractfile(member) as stream:
                    module.write_bytes(stream.read())
                _, exported = inspect_module(module, nm)
                names.update(exported)
    return names


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--lock', type=pathlib.Path, required=True)
    parser.add_argument('--cache', type=pathlib.Path, required=True)
    parser.add_argument('--vendor-modules', type=pathlib.Path, required=True)
    parser.add_argument('--report', type=pathlib.Path, required=True)
    parser.add_argument('--nm', default='llvm-nm')
    args = parser.parse_args()

    gki = json.loads(args.lock.read_text())['gki']
    artifacts = gki['build_artifacts']
    symvers = verified_artifact(args.cache, artifacts, 'vmlinux.symvers')
    kmi_list = verified_artifact(args.cache, artifacts, 'abi_symbollist.raw')
    dlkm = verified_artifact(args.cache, artifacts, 'system_dlkm_staging_archive.tar.gz')
    kmi = set(kmi_list.read_text().split())
    core_exports = {line.split()[1] for line in symvers.read_text().splitlines() if line.strip()}
    dlkm_exports = signed_module_exports(dlkm, args.nm)
    kernel_providers = core_exports | dlkm_exports

    module_paths = sorted(args.vendor_modules.rglob('*.ko'))
    if not module_paths:
        raise ValueError('no vendor module files found')
    modules = {}
    peer_providers = {}
    for path in module_paths:
        name = path.relative_to(args.vendor_modules).as_posix()
        imports, exports = inspect_module(path, args.nm)
        modules[name] = imports
        for symbol in exports:
            peer_providers.setdefault(symbol, []).append(name)

    reports = {}
    unresolved = set()
    outside_kmi = set()
    for path, imports in modules.items():
        allowed = imports & kernel_providers & kmi
        peer_imports = {symbol: peer_providers[symbol] for symbol in sorted(imports - allowed)
                        if symbol in peer_providers and any(owner != path for owner in peer_providers[symbol])}
        remainder = imports - allowed - peer_imports.keys()
        not_in_kmi = remainder & kernel_providers
        absent = remainder - kernel_providers
        outside_kmi.update(not_in_kmi)
        unresolved.update(absent)
        reports[path] = {'imports': len(imports), 'gki_kmi_imports': len(allowed),
                         'vendor_peer_imports': peer_imports, 'outside_gki_kmi': sorted(not_in_kmi),
                         'no_provider_in_current_set': sorted(absent)}

    report = {'build_id': gki['build_id'], 'kmi': gki['kmi'], 'release': gki['kernel_release'],
              'module_count': len(modules), 'distinct_non_kmi_imports': len(outside_kmi),
              'distinct_missing_provider_imports': len(unresolved),
              'modules_with_open_imports': sum(bool(r['outside_gki_kmi'] or r['no_provider_in_current_set'])
                                               for r in reports.values()),
              'modules': reports, 'compatible_binaries_verified': False,
              'scope': 'static strong-import audit; rebuild and validate module CRCs, namespaces and loading separately'}
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps({key: value for key, value in report.items() if key != 'modules'}, indent=2))


if __name__ == '__main__':
    main()
