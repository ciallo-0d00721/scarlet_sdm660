#!/usr/bin/env python3
"""Create a small external newc initramfs without altering any kernel Image."""
import argparse
import pathlib
import stat

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--probe', type=pathlib.Path, required=True)
p.add_argument('--output', type=pathlib.Path, required=True)
p.add_argument('--ksu-init', type=pathlib.Path)
p.add_argument('--ksu-module', type=pathlib.Path)
a = p.parse_args()
if bool(a.ksu_init) != bool(a.ksu_module):
    p.error('both KernelSU init and module are required together')
archive = bytearray()
inode = 0


def add(name, mode, data=b'', rdev=(0, 0)):
    global inode
    inode += 1
    path = name.encode() + b'\0'
    fields = (inode, mode, 0, 0, 1, 0, len(data), 0, 0, *rdev, len(path), 0)
    archive.extend(b'070701' + ''.join(f'{v:08x}' for v in fields).encode())
    archive.extend(path)
    archive.extend(b'\0' * (-len(archive) % 4))
    archive.extend(data)
    archive.extend(b'\0' * (-len(archive) % 4))


for name in ('dev', 'proc', 'sys'):
    add(name, stat.S_IFDIR | 0o755)
add('dev/console', stat.S_IFCHR | 0o600, rdev=(5, 1))
probe = a.probe.read_bytes()
if a.ksu_init:
    add('init', stat.S_IFREG | 0o755, a.ksu_init.read_bytes())
    add('init.real', stat.S_IFREG | 0o755, probe)
    add('kernelsu.ko', stat.S_IFREG | 0o600, a.ksu_module.read_bytes())
else:
    add('init', stat.S_IFREG | 0o755, probe)
add('TRAILER!!!', 0)
archive.extend(b'\0' * (-len(archive) % 512))
a.output.parent.mkdir(parents=True, exist_ok=True)
a.output.write_bytes(archive)
print(f'initramfs_bytes={len(archive)} kernelsu={bool(a.ksu_init)}')
