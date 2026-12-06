// SPDX-License-Identifier: GPL-2.0
/*
 * Does netlink list an SRQ whose QP list does not fit a dump message, and
 * name each QP's SRQ? (RDMA_NLDEV_CMD_RES_SRQ_GET and RES_QP_GET)
 *
 *   srq_netlink_probe <ibdev> [qps]
 *
 * Creates SRQ "big" with 2 * <qps> RC QPs on it (default 3500) and
 * destroys every other one, so that big's QP list is <qps> isolated
 * numbers of 12 bytes each, more than a dump message holds. It also
 * creates SRQ "small" with 2 QPs. Then:
 *
 *   - the SRQ dump ends, with big listed once, carrying
 *     RDMA_NLDEV_ATTR_RES_SRQ_QPS_OMITTED and no QP list, and small
 *     listed once with both its QPs and no flag;
 *   - a get of big by its id returns the same short entry;
 *   - the QP dump ends and lists each of the probe's QPs once, with
 *     RDMA_NLDEV_ATTR_RES_SRQN set to its SRQ's id.
 *
 * A dump is abandoned as endless after 10000 messages with no entry of
 * the probe's. No CAP_NET_ADMIN is needed. Use rxe: it allows the QP
 * count. Exit 0 if every check passes, 1 if one fails, 2 on setup errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/rdma_netlink.h"

#include <errno.h>
#include <linux/netlink.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <infiniband/verbs.h>

#define MAX_MSGS	10000

struct srq_seen {
	uint32_t handle, id;
	unsigned int entries, qps;
	bool omitted, found;
};

struct qp_seen {
	unsigned int n, srqn_ok, srqn_bad;
};

static const char *ibdev;
static int nl_fd = -1;
static uint32_t nl_seq, dev_index;
static int failed;

static struct ibv_qp **qps;
static unsigned int nqps;
static uint32_t *qp_srqn;	/* the SRQ id each of qps[] should report */
static struct srq_seen big, small;

