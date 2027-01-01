#!/usr/bin/env python3
"""Static source checks for the paradise 4.19.325 port.

Runs on the host (no kernel tree needed).  It enforces the hard rules of this
port that came out of the 5.10.252 comparison:

  1. FD handshake: reboot-syscall kprobe, magic pair 0x7a3b9c4d/0x2f8e1d6b,
     arg3 = user out pointer, deferred anon_inode_getfile("[eventpoll]").
  2. Memory path: no access_process_vm / FOLL_FORCE / get_user_pages.
  3. No sleeping calls inside kprobe/atomic handlers.
  4. No printk/pr_* (dmesg silent).
  5. No auto-promotion of breakpoints (p_hwbp.c must not contain promote).
  6. Stealth pieces present: filldir64 PID hook, tmpfs over-mount path hide,
     module unlink, taint clearing.
  7. No literal "paradise" used for the anon_inode name.

Exit code 0 + "SOURCE_VERIFY OK" on success.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src")

failures = []
notes = []


def read(name):
    with open(os.path.join(SRC, name), "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def check(cond, ok_msg, fail_msg):
    if cond:
        notes.append("PASS  " + ok_msg)
    else:
        failures.append("FAIL  " + fail_msg)


c_files = sorted(f for f in os.listdir(SRC) if f.endswith(".c"))
sources = {f: read(f) for f in c_files}
code = {f: strip_comments(t) for f, t in sources.items()}

# ---------------------------------------------------------------- 1. handshake
main = code.get("p_main.c", "")
check("P_SUPER_MAGIC1" in main and "0x7a3b9c4d" in main,
      "magic1 0x7a3b9c4d present", "magic1 missing in p_main.c")
check("P_SUPER_MAGIC2" in main and "0x2f8e1d6b" in main,
      "magic2 0x2f8e1d6b present", "magic2 missing in p_main.c")
check("__arm64_sys_reboot" in main,
      "reboot syscall kprobe symbol present", "reboot kprobe symbol missing")
check('anon_inode_getfile("[eventpoll]"' in main,
      'anon_inode_getfile("[eventpoll]") present',
      'anon_inode name is not "[eventpoll]"')
check("P_NAME" not in re.sub(r'#define P_NAME "paradise"', "", main),
      "P_NAME no longer used as anon_inode name",
      "P_NAME still referenced in p_main.c (anon inode name?)")
check("regs->regs[3]" in main or "args[3]" in main,
      "arg3 used as user out pointer", "arg3 out pointer missing")
check("task_work_add" in main and "fd_install" in main and "get_unused_fd_flags" in main,
      "task_work_add + fd_install + get_unused_fd_flags present",
      "fd install path incomplete")
check("O_RDWR | O_CLOEXEC" in main,
      "anon_inode opened O_RDWR|O_CLOEXEC", "anon_inode flags missing")

# ------------------------------------------------------------- 2. memory path
for f, t in code.items():
    bad = [k for k in ("access_process_vm", "FOLL_FORCE", "get_user_pages")
           if k in t]
    check(not bad, "%s: no access_process_vm/FOLL_FORCE/get_user_pages" % f,
          "%s still references %s" % (f, ",".join(bad)))
mem = code.get("p_mem.c", "")
check("follow_pte_pmd" in mem and "__va(" in mem,
      "p_mem.c walks page tables (follow_pte_pmd + __va)",
      "p_mem.c does not use the page-table walk")
check("pte_present" in mem or "PTE_VALID" in mem,
      "p_mem.c checks PTE validity", "p_mem.c has no PTE validity check")

# ------------------------------------------- 3. sleeping calls in kprobes
SLEEP = r"\b(mutex_lock|mutex_lock_interruptible|msleep|ssleep|usleep_range|" \
        r"down_read|down_write|vmalloc|filp_open|kern_path)\s*\("
for f, t in sources.items():
    t2 = strip_comments(t)
    for m in re.finditer(r"static\s+int\s+(\w*pre\w*)\s*\(\s*struct\s+kprobe\s*\*[^)]*\)\s*\{", t2):
        start = m.end() - 1
        depth = 0
        i = start
        while i < len(t2):
            if t2[i] == "{":
                depth += 1
            elif t2[i] == "}":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        body = t2[start:i]
        # the reboot kprobe legitimately reads args with __copy_from_user
        body_wo = body.replace("__copy_from_user", "")
        body_wo = re.sub(r"\bschedule_work\s*\(", "queue_work_safe(", body_wo)
        body_wo = re.sub(r"\b(schedule_delayed_work|queue_work_on)\s*\(", "queue_work_safe(", body_wo)
        hits = re.findall(SLEEP, body_wo)
        alloc = [m0.group(0) for m0 in
                 re.finditer(r"\b(?:kmalloc|kzalloc)\s*\([^;]*\)", body)]
        bad_alloc = [a for a in alloc if "GFP_ATOMIC" not in a]
        # schedule_work()/queue_work() are IRQ-safe; GFP_ATOMIC allocs are too
        check(not hits and not bad_alloc,
              "%s: %s has no sleeping calls" % (f, m.group(1)),
              "%s: %s calls %s (kernel context is atomic)" %
              (f, m.group(1), ",".join(hits or bad_alloc)))

# ---------------------------------------------------------------- 4. printk
for f, t in code.items():
    bad = re.findall(r"\b(printk|pr_info|pr_err|pr_warn|pr_debug|print_hex_dump)\s*\(", t)
    check(not bad, "%s: no printk" % f, "%s has printk (%s)" % (f, ",".join(bad)))

# ------------------------------------------------------------ 5. no promote
hw = code.get("p_hwbp.c", "")
check("promote" not in hw.lower(), "p_hwbp.c: no auto-promote work",
      "p_hwbp.c still contains promotion logic")
check("register_user_hw_breakpoint" in hw and "p_bp_step_over" in hw,
      "p_hwbp.c: perf breakpoints + explicit step-over present",
      "p_hwbp.c missing breakpoint install/step-over")

# --------------------------------------------------------------- 6. stealth
st = code.get("p_stealth.c", "")
check("filldir64" in st and "pre_handler" in st or "pre_handler" in st,
      "p_stealth.c: filldir64 kprobe hook present",
      "p_stealth.c missing filldir64 hook")
check("filldir64" in st, "p_stealth.c: filldir64 referenced", "filldir64 missing")
check("ksys_mount" in st and "ksys_umount" in st,
      "p_stealth.c: path hiding via ksys_mount/ksys_umount (4.19 VFS)",
      "p_stealth.c missing mount-based path hiding")
check("set_fs(KERNEL_DS)" in st, "p_stealth.c: set_fs(KERNEL_DS) used",
      "p_stealth.c missing set_fs")
check("list_del_init" in st and "kobject_del" in st,
      "p_stealth.c: module list/kobject unlink present",
      "p_stealth.c missing module hiding")
check("TAINT_OOT_MODULE" in st and "TAINT_UNSIGNED_MODULE" in st,
      "p_stealth.c: taint masking present", "p_stealth.c missing taint masking")
check("P_IOC_HIDE_PROCESS" in main and "P_IOC_HIDE_PATH" in main,
      "p_main.c dispatches hide_process/hide_path",
      "p_main.c does not dispatch hide commands")

# ------------------------------------------------------------------ 7. report
kbuild = read("Kbuild")
for f in c_files:
    obj = f[:-2] + ".o"
    check(obj in kbuild, "Kbuild includes %s" % obj, "Kbuild missing %s" % obj)

for n in notes:
    print(n)
for f in failures:
    print(f)
if failures:
    print("\nSOURCE_VERIFY FAILED (%d)" % len(failures))
    sys.exit(1)
print("\nSOURCE_VERIFY OK")
