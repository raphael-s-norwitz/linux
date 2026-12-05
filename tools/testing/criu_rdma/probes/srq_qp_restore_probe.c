// SPDX-License-Identifier: GPL-2.0
/*
 * Restores an RC QP on a basic SRQ on rxe in one process, without CRIU,
 * and sends through it: UVERBS_METHOD_RESTORE_QP with an SRQ handle, and
 * the SRQ forms of CHECKPOINT_QUERY_EVENTS and RESTORE_EVENTS.
 *
 *   srq_qp_restore_probe <rxe ibdev> <sgid_index>
 *
 * The source context has a basic SRQ A with receives 0..7 posted and
 * limit 4 armed, an RC QP X on A, and an RC QP S connected to X through
 * GID <sgid_index>. S sends 3 messages, which consume receives 0..2.
 * With the context frozen, the probe takes A's, X's and X's CQ's rxe
 * blobs and images, then destroys X so that its QP number is free, and
 * thaws the context.
 *
 * A restore-mode context on a second FD of the device then gets a PD, an
 * async event file, the CQ, A and X at their source handles, ring
 * offsets and QP number. The probe checks:
 *
 *   - the refusals: RESTORE_QP naming a CQ as its SRQ, and a blob that
 *     gives a QP on an SRQ receive queue cursors;
 *   - that A cannot be destroyed while X is on it;
 *   - CHECKPOINT_QUERY_EVENTS of A on both contexts, and a limit event
 *     restored on A with RESTORE_EVENTS and read back;
 *   - after a thaw, that 2 more messages from S consume receives 3 and 4,
 *     raise A's limit event on the restored file, and that a receive
 *     written into the restored ring after them completes after 5..7:
 *     the receives complete oldest first, from the restored consumer;
 *   - the events_reported that destroying X and A returns.
 *
 * Exit 0 if every check passes, 1 if one fails, 2 on setup errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/rxe_user_ioctl_cmds.h"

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

/* Older installed <linux/stddef.h> lack it; the tree's rxe header uses it. */
#ifndef __DECLARE_FLEX_ARRAY
#define __DECLARE_FLEX_ARRAY(T, member) T member[0]
#endif
#include "../../../../include/uapi/rdma/rdma_user_rxe.h"

#define SRQ_WR		16
#define LIMIT		4
#define BEFORE		3	/* receives consumed before the dump */
#define POSTED		8
#define LATE_WR_ID	100
#define IMAGE_MAX	4096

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

/* include/uapi/rdma/ib_user_ioctl_verbs.h */
struct queued_event {
	uint64_t element;
	uint32_t event_type;
	uint32_t obj_type;
	uint32_t obj_handle;
	uint32_t reserved;
};

/* struct rxe_alloc_ucontext_req */
struct rxe_uctx_req {
	uint32_t flags;
	uint32_t reserved;
};
#define RXE_RESTORE_MODE (1u << 0)

#define SRQT_BASIC	0	/* enum ib_uverbs_srq_type */
#define QPT_RC		2	/* enum ib_qp_type */
#define QPS_RTS		3	/* enum ib_qp_state */
#define WC_RECV		128	/* enum ib_wc_opcode */

struct call {
	struct ib_uverbs_ioctl_hdr hdr;
	struct ib_uverbs_attr attrs[20];
};

static struct ibv_context *ctx;
static struct ibv_pd *pd;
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
	if (!ok)
		failed = 1;
}

static bool is_rxe(const char *ibdev)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/parent", ibdev);
	return !access(path, F_OK);
}

static void call_init(struct call *c, uint16_t object, uint16_t method)
{
	memset(c, 0, sizeof(*c));
	c->hdr.object_id = object;
	c->hdr.method_id = method;
	c->hdr.driver_id = RDMA_DRIVER_RXE;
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

static int freeze_context(int fd, uint8_t freeze)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_FREEZE_CONTEXT);
	attr_in(&c, RXE_IB_ATTR_FREEZE_CONTEXT_FREEZE, &freeze, sizeof(freeze));
	return call_do(fd, &c);
}

