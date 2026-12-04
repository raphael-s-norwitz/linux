// SPDX-License-Identifier: GPL-2.0
/*
 * What does a basic SRQ's dump-side query report, and how does its state
 * move? (mlx5 VFMIG_QUERY_SRQ or rxe RXE_IB_METHOD_QUERY_SRQ)
 *
 *   srq_state_probe <ibdev> <sgid_index>
 *
 * Creates a basic SRQ of 16 WQEs and an RC self-loop QP on it through
 * GID <sgid_index>, then queries the SRQ:
 *
 *   fresh   nothing posted
 *   posted  8 receives posted, wr_id 0..7
 *   armed   limit 4 set with ibv_modify_srq()
 *   below   after 5 zero-length self-SENDs, leaving 3 receives, and the
 *           SRQ_LIMIT_REACHED event read from the async FD
 *   refill  8 more receives posted, wr_id 0..7, no limit set again
 *
 * On both drivers it checks that user_handle is the SRQ, that the armed
 * limit reads 4, that the limit event fires, and that the event leaves
 * the limit and ibv_query_srq()'s srq_limit at 0, also after the refill.
 *
 * On mlx5 it checks the blob against mlx5dv. With CAP_NET_ADMIN it also
 * reads each state's RMP context from netlink (RDMA_NLDEV_CMD_RES_SRQ_GET_RAW,
 * after finding the SRQ's restrack id by handle and pid in the plain SRQ
 * dump): it checks the RMP's state, PD and geometry against the blob, and
 * takes the limit from the RMP's lwm rather than ibv_query_srq().
 *
 * On rxe it checks that the blob's ring offset is one of the process's
 * uverbs mappings, that its size matches ibv_query_srq(), that the
 * cursors count the receives posted and not consumed, and that the WQE
 * image holds exactly those receives' wr_ids, oldest first. It also
 * checks that the query works without the image.
 *
 * It changes nothing on the device beyond its own objects. Exit 0 if
 * every check passes, 1 if one fails, 2 on setup errors.
 */
#define _GNU_SOURCE
#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/mlx5-abi.h"
#include "../../../../include/uapi/rdma/rdma_netlink.h"
#include "../../../../include/uapi/rdma/rxe_user_ioctl_cmds.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>
#include <rdma/ib_user_verbs.h>
#include <rdma/rdma_user_ioctl_cmds.h>

/* Older installed <linux/stddef.h> lack it; the tree's rxe header uses it. */
#ifndef __DECLARE_FLEX_ARRAY
#define __DECLARE_FLEX_ARRAY(T, member) T member[0]
#endif
#include "../../../../include/uapi/rdma/rdma_user_rxe.h"

#define SRQ_WR		16
#define FIRST_POST	8
#define LIMIT		4
#define SENDS		5
#define MAX_WRS		64
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

enum { DRV_OTHER, DRV_MLX5, DRV_RXE };

/* The RMP context fields the probe reads, from netlink's raw SRQ entry. */
struct rmp_state {
	bool valid;
	uint32_t state, lwm, pdn, log_wq_sz, log_wq_stride;
};

struct sample {
	struct mlx5_ib_restore_srq_req blob;		/* mlx5 */
	struct rmp_state fw;				/* mlx5 */
	struct rxe_restore_srq_req rblob;		/* rxe */
	uint64_t wr_id[MAX_WRS];			/* rxe, from the image */
	unsigned int n_wr;
	uint32_t elem;
	uint64_t user_handle;
	uint32_t limit;		/* firmware lwm, or rxe's srq->limit */
	uint32_t srq_limit;	/* ibv_query_srq() */
	uint32_t max_wr, max_sge;
};

struct out {
	uint16_t id;
	uint16_t len;
	void *data;
};

static struct ibv_context *ctx;
static struct ibv_pd *pd;
static const char *ibdev;
static int sgid_index;
static int drv;
static int failed;
static int nl_fd = -1;
static uint32_t nl_seq, dev_index, srq_res_id;
static bool have_raw;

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

static int detect_driver(void)
{
	char path[PATH_MAX], link[PATH_MAX];
	ssize_t n;

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/device/driver", ibdev);
	n = readlink(path, link, sizeof(link) - 1);
	if (n > 0) {
		link[n] = 0;
		if (strstr(link, "mlx5_core"))
			return DRV_MLX5;
	}
	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/parent", ibdev);
	return access(path, F_OK) ? DRV_OTHER : DRV_RXE;
}

