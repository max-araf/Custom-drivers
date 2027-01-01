# Paradise 4.19.325 ABI Report

Ground truth used for this port:
- `paradise-loader.sh` (ARM64 ELF, 11.1 MB) → 6 embedded kernel modules extracted
  (5.10.252, 5.15.202, 6.1.166, 6.6.127, 6.12.76, 6.18.32). The 5.10.252 module
  (`vermagic=5.10.252-dirty SMP preempt mod_unload modversions aarch64`) is the
  primary reference and is preserved in `../re/work/paradise-5.10.252.ko`.
- `libparadise_api.a` (paradise_api.o, 56 exported `p_*` entry points) → exact
  ioctl command words, argument layouts and connect protocol.
- `paradise_api.h` → userspace struct layouts with static assertions
  (848-byte bp record, 408-byte bp config, 2088-byte UDP packet, 280-byte IPI
  regs, 824-byte IPI fp regs, 72-byte sampler stats, etc.).

## 1. Supercall

`install_driver_fd()` (lib symbol `p_d9e1fc6b24fab117`) issues:

```
syscall(142 /* __NR_reboot */, 0x7a3b9c4d, 0x2f8e1d6b, 0, &out_fd);
```

- `x0 = 0x7a3b9c4d` (magic1)
- `x1 = 0x2f8e1d6b` (magic2)
- `x2 = 0` (cmd)
- `x3 = &out_fd` (user pointer)

Implementation (`p_main.c`):
- kprobe on `__arm64_sys_reboot` (fallback `sys_reboot` / `SyS_reboot`).
- On magic match: allocate `struct p_conn`, `anon_inode_getfile("paradise",
  &p_anon_fops, conn, O_RDWR)`, schedule a `task_work` callback that calls
  `get_unused_fd_flags(O_CLOEXEC)` + `fd_install()` + `put_user(fd, out)`.
- `task_work_add` is not exported on this kernel build, so it is resolved via
  the kprobe-based symbol lookup; a direct-install fallback exists.
- The real `reboot()` syscall then executes with the magic pair and returns
  `-EINVAL` harmlessly; userspace reads the installed fd from `out_fd`.

## 2. ioctl table (type 0x57 core / 0x49 IPI)

Command words were read directly from the `mov w1, #lo` / `movk w1, #hi, lsl #16`
sequences preceding every `bl ioctl` in `paradise_api.o`:

| Command | API method | Request size | Layout |
|---|---|---|---|
| `0xc0285709` | read | 32 | `u32 pid; u32 pad; u64 addr; u64 buf; u64 size;` |
| `0xc120570a` | get_module_base / get_module_bounds | 288 | `u32 pid; char name[256]; u32 pad; u64 base; u64 end; u64 rsv;` |
| `0xc104570b` | get_pid | 260 | `u32 pid_out; char name[256];` |
| `0xc028570c` | write | 32 | `u32 pid; u32 pad; u64 buf; u64 addr; u64 size;` |
| `0xc008570d` | is_process_alive | 8 | `u32 pid; u32 alive;` |
| `0xc020570e` | read_batch | 32 | `u32 pid; u32 count; u64 items; u64 buf; u64 len;` (item = `{u64 addr; u32 size; u32 pad;}`) |
| `0xc0185713` | list_processes | 24 | `u64 bitmap; u64 bitmap_size; u64 process_count;` |
| `0xc0105715` | gyro_update | 16 | `u32 enable; u32 type_mask; float x; float y;` |
| `0xc0385716` | gyro_pulse (submit/cancel/query) | 56 | `u64 seq; u32 op; u32 status; float x_rad; float y_rad; float max_rate; u32 timeout_ms; u32 type_mask; s32 error; u64 executed_x; u64 executed_y;` |
| `0x8008571e` | touch_init (2-arg) | 8 | out `u32 max_x; u32 max_y;` |
| `0x4018571f` | touch_down / move / up / event | 24 | `u64 cmd; u32 x; u32 y; u32 mask; u32 pad;` |
| `0xc0105722` | touch_init (3-arg) | 16 | `u32 backend; u32 pad; u32 max_x; u32 max_y;` |
| `0xc0105738` | get_main_thread_elf0 | 16 | `u32 pid; u32 pad; u64 out;` |
| `0xc0105739` | get_thread_tpidr_el0 | 16 | `u32 tid; u32 pad; u64 out;` |
| `0xc020573a` | get_thread_pacga_key | 32 | `u32 tid; u32 pad; u64 lo; u64 hi; u32 algo; u32 pad;` |
| `0xc020573b` | get_thread_pacia_key | 32 | same |
| `0xc008573c` | bind_thread_pacga_key | 8 | `u32 tid; u32 target_tid;` |