struct srq_image {
	struct rxe_restore_srq_req blob;
	uint8_t image[IMAGE_MAX];
	uint64_t user_handle;
	uint32_t max_sge;
};

struct cq_image {
	struct rxe_query_cq_resp blob;
	uint8_t image[IMAGE_MAX];
	uint32_t handle, cqe;
};

/* The RESTORE_QP UHW: the blob, then the SQ image and responder resources. */
struct qp_image {
	struct rxe_restore_qp_req blob;
	uint8_t tail[2 * IMAGE_MAX];
	uint64_t user_handle;
	struct ib_uverbs_qp_cap cap;
	uint32_t handle, qpn;
};

static int query_srq(int fd, uint32_t handle, struct srq_image *s)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_SRQ);
	attr_val(&c, RXE_IB_ATTR_QUERY_SRQ_HANDLE, handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB, &s->blob, sizeof(s->blob));
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE, &s->user_handle,
		 sizeof(s->user_handle));
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE, s->image, IMAGE_MAX);
	return call_do(fd, &c);
}

static int query_cq(int fd, uint32_t handle, struct cq_image *q)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_CQ);
	attr_val(&c, RXE_IB_ATTR_QUERY_CQ_HANDLE, handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_CQ_RESP_BLOB, &q->blob, sizeof(q->blob));
	attr_out(&c, RXE_IB_ATTR_QUERY_CQ_RESP_CQE_IMAGE, q->image, IMAGE_MAX);
	return call_do(fd, &c);
}

static int query_qp(int fd, uint32_t handle, struct qp_image *q)
{
	static uint8_t sq[IMAGE_MAX], res[IMAGE_MAX];
	struct rxe_restore_qp_req *b = &q->blob;
	struct call c;
	int ret;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_QP);
	attr_val(&c, RXE_IB_ATTR_QUERY_QP_HANDLE, handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_BLOB, b, sizeof(*b));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE, &q->user_handle,
		 sizeof(q->user_handle));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE, sq, sizeof(sq));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_RES, res, sizeof(res));
	ret = call_do(fd, &c);
	if (ret)
		return ret;
	if (b->rq_image_bytes || b->sq_image_bytes > IMAGE_MAX ||
	    b->res_image_bytes > IMAGE_MAX)
		return -E2BIG;
	memcpy(q->tail, sq, b->sq_image_bytes);
	memcpy(q->tail + b->sq_image_bytes, res, b->res_image_bytes);
	return 0;
}

static int restore_context(int fd)
{
	struct rxe_uctx_req req = { .flags = RXE_RESTORE_MODE };
	uint8_t resp[512];
	struct call c;

	call_init(&c, UVERBS_OBJECT_DEVICE, UVERBS_METHOD_GET_CONTEXT);
	attr_in(&c, UVERBS_ATTR_UHW_IN, &req, sizeof(req));
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(resp));
	return call_do(fd, &c);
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

static int write_alloc_pd(int fd, uint32_t *handle)
{
	struct {
		struct ib_uverbs_cmd_hdr hdr;
		struct ib_uverbs_alloc_pd core;
	} cmd = {};
	struct {
		struct ib_uverbs_alloc_pd_resp core;
		uint8_t drv[64];
	} resp = {};

	cmd.hdr.command = IB_USER_VERBS_CMD_ALLOC_PD;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.hdr.out_words = sizeof(resp) / 4;
	cmd.core.response = (uintptr_t)&resp;
	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd))
		return -errno;
	*handle = resp.core.pd_handle;
	return 0;
}

static int restore_cq(int fd, const struct cq_image *q, int event_fd,
		      struct rxe_create_cq_resp *resp)
{
	struct {
		struct rxe_restore_cq_req req;
		uint8_t image[IMAGE_MAX];
	} in = {};
	uint32_t vector = 0, resp_cqe;
	uint64_t user_handle = 0;
	struct call c;

