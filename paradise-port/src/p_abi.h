/* SPDX-License-Identifier: GPL-2.0 */
/*
 * paradise ABI definitions (Linux 4.19.325 ARM64 Non-GKI port)
 *
 * Every ioctl number and argument layout below was recovered from
 * libparadise_api.a (paradise_api.o) disassembly and the paradise_api.h
 * static assertions of the official 5.10 module.  Do not reorder fields.
 */
#ifndef _P_ABI_H
#define _P_ABI_H

#include <linux/types.h>

/* ------------------------------------------------------------------ */
/* ioctl commands (type 0x57 core, 0x49 IPI)                           */
/* ------------------------------------------------------------------ */
#define P_IOC_READ             0xc0285709u
#define P_IOC_MODULE_BOUNDS    0xc120570au
#define P_IOC_GET_PID          0xc104570bu
#define P_IOC_WRITE            0xc028570cu
#define P_IOC_IS_ALIVE         0xc008570du
#define P_IOC_READ_BATCH       0xc020570eu
#define P_IOC_LIST_PROCESSES   0xc0185713u
#define P_IOC_GYRO_UPDATE      0xc0105715u
#define P_IOC_GYRO_PULSE       0xc0385716u
#define P_IOC_TOUCH_INIT2      0x8008571eu
#define P_IOC_TOUCH_EVENT      0x4018571fu
#define P_IOC_TOUCH_INIT3      0xc0105722u

/*
 * Official 5.10.252 touch commands (from its ioctl switch):
 *   0x4008571e do_touch_init    { u32 w; u32 h; }              8 bytes
 *   0x4010571f do_touch_event   { u32 slot; u32 x; u32 y; u32 state; }
 *   0xc0205720 do_touch_destroy no argument
 */
#define P_IOC_TOUCH_INIT       0x4008571eu
#define P_IOC_TOUCH_DESTROY    0xc0205720u

/*
 * Command words that exist in the official 5.10.252 module but are not part
 * of the libparadise_api.a wrapper table above.  They are dispatched in
 * addition to the lib table so panels built against the official driver work
 * unchanged.  Recovered from the 5.10.252 module's ioctl switch:
 *   0xc008570e -> do_hide_process(8)
 *   0xc2045716 -> do_hide_path(516)
 *   0x4010571f -> do_touch_event(16)   (older 16-byte form)
 *   0x80885721 -> touch_get_status(136)
 */
#define P_IOC_HIDE_PROCESS     0xc008570eu
#define P_IOC_HIDE_PATH        0xc2045716u
#define P_IOC_TOUCH_EVENT_16   0x4010571fu
#define P_IOC_TOUCH_STATUS     0x80885721u

#define P_HIDE_PROC_MAX        8
#define P_HIDE_PATH_MAX        8
#define P_HIDE_PATH_LEN        512

#define P_IOC_HWBP_SET         0xc1985728u
#define P_IOC_HWBP_REMOVE      0xc0045729u
#define P_IOC_HWBP_GET_CONFIG  0xc198572au
#define P_IOC_HWBP_GET_RECORDS 0xc018572bu
#define P_IOC_HWBP_SET_RECORD  0xc360572cu
#define P_IOC_HWBP_CLEAR_REC   0xc004572du

#define P_IOC_PTEBP_SET          0xc1985746u
#define P_IOC_PTEBP_REMOVE       0xc0045747u
#define P_IOC_PTEBP_GET_CONFIG   0xc1985748u
#define P_IOC_PTEBP_GET_RECORDS  0xc0185749u
#define P_IOC_PTEBP_SET_RECORD   0xc360574au
#define P_IOC_PTEBP_CLEAR_REC    0xc004574bu
#define P_IOC_PTEBP_GET_COORDS   0xc020574cu

#define P_IOC_CLONEBP_SET        0xc1985750u
#define P_IOC_CLONEBP_REMOVE     0xc0045751u
#define P_IOC_CLONEBP_GET_CONFIG 0xc1985752u
#define P_IOC_CLONEBP_GET_RECORDS 0xc0185753u
#define P_IOC_CLONEBP_SET_RECORD 0xc3605754u
#define P_IOC_CLONEBP_CLEAR_REC  0xc0045755u

