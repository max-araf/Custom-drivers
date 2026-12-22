#!/system/bin/sh
#
# stealth_check_rtdev.sh - verify the 4.19.325-Darknight qspd_core build is
# loaded, invisible, and that /dev/<6-char> passes the integration header's
# driver_path() fingerprint.
#
# Run as root.  Read-only: it never writes to the driver node.
#
# "Invisible" for this build means, 300 ms after insmod returned:
#   - absent from /proc/modules
#   - absent from /sys/module
#   - its symbols absent from /proc/kallsyms (kallsyms walks the module list)
# which is what the deferred_work does.  The node itself stays, of course.

MODNAME="qspd_core"
PREFIX1="bcl_"
PREFIX2="qspd_"
SKIP_DEV="/dev/samlog"
ok=0
fail=0

pass() { echo "PASS  $1"; ok=$((ok + 1)); }
bad()  { echo "FAIL  $1"; fail=$((fail + 1)); }

node_ok() {
	f=$1
	[ -c "$f" ] || return 1
	u=$(stat -c %u "$f" 2>/dev/null) || return 1
	g=$(stat -c %g "$f" 2>/dev/null) || return 1
	s=$(stat -c %s "$f" 2>/dev/null) || return 1
	a=$(stat -c %X "$f" 2>/dev/null) || return 1
	c=$(stat -c %Z "$f" 2>/dev/null) || return 1
	m=$(stat -c %a "$f" 2>/dev/null) || return 1
	[ "$u" = 0 ] && [ "$g" = 0 ] && [ "$s" = 0 ] && [ "$a" = "$c" ] &&
		[ "$m" = 600 ]
}

find_node() {
	for f in /dev/*; do
		n=${f##*/}
		[ "$f" = "$SKIP_DEV" ] && continue
		[ ${#n} -eq 6 ] || continue
		case "$n" in
		*[!a-z0-9]*) continue ;;
		esac
		if node_ok "$f"; then
			echo "$f"
			return 0
		fi
	done
	return 1
}

echo "== qspd stealth check =="

# 0) the unlink is deferred by 300 ms; wait up to 2 s for it to settle
i=0
while [ $i -lt 20 ]; do
	if ! grep -q "^$MODNAME " /proc/modules 2>/dev/null &&
	   [ ! -e "/sys/module/$MODNAME" ]; then
		break
	fi
	i=$((i + 1))
	sleep 0.1
done
[ $i -gt 0 ] && echo "     (waited $((i * 100)) ms for the deferred unlink)"

# 1) /proc/modules
if grep -q "^$MODNAME " /proc/modules 2>/dev/null; then
	bad "/proc/modules still lists $MODNAME"
else
	pass "/proc/modules has no $MODNAME"
fi

# 2) /sys/module
if [ -e "/sys/module/$MODNAME" ]; then
	bad "/sys/module/$MODNAME still exists"
else
	pass "/sys/module/$MODNAME is gone"
fi

# 3) kallsyms (module symbols disappear with the module list entry)
if grep -qE " ($PREFIX1|$PREFIX2)" /proc/kallsyms 2>/dev/null; then
	bad "module symbols still visible in /proc/kallsyms"
else
	pass "no module symbols in /proc/kallsyms"
fi

# 4) kernel log: nothing from the load
if command -v dmesg >/dev/null 2>&1; then
	if dmesg 2>/dev/null | grep -qiE "$MODNAME|$PREFIX1"; then
		bad "dmesg mentions the module"
	else
		pass "dmesg clean"
	fi
fi

# 5) kptr_restrict
K=$(cat /proc/sys/kernel/kptr_restrict 2>/dev/null)
if [ "$K" = "2" ]; then
	pass "kptr_restrict = 2"
else
	bad "kptr_restrict = ${K:-?} (want 2)"
fi

# 5b) pstore: the previous build died here; make sure nothing new did
if [ -d /sys/fs/pstore ]; then
	HIT=""
	for p in /sys/fs/pstore/dmesg-ramoops-*; do
		[ -f "$p" ] || continue
		if grep -qE "die_kernel_fault|Unable to handle kernel paging request" "$p" 2>/dev/null; then
			HIT="$p"
		fi
	done
	if [ -n "$HIT" ]; then
		echo "NOTE  old crash log present in $HIT (may predate this load)"
	else
		pass "no kernel fault in pstore"
	fi
fi

# 6) node fingerprint
NODE=$(find_node)
if [ -z "$NODE" ]; then
	bad "no /dev node matching driver_path() (6 chars, 0600, root:root, size 0, atime == ctime)"
	echo
	echo "RESULT: $ok passed, $fail failed"
	exit 1
fi

NAME=${NODE##*/}
pass "node found: $NODE"

if [ "$NODE" = "$SKIP_DEV" ]; then
	bad "$SKIP_DEV selected - stock Samsung node, not ours"
else
	pass "$SKIP_DEV not selected"
fi

if [ -c "$SKIP_DEV" ]; then
	echo "INFO  $SKIP_DEV exists (stock node, atime pushed to 2020)"
fi

if [ ${#NAME} -eq 6 ]; then
	pass "name length 6 ($NAME)"
else
	bad "name length ${#NAME} (want 6)"
fi

case "$NAME" in
*[!a-z0-9]*) bad "name has non [a-z0-9] chars" ;;
*)           pass "name charset [a-z0-9]" ;;
esac

[ "$(stat -c %a "$NODE")" = 600 ] && pass "mode 0600" || bad "mode != 0600"
[ "$(stat -c %u "$NODE")" = 0 ]   && pass "uid 0"    || bad "uid != 0"
[ "$(stat -c %g "$NODE")" = 0 ]   && pass "gid 0"    || bad "gid != 0"
[ "$(stat -c %s "$NODE")" = 0 ]   && pass "size 0"   || bad "size != 0"

A=$(stat -c %X "$NODE"); C=$(stat -c %Z "$NODE")
[ "$A" = "$C" ] && pass "st_atime == st_ctime ($A)" || bad "atime($A) != ctime($C)"

YEAR=$(date -d "@$C" +%Y 2>/dev/null || date -r "$C" +%Y 2>/dev/null)
if [ -n "$YEAR" ] && [ "$YEAR" -gt 1980 ]; then
	pass "ctime year $YEAR"
else
	echo "NOTE  could not parse ctime year for $C"
fi

# 7) node is openable (0-byte read: does not touch atime)
if dd if="$NODE" of=/dev/null bs=1 count=0 2>/dev/null; then
	pass "node openable"
else
	bad "node not openable"
fi

echo
if [ $fail -eq 0 ]; then
	echo "RESULT: $ok passed, 0 failed (node $NODE)"
	exit 0
fi
echo "RESULT: $ok passed, $fail failed (node $NODE)"
exit 1
