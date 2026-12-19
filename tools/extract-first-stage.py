#!/usr/bin/env python3
"""Extract the real first-stage ramdisk from a pinned legacy Android boot image."""
import argparse
import gzip
import hashlib
import json
import pathlib
import stat
import struct


def check(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def align(value, boundary):
    return (value + boundary - 1) & -boundary


def read_newc(archive):
    entries = {}
    offset = 0
    while offset + 110 <= len(archive):
        header = archive[offset:offset + 110]
        check(header[:6] in (b'070701', b'070702'), 'invalid newc magic')
        fields = [int(header[i:i + 8], 16) for i in range(6, 110, 8)]
        mode, size, name_size = fields[1], fields[6], fields[11]
        name_end = offset + 110 + name_size
        check(name_size > 0 and name_end <= len(archive), 'invalid newc name range')
        name_raw = archive[offset + 110:name_end]
        check(name_raw.endswith(b'\0') and b'\0' not in name_raw[:-1], 'invalid newc pathname')
        name = name_raw[:-1].decode().removeprefix('./')
        data_start = align(name_end, 4)
        data_end = data_start + size
        check(data_end <= len(archive), 'truncated newc entry')
        payload = archive[data_start:data_end]
        if header[:6] == b'070702':
            check(sum(payload) & 0xffffffff == fields[12], 'newc CRC disagrees')
        offset = align(data_end, 4)
        if name == 'TRAILER!!!':
            check(size == 0 and not any(archive[offset:]), 'unexpected data after newc trailer')
            return entries
        check(name not in entries and not name.startswith('/') and '..' not in name.split('/'),
              'unsafe or duplicate entry in ramdisk')
        entries[name] = (mode, payload)
    raise ValueError('newc trailer is missing')


def verify_init(image, mode):
    check(stat.S_ISREG(mode) and mode & 0o100, '/init must be an executable regular file')
    check(image[:6] == b'\x7fELF\x02\x01', '/init is not little-endian ELF64')
    kind, machine = struct.unpack_from('<HH', image, 16)
    check(kind in (2, 3) and machine == 183, '/init is not an ARM64 executable')
    table = struct.unpack_from('<Q', image, 32)[0]
    record_size, count = struct.unpack_from('<HH', image, 54)
    check(record_size == 56 and count > 0 and table + record_size * count <= len(image),
          'bad /init ELF program header table')
    check(all(struct.unpack_from('<I', image, table + index * record_size)[0] != 3
              for index in range(count)), '/init requires a userspace ELF interpreter')


def newc(entries):
    def entry(inode, filename, mode, data):
        pathname = filename.encode() + b'\0'
        fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(pathname), 0)
        header = ('070701' + ''.join(f'{value:08x}' for value in fields)).encode()
        prefix = header + pathname
        return prefix.ljust(align(len(prefix), 4), b'\0') + data.ljust(align(len(data), 4), b'\0')

    entries = list(entries) + [('TRAILER!!!', 0, b'')]
    return b''.join(entry(inode, name, mode, data)
                    for inode, (name, mode, data) in enumerate(entries, 1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--boot', type=pathlib.Path, required=True)
    parser.add_argument('--sha256', required=True)
    parser.add_argument('--out-dir', type=pathlib.Path, required=True)
    parser.add_argument('--vendor-fstab', type=pathlib.Path)
    parser.add_argument('--modules-dir', type=pathlib.Path)
    args = parser.parse_args()
    boot = args.boot.read_bytes()
    check(sha256(boot) == args.sha256, 'boot image digest differs from the selected backup')
    check(boot[:8] == b'ANDROID!' and len(boot) >= 4096, 'invalid boot image magic or size')
    kernel_size, _, ramdisk_size, _, _, _, _, page_size, version = struct.unpack_from('<9I', boot, 8)
    check(version in (0, 1, 2) and page_size in (2048, 4096, 8192, 16384),
          'expected a legacy Android boot image with a supported page size')
    start = page_size + align(kernel_size, page_size)
    check(kernel_size > 0 and ramdisk_size > 0 and start + ramdisk_size <= len(boot),
          'boot ramdisk is absent or truncated')
    compressed = boot[start:start + ramdisk_size]
    archive = gzip.decompress(compressed)
    entries = read_newc(archive)
    mode, init = entries['init']
    verify_init(init, mode)
    report = {'boot_sha256': args.sha256, 'boot_header_version': version, 'page_size': page_size,
              'ramdisk_sha256': sha256(compressed), 'newc_sha256': sha256(archive),
              'init_sha256': sha256(init), 'init_bytes': len(init), 'init_static_arm64': True,
              'entries': sorted(entries), 'archive_preserved': True}
    args.out_dir.mkdir(parents=True, exist_ok=True)
    (args.out_dir / 'ramdisk.cpio.gz').write_bytes(compressed)
    (args.out_dir / 'ramdisk.cpio').write_bytes(archive)
    overlay = []
    if args.vendor_fstab:
        fstab = args.vendor_fstab.read_bytes()
        check('fstab.qcom' not in entries, 'the template already provides fstab.qcom')
        overlay.append(('fstab.qcom', stat.S_IFREG | 0o644, fstab))
        report['vendor_fstab_sha256'] = sha256(fstab)
    if args.modules_dir:
        check('lib/modules' not in entries, 'template already has a module directory')
        overlay.extend((name, stat.S_IFDIR | 0o755, b'')
                       for name in ('lib', 'lib/modules') if name not in entries)
        module_paths = sorted(args.modules_dir.iterdir())
        check({p.name for p in module_paths} >= {'modules.dep', 'modules.load'}, 'module load metadata missing')
        digest_by_name = {}
        for path in module_paths:
            check(path.is_file() and not path.is_symlink(), 'flat module directory must have regular files')
            check(path.name.startswith('modules.') or path.suffix == '.ko', 'unexpected module directory entry')
            data = path.read_bytes()
            overlay.append((f'lib/modules/{path.name}', stat.S_IFREG | 0o644, data))
            digest_by_name[path.name] = sha256(data)
        report['module_file_sha256'] = digest_by_name
    if overlay:
        composed = gzip.compress(archive + newc(overlay), mtime=0)
        (args.out_dir / 'vendor-ramdisk.cpio.gz').write_bytes(composed)
        report['composed_ramdisk_sha256'] = sha256(composed)
    (args.out_dir / 'first-stage.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
