// SPDX-License-Identifier: GPL-2.0
/*
 * Holder for srq_qp_restore_vf.sh: restores an RC QP on a basic SRQ on
 * mlx5 in one process, across SAVE_VHCA_STATE and LOAD_VHCA_STATE,
 * without CRIU, and sends through it.
 *
 *   srq_qp_restore_vf_holder <source ibdev> <sgid_index>
 *
 * On the source VF it creates, with libibverbs, a PD, two CQs, a basic
 * SRQ A with receives 0..7 posted and limit 4 armed, an RC QP X on A and
 * an RC QP S connected to X through GID <sgid_index>. S sends 3
 * messages, which consume receives 0..2. It takes the ucontext snapshot
 * and the PD's, CQs', SRQ's and QPs' vfmig blobs, prints "READY" and
 * reads the destination ibdev from stdin. The script then suspends and
 * SAVEs the source VF, LOADs the destination and binds it.
 *
 * On the destination it opens a restore-mode context on a new FD, seeds
 * it from the snapshot, and restores the PD, the CQs, A, X on A and S at
 * their source handles. It checks the refusals of RESTORE_QP naming a CQ
 * as the SRQ and of a blob giving X a receive queue, and that A cannot
 * be destroyed under X. It then maps each restored UAR over the source's,
 * as CRIU does, so that libmlx5's own post and poll on the source
 * objects drive the restored ones, and checks that:
 *
 *   - 2 more messages from S consume receives 3 and 4, and A's limit
 *     event arrives on the restored async file;
 *   - a receive posted with ibv_post_srq_recv() after them completes
 *     after 5..7: the receives complete oldest first, from the restored
 *     doorbell record;
 *   - CHECKPOINT_QUERY_EVENTS of A counts the event read, and destroying
 *     the restored objects returns the events_reported expected.
 *
 * It then prints "RESUME" and waits for a line on stdin, while the
 * script resumes the source VF, before freeing the source objects.
 * Prints PASS or FAIL; exit 0 if every check passes, 1 if one fails,
 * 2 on setup errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5-abi.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>
#include <rdma/ib_user_verbs.h>
#include <rdma/rdma_user_ioctl_cmds.h>

#define SRQ_WR		16
#define POSTED		8
#define LIMIT		4
#define BEFORE		3	/* receives consumed before SAVE */
#define LATE_WR_ID	100
#define MAX_UARS	512

#define SRQT_BASIC	0	/* enum ib_uverbs_srq_type */
#define QPT_RC		2	/* enum ib_qp_type */

/* include/uapi/rdma/ib_user_ioctl_verbs.h */
struct uobj_events {
	uint64_t user_handle;
	uint32_t async_file_id;
	uint32_t comp_channel_id;
	uint32_t async_events_reported;
	uint32_t comp_events_reported;
	uint32_t async_events_queued;
	uint32_t comp_events_queued;
};

/* The source ucontext, as QUERY_UCONTEXT or QUERY_DYN_UARS reported it. */
struct uctx_snap {
	struct mlx5_ib_vfmig_ucontext_meta meta;
	bool dyn;
	uint32_t uar[MAX_UARS], bfreg[MAX_UARS];
	struct mlx5_ib_vfmig_dyn_uar_record rec[MAX_UARS];
	uint32_t n;				/* UARs or records */
};

struct cq_snap {
	struct ibv_cq *cq;
	struct mlx5_ib_restore_cq_req blob;
	uint32_t cqe, vector, flags;
};

struct qp_snap {
	struct ibv_qp *qp;
	struct mlx5_ib_restore_qp_req blob;
	uint64_t user_handle;
	uint32_t create_flags, state;
	struct ib_uverbs_qp_cap cap;
};

struct call {
	struct ib_uverbs_ioctl_hdr hdr;
	struct ib_uverbs_attr attrs[20];
};

static struct ibv_context *ctx;
static int sgid_index;
static int failed;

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

