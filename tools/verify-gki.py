#!/usr/bin/env python3
"""Verify the pinned official GKI payload; never modify an input artifact."""
import argparse
import gzip
import hashlib
import json
import pathlib
import re
import struct
import zlib


def digest(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--lock', type=pathlib.Path, required=True)
    p.add_argument('--boot', type=pathlib.Path, required=True)
    p.add_argument('--out-dir', type=pathlib.Path, required=True)
    p.add_argument('--ksu-module', type=pathlib.Path)
    p.add_argument('--ksu-manager', type=pathlib.Path)
    p.add_argument('--ksu-init', type=pathlib.Path)
    a = p.parse_args()
    lock = json.loads(a.lock.read_text())
    pinned = lock['gki']
    boot = a.boot.read_bytes()
    require(digest(boot) == pinned['boot_sha256'], 'boot artifact differs from pinned official release')
    require(boot[:8] == b'ANDROID!', 'not an Android boot image')
    version = struct.unpack_from('<I', boot, 40)[0]
    require(version == 4, 'this validator expects the original official v4 boot artifact')
    kernel_size, ramdisk_size, _, header_size = struct.unpack_from('<IIII', boot, 8)
    require(header_size == 1584 and ramdisk_size == 0, 'unexpected GKI boot header')
    kernel = boot[4096:4096 + kernel_size]
    require(len(kernel) == kernel_size and digest(kernel) == pinned['compressed_kernel_sha256'], 'kernel payload mismatch')
    image = gzip.decompress(kernel)
    require(digest(image) == pinned['image_sha256'], 'uncompressed GKI Image differs')
    require(image[56:60] == b'ARMd', 'not an ARM64 Image')
    banner = re.search(rb'Linux version ([^\x00\n]+)', image).group(1).decode()
    release = banner.split(' ', 1)[0]
    require(release == pinned['kernel_release'], 'kernel release/KMI differs')
    start = image.index(b'IKCFG_ST') + 8
    dec = zlib.decompressobj(31)
    config_bytes = dec.decompress(image[start:])
    require(dec.eof, 'truncated embedded kernel configuration')
    require(digest(config_bytes) == pinned['config_sha256'], 'embedded official configuration differs')
    config = dict(line.split('=', 1) for line in config_bytes.decode().splitlines()
                  if line.startswith('CONFIG_') and '=' in line)
    for key in ('CONFIG_ARM64_4K_PAGES', 'CONFIG_MODULES', 'CONFIG_MODVERSIONS',
                'CONFIG_KPROBES', 'CONFIG_ANDROID_BINDER_IPC', 'CONFIG_CROSS_MEMORY_ATTACH'):
        require(config.get(key) == 'y', 'required official feature absent: ' + key)
    optional = {}
    for field, path in (('module', a.ksu_module), ('manager', a.ksu_manager), ('init', a.ksu_init)):
        if path is None:
            continue
        data = path.read_bytes()
        require(digest(data) == lock['kernelsu'][field]['sha256'], 'KernelSU ' + field + ' digest differs')
        optional[field] = {'sha256': digest(data), 'bytes': len(data)}
        if field == 'module':
            require(data[:6] == b'\x7fELF\x02\x01', 'KernelSU module is not little-endian ELF64')
            require(struct.unpack_from('<HH', data, 16) == (1, 183), 'KernelSU module is not AArch64 ET_REL')
            require(b'name=kernelsu\0' in data, 'unexpected module name')
            optional[field]['vermagic'] = re.search(rb'vermagic=([^\0]+)', data).group(1).decode()
        elif field == 'init':
            require(data[:6] == b'\x7fELF\x02\x01', 'KernelSU init is not little-endian ELF64')
            kind, machine = struct.unpack_from('<HH', data, 16)
            require(kind in (2, 3) and machine == 183, 'KernelSU init is not an AArch64 executable')
    report = {'passed': True, 'source_commit': pinned['source_commit'], 'release_tag': pinned['tag'],
              'kernel_release': release, 'page_size': 4096, 'boot_sha256': digest(boot),
              'image_sha256': digest(image), 'config_sha256': digest(config_bytes),
              'official_kernel_payload_unchanged': True, 'kernelsu_artifacts': optional,
              'phone_boot_verified': False, 'android15_plus_verified': False,
              'android_app_root_verified': False,
              'scope': 'pinned official artifacts and embedded configuration only'}
    a.out_dir.mkdir(parents=True, exist_ok=True)
    (a.out_dir / 'Image').write_bytes(image)
    (a.out_dir / 'gki.config').write_bytes(config_bytes)
    (a.out_dir / 'artifact-validation.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
