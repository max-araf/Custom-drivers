#!/usr/bin/env python3
"""Generate paradise-loader.sh.

The loader carries the compiled paradise.ko inside itself (base64) and
insmods it from a throw-away file that is removed in the same run.

Usage:
    gen_loader.py <paradise.ko> <out paradise-loader.sh>
    gen_loader.py --template <out paradise-loader.sh>   # no module, UI only

The generated script keeps the original layout (banner, status lines,
inline payload) and adds an ANSI colour theme.
"""
import base64
import os
import sys

PAYLOAD_MARKER = "__PARADISE_PAYLOAD_BELOW__"
DEFAULT_VERMAGIC_SUFFIX = "4.19.325-Darknight"

CREATOR = "—͟͞Ꮇꫝ᥊   Ꭺʀꫝғ"
CREATOR_ALT = "MAX ARAF"


def sh_dq(s):
    """Safely embed text inside a double-quoted shell string."""
    return (s.replace("\\", "\\\\")
             .replace('"', '\\"')
             .replace("$", "\\$")
             .replace("`", "\\`"))


def build_header(ko_size, vermagic, has_payload):
    kmi = vermagic.split(" ")[0] if vermagic else DEFAULT_VERMAGIC_SUFFIX
    L = []
    a = L.append

    a("#!/system/bin/sh")
    a("#")
    a("# paradise-loader.sh")
    a("#")
    a("# Self-executing loader for paradise.ko (Linux 4.19.325-Darknight, ARM64).")
    a("# The module image is embedded below as base64, decoded into a tmpfs file,")
    a("# insmod'ed and deleted in the same run - it never stays on disk.")
    a("#")
    a("# Usage:  su -c \"sh paradise-loader.sh\"")
    a("#")
    a("")
    a("MOD=/data/local/tmp/.p.ko")
    a("")
    a("# ---- palette ----------------------------------------------------------")
    a("if [ -t 1 ] && [ \"${TERM:-dumb}\" != \"dumb\" ] && [ -z \"${NO_COLOR:-}\" ]; then")
    a("    ESC=$(printf '\\033')")
    a("    R=\"${ESC}[0m\"; B=\"${ESC}[1m\"; DIM=\"${ESC}[2m\"")
    a("    CY=\"${ESC}[38;5;51m\"; BL=\"${ESC}[38;5;39m\"; GR=\"${ESC}[38;5;46m\"")
    a("    RD=\"${ESC}[38;5;196m\"; YL=\"${ESC}[38;5;220m\"; MG=\"${ESC}[38;5;201m\"")
    a("    GY=\"${ESC}[38;5;244m\"; WH=\"${ESC}[38;5;255m\"")
    a("else")
    a("    R=''; B=''; DIM=''; CY=''; BL=''; GR=''; RD=''; YL=''; MG=''; GY=''; WH=''")
    a("fi")
    a("")
    a("say()  { printf '%s%s%s\\n' \"$1\" \"$2\" \"$R\"; }")
    a("")
    a("# ---- banner -----------------------------------------------------------")
    a("printf '\\n'")
    a("say \"$CY\" \"  ┌──────────────────────────────────────┐\"")
    a("say \"$CY$B\" \"  │               P A R A D I S E        │\"")
    a("say \"$CY\" \"  │           内核驱动加载器 (ARM64)        │\"")
    a("say \"$CY\" \"  └──────────────────────────────────────┘\"")
    a("printf '\\n'")
    a("say \"$MG$B\" \"  ┌──────────────────────────────────────┐\"")
    a("say \"$MG$B\" \"  │           O W N E R  /  C R E A T O R │\"")
    a("say \"$MG$B\" \"  └──────────────────────────────────────┘\"")
    a("say \"$MG$B\" \"        " + sh_dq(CREATOR) + "\"")
    a("say \"$MG$B\" \"            " + sh_dq(CREATOR_ALT) + "\"")
    a("printf '\\n'")
    a("")
    a("# ---- root -------------------------------------------------------------")
    a("if [ \"$(id -u)\" != \"0\" ]; then")
    a("    say \"$RD$B\" \"  [-] Root required.\"")
    a("    say \"$GY\" \"      Run:  su -c \\\"sh $0\\\"\"")
    a("    exit 1")
    a("fi")
    a("")
    a("# ---- environment ------------------------------------------------------")
    a("KREL=$(uname -r)")
    a("printf '%s  %s[✓]%s %s%-16s%s %s%s%s\\n' \"$GR\" \"$GR\" \"$R\" \"$GY\" \"Kernel release\" \"$R\" \"$WH\" \"$KREL\" \"$R\"")
    a("case \"$KREL\" in")
    a("    *Darknight*) ;;")
    a("    *) say \"$YL\" \"  [!] Kernel release does not look like 4.19.325-Darknight - insmod may fail.\" ;;")
    a("esac")
    a("")
    if has_payload:
        a("printf '%s  %s[✓]%s %s%-16s%s %s%s%s\\n' \"$GR\" \"$GR\" \"$R\" \"$GY\" \"Embedded KMI\" \"$R\" \"$WH\" \"" + kmi + "\" \"$R\"")
        a("printf '%s  %s[✓]%s %s%-16s%s %s%8d bytes%s\\n' \"$GR\" \"$GR\" \"$R\" \"$GY\" \"Module image\" \"$R\" \"$WH\" " + str(ko_size) + " \"$R\"")
    else:
        a("say \"$YL\" \"  [!] No module image embedded in this file.\"")
        a("say \"$GY\" \"      Run the 'Build paradise.ko' workflow and use its loader.\"")
        a("exit 1")
    a("")
    a("printf '\\n'")
    a("say \"$BL\" \"  [+] Decoding module into tmpfs ...\"")
    a("")

    a("decode_payload() {")
    a("    if command -v base64 >/dev/null 2>&1; then")
    a("        tail -n +\"$PAYLOAD_LINE\" \"$SELF\" | base64 -d > \"$1\"")
    a("    elif command -v toybox >/dev/null 2>&1; then")
    a("        tail -n +\"$PAYLOAD_LINE\" \"$SELF\" | toybox base64 -d > \"$1\"")
    a("    elif command -v busybox >/dev/null 2>&1; then")
    a("        tail -n +\"$PAYLOAD_LINE\" \"$SELF\" | busybox base64 -d > \"$1\"")
    a("    else")
    a("        return 1")
    a("    fi")
    a("}")
    a("")
    a("SELF=\"$0\"")
    a("[ -r \"$SELF\" ] || { say \"$RD\" \"  [-] Cannot read $0\"; exit 1; }")
    a("PAYLOAD_LINE=$(awk -v m=\"" + PAYLOAD_MARKER + "\" '$0 == m { print NR + 1; exit }' \"$SELF\")")
    a("[ -n \"$PAYLOAD_LINE\" ] || { say \"$RD\" \"  [-] Payload marker missing.\"; exit 1; }")
    a("")
    a("printf '  '")
    a("for step in . . .; do")
    a("    printf '%s%s%s' \"$CY\" \"$step\" \"$R\"")
    a("    sleep 0.05")
    a("done")
    a("decode_payload \"$MOD\" || {")
    a("    say \"$RD\" \"  [-] No base64 decoder on this device.\"")
    a("    rm -f \"$MOD\"")
    a("    exit 1")
    a("}")
    a("printf '\\n'")
    a("if [ ! -s \"$MOD\" ]; then")
    a("    say \"$RD\" \"  [-] Module decode failed.\"")
    a("    rm -f \"$MOD\"")
    a("    exit 1")
    a("fi")
    a("")
    a("printf '%s  %s[✓]%s %s%-16s%s %s%s%s\\n' \"$GR\" \"$GR\" \"$R\" \"$GY\" \"Decoded\" \"$R\" \"$WH\" \"$(wc -c < \"$MOD\")\" \"$R\"")
    a("")
    a("say \"$BL\" \"  [+] Loading module ...\"")
    a("insmod \"$MOD\"")
    a("rc=$?")
    a("if [ -f \"$MOD\" ]; then")
    a("    dd if=/dev/zero of=\"$MOD\" bs=4096 count=16 conv=notrunc >/dev/null 2>&1 || true")
    a("    rm -f \"$MOD\"")
    a("fi")
    a("")
    a("if [ $rc -ne 0 ]; then")
    a("    printf '\\n'")
    a("    say \"$RD$B\" \"  [-] insmod failed (error $rc) - module NOT loaded.\"")
    a("    say \"$GY\" \"      Check: dmesg | tail -20\"")
    a("    exit $rc")
    a("fi")
    a("")
    a("# ---- trace cleaner & stealth hardening --------------------------------")
    a("say \"$BL\" \"  [+] Cleaning traces ...\"")
    a("rm -f /data/local/tmp/.p.ko /data/local/tmp/paradise*.ko 2>/dev/null || true")
    a("dmesg -c >/dev/null 2>&1 || dmesg -C >/dev/null 2>&1 || true")
    a("if command -v logcat >/dev/null 2>&1; then")
    a("    logcat -b all -c >/dev/null 2>&1 || logcat -c >/dev/null 2>&1 || true")
    a("fi")
    a("for td in /sys/kernel/tracing /sys/kernel/debug/tracing; do")
    a("    if [ -d \"$td\" ]; then")
    a("        echo 0 > \"$td/tracing_on\" 2>/dev/null || true")
    a("        : > \"$td/trace\" 2>/dev/null || true")
    a("        : > \"$td/set_event_pid\" 2>/dev/null || true")
    a("    fi")
    a("done")
    a("echo 1 > /proc/sys/kernel/dmesg_restrict 2>/dev/null || true")
    a("echo 2 > /proc/sys/kernel/kptr_restrict 2>/dev/null || true")
    a("sync >/dev/null 2>&1 || true")
    a("echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true")
    a("printf '%s  %s[✓]%s %s%-16s%s %s%s%s\\n' \"$GR\" \"$GR\" \"$R\" \"$GY\" \"Trace cleaner\" \"$R\" \"$WH\" \"dmesg / logcat / ftrace / cache wiped\" \"$R\"")
    a("")
    a("printf '\\n'")
    a("say \"$GR$B\" \"  ┌──────────────────────────────────────┐\"")
    a("say \"$GR$B\" \"  │   [✓] PARADISE LOADED (STEALTH ON)   │\"")
    a("say \"$GR$B\" \"  └──────────────────────────────────────┘\"")
    a("say \"$GY\" \"      Hidden from /proc/modules & /sys/module | Traces cleaned.\"")
    a("printf '\\n'")
    a("exit 0")
    a("")
    a(PAYLOAD_MARKER)
    return L


