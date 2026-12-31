// SPDX-License-Identifier: GPL-2.0
/*
 * paradise — UDP downlink capture (4.19.325 ARM64)
 *
 * Hooks the UDP receive path with a kprobe, filters by the target
 * process UID (and optionally a bound socket) and queues the payloads.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/socket.h>
#include <linux/net.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/if_ether.h>
#include <linux/udp.h>
#include <linux/in.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kprobes.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/uidgid.h>
#include <net/sock.h>

#include "p_drv.h"

#define P_UDP_RING	32

static struct p_udp_state *p_udp_cur;
static DEFINE_SPINLOCK(p_udp_global_lock);
static struct kprobe p_udp_kp;
static bool p_udp_kp_ok;

typedef struct files_struct *(*p_get_files_t)(struct task_struct *);
static p_get_files_t p_get_files_fn;
static void (*p_put_files_fn)(struct files_struct *);

/* ------------------------------------------------------------------ */
static void p_udp_push(struct p_udp_state *st, struct p_udp_packet *pkt)
{
	unsigned long flags;
	u32 idx;

	spin_lock_irqsave(&st->lock, flags);
	if (!st->running) {
		spin_unlock_irqrestore(&st->lock, flags);
		return;
	}
	st->seq++;
	pkt->seq = st->seq;
	pkt->ts_ns = ktime_to_ns(ktime_get());
	st->captured++;

	if (st->count == P_UDP_RING) {
		/* overwrite the oldest */
		st->head = (st->head + 1) % P_UDP_RING;
		st->count--;
		st->overflow++;
	}
	idx = (st->head + st->count) % P_UDP_RING;
	st->packets[idx] = *pkt;
	st->count++;
	spin_unlock_irqrestore(&st->lock, flags);
}

static int p_udp_kprobe_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct sock *sk = (struct sock *)regs->regs[0];
	struct sk_buff *skb = (struct sk_buff *)regs->regs[1];
	struct p_udp_state *st;
	struct p_udp_packet *pkt;
	u8 hdr[8];
	u32 len, payload_len, copy_len;
	struct udphdr *uh;

	if (!sk || !skb)
		return 0;

	spin_lock(&p_udp_global_lock);
	st = p_udp_cur;
	spin_unlock(&p_udp_global_lock);
	if (!st || !READ_ONCE(st->running))
		return 0;

	if (st->bound && sk != st->bound_sk)
		return 0;

	/* uid filter */
	if (st->uid != (uid_t)-1 && sk->sk_uid.val != st->uid)
		return 0;

	len = skb->len;
	if (len < sizeof(struct udphdr))
		return 0;
	if (skb_copy_bits(skb, 0, hdr, sizeof(hdr)) < 0)
		return 0;
	uh = (struct udphdr *)hdr;
	payload_len = ntohs(uh->len);
	if (payload_len < sizeof(struct udphdr))
		return 0;
	payload_len -= sizeof(struct udphdr);
	if (payload_len < st->min_payload)
		return 0;

	/* 2 KB packet: heap, not stack (kprobe context has a tight budget). */
	pkt = kmalloc(sizeof(*pkt), GFP_ATOMIC);
	if (!pkt)
		return 0;
	memset(pkt, 0, sizeof(*pkt));
	pkt->src_port = ntohs(uh->source);
	pkt->dst_port = ntohs(uh->dest);
	pkt->sock_uid = sk->sk_uid.val;

	if (skb->protocol == htons(ETH_P_IP)) {
		struct iphdr *iph = ip_hdr(skb);

		pkt->src_ip = iph->saddr;
		pkt->dst_ip = iph->daddr;
	}
	pkt->src_ip = ntohl(pkt->src_ip);
	pkt->dst_ip = ntohl(pkt->dst_ip);

	copy_len = payload_len;
	if (copy_len > st->max_payload) {
		copy_len = st->max_payload;
		pkt->flags |= P_UDP_F_TRUNC;
	}
	if (copy_len > P_UDP_MAX_PAYLOAD)
		copy_len = P_UDP_MAX_PAYLOAD;

	if (skb_copy_bits(skb, sizeof(struct udphdr), pkt->payload,
			  copy_len) < 0) {
		kfree(pkt);
		return 0;
	}
	pkt->payload_len = copy_len;

	p_udp_push(st, pkt);
	kfree(pkt);
	return 0;
}

