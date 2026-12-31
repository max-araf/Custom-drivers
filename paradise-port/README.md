# paradise 4.19.325 ARM64 (Non-GKI) port

Modular kernel driver implementing the full `libparadise_api.a` / `paradise_api.h`
ABI for Linux 4.19.325-Darknight (Samsung Exynos 850, ARM64, Clang 24).

## Layout

```
paradise-port/
├── src/                      # module sources + Kbuild + Makefile
│   ├── p_abi.h               # exact ioctl numbers and ABI structs (static asserts)
│   ├── p_drv.h / p_engine.h  # internal headers
│   ├── p_main.c              # module init, supercall kprobe, anon-inode fd, ioctl dispatch
│   ├── p_mem.c               # pid/module/read/write/batch/tpidr/PAC + record helpers
│   ├── p_shadow.c            # shadow page / hook engine (mmu notifier, fork/exit hooks, emulator)
│   ├── p_hwbp.c              # hardware breakpoints (perf, records, masks)
│   ├── p_engine.c            # shared execute-BP engine (records, masks, scopes, coord sampling)
│   ├── p_ptebp.c             # page-table breakpoints ioctls
│   ├── p_clonebp.c           # clone-page breakpoints ioctls
│   ├── p_touch.c             # 3 touch backends (EVDEV / EVDEV_V2 / EVENT_POOL)
│   ├── p_gyro.c              # gyro offset + pulse state machine + input_event hook
│   ├── p_ipi.c               # IPI regs read/write + periodic sampler
│   ├── p_udp.c               # UDP downlink capture via udp_queue_rcv_skb kprobe
│   ├── Kbuild
│   └── Makefile
├── refs/                     # device Module.symvers, clang-version.txt, verify.txt, module-build.log
├── tools/verify_module.py    # symbol / CRC / vermagic / ABI checker
├── tools/gen_loader.py       # builds paradise-loader.sh (embeds paradise.ko, base64)
├── termux-apply.sh           # one-shot Termux script: copy into repo, commit, push
├── docs/ABI_REPORT.md        # decoded ABI + porting notes
├── docs/STATIC_VERIFY.md     # host-side static verification log
└── .github/workflows/build-paradise.yml
```

## Build on GitHub Actions (free, matches your existing Custom-drivers setup)

1. Copy this tree into your `max-araf/Custom-drivers` repo, e.g. as
   `paradise-port/` (the workflow copies `src/` to
   `rtdev_mod/paradise_4.19.325/` automatically).
2. Commit and run the **Build paradise.ko (4.19.325-Darknight, Non-GKI)**
   workflow (`workflow_dispatch` or push under `rtdev_mod/paradise_4.19.325/**`).
3. It uses the repo's `kernel/` + prepared `out/` (no kernel rebuild), copies
   your device-exact `Module.symvers` into `out/`, builds with Neutron Clang 24,
   runs `tools/verify_module.py`, generates `paradise-loader.sh`
   (via `tools/gen_loader.py`) and uploads `paradise.ko`,
   `paradise-loader.sh` + `verify-result.txt` as artifacts.
4. On the device: push `paradise-loader.sh` to `/data/local/tmp/` and run
   `su -c "sh /data/local/tmp/paradise-loader.sh"` — it decodes the embedded
   module to `/data/local/tmp/.p.ko`, insmods it and deletes the temp file
   immediately (even on failure).

## Manual build

```
make -C src KDIR=<kernel-src> OUT=<out-dir> \
     CC=<neutron-clang>/bin/clang LD=<neutron-clang>/bin/ld.lld
```

## Honest status

- ABI (ioctl words, struct sizes/offsets, supercall magic, connect flow) was
  recovered from the real 5.10.252 module and `libparadise_api.a` disassembly
  and is enforced with compile-time assertions in `src/p_abi.h`.
- The assertions were executed on the host (stubbed `<linux/types.h>`, LP64) —
  see `docs/STATIC_VERIFY.md`. This pass caught and fixed two real defects
  before the first Actions run: the assert macro referenced bare tag names
  (`p_bp_record` instead of `struct p_bp_record`), and `p_read_req` /
  `p_write_req` were asserted as 40 bytes instead of the actual 32.
- The module was NOT compiled locally (the sandbox has no usable 4.19.325
  headers and rebuilding the kernel/toolchain was explicitly skipped). It is
  intended to be compiled and verified by the included Actions workflow.
- ptebp/clonebp use the kernel execute-breakpoint backend rather than raw PTE
  patching; the full ioctl surface, records, masks, scope and coordinate
  sampling are implemented.
- PAC key ioctls return `-EOPNOTSUPP` because 4.19 `thread_struct` has no
  per-thread PAC key storage; the library handles this without crashing.


## 4.19 runtime fixes — current revision (see CHANGELOG.md)

* **HWBP scope** — `scope = 0` (main thread) arms **only the thread-group
  leader** again. The previous revision forced it to attach to every thread of
  the process (6 points x 100+ threads), which collapsed the FPS and exposed the
  breakpoints to anti-cheat threads. `scope = 1` / `2` still attach to other /
  all threads (512-slot table). A `scope = 0` execute point that never fires is
  extended to at most 24 other threads after 1.5 s (one-shot safety net).
* **Single-step / freeze fix** — arm64's `breakpoint_handler()` only steps over
  events that use the *default* perf overflow handler. With a module handler the
  same instruction re-faults forever, which is the CODM freeze/black screen and
  the FF MAX stutter. `p_bp_step_over()` now mirrors the kernel: set
  `bps_disabled`/`wps_disabled`, clear the EL0 `dbgbcrN_el1` / `dbgwcrN_el1`
  enable bits (count from `ID_AA64DFR0_EL1`), set `TIF_SINGLESTEP` and
  `SPSR_EL1.SS`. `reinstall_suspended_bps()` re-arms the registers and no
  SIGTRAP is delivered. The same fix is in the ptebp/clonebp engine.
* **Teardown safety** — each point has an atomic `users` gate; teardown drains
  in-flight overflow handlers before `vfree()`ing the record table (was a
  use-after-free).
* **Symbols** — `alloc_page()` (→ unexported `alloc_pages_current`) replaced
  with the exported `__alloc_pages_nodemask()`. Verified every undefined symbol
  against the device `Module.symvers`.
* **Workflow** — clean `actions/checkout@v4`, fresh dedicated `kernel/` clone
  with 3 retries and version assertion, device `darknight.config` with a single
  `LOCALVERSION=-Darknight` (`kernel.release == 4.19.325-Darknight`), device
  `Module.symvers` restored before and after `modules_prepare` and re-asserted
  after modpost, hard verification of vermagic / CRCs / no
  `kallsyms_lookup_name`, and a source bundle zip artifact.
* **Loader** — same layout, now ANSI-coloured, with the owner line highlighted.

## Still true

* ABI (ioctl words, struct sizes/offsets, supercall magic, record mask map)
  matches the official 5.10.252 module and `libparadise_api.a`; enforced with
  compile-time assertions in `src/p_abi.h`.
* ptebp/clonebp use the perf execute-breakpoint backend; PAC key ioctls return
  `-EOPNOTSUPP` (4.19 has no per-thread PAC key storage).
* Supercall hook still takes the vmalloc pt_regs pointer with
  `__copy_from_user()` and installs the anon-inode fd from a task_work callback.