/* Run a driver method on @srq; outs with no data are left out. */
static int query(struct ibv_srq *srq, uint16_t object, uint16_t method,
		 uint16_t handle_attr, const struct out *outs, unsigned int nouts)
{
	struct {
		struct ib_uverbs_ioctl_hdr hdr;
		struct ib_uverbs_attr attrs[5];
	} c = {};
	unsigned int i, n = 0;

	c.hdr.object_id = object;
	c.hdr.method_id = method;
	c.hdr.driver_id = drv == DRV_MLX5 ? RDMA_DRIVER_MLX5 : RDMA_DRIVER_RXE;
	c.attrs[n].attr_id = handle_attr;
	c.attrs[n].flags = UVERBS_ATTR_F_MANDATORY;
	c.attrs[n++].data = srq->handle;
	for (i = 0; i < nouts; i++) {
		if (!outs[i].data)
			continue;
		c.attrs[n].attr_id = outs[i].id;
		c.attrs[n].len = outs[i].len;
		c.attrs[n].flags = UVERBS_ATTR_F_MANDATORY;
		c.attrs[n++].data = (uintptr_t)outs[i].data;
	}
	c.hdr.num_attrs = n;
	c.hdr.length = sizeof(c.hdr) + n * sizeof(c.attrs[0]);
	return ioctl(ctx->cmd_fd, RDMA_VERBS_IOCTL, &c) ? -errno : 0;
}

static int query_mlx5(struct ibv_srq *srq, struct mlx5_ib_restore_srq_req *blob,
		      uint64_t *user_handle)
{
	struct out outs[] = {
		{ MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_BLOB, sizeof(*blob), blob },
		{ MLX5_IB_ATTR_VFMIG_QUERY_SRQ_RESP_USER_HANDLE, sizeof(*user_handle),
		  user_handle },
	};

	return query(srq, MLX5_IB_OBJECT_VFMIG, MLX5_IB_METHOD_VFMIG_QUERY_SRQ,
		     MLX5_IB_ATTR_VFMIG_QUERY_SRQ_HANDLE, outs, ARRAY_SIZE(outs));
}

/* RXE_IB_METHOD_QUERY_SRQ, with the WQE image only if @image is set. */
static int query_rxe(struct ibv_srq *srq, struct rxe_restore_srq_req *blob,
		     uint64_t *user_handle, void *image, uint16_t image_len)
{
	struct out outs[] = {
		{ RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB, sizeof(*blob), blob },
		{ RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE, sizeof(*user_handle),
		  user_handle },
		{ RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE, image_len, image },
	};

	return query(srq, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_SRQ,
		     RXE_IB_ATTR_QUERY_SRQ_HANDLE, outs, ARRAY_SIZE(outs));
}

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

static void dev_index_cb(const struct nlattr *attrs, int len, void *arg)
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
		*(int64_t *)arg = index;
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

static int read_rmp(struct rmp_state *st)
{
	uint16_t types[] = { RDMA_NLDEV_ATTR_DEV_INDEX, RDMA_NLDEV_ATTR_RES_SRQN };
	uint32_t vals[] = { dev_index, srq_res_id };
	struct raw r = {};
	int ret;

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
	st->valid = true;
	return 0;
}

/*
 * Find the device index and the SRQ's restrack id, and see whether the raw
 * entry can be read. Returns 0 with have_raw set or clear, or a negative
 * errno if netlink does not list the SRQ.
 */
static int netlink_init(struct ibv_srq *srq)
{
	uint16_t type = RDMA_NLDEV_ATTR_DEV_INDEX;
	struct find_srq f = { .handle = srq->handle, .pid = getpid() };
	struct rmp_state st;
	int64_t index = -1;
	int ret;

	nl_fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_RDMA);
	if (nl_fd < 0)
		return -errno;
	ret = nl_call(RDMA_NLDEV_CMD_GET, true, NULL, NULL, 0, dev_index_cb, &index);
	if (ret)
		return ret;
	if (index < 0)
		return -ENODEV;
	dev_index = index;
	ret = nl_call(RDMA_NLDEV_CMD_RES_SRQ_GET, true, &type, &dev_index, 1, find_srq_cb, &f);
	if (ret)
		return ret;
	if (!f.found)
		return -ENOENT;
	srq_res_id = f.id;
	ret = read_rmp(&st);
	have_raw = !ret;
	if (ret && ret != -EPERM)
		return ret;
	return 0;
}

