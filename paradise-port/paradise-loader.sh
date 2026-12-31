#!/system/bin/sh
#
# paradise-loader.sh
#
# Self-executing loader for paradise.ko (Linux 4.19.325-Darknight, ARM64).
# The module image is embedded below as base64, decoded into a tmpfs file,
# insmod'ed and deleted in the same run - it never stays on disk.
#
# Usage:  su -c "sh paradise-loader.sh"
#

MOD=/data/local/tmp/.p.ko

# ---- palette ----------------------------------------------------------
if [ -t 1 ] && [ "${TERM:-dumb}" != "dumb" ] && [ -z "${NO_COLOR:-}" ]; then
    ESC=$(printf '\033')
    R="${ESC}[0m"; B="${ESC}[1m"; DIM="${ESC}[2m"
    CY="${ESC}[38;5;51m"; BL="${ESC}[38;5;39m"; GR="${ESC}[38;5;46m"
    RD="${ESC}[38;5;196m"; YL="${ESC}[38;5;220m"; MG="${ESC}[38;5;201m"
    GY="${ESC}[38;5;244m"; WH="${ESC}[38;5;255m"
else
    R=''; B=''; DIM=''; CY=''; BL=''; GR=''; RD=''; YL=''; MG=''; GY=''; WH=''
fi

say()  { printf '%s%s%s\n' "$1" "$2" "$R"; }

# ---- banner -----------------------------------------------------------
printf '\n'
say "$CY" "  ┌──────────────────────────────────────┐"
say "$CY$B" "  │               P A R A D I S E        │"
say "$CY" "  │           内核驱动加载器 (ARM64)        │"
say "$CY" "  └──────────────────────────────────────┘"
printf '\n'
say "$MG$B" "  ┌──────────────────────────────────────┐"
say "$MG$B" "  │           O W N E R  /  C R E A T O R │"
say "$MG$B" "  └──────────────────────────────────────┘"
say "$MG$B" "        —͟͞Ꮇꫝ᥊   Ꭺʀꫝғ"
say "$MG$B" "            MAX ARAF"
printf '\n'

# ---- root -------------------------------------------------------------
if [ "$(id -u)" != "0" ]; then
    say "$RD$B" "  [-] Root required."
    say "$GY" "      Run:  su -c \"sh $0\""
    exit 1
fi

# ---- environment ------------------------------------------------------
KREL=$(uname -r)
printf '%s  %s[✓]%s %s%-16s%s %s%s%s\n' "$GR" "$GR" "$R" "$GY" "Kernel release" "$R" "$WH" "$KREL" "$R"
case "$KREL" in
    *Darknight*) ;;
    *) say "$YL" "  [!] Kernel release does not look like 4.19.325-Darknight - insmod may fail." ;;
esac

say "$YL" "  [!] No module image embedded in this file."
say "$GY" "      Run the 'Build paradise.ko' workflow and use its loader."
exit 1

printf '\n'
say "$BL" "  [+] Decoding module into tmpfs ..."

decode_payload() {
    if command -v base64 >/dev/null 2>&1; then
        tail -n +"$PAYLOAD_LINE" "$SELF" | base64 -d > "$1"
    elif command -v toybox >/dev/null 2>&1; then
        tail -n +"$PAYLOAD_LINE" "$SELF" | toybox base64 -d > "$1"
    elif command -v busybox >/dev/null 2>&1; then
        tail -n +"$PAYLOAD_LINE" "$SELF" | busybox base64 -d > "$1"
    else
        return 1
    fi
}

SELF="$0"
[ -r "$SELF" ] || { say "$RD" "  [-] Cannot read $0"; exit 1; }
PAYLOAD_LINE=$(awk -v m="__PARADISE_PAYLOAD_BELOW__" '$0 == m { print NR + 1; exit }' "$SELF")
[ -n "$PAYLOAD_LINE" ] || { say "$RD" "  [-] Payload marker missing."; exit 1; }

printf '  '
for step in . . .; do
    printf '%s%s%s' "$CY" "$step" "$R"
    sleep 0.05
done
decode_payload "$MOD" || {
    say "$RD" "  [-] No base64 decoder on this device."
    rm -f "$MOD"
    exit 1
}
printf '\n'
if [ ! -s "$MOD" ]; then
    say "$RD" "  [-] Module decode failed."
    rm -f "$MOD"
    exit 1
fi

printf '%s  %s[✓]%s %s%-16s%s %s%s%s\n' "$GR" "$GR" "$R" "$GY" "Decoded" "$R" "$WH" "$(wc -c < "$MOD")" "$R"

say "$BL" "  [+] Loading module ..."
insmod "$MOD"
rc=$?
rm -f "$MOD"

if [ $rc -ne 0 ]; then
    printf '\n'
    say "$RD$B" "  [-] insmod failed (error $rc) - module NOT loaded."
    say "$GY" "      Check: dmesg | tail -20"
    exit $rc
fi

printf '\n'
say "$GR$B" "  ┌──────────────────────────────────────┐"
say "$GR$B" "  │   [✓] PARADISE LOADED (STEALTH ON)   │"
say "$GR$B" "  └──────────────────────────────────────┘"
say "$GY" "      Module is hidden from /proc/modules and /sys/module."
printf '\n'
exit 0

__PARADISE_PAYLOAD_BELOW__