#define P_IOC_GET_ELF0         0xc0105738u
#define P_IOC_GET_TPIDR        0xc0105739u
#define P_IOC_GET_PACGA        0xc020573au
#define P_IOC_GET_PACIA        0xc020573bu
#define P_IOC_BIND_PACGA       0xc008573cu

#define P_IOC_UDP_INIT         0x4010575au
#define P_IOC_UDP_STOP         0x0000575cu
#define P_IOC_UDP_BIND_FD      0xc030575du
#define P_IOC_UDP_READ         0xc040575eu

#define P_IOC_IPI_READ_REGS      0xc1204901u
#define P_IOC_IPI_WRITE          0xc0284902u
#define P_IOC_IPI_SAMPLE_START   0x40104903u
#define P_IOC_IPI_SAMPLE_STOP    0x00004904u
#define P_IOC_IPI_SAMPLE_FETCH   0xc0184905u
#define P_IOC_IPI_READ_FP_REGS   0xc3404906u
#define P_IOC_IPI_SAMPLE_STATS   0x80484907u
#define P_IOC_IPI_WRITE_QREG     0xc0204908u

/* ------------------------------------------------------------------ */
/* constants                                                           */
/* ------------------------------------------------------------------ */
#define P_MAX_BATCH_READ        256u
#define P_BATCH_DATA_SIZE       (32u * 1024u)

#define P_GYRO_MASK_GYRO        (1u << 0)
#define P_GYRO_MASK_UNCAL       (1u << 1)
#define P_GYRO_MASK_ALL         (P_GYRO_MASK_GYRO | P_GYRO_MASK_UNCAL)

#define P_GYRO_PULSE_SUBMIT     0u
#define P_GYRO_PULSE_CANCEL     1u
#define P_GYRO_PULSE_QUERY      2u
#define P_GYRO_PULSE_ACTIVE     1u
#define P_GYRO_PULSE_COMPLETED  2u
#define P_GYRO_PULSE_CANCELLED  3u
#define P_GYRO_PULSE_TIMED_OUT  4u
#define P_GYRO_PULSE_FAILED     5u

#define P_TOUCH_BACKEND_EVDEV       0u
#define P_TOUCH_BACKEND_EVDEV_V2    1u
#define P_TOUCH_BACKEND_EVENT_POOL  2u

#define P_BP_OP_NONE            0x0
#define P_BP_OP_READ            0x1
#define P_BP_OP_WRITE           0x2
#define P_BP_MAX_POINTS         16
#define P_BP_MAX_RECORDS        256

#define P_BP_EMPTY              0
#define P_BP_READ               1
#define P_BP_WRITE              2
#define P_BP_READ_WRITE         3
#define P_BP_EXECUTE            4

#define P_BP_MAIN_THREAD        0
#define P_BP_OTHER_THREADS      1
#define P_BP_ALL_THREADS        2

#define P_PTEBP_MAX_COORD_SAMPLES 2048u
#define P_PTEBP_COORD_X0_Q0_Q1_Q2        (1u << 0)
#define P_PTEBP_COORD_X20_XY_X8_Z_X9     (1u << 1)
#define P_PTEBP_COORD_X19_XY_X9_Z_X8     (1u << 2)
#define P_PTEBP_COORD_X19_Q0_Q1_Q2       (1u << 3)
#define P_PTEBP_COORD_X22_XY_X8_Z_X10    (1u << 4)

#define P_IPI_SAMPLE_DEFAULT_INTERVAL_US 8333u
#define P_IPI_SAMPLE_MAX_CAPACITY 4096u

#define P_UDP_MAX_PAYLOAD       2048u
#define P_UDP_READ_MAX          32u
#define P_UDP_F_TRUNC           (1u << 0)
#define P_UDP_BIND_VERSION      1u
#define P_UDP_READ_VERSION      1u
#define P_UDP_STATE_RUNNING     (1u << 0)
#define P_UDP_STATE_EXACT_BOUND (1u << 1)

#define P_IPI_FP_SOURCE_MEMORY        0u
#define P_IPI_FP_SOURCE_HARDWARE      1u
#define P_IPI_FP_SOURCE_UNSUPPORTED   2u

/* ------------------------------------------------------------------ */
/* user visible structures (must match paradise_api.h byte for byte)   */
/* ------------------------------------------------------------------ */
typedef struct {
	__u64 lo;
	__u64 hi;
} __attribute__((aligned(16))) p_u128;

