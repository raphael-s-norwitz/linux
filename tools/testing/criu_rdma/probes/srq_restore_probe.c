// SPDX-License-Identifier: GPL-2.0
/*
 * Restores basic SRQs on rxe in one process, without CRIU:
 * UVERBS_METHOD_RESTORE_SRQ and rxe_restore_srq().
 *
 *   srq_restore_probe <rxe ibdev> <sgid_index>
 *
 * Creates three basic SRQs of 16 WQEs, with an RC self-loop QP through
 * GID <sgid_index> to consume receives:
 *
 *   A  8 receives posted, 5 consumed, 26 more posted, so that the cursors
 *      wrap (producer 2, consumer 5), then limit 4 armed
 *   B  nothing posted, no limit
 *   C  8 receives posted, limit 4 armed, 5 consumed: the limit fires
 *
 * and takes each one's RXE_IB_METHOD_QUERY_SRQ blob, WQE image and
 * user_handle, and its ring mapping from /proc/self/maps. It then opens a
 * restore-mode context (RXE_RESTORE_MODE) on a second FD of the device,
 * allocates a PD and an async event file there, and checks:
 *
 *   - the refusals: RESTORE_SRQ on a context not in restore mode, at a
 *     handle in use, of an XRC SRQ, with a limit above max_wr, with a
 *     max_wr or limit unlike the blob's, with a short image, and with no
 *     image for a non-empty ring;
 *   - each SRQ restored at its source handle and ring offset, A with
 *     EVENT_FD and B and C through the default async file: the response,
 *     the restored ring's header and in-flight WQEs against the source's
 *     mapping, and the query of the restored SRQ against the source's;
 *   - that destroying each restored SRQ returns the events_reported it was
 *     restored with.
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
#define SENDS		5
#define IMAGE_MAX	4096
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* struct rxe_alloc_ucontext_req */
struct rxe_uctx_req {
	uint32_t flags;
	uint32_t reserved;
};
#define RXE_RESTORE_MODE (1u << 0)

/* enum ib_uverbs_srq_type */
#define SRQT_BASIC	0
#define SRQT_XRC	1

struct src {
	const char *name;
	struct ibv_srq *srq;
	struct rxe_restore_srq_req blob;
	uint8_t image[IMAGE_MAX];
	uint64_t user_handle;
	uint32_t max_sge;
	const struct rxe_queue_buf *ring;	/* the source's mapping */
	size_t ring_len;
	uint32_t reported;			/* events_reported to restore */
};

struct uhw_in {
	struct rxe_restore_srq_req blob;
	uint8_t image[IMAGE_MAX];
};

struct restore_args {
	uint32_t handle, pd, type, max_wr, max_sge, limit, reported;
	uint64_t user_handle;
	int event_fd;
	const void *in;
	uint16_t in_len;
	struct rxe_create_srq_resp resp;
	uint32_t resp_max_wr, resp_max_sge;
};

struct call {
	struct ib_uverbs_ioctl_hdr hdr;
	struct ib_uverbs_attr attrs[16];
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

/* RXE_IB_METHOD_QUERY_SRQ of the SRQ at @handle on @fd. */
static int query_srq(int fd, uint32_t handle, struct rxe_restore_srq_req *blob,
		     uint64_t *user_handle, void *image)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_SRQ);
	attr_val(&c, RXE_IB_ATTR_QUERY_SRQ_HANDLE, handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB, blob, sizeof(*blob));
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE, user_handle,
		 sizeof(*user_handle));
	attr_out(&c, RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE, image, IMAGE_MAX);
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
	attr_in(&c, UVERBS_ATTR_UHW_IN, r->in, r->in_len);
	attr_out(&c, UVERBS_ATTR_UHW_OUT, &r->resp, sizeof(r->resp));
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

static struct ibv_qp *self_loop(struct ibv_cq *cq, struct ibv_srq *srq)
{
	struct ibv_qp_init_attr qia = {
		.send_cq = cq, .recv_cq = cq, .srq = srq, .qp_type = IBV_QPT_RC,
		.cap = { .max_send_wr = SENDS, .max_send_sge = 1 },
	};
	struct ibv_qp_attr a;
	union ibv_gid gid;
	struct ibv_qp *qp;

