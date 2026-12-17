#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# build.sh - local build helper (Linux/WSL).  The GitHub Actions workflow does
# the same thing on a runner; use whichever you have.
#
#   KDIR=/path/to/kernel ./tools/build.sh
#
# KDIR must be the kernel tree your boot.img was built from, already configured
# (.config present) and with a matching Module.symvers.  If you point it at a
# random tree you get a module that vermagic/CRC rejects - that is not a bug in
# the driver.
# ---------------------------------------------------------------------------
set -euo pipefail

HERE="$(cd "$(dirname "$0")/.." && pwd)"
KDIR="${KDIR:-}"

if [ -z "$KDIR" ] || [ ! -f "$KDIR/Makefile" ]; then
	echo "usage: KDIR=/path/to/kernel $0" >&2
	exit 1
fi

if [ ! -f "$KDIR/Module.symvers" ] && [ ! -f "$KDIR/out/Module.symvers" ]; then
	echo "warning: no Module.symvers in $KDIR - CONFIG_MODVERSIONS will reject the .ko." >&2
	echo "         build vmlinux there first (make vmlinux) or drop in the one from your CI." >&2
fi

echo "== building against $KDIR =="
make -C "$KDIR" ARCH=arm64 M="$HERE/driver" modules \
	CC="${CC:-clang}" LD="${LD:-ld.lld}" AR="${AR:-llvm-ar}" NM="${NM:-llvm-nm}" \
	OBJCOPY="${OBJCOPY:-llvm-objcopy}" OBJDUMP="${OBJDUMP:-llvm-objdump}" \
	STRIP="${STRIP:-llvm-strip}" \
	CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}" \
	CLANG_TRIPLE="${CLANG_TRIPLE:-aarch64-linux-gnu-}" \
	KCFLAGS="-Wno-error"

KO="$HERE/driver/rt_driver.ko"
echo
echo "== result =="
ls -l "$KO"
command -v modinfo >/dev/null && {
	echo "vermagic: $(modinfo -F vermagic "$KO")"
	echo "license : $(modinfo -F license "$KO")"
	modprobe --dump-modversions "$KO" | grep -w module_layout || true
}
echo
echo "Compare that vermagic with the device:"
echo "  uname -r ; cat /proc/version"
echo "and copy $KO next to tools/rt_load.sh, then on the phone:"
echo "  su -c 'sh rt_load.sh load'"
