# Wayne NT36xxx input module

The Wayne panel uses a Novatek NT36xxx controller at I2C address `0x62` on BLSP1 QUP1. The reset and interrupt lines are TLMM GPIO 66 and 67, and the controller I/O rail is PM660 L11 at 1.8 V. The wiring and the NT36772 event-buffer selection were recovered from the prior Linux 6.12 hardware bring-up; that bring-up recorded real touch coordinates on the phone.

`nt36xxx.c` is built as a vendor-owned module against the pinned ACK GKI. It does not modify the common GKI Image and it does not reuse a 4.19 `.ko`. `wayne-input.dtsi` adds the I2C client, rail, GPIO states and 1080x2160 input geometry. The two DTS wrappers are for the storage-only probe and the bootloader-framebuffer probe.

Build and stage the input-only set:

```sh
JOBS=4 bash tools/build-early-modules.sh common prebuilts/clang-r536225 --input
python3 tools/stage-early-modules.py \
  --build-dir out/wayne-input-kmi \
  --additional-list vendor/wayne/input-modules.list
python3 tools/audit-vendor-kmi.py \
  --lock sources.lock.json --cache cache \
  --vendor-modules out/wayne-input-kmi/vendor-ramdisk-modules \
  --report out/wayne-input-kmi/kmi-audit.json \
  --nm prebuilts/clang-r536225/bin/llvm-nm
python3 tools/boot-wayne-probe.py \
  --build-dir out/wayne-input-kmi \
  --mkbootimg cache/mkbootimg-android11.py \
  --dts vendor/wayne/wayne-input.dts --nokaslr
```

For the display plus input set, pass both `--display --input` and use `wayne-bootfb-input.dts`. The final local validation built 44 modules, found zero non-KMI imports and zero missing providers, loaded all 44 modules in QEMU, and produced a DTB containing `touchscreen@62`. The fixed GKI Image digest remained `591099f5c5048bb84c5d3e102bee99f0857216db743d84e1ddaa7b6ef8c272fd`.

The QEMU guest has no Wayne touchscreen hardware, so it can validate module ABI, dependency order and boot packaging only. A phone test still needs a temporary boot with the matching input DTB and module set, then serial or pstore evidence for `nt36xxx` probe, flash ID, firmware handoff and `touch x=... y=...` reports. No partition was written for this change.
