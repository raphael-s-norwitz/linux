// SPDX-License-Identifier: GPL-2.0
/*
 * Holder for srq_restore_vf.sh: restores basic SRQs on mlx5 in one
 * process, across SAVE_VHCA_STATE and LOAD_VHCA_STATE, without CRIU.
 *
 *   srq_restore_vf_holder <source ibdev>
 *
 * On the source VF it opens a context with libibverbs and creates a PD
 * and two basic SRQs of 16 WQEs and no QPs:
 *
 *   A  8 receives posted, limit 4 armed
 *   B  nothing posted, no limit
 *
 * It takes the ucontext's QUERY_UCONTEXT (or QUERY_DYN_UARS) snapshot, the
 * PD's VFMIG_QUERY_PD blob, each SRQ's VFMIG_QUERY_SRQ blob and
 * user_handle, and each RMP from netlink's raw SRQ entry, prints "READY"
 * and reads the destination ibdev from stdin. The script then SAVEs the
 * source VF, LOADs the destination and binds it.
 *
 * On the destination it opens a restore-mode context on a new FD, seeds
 * it from the snapshot, restores the PD at its source handle and checks:
 *
 *   - the refusals: RESTORE_SRQ on a context not in restore mode, of an
 *     XRC SRQ, with a max_wr unlike the blob's, with a wrong wqe_shift,
 *     with an unknown flag and with a non-zero reserved field;
 *   - each SRQ restored at its source handle, A with EVENT_FD and B
 *     through the default async file: the response, the query of the
 *     restored SRQ against the source's blob and user_handle, and its
 *     RMP (state, lwm, PD and geometry) against the source's;
 *   - RESTORE_SRQ again at A's handle: EBUSY;
 *   - firmware takes commands on the adopted RMP: a write QUERY_SRQ
 *     reads A's limit, and a MODIFY_SRQ arming limit 2 on A shows in its
 *     RMP;
 *   - that destroying each restored SRQ returns the events_reported it
 *     was restored with, and that netlink no longer lists it.
 *
 * Needs root (CAP_NET_ADMIN) for the netlink raw entries. Prints PASS or
 * FAIL last; exit 0 if every check passes, 1 if one fails, 2 on setup
 * errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5-abi.h"
#include "../../../../include/uapi/rdma/rdma_netlink.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <infiniband/verbs.h>
#include <rdma/ib_user_verbs.h>
#include <rdma/rdma_user_ioctl_cmds.h>

#define SRQ_WR		16
#define POSTED		8
#define LIMIT		4
#define REARM		2
#define MAX_UARS	512
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* enum ib_uverbs_srq_type */
#define SRQT_BASIC	0
#define SRQT_XRC	1

/* The RMP context fields the holder reads, from netlink's raw SRQ entry. */
struct rmp_state {
	uint32_t state, lwm, pdn, log_wq_sz, log_wq_stride;
};

struct src {
	const char *name;
	struct ibv_srq *srq;
	struct mlx5_ib_restore_srq_req blob;
	uint64_t user_handle;
	uint32_t max_wr, max_sge, srq_limit;	/* ibv_query_srq() */
	struct rmp_state rmp;
	uint32_t reported;			/* events_reported to restore */
};

/* The source ucontext, as QUERY_UCONTEXT or QUERY_DYN_UARS reported it. */
struct uctx_snap {
	struct mlx5_ib_vfmig_ucontext_meta meta;
	bool dyn;
	uint32_t uar[MAX_UARS], bfreg[MAX_UARS];
	struct mlx5_ib_vfmig_dyn_uar_record rec[MAX_UARS];
	uint32_t n;				/* UARs or records */
};

struct restore_args {
	uint32_t handle, pd, type, max_wr, max_sge, limit, reported;
	uint64_t user_handle;
	int event_fd;
	struct mlx5_ib_restore_srq_req blob;
	uint32_t resp_max_wr, resp_max_sge;
};

struct call {
	struct ib_uverbs_ioctl_hdr hdr;
	struct ib_uverbs_attr attrs[16];
};

static struct ibv_context *ctx;
static int failed;
static int nl_fd = -1;
static uint32_t nl_seq;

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
	fflush(stdout);
	if (!ok)
		failed = 1;
}

static void call_init(struct call *c, uint16_t object, uint16_t method)
{
	memset(c, 0, sizeof(*c));
	c->hdr.object_id = object;
	c->hdr.method_id = method;
	c->hdr.driver_id = RDMA_DRIVER_MLX5;
}

