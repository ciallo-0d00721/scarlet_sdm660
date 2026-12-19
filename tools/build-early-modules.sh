#!/usr/bin/env bash
# Build only modules and generated headers with the pinned GKI exports.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
root=$PWD
usage() {
    echo 'Usage: build-early-modules.sh ACK_SOURCE CLANG_TOOLCHAIN [--display] [--input] [--output-dir DIR]' >&2
    exit 2
}
[[ $# -ge 2 ]] || usage
src=$(realpath -- "$1")
llvm=$(realpath -- "$2")/bin
shift 2
display=false
input=false
output_override=
while (( $# )); do
    case "$1" in
        --display) display=true ;;
        --input) input=true ;;
        --output-dir)
            [[ $# -ge 2 && $2 != -* && -n $2 ]] || usage
            output_override=$(realpath -m -- "$2")
            shift
            ;;
        *) usage ;;
    esac
    shift
done
out=$root/out/wayne-early-modules
modlist=("$root/vendor/wayne/early-modules.list")
fragments=("$root/vendor/wayne/early-modules.fragment")
if $display; then
    out=$root/out/wayne-display-kmi
    modlist+=("$root/vendor/wayne/display-modules.list")
    fragments+=("$root/vendor/wayne/display-modules.fragment")
fi
if $input; then
    if $display; then
        out=$root/out/wayne-display-input-kmi
    else
        out=$root/out/wayne-input-kmi
    fi
    modlist+=("$root/vendor/wayne/input-modules.list")
    fragments+=("$root/vendor/wayne/input-modules.fragment")
fi
if [[ -n $output_override ]]; then
    out=$output_override
fi
mkdir -p "$out"
image=$root/out/verified/Image

"$llvm/clang" --version > "$out/clang-version.txt"
head -n 1 "$out/clang-version.txt"
release=$(python3 - "$root" "$src" "$out" "${modlist[@]}" <<'PY'
import hashlib
import json
from pathlib import Path
import runpy
import sys

root = Path(sys.argv[1])
source = Path(sys.argv[2])
output = Path(sys.argv[3])
lock = json.loads((root / 'sources.lock.json').read_text())['gki']
if (source / '.wayne-ack-commit').read_text().strip() != lock['source_commit']:
    raise SystemExit('ACK source pin differs')
if not (output / 'clang-version.txt').read_text().startswith(lock['clang']['version_prefix']):
    raise SystemExit('Clang version differs from the pinned build')
artifacts = lock['build_artifacts']
inputs = {root / 'out/verified/Image': lock['image_sha256'],
          root / 'out/verified/gki.config': lock['config_sha256']}
for name in ('vmlinux', 'vmlinux.symvers', 'System.map', 'abi_symbollist.raw'):
    inputs[root / 'cache' / name] = artifacts[name]['sha256']
for path, sha in inputs.items():
    with path.open('rb') as stream:
        if hashlib.file_digest(stream, 'sha256').hexdigest() != sha:
            raise SystemExit(f'Digest differs for {path}')
protected = runpy.run_path(str(source / 'modules.bzl'))['get_gki_protected_modules_list']('arm64')
requested = [module for path in map(Path, sys.argv[4:])
             for module in path.read_text().splitlines()]
protected_names = {Path(path).name for path in protected}
overlap = protected_names & {Path(path).name for path in requested}
if overlap:
    raise SystemExit(f'Use the signed GKI providers for: {", ".join(sorted(overlap))}')
(output / 'protected_module_names_list').write_text(''.join(path.removesuffix('.ko') + '\n' for path in protected))
print(lock['kernel_release'])
PY
)
ln -sfn "$root/cache/abi_symbollist.raw" "$out/abi_symbollist.raw"
export PATH="$llvm:$PATH"
export LC_ALL=C
args=(-C "$src" O="$out" ARCH=arm64 LLVM=1 KERNELRELEASE="$release"
      KBUILD_MIXED_TREE="$root/cache")
base=$root/out/verified/gki.config
"$src/scripts/kconfig/merge_config.sh" -m -O "$out" "$base" "${fragments[@]}"
make "${args[@]}" olddefconfig
python3 - "$base" "$out/.config" "${fragments[@]}" <<'PY'
from pathlib import Path
import sys

def config(path):
    return dict(line.split('=', 1) for line in Path(path).read_text().splitlines()
                if line.startswith('CONFIG_') and '=' in line)

base, actual = map(config, sys.argv[1:3])
requested = {}
for fragment in sys.argv[3:]:
    requested.update(config(fragment))
for name in ('CONFIG_MODULES', 'CONFIG_MODVERSIONS', 'CONFIG_CFI_CLANG',
             'CONFIG_ARM64_4K_PAGES', 'CONFIG_LTO_CLANG_THIN', 'CONFIG_MODULE_SIG_PROTECT',
             'CONFIG_ANDROID_BINDER_IPC', 'CONFIG_PREEMPT', 'CONFIG_SMP'):
    if base.get(name) != actual.get(name):
        raise SystemExit(f'ABI-related setting changed: {name}')
unresolved = {name: actual.get(name, 'n') for name, value in requested.items()
              if actual.get(name, 'n') != value}
for name, state in unresolved.items():
    print(f'BOARD_CONFIG_MISMATCH {name} requested {requested[name]}, resolved {state}', file=sys.stderr)
if unresolved:
    raise SystemExit(1)
PY
mapfile -t modules < <(cat -- "${modlist[@]}")
if $display; then
    # The vendor peer exports are used by the external MSM module. The official
    # Image, KMI allowlist and vmlinux symbols come from the mixed tree.
    args+=(CONFIG_TRIM_UNUSED_KSYMS=)
fi
targets=()
for module in "${modules[@]}"; do
    case "$module" in
        vendor-msm/*|vendor-input/*) ;;
        *) targets+=("$module") ;;
    esac
done
make "${args[@]}" -j"${JOBS:-12}" "${targets[@]}"
if $display || $input; then
    temporary=$(mktemp -d "$out/vendor-source.XXXXXX")
    trap 'rm -rf -- "$temporary"' EXIT
fi
if $display; then
    python3 "$root/tools/prepare-wayne-msm.py" "$src" "$temporary/vendor-msm"
    make "${args[@]}" M="$temporary/vendor-msm" -j"${JOBS:-12}" modules
    install -D -m 644 "$temporary/vendor-msm/msm.ko" "$out/vendor-msm/msm.ko"
fi
if $input; then
    mkdir "$temporary/vendor-input"
    cp -- "$root/vendor/wayne/input/Makefile" "$root/vendor/wayne/input/nt36xxx.c" "$temporary/vendor-input/"
    make "${args[@]}" M="$temporary/vendor-input" -j"${JOBS:-12}" modules
    install -D -m 644 "$temporary/vendor-input/nt36xxx.ko" "$out/vendor-input/nt36xxx.ko"
fi
printf 'GKI_IMAGE_SHA256 '
sha256sum "$image"
for module in "${modules[@]}"; do
    test -s "$out/$module"
done
printf 'VENDOR_MODULE_FILES %d\n' "${#modules[@]}"
