/* SPDX-License-Identifier: GPL-2.0 */
/*
 * paradise — touch state shared between the ioctl side (p_touch.c) and the
 * evdev read() proxy (p_touch_proxy.c).
 *
 * The slot layout below is byte-for-byte the 0x14-byte record the official
 * 5.10.252 module keeps (10 of them, 0xc8 bytes):
 *
 *   +0x00 u8  down      (finger currently down)
 *   +0x01 u8  used      (slot allocated)
 *   +0x02 u16 pad
 *   +0x04 s32 tid       (tracking id, -1 when free; injected = 0x29a + slot)
 *   +0x08 s32 x
 *   +0x0c s32 y
 *   +0x10 u8  updated   (dirty -> re-emit on the next proxied read)
 *   +0x11 u8  pad[3]
 */
#ifndef _P_TOUCH_H
#define _P_TOUCH_H

#include <linux/types.h>
#include <linux/input.h>
#include <linux/mutex.h>

#define P_TOUCH_SLOTS		10
#define P_TOUCH_TID_BASE	0x29a	/* 666: injected tracking ids start here */
#define P_TOUCH_READER_UID	1000u	/* AID_SYSTEM: the InputReader */

struct p_touch_slot {
	u8 down;
	u8 used;
	u16 pad0;
	s32 tid;
	s32 x;
	s32 y;
	u8 updated;
	u8 pad1[3];
};

/* Device capability bits the synthesised stream is gated on (5.10 order). */
struct p_touch_caps {
	u8 slot;	/* ABS_MT_SLOT */
	u8 tid;		/* ABS_MT_TRACKING_ID */
	u8 major;	/* ABS_MT_TOUCH_MAJOR */
	u8 pressure;	/* ABS_MT_PRESSURE */
	u8 btn_touch;	/* BTN_TOUCH */
	u8 btn_finger;	/* BTN_TOOL_FINGER */
};

/*
 * The 136-byte (0x88) status block handed back by ioctl 0x80885721.  Field
 * offsets match the 5.10.252 .bss layout exactly:
 *
 *   0x00 u32 active      0x04 u32 reader uid (1000)
 *   0x08 char devpath[64]  0x48 char comm[16]
 *   0x58 s32 xmin  0x5c s32 xmax  0x60 s32 ymin  0x64 s32 ymax
 *   0x68 u32 cap_slot  0x6c u32 cap_tid  0x70 u32 cap_btn_touch
 *   0x74 u32 0
 */
struct p_touch_state {
	struct mutex lock;
	u32 active;
	u32 uid;
	char devpath[64];
	char comm[16];
	s32 xmin;
	s32 xmax;
	s32 ymin;
	s32 ymax;
	struct p_touch_caps caps;
	u32 scr_a;		/* min(screen_w, screen_h) */
	u32 scr_b;		/* max(screen_w, screen_h) */
	struct input_dev *dev;
	dev_t rdev;
	struct p_touch_slot slots[P_TOUCH_SLOTS];
	u32 finger_down;
};

struct p_touch_state *p_touch_state_get(void);

/* called from the proxied read() under p_touch_state_get()->lock */
void p_touch_ingest(const void *buf, size_t len);
u32 p_touch_synthesize(void *out, u32 max_events);

/* p_touch_proxy.c */
int p_touch_proxy_init(void);
void p_touch_proxy_exit(void);
void p_touch_proxy_arm(void);

#endif /* _P_TOUCH_H */
