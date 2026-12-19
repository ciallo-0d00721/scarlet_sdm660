# Release boundary

This is the sanitized source release for the Wayne / SDM660 vendor adaptation.

## Included

- Pinned ACK/GKI manifest and artifact lock metadata.
- Vendor-owned Wayne device trees, module fragments, init fixtures and module lists.
- Optional DRM/display integration and NT36xxx touchscreen module source.
- Build, staging, KMI audit, boot packaging and Android lab verification tools.
- Documentation of the validation boundary and remaining hardware work.

## Excluded

- Linux source checkouts and vendor reference trees.
- Downloaded GKI source, Clang toolchains, Android images and generated outputs.
- Phone backups, raw serial logs, pstore captures, ADB keys and signing material.
- Historical experiment folders, temporary Python environments and editor metadata.
- Phone flashing commands and credentials.

Prepare external inputs according to [`sources.lock.json`](sources.lock.json), then use the commands in [`README.md`](README.md). Generated files belong under the ignored `cache/`, `common/`, `out/` and `prebuilts/` directories and must stay outside the commit.

The initial release is intentionally a source-and-verification repository. A successful QEMU module load or KMI audit does not certify physical Wayne display, touchscreen, USB, Android framework compatibility or application root access.