static int restore_dyn_uars(int fd, const struct uctx_snap *s)
{
	struct call c;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_RESTORE_DYN_UARS);
	attr_in(&c, MLX5_IB_ATTR_VFMIG_RESTORE_DYN_UARS_RECORDS, s->rec,
		s->n * sizeof(s->rec[0]));
	return call_do(fd, &c);
}

/* ---- dump-side queries ---- */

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

static int query_cq(int fd, struct cq_snap *q)
{
	struct call c;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_CQ);
	attr_val(&c, MLX5_IB_ATTR_VFMIG_QUERY_CQ_HANDLE, q->cq->handle);
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_BLOB, &q->blob, sizeof(q->blob));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_CQE, &q->cqe, sizeof(q->cqe));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_COMP_VECTOR, &q->vector,
		 sizeof(q->vector));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_CQ_RESP_FLAGS, &q->flags, sizeof(q->flags));
	return call_do(fd, &c);
}

static int query_qp(int fd, struct qp_snap *q)
{
	struct ibv_qp_init_attr init;
	struct ibv_qp_attr a;
	struct call c;
	int ret;

	call_init(&c, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_QP);
	attr_val(&c, MLX5_IB_ATTR_VFMIG_QUERY_QP_HANDLE, q->qp->handle);
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_BLOB, &q->blob, sizeof(q->blob));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_USER_HANDLE, &q->user_handle,
		 sizeof(q->user_handle));
	attr_out(&c, MLX5_IB_ATTR_VFMIG_QUERY_QP_RESP_CREATE_FLAGS, &q->create_flags,
		 sizeof(q->create_flags));
	ret = call_do(fd, &c);
	if (ret)
		return ret;
	if (ibv_query_qp(q->qp, &a, IBV_QP_STATE | IBV_QP_CAP, &init))
		return -errno;
	q->state = a.qp_state;
	q->cap.max_send_wr = a.cap.max_send_wr;
	q->cap.max_recv_wr = a.cap.max_recv_wr;
	q->cap.max_send_sge = a.cap.max_send_sge;
	q->cap.max_recv_sge = a.cap.max_recv_sge;
	q->cap.max_inline_data = a.cap.max_inline_data;
	return 0;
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

static int query_srq_events(int fd, uint32_t handle, struct uobj_events *ev)
{
	struct call c;

	memset(ev, 0xff, sizeof(*ev));
	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_CHECKPOINT_QUERY_EVENTS);
	attr_val(&c, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_SRQ_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_RESP, ev, sizeof(*ev));
	return call_do(fd, &c);
}

/* ---- restores ---- */

static int restore_pd(int fd, uint32_t handle, const struct mlx5_ib_restore_pd_req *blob)
{
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_PD);
	attr_in(&c, UVERBS_ATTR_RESTORE_PD_HANDLE, &handle, sizeof(handle));
	attr_in(&c, UVERBS_ATTR_UHW_IN, blob, sizeof(*blob));
	return call_do(fd, &c);
}

static int restore_cq(int fd, const struct cq_snap *q, int event_fd)
{
	uint64_t user_handle = (uintptr_t)q->cq, flags = q->flags;
	uint32_t handle = q->cq->handle, resp_cqe;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_CQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_HANDLE, &handle, sizeof(handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_CQE, &q->cqe, sizeof(q->cqe));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_USER_HANDLE, &user_handle, sizeof(user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_COMP_VECTOR, &q->vector, sizeof(q->vector));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_FLAGS, &flags, sizeof(flags));
	attr_val(&c, UVERBS_ATTR_RESTORE_CQ_EVENT_FD, event_fd);
	attr_out(&c, UVERBS_ATTR_RESTORE_CQ_RESP_CQE, &resp_cqe, sizeof(resp_cqe));
	attr_in(&c, UVERBS_ATTR_UHW_IN, &q->blob, sizeof(q->blob));
	return call_do(fd, &c);
}