struct p_bp_record {
	__u8  mask[18];
	__u64 hit_count;
	__u64 pc;
	__u64 lr;
	__u64 sp;
	__u64 orig_x0;
	__s32 syscallno;
	__u32 syscallno_padding;
	__u64 pstate;
	__u64 x[30];                /* x0 .. x29 */
	__u32 fpcr;                 /* offset 320: official record carries FPCR first */
	__u32 fpsr;                 /* offset 324: official record carries FPSR second */
	p_u128 q[32];
};

/*
 * Breakpoint record mask layout (verified against the official 5.10.252
 * module's record read/write routine):
 *
 *   2 bits per field, field N lives in mask[N >> 2] at bit (N & 3) * 2
 *   opcode: 0 = none, 1 = read (live -> record), 2 = write (record -> live)
 *
 *   field  0      PC
 *   field  1      (unused)
 *   field  2      X30 / LR
 *   field  3      SP
 *   field  4      orig_x0        (read only on 4.19: no pt_regs field)
 *   field  5      syscallno      (read only on 4.19: no pt_regs field)
 *   field  6      PSTATE
 *   field  7..36  X0 .. X29
 *   field  37     FPCR
 *   field  38     FPSR
 *   field  39..70 Q0 .. Q31
 */
#define P_BP_MASK_FIELDS	71

#define P_BP_MFIELD_PC		0
#define P_BP_MFIELD_LR		2
#define P_BP_MFIELD_SP		3
#define P_BP_MFIELD_ORIG_X0	4
#define P_BP_MFIELD_SYSCALLNO	5
#define P_BP_MFIELD_PSTATE	6
#define P_BP_MFIELD_X0		7
#define P_BP_MFIELD_FPCR	37
#define P_BP_MFIELD_FPSR	38
#define P_BP_MFIELD_Q0		39

struct p_bp_point {
	__u64 address;
	__u32 type;
	__u32 length;
	__u32 scope;
	__u32 reserved;
};

struct p_bp_config {
	__s32 tgid;
	__u32 point_count;
	__u64 num_brps;
	__u64 num_wrps;
	struct p_bp_point points[P_BP_MAX_POINTS];
};

struct p_bp_set_req {
	__u32 tgid;
	__u32 point_count;
	struct p_bp_point points[P_BP_MAX_POINTS];
	__u8  tail[16];
};

struct p_bp_records_req {
	__u32 point_index;
	__u32 start_index;
	__u32 capacity;
	__u32 count;
	__u64 records;
};

struct p_bp_set_record_req {
	__u32 point_index;
	__u32 record_index;
	__u64 pad;
	struct p_bp_record record;
};

struct p_bp_clear_req {
	__s32 point_index;
};

struct p_ptebp_coord_sample {
	__u64 sequence;
	__u64 hit_count;
	__u64 pc;
	__u64 component;
	__u32 x_bits;
	__u32 y_bits;
	__u32 z_bits;
	__u32 reserved;
};

struct p_ptebp_coord_req {
	__u64 after_sequence;
	__u64 newest_sequence;
	__u32 capacity;
	__u32 count;
	__u64 samples;
};

struct p_ipi_regs {
	__u64 x[31];
	__u64 sp;
	__u64 pc;
	__u64 pstate;
	__u32 valid;
	__u32 is_user;
};

struct p_ipi_fp_regs {
	struct p_ipi_regs gp;
	__u8  q_pad[8];
	__u8  q[32][16];
	__u32 fpsr;
	__u32 fpcr;
	__u64 timestamp_ns;
	__u32 valid;
	__u32 fp_source;
};

struct p_ipi_stats {
	__u64 attempts;
	__u64 valid;
	__u64 not_running;
	__u64 invalid;
	__u64 send_errors;
	__u64 coalesced;
	__u64 overwritten;
	__u32 tid;
	__u32 running;
	__u32 capacity;
	__u32 buffered;
};

struct p_udp_packet {
	__u64 seq;
	__u64 ts_ns;
	__u32 src_ip;
	__u32 dst_ip;
	__u16 src_port;
	__u16 dst_port;
	__u16 payload_len;
	__u16 flags;
	__u32 sock_uid;
	__u32 reserved;
	__u8  payload[P_UDP_MAX_PAYLOAD];
};