def write_loader(out_path, ko_bytes, vermagic):
    has_payload = bool(ko_bytes)
    ko_size = len(ko_bytes) if ko_bytes else 0
    lines = build_header(ko_size, vermagic, has_payload)
    body = "\n".join(lines) + "\n"
    if has_payload:
        b64 = base64.b64encode(ko_bytes).decode()
        body += "\n".join(b64[i:i + 76] for i in range(0, len(b64), 76)) + "\n"
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(body)
    os.chmod(out_path, 0o755)


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == "--template":
        write_loader(sys.argv[2], b"", "")
        print("wrote template %s" % sys.argv[2])
        return 0
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ko_path, out_path = sys.argv[1], sys.argv[2]
    with open(ko_path, "rb") as f:
        data = f.read()
    if not data:
        print("empty ko")
        return 2
    m = re_search_vermagic(data)
    vermagic = m or (DEFAULT_VERMAGIC_SUFFIX +
                     " SMP preempt mod_unload modversions aarch64")
    write_loader(out_path, data, vermagic)
    print("wrote %s (%d bytes, embedded ko %d bytes)" %
          (out_path, os.path.getsize(out_path), len(data)))
    return 0


def re_search_vermagic(data):
    import re
    m = re.search(rb"vermagic=([^\x00]+)", data)
    return m.group(1).decode("ascii", "replace") if m else None


if __name__ == "__main__":
    sys.exit(main())