static int restore_srq(int fd, uint32_t handle, uint32_t pd_handle,
		       const struct mlx5_ib_restore_srq_req *blob, uint32_t max_wr,
		       uint32_t max_sge, uint32_t limit, uint64_t user_handle, int event_fd)
{
	uint32_t reported = 0, resp_max_wr, resp_max_sge;
	uint64_t type = SRQT_BASIC;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_SRQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_HANDLE, &handle, sizeof(handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_PD_HANDLE, pd_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_WR, &max_wr, sizeof(max_wr));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_SGE, &max_sge, sizeof(max_sge));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_LIMIT, &limit, sizeof(limit));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_USER_HANDLE, &user_handle, sizeof(user_handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_WR, &resp_max_wr, sizeof(resp_max_wr));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_SGE, &resp_max_sge,
		 sizeof(resp_max_sge));
	attr_in(&c, UVERBS_ATTR_UHW_IN, blob, sizeof(*blob));
	return call_do(fd, &c);
}

/* @srq_handle < 0 restores a QP with its own receive queue. */
static int restore_qp(int fd, const struct qp_snap *q, const struct mlx5_ib_restore_qp_req *blob,
		      uint32_t pd_handle, uint32_t cq_handle, int64_t srq_handle, int event_fd,
		      uint32_t *qpn)
{
	uint64_t type = QPT_RC, state = q->state;
	uint32_t handle = q->qp->handle, reported = 0;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_QP);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_HANDLE, &handle, sizeof(handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_PD_HANDLE, pd_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE, cq_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE, cq_handle);
	if (srq_handle >= 0)
		attr_val(&c, UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE, srq_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_STATE, &state, sizeof(state));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_USER_HANDLE, &q->user_handle,
		sizeof(q->user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_CAP, &q->cap, sizeof(q->cap));
	if (q->create_flags)
		attr_in(&c, UVERBS_ATTR_RESTORE_QP_CREATE_FLAGS, &q->create_flags,
			sizeof(q->create_flags));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_QP_RESP_QPN, qpn, sizeof(*qpn));
	attr_in(&c, UVERBS_ATTR_UHW_IN, blob, sizeof(*blob));
	return call_do(fd, &c);
}

/* Returns events_reported, or -errno. */
static int destroy_obj(int fd, uint16_t object, uint16_t method, uint16_t handle_attr,
		       uint16_t resp_attr, uint32_t handle)
{
	struct ib_uverbs_destroy_cq_resp resp = {};	/* the largest of the three */
	struct call c;
	int ret;

	call_init(&c, object, method);
	attr_val(&c, handle_attr, handle);
	attr_out(&c, resp_attr, &resp,
		 object == UVERBS_OBJECT_CQ ? sizeof(resp) : sizeof(uint32_t));
	ret = call_do(fd, &c);
	if (ret)
		return ret;
	return object == UVERBS_OBJECT_CQ ? (int)resp.async_events_reported :
	       (int)resp.comp_events_reported;
}

#define destroy_qp(fd, h)  destroy_obj(fd, UVERBS_OBJECT_QP, UVERBS_METHOD_QP_DESTROY, \
				       UVERBS_ATTR_DESTROY_QP_HANDLE, \
				       UVERBS_ATTR_DESTROY_QP_RESP, h)
#define destroy_srq(fd, h) destroy_obj(fd, UVERBS_OBJECT_SRQ, UVERBS_METHOD_SRQ_DESTROY, \
				       UVERBS_ATTR_DESTROY_SRQ_HANDLE, \
				       UVERBS_ATTR_DESTROY_SRQ_RESP, h)
#define destroy_cq(fd, h)  destroy_obj(fd, UVERBS_OBJECT_CQ, UVERBS_METHOD_CQ_DESTROY, \
				       UVERBS_ATTR_DESTROY_CQ_HANDLE, \
				       UVERBS_ATTR_DESTROY_CQ_RESP, h)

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

/* ---- the source's UAR mappings ---- */