	in.req.vm_pgoff = q->blob.vm_pgoff;
	in.req.producer = q->blob.producer;
	in.req.consumer = q->blob.consumer;
	in.req.cqe_image_bytes = q->blob.cqe_image_bytes;
	memcpy(in.image, q->image, q->blob.cqe_image_bytes);

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_CQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_HANDLE, &q->handle, sizeof(q->handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_CQE, &q->cqe, sizeof(q->cqe));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_USER_HANDLE, &user_handle, sizeof(user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_COMP_VECTOR, &vector, sizeof(vector));
	attr_out(&c, UVERBS_ATTR_RESTORE_CQ_RESP_CQE, &resp_cqe, sizeof(resp_cqe));
	attr_val(&c, UVERBS_ATTR_RESTORE_CQ_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_UHW_IN, &in, sizeof(in.req) + q->blob.cqe_image_bytes);
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(*resp));
	return call_do(fd, &c);
}

static int restore_srq(int fd, uint32_t handle, uint32_t pd_handle,
		       const struct srq_image *s, int event_fd,
		       struct rxe_create_srq_resp *resp)
{
	uint32_t max_wr = s->blob.max_wr, limit = s->blob.limit, reported = 0;
	uint32_t resp_max_wr, resp_max_sge;
	uint64_t type = SRQT_BASIC;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_SRQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_HANDLE, &handle, sizeof(handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_PD_HANDLE, pd_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_WR, &max_wr, sizeof(max_wr));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_MAX_SGE, &s->max_sge, sizeof(s->max_sge));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_LIMIT, &limit, sizeof(limit));
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_USER_HANDLE, &s->user_handle,
		sizeof(s->user_handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_SRQ_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_SRQ_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_WR, &resp_max_wr,
		 sizeof(resp_max_wr));
	attr_out(&c, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_SGE, &resp_max_sge,
		 sizeof(resp_max_sge));
	attr_in(&c, UVERBS_ATTR_UHW_IN, s, sizeof(s->blob) + s->blob.wqe_image_bytes);
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(*resp));
	return call_do(fd, &c);
}

static int restore_qp(int fd, const struct qp_image *q, uint32_t pd_handle,
		      uint32_t cq_handle, uint32_t srq_handle, int event_fd,
		      struct rxe_create_qp_resp *resp, uint32_t *qpn)
{
	uint64_t type = QPT_RC, state = QPS_RTS;
	uint32_t reported = 0;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_QP);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_HANDLE, &q->handle, sizeof(q->handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_PD_HANDLE, pd_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE, cq_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE, cq_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE, srq_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_STATE, &state, sizeof(state));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_USER_HANDLE, &q->user_handle,
		sizeof(q->user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_CAP, &q->cap, sizeof(q->cap));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_QP_RESP_QPN, qpn, sizeof(*qpn));
	attr_in(&c, UVERBS_ATTR_UHW_IN, q, sizeof(q->blob) + q->blob.sq_image_bytes +
		q->blob.res_image_bytes);
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(*resp));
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

/* Returns events_reported, or -errno. */
static int destroy_qp(int fd, uint32_t handle)
{
	struct ib_uverbs_destroy_qp_resp resp = {};
	struct call c;
	int ret;

	call_init(&c, UVERBS_OBJECT_QP, UVERBS_METHOD_QP_DESTROY);
	attr_val(&c, UVERBS_ATTR_DESTROY_QP_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_DESTROY_QP_RESP, &resp, sizeof(resp));
	ret = call_do(fd, &c);
	return ret ? ret : (int)resp.events_reported;
}

static int destroy_cq(int fd, uint32_t handle)
{
	struct ib_uverbs_destroy_cq_resp resp = {};
	struct call c;

	call_init(&c, UVERBS_OBJECT_CQ, UVERBS_METHOD_CQ_DESTROY);
	attr_val(&c, UVERBS_ATTR_DESTROY_CQ_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_DESTROY_CQ_RESP, &resp, sizeof(resp));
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

static int restore_events(int fd, int efd, const struct queued_event *ev)
{
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_EVENTS);
	attr_val(&c, UVERBS_ATTR_RESTORE_EVENTS_FD, efd);
	attr_in(&c, UVERBS_ATTR_RESTORE_EVENTS_LIST, ev, sizeof(*ev));
	return call_do(fd, &c);
}

