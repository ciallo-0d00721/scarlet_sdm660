#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-build the Wayne DMA-BUF allocator and DRM composer for Android arm64."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--ndk-toolchain', type=Path, required=True,
                        help='toolchains/llvm/prebuilt/linux-x86_64 from Android NDK r27d')
    parser.add_argument('--platform-include', type=Path, required=True, help='AOSP HAL headers')
    parser.add_argument('--drm-include', type=Path, required=True, help='exported DRM UAPI headers')
    parser.add_argument('--platform-libs', type=Path, required=True, help='Android VNDK link libraries')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()

    clang = args.ndk_toolchain / 'bin/aarch64-linux-android35-clang'
    readelf = args.ndk_toolchain / 'bin/llvm-readelf'
    version = subprocess.check_output([str(clang), '--version'], text=True)
    if 'Android' not in version or not re.search(r'clang version 18\.0\.4\b', version):
        raise ValueError('Expected the pinned Android NDK r27d compiler')
    graphics = ROOT / 'vendor/wayne/graphics'
    args.output.mkdir(parents=True, exist_ok=True)
    inputs = {'gralloc': ['gralloc-wayne.c'], 'hwcomposer': ['hwcomposer-wayne.c', 'native-drm.c']}
    libs = {'gralloc': ['libcutils.so'], 'hwcomposer': ['libcutils.so', 'libhardware.so']}
    report = {}
    for module, sources in inputs.items():
        name = f'{module}.wayne.so'
        binary = args.output / name
        libraries = [args.platform_libs / path for path in libs[module]]
        subprocess.run([str(clang), '-shared', '-fPIC', '-O2', '-std=gnu11', '-Wall', '-Wextra',
                        '-Werror', '-fvisibility=hidden', '-Wl,--no-undefined', f'-Wl,-soname,{name}',
                        '-I', str(args.platform_include), '-idirafter', str(args.drm_include),
                        *(str(graphics / source) for source in sources), *map(str, libraries), '-llog',
                        '-o', str(binary)], check=True)
        elf = subprocess.check_output([str(readelf), '-h', '-d', '-Ws', str(binary)], text=True)
        if ('AArch64' not in elf or '(RUNPATH)' in elf or '(RPATH)' in elf or
                not re.search(r'OBJECT\s+GLOBAL\s+DEFAULT\s+\d+\s+HMI\b', elf)):
            raise ValueError(f'Unexpected Android HAL ABI: {name}')
        report[name] = hashlib.sha256(binary.read_bytes()).hexdigest()
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