> **read / write buffer width**: the `_IOC_SIZE` bits of both words encode `0x28` (40),
> because `libparadise_api.a` passes a 40-byte zeroed stack buffer (`stp q0,q0` + `str xzr,[sp,#0x20]`).
> The kernel side only copies/reads **32** bytes (verified in the 5.10.252 module handler:
> `mov w2, #0x20` before `copy_from_user`), so the struct is 32 bytes and the trailing 8 bytes
> are ignored on both ends. Field offsets confirmed from the library wrappers:
> read → arg1=`addr`@8, arg2=`buf`@16, arg3=`size`@24;
> write → arg2=`buf`@8, arg1=`addr`@16, arg3=`size`@24.

### Breakpoint ioctls (hwbp 0x5728.., ptebp 0x5746.., clonebp 0x5750..)

| Command | API method | Size |
|---|---|---|
| `0xc1985728` / `0xc1985746` / `0xc1985750` | hwbp/ptebp/clonebp_set | 408 (`u32 tgid; u32 count; point[16] @ off 8; 16B tail`) |
| `0xc0045729` / `0xc0045747` / `0xc0045751` | remove | 0 |
| `0xc198572a` / `0xc1985748` / `0xc1985752` | get_config | 408 (`s32 tgid; u32 count; u64 num_brps; u64 num_wrps; point[16] @ off 24`) |
| `0xc018572b` / `0xc0185749` / `0xc0185753` | get_records | 24 (`u32 point; u32 start; u32 capacity; u32 count; u64 records;`) |
| `0xc360572c` / `0xc360574a` / `0xc3605754` | set_record | 864 (`u32 point; u32 idx; u64 pad; record[848] @ 16`) |
| `0xc004572d` / `0xc004574b` / `0xc0045755` | clear_records | 4 (`s32 point`, -1 = all) |
| `0xc020574c` | ptebp_get_coord_samples | 32 (`u64 after_seq; u64 newest_seq; u32 capacity; u32 count; u64 samples;`) |

`struct p_bp_point` (24 bytes): `u64 address; u32 type; u32 length; u32 scope; u32 reserved;`
- type: 0 EMPTY, 1 READ, 2 WRITE, 3 READ_WRITE, 4 EXECUTE
- scope: 0 MAIN_THREAD, 1 OTHER_THREADS, 2 ALL_THREADS
- ptebp coordinate modes (in `reserved`): bits 0..4 = X0_Q0_Q1_Q2,
  X20_XY_X8_Z_X9, X19_XY_X9_Z_X8, X19_Q0_Q1_Q2, X22_XY_X8_Z_X10.

`struct p_bp_record` (848 bytes, align 16):
`u8 mask[18]` (2 bits/reg), `u64 hit_count@24`, `u64 pc@32`, `u64 lr@40`,
`u64 sp@48`, `u64 orig_x0@56`, `s32 syscallno@64`, `u32 pad@68`,
`u64 pstate@72`, `u64 x[30]@80`, `u32 fpsr@320`, `u32 fpcr@324`,
`u128 q[32]@336` (checked with `P_ASSERT_OFF` in `p_abi.h`).

### Touch backends
0 = EVDEV (direct `input_event`), 1 = EVDEV_V2 (proxy injection),
2 = EVENT_POOL (queued, flushed by 8 ms delayed work).
`touch_init*` returns the touchscreen `ABS_MT_POSITION_X/Y` maxima; the library
derives its coordinate scaling factors from them (verified in the disassembly:
`udiv` of returned maxima by the screen short/long side).

### IPI (type 0x49)