/* The event_file_id in @fd's fdinfo, or -1. */
static long long event_file_id(int fd)
{
	char path[64], line[256];
	long long id = -1;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "event_file_id: %lld", &id) == 1)
			break;
	fclose(f);
	return id;
}

/* Wait up to 5 s for an event on @efd, the restored async file. */
static bool read_event(int efd, struct ib_uverbs_async_event_desc *desc)
{
	struct pollfd pfd = { .fd = efd, .events = POLLIN };

	return poll(&pfd, 1, 5000) > 0 && read(efd, desc, sizeof(*desc)) == sizeof(*desc);
}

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

/* Take one completion from a restored CQ ring, for up to 10 s. */
static int ring_poll(struct rxe_queue_buf *q, struct ib_uverbs_wc *wc)
{
	struct timespec nap = { .tv_nsec = 10 * 1000 * 1000 };
	uint32_t cons = q->consumer_index;
	int i;

	for (i = 0; i < 1000; i++) {
		if (__atomic_load_n(&q->producer_index, __ATOMIC_ACQUIRE) != cons) {
			memcpy(wc, q->data + ((size_t)(cons & q->index_mask) << q->log2_elem_size),
			       sizeof(*wc));
			__atomic_store_n(&q->consumer_index, (cons + 1) & q->index_mask,
					 __ATOMIC_RELEASE);
			return 0;
		}
		nanosleep(&nap, NULL);
	}
	return -1;
}

/* Post a receive with @wr_id to a restored SRQ ring, as the provider does. */
static void ring_post(struct rxe_queue_buf *q, uint64_t wr_id)
{
	uint32_t prod = q->producer_index;
	size_t elem = 1u << q->log2_elem_size;
	struct rxe_recv_wqe *wqe = (void *)(q->data + (size_t)(prod & q->index_mask) * elem);

	memset(wqe, 0, elem);
	wqe->wr_id = wr_id;
	__atomic_store_n(&q->producer_index, (prod + 1) & q->index_mask, __ATOMIC_RELEASE);
}

/*
 * Send one message from @s to the restored X; check the receive it
 * consumed, by wr_id, from the restored CQ.
 */
