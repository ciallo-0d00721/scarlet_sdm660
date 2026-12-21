# Minimal Wayne desktop vendor

`minimal-vendor.py` prepares an **offline copy** of a disposable Wayne test
vendor. It performs no device I/O. Keep the donor, generated files and all
captures private. This experimental configuration omits essential phone
services and uses software security components. Use only empty, temporary
Android data, with no accounts or personal content.

## Prerequisites

Use Linux, Python 3.11+, GNU coreutils and e2fsprogs. The input must be a
prepared 2147999744-byte ext4 file with Wayne graphics, scratch data on loop10,
the scratch persistent block on loop11, SDK software security services,
the trial status hook and the appended post-boot trial USB gadget block.
The starting fixture has boot animation disabled and no timeout multiplier.
See [trial setup](../build-wayne-android15.py) and
[SDK service preparation](../prepare-android15-lab-security.py). Raw vendor
backups and the [QEMU desktop fixture](../a16/README.md) lack this combination.

Set `TRIAL_VENDOR` to the local prepared input and export
`WAYNE_TRIAL_VENDOR_SHA256` from its trusted preparation record.
Set `STATUS` to the Android shell status script for the experiment.
Use a fresh output directory with no whitespace.

```sh
python3 tools/wayne-device/minimal-vendor.py \
  --vendor "$TRIAL_VENDOR" --status "$STATUS" --out out/desktop-vendor
```

The tool verifies the input and copy digests, installs the supplied status
script and filters init files against nine service names, including camera,
fingerprint, Bluetooth and network components. It removes fingerprint and Bluetooth
declarations, enables the boot animation and sets the hardware timeout
multiplier to 2. It removes the appended trial USB gadget block and keeps
the status hook. It checks that the health and thermal service declarations
remain. Their presence does not establish sensor functionality.

The copy becomes `vendor.img` only after a read-only filesystem check passes.
Discard any incomplete output directory after inspecting the failure. The
input remains unchanged. Filesystem timestamps can affect the output digest.
For repeatability, compare the configuration files themselves. In a local
file-level replay using the swipe status script, the adaptation reproduced
all 16 changed or removed files among 68 inspected input paths. That replay
simulated the filesystem operations and did not check ext4 metadata.