static void check(bool ok, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void check(bool ok, const char *fmt, ...)
{
	va_list ap;

	printf("  %-4s ", ok ? "ok" : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	if (!ok)
		failed = 1;
}

#define for_each_nla(a, start, len)						\
	for (int __rem = (len), __n;						\
	     (a) = (const struct nlattr *)((const char *)(start) + (len) - __rem), \
	     __rem >= NLA_HDRLEN && (a)->nla_len >= NLA_HDRLEN && (a)->nla_len <= __rem; \
	     __n = NLA_ALIGN((a)->nla_len), __rem -= __n > __rem ? __rem : __n)

#define nla_type(a)	((a)->nla_type & NLA_TYPE_MASK)
#define nla_data(a)	((const void *)((const char *)(a) + NLA_HDRLEN))
#define nla_len(a)	((a)->nla_len - NLA_HDRLEN)

static uint32_t nla_u32(const struct nlattr *a)
{
	uint32_t v;

	memcpy(&v, nla_data(a), sizeof(v));
	return v;
}

/* Returns whether the reply held an entry the callback counts as ours. */
typedef bool (*nl_cb)(const struct nlattr *a, int len);

/*
 * Send one nldev command with u32 attributes and pass each reply's
 * attributes to @cb, until NLMSG_DONE for a dump or after the one reply
 * otherwise. Returns 0, a negative errno from the kernel, or -ELOOP once
 * MAX_MSGS replies in a row held nothing of ours.
 */
static int nl_call(uint16_t cmd, bool dump, const uint16_t *types, const uint32_t *vals,
		   int nattrs, nl_cb cb)
{
	struct {
		struct nlmsghdr h;
		char attrs[64];
	} req = {};
	static char buf[65536];
	unsigned int idle = 0;
	struct nlattr *a;
	int i, off = 0;
	ssize_t n;

	for (i = 0; i < nattrs; i++) {
		a = (struct nlattr *)(req.attrs + off);
		a->nla_type = types[i];
		a->nla_len = NLA_HDRLEN + sizeof(uint32_t);
		memcpy((char *)a + NLA_HDRLEN, &vals[i], sizeof(uint32_t));
		off += NLA_ALIGN(a->nla_len);
	}
	req.h.nlmsg_len = NLMSG_LENGTH(off);
	req.h.nlmsg_type = RDMA_NL_GET_TYPE(RDMA_NL_NLDEV, cmd);
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | (dump ? NLM_F_DUMP : 0);
	req.h.nlmsg_seq = ++nl_seq;
	if (send(nl_fd, &req, req.h.nlmsg_len, 0) < 0)
		return -errno;

	for (;;) {
		struct nlmsghdr *h;

		n = recv(nl_fd, buf, sizeof(buf), 0);
		if (n < 0)
			return -errno;
		for (h = (struct nlmsghdr *)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_seq != nl_seq)
				continue;
			if (h->nlmsg_type == NLMSG_DONE)
				return *(int *)NLMSG_DATA(h);
			if (h->nlmsg_type == NLMSG_ERROR) {
				int err = ((struct nlmsgerr *)NLMSG_DATA(h))->error;

				if (err || !dump)
					return err;
				continue;
			}
			if (cb((struct nlattr *)NLMSG_DATA(h), NLMSG_PAYLOAD(h, 0)))
				idle = 0;
			else if (++idle >= MAX_MSGS)
				return -ELOOP;
			if (!dump)
				return 0;
		}
	}
}

static bool dev_index_cb(const struct nlattr *attrs, int len)
{
	const struct nlattr *a;
	uint32_t index = 0;
	bool match = false;

	for_each_nla(a, attrs, len) {
		if (nla_type(a) == RDMA_NLDEV_ATTR_DEV_INDEX)
			index = nla_u32(a);
		else if (nla_type(a) == RDMA_NLDEV_ATTR_DEV_NAME)
			match = !strncmp(nla_data(a), ibdev, nla_len(a));
	}
	if (match)
		dev_index = index;
	return true;
}

static unsigned int count_qps(const struct nlattr *list)
{
	const struct nlattr *e, *a;
	unsigned int n = 0;
	uint32_t lo, hi;

	for_each_nla(e, nla_data(list), nla_len(list)) {
		if (nla_type(e) != RDMA_NLDEV_ATTR_RES_QP_ENTRY)
			continue;
		lo = hi = 0;
		for_each_nla(a, nla_data(e), nla_len(e)) {
			if (nla_type(a) == RDMA_NLDEV_ATTR_RES_LQPN)
				lo = hi = nla_u32(a);
			else if (nla_type(a) == RDMA_NLDEV_ATTR_MIN_RANGE)
				lo = nla_u32(a);
			else if (nla_type(a) == RDMA_NLDEV_ATTR_MAX_RANGE)
				hi = nla_u32(a);
		}
		n += hi - lo + 1;
	}
	return n;
}

/* Record big's and small's entries; @attrs holds a table or one entry. */
static bool srq_entry(const struct nlattr *attrs, int len)
{
	uint32_t id = 0, handle = UINT32_MAX, pid = 0;
	const struct nlattr *list = NULL, *a;
	struct srq_seen *s = NULL;
	bool omitted = false;

	for_each_nla(a, attrs, len) {
		if (nla_type(a) == RDMA_NLDEV_ATTR_RES_SRQN)
			id = nla_u32(a);
		else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_HANDLE)
			handle = nla_u32(a);
		else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_PID)
			pid = nla_u32(a);
		else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_QP)
			list = a;
		else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_SRQ_QPS_OMITTED)
			omitted = *(const uint8_t *)nla_data(a);
	}
	if (pid != (uint32_t)getpid())
		return false;
	if (handle == big.handle)
		s = &big;
	else if (handle == small.handle)
		s = &small;
	if (!s)
		return false;
	s->found = true;
	s->id = id;
	s->entries++;
	s->omitted = omitted;
	s->qps = list ? count_qps(list) : 0;
	return true;
}

