#!/usr/bin/env python3
"""Prepare an offline Wayne Android 16 desktop trial vendor from a lab copy."""
import argparse
import os
from pathlib import Path
import runpy
import subprocess as sp
import xml.etree.ElementTree as ET


TOOLS = Path(__file__).resolve().parents[1]
OMIT = {
    "dms-hal-1-0", "time_daemon", "vendor.bluetooth-1-0", "vendor.camera-provider-2-4",
    "vendor.cnd", "vendor.dataqti", "vendor.fps_hal", "vendor.hvdcp_opti", "vendor.netmgrd",
}
DECLARATIONS = (
    "/etc/vintf/manifest/android.hardware.biometrics.fingerprint@2.1-service.wayne.xml",
    "/etc/permissions/android.hardware.fingerprint.xml",
    "/etc/permissions/android.hardware.bluetooth.xml",
    "/etc/permissions/android.hardware.bluetooth_le.xml",
)


def adapt(image, status, lab, pack):
    read, put = lab["read_vendor_config"], lab["replace_vendor_file"]
    check = lab["require"]
    check(b"/dev/block/loop10 /data " in read(image, "/etc/fstab.qcom"), "Expected scratch data")
    check(b"vendor.keymint-default" in read(image, "/etc/init/android.hardware.security.keymint-service.rc"),
          "Expected the prepared SDK security fixture")
    props = read(image, "/build.prop")
    old = b"debug.sf.boot_animation=false\n"
    check(b"ro.frp.pst=/dev/block/loop11\n" in props, "Expected scratch persistent block")
    check(props.count(old) == 1 and b"ro.hw_timeout_multiplier=" not in props, "Unexpected trial properties")
    usb = "/etc/init/hw/init.qcom.usb.rc"
    rc, marker, gadget = read(image, usb).partition(b"# Android 15 trial gadget.")
    check(marker and b"start adbd" in gadget and b"start adbd" not in rc
          and b"start wayne-trial-status" in rc, "Unexpected diagnostic init layout")

    put(image, "/etc/wayne-trial-status.sh", status)
    pack["omit_vendor_services"](image, put, OMIT)
    for path in DECLARATIONS:
        if read(image, path):
            sp.run(["debugfs", "-w", "-R", f"rm {path}", image], check=True)
            check(not read(image, path), f"Failed to remove {path}")
    path = "/etc/vintf/manifest.xml"
    manifest = ET.fromstring(read(image, path))
    for hal in manifest.findall("hal"):
        if hal.findtext("name") in ("android.hardware.bluetooth", "android.hardware.bluetooth.audio"):
            manifest.remove(hal)
    put(image, path, ET.tostring(manifest, encoding="utf-8") + b"\n")
    props = props.replace(old, b"debug.sf.boot_animation=true\n") + b"\nro.hw_timeout_multiplier=2\n"
    put(image, "/build.prop", props, label="vendor_file")
    put(image, usb, rc)
    check(b"service health-hal-2-1 " in read(image, "/etc/init/android.hardware.health@2.1-service.rc"),
          "Missing health service")
    check(b"service android.thermal-hal " in read(image, "/etc/init/android.hardware.thermal@2.0-service.wayne.qti.rc"),
          "Missing thermal service")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("vendor", "status", "out"):
        parser.add_argument("--" + name, required=True, type=Path)
    args = parser.parse_args()
    lab = runpy.run_path(str(TOOLS / "boot-android15-lab.py"))
    pack = runpy.run_path(str(TOOLS / "build-wayne-android15.py"))
    check = lab["require"]
    source, out = args.vendor.resolve(strict=True), args.out.resolve()
    check(source.is_file() and source.stat().st_size == 2147999744, "Wrong vendor layout")
    check(args.status.is_file(), "Expected a shell script")
    status = args.status.read_bytes()
    check(status.startswith(b"#!/system/bin/sh\n") and b"\r" not in status, "Expected Android shell with LF")
    sp.run(["sh", "-n"], input=status, check=True)
    expected = os.environ["WAYNE_TRIAL_VENDOR_SHA256"]
    check(lab["digest"](source) == expected, "Check prepared trial vendor digest")
    check(not any(c.isspace() for c in str(out)), "Use an output path without whitespace")
    out.mkdir(parents=True)
    lab["replace_vendor_file"].__globals__["OUT"] = out
    work = out / "vendor.img.partial"
    sp.run(["cp", "--sparse=always", "--reflink=auto", "--", source, work], check=True)
    check(lab["digest"](work) == expected, "Vendor copy differs")
    adapt(work, status, lab, pack)
    sp.run(["e2fsck", "-fn", work], check=True)
    vendor = work.rename(out / "vendor.img")
    print(lab["digest"](vendor), vendor)


if __name__ == "__main__":
    main()
