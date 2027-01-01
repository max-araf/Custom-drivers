# Verification checklist — 4.19.325-Darknight stealth port vs official 5.10.252

Reference: the embedded `5.10.252-dirty` module (`refs/paradise-5.10.252.ko`,
extracted from the `5.10.ko.sh` loader) and the device `darknight.config` /
`Module.symvers` (module_layout CRC `0x6c7c5edd`).

Run `python3 paradise-port/tools/verify_source.py` for the automated part of
this checklist (`SOURCE_VERIFY OK`, exit 0).

---

## 1. Reboot-syscall FD handshake — verified against 5.10.252

Disassembly of `reboot_handler_pre` (0x4978) in the 5.10.252 module:

| step | 5.10.252 | this port (`p_main.c`) |
|---|---|---|
| hook | kprobe on `__arm64_sys_reboot` | same (fallbacks: `__se_sys_reboot`, `sys_reboot`, `SyS_reboot`, `__do_sys_reboot`) |
| magic1 | `*(u32 *)regs_ptr[0] == 0x7a3b9c4d` | same |
| magic2 | `*(u32 *)(regs_ptr+8) == 0x2f8e1d6b` | same |
| arg2 | ignored | ignored |
| arg3 | user out pointer (`[regs_ptr+0x18]`) | same |
| work | `kzalloc(0xb20, GFP_KERNEL)`? -> in kprobe it is `GFP_ATOMIC`-safe small alloc + `task_work_add(current, work, TWA_RESUME=1)` | `kzalloc(sizeof, GFP_ATOMIC)` + `task_work_add(current, &cb, true)` |
| callback | `paradise_install_fd_tw_func` -> `get_unused_fd_flags(O_CLOEXEC)` -> `anon_inode_getfile("[eventpoll]", ...)` -> `fd_install` -> write fd to user ptr | identical sequence |
| anon name | `"[eventpoll]"` | `"[eventpoll]"` |
| close on error | `__close_fd` | `fput` (+ `put_unused_fd`) |

Notes:
* The 4.19 module no longer uses `P_NAME` ("paradise") as the anon-inode name;
  the only string in `/proc/<pid>/fd` is `anon_inode:[eventpoll]`.
* There is **no** in-kprobe fallback install path anymore (it would sleep in
  kprobe context).  If `task_work_add` cannot be resolved the supercall is a
  no-op and nothing is logged.
* arg2 is no longer required to be 0 (the official driver ignores it too).

## 2. Memory read/write — zero process-VM accessors

| check | result |
|---|---|
| `access_process_vm` in any .c | **none** (`verify_source.py`) |
| `FOLL_FORCE` in any .c | **none** |
| `get_user_pages*` in any .c | **none** |
| translation | `follow_pte_pmd()` under `mm->mmap_sem` (read), `pte_pfn`/`pmd_pfn` + `pfn_valid`, PFN -> linear map via `__va()` |
| pte checks | `PTE_VALID` set and `PTE_PROT_NONE` clear; huge PMD handled |
| unmapped / swapped / PROT_NONE | refused with `-EIO`; nothing is faulted in |

`p_task_name_match()` (get_pid) and `p_shadow_copy()` also use the same
page-table walker (`p_mm_read` / `p_mm_get_page`).

## 3. Kprobe / atomic context safety

| handler | sleeping calls | result |
|---|---|---|
| `p_reboot_pre` | none (`__copy_from_user` only, fault-fixup) | OK |
| `p_filldir_pre` | none (pointer store only) | OK |
| `p_hw_wakeup_pre` | `kmalloc(GFP_ATOMIC)` + `schedule_work` | OK |
| `p_udp_kprobe_pre` | `kmalloc(GFP_ATOMIC)` | OK |
| `p_hw_exit_pre`, `p_hw_perf_exit_pre` | none (spinlock table clear) | OK |
| `p_shadow.c` | **no kprobes at all** — the old `mmput`/`exit_mmap` kprobes that took `mutex_lock(&p_shadow_mutex)` and panicked at `mmput+0x0` are gone; table is spinlock protected | OK |

## 4. Breakpoint engine

* `p_hw_promote_work` / `P_HW_PROMOTE_*` / `promoted` flag: **removed**
  (grep for `promote` in `p_hwbp.c` = 0 hits).
* Attach scope is honoured at attach time only: `MAIN_THREAD` = thread-group
  leader, `OTHER_THREADS` = non-leader threads, `ALL_THREADS` = all (512 cap).
* Every hit finishes with `p_bp_step_over()` (TIF_SINGLESTEP + PSTATE.SS,
  no manual MDSCR_EL1 write) so the hooked instruction cannot re-fault.

Difference vs 5.10 (documented, not hidden): the official driver uses its own
`bp_on_reg`/`wp_on_reg` inline-hook + work-trampoline engine.  This port keeps
the 4.19 perf-breakpoint backend (`register_user_hw_breakpoint`) with the
same per-thread scoping and the same single-step semantics.

## 5. Stealth