/* ------------------------------------------------------------------ */
long p_h_udp_init(struct p_conn *conn, unsigned long arg)
{
	struct p_udp_init_req req;
	struct task_struct *task;
	struct p_udp_state *st = &conn->udp;
	unsigned long flags;
	u16 minp, maxp;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	minp = req.min_payload ? req.min_payload : 16;
	maxp = req.max_payload ? req.max_payload : P_UDP_MAX_PAYLOAD;
	if (minp > maxp)
		return -EINVAL;
	if (maxp > P_UDP_MAX_PAYLOAD)
		maxp = P_UDP_MAX_PAYLOAD;

	task = p_task_get(req.pid);
	if (!task)
		return -ESRCH;

	spin_lock_irqsave(&p_udp_global_lock, flags);
	if (p_udp_cur && READ_ONCE(p_udp_cur->running)) {
		spin_unlock_irqrestore(&p_udp_global_lock, flags);
		p_task_put(task);
		return -EBUSY;
	}
	spin_unlock_irqrestore(&p_udp_global_lock, flags);

	p_udp_conn_stop(conn);

	spin_lock_irqsave(&st->lock, flags);
	st->packets = vzalloc(P_UDP_RING * sizeof(struct p_udp_packet));
	if (!st->packets) {
		spin_unlock_irqrestore(&st->lock, flags);
		p_task_put(task);
		return -ENOMEM;
	}
	st->pid = req.pid;
	st->uid = task->cred->uid.val;
	st->min_payload = minp;
	st->max_payload = maxp;
	st->bound = false;
	st->bound_sk = NULL;
	st->generation = 1;
	st->cutover_ns = ktime_to_ns(ktime_get());
	st->captured = 0;
	st->overflow = 0;
	st->seq = 0;
	st->head = 0;
	st->count = 0;
	st->running = true;
	spin_unlock_irqrestore(&st->lock, flags);

	spin_lock_irqsave(&p_udp_global_lock, flags);
	p_udp_cur = st;
	spin_unlock_irqrestore(&p_udp_global_lock, flags);

	p_task_put(task);
	return 0;
}

