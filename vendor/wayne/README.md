# Wayne vendor adaptation

This directory contains the device-owned adaptation layer for the Wayne / SDM660 platform. It is built as vendor content against the pinned official Android 16 `android16-6.12` GKI artifacts.

## Board data

- `wayne-early.dts` describes the SDM660/PM660 early boot dependencies, eMMC, USB and recovery-safe board wiring.
- `wayne-bootfb.dts` adds the bootloader framebuffer and standard simpledrm test path.
- `wayne-input.dtsi` adds the optional NT36xxx touchscreen at BLSP1 QUP1 address `0x62`, reset GPIO 66, interrupt GPIO 67 and PM660 L11 at 1.8 V.
- `fstab.qcom` contains the first-stage mounts for the target partition layout.

## Modules

`early-modules.list` and `early-modules.fragment` describe the storage, power, clock, pinctrl and USB dependency set. `display-modules.list` and `display-modules.fragment` add the optional DRM/display set. `input-modules.list` and `input-modules.fragment` add QUP I2C, BAM DMA and the vendor-owned NT36xxx driver.

All modules must be rebuilt against the exact GKI build inputs named in [`sources.lock.json`](../../sources.lock.json). Do not reuse legacy 4.19 modules or introduce private-symbol lookups.

## Android lab fixtures

The init scripts, fstab, ART heap profile and graphics fixtures are for isolated Android 15+ QEMU and temporary-boot validation. They are not a replacement for a target-version vendor image. VINTF, SELinux, USB/ADB, physical display scanout, touchscreen events and recovery must be verified independently on hardware.

No phone partition is written by the build tools in this repository. Keep boot backups, raw logs, keys, images and generated artifacts outside the source tree.

See [`input/README.md`](input/README.md) for the NT36xxx module validation boundary.
