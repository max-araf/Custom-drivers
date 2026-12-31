# paradise 4.19.325-Darknight — hardening pass

Target: **4.19.325-Darknight only** (single `-Darknight` localversion, no Camp build).
Toolchain: Neutron Clang 24 / LLD 24 (same as the device kernel).

---

## (a) scope=0 lag + anti-cheat thread exposure

**Root cause.** `p_hw_scope_match(P_BP_MAIN_THREAD)` had been forced to return
`true` for every thread, so each `HWBP_SET` registered the point on the whole
thread group. Aincrad sends 6 points with `scope = 0` (main thread); on a Unity
title with 100+ threads that is 600+ perf hardware-breakpoint events. Every
context switch then reprogrammed the CPU debug registers on entry/exit, which
threw away the FPS, and the breakpoints were live on anti-cheat threads too.

**Fix (p_hwbp.c).**
* Scope is honoured again, and it is applied at *attach* time:

  | scope | threads armed |
  |---|---|
  | `P_BP_MAIN_THREAD` (0) | thread-group leader only |
  | `P_BP_OTHER_THREADS` (1) | every other thread of the process |
  | `P_BP_ALL_THREADS` (2) | all threads (capped at `P_HW_MAX_SLOTS` = 512) |

* Threads with no `mm` (kthreads) and `PF_EXITING` threads are skipped.
* Slot table raised to 512 slots/point (was 128) for the all-threads case;
  the attach batch is heap-allocated so the 4 KB stack frame warning is gone.
* New threads are still followed from the `wake_up_new_task` kprobe, but only
  the points whose scope actually matches them are attached.
* **Safety net:** if a `scope = 0` execute point records *zero* hits for 1.5 s,
  it is extended to at most `P_HW_PROMOTE_CAP` = 24 other threads (one shot,
  three tries). Normal case: one thread armed, no promotion at all. If the
  hooked function really lives on a worker thread, the panel still connects,
  but with 24 threads instead of 100+.
* If a point cannot be armed at all (e.g. the 5th execute point on a 4-BRP
  core), only that point is dropped; the rest of the request still arms and
  the ioctl returns success as long as at least one point is live.

## (b) ARM64 4.19 single-step delay & CODM freeze / black screen

**Root cause (both symptoms, same bug).**
`arch/arm64/kernel/hw_breakpoint.c` in 4.19 only arms the single-step
machinery when the perf event uses the **default** overflow handler:

```c
perf_bp_event(bp, regs);
/* Do we need to handle the stepping? */
if (is_default_overflow_handler(bp))
        step = 1;
```

A module-installed handler (`register_user_hw_breakpoint(&attr, p_hw_handler,
...)`) makes `is_default_overflow_handler()` false, so `step` stays 0 and the
handler returns to userspace **at the same instruction with the breakpoint
still enabled**. The CPU takes the same debug exception again — forever.
That is the infinite freeze in CODM (killed by the watchdog → black screen) and
the hangs/stutter in FF MAX. The ad-hoc `dbgbcr`/`TIF_SINGLESTEP` edit in the
previous revision also never set the state the kernel's single-step path
expects, which is why breakpoints stayed dead until the next context switch —
the "delayed silent aim connection".

**Fix (p_mem.c: `p_bp_step_over()` + callers).**
The handler now performs exactly what the kernel does for its own handlers:

1. set `current->thread.debug.bps_disabled` (execute) or `wps_disabled`
   (read/write) so `reinstall_suspended_bps()` knows a step is in flight;
2. clear the EL0 enable bit of the implemented `dbgbcrN_el1` / `dbgwcrN_el1`
   registers (register count read from `ID_AA64DFR0_EL1`, so 2-BRP and 4-BRP
   cores are both safe);
3. set `TIF_SINGLESTEP` and `SPSR_EL1.SS` (bit 21) and issue `isb()`.

The resulting single-step exception runs `reinstall_suspended_bps()`, which
re-arms the EL0 debug registers from perf's per-CPU slot table and clears
`TIF_SINGLESTEP` — **no SIGTRAP is delivered**, so the game never dies from an
unhandled trap.