| Command | API method | Size |
|---|---|---|
| `0xc1204901` | ipi_read_regs | 288 (`u32 tid; u32 pad; regs[280]`) |
| `0xc3404906` | ipi_read_fp_regs | 832 (`u32 tid; u32 pad; fp_regs[824]`) |
| `0xc0284902` | ipi_write_reg / ipi_write_pc | 40 (`tid, op(1=reg,2=pc), reg_idx, pad, value@16, target_pc@24, status@32`) |
| `0xc0204908` | ipi_write_qreg | 32 (`tid, reg_idx, value[16]@8, status@24`) |
| `0x40104903` | ipi_sample_start | 16 (`tid, interval_us, jitter_pct, max_samples`) |
| `0x00004904` | ipi_sample_stop | 0 |
| `0xc0184905` | ipi_sample_fetch / checked | 24 (`u64 out; u32 capacity; u32 fetched; u32 dropped; u32 pad;`) |
| `0x80484907` | ipi_sample_stats | 72 (`struct p_ipi_stats`) |

### UDP capture (type 0x57)

| Command | API method | Size |
|---|---|---|
| `0x4010575a` | udp_capture_init | 16 (`u32 pid; u32 rsv0; u16 min_payload@8; u16 max_payload@10; u32 rsv1;`) |
| `0xc030575d` | udp_capture_bind_fd | 48 (`version@0=1, pid@4, target_fd@8, flags@12, out_generation@16, out_cutover_ns@24, reserved[2]@32`) |
| `0xc040575e` | udp_capture_read | 64 (`version@0, reserved@4, buf@8, max_count@16, out_count@20, overflow@24, captured@32, generation@40, cutover_ns@48, out_flags@56, reserved2@60`) |
| `0x0000575c` | udp_capture_stop | 0 |

## 3. 5.10 → 4.19 API porting

| 5.10 API | 4.19 replacement |
|---|---|
| `mmap_lock` | `mm->mmap_sem` (`down_read/up_read/down_write/up_write`) |
| `copy_from_kernel_nofault` | `probe_kernel_read` (resolved at runtime when needed) |
| `pin_user_pages_remote` | `get_user_pages_remote(..., &vma, NULL)` |
| `close_fd` | `__close_fd` |
| `_printk` | `printk` |
| `usleep_range_state` | `usleep_range` |
| `hrtimer_start` | `hrtimer_start_range_ns(..., HRTIMER_MODE_ABS)` |
| `kallsyms_lookup_name` (unexported here) | kprobe-based symbol lookup (`p_klookup`) |
| `task_work_add` / `get_files_struct` / `mmu_notifier_register` (unexported) | resolved via `p_klookup`, called through typed function pointers |
| `MODULE_IMPORT_NS(...)` | removed (not supported in 4.19) |
| `dma_heap_*` | not referenced in this port |

All symbols referenced by the module were checked against the device
`Module.symvers` (10,851 entries): each exported symbol used resolves, and
unexported ones go through `p_klookup` with graceful failure.

## 4. Notes on runtime-only freedom

- PAC keys (`get_thread_pacga_key` / `pacia` / `bind`): 4.19 `thread_struct`
  has no per-thread PAC key storage, so these return `-EOPNOTSUPP` and the
  library degrades cleanly (no crash), as required.
- `get_thread_tpidr_el0` / `get_main_thread_elf0` read `thread.tp_value`.
- ptebp and clonebp are backed by the kernel's execute-breakpoint machinery
  (perf events) with record/mask/scope and coordinate sampling intact. This
  keeps the full ioctl surface functional on 4.19 without fragile PTE patching.

---

## 5. Breakpoint record: mask field map (verified against 5.10.252 module)

`struct p_bp_record.mask[18]` is 2 bits per field, field N in
`mask[N >> 2]` at bit `(N & 3) * 2`.  Opcode: `0` none, `1` read
(live -> record), `2` write (record -> live).  This table was recovered by
disassembling the record read/write routine of `refs/paradise-5.10.252.ko`
(the routine that walks the mask byte by byte and touches `pt_regs`
offsets `0x00..0xf8`, `0x100/0x108` plus the FPSIMD state at `+0x200`).

| field | meaning | pt_regs / state |
|---|---|---|
| 0 | PC | `regs->pc` |
| 1 | (unused by the official handler) | — |
| 2 | X30 / LR | `regs->regs[30]` |
| 3 | SP | `regs->sp` |
| 4 | orig_x0 | no pt_regs field on 4.19 (read-only) |
| 5 | syscallno | no pt_regs field on 4.19 (read-only) |
| 6 | PSTATE | `regs->pstate` |
| 7..36 | X0 .. X29 | `regs->regs[0..29]` |
| 37 | FPCR | `thread.uw.fpsimd_state.fpcr` |
| 38 | FPSR | `thread.uw.fpsimd_state.fpsr` |
| 39..70 | Q0 .. Q31 | `thread.uw.fpsimd_state.vregs[0..31]` |

