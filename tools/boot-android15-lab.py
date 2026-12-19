#!/usr/bin/env python3
"""Exercise Android 15 and the Wayne vendor with read-only QEMU system storage."""
import argparse
import os
import hashlib
import json
import pathlib
import shutil
import stat
import subprocess
import tempfile
import sys
import tarfile
import zipfile


ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / 'out/android15-qpr2'
LOCK = json.loads((ROOT / 'sources.lock.json').read_text())

GSI = LOCK['android15_fixture']


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def require(condition, explanation):
    if not condition:
        raise ValueError(explanation)


def stage_modules():
    path = ROOT / 'cache/system_dlkm_staging_archive.tar.gz'
    locked = LOCK['gki']['build_artifacts'][path.name]['sha256']
    require(digest(path) == locked, 'GKI modules digest differs')
    directory = OUT / 'virtio-modules'
    directory.mkdir(exist_ok=True)
    prefix = './flatten/lib/modules/'
    with tarfile.open(path) as archive:
        dependencies = {}
        depfile = archive.extractfile(prefix + 'modules.dep').read().decode()
        for line in depfile.splitlines():
            module, _, depends = line.partition(':')
            dependencies[pathlib.PurePosixPath(module).name] = [pathlib.PurePosixPath(word).name
                                                              for word in depends.split()]
        ordered = []

        def add(name):
            for dep in dependencies[name]:
                if dep not in ordered:
                    add(dep)
            if name not in ordered:
                ordered.append(name)

        for name in ('virtio_pci.ko', 'virtio_blk.ko'):
            add(name)
        for name in ordered:
            (directory / name).write_bytes(archive.extractfile(prefix + name).read())
    (directory / 'modules.load').write_text('\n'.join(ordered) + '\n')
    (directory / 'modules.dep').write_text(''.join(
        f'{name}: {" ".join(dependencies[name])}'.rstrip() + '\n' for name in ordered))
    for filename in ('modules.alias', 'modules.softdep', 'modules.options'):
        (directory / filename).write_text('')
    return directory, ordered