/* The address libmlx5 mapped @cdev at file offset @offset, or NULL. */
static void *mapping_at(const char *cdev, uint64_t offset)
{
	unsigned long long start, end, off;
	char line[512], path[256];
	void *found = NULL;
	FILE *f = fopen("/proc/self/maps", "r");

	if (!f)
		return NULL;
	while (!found && fgets(line, sizeof(line), f))
		if (sscanf(line, "%llx-%llx %*s %llx %*s %*u %255s", &start, &end, &off,
			   path) == 4 &&
		    !strcmp(path, cdev) && off == offset)
			found = (void *)(uintptr_t)start;
	fclose(f);
	return found;
}

/*
 * Map each restored UAR over the source's mapping of it, as CRIU's restore
 * does, so the doorbells libmlx5 rings reach the destination. Returns the
 * number remapped, or -errno.
 */
static int remap_uars(const struct uctx_snap *s, const char *src_cdev, int rfd)
{
	void *va, *got;
	uint32_t i;
	int n = 0;

	for (i = 0; i < s->n; i++) {
		va = mapping_at(src_cdev, s->rec[i].mmap_offset);
		if (!va)
			continue;
		got = mmap(va, sysconf(_SC_PAGESIZE), PROT_WRITE, MAP_SHARED | MAP_FIXED, rfd,
			   s->rec[i].mmap_offset);
		if (got == MAP_FAILED)
			return -errno;
		n++;
	}
	return n;
}

/* ---- traffic through libmlx5 ---- */

static int to_rts(struct ibv_qp *qp, uint32_t dest_qpn)
{
	struct ibv_qp_attr a;
	union ibv_gid gid;

	if (ibv_query_gid(ctx, 1, sgid_index, &gid))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_INIT;
	a.port_num = 1;
	a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
			  IBV_QP_ACCESS_FLAGS))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTR;
	a.path_mtu = IBV_MTU_1024;
	a.dest_qp_num = dest_qpn;
	a.max_dest_rd_atomic = 1;
	a.min_rnr_timer = 12;
	a.ah_attr.is_global = 1;
	a.ah_attr.grh.dgid = gid;
	a.ah_attr.grh.sgid_index = sgid_index;
	a.ah_attr.grh.hop_limit = 64;
	a.ah_attr.port_num = 1;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
			  IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
			  IBV_QP_MIN_RNR_TIMER))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	a.timeout = 14;
	a.retry_cnt = 7;
	a.rnr_retry = 7;
	a.max_rd_atomic = 1;
	return ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
			     IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
}

/* Poll @cq for one completion, for up to 10 s. */
static int poll_one(struct ibv_cq *cq, struct ibv_wc *wc)
{
	struct timespec nap = { .tv_nsec = 10 * 1000 * 1000 };
	int i, n;

	for (i = 0; i < 1000; i++) {
		n = ibv_poll_cq(cq, 1, wc);
		if (n)
			return n < 0 ? -1 : 0;
		nanosleep(&nap, NULL);
	}
	return -1;
}

/* A zero-length SEND from @s; 0 once it completes successfully. */
static int send_one(struct ibv_qp *s, struct ibv_cq *cq)
{
	struct ibv_send_wr wr = { .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED },
			   *bad;
	struct ibv_wc wc;

	if (ibv_post_send(s, &wr, &bad) || poll_one(cq, &wc))
		return -1;
	if (wc.status != IBV_WC_SUCCESS) {
		fprintf(stderr, "send completion: %s\n", ibv_wc_status_str(wc.status));
		return -1;
	}
	return 0;
}

/* One message from S; check the receive it consumed on X's CQ, by wr_id. */
static void recv_through(struct ibv_qp *s, struct ibv_cq *s_cq, struct ibv_cq *x_cq,
			 uint32_t qpn, uint64_t want)
{
	struct ibv_wc wc = {};
	int ret;

	ret = send_one(s, s_cq);
	check(!ret, "SEND from the restored S completes");
	if (ret)
		return;
	ret = poll_one(x_cq, &wc);
	check(!ret && wc.status == IBV_WC_SUCCESS && wc.opcode == IBV_WC_RECV &&
	      wc.qp_num == qpn && wc.wr_id == want,
	      "receive completion on the restored X: wr_id %llu status %u qpn 0x%x (want %llu)",
	      (unsigned long long)wc.wr_id, wc.status, wc.qp_num, (unsigned long long)want);
}

