#!/usr/bin/env python3
"""Read disposable QEMU evidence via a temporary, journal-replayed copy."""
import argparse
from pathlib import Path
import subprocess as sp
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("image", type=Path)
parser.add_argument("out", type=Path)
args = parser.parse_args()
args.out.mkdir(parents=True, exist_ok=False)
files = ["wayne-framework-status.log", "wayne-runtime.log", "desktop.log"]
for n in (1, 2, 3):
    files.append(f"focus-{n}")
    files.extend(f"{n}-{state}.png" for state in ("home", "drawer", "back"))
with tempfile.TemporaryDirectory() as td:
    disk = Path(td) / "copy.ext4"
    sp.run(["cp", "--sparse=always", "--", args.image, disk], check=True)
    rc = sp.run(["e2fsck", "-y", "-E", "journal_only", disk]).returncode
    if rc not in (0, 1):
        raise SystemExit(f"journal recovery failed ({rc})")
    for name in files:
        result = sp.run(["debugfs", "-R", f"dump /local/tmp/{name} {name}", disk],
                        cwd=args.out, capture_output=True, check=True)
        dest = args.out / name
        if dest.exists():
            print(name, dest.stat().st_size)
        elif b"File not found" not in result.stderr:
            print(result.stderr.decode(errors="replace").strip())
if not any(args.out.iterdir()):
    raise SystemExit("No probe output recovered")
