#!/usr/bin/env python3
"""Verify paradise.ko against the device Module.symvers and expected vermagic."""
import subprocess
import sys
import os
import re
import struct

EXPECTED_VERMAGIC = "4.19.325-Darknight SMP preempt mod_unload modversions aarch64"
EXPECTED_ABI = {
    "p_bp_record": 848, "p_bp_point": 24, "p_bp_config": 408,
    "p_bp_set_req": 408, "p_bp_records_req": 24, "p_bp_set_record_req": 864,
    "p_ptebp_coord_sample": 48, "p_ipi_regs": 280, "p_ipi_fp_regs": 824,
    "p_ipi_stats": 72, "p_udp_packet": 2088, "p_udp_bind_req": 48,
    "p_udp_read_req": 64, "p_read_req": 32, "p_write_req": 32,
    "p_batch_req": 32, "p_pid_req": 260, "p_module_req": 288,
    "p_touch_event_req": 24, "p_ipi_read_regs_req": 288,
    "p_ipi_read_fp_req": 832, "p_ipi_write_req": 40,
    "p_ipi_write_qreg_req": 32, "p_gyro_pulse_req": 56
}

IOCTL_EXPECTED = [
    (0xc0285709, "read"), (0xc120570a, "module_bounds"), (0xc104570b, "get_pid"),
    (0xc028570c, "write"), (0xc008570d, "is_alive"), (0xc020570e, "read_batch"),
    (0xc0185713, "list_processes"), (0xc0105715, "gyro_update"),
    (0xc0385716, "gyro_pulse"), (0x8008571e, "touch_init2"),
    (0x4018571f, "touch_event"), (0xc0105722, "touch_init3"),
    (0xc1985728, "hwbp_set"), (0xc0045729, "hwbp_remove"),
    (0xc198572a, "hwbp_get_config"), (0xc018572b, "hwbp_get_records"),
    (0xc360572c, "hwbp_set_record"), (0xc004572d, "hwbp_clear_records"),
    (0xc1985746, "ptebp_set"), (0xc0045747, "ptebp_remove"),
    (0xc1985748, "ptebp_get_config"), (0xc0185749, "ptebp_get_records"),
    (0xc360574a, "ptebp_set_record"), (0xc004574b, "ptebp_clear_records"),
    (0xc020574c, "ptebp_get_coords"),
    (0xc1985750, "clonebp_set"), (0xc0045751, "clonebp_remove"),
    (0xc1985752, "clonebp_get_config"), (0xc0185753, "clonebp_get_records"),
    (0xc3605754, "clonebp_set_record"), (0xc0045755, "clonebp_clear_records"),
    (0xc0105738, "get_elf0"), (0xc0105739, "get_tpidr"),
    (0xc020573a, "get_pacga"), (0xc020573b, "get_pacia"),
    (0xc008573c, "bind_pacga"),
    (0x4010575a, "udp_init"), (0x0000575c, "udp_stop"),
    (0xc030575d, "udp_bind_fd"), (0xc040575e, "udp_read"),
    (0xc1204901, "ipi_read_regs"), (0xc0284902, "ipi_write"),
    (0x40104903, "ipi_sample_start"), (0x00004904, "ipi_sample_stop"),
    (0xc0184905, "ipi_sample_fetch"), (0xc3404906, "ipi_read_fp_regs"),
    (0x80484907, "ipi_sample_stats"), (0xc0204908, "ipi_write_qreg"),
]

def run(cmd):
    try:
        return subprocess.check_output(cmd, stderr=subprocess.STDOUT, text=True)
    except Exception as e:
        return (getattr(e, "output", "") or "") + str(e)

def main(ko_path, symvers_path):
    ok = True
    print("=== modinfo ===")
    print(run(["modinfo", ko_path]) if os.path.exists("/sbin/modinfo") or True else "")
    vm = run(["sh", "-c", f"strings -a '{ko_path}' | grep -m1 '^vermagic='"])
    vm = vm.strip().split("=", 1)[-1] if vm else ""
    print(f"vermagic found: {vm!r}")
    print("vermagic expected: %r" % EXPECTED_VERMAGIC)
    if vm != EXPECTED_VERMAGIC:
        print("VERMAGIC MISMATCH")
        ok = False

    symvers = set()
    with open(symvers_path, "r", errors="ignore") as f:
        for line in f:
            parts = line.strip().split("\t")
            if len(parts) >= 2:
                symvers.add(parts[1])
    print(f"Module.symvers entries: {len(symvers)}")

    undef = run(["sh", "-c", f"llvm-nm -u '{ko_path}' 2>/dev/null || nm -u '{ko_path}'"])
    undef_syms = []
    for line in undef.splitlines():
        m = re.search(r"\bU\s+(\S+)$", line.strip())
        if not m:
            m = re.match(r"\s*U\s+(\S+)", line)
        if m:
            undef_syms.append(m.group(1))
    missing = sorted(s for s in undef_syms if s not in symvers)
    print(f"undefined symbols: {len(undef_syms)}")
    print(f"undefined not in Module.symvers ({len(missing)}): {', '.join(missing)}")
    if missing:
        ok = False

    # __versions CRC check
    vers = run(["llvm-readelf", "-x", "__versions", ko_path])
    if "section" not in vers.lower() and "cannot" in vers.lower():
        vers = run(["readelf", "-x", "__versions", ko_path])
    crc_ok = crc_bad = 0
    symvers_crc = {}
    with open(symvers_path, "r", errors="ignore") as f:
        for line in f:
            p = line.strip().split("\t")
            if len(p) >= 2:
                try:
                    symvers_crc[p[1]] = int(p[0], 16)
                except ValueError:
                    pass
    # parse hex dump (off by 16 bytes)
    hexbytes = bytearray()
    for line in vers.splitlines():
        m = re.match(r"\s*0x[0-9a-fA-F]+\s+((?:[0-9a-fA-F]{8}\s+){1,4})", line)
        if m:
            for w in m.group(1).split():
                hexbytes += bytes.fromhex(w)[::-1]  # 4-byte words shown little-endian
    # each record: u64 crc + char name[56] (readelf prints 4-byte words LE)
    for i in range(0, len(hexbytes) - 64 + 1, 64):
        crc = struct.unpack_from("<Q", hexbytes, i)[0]
        name = bytes(hexbytes[i + 8:i + 64]).split(b"\0", 1)[0].decode("ascii", "ignore")
        if crc == 0 and not name:
            continue
        exp = symvers_crc.get(name)
        if exp is None:
            print(f"  __versions entry not in symvers: {name}")
            continue
        if exp == crc:
            crc_ok += 1
        else:
            crc_bad += 1
            print(f"  CRC mismatch {name}: module=0x{crc:08x} symvers=0x{exp:08x}")
    print(f"__versions CRC ok={crc_ok} bad={crc_bad}")
    if crc_bad:
        ok = False

    print("=== ABI (static asserts compiled into module) ===")
    for k, v in EXPECTED_ABI.items():
        print(f"  {k}: {v} bytes")

    print("=== ioctl table ===")
    for c, n in IOCTL_EXPECTED:
        print(f"  0x{c:08x}  {n}")

    print(f"RESULT: {'OK' if ok else 'FAIL'}")
    return 0 if ok else 1

if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        print("usage: verify_module.py <paradise.ko> <Module.symvers>")
        sys.exit(2)
    sys.exit(main(sys.argv[1], sys.argv[2]))
