#!/usr/bin/env python3
"""Pack a temporary Wayne Android 15 trial with isolated, volatile userdata."""
import argparse
import base64
import errno
import gzip
import json
import os
import re
from pathlib import Path
import runpy
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / 'out/wayne-android15'
LAB = ROOT / 'out/android15-qpr2'
MODULES = ROOT / 'out/wayne-early-modules/vendor-ramdisk-modules'
TRIAL = '.wayne-a15-test-16826813'
PHONE_RECOVERY_SECONDS = range(450, 901, 30)
COMMON_ARGS = ('rdinit=/wayne-prepare printk.devkmsg=on loglevel=7 panic=5 '
               'androidboot.hardware=qcom wayne.android=1')


def trial_userdata(public_key, output, usb_adb=False):
    empty = LAB / 'userdata-empty.img'
    image = output / 'userdata-trial.img'
    subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(empty), str(image)], check=True)
    # Android's on-device signing can use the standard ext4 fs-verity feature.
    subprocess.run(['tune2fs', '-O', 'verity', str(image)], check=True, stdout=subprocess.DEVNULL)
    if not public_key:
        return image
    fields = public_key.read_text().split()
    if not fields or len(base64.b64decode(fields[0], validate=True)) != 524:
        raise ValueError('Expected an Android ADB RSA public key')
    path = output / 'trial-adb-key'
    path.write_text(fields[0] + '\n')
    label = output / 'adb-keys-file-context.bin'
    label.write_bytes(b'u:object_r:adb_keys_file:s0\0')
    commands = ('mkdir /misc', 'sif /misc mode 041771', 'sif /misc uid 1000', 'sif /misc gid 9998',
                'mkdir /misc/adb', 'sif /misc/adb mode 042750', 'sif /misc/adb uid 1000', 'sif /misc/adb gid 2000',
                f'write {path} /misc/adb/adb_keys', 'sif /misc/adb/adb_keys mode 0100640',
                'sif /misc/adb/adb_keys uid 1000', 'sif /misc/adb/adb_keys gid 2000',
                f'ea_set -f {label} /misc/adb security.selinux',
                f'ea_set -f {label} /misc/adb/adb_keys security.selinux')
    for command in commands:
        subprocess.run(['debugfs', '-w', '-R', command, str(image)], check=True, capture_output=True)
    installed = subprocess.check_output(['debugfs', '-R', 'cat /misc/adb/adb_keys', str(image)],
                                        stderr=subprocess.DEVNULL)
    if installed != path.read_bytes():
        raise ValueError('Trial ADB public key could not be installed')
    if usb_adb:
        seed_trial_usb_mode(image, output)
    return image


def seed_trial_usb_mode(image, output):
    # AOSP init's PersistentProperties protobuf. Seed a single USB preference
    # in the disposable /data image so init loads it after partition defaults.
    property_name = b'persist.sys.usb.config'
    entry = b'\x0a' + bytes([len(property_name)]) + property_name + b'\x12\x03adb'
    data = b'\x0a' + bytes([len(entry)]) + entry
    properties = output / 'trial-persistent-properties'
    properties.write_bytes(data)
    context = output / 'property-data-file-context.bin'
    context.write_bytes(b'u:object_r:property_data_file:s0\0')
    destination = '/property/persistent_properties'
    commands = ('mkdir /property', 'sif /property mode 040700', f'write {properties} {destination}',
                f'sif {destination} mode 0100600', f'ea_set -f {context} /property security.selinux',
                f'ea_set -f {context} {destination} security.selinux')
    for command in commands:
        subprocess.run(['debugfs', '-w', '-R', command, str(image)], check=True, capture_output=True)
    installed = subprocess.check_output(['debugfs', '-R', f'cat {destination}', str(image)],
                                        stderr=subprocess.DEVNULL)
    if installed != data:
        raise ValueError('Could not seed the trial USB preference')


