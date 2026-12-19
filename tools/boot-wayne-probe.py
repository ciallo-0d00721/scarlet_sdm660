#!/usr/bin/env python3
"""Build and test an unchanged-GKI, RAM-only Wayne storage probe image."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import runpy
import stat
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'out/wayne-early-modules'
GKI = json.loads((ROOT / 'sources.lock.json').read_text())['gki']
CMDLINE = ('rdinit=/init panic=5 loglevel=7 printk.devkmsg=on maxcpus=1 '
           'clk_ignore_unused pd_ignore_unused regulator_ignore_unused wayne.probe=phone')


def check(condition, message):
    if not condition:
        raise ValueError(message)


def verify_payload(data, key):
    check(hashlib.sha256(data).hexdigest() == GKI[key], f'Locked payload differs: {key}')


def verified_kernel():
    image = ROOT / 'out/verified/Image'
    payload = image.read_bytes()
    verify_payload(payload, 'image_sha256')
    certified = (ROOT / 'cache/boot-6.12-gz.img').read_bytes()
    verify_payload(certified, 'boot_sha256')
    check(certified[:8] == b'ANDROID!' and struct.unpack_from('<I', certified, 40)[0] == 4,
          'unexpected certified boot header')
    size, = struct.unpack_from('<I', certified, 8)
    kernel = certified[4096:4096 + size]
    verify_payload(kernel, 'compressed_kernel_sha256')
    check(gzip.decompress(kernel) == payload, 'compressed payload differs from verified Image')
    check(payload[56:60] == b'ARMd' and 0 < struct.unpack_from('<Q', payload, 16)[0] <= 0x03e00000,
          'GKI runtime size exceeds the Wayne DTB load window')
    return image, kernel


def pack_legacy_boot(kernel, dtb, ramdisk, command_line, mkbootimg, boot):
    compatibles = subprocess.check_output(['fdtget', '-t', 's', str(dtb), '/', 'compatible'], text=True)
    check('xiaomi,wayne' in compatibles.split(), 'DTB does not describe Wayne')
    tree = dtb.read_bytes()
    appended = boot.with_suffix('.kernel-dtb')
    appended.write_bytes(kernel + tree)
    subprocess.run([sys.executable, str(mkbootimg), '--header_version', '1', '--pagesize', '4096', '--base', '0x80000000',
                    '--kernel_offset', '0', '--ramdisk_offset', '0x04000000', '--tags_offset', '0x03e00000',
                    '--board', 'wayne-gki', '--kernel', str(appended), '--ramdisk', str(ramdisk),
                    '--cmdline', command_line, '-o', str(boot)], check=True)
    raw = boot.read_bytes()
    fields = struct.unpack_from('<10I', raw, 8)
    ram = ramdisk.read_bytes()
    ks = len(kernel) + len(tree)
    check(raw[:8] == b'ANDROID!' and fields == (ks, 0x80000000, len(ram), 0x84000000, 0, 0,
           0x83e00000, 4096, 1, 0), 'unexpected Wayne boot header')
    check(struct.unpack_from('<IQI', raw, 1632) == (0, 0, 1648), 'unexpected v1 extended header')
    offset = 4096 + ((ks + 4095) & ~4095)
    check(raw[4096:4096 + ks] == kernel + tree and raw[offset:offset + len(ram)] == ram,
          'packed payloads differ')
    check(raw[64:576].split(b'\0', 1)[0].decode() == command_line and len(raw) <= 64 * 1024**2,
          'boot image size or command line differs')
    return {'boot_sha256': hashlib.sha256(raw).hexdigest(), 'boot_bytes': len(raw),
            'dtb_sha256': hashlib.sha256(tree).hexdigest(), 'cmdline': command_line,
            'image_sha256': GKI['image_sha256'], 'release': GKI['kernel_release']}


def validate_staged_modules(build_dir):
    directory = build_dir / 'vendor-ramdisk-modules'
    report = json.loads((build_dir / 'vendor-module-versions.json').read_text())
    load = (directory / 'modules.load').read_text().splitlines()
    staged = {path.name for path in directory.glob('*.ko')}
    check(bool(load) and report['release'] == GKI['kernel_release']
          and report['load_order'] == load and len(load) == len(set(load))
          and set(load) == staged == report['modules'].keys(), 'Module manifest differs')
    position = {name: index for index, name in enumerate(load)}
    indexed = set()
    for row in (directory / 'modules.dep').read_text().splitlines():
        module, separator, providers = row.partition(':')
        check(separator and module in position and module not in indexed,
              f'Invalid module dependency entry: {row}')
        check(all(provider in position and position[provider] < position[module]
                  for provider in providers.split()), f'Module dependency order differs: {module}')
        indexed.add(module)
    check(indexed == staged, 'Module dependency index differs')
    for name in load:
        actual = hashlib.sha256((directory / name).read_bytes()).hexdigest()
        check(actual == report['modules'][name]['sha256'], f'Module digest differs: {name}')
    return directory, load


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=OUT)
    parser.add_argument('--mkbootimg', type=Path, required=True, help='AOSP legacy boot image packer')
    parser.add_argument('--raw-kernel', action='store_true', help='use the raw GKI Image in the legacy header')
    parser.add_argument('--dtb', type=Path, help='use a verified Wayne reference DTB for comparison')
    parser.add_argument('--dts', type=Path, help='compile this vendor DTS instead of the storage-only DTS')
    parser.add_argument('--nokaslr', action='store_true', help='disable address randomization for the diagnostic boot')
    parser.add_argument('--drm-selftest', type=Path, help='run this static KMS test before reboot')
    parser.add_argument('--probe-usb-serial', action='store_true',
                        help='explicitly opt into the ConfigFS ACM probe')
    args = parser.parse_args()
    check(not (args.dtb and args.dts), 'Choose either a prebuilt DTB or a vendor DTS')
    output = args.build_dir.resolve()
    command_line = CMDLINE + (' nokaslr' if args.nokaslr else '')
    if args.probe_usb_serial:
        command_line += ' wayne.usb=serial'
    image, kernel = verified_kernel()
    if args.raw_kernel:
        kernel = image.read_bytes()

    directory, load = validate_staged_modules(output)
    probe = output / 'wayne-early-probe'
    subprocess.run(['aarch64-linux-gnu-gcc', '-static', '-O2', '-Wall', '-Wextra', '-Werror', '-s',
                    str(ROOT / 'tools/wayne-early-probe.c'), '-o', str(probe)], check=True)
    cpio = runpy.run_path(str(ROOT / 'tools/extract-first-stage.py'))
    binary = probe.read_bytes()
    cpio['verify_init'](binary, stat.S_IFREG | 0o755)
    entries = [(name, stat.S_IFDIR | 0o755, b'') for name in ('dev', 'proc', 'sys', 'lib', 'lib/modules')]
    entries.append(('init', stat.S_IFREG | 0o755, binary))
    for name in ('modules.load', *load):
        contents = (directory / name).read_bytes()
        entries.append((f'lib/modules/{name}', stat.S_IFREG | 0o644, contents))
    if args.drm_selftest:
        selftest = args.drm_selftest.read_bytes()
        cpio['verify_init'](selftest, stat.S_IFREG | 0o755)
        entries.append(('drm-selftest', stat.S_IFREG | 0o755, selftest))
    ramdisk = output / 'probe.cpio.gz'
    ramdisk.write_bytes(gzip.compress(cpio['newc'](entries), mtime=0))

    log = output / 'early-module-qemu.log'
    cmd = ['qemu-system-aarch64', '-machine', 'virt,gic-version=3', '-cpu', 'max', '-smp', '2',
           '-m', '1024', '-display', 'none', '-serial', 'stdio', '-monitor', 'none', '-no-reboot',
           '-kernel', str(image), '-initrd', str(ramdisk), '-append',
           'console=ttyAMA0 rdinit=/init loglevel=7 panic=2 printk.devkmsg=on']
    with log.open('wb') as stream:
        subprocess.run(cmd, stdout=stream, stderr=subprocess.STDOUT, check=True, timeout=90)
    evidence = log.read_text(errors='replace')
    for name in load:
        check(f'WAYNE_MODULE_LOADED name={name}\n' in evidence, f'QEMU did not load {name}, see {log}')
    check('WAYNE_MODULE_FAILED' not in evidence and 'Kernel panic' not in evidence, f'QEMU failed, see {log}')
    print(f'QEMU loaded all {len(load)} Wayne modules under {GKI["kernel_release"]}', flush=True)

    dtb = args.dtb or output / 'wayne-early.dtb'
    if args.dtb is None:
        source = ROOT / 'common'
        check((source / '.wayne-ack-commit').read_text().strip() == GKI['source_commit'], 'wrong ACK tree')
        dts = output / 'wayne-early.preprocessed.dts'
        subprocess.run(['gcc', '-E', '-x', 'assembler-with-cpp', '-nostdinc', '-undef', '-D__DTS__',
                        '-I', str(source / 'include'), '-I', str(source / 'arch/arm64/boot/dts/qcom'),
                        str(args.dts or ROOT / 'vendor/wayne/wayne-early.dts'), '-o', str(dts)], check=True)
        subprocess.run(['dtc', '-I', 'dts', '-O', 'dtb', '-o', str(dtb), str(dts)], check=True)
    boot = output / 'wayne-early-probe.img'
    report = pack_legacy_boot(kernel, dtb, ramdisk, command_line, args.mkbootimg, boot)
    report.update(kernel_format='raw' if args.raw_kernel else 'gzip', qemu_modules_loaded=load,
                  scope='RAM-only hardware probe for fastboot boot',
                  usb_serial_probe=args.probe_usb_serial,
                  drm_selftest_sha256=hashlib.sha256(selftest).hexdigest() if args.drm_selftest else None)
    (output / 'wayne-early-probe.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