static void recv_through(struct ibv_qp *s, struct ibv_cq *s_cq, struct rxe_queue_buf *cq,
			 uint32_t qpn, uint64_t want)
{
	struct ib_uverbs_wc wc = {};
	int ret;

	ret = send_one(s, s_cq);
	check(!ret, "SEND to the restored QP 0x%x completes", qpn);
	if (ret)
		return;
	ret = ring_poll(cq, &wc);
	check(!ret && !wc.status && wc.opcode == WC_RECV && wc.qp_num == qpn &&
	      wc.wr_id == want,
	      "receive completion: wr_id %llu status %u opcode %u qpn 0x%x (want wr_id %llu)",
	      (unsigned long long)wc.wr_id, wc.status, wc.opcode, wc.qp_num,
	      (unsigned long long)want);
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = SRQ_WR, .max_sge = 1 } };
	struct ibv_srq_attr mattr = { .srq_limit = LIMIT };
	struct rxe_create_srq_resp srq_resp = {};
	struct rxe_create_cq_resp cq_resp = {};
	struct rxe_create_qp_resp qp_resp = {};
	struct ib_uverbs_async_event_desc desc;
	static struct srq_image a, a_after;
	static struct qp_image x, bad;
	static struct cq_image xcq;
	struct ibv_qp_init_attr qia, init;
	struct rxe_queue_buf *cq_ring, *srq_ring;
	struct ibv_cq *x_cq, *s_cq;
	struct ibv_qp *qx, *qs;
	struct ibv_srq *srq;
	struct ibv_device **list;
	struct ibv_qp_attr qattr;
	struct ibv_wc wc;
	struct uobj_events ev;
	struct queued_event qev;
	char cdev[PATH_MAX];
	const char *ibdev;
	uint32_t pd_handle = 0, srq_handle, qpn = 0, i;
	long long efd_id;
	int n, ret, rfd, efd;
	bool fired;

	if (argc != 3)
		return fprintf(stderr, "usage: %s <rxe ibdev> <sgid_index>\n", argv[0]), 2;
	ibdev = argv[1];
	sgid_index = atoi(argv[2]);
	if (!is_rxe(ibdev))
		return fprintf(stderr, "%s is not an rxe device, or does not exist\n", ibdev), 2;
	list = ibv_get_device_list(&n);
	for (i = 0; list && (int)i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev)) {
			ctx = ibv_open_device(list[i]);
			snprintf(cdev, sizeof(cdev), "/dev/infiniband/%s", list[i]->dev_name);
		}
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", ibdev), 2;

	pd = ibv_alloc_pd(ctx);
	x_cq = ibv_create_cq(ctx, 2 * POSTED, NULL, NULL, 0);
	s_cq = ibv_create_cq(ctx, 2 * POSTED, NULL, NULL, 0);
	srq = pd ? ibv_create_srq(pd, &sia) : NULL;
	if (!pd || !x_cq || !s_cq || !srq)
		return fprintf(stderr, "pd/cq/srq: %s\n", strerror(errno)), 2;
	memset(&qia, 0, sizeof(qia));
	qia.send_cq = x_cq;
	qia.recv_cq = x_cq;
	qia.srq = srq;
	qia.qp_type = IBV_QPT_RC;
	qia.cap.max_send_wr = 1;
	qia.cap.max_send_sge = 1;
	qx = ibv_create_qp(pd, &qia);
	qia.send_cq = s_cq;
	qia.recv_cq = s_cq;
	qia.srq = NULL;
	qia.cap.max_send_wr = POSTED;
	qia.cap.max_recv_wr = 1;
	qia.cap.max_recv_sge = 1;
	qs = ibv_create_qp(pd, &qia);
	if (!qx || !qs || to_rts(qx, qs->qp_num) || to_rts(qs, qx->qp_num))
		return fprintf(stderr, "RC pair on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;

	for (i = 0; i < POSTED; i++) {
		struct ibv_recv_wr wr = { .wr_id = i }, *bwr;

		if (ibv_post_srq_recv(srq, &wr, &bwr))
			return fprintf(stderr, "post: %s\n", strerror(errno)), 2;
	}
	if (ibv_modify_srq(srq, &mattr, IBV_SRQ_LIMIT))
		return fprintf(stderr, "limit: %s\n", strerror(errno)), 2;
	printf("== source: SRQ %u, QP X 0x%x on it, sender S 0x%x\n", srq->handle,
	       qx->qp_num, qs->qp_num);
	for (i = 0; i < BEFORE; i++) {
		ret = send_one(qs, s_cq) || poll_one(x_cq, &wc);
		check(!ret && wc.status == IBV_WC_SUCCESS && wc.wr_id == i,
		      "before the dump: receive wr_id %llu (want %u)",
		      (unsigned long long)wc.wr_id, i);
	}

	ret = freeze_context(ctx->cmd_fd, 1);
	if (ret)
		return fprintf(stderr, "FREEZE_CONTEXT: %s\n", strerror(-ret)), 2;
	if (ibv_query_srq(srq, &mattr))
		return fprintf(stderr, "ibv_query_srq: %s\n", strerror(errno)), 2;
	a.max_sge = mattr.max_sge;
	ret = query_srq(ctx->cmd_fd, srq->handle, &a);
	if (!ret) {
		xcq.handle = x_cq->handle;
		xcq.cqe = x_cq->cqe;
		ret = query_cq(ctx->cmd_fd, x_cq->handle, &xcq);
	}
	if (!ret) {
		x.handle = qx->handle;
		x.qpn = qx->qp_num;
		ret = query_qp(ctx->cmd_fd, qx->handle, &x);
	}
	if (ret)
		return fprintf(stderr, "rxe queries: %s\n", strerror(-ret)), 2;
	if (ibv_query_qp(qx, &qattr, IBV_QP_CAP, &init))
		return fprintf(stderr, "ibv_query_qp: %s\n", strerror(errno)), 2;
	x.cap.max_send_wr = qattr.cap.max_send_wr;
	x.cap.max_send_sge = qattr.cap.max_send_sge;
	x.cap.max_inline_data = qattr.cap.max_inline_data;
	ret = query_srq_events(ctx->cmd_fd, srq->handle, &ev);
	check(!ret && ev.user_handle == a.user_handle && ev.async_events_reported == 0 &&
	      ev.async_events_queued == 0,
	      "QUERY_EVENTS of the source SRQ: user_handle %s, reported %u, queued %u: %s",
	      ev.user_handle == a.user_handle ? "matches" : "differs",
	      ev.async_events_reported, ev.async_events_queued,
	      ret ? strerror(-ret) : "ok");
	printf("  SRQ producer %u consumer %u limit %u; X rq_vm_pgoff 0x%llx resp_psn %u\n",
	       a.blob.producer, a.blob.consumer, a.blob.limit,
	       (unsigned long long)x.blob.rq_vm_pgoff, x.blob.resp_psn);
	if (ibv_destroy_qp(qx))
		return fprintf(stderr, "destroy X: %s\n", strerror(errno)), 2;
	ret = freeze_context(ctx->cmd_fd, 0);
	if (ret)
		return fprintf(stderr, "thaw: %s\n", strerror(-ret)), 2;

	rfd = open(cdev, O_RDWR | O_CLOEXEC);
	ret = rfd < 0 ? -errno : restore_context(rfd);
	if (ret)
		return fprintf(stderr, "restore-mode GET_CONTEXT on %s: %s\n", cdev,
			       strerror(-ret)), 2;
	ret = write_alloc_pd(rfd, &pd_handle);
	efd = ret ? ret : async_alloc(rfd);
	if (efd < 0)
		return fprintf(stderr, "PD or async file on the restore context: %s\n",
			       strerror(-efd)), 2;
	if (pd_handle == xcq.handle || pd_handle == srq->handle || pd_handle == x.handle)
		return fprintf(stderr, "restore PD took a source handle %u\n", pd_handle), 2;
	efd_id = event_file_id(efd);

	printf("\n== restore\n");
	ret = restore_cq(rfd, &xcq, efd, &cq_resp);
	check(!ret, "RESTORE_CQ at handle %u: %s", xcq.handle, ret ? strerror(-ret) : "ok");
	srq_handle = srq->handle;
	ret = ret ? ret : restore_srq(rfd, srq_handle, pd_handle, &a, efd, &srq_resp);
	check(!ret, "RESTORE_SRQ at handle %u: %s", srq_handle, ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	cq_ring = mmap(NULL, cq_resp.mi.size, PROT_READ | PROT_WRITE, MAP_SHARED, rfd,
		       cq_resp.mi.offset);
	srq_ring = mmap(NULL, srq_resp.mi.size, PROT_READ | PROT_WRITE, MAP_SHARED, rfd,
			srq_resp.mi.offset);
	if (cq_ring == MAP_FAILED || srq_ring == MAP_FAILED)
		return fprintf(stderr, "mmap of the restored rings: %s\n", strerror(errno)), 2;

	printf("\n== refused restores\n");
	ret = restore_qp(rfd, &x, pd_handle, xcq.handle, xcq.handle, efd, &qp_resp, &qpn);
	check(ret == -EINVAL, "naming a CQ as the SRQ: %s", strerror(-ret));
	bad = x;
	bad.blob.rq_producer = 1;
	ret = restore_qp(rfd, &bad, pd_handle, xcq.handle, srq_handle, efd, &qp_resp, &qpn);
	check(ret == -EINVAL, "receive queue cursors for a QP on an SRQ: %s",
	      strerror(-ret));
	if (!ret)
		destroy_qp(rfd, bad.handle);

	printf("\n== QP on the SRQ\n");
	ret = restore_qp(rfd, &x, pd_handle, xcq.handle, srq_handle, efd, &qp_resp, &qpn);
	check(!ret && qpn == x.qpn, "RESTORE_QP at handle %u on SRQ %u: qpn 0x%x: %s",
	      x.handle, srq_handle, qpn, ret ? strerror(-ret) : "ok");
	if (ret)
		return fprintf(stderr, "RESTORE_QP with an SRQ: %s (kernel without it?)\n",
			       strerror(-ret)), 2;
	ret = destroy_srq(rfd, srq_handle);
	check(ret == -EBUSY, "destroying the SRQ under the QP: %s", strerror(-ret));

	ret = query_srq_events(rfd, srq_handle, &ev);
	check(!ret && ev.async_file_id == efd_id && ev.user_handle == a.user_handle &&
	      ev.async_events_reported == 0 && ev.async_events_queued == 0,
	      "QUERY_EVENTS of the restored SRQ: file %u (efd %lld), reported %u, queued %u: %s",
	      ev.async_file_id, efd_id, ev.async_events_reported, ev.async_events_queued,
	      ret ? strerror(-ret) : "ok");
	memset(&qev, 0, sizeof(qev));
	qev.element = a.user_handle;
	qev.event_type = IBV_EVENT_SRQ_LIMIT_REACHED;
	qev.obj_type = UVERBS_OBJECT_SRQ;
	qev.obj_handle = srq_handle;
	ret = restore_events(rfd, efd, &qev);
	check(!ret, "RESTORE_EVENTS of a limit event on the SRQ: %s",
	      ret ? strerror(-ret) : "ok");
	ret = query_srq_events(rfd, srq_handle, &ev);
	check(!ret && ev.async_events_queued == 1, "QUERY_EVENTS: queued %u",
	      ev.async_events_queued);
	check(read_event(efd, &desc) && desc.element == a.user_handle &&
	      desc.event_type == IBV_EVENT_SRQ_LIMIT_REACHED,
	      "the restored event reads back");

	printf("\n== traffic\n");
	ret = freeze_context(rfd, 0);
	check(!ret, "thaw of the restore context: %s", ret ? strerror(-ret) : "ok");
	recv_through(qs, s_cq, cq_ring, x.qpn, BEFORE);
	recv_through(qs, s_cq, cq_ring, x.qpn, BEFORE + 1);
	fired = read_event(efd, &desc);
	check(fired && desc.element == a.user_handle &&
	      desc.event_type == IBV_EVENT_SRQ_LIMIT_REACHED,
	      "SRQ_LIMIT_REACHED on the restored file with %u receives left",
	      POSTED - BEFORE - 2);
	ret = query_srq(rfd, srq_handle, &a_after);
	check(!ret && a_after.blob.limit == 0 &&
	      a_after.blob.consumer == ((a.blob.consumer + 2) & a.blob.max_wr),
	      "restored SRQ: limit %u consumer %u (dumped %u)", a_after.blob.limit,
	      a_after.blob.consumer, a.blob.consumer);
	ring_post(srq_ring, LATE_WR_ID);
	for (i = BEFORE + 2; i < POSTED; i++)
		recv_through(qs, s_cq, cq_ring, x.qpn, i);
	recv_through(qs, s_cq, cq_ring, x.qpn, LATE_WR_ID);

	printf("\n== destroy\n");
	ret = destroy_qp(rfd, x.handle);
	check(ret == 0, "QP: events_reported %d", ret);
	ret = destroy_srq(rfd, srq_handle);
	check(ret == 2, "SRQ: events_reported %d (the restored event and the new one)", ret);
	ret = destroy_cq(rfd, xcq.handle);
	check(!ret, "CQ: %s", ret ? strerror(-ret) : "ok");
	munmap(cq_ring, cq_resp.mi.size);
	munmap(srq_ring, srq_resp.mi.size);
	close(efd);
	close(rfd);

	ibv_destroy_qp(qs);
	ibv_destroy_srq(srq);
	ibv_destroy_cq(s_cq);
	ibv_destroy_cq(x_cq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
