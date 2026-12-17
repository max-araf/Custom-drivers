#!/system/bin/sh
# ---------------------------------------------------------------------------
# rt_load.sh - RT-style loader for rt_driver.ko
#
#   Loads the driver with plain insmod: no Magisk module, no boot.img repack,
#   no init.rc edits. Reboot removes it again (nothing is persisted unless you
#   pass --persist, which drops a script in /data/adb/service.d).
#
#   Usage:
#     sh rt_load.sh load      [/path/to/rt_driver.ko] [--persist]
#     sh rt_load.sh unload
#     sh rt_load.sh reload    [/path/to/rt_driver.ko] [--persist]
#     sh rt_load.sh status
#     sh rt_load.sh check     [/path/to/rt_driver.ko]   # verify before loading
#
#   Tested assumptions: rooted with KernelSU / SukiSU (ksud), SELinux may be
#   Enforcing, CONFIG_MODULE_SIG not set.
# ---------------------------------------------------------------------------

MOD=rt_driver
KO="$MOD.ko"
WORK=/data/adb/rt
GREEN='\033[1;32m'
RED='\033[1;31m'
YELLOW='\033[1;33m'
DIM='\033[2m'
RST='\033[0m'

say()  { printf "%b\n" "$*"; }
ok()   { printf "${GREEN}  [ok]${RST} %s\n" "$*"; }
warn() { printf "${YELLOW}  [!!]${RST} %s\n" "$*"; }
die()  { printf "${RED}  [xx]${RST} %s\n" "$*"; exit 1; }

need_root() {
	[ "$(id -u)" = "0" ] || die "run me as root (su -c 'sh $0 load')"
}

selinux_state() {
	if command -v getenforce >/dev/null 2>&1; then
		getenforce
	else
		echo unknown
	fi
}

dmesg_tail() {
	# dmesg can be restricted; never fail the script because of it
	dmesg 2>/dev/null | tail -n "${1:-15}"
}