static int sample(struct ibv_srq *srq, struct sample *s)
{
	static uint8_t image[32768];
	struct ibv_srq_attr attr;
	unsigned int i;
	int ret;

	memset(s, 0, sizeof(*s));
	if (drv == DRV_MLX5) {
		ret = query_mlx5(srq, &s->blob, &s->user_handle);
		if (!ret && have_raw)
			ret = read_rmp(&s->fw);
	} else {
		ret = query_rxe(srq, &s->rblob, &s->user_handle, image, sizeof(image));
		s->limit = s->rblob.limit;
		s->n_wr = (s->rblob.producer - s->rblob.consumer) & s->rblob.max_wr;
		if (!ret && s->n_wr) {
			s->elem = s->rblob.wqe_image_bytes / s->n_wr;
			if (s->n_wr > MAX_WRS || s->elem < sizeof(uint64_t) ||
			    s->elem * s->n_wr != s->rblob.wqe_image_bytes)
				return fprintf(stderr, "WQE image of %u bytes for %u WQEs\n",
					       s->rblob.wqe_image_bytes, s->n_wr), -EINVAL;
			for (i = 0; i < s->n_wr; i++)
				memcpy(&s->wr_id[i], image + (size_t)i * s->elem,
				       sizeof(s->wr_id[i]));
		}
	}
	if (ret)
		return ret;
	if (ibv_query_srq(srq, &attr))
		return -errno;
	s->srq_limit = attr.srq_limit;
	if (drv == DRV_MLX5)
		s->limit = s->fw.valid ? s->fw.lwm : attr.srq_limit;
	s->max_wr = attr.max_wr;
	s->max_sge = attr.max_sge;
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
		else
			printf("  note: async event %s\n", ibv_event_type_str(ev.event_type));
		ibv_ack_async_event(&ev);
	}
	return seen;
}

static int ilog2(uint32_t v)
{
	int l = -1;

	while (v) {
		v >>= 1;
		l++;
	}
	return l;
}

/* Is @offset the file offset of one of this process's uverbs mappings? */
static bool uverbs_mapping_at(uint64_t offset)
{
	char line[512], path[256];
	unsigned long long off;
	bool found = false;
	FILE *f = fopen("/proc/self/maps", "r");

	if (!f)
		return false;
	while (!found && fgets(line, sizeof(line), f))
		if (sscanf(line, "%*x-%*x %*s %llx %*s %*u %255s", &off, path) == 2 &&
		    strstr(path, "/infiniband/uverbs") && off == offset)
			found = true;
	fclose(f);
	return found;
}

/* Does @s's image hold exactly @want, in order? */
static bool wr_ids_are(const struct sample *s, const uint64_t *want, unsigned int n)
{
	return s->n_wr == n && !memcmp(s->wr_id, want, n * sizeof(*want));
}

static void show(const char *what, const struct sample *s)
{
	unsigned int i;

	printf("  %-7s limit %-2u srq_limit %-2u", what, s->limit, s->srq_limit);
	if (drv == DRV_MLX5) {
		if (s->fw.valid)
			printf(" state %u", s->fw.state);
		putchar('\n');
		return;
	}
	printf(" producer %-3u consumer %-3u wr_id", s->rblob.producer, s->rblob.consumer);
	for (i = 0; i < s->n_wr; i++)
		printf(" %llu", (unsigned long long)s->wr_id[i]);
	putchar('\n');
}