Extras:
* Guard against a second breakpoint of the same exception re-arming the step
  (`bps_disabled || wps_disabled` → return).
* If a debugger already owns `TIF_SINGLESTEP`, `suspended_step` is set and the
  kernel's own ptrace semantics are preserved.
* The same fix is applied to the ptebp/clonebp engine (`p_engine.c`), which had
  the identical infinite-hit bug and could freeze the game as well.

**Performance of the hit path.**
* Existing record → no register snapshot, no `kernel_neon_begin()` unless the
  record mask actually touches FP/SIMD (`p_record_touches_fp()`).
* New record → one `kernel_neon_begin/end` + capture, as before.

**Crash-safety audit (race / lifetime).**
* Every point has an atomic `users` gate. The overflow handler enters with
  `atomic_inc_not_zero()`; teardown closes the gate, unregisters the perf
  events, waits for in-flight handlers to drain (msleep loop, bounded 1 s),
  and only then `vfree()`s the record table. Previously `vfree()` ran while a
  handler could still be walking the table — a use-after-free that could
  deadlock the spinlock or take the process down.
* `p_engine.c` had the same UAF; it now uses the same gate.
* Engine handler no longer samples an uninitialised record on the
  already-known-PC path.
* Promoted/attached slots are torn down and `put_task_struct()`-balanced.
* Teardown no longer calls `unregister_hw_breakpoint()` for a task that is
  already exiting (`PF_EXITING`): `perf_event_exit_task()` owns those
  events, and double-releasing them was a second possible crash path.
  The slot table is shared under one spinlock, so an exiting task and the
  teardown can never both claim the same slot.

## (c) stealth

* `/proc/modules`: module list entry removed 300 ms after init (unchanged).
* `/sys/module/paradise`: kobject deleted (unchanged).
* No `printk`, no `EXPORT_SYMBOL`, no debug prints added by this pass.
* Module no longer depends on `kallsyms_lookup_name` (it never did):
  `p_klookup()` uses a throw-away kprobe. The verify step now **fails the
  build** if `kallsyms_lookup_name` appears in the undefined symbol list.
* The step-over writes only CPU debug registers and per-task flags — no new
  proc/sysfs surface, nothing readable from a sandboxed game process.
* `alloc_page()` in `p_shadow.c` was replaced: it resolves to
  `alloc_pages_current`, which is **not exported** on this kernel (insmod would
  fail with `Unknown symbol ... err -2`). It now calls the exported
  `__alloc_pages_nodemask()`. `alloc_pages_node()` was also rejected because
  `numa_mem_id()` pulls the unexported per-cpu `numa_node`.
* Shadow mmu-notifier callback now matches the Android 4.19 range API
  (`int (*)(struct mmu_notifier *, const struct mmu_notifier_range *)`), with
  the stable-4.19 `bool blockable` variant kept for mainline builds.

## (d) workflow: checkout / clone / Module.symvers

`.github/workflows/build-paradise.yml` rewritten:

1. **Checkout** — plain `actions/checkout@v4` with `clean: true`. The old
   `rm -rf ./*` + `git clone` hack (which deleted `.git` and could fail on
   reruns) is gone.
2. **Source sync** — `paradise-port/src/` → `rtdev_mod/paradise_4.19.325/`
   from scratch (`rm -rf` + `cp -a`), followed by `diff -r`; the run fails if
   the two trees are not byte-identical.
3. **Kernel clone** — always into a fresh, dedicated `kernel/` folder
   (`rm -rf kernel` first), 3 attempts, branch override via input, then
   asserts `Makefile` exists and `VERSION.PATCHLEVEL.SUBLEVEL == 4.19.325`.
   Defaults to the exynos850 `lineage-24.0` tree; override with the
   `kernel_repo` / `kernel_branch` inputs if your Darknight build lives in a
   fork.