static struct ib_uverbs_attr *attr(struct call *c, uint16_t id, uint16_t len)
{
	struct ib_uverbs_attr *a = &c->attrs[c->hdr.num_attrs++];

	a->attr_id = id;
	a->len = len;
	a->flags = UVERBS_ATTR_F_MANDATORY;
	return a;
}

/* IDR, FD and const attributes carry the value itself. */
static void attr_val(struct call *c, uint16_t id, uint64_t val)
{
	attr(c, id, 0)->data = val;
}

/* Inputs of up to 8 bytes travel inline. */
static void attr_in(struct call *c, uint16_t id, const void *p, uint16_t len)
{
	struct ib_uverbs_attr *a = attr(c, id, len);

	if (len <= sizeof(a->data))
		memcpy(&a->data, p, len);
	else
		a->data = (uintptr_t)p;
}

static void attr_out(struct call *c, uint16_t id, void *p, uint16_t len)
{
	attr(c, id, len)->data = (uintptr_t)p;
}

static int call_do(int fd, struct call *c)
{
	c->hdr.length = sizeof(c->hdr) + c->hdr.num_attrs * sizeof(c->attrs[0]);
	return ioctl(fd, RDMA_VERBS_IOCTL, c) ? -errno : 0;
}

/* ---- the source ucontext's snapshot and its replay ---- */

static int query_uctx(int fd, struct uctx_snap *s, bool arrays)
{
	struct call c;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_UCONTEXT);
	if (arrays) {
		attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_UAR_TABLE, s->uar,
			 s->meta.num_sys_pages * sizeof(s->uar[0]));
		attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_BFREG_COUNT, s->bfreg,
			 s->meta.total_num_bfregs * sizeof(s->bfreg[0]));
	}
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_UCONTEXT_META, &s->meta, sizeof(s->meta));
	return call_do(fd, &c);
}

static int query_dyn_uars(int fd, struct uctx_snap *s, bool records, uint32_t *count)
{
	struct call c;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_DYN_UARS);
	if (records)
		attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_RECORDS, s->rec,
			 s->n * sizeof(s->rec[0]));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_COUNT, count, sizeof(*count));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_DYN_UARS_META, &s->meta, sizeof(s->meta));
	return call_do(fd, &c);
}

/* Two passes, sizes then contents, as the plugin's vfmig_uverbs.c does. */
static int snapshot_uctx(int fd, struct uctx_snap *s)
{
	uint32_t count = 0, count2 = 0;
	int ret;

	memset(s, 0, sizeof(*s));
	ret = query_uctx(fd, s, false);
	if (!ret) {
		if (!s->meta.num_sys_pages || s->meta.num_sys_pages > MAX_UARS ||
		    !s->meta.total_num_bfregs || s->meta.total_num_bfregs > MAX_UARS)
			return -EINVAL;
		s->n = s->meta.num_sys_pages;
		return query_uctx(fd, s, true);
	}
	if (ret != -EOPNOTSUPP)
		return ret;

	s->dyn = true;
	ret = query_dyn_uars(fd, s, false, &count);
	if (ret)
		return ret;
	if (!count || count > MAX_UARS)
		return -EINVAL;
	s->n = count;
	ret = query_dyn_uars(fd, s, true, &count2);
	return ret ? ret : count2 == count ? 0 : -EAGAIN;
}

static int restore_get_context(int fd, const struct uctx_snap *s)
{
	struct mlx5_ib_alloc_ucontext_req_v2 req = {
		.flags = MLX5_IB_ALLOC_UCTX_VFMIG_RESTORE,
	};
	uint8_t resp[512];
	struct call c;

	if (s->dyn) {
		req.lib_caps = MLX5_LIB_CAP_4K_UAR | MLX5_LIB_CAP_DYN_UAR;
		req.total_num_bfregs = 8;
		req.max_cqe_version = 1;
	} else {
		req.lib_caps = s->meta.lib_caps;
		req.total_num_bfregs = s->meta.total_num_bfregs;
		req.num_low_latency_bfregs = s->meta.num_low_latency_bfregs;
		req.max_cqe_version = s->meta.cqe_version;
	}
	if (s->meta.flags & MLX5_IB_VFMIG_UCTX_META_F_TDN) {
		req.flags |= MLX5_IB_ALLOC_UCTX_VFMIG_ADOPT_TD;
		req.vfmig_tdn = s->meta.tdn;
		req.vfmig_td_uid = s->meta.td_uid;
	}
	call_init(&c, UVERBS_OBJECT_DEVICE, UVERBS_METHOD_GET_CONTEXT);
	attr_in(&c, UVERBS_ATTR_UHW_IN, &req, sizeof(req));
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(resp));
	return call_do(fd, &c);
}

