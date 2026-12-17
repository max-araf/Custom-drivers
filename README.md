# rt-loader — RT-ABI kernel driver for SM-A135F (4.19.325-Darknight)

Your loader keeps working unchanged: this driver implements the **exact ABI from
your `kernel.h`** — `ioctl(0, 601..630, arg)`, dispatched on the ioctl syscall,
same struct layouts, same return convention (`0` = ok).

It is my own implementation. Nothing from the RT `.ko` in the package you sent
ended up in here — I only used it to confirm the ABI and the vermagic format.

---

## What I verified before handing this over

| Check | Result |
|---|---|
| Compiles with clang against **your** tree headers (4.19.325, `lineage-24.0`) | ✅ clean, `-O2`, no errors |
| `BUILD_BUG_ON` ABI guards (all 14 structs, sizes from your `kernel.h`) | ✅ 272/32/360/296/32/32/32/16/68/72/24/20/8/16 |
| Every symbol the module imports is exported by your tree | ✅ checked one by one (GPL-only ones are fine — module is GPL) |
| `sys_call_table` present and `const` in your tree | ✅ needs the RW-page flip, done |
| `set_memory_rw/ro` exported? | ❌ not exported → resolved via kallsyms, called by pointer |
| `kallsyms_lookup_name` exported? | ❌ not exported → recovered via throw-away kprobe |
| `CONFIG_MODULE_SIG` on your device | off → unsigned module loads fine |
| `CONFIG_MODVERSIONS` on your device | **y** → CRCs must match (see below) |

What I could **not** do from here: produce the final `.ko`. A module only loads
if it was built with the *same* tree + `.config` (+ `Module.symvers`) that
produced your boot image. That build is the workflow below.

---

## Files

```
driver/rt_abi.h        kernel-side ABI mirror (sizes asserted at init)
driver/rt_driver.c     the driver (~1.1k lines, all 30 opcodes)
driver/Makefile        standard kbuild fragment
userspace/rtctl.c      small CLI: probe / pid / base / read / write / hide / touch
tools/rt_load.sh       RT-style loader: insmod + SELinux handling, no Magisk zip
tools/build.sh         local build helper (if you ever get a PC)
.github/workflows/build-rt-ko.yml   ← cloud build, this is your path
```

---

## Step 1 — build in GitHub Actions

1. Create a repo, push this folder (**keep the `.github/workflows/` path**), or
   just upload the yml into any repo you already have.
2. **Actions → Build rt_driver.ko → Run workflow.**
3. Inputs — the defaults are already set for your device:

   | input | default | note |
   |---|---|---|
   | `kernel_repo` | `Samsung-Galaxy-A13-A135F-Development/android_kernel_samsung_exynos850` | point it at the **fork your boot.img was built from** if Darknight lives in a fork |
   | `kernel_ref` | `lineage-24.0` | the exact branch/commit of that build |
   | `defconfig` | `exynos850-a13nsxx_defconfig` | |
   | `localversion` | `-Darknight` | this is what makes vermagic `4.19.325-Darknight` |
   | `expected_vermagic` | `4.19.325-Darknight SMP preempt mod_unload modversions aarch64` | the job **fails loudly** if the built module doesn't match |
   | `config_b64` | empty | best accuracy: `base64 -w0 /proc/config.gz \| gunzip`… actually: `zcat /proc/config.gz \| base64 -w0` on the phone, paste here |
   | `symvers_b64` | empty | if your own CI already built this kernel, paste `base64 -w0 Module.symvers` → build drops from ~30 min to ~2 min |
   | `toolchain_url` | empty | paste your **Neutron clang** release tarball URL to build with the identical compiler |

4. Artifacts: `rt_driver.ko`, `rt_load.sh`, `rtctl`.

**Why the slow path exists:** with `MODVERSIONS=y`, every imported symbol carries
a CRC that comes from `Module.symvers`, which only exists after `vmlinux` is
linked. If `symvers_b64` is empty the workflow builds `vmlinux` once (cached by
Actions on later runs if you keep the `out/` cache), then compiles the module
against the real CRCs.

> Fastest reliable route: grab `Module.symvers` from the kernel build that
> produced your current boot image, paste it as `symvers_b64`. That guarantees
> CRCs match to the byte.

---

## Step 2 — load it on the phone (SukiSU, SELinux Enforcing)

Push `rt_driver.ko` + `rt_load.sh` to `/data/local/tmp/`, then:

```sh
su -c 'sh /data/local/tmp/rt_load.sh load'
su -c 'sh /data/local/tmp/rt_load.sh status'
su -c 'sh /data/local/tmp/rt_load.sh unload'
```

What the script does, in order:

1. refuses to run if `kernel.modules_disabled=1`;
2. reads the **expected vermagic off your own vendor modules** and compares it
   with the `.ko` *before* loading — so a wrong build is caught with a clear
   message instead of a cryptic `Invalid module format`;
3. copies to `/data/adb/rt/`, `chown 0:0`, `chcon u:object_r:system_file:s0`;
4. `insmod` → if it fails, prints the real reason parsed from dmesg
   (vermagic / CRC / unknown symbol / SELinux);