	if (ibv_query_gid(ctx, 1, sgid_index, &gid))
		return NULL;
	qp = ibv_create_qp(pd, &qia);
	if (!qp)
		return NULL;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_INIT;
	a.port_num = 1;
	a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
			  IBV_QP_ACCESS_FLAGS))
		goto err;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTR;
	a.path_mtu = IBV_MTU_1024;
	a.dest_qp_num = qp->qp_num;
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
		goto err;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	a.timeout = 14;
	a.retry_cnt = 7;
	a.rnr_retry = 7;
	a.max_rd_atomic = 1;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
			  IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC))
		goto err;
	return qp;
err:
	ibv_destroy_qp(qp);
	return NULL;
}

static int post_recvs(struct ibv_srq *srq, uint64_t first, int count)
{
	struct ibv_recv_wr wr = {}, *bad;
	int i;

	for (i = 0; i < count; i++) {
		wr.wr_id = first + i;
		if (ibv_post_srq_recv(srq, &wr, &bad))
			return -1;
	}
	return 0;
}

/* Poll @cq until @want successful completions arrive, for up to 10 s. */
static int reap(struct ibv_cq *cq, int want)
{
	struct timespec nap = { .tv_nsec = 10 * 1000 * 1000 };
	struct ibv_wc wc;
	int got = 0, n, i;

	for (i = 0; got < want && i < 1000; i++) {
		n = ibv_poll_cq(cq, 1, &wc);
		if (n < 0)
			return -1;
		if (n) {
			if (wc.status != IBV_WC_SUCCESS) {
				fprintf(stderr, "completion: %s\n", ibv_wc_status_str(wc.status));
				return -1;
			}
			got++;
			continue;
		}
		nanosleep(&nap, NULL);
	}
	return got == want ? 0 : -1;
}

/* SENDS zero-length self-SENDs on @qp, each consuming one receive. */
static int consume(struct ibv_qp *qp, struct ibv_cq *cq)
{
	struct ibv_send_wr swr = { .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED },
			   *bad;
	int i;

	for (i = 0; i < SENDS; i++) {
		swr.wr_id = i;
		if (ibv_post_send(qp, &swr, &bad) || reap(cq, 2))
			return -1;
	}
	return 0;
}

/* Wait up to 5 s for an SRQ_LIMIT_REACHED event on @srq. */
static bool limit_event(struct ibv_srq *srq)
{
	struct pollfd pfd = { .fd = ctx->async_fd, .events = POLLIN };
	struct ibv_async_event ev;
	bool seen = false;

	while (!seen && poll(&pfd, 1, 5000) > 0) {
		if (ibv_get_async_event(ctx, &ev))
			break;
		if (ev.event_type == IBV_EVENT_SRQ_LIMIT_REACHED && ev.element.srq == srq)
			seen = true;
		ibv_ack_async_event(&ev);
	}
	return seen;
}

/* The uverbs mapping at file offset @offset, before any restore maps it. */
static const void *uverbs_mapping_at(uint64_t offset, size_t *len)
{
	unsigned long long start, end, off;
	char line[512], path[256];
	const void *found = NULL;
	FILE *f = fopen("/proc/self/maps", "r");

	if (!f)
		return NULL;
	while (!found && fgets(line, sizeof(line), f))
		if (sscanf(line, "%llx-%llx %*s %llx %*s %*u %255s", &start, &end, &off,
			   path) == 4 &&
		    strstr(path, "/infiniband/uverbs") && off == offset) {
			found = (const void *)(uintptr_t)start;
			*len = end - start;
		}
	fclose(f);
	return found;
}