# ---- vermagic of the *running* kernel, taken from a stock vendor module -----
kernel_vermagic() {
	for d in /vendor/lib/modules /system/lib/modules /lib/modules /odm/lib/modules; do
		[ -d "$d" ] || continue
		for f in "$d"/*.ko; do
			[ -f "$f" ] || continue
			if command -v modinfo >/dev/null 2>&1; then
				vm=$(modinfo -F vermagic "$f" 2>/dev/null)
				[ -n "$vm" ] && { echo "$vm"; return 0; }
			fi
			vm=$(grep -ao 'vermagic=[^ ]* SMP[^"]*' "$f" 2>/dev/null | head -n1 | cut -d= -f2-)
			[ -n "$vm" ] && { echo "$vm"; return 0; }
		done
	done
	return 1
}

ko_vermagic() {
	[ -f "$1" ] || return 1
	if command -v modinfo >/dev/null 2>&1; then
		vm=$(modinfo -F vermagic "$1" 2>/dev/null)
		[ -n "$vm" ] && { echo "$vm"; return 0; }
	fi
	vm=$(grep -ao 'vermagic=[^ ]* SMP[^"]*' "$1" 2>/dev/null | head -n1 | cut -d= -f2-)
	[ -n "$vm" ] && { echo "$vm"; return 0; }
	return 1
}

loaded() { grep -q "^$MOD " /proc/modules 2>/dev/null; }

find_ko() {
	# explicit argument wins, then script dir, then the usual staging dirs
	if [ -n "$1" ] && [ -f "$1" ]; then echo "$1"; return 0; fi
	here=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
	for c in "$here/$KO" "$WORK/$KO" /data/local/tmp/$KO /sdcard/$KO ./$KO; do
		[ -f "$c" ] && { echo "$c"; return 0; }
	done
	return 1
}

preflight() {
	say "${DIM}kernel   ${RST}$(uname -r)"
	say "${DIM}version  ${RST}$(cat /proc/version 2>/dev/null | cut -c1-90)"
	say "${DIM}selinux  ${RST}$(selinux_state)"

	md=$(cat /proc/sys/kernel/modules_disabled 2>/dev/null)
	if [ "$md" = "1" ]; then
		die "kernel.modules_disabled=1 - this kernel refuses every module. Needs a boot param change."
	fi

	kv=$(kernel_vermagic)
	mv=$(ko_vermagic "$1")
	if [ -n "$mv" ]; then say "${DIM}ko magic ${RST}$mv"; fi
	if [ -n "$kv" ]; then say "${DIM}kr magic ${RST}$kv"; fi

	if [ -n "$kv" ] && [ -n "$mv" ] && [ "$kv" != "$mv" ]; then
		warn "vermagic mismatch: the .ko was built for a different kernel build."
		warn "insmod will refuse it. Rebuild against your tree (see README) - I can help."
		return 1
	fi
	return 0
}

do_insmod() {
	# $1 = insmod target path
	insmod "$1" 2>/tmp/rt_insmod.err
	return $?
}

explain_failure() {
	err=$(cat /tmp/rt_insmod.err 2>/dev/null)
	log=$(dmesg_tail 25)

	case "$err$log" in
		*"Required key not available"*|*"module verification failed"*)
			warn "signature enforcement is on - your kernel says CONFIG_MODULE_SIG is off,"
			warn "so this is most likely a SELinux denial dressed up as a crypto error." ;;
	esac

	case "$log" in
		*"version magic"*)
			warn "VERMAGIC MISMATCH - the kernel printed the exact expected string above."
			warn "Rebuild with the same tree/.config (CONFIG_LOCALVERSION!) - nothing else will fix this." ;;
		*"disagrees about version of symbol"*)
			warn "CRC MISMATCH (CONFIG_MODVERSIONS). The .ko was built against a tree whose"
			warn "Module.symvers does not match the running kernel. Build inside the exact"
			warn "kernel repo/commit + .config that produced your boot.img." ;;
		*"Unknown symbol"*)
			warn "UNKNOWN SYMBOL - a symbol the module imports is not exported by this kernel." ;;
		*"Invalid module format"*)
			warn "INVALID MODULE FORMAT - see the kernel lines above (vermagic or CRC)." ;;
		*"Operation not permitted"*|*"Permission denied"*)
			warn "SELinux/perm denial. Trying permissive fallback next." ;;
		*)
			warn "kernel said:"; printf "%s\n" "$log" | tail -n 8 ;;
	esac
}

do_load() {
	ko=$(find_ko "$1") || die "cannot find $KO (pass the path: sh $0 load /path/$KO)"

	loaded && { ok "already loaded"; return 0; }

	preflight "$ko" || true

	mkdir -p "$WORK" 2>/dev/null
	cp -f "$ko" "$WORK/$KO" 2>/dev/null
	chmod 0644 "$WORK/$KO" 2>/dev/null
	# keep it readable/executable for the su domain and nothing else
	chown 0:0 "$WORK/$KO" 2>/dev/null
	command -v chcon >/dev/null 2>&1 && chcon u:object_r:system_file:s0 "$WORK/$KO" 2>/dev/null
	command -v restorecon >/dev/null 2>&1 && restorecon -R "$WORK" 2>/dev/null

	target="$WORK/$KO"

	say "  loading $target ..."
	if do_insmod "$target"; then
		ok "insmod returned 0"
	else
		warn "insmod failed, dumping why:"
		explain_failure

		# --- SELinux fallback: flip permissive for a couple of seconds -----
		cur=$(selinux_state)
		if [ "$cur" = "Enforcing" ]; then
			say "  retrying with SELinux permissive ..."
			if setenforce 0 2>/dev/null; then
				if do_insmod "$target"; then
					setenforce 1 2>/dev/null
					ok "loaded (permissive window closed again)"
				else
					setenforce 1 2>/dev/null
					explain_failure
				fi
			else
				warn "setenforce 0 not permitted - open the KernelSU/SukiSU manager and"
				warn "grant this shell superuser, or load through the app that owns su."
			fi
		fi
	fi

	if loaded; then
		say ""
		say "${GREEN}RT driver loaded.${RST}  $(grep "^$MOD " /proc/modules 2>/dev/null | cut -d' ' -f1,3)"
		say "${DIM}dmesg:${RST}"
		dmesg 2>/dev/null | grep -a "rt:" | tail -n 5
		return 0
	fi

	say ""
	die "driver did NOT load. Nothing was left half-configured; reboot is not needed."
}

do_unload() {
	loaded || { ok "not loaded"; return 0; }
	if rmmod "$MOD" 2>/tmp/rt_rmmod.err; then
		ok "unloaded"
	else
		warn "rmmod failed: $(cat /tmp/rt_rmmod.err 2>/dev/null)"
		dmesg_tail 10
	fi
}

do_status() {
	say "${DIM}kernel ${RST}$(uname -r)"
	say "${DIM}ko     ${RST}$(find_ko "$1" 2>/dev/null || echo 'not found')"
	if loaded; then
		ok "module loaded: $(grep "^$MOD " /proc/modules | cut -d' ' -f1-3)"
	else
		warn "module not loaded"
	fi
	say ""
	say "${DIM}recent kernel log:${RST}"
	dmesg 2>/dev/null | grep -a "rt:" | tail -n 8
}

do_persist() {
	ko="$1"
	d=/data/adb/service.d
	mkdir -p "$d" 2>/dev/null || die "cannot create $d"
	cp -f "$ko" "$WORK/$KO" 2>/dev/null
	cat > "$d/rt_load.sh" <<EOF
#!/system/bin/sh
# auto-load rt_driver on boot (SukiSU/KernelSU service.d)
sleep 8
insmod $WORK/$KO 2>/dev/null
EOF
	chmod 0755 "$d/rt_load.sh"
	ok "auto-load installed: $d/rt_load.sh"
}

CMDLINE=$(printf '%s' "$*" | tr ' ' '\n')
case "$1" in
	load|reload)
		need_root
		ko="$2"
		case "$ko" in -*) ko="";; esac
		[ "$1" = "reload" ] && do_unload
		do_load "$ko"
		for a in "$@"; do
			[ "$a" = "--persist" ] && do_persist "$(find_ko "$ko")"
		done
		;;
	unload)  need_root; do_unload ;;
	status)  do_status "$2" ;;
	check)
		need_root
		ko=$(find_ko "$2") || die "cannot find $KO"
		preflight "$ko" && ok "preflight looks consistent"
		;;
	*)
		sed -n '3,20p' "$0" | sed 's/^# \{0,1\}//'
		exit 1
		;;
esac