4. **Config** — device `rtdev_mod/rtdev_4.19.325/darknight.config` is copied to
   `out/.config`; `CONFIG_LOCALVERSION` is blanked so `LOCALVERSION=-Darknight`
   supplies the suffix exactly once (kills the `-Darknight-Darknight` case);
   `olddefconfig` then hard-asserts `CONFIG_MODVERSIONS=y`,
   `CONFIG_MODULES=y`, empty `CONFIG_LOCALVERSION`, and after prepare
   `kernel.release == 4.19.325-Darknight` (this also prevents a `+` dirty
   suffix).
5. **Module.symvers** — the device-exact file (`paradise-port/refs/Module.symvers`,
   10851 entries, `module_layout = 0x6c7c5edd`) is copied into `out/` *before*
   `modules_prepare` and **re-copied after it**, then asserted to be non-empty
   and to contain `module_layout`. The build step re-checks it after modpost,
   and greps the build log for `Symbol version dump ... is missing`,
   `has no CRC!` and `undefined!` — any hit fails the run. A
   `full_kernel_build: true` dispatch input regenerates symvers by building
   the whole kernel if you ever change the device kernel.
6. **Toolchain** — Neutron Clang 24 (tag 06092026, sha256 pinned) with cache,
   antman fallback, glibc patch, and hard checks for `24.0.0git` / `LLD 24.0.0`.
7. **Verify** — fails on: vermagic not exactly
   `4.19.325-Darknight SMP preempt mod_unload modversions aarch64`,
   a `Darknight-Darknight` suffix, any reference to `kallsyms_lookup_name`,
   undefined symbols missing from the device symvers, `__versions` CRC
   mismatches, or `module_layout` CRC mismatch.
8. **Artifacts** — `paradise.ko`, `paradise-loader.sh` (module embedded, payload
   round-trip verified with `cmp`), `verify-result.txt`, the build log, and a
   `paradise-4.19.325-source-bundle.zip` with all sources + workflow + loader.

## Loader UI

`tools/gen_loader.py` keeps the original Paradise loader layout and structure
(same banner, same status lines, same inline base64 payload and
`__PARADISE_PAYLOAD_BELOW__` marker) and adds:

* ANSI palette (electric cyan / blue / neon green / magenta), auto-disabled when
  stdout is not a TTY, `TERM=dumb`, or `NO_COLOR` is set;
* the owner/creator line (`—͟͞Ꮇꫝ᥊   Ꭺʀꫝғ` / MAX ARAF) called out in bold
  magenta under its own header frame;
* colour-coded status icons `[✓]` / `[+]` / `[-]` / `[!]`;
* a short decode animation, decode fallback across `base64` / `toybox` /
  `busybox`;
* kernel-release pre-check with a warning when `uname -r` is not `*Darknight*`.

---

## Verification performed for this revision

* Compiled **clean (0 warnings, 0 errors)** against a 4.19.325 arm64 tree with
  `CONFIG_MODVERSIONS=y`, `CONFIG_KPROBES=y`, `CONFIG_HAVE_HW_BREAKPOINT=y`,
  `CONFIG_PREEMPT=y`, `CONFIG_KALLSYMS_ALL=y`, `CONFIG_NUMA=n`,
  `CONFIG_ARM64_LSE_ATOMICS=y` — with both GCC 12 (aarch64 cross) and
  Clang 18 (LLVM_IAS, `-mno-outline-atomics`).
* Built with `LOCALVERSION=-Darknight` + blanked `CONFIG_LOCALVERSION`:
  `modinfo` reports
  `vermagic=4.19.325-Darknight SMP preempt mod_unload modversions aarch64`.
* Cross-checked every undefined symbol of the resulting `paradise.ko` against
  the device `Module.symvers`: no unexported symbol remains. This is how
  `alloc_pages_current` (via `alloc_page()`) and `numa_node` (via
  `alloc_pages_node()`) were caught and removed.
* Loader: `sh -n` syntax check + base64 payload round-trip (`cmp`) pass.
* **Not** done here: no on-device insmod / game test. The CRC and layout check
  can only pass in CI, where the module is built against the device tree and
  the device `Module.symvers`.