A brand new record is initialised with all 71 fields set to `READ` — this is
exactly what the official handler does when it allocates a slot on the first
hit of a PC.

### FP register word order

The official 5.10 module stores the FPSIMD state as
`struct user_fpsimd_state { __uint128_t vregs[32]; u32 fpsr; u32 fpcr; }`:

* record offset 320 (0x140) <- state+0x204 = **FPCR**
* record offset 324 (0x144) <- state+0x200 = **FPSR**

`p_abi.h` therefore names the word at 320 `fpcr` and the word at 324 `fpsr`
so the driver writes the same bytes as the official module.

## 6. Supercall on 4.19 (fix for "Aincrad cannot connect")

`__arm64_sys_reboot(const struct pt_regs *regs)` is generated by the arm64
syscall wrapper (`CONFIG_ARCH_HAS_SYSCALL_WRAPPER`, 4.19).  A kprobe at its
entry sees `x0` = pointer to the syscall's `pt_regs`, not the arguments.
With `CONFIG_VMAP_STACK=y` that pointer is a vmalloc address (below
`PAGE_OFFSET`), so the old `addr < PAGE_OFFSET` sanity check rejected it.

`p_main.c` now:

1. accepts any canonical kernel pointer (`(ptr >> 48) == 0xffff`);
2. reads the 4 argument words with `__copy_from_user()` (fault fixups, no
   `access_ok()` rejection of kernel pointers);
3. also accepts the direct-argument layout, so a fallback hook on
   `__se_sys_reboot` / `sys_reboot` / `__do_sys_reboot` works unchanged;
4. queues a `task_work` callback (resolved through `p_klookup("task_work_add")`)
   which runs on the return-to-user path in process context, allocates the
   connection + anon_inode file, installs the fd (`fd_install`) and writes the
   descriptor number back with `put_user`.

## 7. Stealth

* `list_del_init(&THIS_MODULE->list)` under `module_mutex`
  (`EXPORT_SYMBOL_GPL`, linked directly) -> gone from `/proc/modules`, `lsmod`
  and `/proc/kallsyms` (module symbols are iterated from that list).
* `kobject_del(&THIS_MODULE->mkobj.kobj)` -> `/sys/module/paradise` removed.
* Both run from a delayed workqueue 300 ms after `init_module` returns so the
  insmod syscall completes before the unlink.
* Zero `printk`/`pr_*` in the module, zero `EXPORT_SYMBOL`.


---

## 8. Official 5.10 command words added in the stealth pass

Disassembly of `paradise_anon_ioctl` (0x3e88) in the 5.10.252 module yields
four commands that are **not** in `libparadise_api.a`'s table.  They are
dispatched in addition (all numbers are full 32-bit ioctl words, so they do
not collide with the lib table):

| Command | 5.10 handler | Layout |
|---|---|---|
| `0xc008570e` | `do_hide_process` | 8 bytes: `u32 pid; u32 enable;` (enable!=0 hide, 0 unhide; 8 slots) |
| `0xc2045716` | `do_hide_path` | 516 bytes: `char path[512]; u32 enable;` (tmpfs over-mount `size=0,mode=0555`) |
| `0x4010571f` | `do_touch_event` (16-byte form) | `u64 cmd; u32 x; u32 y;` |
| `0x80885721` | touch status | 136-byte opaque status block |

`0xc0385716` (gyro_pulse) and `0xc2045716` (hide_path) differ in the `_IOC_SIZE`
bits only, so both coexist in the switch.

### 4.19 implementations

* hide_process / filldir64: kprobe on `filldir64`, pre-handler swaps
  `ctx->actor`, wrapper filters numeric `DT_DIR` names against the 8 hidden
  pids, then calls the resolved `filldir64`.
* hide_path: `ksys_mount`/`ksys_umount` (resolved via kallsyms) under
  `set_fs(KERNEL_DS)` — 4.19 has no `path_mount`/`path_umount`.
* taint: `tainted_mask` cleared through `kallsyms_lookup_name()` resolved
  once at init (kprobe lookup cannot reach data symbols).