def configure_trial_adb(vendor, read_vendor_file, replace_vendor_file):
    # Both init scripts must name the controller registered by ACK DWC3.
    target = '/etc/init/hw/init.target.rc'
    contents = read_vendor_file(vendor, target)
    legacy = b'    setprop vendor.usb.controller a800000.dwc3\n'
    current = b'    setprop vendor.usb.controller a800000.usb\n'
    if contents.count(legacy) == 1:
        replace_vendor_file(vendor, target, contents.replace(legacy, current))
    elif contents.count(current) != 1:
        raise ValueError('Unexpected Wayne USB controller configuration')


def configure_trial_status(vendor, replace, usb_adb, adb_after_boot=False):
    vendor_source = ROOT / 'vendor/wayne'
    diagnostic_init = (vendor_source / 'init.trial-status.rc').read_bytes()
    if usb_adb:
        gadget = (vendor_source / 'init.usb-gki-trial.rc').read_bytes()
        if adb_after_boot:
            gadget, _ = gadget.split(b'\non load_persist_props_action\n', 1)
            trigger = b'on post-fs-data\n'
            if gadget.count(trigger) != 1:
                raise ValueError('Unexpected USB gadget init trigger')
            gadget = gadget.replace(trigger, b'on property:sys.boot_completed=1\n', 1)
        diagnostic_init += b'\n' + gadget
    replace(vendor, '/etc/init/hw/init.qcom.usb.rc', diagnostic_init)
    replace(vendor, '/etc/wayne-trial-status.sh', (vendor_source / 'record-android15-trial.sh').read_bytes())


def configure_trial_heap(vendor, read, replace):
    """Supply the board's ART heap limits that are absent from the GSI."""
    path = '/build.prop'
    profile = (ROOT / 'vendor/wayne/dalvik-heap.prop').read_bytes().splitlines()
    profile = [line for line in profile if line and not line.startswith(b'#')]
    keys = {line.partition(b'=')[0] for line in profile}
    properties = [line for line in read(vendor, path).splitlines()
                  if line.partition(b'=')[0].strip() not in keys]
    replace(vendor, path, b'\n'.join(properties + profile) + b'\n', label='vendor_file')


def skip_trial_boot_animation(vendor, read, replace):
    path = '/build.prop'
    properties = read(vendor, path).splitlines()
    properties = [line for line in properties if line.partition(b'=')[0] != b'debug.sf.boot_animation']
    properties.append(b'debug.sf.boot_animation=false')
    replace(vendor, path, b'\n'.join(properties) + b'\n', label='vendor_file')


def configure_trial_persistent_block(vendor, read, replace):
    # The scratch Android gets its own block device and normal AOSP policy.
    # The node is created by ueventd after the early ramdisk maps loop11.
    properties = read(vendor, '/build.prop')
    original = b'ro.frp.pst=/dev/block/bootdevice/by-name/frp\n'
    if properties.count(original) != 1:
        raise ValueError('Unexpected persistent-block setting in the trial vendor fixture')
    replace(vendor, '/build.prop', properties.replace(original, b'ro.frp.pst=/dev/block/loop11\n'),
            label='vendor_file')
    contexts = read(vendor, '/etc/selinux/vendor_file_contexts')
    replace(vendor, '/etc/selinux/vendor_file_contexts',
            contexts + b'\n/dev/block/loop11 u:object_r:frp_block_device:s0\n')
    devices = read(vendor, '/ueventd.rc')
    replace(vendor, '/ueventd.rc', devices + b'\n/dev/block/loop11 0660 system system\n',
            label='vendor_file')


