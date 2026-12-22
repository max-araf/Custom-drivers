#!/system/bin/sh
#
# darknight_rtdev_4.19.325.sh
#
# Self-extracting, in-memory loader for the 4.19.325-Darknight build of
# qspd_core.ko.  The module image never touches persistent storage: it is
# unpacked into a tmpfs directory, insmod'ed, and deleted in the same run.
#
# Flow:
#   kptr_restrict=2 -> insmod img   (no module parameters: the module never
#   resolves or imports kallsyms_lookup_name, and it never writes to module
#   text/rodata/symtab, so CONFIG_STRICT_KERNEL_RWX=y cannot fault on load)
#
#   The module unlinks itself from /proc/modules and /sys/module/<name> from
#   a one-shot delayed_work 300 ms after insmod returned; we wait 0.5 s here
#   before touching anything else.
#
#   If ueventd does not materialise /dev/<6-char> within a second, the
#   loader reads the registered major from /proc/devices and makes the node
#   itself: char, 0600, root:root, st_atime == st_ctime.
#
#   /dev/samlog is a stock Samsung node that also matches the integration
#   header's driver_path() fingerprint; it is skipped here and its atime is
#   moved to 2020 so driver_path() itself never lands on it either.
#
# Run as root (KernelSU / SukiSU / Magisk shell, or `su -c sh <script>`).

set -u

if [ "$(id -u)" != "0" ]; then
	echo "root required" >&2
	exit 1
fi

SELF="$0"
[ -r "$SELF" ] || { echo "cannot read $SELF" >&2; exit 1; }

MARK="__PAYLOAD_BELOW__"
LINE=$(awk -v m="$MARK" '$0 == m { print NR + 1; exit }' "$SELF")
[ -n "$LINE" ] || { echo "payload missing" >&2; exit 1; }

SKIP_DEV="/dev/samlog"

decode() {
	# $1 = output file
	if command -v base64 >/dev/null 2>&1; then
		tail -n +"$LINE" "$SELF" | base64 -d > "$1"
	elif command -v toybox >/dev/null 2>&1; then
		tail -n +"$LINE" "$SELF" | toybox base64 -d > "$1"
	else
		return 1
	fi
}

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

# create $1 in /dev from the major registered in /proc/devices
make_node() {
	n=$1
	# never fabricate the stock Samsung node
	[ "$n" = "${SKIP_DEV##*/}" ] && return 1
	maj=$(awk -v n="$n" '$2 == n { print $1; exit }' /proc/devices 2>/dev/null)
	[ -n "$maj" ] || return 1

	d="/dev/$n"
	rm -f "$d" 2>/dev/null

	# -m at creation keeps atime == ctime (no chmod/chown afterwards)
	if ! mknod -m 600 "$d" c "$maj" 0 2>/dev/null; then
		rm -f "$d" 2>/dev/null
		mknod "$d" c "$maj" 0 2>/dev/null || return 1
		chmod 600 "$d" 2>/dev/null
		# chmod bumped ctime: restamp atime in the same second
		touch -a "$d" 2>/dev/null
	fi

	node_ok "$d" && return 0
	touch -a "$d" 2>/dev/null
	node_ok "$d"
}

TMPD=""
for cand in /dev /dev/shm /data/local/tmp; do
	[ -d "$cand" ] || continue
	d="$cand/.rt$$"
	if mkdir -p "$d" 2>/dev/null; then
		TMPD="$d"
		break
	fi
done
[ -n "$TMPD" ] || { echo "no writable tmpfs" >&2; exit 1; }

KO="$TMPD/img"
cleanup() {
	rm -f "$KO" 2>/dev/null
	rmdir "$TMPD" 2>/dev/null
}
trap cleanup EXIT INT TERM HUP

decode "$KO" || { echo "unpack failed" >&2; exit 1; }
chmod 600 "$KO"
[ -s "$KO" ] || { echo "empty image" >&2; exit 1; }

# mute the console for the load itself, restore it right after
OLDLOG=$(cat /proc/sys/kernel/printk 2>/dev/null)
( echo "1 4 1 7" > /proc/sys/kernel/printk ) 2>/dev/null

# addresses stay out of userspace reach; the module itself never touches
# kptr_restrict (it has no kallsyms resolver and no module parameters).
( echo 2 > /proc/sys/kernel/kptr_restrict ) 2>/dev/null

insmod "$KO" 2>/dev/null
rc=$?

# 300 ms deferred_work handles the unlink; give it 0.5 s to settle before
# we tear the image down and inspect the result.
sleep 0.5

cleanup

( echo 2 > /proc/sys/kernel/kptr_restrict ) 2>/dev/null
dmesg -c >/dev/null 2>&1
[ -n "$OLDLOG" ] && ( echo "$OLDLOG" > /proc/sys/kernel/printk ) 2>/dev/null

# the stock Samsung node that mimics our fingerprint: keep driver_path() off it
[ -e "$SKIP_DEV" ] && { touch -a -t 202001010000 "$SKIP_DEV" 2>/dev/null || true; }

# ueventd gets one second, then we build the node ourselves
NODE=""
i=0
while [ $i -lt 10 ]; do
	if NODE=$(find_node); then
		break
	fi
	NODE=""
	i=$((i + 1))
	sleep 0.1
done

if [ -z "$NODE" ]; then
	# candidates: 6-char class names first (the module registers its device
	# under that name), then any 6-char entry in /proc/devices
	CAND=""
	for c in /sys/class/*; do
		n=${c##*/}
		[ ${#n} -eq 6 ] || continue
		case "$n" in
		*[!a-z0-9]*) continue ;;
		esac
		[ -e "/dev/$n" ] && continue
		CAND="$CAND $n"
	done
	for n in $(awk '$2 ~ /^[a-z0-9][a-z0-9][a-z0-9][a-z0-9][a-z0-9][a-z0-9]$/ { print $2 }' /proc/devices 2>/dev/null); do
		case " $CAND " in
		*" $n "*) continue ;;
		esac
		CAND="$CAND $n"
	done

	for n in $CAND; do
		if make_node "$n"; then
			NODE="/dev/$n"
			break
		fi
	done
fi

if [ -z "$NODE" ]; then
	if [ "$rc" -ne 0 ]; then
		echo "load failed (rc=$rc)" >&2
	else
		echo "loaded (node not found)" >&2
	fi
	exit 1
fi

GRE=$(printf '\033[1;32m')
RST=$(printf '\033[0m')

n=0
while [ $n -lt 14 ]; do
	printf '%s\n' "${GRE}[Rt Drivers loaded successfully,TG @max_araf_2010]${RST}"
	n=$((n + 1))
done
printf '%s\n' "[+] active node: $NODE"

exit 0
__PAYLOAD_BELOW__