static void check_mlx5(struct ibv_srq *srq, const struct sample *fresh)
{
	struct mlx5dv_srq dsrq = { .comp_mask = MLX5DV_SRQ_MASK_SRQN };
	const struct mlx5_ib_restore_srq_req *b = &fresh->blob;
	long page = sysconf(_SC_PAGESIZE);
	struct mlx5dv_pd dpd = {};
	struct mlx5dv_obj obj = {};

	obj.srq.in = srq;
	obj.srq.out = &dsrq;
	obj.pd.in = pd;
	obj.pd.out = &dpd;
	if (mlx5dv_init_obj(&obj, MLX5DV_OBJ_SRQ | MLX5DV_OBJ_PD)) {
		check(false, "mlx5dv_init_obj: %s", strerror(errno));
		return;
	}
	printf("== blob\n");
	printf("  srqn %#x wqe_shift %u max_wr %u max_gs %u flags %#x\n",
	       b->srqn, b->wqe_shift, b->max_wr, b->max_gs, b->flags);
	check(b->srqn == dsrq.srqn, "srqn %#x, mlx5dv %#x", b->srqn, dsrq.srqn);
	check(b->buf_addr == (uintptr_t)dsrq.buf, "buf_addr is the WQE buffer");
	check(b->db_addr == ((uintptr_t)dsrq.dbrec & ~(uintptr_t)(page - 1)),
	      "db_addr is the doorbell page");
	check(1u << b->wqe_shift == dsrq.stride, "1 << wqe_shift %u, stride %u",
	      b->wqe_shift, dsrq.stride);
	check(b->max_wr > SRQ_WR && !(b->max_wr & (b->max_wr - 1)),
	      "max_wr %u is a power of two above %d", b->max_wr, SRQ_WR);
	check(b->max_gs == 1, "max_gs %u", b->max_gs);
	check(b->flags == 0 && b->reserved == 0, "flags and reserved 0");
	check(fresh->user_handle == (uintptr_t)srq, "user_handle is the ibv_srq");

	printf("\n== firmware context (netlink)\n");
	if (!fresh->fw.valid) {
		printf("  skipped: the raw SRQ entry needs CAP_NET_ADMIN\n"
		       "  limits below are from ibv_query_srq()\n");
		return;
	}
	check(fresh->fw.state == 1, "state %u is RDY", fresh->fw.state);
	check(fresh->fw.pdn == dpd.pdn, "pdn %#x, mlx5dv %#x", fresh->fw.pdn, dpd.pdn);
	check((int)fresh->fw.log_wq_sz == ilog2(b->max_wr), "log_wq_sz %u, max_wr %u",
	      fresh->fw.log_wq_sz, b->max_wr);
	check(fresh->fw.log_wq_stride == b->wqe_shift, "log_wq_stride %u, wqe_shift %u",
	      fresh->fw.log_wq_stride, b->wqe_shift);
}