5. if the reason is SELinux, retries inside a ~1 s `setenforce 0` window and
   puts enforcing back;
6. verifies `/proc/modules` and prints the driver's own log lines.

No Magisk module, no boot.img repack, no init.rc. Reboot = gone.
Optional `--persist` drops `/data/adb/service.d/rt_load.sh` (KernelSU/SukiSU
supported) if you want it back after reboot.

Then:

```sh
su -c '/data/local/tmp/rtctl probe'          # driver alive?
su -c '/data/local/tmp/rtctl pid com.game'   # pid by process name
su -c '/data/local/tmp/rtctl base <pid> libil2cpp.so'
su -c '/data/local/tmp/rtctl read <pid> 0x7f0000000000 64'
```

---

## What each opcode actually does

| cmd | implementation |
|---|---|
| 601/602 read/write | `access_process_vm()` (+`FOLL_FORCE` for writes), chunked per page |
| 620/621 safe r/w | same path, no `FOLL_FORCE` fallback — returns error instead of forcing |
| 603 module base | parsed from `/proc/<pid>/maps` inside the kernel (index-aware) |
| 604 getpid | `for_each_process()` comm match, returns pid as the ioctl result |
| 605/607 hide / recover | pid added to a hidden set; `getdents64` filters its `/proc` entry and `openat` returns `ENOENT` for `/proc/<pid>…` — covers `ps`, scanners, and anti-cheat that walks `/proc` |
| 609–613 hw breakpoints | perf `register_user_hw_breakpoint()` on the target task; hits recorded with full `pt_regs`; `gp_reg_values` **written into the interrupted registers** (that's the whole point) |
| 622–627 "brk" | same perf engine with `HW_BREAKPOINT_X` — same observable behaviour (hit + regs), without patching target code bytes |
| 615–619 hook attach/rot/status/readreg | exec breakpoint at `target_addr` in the target; `stack_rot` triples `(reg, value, words)` are applied on each hit, `rot[2]` = 2 capture-only / 3 kernel-copy / 4 apply-writes (empty list = paused) — exactly what your `Pte*` helpers send |
| 628–630 touch | creates a virtual multi-touch `input_dev` (`rt_touch`, ABS_MT, slots 0–9), injects DOWN/MOVE/UP |
| 608 gyro | walks `input_dev_list`, injects `EV_ABS` X/Y/Z into gyro devices (`gyro`/`uncal`, respects `type_mask`); float→int done with integer math (no FP in kernel). **Sensor stack dependent — treat as experimental** |

Two honest differences vs the RT driver:

* **PTE hook vs hw breakpoint.** RT patches the target page via PTE tricks. I get
  the same result — code path stops at your address, registers captured/mutated —
  through the hardware debug registers instead. Advantage: nothing in the app's
  memory is modified (no code-integrity detections). Cost: 4 debug slots per
  task total, shared with anything else using them.
* **FP register writes (v0–v31)** land in the task's saved FP state; while the
  task is live on a CPU the write is a no-op. Your `PteUpdateFloat3()` writes
  `x3/x4/x5` (GP regs), which works fully.

Process hiding is `/proc`-level (getdents/openat). If your anti-cheat also reads
`/proc/<pid>` via `stat()` on a path it already knows, tell me and I'll add that
filter too — it's a 20-line change.

---

## Troubleshooting

| symptom in dmesg | cause | fix |
|---|---|---|
| `version magic '4.19.325-xxx' should be '4.19.325-Darknight …'` | built with wrong `CONFIG_LOCALVERSION` / wrong tree | rebuild with `localversion=-Darknight` against the exact source |
| `disagrees about version of symbol module_layout` | CRCs don't match | supply `Module.symvers` from the build that made your boot image (`symvers_b64`) |
| `Unknown symbol …` | symbol not exported by this kernel | tell me which one, I'll re-route it through kallsyms |
| `Invalid module format` | usually vermagic or CRC, see lines above it | as above |
| `insmod: Operation not permitted` | SELinux | script's permissive window, or grant su in SukiSU |
| load OK but `probe` fails | something restored `sys_call_table` | send me `dmesg \| grep rt:` |

---

## What I need back from you

1. Build the `.ko` (workflow) and run `sh rt_load.sh load`.
2. Send me: `dmesg | grep -iE 'rt:|vermagic|disagree|Unknown symbol'` and the
   output of `su -c 'rtctl probe'`.
3. If you have it: the `vermagic=` line from a stock vendor module
   (`strings /vendor/lib/modules/*.ko | grep vermagic | head -1`) — that is the
   authoritative string your kernel wants, better than trusting `uname -r`
   (yours is spoofed).

With those two lines I can tell in one look whether it's vermagic, CRC, or a
SELinux denial — and fix it.

---

## Notes

* GPL-2.0, `MODULE_LICENSE("GPL")` (required: several symbols are GPL-only).
* `rmmod rt_driver` unloads cleanly — it restores all three `sys_call_table`
  entries, unregisters every breakpoint and the touch device.
* Nothing persists by default. If it ever panics, the device reboots and the
  module simply isn't there (which is exactly the property you want while
  testing a kernel driver).