static int restore_uctx(int fd, const struct uctx_snap *s)
{
	struct call c;

	if (s->dyn) {
		call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS);
		attr_in(&c, MLX5_IB_ATTR_VFMIG_RESTORE_DYN_UARS_RECORDS, s->rec,
			s->n * sizeof(s->rec[0]));
		return call_do(fd, &c);
	}
	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_RESTORE_UCONTEXT);
	attr_in(&c, MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_UAR_TABLE, s->uar,
		s->n * sizeof(s->uar[0]));
	attr_in(&c, MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_BFREG_COUNT, s->bfreg,
		s->meta.total_num_bfregs * sizeof(s->bfreg[0]));
	attr_in(&c, MLX5_IB_ATTR_VFMIG_RESTORE_UCONTEXT_META, &s->meta, sizeof(s->meta));
	return call_do(fd, &c);
}

/* ---- PD and SRQ queries and restores ---- */

static int query_pd(int fd, uint32_t handle, struct mlx5_ib_restore_pd_req *blob)
{
	struct call c;
	uint32_t uid;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_PD);
	attr_val(&c, MLX5_IB_ATTR_VFMIG_QUERY_PD_HANDLE, handle);
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_BLOB, blob, sizeof(*blob));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_PD_RESP_UID, &uid, sizeof(uid));
	return call_do(fd, &c);
}

static int restore_pd(int fd, uint32_t handle, const struct mlx5_ib_restore_pd_req *blob)
{
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_PD);
	attr_in(&c, UVERBS_ATTR_RESTORE_PD_HANDLE, &handle, sizeof(handle));
	attr_in(&c, UVERBS_ATTR_UHW_IN, blob, sizeof(*blob));
	return call_do(fd, &c);
}

static int query_srq(int fd, uint32_t handle, struct mlx5_ib_restore_srq_req *blob,
		     uint64_t *user_handle)
{
	struct call c;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_SRQ);
	attr_val(&c, MLX5_IB_ATTR_VFMIG_QUERY_SRQ_HANDLE, handle);
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_BLOB, blob, sizeof(*blob));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_USER_HANDLE, user_handle,
		 sizeof(*user_handle));
	return call_do(fd, &c);
}

static int restore_srq(int fd, struct restore_args *r)
{
	uint64_t type = r->type;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_SRQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_HANDLE, &r->handle, sizeof(r->handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_PD_HANDLE, r->pd);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_WR, &r->max_wr, sizeof(r->max_wr));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_SGE, &r->max_sge, sizeof(r->max_sge));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_LIMIT, &r->limit, sizeof(r->limit));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_USER_HANDLE, &r->user_handle,
		sizeof(r->user_handle));
	if (r->event_fd >= 0)
		attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_EVENT_FD, r->event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_ASYNC_EVENTS_REPORTED, &r->reported,
		sizeof(r->reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_WR, &r->resp_max_wr,
		 sizeof(r->resp_max_wr));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_SGE, &r->resp_max_sge,
		 sizeof(r->resp_max_sge));
	attr_in(&c, UVERBS_ATTR_UHW_IN, &r->blob, sizeof(r->blob));
	return call_do(fd, &c);
}

/* Returns events_reported, or -errno. */
static int destroy_srq(int fd, uint32_t handle)
{
	struct ib_uverbs_destroy_srq_resp resp = {};
	struct call c;
	int ret;

	call_init(&c, UVERBS_OBJECT_SRQ, UVERBS_METHOD_SRQ_DESTROY);
	attr_val(&c, UVERBS_ATTR_DESTROY_SRQ_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_DESTROY_SRQ_RESP, &resp, sizeof(resp));
	ret = call_do(fd, &c);
	return ret ? ret : (int)resp.events_reported;
}

/* Returns the event file's FD, or -errno. */
static int async_alloc(int fd)
{
	struct call c;
	int ret;

	call_init(&c, UVERBS_OBJECT_ASYNC_EVENT, UVERBS_METHOD_ASYNC_EVENT_ALLOC);
	attr_val(&c, UVERBS_ATTR_ASYNC_EVENT_ALLOC_FD_HANDLE, 0);
	ret = call_do(fd, &c);
	return ret ? ret : (int)c.attrs[0].data;
}