def configure_trial_scheduling(vendor, read, replace):
    # The donor's schedtune overrides shadow the standard Android CPU profiles.
    path = '/etc/cgroups.json'
    cgroups = json.loads(read(vendor, path))
    cgroups['Cgroups'] = [group for group in cgroups['Cgroups'] if group['Controller'] != 'schedtune']
    replace(vendor, path, (json.dumps(cgroups, indent=2) + '\n').encode())

    path = '/etc/task_profiles.json'
    profiles = json.loads(read(vendor, path))
    legacy_attributes = {attribute['Name'] for attribute in profiles['Attributes']
                         if attribute['Controller'] == 'schedtune'}
    profiles['Attributes'] = [attribute for attribute in profiles['Attributes']
                              if attribute['Name'] not in legacy_attributes]
    for profile in profiles['Profiles']:
        profile['Actions'] = [action for action in profile['Actions']
                              if action['Params'].get('Controller') != 'schedtune'
                              and not (action['Name'] == 'SetAttribute'
                                       and action['Params']['Name'] in legacy_attributes)]
    profiles['Profiles'] = [profile for profile in profiles['Profiles'] if profile['Actions']]
    replace(vendor, path, (json.dumps(profiles, indent=2) + '\n').encode())

    path = '/etc/init/hw/init.qcom.power.rc'
    power = read(vendor, path)
    start = power.index(b'    write /dev/stune/foreground/schedtune.prefer_idle 1\n')
    end = power.index(b'    # Disable powersaving\n', start)
    replace(vendor, path, power[:start] + power[end:])
    for path, old, new in (
        ('/etc/init/hw/init.qcom.rc',
         b'    writepid /dev/cpuset/foreground/tasks /dev/stune/foreground/tasks',
         b'    task_profiles ProcessCapacityHigh HighPerformance'),
        ('/etc/init/android.hardware.bluetooth@1.0-service-qti.rc',
         b'    writepid /dev/stune/foreground/tasks',
         b'    task_profiles HighPerformance'),
    ):
        contents = read(vendor, path)
        if contents.count(old) != 1:
            raise ValueError(f'Unexpected foreground task profile in {path}')
        replace(vendor, path, contents.replace(old, new))


def sparse_userdata(image):
    with image.open('rb') as stream:
        size = image.stat().st_size
        template = bytearray(struct.pack('<Q', size))
        fd, offset = stream.fileno(), 0
        while offset < size:
            try:
                start = os.lseek(fd, offset, os.SEEK_DATA)
            except OSError as error:
                if error.errno != errno.ENXIO:
                    raise
                break
            offset = os.lseek(fd, start, os.SEEK_HOLE)
            for sector in range(start, offset, 65536):
                data = os.pread(fd, min(65536, offset - sector), sector)
                if data.strip(b'\0'):
                    template.extend(struct.pack('<QQ', sector, len(data)))
                    template.extend(data)
    return bytes(template)


def make_ramdisk(directory, modules, startup, data, template_boot, archive, fstab):
    directory.mkdir(exist_ok=True)
    subprocess.run([sys.executable, str(ROOT / 'tools/extract-first-stage.py'), '--boot', str(template_boot),
                    '--sha256', os.environ['WAYNE_BOOT_SHA256'],
                    '--out-dir', str(directory), '--vendor-fstab', str(fstab),
                    '--modules-dir', str(modules)], check=True, stdout=subprocess.DEVNULL)
    original = gzip.decompress((directory / 'vendor-ramdisk.cpio.gz').read_bytes())
    entries = [('wayne-prepare', stat.S_IFREG | 0o755, startup),
               ('trial-userdata.sparse', stat.S_IFREG | 0o600, data)]
    ramdisk = directory / 'wayne-trial.cpio.gz'
    ramdisk.write_bytes(gzip.compress(original + archive['newc'](entries), mtime=0))
    return ramdisk


def omit_vendor_services(image, replace, unavailable):
    with tempfile.TemporaryDirectory(prefix='trial-vendor-init-') as temporary:
        subprocess.run(['debugfs', '-R', f'rdump /etc/init {temporary}', str(image)],
                       check=True, capture_output=True)
        init = Path(temporary) / 'init'
        for path in sorted(init.rglob('*.rc')):
            original = path.read_text()
            lines = []
            for section in re.split(r'(?m)(?=^(?:on|service|import)\s)', original):
                service = re.match(r'service\s+(\S+)\s', section)
                if service and service[1] in unavailable:
                    continue
                for line in section.splitlines(keepends=True):
                    command = re.match(r'\s+(?:onrestart\s+)?(?:start|stop|restart|enable)\s+(\S+)', line)
                    if not command or command[1] not in unavailable:
                        lines.append(line)
            updated = ''.join(lines)
            if updated != original:
                replace(image, f'/etc/init/{path.relative_to(init)}', updated.encode())


