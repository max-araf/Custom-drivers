#!/bin/sh
#
# build_rtdev_4.19.325.sh - build qspd_core.ko against your 4.19.325-Darknight tree
#
# Reproduces the exact pipeline:
#   1. drop your device config (darknight.config) into the build root
#   2. make olddefconfig        -> struct offsets match the running kernel
#   3. make modules_prepare     -> generated headers / asm-offsets
#   4. make M=... modules       -> qspd_core.ko
#   5. strip --strip-debug      -> small, no DWARF, .symtab kept (needed to load)
#   6. make_loader.sh           -> self-extracting darknight_rtdev_4.19.325.sh
#
# usage:
#   KDIR=/path/to/linux-4.19.325 CONFIG=/path/darknight.config \
#   CROSS_COMPILE=aarch64-linux-gnu- ./build_rtdev_4.19.325.sh
#
# env:
#   KDIR            kernel source dir (required)
#   KOUT            build output dir for O= (optional; in-tree if unset)
#   CONFIG          device config, e.g. /proc/config.gz unpacked (optional)
#   CROSS_COMPILE   toolchain prefix (default aarch64-linux-gnu-)
#   ARCH            default arm64
#   OUT             where the .ko is copied (default: script dir)
#
set -e

HERE=$(cd "$(dirname "$0")" && pwd)
ARCH=${ARCH:-arm64}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
OUT=${OUT:-$HERE}
KOUT=${KOUT:-}

[ -n "${KDIR:-}" ] || { echo "set KDIR to your kernel tree" >&2; exit 1; }
[ -f "$KDIR/Makefile" ] || { echo "$KDIR is not a kernel tree" >&2; exit 1; }

MK="make -C $KDIR ARCH=$ARCH CROSS_COMPILE=$CROSS_COMPILE"
[ -n "$KOUT" ] && MK="$MK O=$KOUT"
if [ -n "$KOUT" ]; then
	CFGDIR=$KOUT
else
	CFGDIR=$KDIR
fi

# 1) device config -> build root
if [ -n "${CONFIG:-}" ]; then
	[ -f "$CONFIG" ] || { echo "no such CONFIG: $CONFIG" >&2; exit 1; }
	case "$CONFIG" in
	*.gz) gzip -dc "$CONFIG" > "$CFGDIR/.config" ;;
	*)    cp -f "$CONFIG" "$CFGDIR/.config" ;;
	esac
	echo "config: $CONFIG -> $CFGDIR/.config"
fi

# 2) resolve it (olddefconfig keeps every symbol this tree knows about and
#    fills the rest with defaults; Samsung-only symbols it does not have are
#    dropped, which does not move struct task_struct/mm_struct/module)
if [ -f "$CFGDIR/.config" ]; then
	$MK olddefconfig >/dev/null
fi

# 3) headers
if [ ! -f "$CFGDIR/include/generated/autoconf.h" ] || [ -n "${CONFIG:-}" ]; then
	echo "preparing headers ..."
	$MK modules_prepare
fi

# 4) module
if [ -f "$CFGDIR/Module.symvers" ] && [ -s "$CFGDIR/Module.symvers" ]; then
	echo "using $CFGDIR/Module.symvers (exact symbol CRCs)"
else
	echo "NOTE: no Module.symvers - kernel prints 'no symbol version' warnings" >&2
	echo "      and still loads the module.  Struct offsets come from .config." >&2
fi

$MK M="$HERE" modules
cp -f "$HERE/qspd_core.ko" "$OUT/qspd_core.ko"

# 5) strip DWARF, keep .symtab (module loader needs it)
STRIP=${CROSS_COMPILE}strip
if command -v "$STRIP" >/dev/null 2>&1; then
	"$STRIP" --strip-debug "$OUT/qspd_core.ko"
fi

size=$(wc -c < "$OUT/qspd_core.ko")
echo "built $OUT/qspd_core.ko ($size bytes)"

# 6) repack the loader
"$HERE/make_loader.sh" "$OUT/qspd_core.ko"
