// SPDX-License-Identifier: GPL-2.0
/*
 * Restores an rxe RC QP halfway through receiving a SEND, in one process
 * and without CRIU: RXE_IB_ATTR_QUERY_QP_RESP_RESPONDER and the responder
 * image at the end of the RESTORE_QP tail.
 *
 *   rxe_mid_message_probe <rxe ibdev> <sgid_index>
 *
 * The source context has an RC QP X with its own receive queue, one
 * receive of 2048 bytes into an MR M posted on it, and an RC QP S
 * connected to X through GID <sgid_index>. With the context frozen, the
 * probe takes X's and X's CQ's rxe blobs and images, then destroys X and
 * M so that their numbers are free, and thaws the context.
 *
 * A restore-mode context on a second FD of the device then gets a PD, an
 * async event file, the CQ and M at their source handles and keys. The
 * probe checks that RESTORE_QP refuses each of these, so that none can
 * reach the responder:
 *
 *   - a SEND in progress with no responder image: the state whose next
 *     packet dereferenced a NULL receive in rxe before the image existed;
 *   - an image on an idle QP, and one for a SEND without its receive;
 *   - a WRITE in progress carrying a receive;
 *   - receives whose progress does not fit them, or with more SGEs than
 *     X's receive queue takes, and a SEND in progress on an empty queue.
 *
 * It then restores X as if the first 1024 bytes of a 2048-byte SEND had
 * arrived: resp_opcode SEND_FIRST, resp_psn one past S's next PSN, and
 * the posted receive with 1024 bytes left. It checks that QUERY_QP of
 * the restored X returns the same image and, after a thaw, that the
 * SEND S then makes completes the receive with 2048 bytes while writing
 * only its second half, at offset 1024: S's first packet is a duplicate
 * to X and is dropped. Last, QUERY_QP of X carries no image.
 *
 * Exit 0 if every check passes, 1 if one fails, 2 on setup errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/rxe_user_ioctl_cmds.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

#define MSG		2048
#define HALF		(MSG / 2)
#define BUF		4096
#define RECV_WR_ID	7
#define IMAGE_MAX	4096
#define OLD		0x11	/* M before the SEND */
#define FIRST_HALF	0xaa
#define SECOND_HALF	0xbb

/* struct rxe_alloc_ucontext_req */
struct rxe_uctx_req {
	uint32_t flags;
	uint32_t reserved;
};
#define RXE_RESTORE_MODE (1u << 0)

#define QPT_RC		2	/* enum ib_qp_type */
#define QPS_RTS		3	/* enum ib_qp_state */
#define WC_RECV		128	/* enum ib_wc_opcode */
#define OP_SEND_FIRST	0	/* IB_OPCODE_RC_SEND_FIRST */
#define OP_WRITE_FIRST	6	/* IB_OPCODE_RC_RDMA_WRITE_FIRST */
#define PSN_MASK	0xffffff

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

struct cq_image {
	struct rxe_query_cq_resp blob;
	uint8_t image[IMAGE_MAX];
	uint32_t handle, cqe;
};

/* The RESTORE_QP UHW tail, in order: SQ, RQ, responder resources, responder. */
struct qp_image {
	struct rxe_restore_qp_req blob;
	uint8_t sq[IMAGE_MAX], rq[IMAGE_MAX], res[IMAGE_MAX], resp[IMAGE_MAX];
	uint64_t user_handle;
	struct ib_uverbs_qp_cap cap;
	uint32_t handle, qpn;
};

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
	struct rxe_restore_qp_req *b = &q->blob;
	struct call c;
	int ret;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_QP);
	attr_val(&c, RXE_IB_ATTR_QUERY_QP_HANDLE, handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_BLOB, b, sizeof(*b));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE, &q->user_handle,
		 sizeof(q->user_handle));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE, q->sq, sizeof(q->sq));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_RQ_IMAGE, q->rq, sizeof(q->rq));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_RES, q->res, sizeof(q->res));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_RESPONDER, q->resp, sizeof(q->resp));
	ret = call_do(fd, &c);
	if (ret)
		return ret;
	if (b->sq_image_bytes > IMAGE_MAX || b->rq_image_bytes > IMAGE_MAX ||
	    b->res_image_bytes > IMAGE_MAX || b->resp_image_bytes > IMAGE_MAX)
		return -E2BIG;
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

