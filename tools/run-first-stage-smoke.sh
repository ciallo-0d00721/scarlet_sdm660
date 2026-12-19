#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo 'Usage: run-first-stage-smoke.sh ORIGINAL_BOOT EXPECTED_SHA256 [VENDOR_FSTAB]' >&2
    exit 2
fi
out=out/stock-first-stage
ramdisk=ramdisk.cpio.gz
if [ "$#" -eq 3 ]; then
    out=out/vendor-first-stage
    ramdisk=vendor-ramdisk.cpio.gz
    python3 tools/extract-first-stage.py --boot "$1" --sha256 "$2" --out-dir "$out" --vendor-fstab "$3"
else
    python3 tools/extract-first-stage.py --boot "$1" --sha256 "$2" --out-dir "$out"
fi
python3 - <<'PY'
import hashlib
import json
from pathlib import Path

lock = json.loads(Path('sources.lock.json').read_text())
with Path('out/verified/Image').open('rb') as image:
    actual = hashlib.file_digest(image, 'sha256').hexdigest()
if actual != lock['gki']['image_sha256']:
    raise SystemExit('Kernel Image differs from the pinned official GKI')
PY

status=0
timeout 45s qemu-system-aarch64 \
    -machine virt,gic-version=3 -cpu max -smp 2 -m 1024 \
    -display none -serial stdio -monitor none -no-reboot \
    -kernel out/verified/Image -initrd "$out/$ramdisk" \
    -append 'console=ttyAMA0 rdinit=/init panic=1 loglevel=7 androidboot.hardware=qcom' \
    > "$out/qemu.log" 2>&1 || status=$?
grep -E 'Run /init|init first stage started|ReadDefaultFstab|first stage mount|required partitions|/system/bin/init|Loading SELinux policy|Kernel panic' "$out/qemu.log" | tail -n 20
python3 - "$out" "$status" "$ramdisk" <<'PY'
import json
import sys
from pathlib import Path

out = Path(sys.argv[1])
log = (out / 'qemu.log').read_text(errors='replace')
report = {
    'qemu_exit_code': int(sys.argv[2]),
    'kernel_ran_init': 'Run /init as init process' in log,
    'original_android_first_stage_started': 'init first stage started!' in log,
    'fstab_overlay': sys.argv[3] == 'vendor-ramdisk.cpio.gz',
    'fstab_lookup_failed': 'failed to read default fstab for first stage mount' in log,
    'partition_discovery_reached': 'required partitions' in log or 'Wait for partitions' in log,
    'selinux_setup_reached': 'Loading SELinux policy' in log,
    'android_second_stage_started': 'init second stage started!' in log,
    'scope': 'QEMU with the original legacy ramdisk and official GKI Image, without phone partitions',
}
passed = (report['qemu_exit_code'] == 0 and report['kernel_ran_init']
          and report['original_android_first_stage_started'])
if report['fstab_overlay']:
    passed = passed and not report['fstab_lookup_failed'] and report['partition_discovery_reached']
else:
    passed = passed and report['fstab_lookup_failed']
report['passed'] = passed
(out / 'qemu.json').write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report, indent=2))
raise SystemExit(0 if passed else 1)
PY
