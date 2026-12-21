# Wayne Android 16 temporary-boot probe

[probe.patch](probe.patch) reconstructs the early userspace program used in
the 420-second swipe trial on Wayne. Apply it directly to the unmodified
`tools/wayne-early-probe.c` at `4d8b3dff0c7a`. The QEMU patch in
`tools/a16/early.patch` uses a different vendor block device and overlaps
this one. Choose one patch per build.

## Build a separate copy

From the repository root on Linux, use GNU patch, an AArch64 cross compiler
with static libc and Linux DRM headers, and a fresh output directory.

```sh
set -eu
work=$(mktemp -d)
src=tools/wayne-early-probe.c
delta=tools/wayne-device/probe.patch
echo "154ee6ef97ec343eee2dadc50c77acd9d81db89bfe538eb0a913ff251b14c621  $src" | sha256sum -c -
patch --batch --fuzz=0 -o "$work/probe.c" "$src" "$delta"
echo "040dc0ae135bdda2059acf6d8e0f636fe42217cef530d167ff76fdd8e7049c2e  $work/probe.c" | sha256sum -c -
gfx=vendor/wayne/graphics
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Werror -s \
    -DWAYNE_DRM_STANDALONE -I "$gfx" "$work/probe.c" "$gfx/native-drm.c" \
    -o "$work/wayne-prepare"
printf 'Probe binary: %s\n' "$work/wayne-prepare"
```

The source checksums assume LF line endings. The commands leave the tracked
source unchanged. Forward and reverse `git apply` checks on a separate copy
reproduced the two source hashes. GNU patch with zero fuzz produced the same
patched source.

## Trial assumptions

The probe runs as `/wayne-prepare` before Android init. Packaging also needs
compatible ramdisk contents, device tree, modules, fstab and Android images.
Use the read-only staging layout below when reviewing the source. The build
ID `16826813` comes from [sources.lock.json](../../sources.lock.json).

| Block | Backing in phone mode | Access |
| --- | --- | --- |
| loop8 | `.wayne-a16-km-16826813/system.img` (1889701888 bytes) | read-only |
| loop9 | `.wayne-a16-swipe-16826813/vendor.img` (2147999744 bytes) | read-only |
| loop10 | memfd populated from `/trial-userdata.sparse` | volatile |
| loop11 | 1 MiB memfd for the persistent block service | volatile |
| loop12 | 32 MiB ramdisk file `/trial-metadata.ext4` | volatile |

The first two paths are relative to the original userdata root. The probe
mounts that ext4 volume read-only with `noload`, checks eMMC read-only mode
and validates staged file types and lengths before handoff. Verify image
digests separately. A matching length alone cannot establish image identity.

In Android phone mode outside the lab, the existing timer requests a
bootloader restart. The trial specified `wayne.recovery_seconds=420`. The
patch accepts 60 to 900 seconds in five-second increments and defaults to
90 seconds. Timing starts before module loading. Allow additional time for
USB enumeration. The timer depends on a functioning kernel.

The DRM check attempts three color-bar frames before Android init. A
successful submission records a driver return code. Confirming visible
panel output and physical touch requires independent observation.