struct p_udp_bind_req {
	__u32 version;
	__s32 pid;
	__s32 target_fd;
	__u32 flags;
	__u64 out_generation;
	__u64 out_cutover_ns;
	__u64 reserved[2];
};

struct p_udp_read_req {
	__u32 version;
	__u32 reserved;
	__u64 buf;
	__u32 max_count;
	__u32 out_count;
	__u64 overflow;
	__u64 captured;
	__u64 generation;
	__u64 cutover_ns;
	__u32 out_flags;
	__u32 reserved2;
};

struct p_udp_init_req {
	__u32 pid;
	__u32 reserved0;
	__u16 min_payload;
	__u16 max_payload;
	__u32 reserved1;
};

struct p_gyro_pulse_result {
	__u64 sequence;
	__u32 status;
	__s32 error;
	__u64 executed_x_bits;  /* double */
	__u64 executed_y_bits;  /* double */
};

struct p_gyro_pulse_req {
	__u64 sequence;
	__u32 op;
	__u32 status;
	float x_rad;
	float y_rad;
	float max_rate;
	__u32 timeout_ms;
	__u32 type_mask;
	__s32 error;
	__u64 executed_x_bits;
	__u64 executed_y_bits;
};

struct p_gyro_update_req {
	__u32 enable;
	__u32 type_mask;
	float x;
	float y;
};

/* --- memory / process --- */
struct p_read_req {
	__u32 pid;
	__u32 pad;
	__u64 addr;
	__u64 buf;
	__u64 size;
};

struct p_write_req {
	__u32 pid;
	__u32 pad;
	__u64 buf;
	__u64 addr;
	__u64 size;
};

struct p_batch_item {
	__u64 addr;
	__u32 size;
	__u32 pad;
};

struct p_batch_req {
	__u32 pid;
	__u32 count;
	__u64 items;
	__u64 buf;
	__u64 len;
};

struct p_pid_req {
	__u32 pid;
	char  name[256];
};

struct p_module_req {
	__u32 pid;
	char  name[256];
	__u32 pad;
	__u64 base;
	__u64 end;
	__u64 reserved;
};

struct p_alive_req {
	__u32 pid;
	__u32 alive;
};

struct p_list_proc_req {
	__u64 bitmap;
	__u64 bitmap_size;
	__u64 process_count;
};

struct p_tid_ptr_req {
	__u32 tid;
	__u32 pad;
	__u64 value;
};

struct p_pac_key_req {
	__u32 tid;
	__u32 pad;
	__u64 lo;
	__u64 hi;
	__u32 algo;
	__u32 pad2;
};

struct p_bind_key_req {
	__u32 tid;
	__u32 target_tid;
};

/* --- touch --- */
/* Official 5.10 init (0x4008571e): screen dimensions. */
struct p_touch_init_req {
	__u32 w;
	__u32 h;
};

struct p_touch_init2_req {
	__u32 max_x;
	__u32 max_y;
};

struct p_touch_init3_req {
	__u32 backend;
	__u32 pad;
	__u32 max_x;
	__u32 max_y;
};

struct p_touch_event_req {
	__u64 cmd;
	__u32 x;
	__u32 y;
	__u32 mask;
	__u32 pad;
};

/*
 * Official 5.10 16-byte touch event form (0x4010571f), layout recovered from
 * do_touch_event(): slot index (0..9), x, y, state (0 = release, !=0 = down).
 */
struct p_touch_event16_req {
	__u32 slot;
	__u32 x;
	__u32 y;
	__u32 state;
};

/* P_IOC_HIDE_PROCESS (0xc008570e): enable != 0 hides, 0 unhides. */
struct p_hide_process_req {
	__u32 pid;
	__u32 enable;
};

/* P_IOC_HIDE_PATH (0xc2045716): enable != 0 hides, 0 unhides. */
struct p_hide_path_req {
	char path[P_HIDE_PATH_LEN];
	__u32 enable;
};

/* P_IOC_TOUCH_STATUS (0x80885721): opaque 136-byte status block. */
struct p_touch_status {
	u8 raw[136];
};

/* --- IPI --- */
struct p_ipi_read_regs_req {
	__u32 tid;
	__u32 pad;
	struct p_ipi_regs regs;
};

struct p_ipi_read_fp_req {
	__u32 tid;
	__u32 pad;
	struct p_ipi_fp_regs fp;
};