static int take(struct src *s)
{
	struct ibv_srq_attr a;
	int ret;

	ret = query_srq(ctx->cmd_fd, s->srq->handle, &s->blob, &s->user_handle, s->image);
	if (ret)
		return fprintf(stderr, "%s: RXE_IB_METHOD_QUERY_SRQ: %s\n", s->name,
			       strerror(-ret)), -1;
	if (ibv_query_srq(s->srq, &a))
		return fprintf(stderr, "%s: ibv_query_srq: %s\n", s->name,
			       strerror(errno)), -1;
	s->max_sge = a.max_sge;
	s->ring = uverbs_mapping_at(s->blob.vm_pgoff, &s->ring_len);
	if (!s->ring)
		return fprintf(stderr, "%s: no mapping at 0x%llx\n", s->name,
			       (unsigned long long)s->blob.vm_pgoff), -1;
	printf("  %s  handle %u limit %u producer %u consumer %u image %u bytes pgoff 0x%llx\n",
	       s->name, s->srq->handle, s->blob.limit, s->blob.producer, s->blob.consumer,
	       s->blob.wqe_image_bytes, (unsigned long long)s->blob.vm_pgoff);
	return 0;
}

/* RESTORE_SRQ arguments that restore @s exactly. */
static void args_for(const struct src *s, uint32_t pd_handle, int event_fd,
		     struct uhw_in *in, struct restore_args *r)
{
	memset(r, 0, sizeof(*r));
	in->blob = s->blob;
	memcpy(in->image, s->image, s->blob.wqe_image_bytes);
	r->handle = s->srq->handle;
	r->pd = pd_handle;
	r->type = SRQT_BASIC;
	r->max_wr = s->blob.max_wr;
	r->max_sge = s->max_sge;
	r->limit = s->blob.limit;
	r->reported = s->reported;
	r->user_handle = s->user_handle;
	r->event_fd = event_fd;
	r->in = in;
	r->in_len = sizeof(in->blob) + s->blob.wqe_image_bytes;
}

