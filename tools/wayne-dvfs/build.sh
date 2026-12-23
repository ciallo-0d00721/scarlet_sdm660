#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
cd "$(dirname "$0")"
: "${WAYNE_GKI_OUT:?Set exact mixed GKI build output}"
: "${WAYNE_GKI_CACHE:?Set directory with vmlinux.symvers and abi_symbollist.raw}"
: "${WAYNE_CLANG:?Set clang-r536225 bin directory}"
export PATH="$WAYNE_CLANG:$PATH"
release=$(cat "$WAYNE_GKI_OUT/include/config/kernel.release")
test "$release" = 6.12.92-android16-6-gf4cf7d51e6be-ab16826813-4k
make -C "$(readlink -f "$WAYNE_GKI_OUT/source")" O="$WAYNE_GKI_OUT" ARCH=arm64 LLVM=1 KBUILD_MIXED_TREE="$WAYNE_GKI_CACHE" M="$PWD/driver" -j4 modules
python3 verify-kmi.py "$WAYNE_GKI_CACHE" "$WAYNE_GKI_OUT"
mkdir -p driver/shim/linux
for h in mutex io of_address cpu; do : >"driver/shim/linux/$h.h"; done
printf '#include_next <linux/errno.h>\n' >driver/shim/linux/errno.h
gcc -Wall -Wextra -Werror -fsanitize=undefined,bounds -Idriver/shim driver/guard-test.c -o driver/guard-test
driver/guard-test
gcc -Wall -Wextra -Werror -Wno-misleading-indentation -O2 -fsanitize=undefined,bounds test/accept.c -o test/accept-host
(cd test; python3 fixture.py)
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Werror -Wno-misleading-indentation -s test/accept.c -o test/accept
python3 test/analyze.py evidence/physical-6.12.txt
