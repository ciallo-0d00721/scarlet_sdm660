#!/usr/bin/env python3
"""Stage AOSP software KeyMint and Gatekeeper in a disposable QEMU vendor copy."""
from collections import deque
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import xml.etree.ElementTree as ET


KEYMINT = 'android.hardware.security.keymint-service'
GATEKEEPER = 'android.hardware.gatekeeper@1.0-service.software'
SERVICE_LABELS = {KEYMINT: 'hal_keymint_default_exec', GATEKEEPER: 'hal_gatekeeper_default_exec'}
INIT_SERVICES = {KEYMINT: 'vendor.keymint-default', GATEKEEPER: 'vendor.gatekeeper-1-0'}
PRIVATE_LIBS = '/lib64/wayne-lab-keymint'
SYSTEM_LIBS = {'libc.so', 'libdl.so', 'libm.so', 'liblog.so', 'libbinder_ndk.so',
               'libvndksupport.so'}
INTERFACES = {
    'keymint': {'IKeyMintDevice/default', 'IRemotelyProvisionedComponent/default'},
    'sharedsecret': {'ISharedSecret/default'},
    'secureclock': {'ISecureClock/default'},
}


def install_sdk_software_security(image, sdk_vendor, patchelf, read, replace):
    """Use the reference service and its own libraries with the GSI binder ABI."""
    with tempfile.TemporaryDirectory(prefix='wayne-qemu-keymint-') as temporary:
        work = Path(temporary)
        label = work / 'vendor-file-label'
        label.write_bytes(b'u:object_r:vendor_file:s0\0')
        for command in (f'mkdir {PRIVATE_LIBS}',
                        f'ea_set -f {label} {PRIVATE_LIBS} security.selinux'):
            subprocess.run(['debugfs', '-w', '-R', command, str(image)], check=True, capture_output=True)
        files = {}
        pending = deque(SERVICE_LABELS)
        while pending:
            name = pending.popleft()
            if name in files or name in SYSTEM_LIBS:
                continue
            if name not in SERVICE_LABELS and not re.fullmatch(r'[A-Za-z0-9_.+@-]+\.so', name):
                raise ValueError(f'Unexpected SDK security dependency: {name}')
            destination = ('/bin/hw/' if name in SERVICE_LABELS else '/lib64/') + name
            binary = read(sdk_vendor, destination)
            if (len(binary) < 64 or binary[:6] != b'\x7fELF\x02\x01'
                    or struct.unpack_from('<HH', binary, 16) != (3, 183)):
                raise ValueError(f'Expected the SDK ARM64 ELF at {destination}')
            path = work / name
            path.write_bytes(binary)
            needed = subprocess.check_output([str(patchelf), '--print-needed', str(path)], text=True)
            pending.extend(needed.splitlines())
            runpath = '/vendor' + PRIVATE_LIBS if name in SERVICE_LABELS else '$ORIGIN'
            subprocess.run([str(patchelf), '--set-rpath', runpath, str(path)], check=True)
            files[name] = hashlib.sha256(binary).hexdigest()
            if name in SERVICE_LABELS:
                replace(image, destination, path.read_bytes(), mode=0o755, label=SERVICE_LABELS[name])
            else:
                replace(image, f'{PRIVATE_LIBS}/{name}', path.read_bytes(), label='vendor_file')

        for binary, service in INIT_SERVICES.items():
            rc = f'/etc/init/{binary}.rc'
            init = read(sdk_vendor, rc)
            if f'service {service} /vendor/bin/hw/{binary}\n'.encode() not in init:
                raise ValueError(f'The SDK init service differs: {rc}')
            replace(image, rc, init)

        for interface, instances in INTERFACES.items():
            path = f'/etc/vintf/manifest/android.hardware.security.{interface}-service.xml'
            contents = read(sdk_vendor, path)
            declarations = ET.fromstring(contents).findall('hal')
            if ({item.findtext('name') for item in declarations} != {f'android.hardware.security.{interface}'}
                    or {node.text for item in declarations for node in item.findall('fqname')} != instances
                    or any(item.get('format') != 'aidl' for item in declarations)):
                raise ValueError(f'The SDK declaration differs: {path}')
            replace(image, path, contents)

        manifest_path = '/etc/vintf/manifest.xml'
        manifest = ET.fromstring(read(image, manifest_path))
        gatekeeper = []
        for hal in manifest.findall('hal'):
            if hal.findtext('name') == 'android.hardware.keymaster':
                manifest.remove(hal)
            elif hal.findtext('name') == 'android.hardware.gatekeeper':
                gatekeeper.append(hal)
        if (len(gatekeeper) != 1 or gatekeeper[0].get('format') != 'hidl'
                or gatekeeper[0].findtext('transport') != 'hwbinder'
                or gatekeeper[0].findtext('fqname') != '@1.0::IGatekeeper/default'):
            raise ValueError('The Wayne vendor does not declare the SDK Gatekeeper interface')
        replace(image, manifest_path, ET.tostring(manifest, encoding='utf-8') + b'\n')
    return files
