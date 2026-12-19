# Android 16 on Wayne's QEMU lab

This experiment runs a Google ARM64 GSI (BP4A.251205.006, SDK 36) on the unmodified
Android 16 GKI 6.12.92 (build 16826813). QEMU virt supplies eight Cortex-A53 CPUs,
4608 MiB RAM and a 480 × 960 simple framebuffer. Graphics use the Wayne HWC and
Mesa software rendering. A framework touchscreen event exercises Launcher3.
The VM cannot validate SDM660 physical scanout or the NT36xxx touch controller.

## Input preparation

Use a Linux machine with Python 3.11+, an AArch64 Linux cross compiler with static
libc, QEMU AArch64, dtc, GNU patch, util-linux, coreutils and e2fsprogs. Use
ordinary files, simple paths and fresh output directories. Keep local inputs private.

* Follow the root README for GKI verification. The builder reads
  `out/verified/Image`, `cache/boot-6.12-gz.img` and
  `cache/system_dlkm_staging_archive.tar.gz`. Supply the staged Wayne module
  directory containing `vendor-module-versions.json` and `vendor-ramdisk-modules/`.
  The tested set contained 46 Wayne modules, including simpledrm and system_heap.
  Four signed virtio modules were added from the GKI archive.
* Obtain the `android16_fixture` ZIP from [the lock](../../sources.lock.json).
  Verify its SHA-256 before extraction. The builder checks the extracted system.img.
* Bring a compatible Wayne boot donor for the first-stage init and a **prepared**
  API 35 lab vendor (2147999744 bytes). These inputs are not distributed here.
  The vendor must already contain the Mesa and Wayne graphics stack, loop10
  fstab, lab logging and SDK software security services. See
  [graphics preparation](../prepare-android15-graphics.py) and
  [lab integration](../build-wayne-android15.py). The required input is the
  disposable stage vendor after the virtual hardware and SDK security steps,
  before the temporary stage is discarded. Preserve that file locally during
  lab preparation. A raw phone vendor or an unmodified SDK vendor will not work.
  Set the expected SHA-256 values from trusted local records. The older
  scratch-data builder also expects WAYNE_VENDOR_SHA256 for its raw donor.

## Build and run

From the repository root, with BOOT, LAB_VENDOR, SYSTEM and MODULES pointing to
the prepared inputs and both digest variables exported in the environment, run

```sh
: "${WAYNE_BOOT_SHA256:?expected donor digest}"
: "${WAYNE_LAB_VENDOR_SHA256:?expected prepared lab vendor digest}"
python3 tools/a16/build.py --boot "$BOOT" --vendor "$LAB_VENDOR" \
  --system "$SYSTEM" --modules "$MODULES" --out out/qemu16
bash tools/a16/run.sh out/qemu16 7200
```

Use `--check-only` for a component build without the large GPT. The standard
run uses read-only system and vendor drives plus a writable disposable 2 GiB
userdata disk. Never substitute a host block device. Cold APEX extraction and
software rendering can take tens of minutes. The runner has a time limit.
Stop it with Ctrl-C once the probe has finished, or end it earlier if a
complete sequence is already available. To inspect results, run

```sh
python3 tools/a16/capture.py out/qemu16/userdata.img out/evidence-01
```

Capture replays the ext4 journal on a temporary copy. Use a new evidence
directory for each attempt. Live copies can lag or be incomplete. Prefer a
stopped VM for final evidence. If resuming a previous disk, avoid stale images
by checking the current log, timestamps and capture return codes.

## What to check

A 32 MiB ext4 filesystem in the initramfs is labeled metadata_file and mounted
read-write as /metadata in first stage. This lets aconfigd initialize its flag
storage. Without it, the observed framework failed while resolving RANGING.
This metadata is ephemeral. No SELinux permissive switch is used.

The QEMU copy uses density 200 and hardware timeout multiplier 30. Once boot
completes, a shell service wakes the display, dismisses the keyguard and requests
Home. On the VM it simulates AC power with the battery service, sets stay-awake, and sends periodic wake events during rendering. It disables window and transition animations and keeps the animator duration scale at 1 on disposable data and takes up to three sets of
captures. Inspect desktop.log and matching numbered PNGs. Look for Launcher3
in focus, visible home icons, the app list after a swipe from (165,858) to (165,40) over 17 seconds, and the original desktop after Back. A successful input
command or a changed image hash alone cannot establish a pass. The runner
does not automatically classify screenshots or assess frame rate.

## Observed result

The third sequence on a warmed disposable data disk showed the desktop,
then Search apps and the application grid, then the desktop again. The
focused window remained QuickstepLauncher. The corresponding StateManager
values were Normal, AllApps and Normal. The guest reported SDK 36 and
SELinux Enforcing. The probe completed and the host stopped QEMU.

Only the third gesture, a continuous 17-second swipe, opened the drawer in
this run. A 6.5-second swipe left the desktop visible. Separate motion
commands opened the long-press menu. Earlier trials also encountered
SystemUI timeouts. This is a functional smoke test. Frame rate, cold-boot
reliability and physical device behavior remain unverified.