static int restore_mr(int fd, uint32_t handle, uint32_t pd_handle, void *addr,
		      uint32_t key, uint32_t *lkey)
{
	uint64_t a = (uintptr_t)addr, length = BUF;
	uint32_t access = IBV_ACCESS_LOCAL_WRITE, rkey;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_MR);
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_HANDLE, &handle, sizeof(handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_MR_PD_HANDLE, pd_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_ADDR, &a, sizeof(a));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_LENGTH, &length, sizeof(length));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_IOVA, &a, sizeof(a));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_ACCESS_FLAGS, &access, sizeof(access));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_LKEY_HINT, &key, sizeof(key));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_RKEY_HINT, &key, sizeof(key));
	attr_out(&c, UVERBS_ATTR_RESTORE_MR_RESP_LKEY, lkey, sizeof(*lkey));
	attr_out(&c, UVERBS_ATTR_RESTORE_MR_RESP_RKEY, &rkey, sizeof(rkey));
	return call_do(fd, &c);
}

static int restore_qp(int fd, const struct qp_image *q, uint32_t pd_handle,
		      uint32_t cq_handle, int event_fd,
		      struct rxe_create_qp_resp *resp, uint32_t *qpn)
{
	static uint8_t uhw[sizeof(struct rxe_restore_qp_req) + 4 * IMAGE_MAX];
	const struct rxe_restore_qp_req *b = &q->blob;
	uint64_t type = QPT_RC, state = QPS_RTS;
	uint32_t reported = 0;
	size_t len = sizeof(*b);
	struct call c;

	memcpy(uhw, b, sizeof(*b));
	memcpy(uhw + len, q->sq, b->sq_image_bytes);
	len += b->sq_image_bytes;
	memcpy(uhw + len, q->rq, b->rq_image_bytes);
	len += b->rq_image_bytes;
	memcpy(uhw + len, q->res, b->res_image_bytes);
	len += b->res_image_bytes;
	memcpy(uhw + len, q->resp, b->resp_image_bytes);
	len += b->resp_image_bytes;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_QP);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_HANDLE, &q->handle, sizeof(q->handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_PD_HANDLE, pd_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE, cq_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE, cq_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_STATE, &state, sizeof(state));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_USER_HANDLE, &q->user_handle,
		sizeof(q->user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_CAP, &q->cap, sizeof(q->cap));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_QP_RESP_QPN, qpn, sizeof(*qpn));
	attr_in(&c, UVERBS_ATTR_UHW_IN, uhw, len);
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(*resp));
	return call_do(fd, &c);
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

/* The responder image in @q, with a receive of @num_sge SGEs if @send. */
static struct rxe_recv_wqe *set_resp_image(struct qp_image *q, bool send,
					   uint32_t num_sge)
{
	struct rxe_qp_resp_image *img = (void *)q->resp;
	struct rxe_recv_wqe *wqe = (void *)(img + 1);

	memset(q->resp, 0, sizeof(q->resp));
	if (send)
		img->wqe_bytes = sizeof(*wqe) + num_sge * sizeof(wqe->dma.sge[0]);
	q->blob.resp_image_bytes = sizeof(*img) + img->wqe_bytes;
	return wqe;
}

/*
 * The posted receive, @half bytes into it: one SGE of MSG bytes at
 * @addr, or two of HALF if @num_sge is 2.
 */
static struct rxe_recv_wqe *set_half_received(struct qp_image *q, uint32_t num_sge,
					      void *addr, uint32_t lkey)
{
	struct rxe_recv_wqe *wqe = set_resp_image(q, true, num_sge);
	uint32_t i;

	q->blob.resp_opcode = OP_SEND_FIRST;
	wqe->wr_id = RECV_WR_ID;
	wqe->dma.length = MSG;
	wqe->dma.resid = MSG - HALF;
	wqe->dma.num_sge = num_sge;
	for (i = 0; i < num_sge; i++) {
		wqe->dma.sge[i].addr = (uintptr_t)addr + i * (MSG / num_sge);
		wqe->dma.sge[i].length = MSG / num_sge;
		wqe->dma.sge[i].lkey = lkey;
	}
	if (num_sge == 1) {
		wqe->dma.sge_offset = HALF;
	} else {
		wqe->dma.cur_sge = 1;
		wqe->dma.sge_offset = 0;
	}
	return wqe;
}

