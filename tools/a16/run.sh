#!/bin/bash
# Run in the foreground. The only writable drive is the lab data file.
set -eu
cd -- "${1:?pass the build output directory}"
test -f userdata.img && test ! -L userdata.img || exit 2
log=$(mktemp serial.XXXXXXXX.log)
echo "QEMU serial output goes to $PWD/$log"
exec timeout -k 15s "${2:-7200}s" qemu-system-aarch64 \
  -machine virt,gic-version=3 -cpu cortex-a53 -smp 8 -m 4608 \
  -display none -serial stdio -monitor none -no-reboot \
  -kernel Image -initrd wayne-trial.cpio.gz -dtb framebuffer.dtb \
  -drive if=none,id=trial,format=raw,readonly=on,file=waynestage.gpt \
  -device virtio-blk-pci,drive=trial,addr=5 \
  -drive if=none,id=labdata,format=raw,cache=writeback,file=userdata.img \
  -device virtio-blk-pci,drive=labdata,addr=6 \
  -drive if=none,id=vendor,format=raw,readonly=on,file=vendor.img \
  -device virtio-blk-pci,drive=vendor,addr=7 \
  -append 'rdinit=/wayne-prepare printk.devkmsg=on loglevel=7 panic=5 androidboot.hardware=qcom wayne.android=1 console=ttyAMA0 wayne.lab=1 androidboot.boot_devices=4010000000.pcie androidboot.serialno=WAYNEQEMULAB wayne.lab_data=1' > "$log" 2>&1