/* Returns -EPROTONOSUPPORT if the kernel has no RESTORE_SRQ, else 0. */
static int refusals(int rfd, uint32_t pd_handle, int event_fd, const struct src *a,
		    uint32_t free_handle)
{
	struct restore_args r;
	struct uhw_in in;
	int ret;

	printf("\n== refused restores\n");
	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.pd = pd->handle;
	r.event_fd = -1;
	ret = restore_srq(ctx->cmd_fd, &r);
	if (ret == -EPROTONOSUPPORT)
		return ret;
	check(ret == -EPERM, "on a context not in restore mode: %s", strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = pd_handle;
	ret = restore_srq(rfd, &r);
	check(ret == -EBUSY, "at the PD's handle: %s", strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.type = SRQT_XRC;
	ret = restore_srq(rfd, &r);
	check(ret == -EOPNOTSUPP, "of an XRC SRQ: %s", strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.limit = r.max_wr + 1;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "limit %u above max_wr %u: %s", r.limit, r.max_wr,
	      strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.max_wr--;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "max_wr %u, blob's %u: %s", r.max_wr, a->blob.max_wr,
	      strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.limit = 0;
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "limit 0, blob's %u: %s", a->blob.limit, strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	r.in_len -= a->blob.wqe_image_bytes / ((a->blob.producer - a->blob.consumer) &
					       a->blob.max_wr);
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "image one WQE short: %s", strerror(-ret));

	args_for(a, pd_handle, event_fd, &in, &r);
	r.handle = free_handle;
	in.blob.wqe_image_bytes = 0;
	r.in_len = sizeof(in.blob);
	ret = restore_srq(rfd, &r);
	check(ret == -EINVAL, "no image, producer %u consumer %u: %s", a->blob.producer,
	      a->blob.consumer, strerror(-ret));
	return 0;
}

/* Restore @s on @rfd at its source handle; returns the restored ring or NULL. */
static struct rxe_queue_buf *restore_one(int rfd, uint32_t pd_handle, int event_fd,
					 const struct src *s)
{
	struct rxe_restore_srq_req blob;
	static uint8_t image[IMAGE_MAX];
	const struct rxe_queue_buf *src = s->ring;
	struct rxe_queue_buf *ring;
	struct restore_args r;
	struct uhw_in in;
	uint64_t uh;
	uint32_t elem, i, idx;
	bool same = true;
	int ret;

	printf("\n== %s\n", s->name);
	args_for(s, pd_handle, event_fd, &in, &r);
	ret = restore_srq(rfd, &r);
	check(!ret, "RESTORE_SRQ at handle %u%s: %s", r.handle,
	      event_fd >= 0 ? " with EVENT_FD" : ", default async file",
	      ret ? strerror(-ret) : "ok");
	if (ret)
		return NULL;
	check(r.resp_max_wr == s->blob.max_wr && r.resp_max_sge == s->max_sge,
	      "response max_wr %u max_sge %u (source %u %u)", r.resp_max_wr,
	      r.resp_max_sge, s->blob.max_wr, s->max_sge);
	check(r.resp.mi.offset == s->blob.vm_pgoff && r.resp.mi.size == s->ring_len,
	      "ring at offset 0x%llx size %u (source 0x%llx %zu)",
	      (unsigned long long)r.resp.mi.offset, r.resp.mi.size,
	      (unsigned long long)s->blob.vm_pgoff, s->ring_len);

	ring = mmap(NULL, r.resp.mi.size, PROT_READ | PROT_WRITE, MAP_SHARED, rfd,
		    r.resp.mi.offset);
	check(ring != MAP_FAILED, "mmap of the restored ring: %s",
	      ring == MAP_FAILED ? strerror(errno) : "ok");
	if (ring == MAP_FAILED)
		return NULL;
	check(ring->log2_elem_size == src->log2_elem_size &&
	      ring->index_mask == src->index_mask,
	      "ring geometry: log2_elem_size %u index_mask %u (source %u %u)",
	      ring->log2_elem_size, ring->index_mask, src->log2_elem_size,
	      src->index_mask);
	check(ring->producer_index == src->producer_index &&
	      ring->consumer_index == src->consumer_index,
	      "ring cursors: producer %u consumer %u (source %u %u)",
	      ring->producer_index, ring->consumer_index, src->producer_index,
	      src->consumer_index);
	elem = 1u << src->log2_elem_size;
	for (i = src->consumer_index; i != src->producer_index;
	     i = (i + 1) & src->index_mask) {
		idx = i & src->index_mask;
		if (memcmp(ring->data + (size_t)idx * elem, src->data + (size_t)idx * elem,
			   elem))
			same = false;
	}
	check(same, "in-flight WQEs match the source's, slot by slot");

	ret = query_srq(rfd, r.handle, &blob, &uh, image);
	check(!ret, "query of the restored SRQ: %s", ret ? strerror(-ret) : "ok");
	if (!ret) {
		check(!memcmp(&blob, &s->blob, sizeof(blob)),
		      "blob: limit %u producer %u consumer %u image %u bytes (source %u %u %u %u)",
		      blob.limit, blob.producer, blob.consumer, blob.wqe_image_bytes,
		      s->blob.limit, s->blob.producer, s->blob.consumer,
		      s->blob.wqe_image_bytes);
		check(!memcmp(image, s->image, s->blob.wqe_image_bytes),
		      "WQE image matches the source's");
		check(uh == s->user_handle, "user_handle 0x%llx (source 0x%llx)",
		      (unsigned long long)uh, (unsigned long long)s->user_handle);
	}
	return ring;
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = SRQ_WR, .max_sge = 1 } };
	struct ibv_srq_attr mattr = { .srq_limit = LIMIT };
	static struct src srcs[3] = {
		{ .name = "A", .reported = 7 },
		{ .name = "B", .reported = 0 },
		{ .name = "C", .reported = 1 },
	};
	struct src *a = &srcs[0], *b = &srcs[1], *c = &srcs[2];
	struct rxe_queue_buf *rings[3] = {};
	struct ibv_qp *qp_a, *qp_c;
	struct ibv_device **list;
	char cdev[PATH_MAX];
	const char *ibdev;
	uint32_t pd_handle = 0;
	unsigned int k;
	int i, n, ret, rfd, efd;
	struct ibv_cq *cq;
	bool fired;

	if (argc != 3)
		return fprintf(stderr, "usage: %s <rxe ibdev> <sgid_index>\n", argv[0]), 2;
	ibdev = argv[1];
	sgid_index = atoi(argv[2]);
	if (!is_rxe(ibdev))
		return fprintf(stderr, "%s is not an rxe device, or does not exist\n", ibdev), 2;
	list = ibv_get_device_list(&n);
	for (i = 0; list && i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev)) {
			ctx = ibv_open_device(list[i]);
			snprintf(cdev, sizeof(cdev), "/dev/infiniband/%s", list[i]->dev_name);
		}
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", ibdev), 2;
	if (fcntl(ctx->async_fd, F_SETFL, fcntl(ctx->async_fd, F_GETFL) | O_NONBLOCK))
		return fprintf(stderr, "async fd: %s\n", strerror(errno)), 2;
	pd = ibv_alloc_pd(ctx);
	cq = ibv_create_cq(ctx, 4 * (SENDS + 1), NULL, NULL, 0);
	for (k = 0; pd && k < ARRAY_SIZE(srcs); k++) {
		srcs[k].srq = ibv_create_srq(pd, &sia);
		if (!srcs[k].srq)
			break;
	}
	if (!pd || !cq || k < ARRAY_SIZE(srcs))
		return fprintf(stderr, "pd/cq/srq: %s\n", strerror(errno)), 2;
	qp_a = self_loop(cq, a->srq);
	qp_c = self_loop(cq, c->srq);
	if (!qp_a || !qp_c)
		return fprintf(stderr, "self-loop QP on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;

	if (post_recvs(a->srq, 0, 8) || consume(qp_a, cq) || post_recvs(a->srq, 8, 26) ||
	    ibv_modify_srq(a->srq, &mattr, IBV_SRQ_LIMIT))
		return fprintf(stderr, "SRQ A setup: %s\n", strerror(errno)), 2;
	if (post_recvs(c->srq, 100, 8) || ibv_modify_srq(c->srq, &mattr, IBV_SRQ_LIMIT) ||
	    consume(qp_c, cq))
		return fprintf(stderr, "SRQ C setup: %s\n", strerror(errno)), 2;
	fired = limit_event(c->srq);

	printf("== source\n");
	for (k = 0; k < ARRAY_SIZE(srcs); k++)
		if (take(&srcs[k]))
			return 2;
	check(fired, "C: SRQ_LIMIT_REACHED after %d of 8 receives consumed", SENDS);
	check(a->blob.limit == LIMIT && b->blob.limit == 0 && c->blob.limit == 0,
	      "limits: A %u, B %u, C %u", a->blob.limit, b->blob.limit, c->blob.limit);
	check(a->blob.producer < a->blob.consumer,
	      "A's cursors wrap: producer %u consumer %u", a->blob.producer,
	      a->blob.consumer);
	check(!b->blob.wqe_image_bytes && b->blob.producer == b->blob.consumer,
	      "B is empty: producer %u consumer %u", b->blob.producer, b->blob.consumer);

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
	for (k = 0; k < ARRAY_SIZE(srcs); k++)
		if (srcs[k].srq->handle == pd_handle)
			return fprintf(stderr, "restore PD took SRQ %s's handle %u\n",
				       srcs[k].name, pd_handle), 2;

	if (refusals(rfd, pd_handle, efd, a, qp_c->handle + 100))
		return fprintf(stderr, "UVERBS_METHOD_RESTORE_SRQ: %s (kernel without it?)\n",
			       strerror(EPROTONOSUPPORT)), 2;

	rings[0] = restore_one(rfd, pd_handle, efd, a);
	rings[1] = restore_one(rfd, pd_handle, -1, b);
	rings[2] = restore_one(rfd, pd_handle, -1, c);

	if (rings[0]) {
		struct restore_args r;
		struct uhw_in in;

		args_for(a, pd_handle, efd, &in, &r);
		ret = restore_srq(rfd, &r);
		check(ret == -EBUSY, "A again at its restored handle: %s", strerror(-ret));
	}

	printf("\n== destroy\n");
	for (k = 0; k < ARRAY_SIZE(srcs); k++) {
		if (!rings[k])
			continue;
		ret = destroy_srq(rfd, srcs[k].srq->handle);
		check(ret == (int)srcs[k].reported, "%s: events_reported %d (restored with %u)",
		      srcs[k].name, ret, srcs[k].reported);
		munmap(rings[k], srcs[k].ring_len);
	}
	close(efd);
	close(rfd);

	ibv_destroy_qp(qp_a);
	ibv_destroy_qp(qp_c);
	for (k = 0; k < ARRAY_SIZE(srcs); k++)
		ibv_destroy_srq(srcs[k].srq);
	ibv_destroy_cq(cq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
