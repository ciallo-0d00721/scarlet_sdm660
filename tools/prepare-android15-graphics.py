#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Put the Wayne graphics stack into a disposable Android 15 lab vendor image."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

ROOT = Path(__file__).resolve().parent.parent
LAB = ROOT / 'out/android15-qpr2'
GRAPHICS_LOCK = json.loads((ROOT / 'sources.lock.json').read_text())['android15_graphics']
SDK_WRAPPERS = GRAPHICS_LOCK['graphics_hidl_wrappers']['extracted_sha256']


def wrapper(directory, name):
    data = (directory / name).read_bytes()
    if hashlib.sha256(data).hexdigest() != SDK_WRAPPERS[name]:
        raise ValueError(f'SDK wrapper digest differs: {name}')
    return data


def install_mesa_bundle(image, lib_dir, mesa, ndk_cxx, replace):
    elf_abi = b'\x01\x01' if lib_dir == 'lib' else b'\x02\x01'
    machine = 40 if lib_dir == 'lib' else 183
    libraries = {f'{name}.so': f'egl/{name}_mesa.so' for name in ('libEGL', 'libGLESv1_CM', 'libGLESv2')}
    libraries.update({name: name for name in ('libgallium_dri.so', 'libglapi.so', 'libdrm.so', 'libc++_shared.so')})
    for name, destination in libraries.items():
        path = ndk_cxx if name == 'libc++_shared.so' else mesa / name
        data = path.read_bytes()
        if data[:6] != b'\x7fELF' + elf_abi or int.from_bytes(data[18:20], 'little') != machine:
            raise ValueError(f'Wrong Android ABI for {path}')
        replace(image, f'/{lib_dir}/{destination}', data, label='same_process_hal_file')