/* A get's reply carries the entry's attributes at the top level. */
static bool srq_cb(const struct nlattr *attrs, int len)
{
	bool ours = srq_entry(attrs, len);
	const struct nlattr *t, *e;

	for_each_nla(t, attrs, len) {
		if (nla_type(t) != RDMA_NLDEV_ATTR_RES_SRQ)
			continue;
		for_each_nla(e, nla_data(t), nla_len(t))
			if (nla_type(e) == RDMA_NLDEV_ATTR_RES_SRQ_ENTRY)
				ours |= srq_entry(nla_data(e), nla_len(e));
	}
	return ours;
}

static struct qp_seen qseen;

static bool qp_cb(const struct nlattr *attrs, int len)
{
	const struct nlattr *t, *e, *a;
	bool ours = false;
	unsigned int i;

	for_each_nla(t, attrs, len) {
		if (nla_type(t) != RDMA_NLDEV_ATTR_RES_QP)
			continue;
		for_each_nla(e, nla_data(t), nla_len(t)) {
			uint32_t lqpn = 0, pid = 0, srqn = UINT32_MAX;

			if (nla_type(e) != RDMA_NLDEV_ATTR_RES_QP_ENTRY)
				continue;
			for_each_nla(a, nla_data(e), nla_len(e)) {
				if (nla_type(a) == RDMA_NLDEV_ATTR_RES_LQPN)
					lqpn = nla_u32(a);
				else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_PID)
					pid = nla_u32(a);
				else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_SRQN)
					srqn = nla_u32(a);
			}
			if (pid != (uint32_t)getpid())
				continue;
			for (i = 0; i < nqps; i++) {
				if (!qps[i] || qps[i]->qp_num != lqpn)
					continue;
				qseen.n++;
				if (srqn == qp_srqn[i])
					qseen.srqn_ok++;
				else
					qseen.srqn_bad++;
				ours = true;
			}
		}
	}
	return ours;
}

static struct ibv_qp *make_qp(struct ibv_pd *pd, struct ibv_cq *cq, struct ibv_srq *srq)
{
	struct ibv_qp_init_attr qia = {
		.send_cq = cq, .recv_cq = cq, .srq = srq, .qp_type = IBV_QPT_RC,
		.cap = { .max_send_wr = 1, .max_send_sge = 1 },
	};

