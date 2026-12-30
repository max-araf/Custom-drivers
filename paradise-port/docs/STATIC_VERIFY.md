# Static verification report (host-side, 4.19.325-Darknight)

No kernel tree or toolchain was rebuilt. All checks below used the reference
artifacts from the device build environment (`refs/Module.symvers`,
`refs/clang-version.txt`, `refs/module-build.log`, `refs/verify.txt`) plus a
host compile of the ABI header with stubbed `<linux/types.h>`.

## 1. Reference artifacts

| File | Result |
|---|---|
| `Module.symvers` | 10851 entries, CRCs device-exact |
| `clang-version.txt` | Neutron clang 24.0.0git, `ld.lld` 24 |
| `module-build.log` | `qspd_core.ko` built via `kernel/` + `out/` (repo layout valid) |
| `verify.txt` | `RESULT: OK` for the sample module, vermagic matches device |

`module_layout` CRC in `Module.symvers` = `0x6c7c5edd`, identical to the CRC
recorded in `verify.txt` for the running kernel → this is the correct symvers
for the device, not a generic one.

## 2. Symbol coverage

- All 55 undefined symbols listed in `verify.txt` (sample `qspd_core.ko`) are
  present in `Module.symvers` with CRCs. 0 missing.
- Every kernel API the paradise port calls that resolves at link time was
  checked against the symvers name set: all present (e.g. `memdup_user`,
  `register_kprobe`, `unregister_kprobe`, `delayed_work_timer_fn`,
  `kmem_cache_alloc_trace`, `__kmalloc`, `find_get_pid`, `pid_task`, `mmput`,
  `anon_inode_getfile`, `get_unused_fd_flags`, `fd_install`, `put_unused_fd`,
  `input_event`, `remap_pfn_range`, `vm_insert_page`, `follow_pte_pmd`).
- Runtime kallsyms lookups (not exported, resolved by kprobe in `p_klookup`):
  `get_files_struct`, `put_files_struct`, `task_work_add`,
  `task_work_cancel`, `__arm64_sys_reboot`. These never enter `__versions`;
  each call site checks for NULL and falls back, so a missing name degrades
  cleanly instead of failing the link.
- `mmap_lock` / `copy_from_kernel_nofault` compatibility shims resolve at
  runtime as designed.

## 3. ABI layout (compiled, not just read)

`src/p_abi.h` was compiled on the host (LP64, same layout rules as arm64) with
a stub `<linux/types.h>` so the compile-time assertions actually run.
Result: **ALL_ABI_ASSERTS_PASS** — 30 struct sizes + 10 field offsets.

Two defects were found and fixed during this pass:

1. `P_ASSERT_SIZE` / `P_ASSERT_OFF` used `sizeof(p_xxx)` while every ABI
   struct is a tag (`struct p_xxx`) with no typedef. Every translation unit
   including `p_abi.h` would have failed with `‘p_xxx’ undeclared`. Macro now
   expands to `sizeof(struct t)` / `__builtin_offsetof(struct t, f)`.
2. `p_read_req` / `p_write_req` were asserted as 40 bytes but are 32. Checked
   both directions:
   - `libparadise_api.a` builds a 40-byte zeroed stack buffer and passes it
     (`stp q0,q0` + `str xzr,[sp,#0x20]`), fields at offsets 8/16/24.
   - the 5.10.252 handler copies only `0x20` (32) bytes from user
     (`mov w2, #0x20` before `copy_from_user`).
   So the struct is 32 bytes; the trailing 8 bytes are ignored at both ends.
   Assertions corrected to 32 (the ioctl `_IOC_SIZE` nibble stays 0x28, that is
   the userspace buffer width and must not be changed).

## 4. Not covered here

- Actual compilation/linking of `paradise.ko` requires the 4.19.325 headers,
  generated config and clang 24 — that runs on the included GitHub Actions
  workflow. The static assert bug above is exactly the class of issue that
  would have failed that job, so it is now fixed before the first run.
- Field-level ABI checks for structs not listed in `p_abi.h` are covered by the
  library header assertions and the 5.10 module disassembly, unchanged.

## 5. Second pass (4.19 runtime fixes)

Host-side syntax check only (the kernel tree was not rebuilt).

* All C sources were parsed with `gcc -fsyntax-only` against a stub header
  set (LP64, same struct layouts) — zero syntax errors, zero warnings in the
  touched files.
* Fixes folded in from the device compile/test round:
  - `p_main.c`: `#include <linux/anon_inodes.h>`; supercall argument unwrap
    for `__arm64_sys_reboot(const struct pt_regs *)`; `task_work` based fd
    installation; stealth workqueue; no prints/exports.
  - `p_mem.c`: `thread.uw.tp_value`; record helpers rewritten to the official
    71-field mask map (full X0-X29/LR/SP/PSTATE/FPCR/FPSR/Q0-Q31 read+write);
    `p_record_fp_sync()` (kernel_neon_begin/end) so the SIMD snapshot is live.
  - `p_hwbp.c`: per-thread registration on every thread of the TGID
    (`for_each_thread` + `register_user_hw_breakpoint`), thread-follow via
    `wake_up_new_task` kprobe, slot cleanup on `do_exit` /
    `perf_event_exit_task`, scope filter (main / others / all).
  - `p_engine.c`, `p_ipi.c`: `thread.uw.fpsimd_state` (was
    `thread.fpsimd_state`); `struct user_fpsimd_state` type.
  - `p_touch.c`: `class_dev_iter_init(&iter, &input_class, ...)`.
  - `p_shadow.c`: `#ifdef CONFIG_MMU_NOTIFIER` around the notifier hook (the
    config disables it); exit_mmap/mmput kprobes are the active fallback.
  - `p_gyro.c`: replaced by -ENODEV stubs (no hrtimer, no float, no kprobe).
* `p_abi.h` is unchanged in size (p_bp_record still 848 bytes).