def remove_legacy_infrared(image, read):
    # Until an IR HAL can use the GKI driver, this fixture has no IR service.
    # Android waits synchronously if the feature is advertised without a HAL.
    for path, marker in (
        ('/etc/permissions/android.hardware.consumerir.xml', b'android.hardware.consumerir'),
        ('/etc/vintf/manifest/android.hardware.ir@1.0-service.wayne.xml', b'IConsumerIr'),
        ('/etc/init/android.hardware.ir@1.0-service.wayne.rc', b'vendor.ir-hal-1-0'),
    ):
        if marker not in read(image, path):
            raise ValueError(f'Unexpected legacy IR configuration: {path}')
        subprocess.run(['debugfs', '-w', '-R', f'rm {path}', str(image)], check=True, capture_output=True)
        if read(image, path):
            raise ValueError(f'Could not remove {path} from trial vendor')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base-vendor', type=Path, required=True)
    parser.add_argument('--sdk28-hal-dir', type=Path, required=True)
    parser.add_argument('--mesa-libs', type=Path, required=True)
    parser.add_argument('--mesa-libs-arm32', type=Path, required=True)
    parser.add_argument('--ndk-cxx-arm32', type=Path, required=True)
    parser.add_argument('--ndk-cxx', type=Path, required=True)
    parser.add_argument('--soft-hal-dir', type=Path, required=True)
    parser.add_argument('--wayne-hal-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, default=LAB / 'vendor-wayne-graphics.img')
    args = parser.parse_args()
    base, target = args.base_vendor.resolve(), args.output.resolve()
    if base == target or not all(path.is_relative_to(LAB.resolve()) for path in (base, target)):
        raise ValueError('Expected a separate lab vendor copy under out/android15-qpr2')
    if base.stat().st_size != 2147999744:
        raise ValueError('Unexpected lab vendor size')

    helper = runpy.run_path(str(ROOT / 'tools/boot-android15-lab.py'))
    replace = helper['replace_vendor_file']
    read = helper['read_vendor_config']
    temporary = target.with_suffix('.tmp.img')
    subprocess.run(['cp', '--sparse=always', '--reflink=auto', '--', str(base), str(temporary)], check=True)
    try:
        graphics = ROOT / 'vendor/wayne/graphics'
        same_process = 'same_process_hal_file'
        gatekeeper = 'android.hardware.gatekeeper@1.0-service-qti'
        service_file = args.soft_hal_dir / gatekeeper
        service_binary = service_file.read_bytes()
        service_build = json.loads(service_file.with_suffix('.json').read_text())
        if (service_build['kind'] != 'gatekeeper' or service_build['security_level'] != 'software'
                or service_build['selftest_only']
                or hashlib.sha256(service_binary).hexdigest() != service_build['sha256']):
            raise ValueError('Expected the verified AOSP software Gatekeeper service')
        replace(temporary, f'/bin/hw/{gatekeeper}', service_binary,
                mode=0o755, label='hal_gatekeeper_qti_exec')
        replace(temporary, f'/etc/init/{gatekeeper}.rc', (graphics / 'init.gatekeeper-trial.rc').read_bytes())
        replace(temporary, '/lib64/libgatekeeper.so', (args.soft_hal_dir / 'libgatekeeper.so').read_bytes(),
                label='vendor_file')
        service, allocator, mapper = SDK_WRAPPERS
        replace(temporary, '/bin/hw/vendor.qti.hardware.display.allocator-service',
                wrapper(args.sdk28_hal_dir, service), mode=0o755, label='hal_graphics_allocator_default_exec')
        replace(temporary, '/etc/init/vendor.qti.hardware.display.allocator-service.rc',
                (graphics / 'init.graphics-trial.rc').read_bytes())
        replace(temporary, f'/lib64/hw/{allocator}', wrapper(args.sdk28_hal_dir, allocator), label='vendor_file')
        replace(temporary, f'/lib64/hw/{mapper}', wrapper(args.sdk28_hal_dir, mapper), label=same_process)
        replace(temporary, '/lib64/hw/gralloc.wayne.so',
                (args.wayne_hal_dir / 'gralloc.wayne.so').read_bytes(), label=same_process)
        replace(temporary, '/lib64/hw/hwcomposer.wayne.so',
                (args.wayne_hal_dir / 'hwcomposer.wayne.so').read_bytes(), label='vendor_file')

        install_mesa_bundle(temporary, 'lib64', args.mesa_libs, args.ndk_cxx, replace)
        install_mesa_bundle(temporary, 'lib', args.mesa_libs_arm32, args.ndk_cxx_arm32, replace)
        remove_legacy_infrared(temporary, read)

        for hal, interface, fragment, transport in (
            ('allocator', 'IAllocator', 'vendor.qti.hardware.display.allocator-service.xml', '<transport>hwbinder</transport>'),
            ('mapper', 'IMapper', 'android.hardware.graphics.mapper-impl-qti-display.xml',
             '<transport arch="64">passthrough</transport>'),
        ):
            declaration = f"""<manifest version="1.0" type="device">
    <hal format="hidl">
        <name>android.hardware.graphics.{hal}</name>
        {transport}
        <fqname>@2.0::{interface}/default</fqname>
    </hal>
</manifest>
"""
            replace(temporary, '/etc/vintf/manifest/' + fragment, declaration.encode())

        properties = {'ro.hardware.hwcomposer': 'wayne', 'ro.hardware.gralloc': 'wayne',
                      'ro.hardware.egl': 'mesa', 'ro.opengles.version': '196609'}
        # The software renderer compiles shaders as needed. Keep the optional
        # startup warm-up from delaying display registration and SystemServer.
        for category in ('hole_punch', 'solid_layers', 'solid_dimmed_layers', 'image_layers',
                         'image_dimmed_layers', 'clipped_layers', 'shadow_layers', 'pip_image_layers',
                         'transparent_image_dimmed_layers', 'clipped_dimmed_image_layers',
                         'edge_extension_shader'):
            properties[f'debug.sf.prime_shader_cache.{category}'] = 'false'
        lines = read(temporary, '/build.prop').decode().splitlines()
        retained = [line for line in lines if line.partition('=')[0] not in properties]
        retained.extend(f'{name}={value}' for name, value in properties.items())
        replace(temporary, '/build.prop', ('\n'.join(retained) + '\n').encode(), label='vendor_file')
        ueventd = read(temporary, '/ueventd.rc')
        replace(temporary, '/ueventd.rc', ueventd + b'\n/dev/dri/card0 0660 system graphics\n'
                b'/dev/dma_heap/system 0660 system graphics\n', label='vendor_file')
        subprocess.run(['e2fsck', '-fn', str(temporary)], check=True)
        temporary.replace(target)
    finally:
        temporary.unlink(missing_ok=True)
    print(json.dumps({'vendor': str(target), 'sha256': helper['digest'](target),
                      'scope': 'isolated Android 15 graphics fixture'}))


if __name__ == '__main__':
    main()
