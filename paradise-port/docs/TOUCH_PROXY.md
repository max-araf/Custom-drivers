# paradise 5.10.252 — touch subsystem reverse engineering (for the 4.19 port)

Reference: the ELF embedded in `5.10.ko.sh`
(`vermagic=5.10.252-dirty SMP preempt mod_unload modversions aarch64`, 327 480
bytes, not stripped, 153 text symbols).  Addresses below are `.text`-relative.

## Symbol map (touch)

| addr | symbol |
|---|---|
| 0x241b4 | `do_touch_init` |
| 0x245c8 | `touch_stop_read_workfn` |
| 0x24610 | `touch_read_pre_handler` |
| 0x24ab0 | `touch_read_proxy` |
| 0x25474 | `do_touch_event` |
| 0x25908 | `do_touch_get_status` |
| 0x259d8 | `do_touch_destroy` |
| 0x25a30 | `touch_release_all` |
| 0x25b8c | `paradise_touch_exit` |

Writable state (`.bss` + module base):
`0x100` scr_min / `0x104` scr_max · `0x108` lock-init flag · `0x10c` slot[10]
(0x14 bytes each, 0xc8 total) · `0x1d4` "any finger" · `0x1d8` proxy-installed
flag · `0x1d9` kprobe-installed flag · `0x1da` work-init flag · `0x1e0` work
(`touch_stop_read_workfn`) · `0x210` `struct kprobe` · `0x298` status block
(0x88) · `0x320` copied `file_operations` (0x120) · `0x440` original read
pointer · `0x448` `input_dev *` · `0x450` 6 capability bytes ·
`0x458` 0x1800 input copy · `0x1c58` 0x1808 output buffer · `0x3458` output
event count · `0x3460` "finger reported down" flag.

`struct mutex` at `.data+0x3c0` guards the slot table.

## Slot record (0x14 bytes)

```
+0x00 u8  down       finger is down
+0x01 u8  used       slot allocated (tid > 0x299 when parsed from real events)
+0x02 u16 pad
+0x04 s32 tid        -1 free; injected value = 0x29a + slot_index (666+n)
+0x08 s32 x          scaled abs coordinate
+0x0c s32 y
+0x10 u8  updated    dirty -> (re)emitted on the next proxied read
+0x11 u8  pad[3]
```

## ioctl switch (relevant entries)

| cmd | size | handler |
|---|---|---|
| `0x4008571e` | 8 | `do_touch_init` — `{u32 w; u32 h;}` |
| `0x4010571f` | 16 | `do_touch_event` — `{u32 slot; u32 x; u32 y; u32 state;}` |
| `0x80885721` | 136 | status copy-out (memcpy 0x88 from `.bss+0x298`) |
| `0xc0205720` | – | `do_touch_destroy` (release all, scr=0) |

Not present in the 5.10 switch: `0x4018571f`, `0xc0105722` (older command
words).  The 4.19 port keeps them as aliases.

## `do_touch_init`
* copies 8 bytes, rejects `< 2`;
* stores `min(w,h)` at `.bss+0x100`, `max(w,h)` at `.bss+0x104`;
* clears the slot table (`tid = -1`), `.bss+0x1d4 = 0`;
* initialises the work item if needed and `register_kprobe()` on
  `"__arm64_sys_read"` with `pre_handler = touch_read_pre_handler`;
* on failure clears the screen dims and returns the kprobe error.

