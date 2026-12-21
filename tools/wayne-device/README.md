# Android 16 temporary device trial

One Xiaomi Mi 6X (Wayne, SDM660) booted SDK 36 with the official
`6.12.92-android16-6-gf4cf7d51e6be-ab16826813-4k` kernel. Android reported
`sys.boot_completed=1` and SELinux Enforcing. Launcher3 accepted a
framework-injected swipe and returned from All Apps after Back.

## Evidence and limits

| Approximate uptime | Observation |
| --- | --- |
| 122 s | Android reported boot complete, SurfaceFlinger running and boot animation stopped. |
| 167 s | Launcher3 had focus during the home check. Logical size was 540 × 1080 at density 220. |
| 249 s | The second swipe check still recorded Normal. |
| 276 s | After the third swipe, two state samples recorded AllApps. One explicitly reported no transition in progress. |
| 314 s | Back had returned successfully. QuickstepLauncher had focus with stable and current states Normal and no transition in progress. |

The script tries upward gestures from (175, 928) to (175, 44) over 5500,
12000 and 1800 ms, stopping on AllApps. The durations come from the tested
script. Some characters in the persisted records were damaged, including
parts of timing and state fields. The table relies on surviving fields and
the sequence of samples. Input command exit status alone cannot verify a
state change.

Home and drawer JPEG records could not be verified because of corruption.
The final capture timed out. No screenshot was accepted as evidence. This
run establishes Android framework state only. Physical scanout, frame rate,
finger input, battery reporting and daily use remain unverified.

The restart timer was set to 420 seconds. The host detected the same Wayne
bootloader 430.3 seconds after launch. Following stock OS startup for
evidence collection, boot and recovery partition SHA-256 values matched
their pretrial backups. The phone was returned to the bootloader. Original
userdata contained staged test files. The temporary Android instance used
volatile data and metadata.

## Source and checks

* [Early probe](probe.md) describes the separate patch, the required image
  layout and the restart timer. Recompiling the patched source reproduced
  the tested probe binary byte for byte.
* [Vendor preparation](minimal-vendor.md) uses a local prepared donor.
  Set `STATUS=tools/wayne-device/status.sh` for the [tested script](status.sh).
  The script changes display and power settings on disposable Android data
  and writes diagnostics to pmsg. Keep captures private. The device trial
  omitted the post-boot ADB gadget. The offline rebuild passed e2fsck.
  All 16 changed paths matched the tested image for contents or absence
  and for the extended attributes reported by debugfs on retained files.
  Whole filesystem hashes differed. Only the original trial image was booted.
* [Touch diagnostic patch](touch.patch) limits firmware recovery to two
  attempts after repeated recovery reports. The driver continued dropping
  reports. This experiment does not resolve physical touch. Apply with
  `git apply tools/wayne-device/touch.patch` in a separate source copy.
  Both probe and touch patches reproduced the tested source files.
  Reverse application restored the original source hashes.
* QEMU preflight checked loop mounts, SELinux policy loading and second-stage
  init during a 165-second observation window. The [earlier VM desktop
  test](../a16/README.md) used a different fixture.

These sources require separately prepared local inputs. See the
[release boundary](../../RELEASE.md). No distributable ROM or device
installation workflow is included.
