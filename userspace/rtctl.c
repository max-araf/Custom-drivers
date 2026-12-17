// SPDX-License-Identifier: GPL-2.0
/*
 * rtctl - tiny userspace client for rt_driver.
 *
 * Speaks the RT ABI directly: ioctl(0, cmd, arg).  Nothing is opened, because
 * the driver dispatches on the ioctl syscall itself and ignores the fd.
 *
 * Build (static, runs on aarch64 Android):
 *   zig cc -target aarch64-linux-musl -static -O2 -o rtctl rtctl.c
 *   aarch64-linux-gnu-gcc -static -O2 -o rtctl rtctl.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/types.h>

#include "../driver/rt_abi.h"

static int rt_call(unsigned long cmd, void *arg)
{
	return ioctl(0, cmd, arg);
}

static int cmd_probe(void)
{
	struct rt_hook_status st;

	memset(&st, 0, sizeof(st));
	if (rt_call(OP_CMD_HOOK_STATUS, &st) != 0) {
		printf("driver: NOT loaded (errno=%d %s)\n", errno, strerror(errno));
		return 1;
	}
	printf("driver: loaded\n");
	printf("  hook active=%u armed=%u pid=%d target=0x%llx hits=%llu\n",
	       st.active, st.armed, st.pid,
	       (unsigned long long)st.target_addr,
	       (unsigned long long)st.hit_count);
	return 0;
}

static int cmd_pid(const char *comm)
{
	int pid = rt_call(OP_CMD_GETPID, (void *)comm);

	if (pid <= 0) {
		printf("no process named '%s'\n", comm);
		return 1;
	}
	printf("%d\n", pid);
	return 0;
}

static int cmd_base(int pid, const char *name, int index)
{
	struct rt_module_base mb;

	memset(&mb, 0, sizeof(mb));
	mb.pid = pid;
	mb.name = (char *)name;
	mb.index = (short)index;

	if (rt_call(OP_CMD_BASE, &mb) != 0) {
		printf("BASE failed: %s\n", strerror(errno));
		return 1;
	}
	printf("0x%llx\n", (unsigned long long)mb.base);
	return mb.base ? 0 : 1;
}

static int cmd_read(int pid, unsigned long long addr, size_t len)
{
	struct rt_copy_memory cm;
	unsigned char *buf = calloc(1, len);
	size_t i;

	if (!buf)
		return 1;

	memset(&cm, 0, sizeof(cm));
	cm.pid = pid;
	cm.addr = addr;
	cm.buffer = buf;
	cm.size = len;

	if (rt_call(OP_CMD_READ, &cm) != 0) {
		printf("READ failed: %s\n", strerror(errno));
		free(buf);
		return 1;
	}

	for (i = 0; i < len; i++) {
		printf("%02x%s", buf[i], ((i + 1) % 16) ? " " : "\n");
	}
	if (len % 16)
		printf("\n");
	free(buf);
	return 0;
}

static int cmd_write(int pid, unsigned long long addr, const char *hex)
{
	struct rt_copy_memory cm;
	unsigned char buf[256];
	size_t n = 0;
	const char *p = hex;

	while (*p && n < sizeof(buf)) {
		while (*p == ' ')
			p++;
		if (!*p)
			break;
		buf[n++] = (unsigned char)strtoul(p, (char **)&p, 16);
	}
	if (!n) {
		printf("nothing to write\n");
		return 1;
	}

	memset(&cm, 0, sizeof(cm));
	cm.pid = pid;
	cm.addr = addr;
	cm.buffer = buf;
	cm.size = n;

	if (rt_call(OP_CMD_WRITE, &cm) != 0) {
		printf("WRITE failed: %s\n", strerror(errno));
		return 1;
	}
	printf("wrote %zu bytes\n", n);
	return 0;
}

static int cmd_hide(int pid, int hide)
{
	struct rt_module_base mb;

	memset(&mb, 0, sizeof(mb));
	mb.pid = pid;
	if (rt_call(hide ? OP_CMD_HIDE_PROCESS : OP_CMD_RECOVER_PROCESS, &mb) != 0) {
		printf("%s failed: %s\n", hide ? "HIDE" : "RECOVER", strerror(errno));
		return 1;
	}
	printf("%s ok (pid %d)\n", hide ? "hide" : "recover", pid);
	return 0;
}

static int cmd_touch(void)
{
	struct rt_touch_init ti;
	struct rt_touch_event ev;

	ti.max_x = 1080;
	ti.max_y = 2400;
	if (rt_call(OP_CMD_TOUCH_INIT, &ti) != 0) {
		printf("TOUCH_INIT failed: %s\n", strerror(errno));
		return 1;
	}

	memset(&ev, 0, sizeof(ev));
	ev.command = RT_TOUCH_DOWN;
	ev.x = 540;
	ev.y = 1200;
	ev.slot_mask = 1;
	if (rt_call(OP_CMD_TOUCH_EVENT, &ev) != 0)
		printf("TOUCH_EVENT(down) failed: %s\n", strerror(errno));

	usleep(80000);
	ev.command = RT_TOUCH_UP;
	rt_call(OP_CMD_TOUCH_EVENT, &ev);
	printf("touch ok (/dev/input: rt_touch)\n");
	return 0;
}

static void usage(const char *argv0)
{
	printf("usage: %s <cmd> [args]\n"
	       "  probe                    is the driver alive?\n"
	       "  pid <comm>               find a pid by process name\n"
	       "  base <pid> <lib> [idx]   module base from /proc/<pid>/maps\n"
	       "  read <pid> <hexaddr> <len>\n"
	       "  write <pid> <hexaddr> <hex bytes>\n"
	       "  hide <pid> | recover <pid>\n"
	       "  touch                    create a fake touch device and tap\n", argv0);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage(argv[0]);
		return 1;
	}

	if (!strcmp(argv[1], "probe"))
		return cmd_probe();
	if (!strcmp(argv[1], "pid") && argc >= 3)
		return cmd_pid(argv[2]);
	if (!strcmp(argv[1], "base") && argc >= 4)
		return cmd_base(atoi(argv[2]), argv[3], argc >= 5 ? atoi(argv[4]) : 0);
	if (!strcmp(argv[1], "read") && argc >= 5)
		return cmd_read(atoi(argv[2]), strtoull(argv[3], NULL, 16),
				(size_t)strtoul(argv[4], NULL, 0));
	if (!strcmp(argv[1], "write") && argc >= 5)
		return cmd_write(atoi(argv[2]), strtoull(argv[3], NULL, 16), argv[4]);
	if (!strcmp(argv[1], "hide") && argc >= 3)
		return cmd_hide(atoi(argv[2]), 1);
	if (!strcmp(argv[1], "recover") && argc >= 3)
		return cmd_hide(atoi(argv[2]), 0);
	if (!strcmp(argv[1], "touch"))
		return cmd_touch();

	usage(argv[0]);
	return 1;
}