struct p_ipi_write_req {
	__u32 tid;
	__u32 op;          /* 1 = gp reg, 2 = pc */
	__u32 reg_idx;
	__u32 pad;
	__u64 value;
	__u64 target_pc;
	__u32 status;
	__u32 pad2;
};

struct p_ipi_write_qreg_req {
	__u32 tid;
	__u32 reg_idx;
	__u8  value[16];
	__u32 status;
	__u32 pad;
};

struct p_ipi_sample_start_req {
	__u32 tid;
	__u32 interval_us;
	__u32 jitter_pct;
	__u32 max_samples;
};

struct p_ipi_fetch_req {
	__u64 out;
	__u32 capacity;
	__u32 fetched;
	__u32 dropped;
	__u32 pad;
};

#define P_ASSERT_SIZE(t, n) \
	typedef char p_assert_size_##t[(sizeof(struct t) == (n)) ? 1 : -1]
#define P_ASSERT_OFF(t, f, n) \
	typedef char p_assert_off_##t##_##f[ \
		(__builtin_offsetof(struct t, f) == (n)) ? 1 : -1]

P_ASSERT_SIZE(p_bp_record, 848);
P_ASSERT_SIZE(p_bp_point, 24);
P_ASSERT_SIZE(p_bp_config, 408);
P_ASSERT_SIZE(p_bp_set_req, 408);
P_ASSERT_SIZE(p_bp_records_req, 24);
P_ASSERT_SIZE(p_bp_set_record_req, 864);
P_ASSERT_SIZE(p_ptebp_coord_sample, 48);
P_ASSERT_SIZE(p_ptebp_coord_req, 32);
P_ASSERT_SIZE(p_ipi_regs, 280);
P_ASSERT_SIZE(p_ipi_fp_regs, 824);
P_ASSERT_SIZE(p_ipi_stats, 72);
P_ASSERT_SIZE(p_udp_packet, 2088);
P_ASSERT_SIZE(p_udp_bind_req, 48);
P_ASSERT_SIZE(p_udp_read_req, 64);
P_ASSERT_SIZE(p_udp_init_req, 16);
P_ASSERT_SIZE(p_read_req, 32);
P_ASSERT_SIZE(p_write_req, 32);
P_ASSERT_SIZE(p_batch_req, 32);
P_ASSERT_SIZE(p_pid_req, 260);
P_ASSERT_SIZE(p_module_req, 288);
P_ASSERT_SIZE(p_list_proc_req, 24);
P_ASSERT_SIZE(p_pac_key_req, 32);
P_ASSERT_SIZE(p_touch_event_req, 24);
P_ASSERT_SIZE(p_touch_event16_req, 16);
P_ASSERT_SIZE(p_touch_init_req, 8);
P_ASSERT_OFF(p_touch_event16_req, state, 12);
P_ASSERT_SIZE(p_hide_process_req, 8);
P_ASSERT_SIZE(p_hide_path_req, 516);
P_ASSERT_SIZE(p_touch_status, 136);
P_ASSERT_SIZE(p_touch_init3_req, 16);
P_ASSERT_SIZE(p_ipi_read_regs_req, 288);
P_ASSERT_SIZE(p_ipi_read_fp_req, 832);
P_ASSERT_SIZE(p_ipi_write_req, 40);
P_ASSERT_SIZE(p_ipi_write_qreg_req, 32);
P_ASSERT_SIZE(p_ipi_fetch_req, 24);
P_ASSERT_SIZE(p_gyro_pulse_req, 56);

P_ASSERT_OFF(p_bp_record, syscallno, 64);
P_ASSERT_OFF(p_bp_record, pstate, 72);
P_ASSERT_OFF(p_bp_record, q, 336);
P_ASSERT_OFF(p_bp_config, points, 24);
P_ASSERT_OFF(p_udp_packet, payload, 40);
P_ASSERT_OFF(p_ipi_fp_regs, q, 288);
P_ASSERT_OFF(p_ipi_fp_regs, fpsr, 800);
P_ASSERT_OFF(p_ipi_fp_regs, timestamp_ns, 808);
P_ASSERT_OFF(p_ipi_fp_regs, valid, 816);
P_ASSERT_OFF(p_ipi_stats, tid, 56);

#endif /* _P_ABI_H */
