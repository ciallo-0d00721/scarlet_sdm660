#!/usr/bin/env python3
"""Boot the pinned unchanged GKI Image with an external diagnostic initramfs."""
import argparse
import hashlib
import json
import pathlib
import re
import subprocess
import time

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--lock', type=pathlib.Path, required=True)
p.add_argument('--image', type=pathlib.Path, required=True)
p.add_argument('--initramfs', type=pathlib.Path, required=True)
p.add_argument('--report', type=pathlib.Path, required=True)
p.add_argument('--expect-ksu', action='store_true')
p.add_argument('--timeout', type=int, default=60)
a = p.parse_args()
lock = json.loads(a.lock.read_text())
sha = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
before = sha(a.image)
if before != lock['gki']['image_sha256']:
    raise SystemExit('Refusing non-pinned/custom kernel Image')
cmd = ['qemu-system-aarch64', '-machine', 'virt,gic-version=3', '-cpu', 'max',
       '-smp', '2', '-m', '1024', '-display', 'none', '-serial', 'stdio',
       '-monitor', 'none', '-no-reboot', '-kernel', str(a.image.resolve()),
       '-initrd', str(a.initramfs.resolve()), '-append',
       'console=ttyAMA0 rdinit=/init panic=1 printk.devkmsg=on']
start = time.monotonic()
timed_out = False
try:
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=a.timeout)
    log, code = proc.stdout, proc.returncode
except subprocess.TimeoutExpired as e:
    log, code, timed_out = e.stdout or b'', None, True
text = log.decode(errors='replace')
boot = ('GKI_BOOT_OK release=' + lock['gki']['kernel_release'] + ' page_size=4096') in text
ksu = 'GKI_KSU_MODULE_OK scope=module-initialization-only' in text
failures = re.findall(r'^.*(?:Kernel panic|Oops:|BUG:).*$', text, re.M)
after = sha(a.image)
report = {'passed': code == 0 and boot and ksu == a.expect_ksu and not failures and before == after,
          'image_sha256': before, 'official_kernel_payload_unchanged': before == after,
          'kernel_release': lock['gki']['kernel_release'], 'qemu_exit_code': code,
          'timed_out': timed_out, 'elapsed_seconds': round(time.monotonic()-start, 3),
          'boot_verified': boot, 'kernelsu_module_initialized': ksu,
          'expected_kernelsu': a.expect_ksu, 'kernel_failures': failures,
          'initramfs_sha256': sha(a.initramfs), 'command': cmd,
          'phone_hardware_verified': False, 'android15_plus_verified': False,
          'android_app_root_verified': False,
          'scope': 'QEMU virt + external RAM PID1 + optional official KernelSU module initialization'}
a.report.parent.mkdir(parents=True, exist_ok=True)
a.report.with_suffix('.log').write_bytes(log)
a.report.write_text(json.dumps(report, indent=2) + '\n')
print(json.dumps(report, indent=2))
raise SystemExit(0 if report['passed'] else 1)