/* The write QUERY_SRQ, which reads the RMP from firmware on mlx5. */
static int write_query_srq(int fd, uint32_t handle, struct ib_uverbs_query_srq_resp *resp)
{
	struct {
		struct ib_uverbs_cmd_hdr hdr;
		struct ib_uverbs_query_srq core;
	} cmd = {};

	cmd.hdr.command = IB_USER_VERBS_CMD_QUERY_SRQ;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.hdr.out_words = sizeof(*resp) / 4;
	cmd.core.response = (uintptr_t)resp;
	cmd.core.srq_handle = handle;
	return write(fd, &cmd, sizeof(cmd)) == sizeof(cmd) ? 0 : -errno;
}

static int write_arm_srq(int fd, uint32_t handle, uint32_t limit)
{
	struct {
		struct ib_uverbs_cmd_hdr hdr;
		struct ib_uverbs_modify_srq core;
	} cmd = {};

	cmd.hdr.command = IB_USER_VERBS_CMD_MODIFY_SRQ;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.core.srq_handle = handle;
	cmd.core.attr_mask = IBV_SRQ_LIMIT;
	cmd.core.srq_limit = limit;
	return write(fd, &cmd, sizeof(cmd)) == sizeof(cmd) ? 0 : -errno;
}

/* ---- netlink: an SRQ's RMP from its raw restrack entry ---- */

/*
 * RDMA netlink has no family header: attributes follow the nlmsghdr.
 * nl_call() sends one nldev command with u32 attributes and passes each
 * reply's attributes to @cb, until NLMSG_DONE for a dump or after the one
 * reply otherwise. Returns 0 or a negative errno from the kernel.
 */
typedef void (*nl_cb)(const struct nlattr *a, int len, void *arg);

static int nl_call(uint16_t cmd, bool dump, const uint16_t *types, const uint32_t *vals,
		   int nattrs, nl_cb cb, void *arg)
{
	struct {
		struct nlmsghdr h;
		char attrs[64];
	} req = {};
	static char buf[65536];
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
				return 0;
			if (h->nlmsg_type == NLMSG_ERROR) {
				int err = ((struct nlmsgerr *)NLMSG_DATA(h))->error;

				if (err || !dump)
					return err;
				continue;
			}
			cb((struct nlattr *)NLMSG_DATA(h), NLMSG_PAYLOAD(h, 0), arg);
		}
	}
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

struct dev_index {
	const char *ibdev;
	int64_t index;
};

static void dev_index_cb(const struct nlattr *attrs, int len, void *arg)
{
	struct dev_index *d = arg;
	const struct nlattr *a;
	uint32_t index = 0;
	bool match = false;

	for_each_nla(a, attrs, len) {
		if (nla_type(a) == RDMA_NLDEV_ATTR_DEV_INDEX)
			index = nla_u32(a);
		else if (nla_type(a) == RDMA_NLDEV_ATTR_DEV_NAME)
			match = !strncmp(nla_data(a), d->ibdev, nla_len(a));
	}
	if (match)
		d->index = index;
}

static int dev_index_of(const char *ibdev, uint32_t *index)
{
	struct dev_index d = { .ibdev = ibdev, .index = -1 };
	int ret;

	ret = nl_call(RDMA_NLDEV_CMD_GET, true, NULL, NULL, 0, dev_index_cb, &d);
	if (ret)
		return ret;
	if (d.index < 0)
		return -ENODEV;
	*index = d.index;
	return 0;
}

struct find_srq {
	uint32_t handle, pid, id;
	bool found;
};

static void find_srq_cb(const struct nlattr *attrs, int len, void *arg)
{
	const struct nlattr *t, *e, *a;
	struct find_srq *f = arg;

	for_each_nla(t, attrs, len) {
		if (nla_type(t) != RDMA_NLDEV_ATTR_RES_SRQ)
			continue;
		for_each_nla(e, nla_data(t), nla_len(t)) {
			uint32_t id = 0, handle = UINT32_MAX, pid = 0;

			if (nla_type(e) != RDMA_NLDEV_ATTR_RES_SRQ_ENTRY)
				continue;
			for_each_nla(a, nla_data(e), nla_len(e)) {
				if (nla_type(a) == RDMA_NLDEV_ATTR_RES_SRQN)
					id = nla_u32(a);
				else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_HANDLE)
					handle = nla_u32(a);
				else if (nla_type(a) == RDMA_NLDEV_ATTR_RES_PID)
					pid = nla_u32(a);
			}
			if (handle == f->handle && pid == f->pid) {
				f->id = id;
				f->found = true;
			}
		}
	}
}