static void check_rxe(struct ibv_srq *srq, const struct sample *s[5])
{
	static const uint64_t first[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
	static const uint64_t left[] = { 5, 6, 7 };
	static const uint64_t refilled[] = { 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7 };
	const struct rxe_restore_srq_req *b = &s[0]->rblob;
	struct rxe_restore_srq_req noimg_blob;
	uint64_t noimg_handle;
	int ret;

	ret = query_rxe(srq, &noimg_blob, &noimg_handle, NULL, 0);

	printf("== blob\n");
	printf("  vm_pgoff %#llx max_wr %u max_sge %u\n",
	       (unsigned long long)b->vm_pgoff, b->max_wr, b->max_sge);
	check(uverbs_mapping_at(b->vm_pgoff), "vm_pgoff is one of the process's uverbs mappings");
	check(b->max_wr >= SRQ_WR && !((b->max_wr + 1) & b->max_wr) &&
	      b->max_wr == s[0]->max_wr,
	      "max_wr %u is a ring size, ibv_query_srq %u", b->max_wr, s[0]->max_wr);
	check(b->max_sge == s[0]->max_sge, "max_sge %u, ibv_query_srq %u", b->max_sge,
	      s[0]->max_sge);
	check(s[0]->user_handle == (uintptr_t)srq, "user_handle is the ibv_srq");
	check(!ret && !memcmp(&noimg_blob, &s[4]->rblob, sizeof(noimg_blob)) &&
	      noimg_handle == s[0]->user_handle,
	      "query without the image returns the same blob (%s)",
	      ret ? strerror(-ret) : "ok");

	printf("\n== cursors and image\n");
	check(s[0]->n_wr == 0 && b->wqe_image_bytes == 0, "fresh: empty");
	check(wr_ids_are(s[1], first, ARRAY_SIZE(first)),
	      "posted: wr_id 0..7 (%u WQEs of %u bytes)", s[1]->n_wr, s[1]->elem);
	check(wr_ids_are(s[2], first, ARRAY_SIZE(first)), "armed: unchanged");
	check(s[3]->rblob.consumer - s[2]->rblob.consumer == SENDS &&
	      wr_ids_are(s[3], left, ARRAY_SIZE(left)),
	      "below: consumer moved by %d, wr_id 5..7 left", SENDS);
	check(wr_ids_are(s[4], refilled, ARRAY_SIZE(refilled)),
	      "refill: wr_id 5..7 then 0..7");
}

int main(int argc, char **argv)
{
	struct ibv_srq_init_attr sia = { .attr = { .max_wr = SRQ_WR, .max_sge = 1 } };
	struct sample fresh, posted, armed, below, refill;
	const struct sample *all[] = { &fresh, &posted, &armed, &below, &refill };
	static const char *const names[] = { "fresh", "posted", "armed", "below", "refill" };
	struct ibv_send_wr swr = { .opcode = IBV_WR_SEND, .send_flags = IBV_SEND_SIGNALED },
			   *bad;
	struct ibv_srq_attr mattr = { .srq_limit = LIMIT };
	struct ibv_device **list;
	struct ibv_srq *srq;
	struct ibv_qp *qp;
	struct ibv_cq *cq;
	unsigned int k;
	bool fired;
	int i, n, ret;

	if (argc != 3)
		return fprintf(stderr, "usage: %s <ibdev> <sgid_index>\n", argv[0]), 2;
	ibdev = argv[1];
	sgid_index = atoi(argv[2]);
	drv = detect_driver();
	if (drv == DRV_OTHER)
		return fprintf(stderr, "%s is neither mlx5 nor rxe\n", ibdev), 2;
	list = ibv_get_device_list(&n);
	for (i = 0; list && i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev))
			ctx = ibv_open_device(list[i]);
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", ibdev), 2;
	if (fcntl(ctx->async_fd, F_SETFL, fcntl(ctx->async_fd, F_GETFL) | O_NONBLOCK))
		return fprintf(stderr, "async fd: %s\n", strerror(errno)), 2;
	pd = ibv_alloc_pd(ctx);
	cq = ibv_create_cq(ctx, 2 * (SENDS + 1), NULL, NULL, 0);
	srq = pd ? ibv_create_srq(pd, &sia) : NULL;
	if (!pd || !cq || !srq)
		return fprintf(stderr, "pd/cq/srq: %s\n", strerror(errno)), 2;
	qp = self_loop(cq, srq);
	if (!qp)
		return fprintf(stderr, "self-loop QP on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;

	if (drv == DRV_MLX5) {
		ret = netlink_init(srq);
		if (ret)
			return fprintf(stderr, "netlink: %s\n", strerror(-ret)), 2;
	}
	ret = sample(srq, &fresh);
	if (ret)
		return fprintf(stderr, "%s: %s (kernel without it?)\n",
			       drv == DRV_MLX5 ? "VFMIG_QUERY_SRQ" : "RXE_IB_METHOD_QUERY_SRQ",
			       strerror(-ret)), 2;
	if (post_recvs(srq, FIRST_POST))
		return fprintf(stderr, "post_srq_recv: %s\n", strerror(errno)), 2;
	if (sample(srq, &posted))
		return 2;
	if (ibv_modify_srq(srq, &mattr, IBV_SRQ_LIMIT))
		return fprintf(stderr, "ibv_modify_srq(limit %d): %s\n", LIMIT,
			       strerror(errno)), 2;
	if (sample(srq, &armed))
		return 2;
	for (i = 0; i < SENDS; i++) {
		swr.wr_id = i;
		if (ibv_post_send(qp, &swr, &bad) || reap(cq, 2))
			return fprintf(stderr, "self-SEND %d did not complete\n", i), 2;
	}
	fired = limit_event(srq);
	if (sample(srq, &below))
		return 2;
	if (post_recvs(srq, FIRST_POST))
		return fprintf(stderr, "post_srq_recv: %s\n", strerror(errno)), 2;
	if (sample(srq, &refill))
		return 2;

	if (drv == DRV_MLX5)
		check_mlx5(srq, &fresh);
	else
		check_rxe(srq, all);

	printf("\n== limit\n");
	check(fresh.limit == 0 && posted.limit == 0, "limit 0 before one is set");
	check(armed.limit == LIMIT && armed.srq_limit == LIMIT,
	      "armed: limit %u, srq_limit %u", armed.limit, armed.srq_limit);
	check(fired, "SRQ_LIMIT_REACHED after %d of %d receives consumed", SENDS, FIRST_POST);
	check(below.limit == 0 && below.srq_limit == 0,
	      "after the event: limit %u, srq_limit %u", below.limit, below.srq_limit);
	check(refill.limit == 0 && refill.srq_limit == 0,
	      "after the refill: limit %u, srq_limit %u", refill.limit, refill.srq_limit);

	printf("\n== states\n");
	for (k = 0; k < ARRAY_SIZE(all); k++)
		show(names[k], all[k]);

	ibv_destroy_qp(qp);
	ibv_destroy_srq(srq);
	ibv_destroy_cq(cq);
	ibv_dealloc_pd(pd);
	ibv_close_device(ctx);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
