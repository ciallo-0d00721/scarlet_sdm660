#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p out
python3 tools/verify-gki.py --lock sources.lock.json \
    --boot cache/boot-6.12-gz.img --out-dir out/verified \
    --ksu-module cache/lkm-aarch64-android16-6.12_kernelsu.ko \
    --ksu-manager cache/KernelSU_v3.3.1_32680-release.apk \
    --ksu-init cache/ksuinit-aarch64
aarch64-linux-gnu-gcc -static -Os -Wall -Wextra -Werror \
    tools/gki-smoke-init.c -o out/gki-smoke-init
python3 tools/make-smoke-initramfs.py --probe out/gki-smoke-init \
    --output out/plain.cpio
python3 tools/make-smoke-initramfs.py --probe out/gki-smoke-init \
    --ksu-init cache/ksuinit-aarch64 \
    --ksu-module cache/lkm-aarch64-android16-6.12_kernelsu.ko \
    --output out/kernelsu.cpio
python3 tools/smoke-gki.py --lock sources.lock.json \
    --image out/verified/Image --initramfs out/plain.cpio \
    --report out/plain-gki-smoke.json
python3 tools/smoke-gki.py --lock sources.lock.json \
    --image out/verified/Image --initramfs out/kernelsu.cpio \
    --report out/kernelsu-gki-smoke.json --expect-ksu