/* The restrack id of this process's SRQ at @handle on @dev, or -ENOENT. */
static int find_srq(uint32_t dev, uint32_t handle, uint32_t *id)
{
	uint16_t type = RDMA_NLDEV_ATTR_DEV_INDEX;
	struct find_srq f = { .handle = handle, .pid = getpid() };
	int ret;

	ret = nl_call(RDMA_NLDEV_CMD_RES_SRQ_GET, true, &type, &dev, 1, find_srq_cb, &f);
	if (ret)
		return ret;
	if (!f.found)
		return -ENOENT;
	*id = f.id;
	return 0;
}

struct raw {
	uint8_t data[1024];
	int len;
};

static void raw_cb(const struct nlattr *attrs, int len, void *arg)
{
	const struct nlattr *a;
	struct raw *r = arg;

	for_each_nla(a, attrs, len)
		if (nla_type(a) == RDMA_NLDEV_ATTR_RES_RAW && nla_len(a) <= (int)sizeof(r->data)) {
			memcpy(r->data, nla_data(a), nla_len(a));
			r->len = nla_len(a);
		}
}

/* Read @bits bits at big-endian bit offset @off, as MLX5_GET() does. */
static uint32_t prm_get(const uint8_t *p, unsigned int off, unsigned int bits)
{
	uint32_t dw;

	memcpy(&dw, p + off / 32 * 4, sizeof(dw));
	dw = be32toh(dw);
	return (dw >> (32 - off % 32 - bits)) & (bits == 32 ? ~0u : (1u << bits) - 1);
}

/* struct mlx5_ifc_rmpc_bits: state at bit 0x8, wq at 0x180. */
#define RMPC_WQ		0x180
#define RMPC_LEN	((RMPC_WQ + 0x120) / 8)

static int read_rmp(uint32_t dev, uint32_t handle, struct rmp_state *st)
{
	uint16_t types[] = { RDMA_NLDEV_ATTR_DEV_INDEX, RDMA_NLDEV_ATTR_RES_SRQN };
	uint32_t vals[] = { dev, 0 };
	struct raw r = {};
	int ret;

	ret = find_srq(dev, handle, &vals[1]);
	if (ret)
		return ret;
	ret = nl_call(RDMA_NLDEV_CMD_RES_SRQ_GET_RAW, false, types, vals, 2, raw_cb, &r);
	if (ret)
		return ret;
	if (r.len < RMPC_LEN)
		return fprintf(stderr, "raw SRQ entry of %d bytes\n", r.len), -EINVAL;
	st->state = prm_get(r.data, 0x8, 4);
	st->lwm = prm_get(r.data, RMPC_WQ + 0x30, 16);
	st->pdn = prm_get(r.data, RMPC_WQ + 0x48, 24);
	st->log_wq_stride = prm_get(r.data, RMPC_WQ + 0x10c, 4);
	st->log_wq_sz = prm_get(r.data, RMPC_WQ + 0x11b, 5);
	return 0;
}

static bool rmp_eq(const struct rmp_state *a, const struct rmp_state *b)
{
	return a->state == b->state && a->lwm == b->lwm && a->pdn == b->pdn &&
	       a->log_wq_sz == b->log_wq_sz && a->log_wq_stride == b->log_wq_stride;
}

static void show_rmp(const char *what, const struct rmp_state *s)
{
	printf("  %-12s state %u lwm %u pdn 0x%x log_wq_sz %u log_wq_stride %u\n", what,
	       s->state, s->lwm, s->pdn, s->log_wq_sz, s->log_wq_stride);
}

/* ---- the holder ---- */

static int post_recvs(struct ibv_srq *srq, int count)
{
	struct ibv_recv_wr wr = {}, *bad;
	int i;

	for (i = 0; i < count; i++) {
		wr.wr_id = i;
		if (ibv_post_srq_recv(srq, &wr, &bad))
			return -1;
	}
	return 0;
}