	return ibv_create_qp(pd, &qia);
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = 16, .max_sge = 1 } };
	uint16_t types[2] = { RDMA_NLDEV_ATTR_DEV_INDEX, RDMA_NLDEV_ATTR_RES_SRQN };
	struct ibv_srq *bsrq, *ssrq;
	struct ibv_device **list;
	struct ibv_context *ctx;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	unsigned int keep, i, listed;
	uint32_t vals[2];
	int n, ret;

	if (argc != 2 && argc != 3)
		return fprintf(stderr, "usage: %s <ibdev> [qps]\n", argv[0]), 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	ibdev = argv[1];
	keep = argc == 3 ? strtoul(argv[2], NULL, 0) : 3500;
	if (!keep)
		return fprintf(stderr, "qps must be positive\n"), 2;

	list = ibv_get_device_list(&n);
	ctx = NULL;
	for (i = 0; list && i < (unsigned int)n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev))
			ctx = ibv_open_device(list[i]);
	ibv_free_device_list(list);
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", ibdev), 2;
	pd = ibv_alloc_pd(ctx);
	cq = pd ? ibv_create_cq(ctx, 1, NULL, NULL, 0) : NULL;
	bsrq = cq ? ibv_create_srq(pd, &sia) : NULL;
	ssrq = bsrq ? ibv_create_srq(pd, &sia) : NULL;
	if (!ssrq)
		return fprintf(stderr, "PD, CQ or SRQs: %s\n", strerror(errno)), 2;
	big.handle = bsrq->handle;
	small.handle = ssrq->handle;

	nqps = 2 * keep + 2;
	qps = calloc(nqps, sizeof(*qps));
	qp_srqn = calloc(nqps, sizeof(*qp_srqn));
	if (!qps || !qp_srqn)
		return 2;
	for (i = 0; i < 2 * keep; i++) {
		qps[i] = make_qp(pd, cq, bsrq);
		if (!qps[i])
			return fprintf(stderr, "QP %u of %u: %s\n", i, 2 * keep,
				       strerror(errno)), 2;
	}
	for (i = 1; i < 2 * keep; i += 2) {
		ibv_destroy_qp(qps[i]);
		qps[i] = NULL;
	}
	for (i = 2 * keep; i < nqps; i++) {
		qps[i] = make_qp(pd, cq, ssrq);
		if (!qps[i])
			return fprintf(stderr, "small's QP: %s\n", strerror(errno)), 2;
	}
	printf("== %s: big has %u QPs at isolated numbers, small has 2\n", ibdev, keep);

	nl_fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_RDMA);
	if (nl_fd < 0)
		return fprintf(stderr, "netlink socket: %s\n", strerror(errno)), 2;
	dev_index = UINT32_MAX;
	ret = nl_call(RDMA_NLDEV_CMD_GET, true, NULL, NULL, 0, dev_index_cb);
	if (ret || dev_index == UINT32_MAX)
		return fprintf(stderr, "no netlink index for %s\n", ibdev), 2;

	printf("\n== SRQ dump\n");
	vals[0] = dev_index;
	ret = nl_call(RDMA_NLDEV_CMD_RES_SRQ_GET, true, types, vals, 1, srq_cb);
	check(!ret, "the dump ends: %s", ret ? strerror(-ret) : "ok");
	check(big.found && big.entries == 1, "big listed once (%u)", big.entries);
	check(big.omitted && !big.qps, "big's QP list left out: omitted %d, %u QPs listed",
	      big.omitted, big.qps);
	check(small.found && small.entries == 1, "small listed once (%u)", small.entries);
	check(!small.omitted && small.qps == 2, "small's QP list in full: omitted %d, %u QPs",
	      small.omitted, small.qps);
	if (!big.found || !small.found)
		return 1;

	printf("\n== get of big by id %u\n", big.id);
	big.entries = 0;
	big.omitted = false;
	vals[1] = big.id;
	ret = nl_call(RDMA_NLDEV_CMD_RES_SRQ_GET, false, types, vals, 2, srq_cb);
	check(!ret && big.entries == 1, "the get returns big: %s",
	      ret ? strerror(-ret) : "ok");
	check(big.omitted && !big.qps, "short form: omitted %d, %u QPs listed",
	      big.omitted, big.qps);

	printf("\n== QP dump\n");
	for (i = 0; i < nqps; i++)
		qp_srqn[i] = i < 2 * keep ? big.id : small.id;
	listed = keep + 2;
	ret = nl_call(RDMA_NLDEV_CMD_RES_QP_GET, true, types, vals, 1, qp_cb);
	check(!ret, "the dump ends: %s", ret ? strerror(-ret) : "ok");
	check(qseen.n == listed, "each of the probe's QPs listed once: %u of %u",
	      qseen.n, listed);
	check(qseen.srqn_ok == listed && !qseen.srqn_bad,
	      "RES_SRQN names each QP's SRQ: %u right, %u wrong or missing",
	      qseen.srqn_ok, qseen.srqn_bad);

	for (i = 0; i < nqps; i++)
		if (qps[i])
			ibv_destroy_qp(qps[i]);
	ibv_destroy_srq(ssrq);
	ibv_destroy_srq(bsrq);
	ibv_destroy_cq(cq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
