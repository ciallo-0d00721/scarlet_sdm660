# Wayne / SDM660 GKI vendor port

## Physical GKI 6.12 CPU frequency scaling

The [DVFS bring-up](tools/wayne-dvfs/README.md) now exposes both physical
CPU policies with schedutil. Independent PMU measurements confirm real
300 MHz to approximately 1.84/2.21 GHz transitions, with eight-core load
and setting restoration verified. Android desktop integration remains a
separate acceptance item; this result does not establish GPU acceleration.

## Android 16 on Xiaomi Mi 6X

The [temporary device trial](tools/wayne-device/README.md) reached Launcher3
on physical Wayne hardware. Framework-injected input opened All Apps and Back
returned to the desktop state. Visible panel output and physical touch remain
unconfirmed. The trial used a reduced vendor and disposable Android data.

## Android 16 QEMU desktop test

See the [Android 16 build and desktop test](tools/a16/README.md) for the SDK 36 fixture, boot fixes and UI evidence procedure. This source snapshot requires separately prepared local inputs. The VM uses software rendering and Android framework input. No physical device testing is implied.

## Project scope

This repository contains the device-owned adaptation layer for the Xiaomi Wayne / Qualcomm SDM660 platform on the official Android 16 `android16-6.12` GKI family. The generic GKI Image is treated as an immutable input. Board support is delivered through vendor modules, device trees, Android init/fstab fixtures, and userspace integration work.

## Scope

- Pin the ACK release, source commit, KMI, toolchain and official artifact digests in [`sources.lock.json`](sources.lock.json).
- Build SDM660 early dependencies as vendor modules against the exact GKI build.
- Provide optional display modules using standard DRM, simpledrm and DMA-BUF interfaces.
- Provide the optional Wayne NT36xxx touchscreen module, QUP I2C/BAM DMA dependencies and matching device trees.
- Exercise Android 15+ vendor adaptation in isolated QEMU fixtures before any phone trial.
- Keep KernelSU as a separately verified optional extension; it is not part of the board driver ABI.

This is a vendor adaptation project, not a replacement common kernel. Legacy 4.19 modules, private exports, old ION/KGSL compatibility code, phone images, credentials and build caches are intentionally excluded.

## Layout

| Path | Purpose |
| --- | --- |
| [`vendor/wayne`](vendor/wayne) | Wayne board DTs, module lists, init fixtures, graphics and input adaptation |
| [`vendor/wayne/input`](vendor/wayne/input) | NT36xxx touchscreen vendor module and its build notes |
| [`tools`](tools) | Reproducible verification, module staging, boot packaging and Android 15 lab helpers |
| [`manifests`](manifests) | Pinned official Android kernel build manifest |
| [`sources.lock.json`](sources.lock.json) | Release pins and SHA-256 digests for external inputs |

The ACK source tree, pinned Clang toolchain, downloaded artifacts and all generated outputs are local build inputs. They are deliberately ignored and must not be committed.

## Build and verify

Prepare the exact external inputs named by [`sources.lock.json`](sources.lock.json), including the ACK source tree, hermetic Clang toolchain, official GKI artifacts, `dtc`, `depmod`, `modprobe`, QEMU and the AOSP legacy boot packer. Do not substitute a host compiler when building GKI-compatible vendor modules.

Build the storage and power dependency set:

```sh
JOBS=4 bash tools/build-early-modules.sh common prebuilts/clang-r536225
python3 tools/stage-early-modules.py
python3 tools/audit-vendor-kmi.py \
  --lock sources.lock.json --cache cache \
  --vendor-modules out/wayne-early-modules/vendor-ramdisk-modules \
  --report out/wayne-early-modules/kmi-audit.json \
  --nm prebuilts/clang-r536225/bin/llvm-nm
python3 tools/boot-wayne-probe.py \
  --mkbootimg cache/mkbootimg-android11.py --nokaslr
```

Build the optional display and touchscreen set:

```sh
JOBS=4 bash tools/build-early-modules.sh common prebuilts/clang-r536225 --display --input
python3 tools/stage-early-modules.py \
  --build-dir out/wayne-display-input-kmi \
  --additional-list vendor/wayne/display-modules.list \
  --additional-list vendor/wayne/input-modules.list
python3 tools/audit-vendor-kmi.py \
  --lock sources.lock.json --cache cache \
  --vendor-modules out/wayne-display-input-kmi/vendor-ramdisk-modules \
  --report out/wayne-display-input-kmi/kmi-audit.json \
  --nm prebuilts/clang-r536225/bin/llvm-nm
python3 tools/boot-wayne-probe.py \
  --build-dir out/wayne-display-input-kmi \
  --mkbootimg cache/mkbootimg-android11.py \
  --dts vendor/wayne/wayne-bootfb-input.dts \
  --drm-selftest out/wayne-display-kmi/drm-selftest-static \
  --nokaslr
```

Run the official GKI and first-stage checks with the external artifacts prepared in the ignored input directories:

```sh
sh tools/run-gki-verify.sh
sh tools/run-first-stage-smoke.sh <matching-boot-image> \
  <matching-boot-sha256> vendor/wayne/fstab.qcom
```

The Android 15 lab is file-backed and disposable. Use [`tools/build-wayne-android15.py`](tools/build-wayne-android15.py) only after the matching vendor fixture, GKI inputs and DTB have been prepared. A phone candidate must use temporary boot and a validated recovery path.

## Validation boundary

An earlier vendor-module validation built and staged 44 modules for the display-plus-input set. The pinned GKI KMI audit reported zero non-KMI imports and zero missing providers; QEMU loaded all 44 modules. The generated Wayne DTB contained the `touchscreen@62` node. The official GKI Image remained unchanged with SHA-256 `591099f5c5048bb84c5d3e102bee99f0857216db743d84e1ddaa7b6ef8c272fd`.

The QEMU guest has no Wayne touchscreen controller or physical panel, so those results prove build compatibility, dependency ordering and packaging only. Real hardware still needs temporary-boot validation of NT36xxx probe, firmware handoff, suspend/resume, touch coordinates, USB/ADB and physical display scanout. No partition-writing operation is part of this repository.

## Security and provenance

Do not commit phone backups, raw logs, ADB keys, signing keys, vendor images, generated modules, toolchain trees or local machine paths. Keep recovery material outside the repository. Recheck the working tree and scan for credentials before publishing a commit.

External references:

- [Android GKI](https://source.android.com/docs/core/architecture/kernel/generic-kernel-image)
- [Stable KMI](https://source.android.com/docs/core/architecture/kernel/stable-kmi)
- [Android 16 6.12 GKI releases](https://source.android.com/docs/core/architecture/kernel/gki-android16-6_12-release-builds)
- [KernelSU installation](https://kernelsu.org/guide/installation.html)

### Android 15 QEMU security and module inputs

`tools/build-wayne-android15.py --module-build-dir <staged output>` uses a
separate module build after checking its pinned release, load order, and
file digests.

QEMU virt cannot run the stock Qualcomm TEE services. With
`--lab-logcat --lab-virtual-hardware`, `--lab-security-sdk-vendor` takes the
ext4 vendor partition from the Android SDK 35 ARM64 reference image.
It stages the reference software KeyMint and Gatekeeper in the disposable
QEMU vendor with their matching private libraries. The report records
reference image and ELF SHA-256 hashes. The trial uses SELinux Enforcing.