def configure_virtual_hardware(image, read, replace):
    # Keep QEMU from advertising old hardware HALs whose drivers it lacks.
    unavailable = {
        'android.thermal-hal', 'dms-hal-1-0', 'ppd', 'vendor.adsprpcd',
        'vendor.adsprpcd_audiopd', 'vendor.bluetooth-1-0', 'vendor.camera-provider-2-4',
        'vendor.cnd', 'vendor.dataqti',
        'vendor.fps_hal', 'vendor.hvdcp_opti', 'vendor.netmgrd', 'vendor.pd_mapper',
        'vendor.per_mgr', 'vendor.per_proxy', 'vendor.tftp_server',
    }
    omit_vendor_services(image, replace, unavailable)

    absent_declarations = (
        '/etc/vintf/manifest/android.hardware.thermal@2.0-service.wayne.qti.xml',
        '/etc/vintf/manifest/android.hardware.biometrics.fingerprint@2.1-service.wayne.xml',
        '/etc/permissions/android.hardware.fingerprint.xml',
        '/etc/permissions/android.hardware.bluetooth.xml',
        '/etc/permissions/android.hardware.bluetooth_le.xml',
    )
    for path in absent_declarations:
        subprocess.run(['debugfs', '-w', '-R', f'rm {path}', str(image)], check=True, capture_output=True)
        if read(image, path):
            raise ValueError(f'Could not remove unavailable virtual hardware declaration: {path}')

    manifest_path = '/etc/vintf/manifest.xml'
    manifest = ET.fromstring(read(image, manifest_path))
    for hal in manifest.findall('hal'):
        if hal.findtext('name') in ('android.hardware.bluetooth', 'android.hardware.bluetooth.audio'):
            manifest.remove(hal)
    replace(image, manifest_path, ET.tostring(manifest, encoding='utf-8') + b'\n')

    properties = read(image, '/build.prop').splitlines()
    properties = [line for line in properties if line.partition(b'=')[0] != b'ro.hw_timeout_multiplier']
    properties.append(b'ro.hw_timeout_multiplier=2')
    replace(image, '/build.prop', b'\n'.join(properties) + b'\n', label='vendor_file')


def graphics_lab_dtb(dtb, cpus, memory):

    subprocess.run(['qemu-system-aarch64', '-machine', f'virt,gic-version=3,dumpdtb={dtb}',
                    '-cpu', 'cortex-a53', '-smp', cpus, '-m', memory, '-display', 'none',
                    '-monitor', 'none', '-serial', 'none'], check=True, capture_output=True, timeout=20)

    # Reserve a CPU-addressable 480x960 framebuffer near the top of guest RAM.
    node = '/chosen/framebuffer@fa000000'
    reserved = '/reserved-memory/framebuffer@fa000000'
    width, height = 480, 960
    for path in (node, reserved):
        subprocess.run(['fdtput', '-cp', str(dtb), path], check=True)
    for parent in ('/chosen', '/reserved-memory'):
        for name, values in (('#address-cells', ['2']), ('#size-cells', ['2']), ('ranges', [])):
            subprocess.run(['fdtput', '-t', 'x', str(dtb), parent, name, *values], check=True)
    reg = ['0', 'fa000000', '0', f'{width * height * 4:x}']
    for path, name, values in ((reserved, 'reg', reg), (reserved, 'no-map', []), (node, 'reg', reg),
                               (node, 'width', [f'{width:x}']), (node, 'height', [f'{height:x}']),
                               (node, 'stride', [f'{width * 4:x}'])):
        subprocess.run(['fdtput', '-t', 'x', str(dtb), path, name, *values], check=True)
    for name, value in (('compatible', 'simple-framebuffer'), ('format', 'a8r8g8b8')):
        subprocess.run(['fdtput', '-t', 's', str(dtb), node, name, value], check=True)