static int take(uint32_t dev, struct src *s)
{
	struct ibv_srq_attr a;
	int ret;

	ret = query_srq(ctx->cmd_fd, s->srq->handle, &s->blob, &s->user_handle);
	if (ret)
		return fprintf(stderr, "%s: VFMIG_QUERY_SRQ: %s\n", s->name, strerror(-ret)), -1;
	if (ibv_query_srq(s->srq, &a))
		return fprintf(stderr, "%s: ibv_query_srq: %s\n", s->name, strerror(errno)), -1;
	s->max_wr = a.max_wr;
	s->max_sge = a.max_sge;
	s->srq_limit = a.srq_limit;
	ret = read_rmp(dev, s->srq->handle, &s->rmp);
	if (ret)
		return fprintf(stderr, "%s: netlink raw SRQ entry: %s\n", s->name,
			       strerror(-ret)), -1;
	printf("  %s  handle %u srqn 0x%x max_wr %u max_sge %u srq_limit %u\n", s->name,
	       s->srq->handle, s->blob.srqn, s->max_wr, s->max_sge, s->srq_limit);
	show_rmp("source RMP", &s->rmp);
	return 0;
}

/* RESTORE_SRQ arguments that restore @s exactly. */
static void args_for(const struct src *s, uint32_t pd_handle, int event_fd,
		     struct restore_args *r)
{
	memset(r, 0, sizeof(*r));
	r->handle = s->srq->handle;
	r->pd = pd_handle;
	r->type = SRQT_BASIC;
	r->max_wr = s->max_wr;
	r->max_sge = s->max_sge;
	r->limit = s->srq_limit;
	r->reported = s->reported;
	r->user_handle = s->user_handle;
	r->event_fd = event_fd;
	r->blob = s->blob;
}

static void refusals(int rfd, uint32_t pd_handle, uint32_t src_pd, int event_fd,
		     const struct src *a, uint32_t free_handle)
{
	struct restore_args r;
	int ret;

	printf("\n== refused restores\n");
	args_for(a, src_pd, -1, &r);
	r.handle = free_handle;
	ret = restore_srq(ctx->cmd_fd, &r);
	check(ret == -EPERM, "on the source context, not in restore mode: %s",
	      strerror(-ret));

	args_for(a, pd_handle, event_fd, &r);
	r.handle = free_handle;
	r.type = SRQT_XRC;
	ret = restore_srq(rfd, &r);
	check(ret == -EOPNOTSUPP, "of an XRC SRQ: %s", strerror(-ret));

	args_for(a, pd_handle, event_fd, &r);
	r.handle = free_handle;
	r.max_wr--;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "max_wr %u, blob's %u: %s", r.max_wr, a->blob.max_wr,
	      strerror(-ret));

	args_for(a, pd_handle, event_fd, &r);
	r.handle = free_handle;
	r.blob.wqe_shift++;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "wqe_shift %u, the geometry's %u: %s", r.blob.wqe_shift,
	      a->blob.wqe_shift, strerror(-ret));

	args_for(a, pd_handle, event_fd, &r);
	r.handle = free_handle;
	r.blob.flags |= 1u << 31;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "unknown flag 0x%x: %s", 1u << 31, strerror(-ret));

	args_for(a, pd_handle, event_fd, &r);
	r.handle = free_handle;
	r.blob.reserved = 1;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "reserved 1: %s", strerror(-ret));
}

static bool restore_one(int rfd, uint32_t dev, uint32_t pd_handle, int event_fd,
			const struct src *s)
{
	struct mlx5_ib_restore_srq_req blob;
	struct restore_args r;
	struct rmp_state rmp;
	uint64_t uh;
	int ret;

	printf("\n== %s\n", s->name);
	args_for(s, pd_handle, event_fd, &r);
	ret = restore_srq(rfd, &r);
	check(!ret, "RESTORE_SRQ at handle %u%s: %s", r.handle,
	      event_fd >= 0 ? " with EVENT_FD" : ", default async file",
	      ret ? strerror(-ret) : "ok");
	if (ret)
		return false;
	check(r.resp_max_wr == s->max_wr && r.resp_max_sge == s->max_sge,
	      "response max_wr %u max_sge %u (source %u %u)", r.resp_max_wr,
	      r.resp_max_sge, s->max_wr, s->max_sge);

	ret = query_srq(rfd, r.handle, &blob, &uh);
	check(!ret, "VFMIG_QUERY_SRQ of the restored SRQ: %s", ret ? strerror(-ret) : "ok");
	if (!ret) {
		check(!memcmp(&blob, &s->blob, sizeof(blob)),
		      "blob: srqn 0x%x wqe_shift %u max_wr %u max_gs %u (source 0x%x %u %u %u)",
		      blob.srqn, blob.wqe_shift, blob.max_wr, blob.max_gs, s->blob.srqn,
		      s->blob.wqe_shift, s->blob.max_wr, s->blob.max_gs);
		check(uh == s->user_handle, "user_handle 0x%llx (source 0x%llx)",
		      (unsigned long long)uh, (unsigned long long)s->user_handle);
	}

	ret = read_rmp(dev, r.handle, &rmp);
	check(!ret, "netlink raw entry of the restored SRQ: %s", ret ? strerror(-ret) : "ok");
	if (!ret) {
		show_rmp("restored RMP", &rmp);
		check(rmp_eq(&rmp, &s->rmp), "RMP state, lwm, PD and geometry as on the source");
	}
	return true;
}

