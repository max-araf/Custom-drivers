#!/system/bin/sh
# ---------------------------------------------------------------------------
# dump_config.sh - run this ON THE PHONE (as root) before triggering the
# GitHub Actions build.  It prints exactly the two values the workflow wants:
#
#   * base64 of your kernel .config   -> input: config_b64
#   * the vermagic your kernel expects -> input: expected_vermagic
#
#   usage: su -c 'sh dump_config.sh'
# ---------------------------------------------------------------------------

echo "== kernel =="
uname -r
cat /proc/version | cut -c1-120
echo

echo "== expected vermagic (from a stock vendor module) =="
VM=""
for d in /vendor/lib/modules /system/lib/modules /lib/modules /odm/lib/modules; do
	[ -d "$d" ] || continue
	for f in "$d"/*.ko; do
		[ -f "$f" ] || continue
		if command -v modinfo >/dev/null 2>&1; then
			VM=$(modinfo -F vermagic "$f" 2>/dev/null)
		fi
		[ -n "$VM" ] || VM=$(grep -ao 'vermagic=[^ ]* SMP[^"]*' "$f" 2>/dev/null | head -n1 | cut -d= -f2-)
		[ -n "$VM" ] && break 2
	done
done

if [ -n "$VM" ]; then
	echo "expected_vermagic: $VM"
else
	echo "could not read a vendor module. Falling back to uname -r (may be spoofed!):"
	echo "expected_vermagic: $(uname -r) SMP preempt mod_unload modversions aarch64"
fi
echo

echo "== config_b64 (paste into the workflow input) =="
if [ -f /proc/config.gz ]; then
	zcat /proc/config.gz | base64 -w0
	echo
else
	echo "no /proc/config.gz - your kernel has CONFIG_IKCONFIG_PROC off."
	echo "use the defconfig from the kernel repo instead, or dump the config from boot.img"
	echo "with extract-ikconfig (scripts/extract-ikconfig in the kernel tree)."
fi