/* Wait up to 5 s for an event on @efd, the restored async file. */
static bool read_event(int efd, struct ib_uverbs_async_event_desc *desc)
{
	struct pollfd pfd = { .fd = efd, .events = POLLIN };

	return poll(&pfd, 1, 5000) > 0 && read(efd, desc, sizeof(*desc)) == sizeof(*desc);
}

static struct ibv_device *find_dev(struct ibv_device **list, int n, const char *ibdev)
{
	int i;

	for (i = 0; list && i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev))
			return list[i];
	return NULL;
}

static int post_srq(struct ibv_srq *srq, uint64_t wr_id)
{
	struct ibv_recv_wr wr = { .wr_id = wr_id }, *bad;

	return ibv_post_srq_recv(srq, &wr, &bad);
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = SRQ_WR, .max_sge = 1 } };
	struct ibv_srq_attr sattr = { .srq_limit = LIMIT };
	struct mlx5_ib_restore_srq_req srq_blob;
	struct mlx5_ib_restore_pd_req pd_blob;
	struct mlx5_ib_restore_qp_req bad;
	struct ib_uverbs_async_event_desc desc;
	static struct uctx_snap snap;
	struct cq_snap xcq = {}, scq = {};
	struct qp_snap x = {}, s = {};
	struct ibv_qp_init_attr qia;
	struct ibv_device **list;
	struct ibv_device *dev;
	struct uobj_events ev;
	struct ibv_srq *srq;
	struct ibv_pd *pd;
	struct ibv_wc wc;
	char dst[64], src_cdev[PATH_MAX], cdev[PATH_MAX];
	uint64_t srq_uh;
	uint32_t qpn, i;
	int n, ret, rfd, efd;

	if (argc != 3)
		return fprintf(stderr, "usage: %s <source ibdev> <sgid_index>\n", argv[0]), 2;
	setvbuf(stdout, NULL, _IOLBF, 0);
	sgid_index = atoi(argv[2]);
	list = ibv_get_device_list(&n);
	dev = find_dev(list, n, argv[1]);
	ctx = dev ? ibv_open_device(dev) : NULL;
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", argv[1]), 2;
	snprintf(src_cdev, sizeof(src_cdev), "/dev/infiniband/%s", dev->dev_name);
	ibv_free_device_list(list);

	pd = ibv_alloc_pd(ctx);
	xcq.cq = ibv_create_cq(ctx, 2 * POSTED, NULL, NULL, 0);
	scq.cq = ibv_create_cq(ctx, 2 * POSTED, NULL, NULL, 0);
	srq = pd ? ibv_create_srq(pd, &sia) : NULL;
	if (!pd || !xcq.cq || !scq.cq || !srq)
		return fprintf(stderr, "pd/cq/srq: %s\n", strerror(errno)), 2;
	memset(&qia, 0, sizeof(qia));
	qia.send_cq = xcq.cq;
	qia.recv_cq = xcq.cq;
	qia.srq = srq;
	qia.qp_type = IBV_QPT_RC;
	qia.cap.max_send_wr = 1;
	qia.cap.max_send_sge = 1;
	x.qp = ibv_create_qp(pd, &qia);
	qia.send_cq = scq.cq;
	qia.recv_cq = scq.cq;
	qia.srq = NULL;
	qia.cap.max_send_wr = POSTED;
	qia.cap.max_recv_wr = 1;
	qia.cap.max_recv_sge = 1;
	s.qp = ibv_create_qp(pd, &qia);
	if (!x.qp || !s.qp || to_rts(x.qp, s.qp->qp_num) || to_rts(s.qp, x.qp->qp_num))
		return fprintf(stderr, "RC pair on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;
	for (i = 0; i < POSTED; i++)
		if (post_srq(srq, i))
			return fprintf(stderr, "post: %s\n", strerror(errno)), 2;
	if (ibv_modify_srq(srq, &sattr, IBV_SRQ_LIMIT) || ibv_query_srq(srq, &sattr))
		return fprintf(stderr, "SRQ limit: %s\n", strerror(errno)), 2;

	printf("== source %s: SRQ %u, X 0x%x on it, S 0x%x\n", argv[1], srq->handle,
	       x.qp->qp_num, s.qp->qp_num);
	for (i = 0; i < BEFORE; i++) {
		ret = send_one(s.qp, scq.cq) || poll_one(xcq.cq, &wc);
		check(!ret && wc.status == IBV_WC_SUCCESS && wc.wr_id == i,
		      "before SAVE: receive wr_id %llu (want %u)", (unsigned long long)wc.wr_id,
		      i);
	}

	ret = snapshot_uctx(ctx->cmd_fd, &snap);
	if (ret)
		return fprintf(stderr, "ucontext snapshot: %s\n", strerror(-ret)), 2;
	if (!snap.dyn)
		return fprintf(stderr, "static UARs: remapping them is not done here\n"), 2;
	ret = query_pd(ctx->cmd_fd, pd->handle, &pd_blob);
	ret = ret ?: query_cq(ctx->cmd_fd, &xcq);
	ret = ret ?: query_cq(ctx->cmd_fd, &scq);
	ret = ret ?: query_srq(ctx->cmd_fd, srq->handle, &srq_blob, &srq_uh);
	ret = ret ?: query_qp(ctx->cmd_fd, &x);
	ret = ret ?: query_qp(ctx->cmd_fd, &s);
	if (ret)
		return fprintf(stderr, "vfmig queries: %s\n", strerror(-ret)), 2;
	printf("  %u dyn UAR records; SRQ srqn 0x%x limit %u; X rq_wqe_count %u state %u\n",
	       snap.n, srq_blob.srqn, sattr.srq_limit, x.blob.rq_wqe_count, x.state);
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
	rfd = open(cdev, O_RDWR | O_CLOEXEC);
	ret = rfd < 0 ? -errno : restore_get_context(rfd, &snap);
	ret = ret ?: restore_dyn_uars(rfd, &snap);
	if (ret)
		return fprintf(stderr, "restore-mode context on %s: %s\n", cdev,
			       strerror(-ret)), 2;
	efd = async_alloc(rfd);
	if (efd < 0)
		return fprintf(stderr, "ASYNC_EVENT_ALLOC: %s\n", strerror(-efd)), 2;
	ret = restore_pd(rfd, pd->handle, &pd_blob);
	check(!ret, "RESTORE_PD at handle %u: %s", pd->handle, ret ? strerror(-ret) : "ok");
	ret = ret ?: restore_cq(rfd, &xcq, efd);
	ret = ret ?: restore_cq(rfd, &scq, efd);
	check(!ret, "RESTORE_CQ of both CQs: %s", ret ? strerror(-ret) : "ok");
	ret = ret ?: restore_srq(rfd, srq->handle, pd->handle, &srq_blob, sattr.max_wr,
				 sattr.max_sge, sattr.srq_limit, srq_uh, efd);
	check(!ret, "RESTORE_SRQ at handle %u: %s", srq->handle, ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;

	printf("\n== refused restores\n");
	ret = restore_qp(rfd, &x, &x.blob, pd->handle, xcq.cq->handle, xcq.cq->handle, efd,
			 &qpn);
	check(ret == -EINVAL, "X naming a CQ as its SRQ: %s", strerror(-ret));
	bad = x.blob;
	bad.rq_wqe_count = 1;
	bad.rq_wqe_shift = 6;
	ret = restore_qp(rfd, &x, &bad, pd->handle, xcq.cq->handle, srq->handle, efd, &qpn);
	check(ret == -EINVAL, "X on the SRQ with a receive queue in its blob: %s",
	      strerror(-ret));
	if (!ret)
		destroy_qp(rfd, x.qp->handle);

	printf("\n== QPs\n");
	ret = restore_qp(rfd, &x, &x.blob, pd->handle, xcq.cq->handle, srq->handle, efd, &qpn);
	check(!ret && qpn == x.qp->qp_num, "RESTORE_QP of X on the SRQ: qpn 0x%x: %s", qpn,
	      ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	ret = restore_qp(rfd, &s, &s.blob, pd->handle, scq.cq->handle, -1, efd, &qpn);
	check(!ret && qpn == s.qp->qp_num, "RESTORE_QP of S: qpn 0x%x: %s", qpn,
	      ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	ret = destroy_srq(rfd, srq->handle);
	check(ret == -EBUSY, "destroying the SRQ under X: %s", strerror(-ret));
	ret = remap_uars(&snap, src_cdev, rfd);
	check(ret > 0, "restored UARs mapped over the source's: %d of %u records",
	      ret, snap.n);
	if (ret <= 0)
		return 2;

	printf("\n== traffic through libmlx5\n");
	recv_through(s.qp, scq.cq, xcq.cq, x.qp->qp_num, BEFORE);
	recv_through(s.qp, scq.cq, xcq.cq, x.qp->qp_num, BEFORE + 1);
	check(read_event(efd, &desc) && desc.element == srq_uh &&
	      desc.event_type == IBV_EVENT_SRQ_LIMIT_REACHED,
	      "SRQ_LIMIT_REACHED on the restored file with %u receives left",
	      POSTED - BEFORE - 2);
	check(!post_srq(srq, LATE_WR_ID), "ibv_post_srq_recv() of wr_id %u after the restore",
	      LATE_WR_ID);
	for (i = BEFORE + 2; i < POSTED; i++)
		recv_through(s.qp, scq.cq, xcq.cq, x.qp->qp_num, i);
	recv_through(s.qp, scq.cq, xcq.cq, x.qp->qp_num, LATE_WR_ID);
	ret = query_srq_events(rfd, srq->handle, &ev);
	check(!ret && ev.user_handle == srq_uh && ev.async_events_reported == 1 &&
	      ev.async_events_queued == 0,
	      "QUERY_EVENTS of the restored SRQ: reported %u queued %u: %s",
	      ev.async_events_reported, ev.async_events_queued, ret ? strerror(-ret) : "ok");

	printf("\n== destroy\n");
	ret = destroy_qp(rfd, x.qp->handle);
	check(ret == 0, "X: events_reported %d", ret);
	ret = destroy_qp(rfd, s.qp->handle);
	check(ret == 0, "S: events_reported %d", ret);
	ret = destroy_srq(rfd, srq->handle);
	check(ret == 1, "SRQ: events_reported %d (the limit event)", ret);
	ret = destroy_cq(rfd, xcq.cq->handle);
	check(ret >= 0, "X's CQ: %s", ret < 0 ? strerror(-ret) : "ok");
	ret = destroy_cq(rfd, scq.cq->handle);
	check(ret >= 0, "S's CQ: %s", ret < 0 ? strerror(-ret) : "ok");
	close(efd);
	close(rfd);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	printf("RESUME\n");
	fflush(stdout);
	if (!fgets(dst, sizeof(dst), stdin))
		return failed;

	/* Step by step, so a teardown that wedges names its call. */
	printf("\n== source teardown on %s\n", argv[1]);
	printf("  destroy X: %d\n", ibv_destroy_qp(x.qp));
	printf("  destroy S: %d\n", ibv_destroy_qp(s.qp));
	printf("  destroy SRQ: %d\n", ibv_destroy_srq(srq));
	printf("  destroy X's CQ: %d\n", ibv_destroy_cq(xcq.cq));
	printf("  destroy S's CQ: %d\n", ibv_destroy_cq(scq.cq));
	printf("  dealloc PD: %d\n", ibv_dealloc_pd(pd));
	printf("  close the source context: %d\n", ibv_close_device(ctx));
	printf("  exiting (unmaps the restored UARs)\n");
	return failed;
}