static void refused(int rfd, const struct qp_image *q, uint32_t pd_handle,
		    uint32_t cq_handle, int efd, const char *what)
{
	struct rxe_create_qp_resp resp = {};
	uint32_t qpn = 0;
	int ret;

	ret = restore_qp(rfd, q, pd_handle, cq_handle, efd, &resp, &qpn);
	check(ret == -EINVAL, "%s: %s", what, ret ? strerror(-ret) : "accepted");
	if (!ret)
		destroy_qp(rfd, q->handle);
}

static bool all(const uint8_t *p, size_t n, uint8_t v)
{
	while (n--)
		if (*p++ != v)
			return false;
	return true;
}

int main(int argc, char **argv)
{
	struct rxe_create_cq_resp cq_resp = {};
	struct rxe_create_qp_resp qp_resp = {};
	static struct qp_image x, bad, v, rt;
	static struct cq_image xcq;
	struct ibv_qp_init_attr qia, init;
	struct rxe_queue_buf *cq_ring;
	struct ibv_cq *x_cq, *s_cq;
	struct ibv_mr *m, *sm;
	struct ibv_qp *qx, *qs;
	struct ibv_device **list;
	struct ibv_qp_attr qattr;
	struct rxe_recv_wqe *wqe;
	const struct rxe_recv_wqe *slot;
	struct ib_uverbs_wc rwc = {};
	struct ibv_wc wc = {};
	struct ibv_pd *pd;
	char cdev[PATH_MAX];
	const char *ibdev;
	uint8_t *buf, *sbuf;
	uint32_t pd_handle = 0, m_handle, m_lkey, lkey = 0, qpn = 0, i;
	int n, ret, rfd, efd;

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

	buf = aligned_alloc(BUF, BUF);
	sbuf = aligned_alloc(BUF, BUF);
	if (!buf || !sbuf)
		return fprintf(stderr, "buffers: %s\n", strerror(errno)), 2;
	memset(buf, OLD, BUF);
	memset(sbuf, FIRST_HALF, HALF);
	memset(sbuf + HALF, SECOND_HALF, MSG - HALF);

	pd = ibv_alloc_pd(ctx);
	x_cq = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	s_cq = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	m = pd ? ibv_reg_mr(pd, buf, BUF, IBV_ACCESS_LOCAL_WRITE) : NULL;
	sm = pd ? ibv_reg_mr(pd, sbuf, BUF, 0) : NULL;
	if (!pd || !x_cq || !s_cq || !m || !sm)
		return fprintf(stderr, "pd/cq/mr: %s\n", strerror(errno)), 2;
	memset(&qia, 0, sizeof(qia));
	qia.send_cq = x_cq;
	qia.recv_cq = x_cq;
	qia.qp_type = IBV_QPT_RC;
	qia.cap.max_send_wr = 1;
	qia.cap.max_send_sge = 1;
	qia.cap.max_recv_wr = 2;
	qia.cap.max_recv_sge = 1;
	qx = ibv_create_qp(pd, &qia);
	qia.send_cq = s_cq;
	qia.recv_cq = s_cq;
	qs = ibv_create_qp(pd, &qia);
	if (!qx || !qs || to_rts(qx, qs->qp_num) || to_rts(qs, qx->qp_num))
		return fprintf(stderr, "RC pair on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;
	{
		struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = MSG,
				       .lkey = m->lkey };
		struct ibv_recv_wr wr = { .wr_id = RECV_WR_ID, .sg_list = &sge,
					  .num_sge = 1 }, *bwr;

		if (ibv_post_recv(qx, &wr, &bwr))
			return fprintf(stderr, "post: %s\n", strerror(errno)), 2;
	}
	printf("== source: QP X 0x%x with a %u-byte receive posted, sender S 0x%x\n",
	       qx->qp_num, MSG, qs->qp_num);

	ret = freeze_context(ctx->cmd_fd, 1);
	if (ret)
		return fprintf(stderr, "FREEZE_CONTEXT: %s\n", strerror(-ret)), 2;
	xcq.handle = x_cq->handle;
	xcq.cqe = x_cq->cqe;
	ret = query_cq(ctx->cmd_fd, x_cq->handle, &xcq);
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
	x.cap.max_recv_wr = qattr.cap.max_recv_wr;
	x.cap.max_recv_sge = qattr.cap.max_recv_sge;
	x.cap.max_inline_data = qattr.cap.max_inline_data;
	slot = (const void *)x.rq;
	check(x.blob.resp_opcode == -1 && !x.blob.resp_image_bytes,
	      "idle source X: resp_opcode %d, responder image %u bytes",
	      x.blob.resp_opcode, x.blob.resp_image_bytes);
	check(x.blob.rq_image_bytes >= sizeof(*slot) + sizeof(slot->dma.sge[0]) &&
	      slot->wr_id == RECV_WR_ID && slot->dma.sge[0].lkey == m->lkey,
	      "RQ image: %u bytes, first receive wr_id %llu", x.blob.rq_image_bytes,
	      (unsigned long long)slot->wr_id);
	m_handle = m->handle;
	m_lkey = m->lkey;
	if (ibv_destroy_qp(qx) || ibv_dereg_mr(m))
		return fprintf(stderr, "destroy X or M: %s\n", strerror(errno)), 2;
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
	if (pd_handle == xcq.handle || pd_handle == m_handle || pd_handle == x.handle)
		return fprintf(stderr, "restore PD took a source handle %u\n", pd_handle), 2;

	printf("\n== restore\n");
	ret = restore_cq(rfd, &xcq, efd, &cq_resp);
	check(!ret, "RESTORE_CQ at handle %u: %s", xcq.handle, ret ? strerror(-ret) : "ok");
	ret = ret ? ret : restore_mr(rfd, m_handle, pd_handle, buf, m_lkey, &lkey);
	check(!ret && lkey == m_lkey, "RESTORE_MR at handle %u: lkey 0x%x (source 0x%x): %s",
	      m_handle, lkey, m_lkey, ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	cq_ring = mmap(NULL, cq_resp.mi.size, PROT_READ | PROT_WRITE, MAP_SHARED, rfd,
		       cq_resp.mi.offset);
	if (cq_ring == MAP_FAILED)
		return fprintf(stderr, "mmap of the restored CQ: %s\n", strerror(errno)), 2;

	printf("\n== refused restores\n");
	bad = x;
	bad.blob.resp_opcode = OP_SEND_FIRST;
	refused(rfd, &bad, pd_handle, xcq.handle, efd,
		"a SEND in progress without a responder image");

	bad = x;
	set_resp_image(&bad, false, 0);
	refused(rfd, &bad, pd_handle, xcq.handle, efd, "a responder image on an idle QP");

	bad = x;
	bad.blob.resp_opcode = OP_SEND_FIRST;
	set_resp_image(&bad, false, 0);
	refused(rfd, &bad, pd_handle, xcq.handle, efd,
		"a SEND in progress whose image has no receive");

	bad = x;
	set_half_received(&bad, 1, buf, m_lkey);
	bad.blob.resp_opcode = OP_WRITE_FIRST;
	refused(rfd, &bad, pd_handle, xcq.handle, efd,
		"a WRITE in progress whose image has a receive");

	bad = x;
	wqe = set_half_received(&bad, 1, buf, m_lkey);
	wqe->dma.cur_sge = 2;
	wqe->dma.sge_offset = 0;
	refused(rfd, &bad, pd_handle, xcq.handle, efd, "cur_sge past num_sge");

	bad = x;
	wqe = set_half_received(&bad, 1, buf, m_lkey);
	wqe->dma.resid = MSG + 1;
	refused(rfd, &bad, pd_handle, xcq.handle, efd, "resid past the receive's length");

	bad = x;
	wqe = set_half_received(&bad, 1, buf, m_lkey);
	wqe->dma.sge_offset = HALF / 2;
	refused(rfd, &bad, pd_handle, xcq.handle, efd, "sge_offset that disagrees with resid");

	bad = x;
	set_half_received(&bad, 2, buf, m_lkey);
	refused(rfd, &bad, pd_handle, xcq.handle, efd,
		"a receive with more SGEs than the receive queue takes");

	bad = x;
	set_half_received(&bad, 1, buf, m_lkey);
	bad.blob.rq_producer = bad.blob.rq_consumer;
	bad.blob.rq_image_bytes = 0;
	refused(rfd, &bad, pd_handle, xcq.handle, efd,
		"a SEND in progress on an empty receive queue");

	printf("\n== QP halfway through a SEND\n");
	v = x;
	set_half_received(&v, 1, buf, m_lkey);
	v.blob.resp_psn = (x.blob.resp_psn + 1) & PSN_MASK;
	ret = restore_qp(rfd, &v, pd_handle, xcq.handle, efd, &qp_resp, &qpn);
	check(!ret && qpn == x.qpn, "RESTORE_QP at handle %u, resp_psn %u, %u bytes left: qpn 0x%x: %s",
	      v.handle, v.blob.resp_psn, MSG - HALF, qpn, ret ? strerror(-ret) : "ok");
	if (ret)
		return fprintf(stderr, "RESTORE_QP with a responder image: %s (kernel without it?)\n",
			       strerror(-ret)), 2;
	ret = query_qp(rfd, v.handle, &rt);
	check(!ret && rt.blob.resp_opcode == OP_SEND_FIRST &&
	      rt.blob.resp_psn == v.blob.resp_psn &&
	      rt.blob.resp_image_bytes == v.blob.resp_image_bytes &&
	      !memcmp(rt.resp, v.resp, v.blob.resp_image_bytes),
	      "QUERY_QP of the restored QP: resp_opcode %d, image %u bytes, %s: %s",
	      rt.blob.resp_opcode, rt.blob.resp_image_bytes,
	      memcmp(rt.resp, v.resp, v.blob.resp_image_bytes) ? "differs" : "same",
	      ret ? strerror(-ret) : "ok");

	printf("\n== traffic\n");
	ret = freeze_context(rfd, 0);
	check(!ret, "thaw of the restore context: %s", ret ? strerror(-ret) : "ok");
	{
		struct ibv_sge sge = { .addr = (uintptr_t)sbuf, .length = MSG,
				       .lkey = sm->lkey };
		struct ibv_send_wr wr = { .opcode = IBV_WR_SEND, .sg_list = &sge,
					  .num_sge = 1, .send_flags = IBV_SEND_SIGNALED },
				   *bwr;

		ret = ibv_post_send(qs, &wr, &bwr) || poll_one(s_cq, &wc) ||
		      wc.status != IBV_WC_SUCCESS;
	}
	check(!ret, "%u-byte SEND from S completes: %s", MSG,
	      ret ? ibv_wc_status_str(wc.status) : "ok");
	ret = ring_poll(cq_ring, &rwc);
	check(!ret && !rwc.status && rwc.opcode == WC_RECV && rwc.qp_num == x.qpn &&
	      rwc.wr_id == RECV_WR_ID && rwc.byte_len == MSG,
	      "receive completion: wr_id %llu status %u opcode %u qpn 0x%x byte_len %u",
	      (unsigned long long)rwc.wr_id, rwc.status, rwc.opcode, rwc.qp_num,
	      rwc.byte_len);
	check(all(buf, HALF, OLD) && all(buf + HALF, MSG - HALF, SECOND_HALF) &&
	      all(buf + MSG, BUF - MSG, OLD),
	      "receive buffer: first half untouched, second half from the SEND's");
	ret = query_qp(rfd, v.handle, &rt);
	check(!ret && !rt.blob.resp_image_bytes,
	      "QUERY_QP after the message: resp_opcode %d, image %u bytes: %s",
	      rt.blob.resp_opcode, rt.blob.resp_image_bytes,
	      ret ? strerror(-ret) : "ok");

	printf("\n== destroy\n");
	ret = destroy_qp(rfd, v.handle);
	check(ret == 0, "QP: events_reported %d", ret);
	ret = destroy_cq(rfd, xcq.handle);
	check(!ret, "CQ: %s", ret ? strerror(-ret) : "ok");
	munmap(cq_ring, cq_resp.mi.size);
	close(efd);
	close(rfd);

	ibv_destroy_qp(qs);
	ibv_dereg_mr(sm);
	ibv_destroy_cq(s_cq);
	ibv_destroy_cq(x_cq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	free(buf);
	free(sbuf);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