long p_h_udp_bind_fd(struct p_conn *conn, unsigned long arg)
{
	struct p_udp_bind_req req;
	struct p_udp_state *st = &conn->udp;
	struct task_struct *task;
	struct files_struct *files = NULL;
	struct file *file;
	struct socket *sock;
	struct sock *sk = NULL;
	struct fdtable *fdt;
	unsigned long flags;
	int err = 0;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	task = p_task_get(req.pid);
	if (!task) {
		p_udp_conn_stop(conn);
		return -ESRCH;
	}
	if (p_get_files_fn)
		files = p_get_files_fn(task);
	if (!files) {
		p_task_put(task);
		p_udp_conn_stop(conn);
		return -EINVAL;
	}
	rcu_read_lock();
	fdt = files_fdtable(files);
	if (req.target_fd >= 0 && req.target_fd < fdt->max_fds)
		file = fdt->fd[req.target_fd];
	else
		file = NULL;
	if (file) {
		sock = sock_from_file(file, &err);
		if (sock)
			sk = sock->sk;
	}
	rcu_read_unlock();
	if (p_put_files_fn)
		p_put_files_fn(files);
	if (!sk) {
		p_task_put(task);
		p_udp_conn_stop(conn);
		return -EBADF;
	}

	spin_lock_irqsave(&st->lock, flags);
	if (!st->running) {
		spin_unlock_irqrestore(&st->lock, flags);
		p_task_put(task);
		p_udp_conn_stop(conn);
		return -EINVAL;
	}
	if (st->bound_sk != sk) {
		st->head = 0;
		st->count = 0;
		st->seq = 0;
		st->generation++;
	}
	st->bound_sk = sk;
	st->bound = true;
	st->cutover_ns = ktime_to_ns(ktime_get());
	req.version = P_UDP_BIND_VERSION;
	req.out_generation = st->generation;
	req.out_cutover_ns = st->cutover_ns;
	spin_unlock_irqrestore(&st->lock, flags);

	p_task_put(task);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_udp_read(struct p_conn *conn, unsigned long arg)
{
	struct p_udp_read_req req;
	struct p_udp_state *st = &conn->udp;
	struct p_udp_packet *tmp = NULL;
	unsigned long flags;
	u32 n = 0, i;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.max_count == 0 || req.max_count > P_UDP_READ_MAX || !req.buf)
		return -EINVAL;

	tmp = vzalloc(P_UDP_READ_MAX * sizeof(struct p_udp_packet));
	if (!tmp)
		return -ENOMEM;

	spin_lock_irqsave(&st->lock, flags);
	if (!st->running || !st->packets) {
		spin_unlock_irqrestore(&st->lock, flags);
		vfree(tmp);
		memset(&req, 0, sizeof(req));
		if (copy_to_user((void __user *)arg, &req, sizeof(req)))
			return -EFAULT;
		return -EINVAL;
	}
	n = st->count;
	if (n > req.max_count)
		n = req.max_count;
	for (i = 0; i < n; i++) {
		tmp[i] = st->packets[st->head];
		st->head = (st->head + 1) % P_UDP_RING;
	}
	st->count -= n;
	req.version = P_UDP_READ_VERSION;
	req.out_count = n;
	req.overflow = st->overflow;
	req.captured = st->captured;
	req.generation = st->generation;
	req.cutover_ns = ktime_to_ns(ktime_get());
	req.out_flags = P_UDP_STATE_RUNNING |
			(st->bound ? P_UDP_STATE_EXACT_BOUND : 0);
	spin_unlock_irqrestore(&st->lock, flags);

	/* keep the request area clean for the output fields */
	req.reserved = 0;
	req.reserved2 = 0;
	if (n && copy_to_user((void __user *)req.buf, tmp,
			      n * sizeof(struct p_udp_packet))) {
		vfree(tmp);
		return -EFAULT;
	}
	vfree(tmp);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

long p_h_udp_stop(struct p_conn *conn, unsigned long arg)
{
	p_udp_conn_stop(conn);
	return 0;
}

/* ------------------------------------------------------------------ */
int p_udp_init(void)
{
	p_get_files_fn = (p_get_files_t)p_klookup("get_files_struct");
	p_put_files_fn = (void (*)(struct files_struct *))
		p_klookup("put_files_struct");

	{
		static const char *const syms[] = {
			"udp_queue_rcv_skb",
			"__udp_queue_rcv_skb",
			"udpv6_queue_rcv_skb",
		};
		int i;

		for (i = 0; i < ARRAY_SIZE(syms); i++) {
			memset(&p_udp_kp, 0, sizeof(p_udp_kp));
			p_udp_kp.symbol_name = syms[i];
			p_udp_kp.pre_handler = p_udp_kprobe_pre;
			if (register_kprobe(&p_udp_kp) == 0) {
				p_udp_kp_ok = true;
				break;
			}
		}
	}
	return 0;
}

void p_udp_exit(void)
{
	if (p_udp_kp_ok) {
		unregister_kprobe(&p_udp_kp);
		p_udp_kp_ok = false;
	}
}

void p_udp_conn_stop(struct p_conn *c)
{
	struct p_udp_state *st = &c->udp;
	unsigned long flags;

	spin_lock_irqsave(&p_udp_global_lock, flags);
	if (p_udp_cur == st)
		p_udp_cur = NULL;
	spin_unlock_irqrestore(&p_udp_global_lock, flags);

	spin_lock_irqsave(&st->lock, flags);
	WRITE_ONCE(st->running, false);
	if (st->packets) {
		vfree(st->packets);
		st->packets = NULL;
	}
	st->count = 0;
	st->head = 0;
	st->bound = false;
	st->bound_sk = NULL;
	spin_unlock_irqrestore(&st->lock, flags);
}