/* MODIFY_SRQ and QUERY_SRQ reach firmware through the adopted RMP. */
static void firmware_takes(int rfd, uint32_t dev, const struct src *a)
{
	struct ib_uverbs_query_srq_resp q = {};
	struct rmp_state rmp;
	int ret;

	printf("\n== firmware commands on A\n");
	ret = write_query_srq(rfd, a->srq->handle, &q);
	check(!ret && q.srq_limit == a->srq_limit && q.max_wr == a->max_wr,
	      "QUERY_SRQ: %s, max_wr %u srq_limit %u (source %u %u)",
	      ret ? strerror(-ret) : "ok", q.max_wr, q.srq_limit, a->max_wr, a->srq_limit);
	ret = write_arm_srq(rfd, a->srq->handle, REARM);
	check(!ret, "MODIFY_SRQ arming limit %d: %s", REARM, ret ? strerror(-ret) : "ok");
	ret = read_rmp(dev, a->srq->handle, &rmp);
	check(!ret && rmp.lwm == REARM, "RMP lwm after it: %u", rmp.lwm);
}

static struct ibv_device *find_dev(struct ibv_device **list, int n, const char *ibdev)
{
	int i;

	for (i = 0; list && i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev))
			return list[i];
	return NULL;
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = SRQ_WR, .max_sge = 1 } };
	struct ibv_srq_attr mattr = { .srq_limit = LIMIT };
	static struct src srcs[2] = {
		{ .name = "A", .reported = 3 },
		{ .name = "B", .reported = 0 },
	};
	struct src *a = &srcs[0], *b = &srcs[1];
	struct mlx5_ib_restore_pd_req pd_blob;
	static struct uctx_snap snap;
	bool restored[2] = {};
	struct ibv_device **list;
	struct ibv_device *dev;
	char dst[64], cdev[PATH_MAX];
	uint32_t src_index, dst_index, id;
	unsigned int k;
	int n, ret, rfd, efd;
	struct ibv_pd *pd;

	if (argc != 2)
		return fprintf(stderr, "usage: %s <source ibdev>\n", argv[0]), 2;
	nl_fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_RDMA);
	if (nl_fd < 0)
		return fprintf(stderr, "netlink: %s\n", strerror(errno)), 2;
	list = ibv_get_device_list(&n);
	dev = find_dev(list, n, argv[1]);
	ctx = dev ? ibv_open_device(dev) : NULL;
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", argv[1]), 2;
	ibv_free_device_list(list);
	ret = dev_index_of(argv[1], &src_index);
	if (ret)
		return fprintf(stderr, "netlink index of %s: %s\n", argv[1], strerror(-ret)), 2;

	pd = ibv_alloc_pd(ctx);
	for (k = 0; pd && k < ARRAY_SIZE(srcs); k++) {
		srcs[k].srq = ibv_create_srq(pd, &sia);
		if (!srcs[k].srq)
			break;
	}
	if (!pd || k < ARRAY_SIZE(srcs))
		return fprintf(stderr, "pd/srq: %s\n", strerror(errno)), 2;
	if (post_recvs(a->srq, POSTED) || ibv_modify_srq(a->srq, &mattr, IBV_SRQ_LIMIT))
		return fprintf(stderr, "SRQ A setup: %s\n", strerror(errno)), 2;

	printf("== source %s\n", argv[1]);
	ret = snapshot_uctx(ctx->cmd_fd, &snap);
	if (ret)
		return fprintf(stderr, "ucontext snapshot: %s\n", strerror(-ret)), 2;
	printf("  ucontext: %s, %u %s, tdn 0x%x%s\n", snap.dyn ? "dyn UARs" : "static UARs",
	       snap.n, snap.dyn ? "records" : "sys pages", snap.meta.tdn,
	       snap.meta.flags & MLX5_IB_VFMIG_UCTX_META_F_TDN ? " (adoptable)" : "");
	ret = query_pd(ctx->cmd_fd, pd->handle, &pd_blob);
	if (ret)
		return fprintf(stderr, "VFMIG_QUERY_PD: %s\n", strerror(-ret)), 2;
	for (k = 0; k < ARRAY_SIZE(srcs); k++)
		if (take(src_index, &srcs[k]))
			return 2;
	check(a->srq_limit == LIMIT && a->rmp.lwm == LIMIT,
	      "A: srq_limit %u, lwm %u", a->srq_limit, a->rmp.lwm);
	check(b->srq_limit == 0 && b->rmp.lwm == 0, "B: srq_limit %u, lwm %u",
	      b->srq_limit, b->rmp.lwm);

	printf("READY\n");
	fflush(stdout);
	if (!fgets(dst, sizeof(dst), stdin))
		return fprintf(stderr, "no destination ibdev on stdin\n"), 2;
	dst[strcspn(dst, "\n")] = 0;

	printf("\n== destination %s\n", dst);
	list = ibv_get_device_list(&n);
	dev = find_dev(list, n, dst);
	if (!dev)
		return fprintf(stderr, "no device %s\n", dst), 2;
	snprintf(cdev, sizeof(cdev), "/dev/infiniband/%s", dev->dev_name);
	ibv_free_device_list(list);
	ret = dev_index_of(dst, &dst_index);
	if (ret)
		return fprintf(stderr, "netlink index of %s: %s\n", dst, strerror(-ret)), 2;
	rfd = open(cdev, O_RDWR | O_CLOEXEC);
	ret = rfd < 0 ? -errno : restore_get_context(rfd, &snap);
	if (ret)
		return fprintf(stderr, "GET_CONTEXT(VFMIG_RESTORE) on %s: %s\n", cdev,
			       strerror(-ret)), 2;
	ret = restore_uctx(rfd, &snap);
	if (ret)
		return fprintf(stderr, "%s: %s\n", snap.dyn ? "VFMIG_RESTORE_DYN_UARS" :
			       "VFMIG_RESTORE_UCONTEXT", strerror(-ret)), 2;
	efd = async_alloc(rfd);
	if (efd < 0)
		return fprintf(stderr, "ASYNC_EVENT_ALLOC: %s\n", strerror(-efd)), 2;
	ret = restore_pd(rfd, pd->handle, &pd_blob);
	if (ret)
		return fprintf(stderr, "RESTORE_PD pdn 0x%x: %s\n", pd_blob.pdn,
			       strerror(-ret)), 2;
	printf("  restore-mode context on %s, PD 0x%x at handle %u\n", cdev, pd_blob.pdn,
	       pd->handle);

	refusals(rfd, pd->handle, pd->handle, efd, a, b->srq->handle + 100);
	restored[0] = restore_one(rfd, dst_index, pd->handle, efd, a);
	restored[1] = restore_one(rfd, dst_index, pd->handle, -1, b);
	if (restored[0]) {
		struct restore_args r;

		args_for(a, pd->handle, efd, &r);
		ret = restore_srq(rfd, &r);
		check(ret == -EBUSY, "A again at its restored handle: %s", strerror(-ret));
		firmware_takes(rfd, dst_index, a);
	}

	printf("\n== destroy\n");
	for (k = 0; k < ARRAY_SIZE(srcs); k++) {
		if (!restored[k])
			continue;
		ret = destroy_srq(rfd, srcs[k].srq->handle);
		check(ret == (int)srcs[k].reported, "%s: events_reported %d (restored with %u)",
		      srcs[k].name, ret, srcs[k].reported);
		ret = find_srq(dst_index, srcs[k].srq->handle, &id);
		check(ret == -ENOENT, "%s: no longer in netlink: %s", srcs[k].name,
		      strerror(-ret));
	}
	close(efd);
	close(rfd);

	for (k = 0; k < ARRAY_SIZE(srcs); k++)
		ibv_destroy_srq(srcs[k].srq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	fflush(stdout);
	return failed;
}