## `touch_read_pre_handler`
1. `a0 = regs->regs[0]` (the wrapper's pt_regs pointer) → `fd = *(u32 *)a0`
   (this is why the hook reads the pt_regs the wrapper got, exactly like
   `reboot_handler_pre`).
2. `fget(fd)`; bail on NULL/ERR.
3. `uid = current->cred->uid` must be **1000** (AID_SYSTEM / InputReader).
4. file must be an evdev node whose `d_path()` starts with
   `/dev/input/event` (16-byte `strncmp`).
5. input device must have `EV_ABS`, `ABS_MT_SLOT`, `ABS_MT_POSITION_X`,
   `ABS_MT_POSITION_Y`, `ABS_MT_TRACKING_ID` and (`BTN_TOUCH` or
   `BTN_TOOL_FINGER`) — otherwise `rate-limited "reject reason=caps"` /
   `"reject reason=btn_touch"`.
6. if the proxy was already installed → `queue_work(touch_stop_read_workfn)`.
7. otherwise: `memcpy` of the file's `file_operations` (0x120) into `.bss+0x320`,
   `->read = touch_read_proxy` (via the CFI jump table entry), store original
   `->read` at `.bss+0x440`, patch `file->f_op`, store `input_dev*` and the 6
   capability bits (`ABS_MT_SLOT`, `ABS_MT_TRACKING_ID`, `ABS_MT_TOUCH_MAJOR`,
   `ABS_MT_PRESSURE`, `BTN_TOUCH`, `BTN_TOOL_FINGER`), fill the status block
   (`active=1`, `uid=1000`, `devpath`, `comm`, abs min/max, caps) and
   `queue_work(touch_stop_read_workfn)` → `unregister_kprobe`.

## `touch_read_proxy`
```
ret = orig_read(file, ubuf, count, ppos);
if (ret < 1 || ret % 24 || ret > 0x1800) return ret;
memcpy(in, ubuf, ret);           /* copy_from_user */
ingest(in, ret);                 /* fold real events into the slot table */
n = synth(out);                  /* rebuild the whole stream */
copy_to_user(ubuf, out, n*24);
return n*24;
```
Ingest: only `EV_ABS`; `ABS_MT_SLOT` sets the current slot (value < 10);
`ABS_MT_POSITION_X` → `slot.x` and forces `down=1`; `ABS_MT_POSITION_Y` →
`slot.y`; `ABS_MT_TRACKING_ID` → `tid=value`,
`used = (value > 0x299)`, `down = (value >= 0)`; all set `updated=1`.

Synth per slot with `updated`:
* if `cap.slot`: `EV_ABS ABS_MT_SLOT = i`
* down: `TRACKING_ID=tid` (cap), `TOUCH_MAJOR=2` (cap), `PRESSURE=1` (cap),
  `EV_KEY BTN_TOUCH=1` (cap), `EV_KEY BTN_TOOL_FINGER=1` (cap, once),
  `POSITION_X`, `POSITION_Y`, `SYN_REPORT`
* up: `TOUCH_MAJOR=0`, `PRESSURE=0`, `TRACKING_ID=-1` (each if cap)
* clears `updated`
* after the loop: if nothing down and the "finger down" flag was set, emit
  `BTN_TOUCH=0` / `BTN_TOOL_FINGER=0`; always finish with `SYN_REPORT`.
All emitted events carry the 16-byte timestamp of the first real event.

## `do_touch_event` (16 bytes)
* `slot > 9` → `-EINVAL`.
* `state == 0`: if `down` or `tid != -1` → `down=0, used=1, tid=-1, updated=1`
  then `input_event(dev, EV_SYN, 1, 0)` + `input_event(dev, EV_SYN, 0, 0)`
  (wake-up kick for the blocked reader).
* `state != 0`: requires `status.active` (proxy installed) and
  `scr >= 2`, `xmax > xmin`, `ymax > ymin`; scales:
  `q = span / screen; out = lo + (q >= 1 ? q*v : (span*v + screen/2)/screen)`
  clamped to `[lo,hi]`; sets `down=1, used=1, tid=0x29a+slot, x, y, updated=1`
  and kicks the reader the same way.

## Status block (`0x80885721`, 136 bytes)
```
0x00 u32 active        0x04 u32 reader_uid (1000)
0x08 char devpath[64]  0x48 char comm[16]
0x58 s32 xmin  0x5c s32 xmax  0x60 s32 ymin  0x64 s32 ymax
0x68 u32 cap_slot  0x6c u32 cap_tid  0x70 u32 cap_btn_touch  0x74 u32 0
```
