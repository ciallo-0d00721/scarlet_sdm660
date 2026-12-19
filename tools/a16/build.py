#!/usr/bin/env python3
"""Build disposable Wayne Android 16 QEMU inputs. No device access."""
import argparse
import gzip
import os
from pathlib import Path
import runpy
import shutil
import subprocess as sp

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def helper(name):
    return runpy.run_path(str(ROOT / "tools" / name))


lab = helper("boot-android15-lab.py")
pack = helper("build-wayne-android15.py")
probe = helper("boot-wayne-probe.py")
archive = helper("extract-first-stage.py")
check = lab["require"]


def run(*command):
    sp.run(command, check=True)


def vendor_image(src, out):
    """Adapt a disposable Mesa + SDK security QEMU vendor from the API 35 lab."""
    read, put = lab["read_vendor_config"], lab["replace_vendor_file"]
    vendor = out / "vendor.img"
    check(src.is_file() and src.stat().st_size == 2147999744, "Wrong vendor layout")
    check(lab["digest"](src) == os.environ["WAYNE_LAB_VENDOR_SHA256"], "Check lab vendor digest")
    run("cp", "--sparse=always", "--", src, vendor)
    check(b"/dev/block/loop10 /data " in read(vendor, "/etc/fstab.qcom"), "Expected lab userdata")
    status = "/etc/wayne-trial-status.sh"
    data = read(vendor, status)
    check(data.count(b'"$sdk" = 35') == 1, "Check API 35 status script")
    put(vendor, status, data.replace(b'"$sdk" = 35', b'"$sdk" = 36')
        .replace(b"max_samples=75", b"max_samples=130"))
    prop = read(vendor, "/build.prop")
    for key, old, new in (("ro.hw_timeout_multiplier", 2, 30), ("ro.sf.lcd_density", 440, 200)):
        line = f"{key}={old}\n".encode()
        check(prop.count(line) == 1, f"Check {key}")
        prop = prop.replace(line, f"{key}={new}\n".encode())
    put(vendor, "/build.prop", prop, label="vendor_file")
    rc = "/etc/init/wayne-qemu-logcat.rc"
    text = read(vendor, rc)
    check(b"service wayne-qemu-logcat " in text, "Expected QEMU log collector")
    put(vendor, rc, text + (HERE / "desktop.rc").read_bytes())
    put(vendor, "/etc/wayne-desktop.sh", (HERE / "desktop.sh").read_bytes())


def make_images(out):
    data = out / "userdata.img"
    run("truncate", "-s", "2G", data)
    run("mkfs.ext4", "-q", "-F", "-m", "0", "-O", "verity", "-L", "userdata", data)
    pack["prepare_lab_log_data"](data, out)
    metadata = out / "metadata.ext4"
    run("truncate", "-s", "32M", metadata)
    run("mkfs.ext4", "-q", "-F", "-b", "4096", "-m", "0", "-L", "metadata", metadata)
    label = out / "root-context"
    label.write_bytes(b"u:object_r:metadata_file:s0\0")
    run("debugfs", "-w", "-R", f"ea_set -f {label} / security.selinux", metadata)
    actual = out / "metadata-label"
    run("debugfs", "-R", f"ea_get -f {actual} / security.selinux", metadata)
    check(actual.read_bytes() == label.read_bytes(), "Missing metadata label")
    run("e2fsck", "-nf", metadata)
    return metadata


def build(args):
    fixture = lab["LOCK"]["android16_fixture"]
    kernel, _ = probe["verified_kernel"]()
    check(args.system.stat().st_size == fixture["system_bytes"]
          and lab["digest"](args.system) == fixture["system_sha256"], "Wrong Android 16 GSI")
    check(lab["digest"](args.boot) == os.environ["WAYNE_BOOT_SHA256"], "Check boot donor")
    src, order = probe["validate_staged_modules"](args.modules.resolve())
    check({"simpledrm.ko", "msm.ko", "system_heap.ko"} <= set(order), "Missing graphics modules")
    out = args.out.resolve()
    check(not any(c.isspace() or c == "," for c in str(out)), "Use a simple output path")
    out.mkdir(parents=True)
    lab["stage_modules"].__globals__["OUT"] = out
    shutil.copyfile(kernel, out / "Image")
    virtio, extra = lab["stage_modules"]()
    check(not set(extra).intersection(order), "Duplicate modules")
    mods = out / "modules"
    shutil.copytree(src, mods)
    for path in virtio.iterdir():
        target = mods / path.name
        target.write_bytes((target.read_bytes() if target.exists() else b"") + path.read_bytes())
    print(f"{len(order)} Wayne + {len(extra)} virtio modules")
    vendor_image(args.vendor, out)
    metadata = make_images(out)
    source = out / "probe.c"
    run("patch", "--fuzz=0", "-o", source, ROOT / "tools/wayne-early-probe.c", HERE / "early.patch")
    binary = out / "wayne-prepare"
    run("aarch64-linux-gnu-gcc", "-static", "-O2", "-Wall", "-Wextra", "-Werror",
        "-s", source, "-o", binary)
    rd = pack["make_ramdisk"](out, mods, binary.read_bytes(), b"", args.boot,
                              archive, HERE / "fstab.qcom")
    extra_cpio = archive["newc"]([("trial-metadata.ext4", 0o100600, metadata.read_bytes())])
    rd.write_bytes(gzip.compress(gzip.decompress(rd.read_bytes()) + extra_cpio, mtime=0))
    pack["graphics_lab_dtb"](out / "framebuffer.dtb", "8", "4608")
    if args.check_only:
        print("Components built, GPT intentionally skipped")
        return
    stage = out / "stage/.wayne-a16-test-16826813"
    stage.mkdir(parents=True)
    run("cp", "--sparse=always", "--reflink=auto", "--", args.system, stage / "system.img")
    lab["make_ext4_disk"](stage.parent, out / "waynestage.gpt", "waynestage", 6 * 1024**3)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("boot", "system", "vendor", "modules", "out"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--check-only", action="store_true", help="skip the large system GPT")
    build(parser.parse_args())
