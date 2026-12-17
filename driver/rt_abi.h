/* SPDX-License-Identifier: GPL-2.0 */
/*
 * rt_abi.h - kernel-side mirror of the RT userspace ABI (kernel.h).
 *
 * Every struct here must stay byte-identical to the userspace one, because the
 * loader passes them straight through ioctl().  Sizes are validated with
 * BUILD_BUG_ON() in rt_init(), so a layout drift breaks the build instead of
 * silently corrupting the target process.
 *
 * float fields are carried as __u32 bit patterns on purpose: the kernel never
 * evaluates them, it only copies them into/out of target registers.
 */
#ifndef _RT_ABI_H
#define _RT_ABI_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdint.h>
typedef int32_t  __s32;
typedef uint32_t __u32;
typedef int64_t  __s64;
typedef uint64_t __u64;
typedef uint16_t __u16;
typedef int16_t  __s16;
typedef uint8_t  __u8;
#endif

/* ---- opcodes (identical to kernel.h) ---- */
#define OP_CMD_READ                 601
#define OP_CMD_WRITE                602
#define OP_CMD_BASE                 603
#define OP_CMD_GETPID               604
#define OP_CMD_HIDE_PROCESS         605
#define OP_CMD_UN_HOOK              606
#define OP_CMD_RECOVER_PROCESS      607
#define OP_CMD_GYRO                 608
#define OP_CMD_HWBP_ADD             609
#define OP_CMD_HWBP_GET_HITS        610
#define OP_CMD_HWBP_ENABLE          611
#define OP_CMD_HWBP_CLEAR           612
#define OP_CMD_HWBP_DISABLE         613
#define OP_CMD_UPDATE_TRACKING      614
#define OP_CMD_HOOK_ATTACH          615
#define OP_CMD_HOOK_DETACH          616
#define OP_CMD_HOOK_SET_ROT         617
#define OP_CMD_HOOK_STATUS          618
#define OP_CMD_HOOK_READREG         619
#define OP_CMD_READ_SAFE            620
#define OP_CMD_WRITE_SAFE           621
#define OP_CMD_BRK_ADD              622
#define OP_CMD_BRK_GET_HITS         623
#define OP_CMD_BRK_ENABLE           624
#define OP_CMD_BRK_CLEAR            625
#define OP_CMD_BRK_DISABLE          626
#define OP_CMD_BRK_UPDATE_TRACKING  627
#define OP_CMD_TOUCH_INIT           628
#define OP_CMD_TOUCH_EVENT          629
#define OP_CMD_TOUCH_DESTROY        630

#define RT_CMD_MIN OP_CMD_READ
#define RT_CMD_MAX OP_CMD_TOUCH_DESTROY

#define MAX_MODIFY_REGS     10
#define BRK_MAX_HIT_RECORDS 16
#define STACK_ROT_MAX       12

#define HW_BP_TYPE_R    1
#define HW_BP_TYPE_W    2
#define HW_BP_TYPE_RW   3
#define HW_BP_TYPE_X    4
#define BRK_BP_TYPE_X   4

#define GYRO_MASK_GYRO  (1u << 0)
#define GYRO_MASK_UNCAL (1u << 1)
#define GYRO_MASK_ALL   (GYRO_MASK_GYRO | GYRO_MASK_UNCAL)

#define NB9_TOUCH_SLOTS 10
#define NB9_TOUCH_MASK  ((1U << NB9_TOUCH_SLOTS) - 1U)

/* rot[2] modes used by the userspace Pte* helpers */
#define RT_ROT_MODE_APPLY   4   /* apply stack_rot write list (empty == paused) */
#define RT_ROT_MODE_CAPTURE 2   /* capture only */
#define RT_ROT_MODE_KCOPY   3   /* capture + copy bytes out of the target       */

struct rt_regs_info {
	__u64 regs[31];
	__u64 sp;
	__u64 pc;
	__u64 pstate;
};

struct rt_tracking_data {
	__u8  is_active;
	__u8  _pad0[7];
	__u64 bp_addr;
	__u32 x, y, z;          /* float bits */
	__u32 _pad1;
};

struct rt_bp_info {                 /* HW_BP_INFO / BRK_BP_INFO - 360 bytes */
	__s32 pid;
	__u32 _pad0;
	__u64 addr;
	__s32 type;
	__s32 len;
	__u8  is_write_gp_regs;
	__u8  _pad1[3];
	__s32 gp_reg_count;
	__s32 gp_reg_indices[MAX_MODIFY_REGS];
	__u64 gp_reg_values[MAX_MODIFY_REGS];
	__u8  is_write_fp_regs;
	__u8  _pad2[3];
	__s32 fp_reg_count;
	__s32 fp_reg_indices[MAX_MODIFY_REGS];
	__u64 fp_reg_values[MAX_MODIFY_REGS][2];
};

struct rt_hit_item {                /* HWBP_HIT_ITEM / BRK_HIT_ITEM - 296 */
	__s32 task_id;
	__u32 _pad0;
	__u64 hit_addr;
	__u64 hit_time;
	struct rt_regs_info regs_info;
};

struct rt_hit_args {                /* HWBP_HIT_ARGS / BRK_HIT_ARGS - 32 */
	__s32 pid;
	__u32 _pad0;
	__u64 addr;
	void *out_buf;
	__s32 out_len;
	__s32 real_count;
};

struct rt_copy_memory {             /* COPY_MEMORY - 32 */
	__s32 pid;
	__u32 _pad0;
	__u64 addr;
	void *buffer;
	__u64 size;
};

struct rt_module_base {             /* MODULE_BASE - 32 */
	__s32 pid;
	__u32 _pad0;
	char *name;
	__u64 base;
	__s16 index;
	__u8  _pad1[6];
};

struct rt_hook_attach {             /* HOOK_ATTACH - 16 */
	__s32 pid;
	__u32 _pad0;
	__u64 target_addr;
};

struct rt_hook_set_rot {            /* HOOK_SET_ROT - 68 */
	__u32 rot[3];
	__u32 stack_rot[STACK_ROT_MAX];
	__u32 stack_count;
	__u32 stack_offset;
};

struct rt_hook_status {             /* HOOK_STATUS - 72 */
	__u8  active;
	__u8  armed;
	__u16 _pad0;
	__s32 pid;
	__u64 vaddr;
	__u64 target_addr;
	__u32 rot[3];
	__u32 stack_rot[3];
	__u32 stack_count;
	__u32 stack_offset;
	__u64 hit_count;
	__u64 captured_x0;
};

struct rt_hook_read_reg {           /* HOOK_READ_REG - 24 */
	__u32 reg_idx;
	__u32 _pad0;
	__u64 value;
	__u64 hit_count;
};

struct rt_gyro_cmd {                /* gyro_config_cmd - 20 */
	__s32 enable;
	__u32 type_mask;
	__u32 x, y, z;          /* float bits */
};

struct rt_touch_init {              /* touch_init - 8 */
	__s32 max_x;
	__s32 max_y;
};

struct rt_touch_event {             /* touch_event - 16 */
	__u32 command;
	__u32 x;
	__u32 y;
	__u16 slot_mask;
	__u16 reserved;
};

/* touch commands */
#define RT_TOUCH_DOWN 1
#define RT_TOUCH_MOVE 2
#define RT_TOUCH_UP   3

#endif /* _RT_ABI_H */