| feature | 5.10.252 | 4.19.325 port (`p_stealth.c`) |
|---|---|---|
| `/proc/<pid>` hiding | inline hook on `filldir64` (hook_entry_install) | kprobe on `filldir64`; pre-handler swaps `ctx->actor` for a wrapper that drops the 8 hidden pids (numeric + `DT_DIR`); wrapper calls the real `filldir64` |
| hide process ioctl | `0xc008570e` `{u32 pid; u32 enable;}` | same command, same 8-byte layout, 8 slots |
| path hiding | `0xc2045716` `{char path[512]; u32 enable;}` + `path_mount(tmpfs, "size=0,mode=0555")` | same command/layout; `ksys_mount("tmpfs", path, "tmpfs", 0, "size=0,mode=0555")` with `set_fs(KERNEL_DS)` (4.19 has no `path_mount`); unhide via `ksys_umount(path, MNT_DETACH)` |
| module hide | list_del + kobject_del | same (delayed work 300 ms after insmod) |
| taint | n/a | `tainted_mask &= ~(TAINT_OOT_MODULE | TAINT_UNSIGNED_MODULE)` via `kallsyms_lookup_name` (data symbol; resolved once at init) |
| dmesg | noisy | **zero printk/pr_* in every .c** (`verify_source.py`) |
| `/proc/modules`, `lsmod`, `/sys/module` | hidden | hidden |

## 6. Touch / gyro ABI

* Touch commands dispatched: `0x8008571e` (init2), `0xc0105722` (init3),
  `0x4018571f` (24-byte event), **`0x4010571f`** (16-byte official event,
  added), **`0x80885721`** (136-byte status, added).
* Gyro commands dispatched: `0xc0105715` (`gyro_update`), `0xc0385716`
  (`gyro_pulse`).
* The SM-A135F has no gyroscope; the gyro ioctls stay graceful no-ops
  (`-ENODEV`) exactly as before — no `__arm64_sys_sendto` hook is installed.
* Touch delivery now goes through the 5.10 model: a 10-entry slot table plus
  the `__arm64_sys_read` kprobe that swaps the reader's `f_op->read` for
  `p_touch_read_proxy` and re-synthesises the MT stream on every read
  (`p_touch_proxy.c`).  No direct `input_event` MT injection remains.
* Official command words wired: `0x4008571e` init `{w,h}`,
  `0x4010571f` event `{slot,x,y,state}`, `0x80885721` status (136 bytes),
  `0xc0205720` destroy.  Legacy `0x8008571e` / `0xc0105722` / `0x4018571f`
  are kept as aliases mapped onto the same slot table.
* Details: `docs/TOUCH_PROXY.md`.

## 7. Build (actually compiled against the real tree)

Built against a fresh clone of
`Samsung-Galaxy-A13-A135F-Development/android_kernel_samsung_exynos850`
(`lineage-24.0`, 4.19.325) with the device `darknight.config`, Neutron
Clang 24.0.0git / LLD 24 (`LLVM=1 LLVM_IAS=1`, `LOCALVERSION=-Darknight`),
`KCFLAGS=-mno-outline-atomics`, and the device `Module.symvers`
(module_layout CRC `0x6c7c5edd`).

```
  CC [M]  p_main.o
  CC [M]  p_mem.o
  CC [M]  p_shadow.o
  CC [M]  p_stealth.o
  CC [M]  p_hwbp.o
  CC [M]  p_engine.o
  CC [M]  p_ptebp.o
  CC [M]  p_clonebp.o
  CC [M]  p_touch.o
  CC [M]  p_gyro.o
  CC [M]  p_ipi.o
  CC [M]  p_udp.o
  LD [M]  paradise.o
  MODPOST 1 modules
  LD [M]  paradise.ko        # 112328 bytes, 0 warnings, 0 errors
```

* `vermagic=4.19.325-Darknight SMP preempt mod_unload modversions aarch64`
* `tools/verify_module.py paradise.ko refs/Module.symvers` -> `RESULT: OK`
* strings: `"[eventpoll]"` present, no `printk` format strings, the only
  `paradise` strings left are the module name/modinfo itself.
* Kbuild: `paradise-y := p_main.o p_mem.o p_shadow.o p_stealth.o p_hwbp.o
  p_engine.o p_ptebp.o p_clonebp.o p_touch.o p_gyro.o p_ipi.o p_udp.o`
* Static source verification: `tools/verify_source.py` -> `SOURCE_VERIFY OK`.

Two kernel-tree details found while compiling (both handled in source):
1. This tree carries the **6-argument** `follow_pte_pmd(mm, addr, range,
   ptepp, pmdpp, ptlp)` (upstream 4.19 has `start`/`end` instead of `range`);
   `p_mem.c` calls it with `range = NULL`.
2. The tree's `include/linux/bpf.h` uses `struct bpf_map_memory` without
   defining it (pre-existing tree issue, unrelated to this module).  Any
   file including `<net/sock.h>` (`p_udp.c`) hits it.  The bundled workflow
   applies `tools/fix_kernel_headers.py` to the runner's kernel tree copy
   (inserts the two-field definition when missing; no-op otherwise) before
   building - the module source itself is unchanged and no kernel header in
   the repo is modified.

### Runtime checks to do on the device after insmod

1. `cat /proc/modules | grep paradise` → empty; `ls /sys/module/paradise` → missing.
2. `cat /proc/sys/kernel/tainted` → `0`.
3. `dmesg | grep -i paradise` → empty.
4. panel connect (`Aincrad` / `07 Kernel`): fd shows as `anon_inode:[eventpoll]`
   in `/proc/<pid>/fd`.
5. `hide_process` + `hide_path` from the panel: game pid gone from `/proc`
   listing, hidden path shows an empty `tmpfs` (`size=0,mode=0555`).