def recover_lab_log(data_image, output):
    # Replay the VM's ext4 journal on a copy after QEMU exits.
    with tempfile.TemporaryDirectory(prefix='lab-log-', dir=output) as temporary:
        replay = Path(temporary) / 'data.img'
        subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(data_image), str(replay)], check=True)
        check = subprocess.run(['e2fsck', '-y', '-E', 'journal_only', str(replay)], capture_output=True)
        (output / 'lab-data-journal.log').write_bytes(check.stdout + check.stderr)
        if check.returncode > 3:
            return False
        recovered = False
        for name in ('wayne-runtime.log', 'wayne-framework-status.log'):
            log = subprocess.check_output(['debugfs', '-R', f'cat /local/tmp/{name}', str(replay)],
                                          stderr=subprocess.DEVNULL)
            if log:
                (output / name).write_bytes(log)
                recovered = recovered or name == 'wayne-runtime.log'
        return recovered


def prepare_lab_log_data(data_image, output):
    # init can block in earlyBootEnded before it creates /data/local/tmp.
    # Seed these paths only in the disposable QEMU data disk.
    directories = (
        ('/local', '040751', '0', 'system_data_file'),
        ('/local/tmp', '040771', '2000', 'shell_data_file'),
    )
    with tempfile.TemporaryDirectory(prefix='lab-log-context-', dir=output) as temporary:
        context = Path(temporary) / 'context'
        for path, mode, owner, label in directories:
            context.write_bytes(f'u:object_r:{label}:s0\0'.encode())
            for command in (f'mkdir {path}', f'sif {path} mode {mode}',
                            f'sif {path} uid {owner}', f'sif {path} gid {owner}',
                            f'ea_set -f {context} {path} security.selinux'):
                subprocess.run(['debugfs', '-w', '-R', command, str(data_image)],
                               check=True, capture_output=True)
            installed = Path(temporary) / label
            subprocess.run(['debugfs', '-R', f'ea_get -f {installed} {path} security.selinux', str(data_image)],
                           check=True, capture_output=True)
            if not installed.is_file() or installed.read_bytes() != context.read_bytes():
                raise ValueError(f'Unexpected SELinux context on QEMU data path {path}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--template-boot', type=Path, required=True)
    parser.add_argument('--vendor-fixture', type=Path, required=True)
    parser.add_argument('--mkbootimg', type=Path, required=True)
    parser.add_argument('--dtb', type=Path, required=True)
    parser.add_argument('--adb-public-key', type=Path, help='pre-authorize this key in volatile trial userdata')
    parser.add_argument('--trial-usb-adb', action='store_true', help='use the standard ConfigFS ADB gadget in trial vendor')
    parser.add_argument('--trial-usb-adb-after-boot', action='store_true',
                        help='wait for framework boot completion before configuring the authorized ADB gadget')
    parser.add_argument('--phone-recovery-seconds', type=int, default=450, choices=PHONE_RECOVERY_SECONDS,
                        help='time before the temporary phone trial requests bootloader reboot')
    parser.add_argument('--graphics', action='store_true', help='include Wayne DRM and DMA-BUF modules')
    parser.add_argument('--input', action='store_true', help='include the optional Wayne touchscreen modules; requires a matching input DTB')
    parser.add_argument('--trial-skip-legacy-modem', action='store_true',
                        help='omit failing legacy modem startup services in the temporary vendor image')
    parser.add_argument('--trial-skip-boot-animation', action='store_true',
                        help='skip boot animation while measuring initial Android startup')
    parser.add_argument('--lab-logcat', action='store_true', help='collect Android logs from disposable QEMU userdata')
    parser.add_argument('--lab-virtual-hardware', action='store_true',
                        help='adapt the QEMU copy for software emulation and absent hardware')
    parser.add_argument('--lab-security-sdk-vendor', type=Path,
                        help='use the ARM64 AOSP SDK security services in the QEMU vendor copy')
    parser.add_argument('--lab-security-patchelf', type=Path, default=Path('patchelf'),
                        help='patchelf executable used to isolate the SDK vendor libraries')
    parser.add_argument('--module-build-dir', type=Path,
                        help='use an independently built and staged vendor module set')
    parser.add_argument('--timeout', type=int, default=110)
    parser.add_argument('--output-dir', type=Path, help='keep this trial and its evidence in a separate directory')
    args = parser.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    output = (args.output_dir or (OUT / 'graphics' if args.graphics else OUT)).resolve()
    output.mkdir(parents=True, exist_ok=True)
    if args.input:
        module_build = 'wayne-display-input-kmi' if args.graphics else 'wayne-input-kmi'
        module_source = ROOT / 'out' / module_build / 'vendor-ramdisk-modules'
    else:
        module_source = ROOT / 'out/wayne-display-kmi/vendor-ramdisk-modules' if args.graphics else MODULES
    probe = runpy.run_path(str(ROOT / 'tools/boot-wayne-probe.py'))
    helper = runpy.run_path(str(ROOT / 'tools/boot-android15-lab.py'))
    archive = runpy.run_path(str(ROOT / 'tools/extract-first-stage.py'))
    verify = probe['check']
    if args.module_build_dir:
        module_source, loaded_modules = probe['validate_staged_modules'](args.module_build_dir.resolve())
        verify(not args.graphics or 'msm.ko' in loaded_modules, 'Graphics trial requires msm.ko')
        verify(not args.input or 'nt36xxx.ko' in loaded_modules, 'Input trial requires nt36xxx.ko')
    verify(not args.trial_usb_adb or args.adb_public_key, 'Trial ADB requires an authorized public key')
    if args.input:
        verify(args.dtb.exists(), f'Input trial DTB does not exist: {args.dtb}')
        touchscreen_node = '/soc@0/i2c@c175000/touchscreen@62'
        compatible = subprocess.check_output(
            ['fdtget', '-l', str(args.dtb), '/soc@0/i2c@c175000'], text=True)
        verify('touchscreen@62' in compatible.splitlines(),
               f'Input trial requires DTB node {touchscreen_node}')
        input_compatible = subprocess.check_output(
            ['fdtget', '-t', 's', str(args.dtb), touchscreen_node, 'compatible'], text=True)
        verify('novatek,nt36xxx' in input_compatible.split(),
               'Input trial DTB does not select novatek,nt36xxx')
    verify(not args.trial_usb_adb_after_boot or args.trial_usb_adb,
           'Delayed trial ADB requires the trial USB gadget')
    verify(not args.lab_virtual_hardware or (args.graphics and args.lab_logcat),
           'The virtual hardware fixture requires graphics and lab log collection')
    verify(not args.lab_security_sdk_vendor or args.lab_virtual_hardware,
           'The SDK software security fixture requires disposable virtual hardware')
    sdk_security = None
    cpus, memory = ('8', '4608') if args.lab_virtual_hardware else ('4', '3072')
    image, kernel = probe['verified_kernel']()
    digest = helper['digest']

    system = LAB / 'system.img'
    gsi = helper['GSI']
    verify(digest(system) == gsi['system_sha256'], 'Wrong Android 15 GSI system image')
    vendor = output / 'vendor.img'
    verify(args.vendor_fixture.resolve().is_relative_to(LAB.resolve()), 'Expected a generated lab vendor fixture')
    verify(args.vendor_fixture.stat().st_size == 2147999744, 'Unexpected vendor fixture size')
    subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(args.vendor_fixture), str(vendor)], check=True)
    helper['replace_vendor_file'](vendor, '/etc/fstab.qcom',
                                  b'/dev/block/loop10 /data ext4 nosuid,nodev,noatime wait\n')
    if args.graphics:
        helper['replace_vendor_file'](vendor, '/etc/init/vendor.qti.hardware.display.allocator-service.rc',
                                      (ROOT / 'vendor/wayne/graphics/init.graphics-trial.rc').read_bytes())
    configure_trial_persistent_block(vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
    configure_trial_heap(vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
    configure_trial_scheduling(vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
    if args.trial_skip_legacy_modem:
        omit_vendor_services(vendor, helper['replace_vendor_file'],
                             {'vendor.cnd', 'vendor.dataqti', 'vendor.per_mgr',
                              'vendor.per_proxy', 'vendor.tftp_server'})
    if args.trial_usb_adb and not args.trial_usb_adb_after_boot:
        configure_trial_adb(vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
    configure_trial_status(vendor, helper['replace_vendor_file'], args.trial_usb_adb, args.trial_usb_adb_after_boot)
    if args.trial_skip_boot_animation:
        skip_trial_boot_animation(vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
    fstab = output / 'fstab.qcom'
    fstab.write_text('/dev/block/loop8 /system ext4 ro,noload wait,first_stage_mount\n'
                     '/dev/block/loop9 /vendor ext4 ro,noload wait,first_stage_mount\n')

    startup = output / 'wayne-prepare'
    subprocess.run(['aarch64-linux-gnu-gcc', '-static', '-O2', '-Wall', '-Wextra', '-Werror', '-s',
                    str(ROOT / 'tools/wayne-early-probe.c'), '-o', str(startup)], check=True)
    startup = startup.read_bytes()
    archive['verify_init'](startup, stat.S_IFREG | 0o755)
    initial_data = trial_userdata(args.adb_public_key, output,
                                  args.trial_usb_adb and not args.trial_usb_adb_after_boot)
    data = sparse_userdata(initial_data)
    ramdisk = make_ramdisk(output, module_source, startup, data, args.template_boot, archive, fstab)

    # Reproduce the file-backed stage in QEMU with only the signed virtio modules added.
    virtio, _ = helper['stage_modules']()
    with tempfile.TemporaryDirectory(prefix='loop-stage-', dir=OUT) as temporary:
        stage = Path(temporary)
        modules = stage / 'modules'
        shutil.copytree(module_source, modules)
        for path in virtio.iterdir():
            dest = modules / path.name
            if path.suffix == '.ko':
                shutil.copyfile(path, dest)
            else:
                dest.write_bytes(dest.read_bytes() + path.read_bytes())
        lab_ramdisk = make_ramdisk(output / 'qemu', modules, startup, data, args.template_boot, archive, fstab)
        files = stage / 'files' / TRIAL
        files.mkdir(parents=True)
        os.link(system, files / 'system.img')
        lab_vendor = files / 'vendor.img'
        if args.lab_logcat:
            subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(vendor), str(lab_vendor)],
                           check=True)
            if args.lab_virtual_hardware:
                configure_virtual_hardware(lab_vendor, helper['read_vendor_config'], helper['replace_vendor_file'])
            if args.lab_security_sdk_vendor:
                omit_vendor_services(lab_vendor, helper['replace_vendor_file'], {'keymaster-3-0', 'gatekeeper-1-0'})
                install = runpy.run_path(str(ROOT / 'tools/prepare-android15-lab-security.py'))
                reference = args.lab_security_sdk_vendor.resolve()
                reference_sha = digest(reference)
                locked = json.loads((ROOT / 'sources.lock.json').read_text())['android15_qemu_security']
                verify(reference_sha == locked['vendor_partition_sha256'], 'SDK vendor partition differs from the lock')
                sdk_security = {'reference_sha256': reference_sha,
                                'elf_sha256': install['install_sdk_software_security'](
                                    lab_vendor, reference, args.lab_security_patchelf,
                                    helper['read_vendor_config'], helper['replace_vendor_file'])}
            helper['replace_vendor_file'](lab_vendor, '/etc/init/wayne-qemu-logcat.rc',
                (ROOT / 'vendor/wayne/graphics/init.qemu-logcat.rc').read_bytes())
        else:
            os.link(vendor, lab_vendor)
        disk = helper['make_ext4_disk'](files.parent, stage / 'waynestage.gpt', 'waynestage', 5 * 1024**3)
        dtb_option = []
        if args.graphics:
            dtb = output / 'qemu-framebuffer.dtb'
            graphics_lab_dtb(dtb, cpus, memory)
            dtb_option = ['-dtb', str(dtb)]
        data_option = []
        lab_args = ' console=ttyAMA0 wayne.lab=1 androidboot.boot_devices=4010000000.pcie'
        if args.trial_usb_adb:
            lab_args += ' androidboot.serialno=WAYNEQEMULAB'
        if args.lab_logcat:
            lab_data = output / 'lab-logcat-data.img'
            subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(initial_data), str(lab_data)],
                           check=True)
            prepare_lab_log_data(lab_data, output)
            data_option = ['-drive', f'if=none,id=labdata,format=raw,cache=writeback,file={lab_data}',
                           '-device', 'virtio-blk-pci,drive=labdata,addr=6']
            lab_args += ' wayne.lab_data=1'
        log = output / 'loop-boot-qemu.log'
        with log.open('wb') as stream:
            try:
                subprocess.run(['qemu-system-aarch64', '-machine', 'virt,gic-version=3', '-cpu', 'cortex-a53',
                                '-smp', cpus, '-m', memory, '-display', 'none', '-serial', 'stdio', '-monitor', 'none',
                                '-no-reboot', '-kernel', str(image), '-initrd', str(lab_ramdisk), *dtb_option,
                                '-drive', f'if=none,id=trial,format=raw,readonly=on,file={disk}',
                                '-device', 'virtio-blk-pci,drive=trial,addr=5', *data_option,
                                '-append', COMMON_ARGS + lab_args],
                               stdin=subprocess.DEVNULL, stdout=stream,
                                stderr=subprocess.STDOUT, timeout=args.timeout)
            except subprocess.TimeoutExpired:
                pass
    lab_log_recovered = args.lab_logcat and recover_lab_log(lab_data, output)
    evidence = log.read_text(errors='replace')
    framework_ready = lab_log_recovered and 'WAYNE_ANDROID_FRAMEWORK_READY' in (
        output / 'wayne-runtime.log').read_text(errors='replace')
    for marker in ('WAYNE_ANDROID_STORAGE_READY', 'EXT4-fs (loop8): mounted', 'EXT4-fs (loop9): mounted',
                   'Loading SELinux policy', 'init second stage started!'):
        verify(marker in evidence, f'Missing {marker} in {log}')

    boot = output / 'wayne-android15-trial.img'
    command_line = (COMMON_ARGS + ' wayne.probe=phone nokaslr maxcpus=1 '
                    'clk_ignore_unused pd_ignore_unused regulator_ignore_unused '
                    'androidboot.boot_devices=soc@0/c0c4000.mmc androidboot.configfs=true '
                    'androidboot.usbcontroller=a800000.usb')
    if args.phone_recovery_seconds != 450:
        command_line += f' wayne.recovery_seconds={args.phone_recovery_seconds}'
    report = probe['pack_legacy_boot'](kernel, args.dtb, ramdisk, command_line, args.mkbootimg, boot)
    report.update(android=gsi['build'], system_sha256=gsi['system_sha256'], vendor_sha256=digest(vendor),
                  qemu_first_and_second_stage=True, eMMC_scope='read-only trial files', volatile_userdata=True,
                  trial_adb_key=bool(args.adb_public_key), trial_usb_adb=args.trial_usb_adb,
                  trial_usb_adb_after_boot=args.trial_usb_adb_after_boot,
                  return_to_bootloader_seconds=args.phone_recovery_seconds,
                  trial_skip_legacy_modem=args.trial_skip_legacy_modem,
                  trial_skip_boot_animation=args.trial_skip_boot_animation,
                  trial_graphics=args.graphics, trial_input=args.input, qemu_logcat_recovered=lab_log_recovered,
                  qemu_virtual_hardware=args.lab_virtual_hardware,
                  qemu_sdk_software_security=sdk_security,
                  qemu_boot_property_seen=bool(framework_ready or
                                               "processing action (sys.boot_completed=1)" in evidence),
                  qemu_boot_completed=bool(framework_ready))
    (output / 'wayne-android15-trial.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