def write_partition_table(disk, partitions):
    start, sector = 2048, 512
    entries = []
    for name, size in partitions:
        sectors = (size + sector - 1) // sector
        entries.append((name, start, sectors))
        start = ((start + sectors + 2047) // 2048) * 2048
    with disk.open('xb') as stream:
        stream.truncate((start + 2048) * sector)
    description = 'label: gpt\nunit: sectors\n\n' + ''.join(
        f'start={first}, size={size}, type=linux, name="{name}"\n'
        for name, first, size in entries)
    subprocess.run(['sfdisk', '--no-reread', '--no-tell-kernel', str(disk)],
                   input=description, text=True, stdout=subprocess.DEVNULL, check=True)
    return [first * sector for _, first, _ in entries]


def make_disk(files, disk):
    partitions = []
    for name, path in files:
        info = path.stat()
        require(stat.S_ISREG(info.st_mode), f'{name} must be a regular image file')
        partitions.append((name, info.st_size))
    temporary = disk.with_suffix('.gpt.new')
    offsets = write_partition_table(temporary, partitions)
    for (_, path), offset in zip(files, offsets, strict=True):
        subprocess.run(['dd', f'if={path}', f'of={temporary}', 'bs=8M', 'oflag=seek_bytes',
                        f'seek={offset}', 'conv=sparse,notrunc', 'status=none'], check=True)
    temporary.replace(disk)
    return disk


def make_ext4_disk(directory, disk, name, size):
    # Format only the partition extent. An explicit block count preserves the
    # backup GPT at the end and avoids a duplicate filesystem image.
    block = 4096
    require(size > 0 and size % block == 0, 'Expected an aligned ext4 partition size')
    temporary = disk.with_suffix('.gpt.new')
    offset, = write_partition_table(temporary, [(name, size)])
    subprocess.run(['mkfs.ext4', '-q', '-F', '-m', '0', '-b', str(block), '-E', f'offset={offset}',
                    '-d', str(directory), str(temporary), str(size // block)], check=True)
    subprocess.run(['sfdisk', '--verify', str(temporary)], stdout=subprocess.DEVNULL, check=True)
    temporary.replace(disk)
    return disk


def read_vendor_config(image, name):
    return subprocess.check_output(['debugfs', '-R', f'cat {name}', str(image)], stderr=subprocess.DEVNULL)


def replace_vendor_file(image, name, content, *, mode=0o644, label='vendor_configs_file'):
    expected_context = f'u:object_r:{label}:s0'.encode() + b'\0'
    with tempfile.TemporaryDirectory(prefix='vendor-file-', dir=OUT) as directory:
        work = pathlib.Path(directory)
        path = work / 'content'
        path.write_bytes(content)
        path.chmod(mode)
        context = work / 'context'
        context.write_bytes(expected_context)
        for command in (f'rm {name}', f'write {path} {name}',
                        f'ea_set -f {context} {name} security.selinux'):
            subprocess.run(['debugfs', '-w', '-R', command, str(image)], check=True, capture_output=True)
        require(read_vendor_config(image, name) == content, f'lab {name} content differs')
        installed = work / 'installed-context'
        subprocess.run(['debugfs', '-R', f'ea_get -f {installed} {name} security.selinux', str(image)],
                       check=True, capture_output=True)
        require(installed.is_file() and installed.read_bytes() == expected_context, f'lab {name} label differs')


def scratch_data(vendor, software_keymaster):
    """Adapt a vendor copy for a machine without Qualcomm hardware and give it empty userdata."""
    vendor_copy = OUT / ('vendor-virt-soft-keymaster.img' if software_keymaster else 'vendor-virt-data.img')
    if not vendor_copy.exists():
        original_digest = digest(vendor)
        require(original_digest == os.environ['WAYNE_VENDOR_SHA256'],
                'the original vendor backup differs')
        pending = vendor_copy.with_suffix('.img.new')
        require(not pending.exists(), 'previous vendor preparation is incomplete')
        subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(vendor), str(pending)], check=True)
        replace_vendor_file(pending, '/etc/fstab.qcom',
                            b'/dev/block/by-name/userdata /data ext4 nosuid,nodev,noatime wait\n')
        target = '/etc/init/hw/init.target.rc'
        init = read_vendor_config(pending, target)
        wait = b'on post-fs\n    start vendor.qseecomd\n    wait_for_prop vendor.sys.listeners.registered true\n\n'
        declaration = b'service vendor.qseecomd /vendor/bin/qseecomd\n'
        require(init.count(wait) == init.count(declaration) == 1, 'expected stock QSEE init actions')
        # QEMU virt has no Qualcomm TEE. Leave actual HAL availability to the framework.
        init = init.replace(wait, b'').replace(declaration, declaration + b'   disabled\n')
        replace_vendor_file(pending, target, init)
        if software_keymaster:
            binary = software_keymaster / 'android.hardware.keymaster@3.0-service-qti'
            replace_vendor_file(pending, f'/bin/hw/{binary.name}', binary.read_bytes(),
                                mode=0o755, label='hal_keymaster_qti_exec')
            libraries = ('libpuresoftkeymasterdevice.so', 'libkeymaster_messages.so', 'libkeymaster_portable.so',
                         'libcppbor_external.so', 'libcppcose_rkp.so', 'libsoft_attestation_cert.so')
            for name in libraries:
                replace_vendor_file(pending, f'/lib64/{name}', (software_keymaster / name).read_bytes(),
                                    label='vendor_file')
            service = '/etc/init/android.hardware.keymaster@3.0-service-qti.rc'
            original = read_vendor_config(pending, service)
            cmd = b'    interface android.hardware.keymaster@3.0::IKeymasterDevice default\n'
            replace_vendor_file(pending, service, original + cmd)
        pending.replace(vendor_copy)
    data_disk = OUT / 'waynedata-lab.gpt'
    if not data_disk.exists():
        data = OUT / 'userdata-empty.img'
        with data.open('xb') as stream:
            stream.truncate(2 * 1024**3)
        subprocess.run(['mkfs.ext4', '-q', '-F', '-m', '0', '-L', 'userdata', str(data)], check=True)
        make_disk([('userdata', data)], data_disk)
    require(data_disk.is_file() and not data_disk.is_symlink(), 'missing disposable lab data disk')
    return vendor_copy, data_disk


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', type=pathlib.Path, required=True)
    parser.add_argument('--template-boot', type=pathlib.Path, required=True)
    parser.add_argument('--timeout', type=int, default=90)
    parser.add_argument('--reuse-disk', action='store_true')
    parser.add_argument('--scratch-data', action='store_true')
    parser.add_argument('--software-keymaster', type=pathlib.Path,
                        help='lab-only AOSP software Keymaster service and matching vendor libraries')
    args = parser.parse_args()
    require(not args.software_keymaster or args.scratch_data, 'software Keymaster requires disposable lab userdata')
    OUT.mkdir(parents=True, exist_ok=True)
    require(OUT.resolve().parent == (ROOT / 'out').resolve(), 'unexpected output directory')
    image = ROOT / 'out/verified/Image'
    require(digest(image) == LOCK['gki']['image_sha256'], 'the GKI Image differs from the locked release')
    gsi = ROOT / 'cache/Android15-QPR2-arm64.zip'
    require(digest(gsi) == GSI['zip_sha256'], 'Android 15 QPR2 zip digest differs')
    system = OUT / 'system.img'
    with zipfile.ZipFile(gsi) as archive:
        require(archive.getinfo('system.img').file_size == GSI['system_bytes'], 'unexpected GSI system size')
        if not system.exists():
            data = system.with_suffix('.img.new')
            with archive.open('system.img') as source, data.open('xb') as target:
                shutil.copyfileobj(source, target, 4 * 1024 * 1024)
            data.replace(system)
        require(system.stat().st_size == GSI['system_bytes'], 'cached GSI system image size differs')
    modules, ordered = stage_modules()
    subprocess.run([sys.executable, str(ROOT / 'tools/extract-first-stage.py'),
                    '--boot', str(args.template_boot.resolve()), '--sha256', os.environ['WAYNE_BOOT_SHA256'],
                    '--out-dir', str(OUT), '--vendor-fstab', str(ROOT / 'vendor/wayne/fstab.qcom'),
                    '--modules-dir', str(modules)], check=True, stdout=subprocess.DEVNULL)
    vendor = args.vendor.resolve()
    data = None
    if args.scratch_data:
        vendor, data = scratch_data(vendor, args.software_keymaster)
    disk = OUT / {'vendor-virt-data.img': 'wayne-lab-with-data.gpt',
                  'vendor-virt-soft-keymaster.img': 'wayne-lab-with-soft-keymaster.gpt'}.get(vendor.name, 'wayne-lab.gpt')
    if not args.reuse_disk:
        make_disk([('system', system), ('vendor', vendor)], disk)
    require(disk.is_file() and not disk.is_symlink(), 'missing regular QEMU disk fixture')
    command = ['qemu-system-aarch64', '-machine', 'virt,gic-version=3', '-cpu', 'max',
               '-smp', '4', '-m', '3072', '-display', 'none', '-serial', 'stdio', '-monitor', 'none',
               '-no-reboot', '-kernel', str(image), '-initrd', str(OUT / 'vendor-ramdisk.cpio.gz'),
               '-drive', f'if=none,id=blk,format=raw,readonly=on,file={disk}',
               '-device', 'virtio-blk-pci,drive=blk,addr=5', '-append',
               'console=ttyAMA0 rdinit=/init panic=1 loglevel=7 androidboot.hardware=qcom '
               'androidboot.boot_devices=4010000000.pcie']
    if data:
        command.extend(['-drive', f'if=none,id=data,format=raw,file={data}',
                        '-device', 'virtio-blk-pci,drive=data,addr=6'])
    log = OUT / 'android15-lab.log'
    with log.open('wb') as stream:
        try:
            status = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT,
                                    timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            status = 124
    evidence = log.read_text(errors='replace')
    markers = {pattern: pattern in evidence for pattern in (
        'init first stage started!', 'Loading SELinux policy', 'init second stage started!',
        "... started service 'zygote'", "... started service 'surfaceflinger'",
        'sys.boot_completed=1', 'Kernel panic')}
    report = {'gsi_zip_sha256': GSI['zip_sha256'], 'image_sha256': LOCK['gki']['image_sha256'],
              'modules': ordered, 'qemu_exit_code': status, 'markers': markers, 'scratch_data': args.scratch_data,
              'software_keymaster': bool(args.software_keymaster),
              'scope': 'QEMU with read-only system and vendor images and optional virtual userdata'}
    (OUT / 'android15-lab.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
