// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright (c) 2016 Mellanox Technologies Ltd. All rights reserved.
 * Copyright (c) 2015 System Fabric Works, Inc. All rights reserved.
 */

#include <linux/skbuff.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/vmalloc.h>
#include <rdma/uverbs_ioctl.h>

#include "rxe.h"
#include "rxe_loc.h"
#include "rxe_queue.h"
#include "rxe_task.h"

#ifdef CONFIG_DEBUG_LOCK_ALLOC
/*
 * lockdep can detect false positive circular dependencies
 * when there are user-space socket API users or in kernel
 * users switching between a tcp and rdma transport.
 * Maybe also switching between siw and rxe may cause
 * problems as per default sockets are only classified
 * by family and not by ip protocol. And there might
 * be different locks used between the application
 * and the low level sockets.
 *
 * Problems were seen with ksmbd.ko and cifs.ko,
 * switching transports, use git blame to find
 * more details.
 */
static struct lock_class_key rxe_send_sk_key[2];
static struct lock_class_key rxe_send_slock_key[2];
#endif /* CONFIG_DEBUG_LOCK_ALLOC */

static inline void rxe_reclassify_send_socket(struct socket *sock)
{
#ifdef CONFIG_DEBUG_LOCK_ALLOC
	struct sock *sk = sock->sk;

	if (WARN_ON_ONCE(!sock_allow_reclassification(sk)))
		return;

	switch (sk->sk_family) {
	case AF_INET:
		sock_lock_init_class_and_name(sk,
					      "slock-AF_INET-RDMA-RXE-SEND",
					      &rxe_send_slock_key[0],
					      "sk_lock-AF_INET-RDMA-RXE-SEND",
					      &rxe_send_sk_key[0]);
		break;
	case AF_INET6:
		sock_lock_init_class_and_name(sk,
					      "slock-AF_INET6-RDMA-RXE-SEND",
					      &rxe_send_slock_key[1],
					      "sk_lock-AF_INET6-RDMA-RXE-SEND",
					      &rxe_send_sk_key[1]);
		break;
	default:
		WARN_ON_ONCE(1);
	}
#endif /* CONFIG_DEBUG_LOCK_ALLOC */
}

static int rxe_qp_chk_cap(struct rxe_dev *rxe, struct ib_qp_cap *cap,
			  int has_srq)
{
	if (cap->max_send_wr > rxe->attr.max_qp_wr) {
		rxe_dbg_dev(rxe, "invalid send wr = %u > %u\n",
			    cap->max_send_wr, rxe->attr.max_qp_wr);
		goto err1;
	}

	if (cap->max_send_sge > rxe->attr.max_send_sge) {
		rxe_dbg_dev(rxe, "invalid send sge = %u > %u\n",
			    cap->max_send_sge, rxe->attr.max_send_sge);
		goto err1;
	}

	if (!has_srq) {
		if (cap->max_recv_wr > rxe->attr.max_qp_wr) {
			rxe_dbg_dev(rxe, "invalid recv wr = %u > %u\n",
				    cap->max_recv_wr, rxe->attr.max_qp_wr);
			goto err1;
		}

		if (cap->max_recv_sge > rxe->attr.max_recv_sge) {
			rxe_dbg_dev(rxe, "invalid recv sge = %u > %u\n",
				    cap->max_recv_sge, rxe->attr.max_recv_sge);
			goto err1;
		}
	}

	if (cap->max_inline_data > rxe->max_inline_data) {
		rxe_dbg_dev(rxe, "invalid max inline data = %u > %d\n",
			 cap->max_inline_data, rxe->max_inline_data);
		goto err1;
	}

	return 0;

err1:
	return -EINVAL;
}

int rxe_qp_chk_init(struct rxe_dev *rxe, struct ib_qp_init_attr *init)
{
	struct ib_qp_cap *cap = &init->cap;
	struct rxe_port *port;
	int port_num = init->port_num;

	switch (init->qp_type) {
	case IB_QPT_GSI:
	case IB_QPT_RC:
	case IB_QPT_UC:
	case IB_QPT_UD:
		break;
	default:
		return -EOPNOTSUPP;
	}

	if (!init->recv_cq || !init->send_cq) {
		rxe_dbg_dev(rxe, "missing cq\n");
		goto err1;
	}

	if (rxe_qp_chk_cap(rxe, cap, !!init->srq))
		goto err1;

	if (init->qp_type == IB_QPT_GSI) {
		if (!rdma_is_port_valid(&rxe->ib_dev, port_num)) {
			rxe_dbg_dev(rxe, "invalid port = %d\n", port_num);
			goto err1;
		}

		port = &rxe->port;

		if (init->qp_type == IB_QPT_GSI && port->qp_gsi_index) {
			rxe_dbg_dev(rxe, "GSI QP exists for port %d\n", port_num);
			goto err1;
		}
	}

	return 0;

err1:
	return -EINVAL;
}

static int alloc_rd_atomic_resources(struct rxe_qp *qp, unsigned int n)
{
	qp->resp.res_head = 0;
	qp->resp.res_tail = 0;
	qp->resp.resources = kzalloc_objs(struct resp_res, n);

	if (!qp->resp.resources)
		return -ENOMEM;

	return 0;
}

static void free_rd_atomic_resources(struct rxe_qp *qp)
{
	if (qp->resp.resources) {
		int i;

		for (i = 0; i < qp->attr.max_dest_rd_atomic; i++) {
			struct resp_res *res = &qp->resp.resources[i];

			free_rd_atomic_resource(res);
		}
		kfree(qp->resp.resources);
		qp->resp.resources = NULL;
		qp->resp.res = NULL;
	}
}

void free_rd_atomic_resource(struct resp_res *res)
{
	res->type = 0;
}

static void cleanup_rd_atomic_resources(struct rxe_qp *qp)
{
	int i;
	struct resp_res *res;

	if (qp->resp.resources) {
		for (i = 0; i < qp->attr.max_dest_rd_atomic; i++) {
			res = &qp->resp.resources[i];
			free_rd_atomic_resource(res);
		}
	}
}

static void rxe_qp_init_misc(struct rxe_dev *rxe, struct rxe_qp *qp,
			     struct ib_qp_init_attr *init)
{
	struct rxe_port *port;
	u32 qpn;

	qp->sq_sig_type		= init->sq_sig_type;
	qp->attr.path_mtu	= 1;
	qp->mtu			= ib_mtu_enum_to_int(qp->attr.path_mtu);

	qpn			= qp->elem.index;
	port			= &rxe->port;

	switch (init->qp_type) {
	case IB_QPT_GSI:
		qp->ibqp.qp_num		= 1;
		port->qp_gsi_index	= qpn;
		qp->attr.port_num	= init->port_num;
		break;

	default:
		qp->ibqp.qp_num		= qpn;
		break;
	}

	spin_lock_init(&qp->state_lock);

	spin_lock_init(&qp->sq.sq_lock);
	spin_lock_init(&qp->rq.producer_lock);
	spin_lock_init(&qp->rq.consumer_lock);

	skb_queue_head_init(&qp->req_pkts);
	skb_queue_head_init(&qp->resp_pkts);

	atomic_set(&qp->ssn, 0);
	atomic_set(&qp->skb_out, 0);
}

static int rxe_init_sq(struct rxe_qp *qp, struct ib_qp_init_attr *init,
		       struct ib_udata *udata,
		       struct rxe_create_qp_resp __user *uresp,
		       u64 forced_vm_pgoff)
{
	struct rxe_dev *rxe = to_rdev(qp->ibqp.device);
	int wqe_size;
	int err;

	qp->sq.max_wr = init->cap.max_send_wr;
	wqe_size = max_t(int, init->cap.max_send_sge * sizeof(struct ib_sge),
			 init->cap.max_inline_data);
	qp->sq.max_sge = wqe_size / sizeof(struct ib_sge);
	qp->sq.max_inline = wqe_size;
	wqe_size += sizeof(struct rxe_send_wqe);

	qp->sq.queue = rxe_queue_init(rxe, &qp->sq.max_wr, wqe_size,
				      QUEUE_TYPE_FROM_CLIENT);
	if (!qp->sq.queue) {
		rxe_err_qp(qp, "Unable to allocate send queue\n");
		err = -ENOMEM;
		goto err_out;
	}

	/*
	 * prepare info for caller to mmap send queue if user space qp.
	 * @forced_vm_pgoff is non-zero only on the CRIU restore path
	 * (rxe_restore_qp), pinning the SQ ring mmap at the source's
	 * offset; the create path passes 0 for monotonic allocation.
	 */
	err = do_mmap_info(rxe, uresp ? &uresp->sq_mi : NULL, udata,
			   qp->sq.queue->buf, qp->sq.queue->buf_size,
			   &qp->sq.queue->ip, forced_vm_pgoff);
	if (err) {
		rxe_err_qp(qp, "do_mmap_info failed, err = %d\n", err);
		goto err_free;
	}

	/* return actual capabilities to caller which may be larger
	 * than requested
	 */
	init->cap.max_send_wr = qp->sq.max_wr;
	init->cap.max_send_sge = qp->sq.max_sge;
	init->cap.max_inline_data = qp->sq.max_inline;

	return 0;

err_free:
	vfree(qp->sq.queue->buf);
	kfree(qp->sq.queue);
	qp->sq.queue = NULL;
err_out:
	return err;
}

static int rxe_qp_init_req(struct rxe_dev *rxe, struct rxe_qp *qp,
			   struct ib_qp_init_attr *init, struct ib_udata *udata,
			   struct rxe_create_qp_resp __user *uresp,
			   u64 sq_forced_vm_pgoff)
{
	int err;

	/* if we don't finish qp create make sure queue is valid */
	skb_queue_head_init(&qp->req_pkts);

	err = sock_create_kern(&init_net, AF_INET, SOCK_DGRAM, 0, &qp->sk);
	if (err < 0)
		return err;
	rxe_reclassify_send_socket(qp->sk);
	qp->sk->sk->sk_user_data = qp;

	/* pick a source UDP port number for this QP based on
	 * the source QPN. this spreads traffic for different QPs
	 * across different NIC RX queues (while using a single
	 * flow for a given QP to maintain packet order).
	 * the port number must be in the Dynamic Ports range
	 * (0xc000 - 0xffff).
	 */
	qp->src_port = RXE_ROCE_V2_SPORT + (hash_32(qp_num(qp), 14) & 0x3fff);

	err = rxe_init_sq(qp, init, udata, uresp, sq_forced_vm_pgoff);
	if (err)
		return err;

	qp->req.wqe_index = queue_get_producer(qp->sq.queue,
					       QUEUE_TYPE_FROM_CLIENT);

	qp->req.opcode		= -1;
	qp->comp.opcode		= -1;

	rxe_init_task(&qp->send_task, qp, rxe_sender);

	qp->qp_timeout_jiffies = 0; /* Can't be set for UD/UC in modify_qp */
	if (init->qp_type == IB_QPT_RC) {
		timer_setup(&qp->rnr_nak_timer, rnr_nak_timer, 0);
		timer_setup(&qp->retrans_timer, retransmit_timer, 0);
	}
	return 0;
}

static int rxe_init_rq(struct rxe_qp *qp, struct ib_qp_init_attr *init,
		       struct ib_udata *udata,
		       struct rxe_create_qp_resp __user *uresp,
		       u64 forced_vm_pgoff)
{
	struct rxe_dev *rxe = to_rdev(qp->ibqp.device);
	int wqe_size;
	int err;

	qp->rq.max_wr = init->cap.max_recv_wr;
	qp->rq.max_sge = init->cap.max_recv_sge;
	wqe_size = sizeof(struct rxe_recv_wqe) +
				qp->rq.max_sge*sizeof(struct ib_sge);

	qp->rq.queue = rxe_queue_init(rxe, &qp->rq.max_wr, wqe_size,
				      QUEUE_TYPE_FROM_CLIENT);
	if (!qp->rq.queue) {
		rxe_err_qp(qp, "Unable to allocate recv queue\n");
		err = -ENOMEM;
		goto err_out;
	}

	/*
	 * prepare info for caller to mmap recv queue if user space qp.
	 * @forced_vm_pgoff is non-zero only on the CRIU restore path;
	 * see the SQ counterpart in rxe_init_sq.
	 */
	err = do_mmap_info(rxe, uresp ? &uresp->rq_mi : NULL, udata,
			   qp->rq.queue->buf, qp->rq.queue->buf_size,
			   &qp->rq.queue->ip, forced_vm_pgoff);
	if (err) {
		rxe_err_qp(qp, "do_mmap_info failed, err = %d\n", err);
		goto err_free;
	}

	/* return actual capabilities to caller which may be larger
	 * than requested
	 */
	init->cap.max_recv_wr = qp->rq.max_wr;

	return 0;

err_free:
	vfree(qp->rq.queue->buf);
	kfree(qp->rq.queue);
	qp->rq.queue = NULL;
err_out:
	return err;
}

static int rxe_qp_init_resp(struct rxe_dev *rxe, struct rxe_qp *qp,
			    struct ib_qp_init_attr *init,
			    struct ib_udata *udata,
			    struct rxe_create_qp_resp __user *uresp,
			    u64 rq_forced_vm_pgoff)
{
	int err;

	/* if we don't finish qp create make sure queue is valid */
	skb_queue_head_init(&qp->resp_pkts);

	if (!qp->srq) {
		err = rxe_init_rq(qp, init, udata, uresp, rq_forced_vm_pgoff);
		if (err)
			return err;
	}

	rxe_init_task(&qp->recv_task, qp, rxe_receiver);

	qp->resp.opcode		= OPCODE_NONE;
	qp->resp.msn		= 0;

	return 0;
}

/*
 * called by the create qp verb (sq/rq_forced_vm_pgoff == 0) and by the
 * CRIU restore qp verb (rxe_restore_qp), which passes the source-side
 * ring mmap offsets so the dumped VMAs map back 1:1 on the destination.
 */
int rxe_qp_from_init(struct rxe_dev *rxe, struct rxe_qp *qp, struct rxe_pd *pd,
		     struct ib_qp_init_attr *init,
		     struct rxe_create_qp_resp __user *uresp,
		     struct ib_pd *ibpd,
		     struct ib_udata *udata,
		     u64 sq_forced_vm_pgoff, u64 rq_forced_vm_pgoff)
{
	int err;
	struct rxe_cq *rcq = to_rcq(init->recv_cq);
	struct rxe_cq *scq = to_rcq(init->send_cq);
	struct rxe_srq *srq = init->srq ? to_rsrq(init->srq) : NULL;
	unsigned long flags;

	rxe_get(pd);
	rxe_get(rcq);
	rxe_get(scq);
	if (srq)
		rxe_get(srq);

	qp->pd = pd;
	qp->rcq = rcq;
	qp->scq = scq;
	qp->srq = srq;

	atomic_inc(&rcq->num_wq);
	atomic_inc(&scq->num_wq);

	rxe_qp_init_misc(rxe, qp, init);

	err = rxe_qp_init_req(rxe, qp, init, udata, uresp, sq_forced_vm_pgoff);
	if (err)
		goto err1;

	err = rxe_qp_init_resp(rxe, qp, init, udata, uresp, rq_forced_vm_pgoff);
	if (err)
		goto err2;

	spin_lock_irqsave(&qp->state_lock, flags);
	qp->attr.qp_state = IB_QPS_RESET;
	qp->valid = 1;
	spin_unlock_irqrestore(&qp->state_lock, flags);

	return 0;

err2:
	rxe_queue_cleanup(qp->sq.queue);
	qp->sq.queue = NULL;
err1:
	atomic_dec(&rcq->num_wq);
	atomic_dec(&scq->num_wq);

	qp->pd = NULL;
	qp->rcq = NULL;
	qp->scq = NULL;
	qp->srq = NULL;

	if (srq)
		rxe_put(srq);
	rxe_put(scq);
	rxe_put(rcq);
	rxe_put(pd);

	return err;
}

/*
 * CRIU restore: stamp a freshly-created QP with the captured wire
 * state from the rxe_restore_qp_req UHW and land it directly at its
 * final IBTA state. No ib_modify_qp chain runs -- this is the
 * software-device mirror of mlx5 adopting a LOAD_VHCA_STATE-preserved
 * QPC. The caller (rxe_restore_qp) has already created the QP at the
 * source qpn via rxe_qp_from_init with the source ring vm_pgoffs, so
 * qp->valid is set and the rings are mapped; here we overwrite the
 * attr / AV / PSN / cursor state that create-time defaults got wrong.
 *
 * The PSNs and SQ cursor are set to the *live* source values
 * (next-to-send, next-ack-expected, next-recv-expected) rather than
 * the modify-time bases, because an in-flight QP's cursors have
 * advanced past sq_psn/rq_psn and ib_modify_qp cannot express them.
 *
 * rd_atomic depths are stored verbatim (the source already rounded
 * them up to a power of two at modify time, so re-rounding here would
 * be a no-op and would break QUERY_QP byte-fidelity).
 */
int rxe_qp_restore_wire_state(struct rxe_qp *qp,
			      const struct rxe_restore_qp_req *req,
			      enum ib_qp_state state)
{
	unsigned long flags;
	int err;

	/* address path + transport attrs (mirrors rxe_qp_from_attr) */
	memcpy(&qp->pri_av, &req->av, sizeof(qp->pri_av));

	qp->attr.dest_qp_num	 = req->dest_qp_num;
	qp->attr.qkey		 = req->qkey;
	qp->attr.qp_access_flags = req->qp_access_flags;
	qp->attr.pkey_index	 = req->pkey_index;
	qp->attr.port_num	 = req->port_num;

	qp->attr.path_mtu	 = req->path_mtu;
	qp->mtu			 = ib_mtu_enum_to_int(req->path_mtu);

	qp->attr.retry_cnt	 = req->retry_cnt;
	qp->comp.retry_cnt	 = req->retry_cnt;
	qp->attr.rnr_retry	 = req->rnr_retry;
	qp->comp.rnr_retry	 = req->rnr_retry;
	qp->attr.min_rnr_timer	 = req->min_rnr_timer;

	qp->attr.timeout	 = req->timeout;
	if (req->timeout == 0) {
		qp->qp_timeout_jiffies = 0;
	} else {
		/* spec: timeout = 4.096 * 2 ^ timeout [us] */
		int j = nsecs_to_jiffies(4096ULL << req->timeout);

		qp->qp_timeout_jiffies = j ? j : 1;
	}

	qp->attr.max_rd_atomic	 = req->max_rd_atomic;
	atomic_set(&qp->req.rd_atomic, req->max_rd_atomic);

	if (req->max_dest_rd_atomic) {
		qp->attr.max_dest_rd_atomic = req->max_dest_rd_atomic;
		err = alloc_rd_atomic_resources(qp, req->max_dest_rd_atomic);
		if (err)
			return err;
	}

	qp->attr.sq_psn		 = req->sq_psn & BTH_PSN_MASK;
	qp->attr.rq_psn		 = req->rq_psn & BTH_PSN_MASK;

	/*
	 * live cursors: the per-flight state ib_modify_qp can't carry.
	 * Masked to PSN width to match the wire bookkeeping.
	 */
	qp->req.psn		 = req->req_psn & BTH_PSN_MASK;
	qp->comp.psn		 = req->comp_psn & BTH_PSN_MASK;
	qp->resp.psn		 = req->resp_psn & BTH_PSN_MASK;
	qp->resp.msn		 = req->resp_msn;
	qp->req.wqe_index	 = req->req_wqe_index;
	atomic_set(&qp->ssn, req->ssn);

	/*
	 * Responder continuity scalars. These describe where the responder
	 * sits in the *peer's* request stream (mid multi-packet message,
	 * last ack/nak emitted), so they are independent of whether the
	 * local SQ was in-flight: a drained / pure-responder QP still needs
	 * them. Restore unconditionally here rather than in
	 * rxe_qp_restore_inflight() (which only runs when an SQ/RQ/res image
	 * tail is present). Without resp.opcode in particular, a peer
	 * replaying a multi-packet RDMA WRITE/SEND hits check_op_seq() with
	 * resp.opcode == OPCODE_NONE -> RESPST_ERR_MISSING_OPCODE_FIRST ->
	 * AETH_NAK_INVALID_REQ, completing the peer's WQE with
	 * IB_WC_REM_INV_REQ_ERR.
	 */
	qp->resp.ack_psn	 = req->resp_ack_psn & BTH_PSN_MASK;
	qp->resp.opcode		 = req->resp_opcode;
	qp->resp.status		 = req->resp_status;
	qp->resp.aeth_syndrome	 = req->resp_aeth_syndrome;

	/*
	 * Seed the freshly-created ring cursors to the source base so the
	 * shared-page producer/consumer that userspace reads agree with
	 * qp->req.wqe_index. Without this the ring is left at 0/0 while
	 * wqe_index sits at the source base: the first post-restore
	 * post_send lands at slot 0, but the requester computes
	 * wqe_index == producer and skips the WQE forever (no packet,
	 * post_send hangs). For a drained QP the source cursors equal the
	 * wqe_index base, so producer/consumer/wqe_index stay coherent.
	 */
	if (qp->sq.queue)
		queue_seed_from_client(qp->sq.queue, req->sq_producer,
				 req->sq_consumer);
	if (qp->rq.queue && !qp->srq)
		queue_seed_from_client(qp->rq.queue, req->rq_producer,
				 req->rq_consumer);

	spin_lock_irqsave(&qp->state_lock, flags);
	qp->attr.qp_state	 = state;
	qp->attr.cur_qp_state	 = state;
	spin_unlock_irqrestore(&qp->state_lock, flags);

	return 0;
}

/*
 * Apply a non-drained QP's captured in-flight datapath onto the freshly
 * created rings, after rxe_qp_restore_wire_state() has stamped the
 * PSNs/AV/attrs. Each image is the [consumer, producer) subspan QUERY_QP
 * emitted; queue_inflight_restore() scatters it back to the same absolute
 * slots (validating the geometry against the cursors, -EINVAL on
 * mismatch) so the resumed client's cached indices still point at the
 * right WQEs. A drained QP has no image tail and never reaches here.
 */
/*
 * Reinstate the message the responder was part way through: an RDMA
 * WRITE's cursors, and for a SEND the receive it had taken, with its
 * progress. The image comes from userspace, so check everything the
 * datapath indexes with before the next packet of the message uses it.
 */
static int rxe_qp_restore_responder(struct rxe_qp *qp,
				    const struct rxe_restore_qp_req *req,
				    const struct rxe_qp_resp_image *img)
{
	u32 mid = rxe_resp_mid_message(req->resp_opcode);
	const struct rxe_recv_wqe *wqe = (const void *)(img + 1);
	const struct rxe_dma_info *dma = &wqe->dma;
	u64 total = 0, done = 0;
	unsigned int i, max_sge;

	if (!mid || req->resp_image_bytes < sizeof(*img) ||
	    req->resp_image_bytes != sizeof(*img) + img->wqe_bytes ||
	    img->reserved || !(mid & RXE_SEND_MASK) != !img->wqe_bytes)
		return -EINVAL;

	qp->resp.va = img->va;
	qp->resp.offset = img->offset;
	qp->resp.resid = img->resid;
	qp->resp.length = img->length;
	qp->resp.rkey = img->rkey;
	qp->resp.drop_msg = !!img->drop_msg;
	if (!img->wqe_bytes)
		return 0;

	if (qp->srq)
		max_sge = qp->srq->rq.max_sge;
	else if (qp->rq.queue)
		max_sge = qp->rq.max_sge;
	else
		return -EINVAL;
	if (img->wqe_bytes < sizeof(*wqe) || dma->num_sge > max_sge ||
	    dma->num_sge > RXE_MAX_SGE ||
	    img->wqe_bytes != sizeof(*wqe) + dma->num_sge * sizeof(dma->sge[0]))
		return -EINVAL;

	for (i = 0; i < dma->num_sge; i++)
		total += dma->sge[i].length;
	if (dma->length != total || dma->resid > dma->length ||
	    dma->cur_sge > dma->num_sge)
		return -EINVAL;
	for (i = 0; i < dma->cur_sge; i++)
		done += dma->sge[i].length;
	if (dma->cur_sge < dma->num_sge) {
		if (dma->sge_offset > dma->sge[dma->cur_sge].length)
			return -EINVAL;
		done += dma->sge_offset;
	} else if (dma->sge_offset) {
		return -EINVAL;
	}
	if (done != dma->length - dma->resid)
		return -EINVAL;

	/* Completing the receive advances a QP's own receive queue past it. */
	if (!qp->srq && queue_empty(qp->rq.queue, qp->rq.queue->type))
		return -EINVAL;

	memcpy(&qp->resp.srq_wqe, wqe, img->wqe_bytes);
	qp->resp.wqe = &qp->resp.srq_wqe.wqe;
	return 0;
}

int rxe_qp_restore_inflight(struct rxe_qp *qp,
			    const struct rxe_restore_qp_req *req,
			    const void *sq_image, const void *rq_image,
			    const void *res_image, const void *resp_image)
{
	int err;

	if (sq_image) {
		if (!qp->sq.queue)
			return -EINVAL;
		err = queue_inflight_restore(qp->sq.queue, req->sq_producer,
					     req->sq_consumer, sq_image,
					     req->sq_image_bytes);
		if (err)
			return err;
		queue_seed_from_client(qp->sq.queue, req->sq_producer,
				 req->sq_consumer);
		/*
		 * Rewind the requester to the unacked tail so it replays the
		 * whole [consumer, producer) window; the peer drops duplicate
		 * PSNs. rxe_qp_resume() arms the retry that resets each
		 * blitted WQE's DMA cursor before the send_task runs.
		 */
		qp->req.wqe_index = req->sq_consumer & qp->sq.queue->index_mask;
	}

	if (rq_image) {
		if (!qp->rq.queue || qp->srq)
			return -EINVAL;
		err = queue_inflight_restore(qp->rq.queue, req->rq_producer,
					     req->rq_consumer, rq_image,
					     req->rq_image_bytes);
		if (err)
			return err;
		queue_seed_from_client(qp->rq.queue, req->rq_producer,
				 req->rq_consumer);
	}

	if (res_image) {
		size_t want = (size_t)qp->attr.max_dest_rd_atomic *
			      sizeof(struct resp_res);

		if (!qp->resp.resources || want == 0 ||
		    want != req->res_image_bytes)
			return -EINVAL;
		memcpy(qp->resp.resources, res_image, want);
		qp->resp.res_head = req->res_head;
		qp->resp.res_tail = req->res_tail;
	}

	if (resp_image)
		return rxe_qp_restore_responder(qp, req, resp_image);

	return 0;
}

/* called by the query qp verb */
int rxe_qp_to_init(struct rxe_qp *qp, struct ib_qp_init_attr *init)
{
	init->event_handler		= qp->ibqp.event_handler;
	init->qp_context		= qp->ibqp.qp_context;
	init->send_cq			= qp->ibqp.send_cq;
	init->recv_cq			= qp->ibqp.recv_cq;
	init->srq			= qp->ibqp.srq;

	init->cap.max_send_wr		= qp->sq.max_wr;
	init->cap.max_send_sge		= qp->sq.max_sge;
	init->cap.max_inline_data	= qp->sq.max_inline;

	if (!qp->srq) {
		init->cap.max_recv_wr		= qp->rq.max_wr;
		init->cap.max_recv_sge		= qp->rq.max_sge;
	}

	init->sq_sig_type		= qp->sq_sig_type;

	init->qp_type			= qp->ibqp.qp_type;
	init->port_num			= 1;

	return 0;
}

int rxe_qp_chk_attr(struct rxe_dev *rxe, struct rxe_qp *qp,
		    struct ib_qp_attr *attr, int mask)
{
	if (mask & IB_QP_PORT) {
		if (!rdma_is_port_valid(&rxe->ib_dev, attr->port_num)) {
			rxe_dbg_qp(qp, "invalid port %d\n", attr->port_num);
			goto err1;
		}
	}

	if (mask & IB_QP_CAP && rxe_qp_chk_cap(rxe, &attr->cap, !!qp->srq))
		goto err1;

	if (mask & IB_QP_ACCESS_FLAGS) {
		if (!(qp_type(qp) == IB_QPT_RC || qp_type(qp) == IB_QPT_UC))
			goto err1;
		if (attr->qp_access_flags & ~RXE_ACCESS_SUPPORTED_QP)
			goto err1;
	}

	if (mask & IB_QP_AV && rxe_av_chk_attr(qp, &attr->ah_attr))
		goto err1;

	if (mask & IB_QP_ALT_PATH) {
		if (rxe_av_chk_attr(qp, &attr->alt_ah_attr))
			goto err1;
		if (!rdma_is_port_valid(&rxe->ib_dev, attr->alt_port_num))  {
			rxe_dbg_qp(qp, "invalid alt port %d\n", attr->alt_port_num);
			goto err1;
		}
		if (attr->alt_timeout > 31) {
			rxe_dbg_qp(qp, "invalid alt timeout %d > 31\n",
				 attr->alt_timeout);
			goto err1;
		}
	}

	if (mask & IB_QP_PATH_MTU) {
		struct rxe_port *port = &rxe->port;

		enum ib_mtu max_mtu = port->attr.max_mtu;
		enum ib_mtu mtu = attr->path_mtu;

		if (mtu > max_mtu) {
			rxe_dbg_qp(qp, "invalid mtu (%d) > (%d)\n",
				 ib_mtu_enum_to_int(mtu),
				 ib_mtu_enum_to_int(max_mtu));
			goto err1;
		}
	}

	if (mask & IB_QP_MAX_QP_RD_ATOMIC) {
		if (attr->max_rd_atomic > rxe->attr.max_qp_rd_atom) {
			rxe_dbg_qp(qp, "invalid max_rd_atomic %u > %u\n",
				   attr->max_rd_atomic,
				   rxe->attr.max_qp_rd_atom);
			goto err1;
		}
	}

	if (mask & IB_QP_TIMEOUT) {
		if (attr->timeout > 31) {
			rxe_dbg_qp(qp, "invalid timeout %d > 31\n",
					attr->timeout);
			goto err1;
		}
	}

	return 0;

err1:
	return -EINVAL;
}

/* move the qp to the reset state */
static void rxe_qp_reset(struct rxe_qp *qp)
{
	/* stop tasks from running */
	rxe_disable_task(&qp->recv_task);
	rxe_disable_task(&qp->send_task);

	/* drain work and packet queuesc */
	rxe_sender(qp);
	rxe_receiver(qp);

	if (qp->rq.queue)
		rxe_queue_reset(qp->rq.queue);
	if (qp->sq.queue)
		rxe_queue_reset(qp->sq.queue);

	/* cleanup attributes */
	atomic_set(&qp->ssn, 0);
	qp->req.opcode = -1;
	qp->req.need_retry = 0;
	qp->req.wait_for_rnr_timer = 0;
	qp->req.noack_pkts = 0;
	qp->resp.msn = 0;
	qp->resp.opcode = -1;
	qp->resp.drop_msg = 0;
	qp->resp.goto_error = 0;
	qp->resp.sent_psn_nak = 0;

	if (qp->resp.mr) {
		rxe_put(qp->resp.mr);
		qp->resp.mr = NULL;
	}

	cleanup_rd_atomic_resources(qp);

	/* reenable tasks */
	rxe_enable_task(&qp->recv_task);
	rxe_enable_task(&qp->send_task);
}

/*
 * CRIU dump: non-destructively freeze a QP's datapath so a consistent
 * PSN/cursor snapshot can be taken. Unlike rxe_qp_reset / rxe_qp_error
 * this touches NO IBTA state -- it only drains and parks the
 * requester/completer (send_task) and responder (recv_task) work so no
 * packet/WQE processing advances the PSNs mid-snapshot. Mirrors mlx5's
 * SAVE_VHCA_STATE freeze; the QP stays in whatever state it was
 * (typically RTS) and ibv_query_qp still reports that state.
 *
 * rxe_disable_task drains any in-flight run and blocks until the task
 * is quiescent, so on return the datapath is guaranteed idle.
 */
void rxe_qp_pause(struct rxe_qp *qp)
{
	unsigned long flags;

	/*
	 * Idempotent: a redundant freeze must not re-run. dp_frozen pairs
	 * with rxe_qp_resume so the enable/disable refcount stays matched.
	 */
	spin_lock_irqsave(&qp->state_lock, flags);
	if (qp->dp_frozen) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		rxe_dbg_qp(qp, "freeze: already frozen (redundant)\n");
		return;
	}
	qp->dp_frozen = true;
	spin_unlock_irqrestore(&qp->state_lock, flags);

	rxe_disable_task(&qp->send_task);
	rxe_disable_task(&qp->recv_task);

	/*
	 * Leave the QP with empty packet queues so it can be queried,
	 * resumed or destroyed without a leaked reference. check_type_state()
	 * now drops inbound packets once dp_frozen is visible, but a packet
	 * that read dp_frozen == false just before the store above can still
	 * be queued onto req_pkts/resp_pkts after rxe_disable_task() parked
	 * the tasks -- and every queued skb pins a QP reference that the
	 * parked responder/completer will never release (the destroy path
	 * would then block in __rxe_cleanup until the refcount timeout).
	 *
	 * synchronize_net() waits out any rxe_rcv() softirq already in
	 * flight, so once it returns no further skb can be enqueued (newer
	 * receives observe dp_frozen and are dropped). Draining afterward
	 * therefore empties the queues for good. The pre-freeze backlog was
	 * already consumed by rxe_disable_task() above; this only mops up the
	 * race stragglers. The dropped packets are recovered by the RC peer's
	 * retransmit after thaw.
	 */
	synchronize_net();
	rxe_drain_req_pkts(qp);
	rxe_drain_resp_pkts(qp);

	rxe_dbg_qp(qp, "freeze: parked, state=%d\n", qp_state(qp));
}

/*
 * CRIU (S6a): undo rxe_qp_pause; re-arm the datapath tasks and replay
 * any work the freeze stalled.
 *
 * A freeze is indistinguishable from a network stall, so on thaw the
 * requester must resume any outstanding SQ work exactly as the retransmit
 * timer would have. Kick send_task when the QP is RTS with unconsumed SQ
 * WQEs, after arming a retry (need_retry): mirrors rnr_nak_timer() -- set
 * need_retry + clear wait_for_rnr_timer under state_lock so the
 * rxe_requester gate (need_retry && !wait_for_rnr_timer) fires
 * immediately and req_retry() resumes the first unacked WQE from
 * qp->comp.psn (the peer drops duplicate PSNs).
 *
 * Also drain the responder: an inbound packet that arrived while the QP
 * was frozen (e.g. a peer thawed first) is queued on qp->req_pkts with
 * recv_task parked, and rxe_enable_task alone does not re-run it.
 *
 * Both kicks are no-ops for a QP resumed after a dump-freeze with an
 * empty ring / inbound queue.
 */
void rxe_qp_resume(struct rxe_qp *qp)
{
	bool kick_send = false, kick_recv = false;
	unsigned long flags;

	/*
	 * Idempotent (pairs with rxe_qp_pause): only thaw a QP that we
	 * actually parked. A redundant resume on a live QP would
	 * rxe_enable_task() -> force the task state to IDLE while a
	 * send_task work item is still pending, so the next rnr-timer
	 * reschedule does rxe_get()+num_sched++ but queue_work() returns
	 * false (already pending), permanently leaking a task reservation
	 * (num_sched > num_done) and hanging the eventual destroy.
	 */
	spin_lock_irqsave(&qp->state_lock, flags);
	if (!qp->dp_frozen) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		rxe_dbg_qp(qp, "thaw: not frozen (redundant/none), state=%d\n",
			   qp_state(qp));
		return;
	}
	qp->dp_frozen = false;
	spin_unlock_irqrestore(&qp->state_lock, flags);

	rxe_enable_task(&qp->send_task);
	rxe_enable_task(&qp->recv_task);

	if (qp->sq.queue && qp_state(qp) == IB_QPS_RTS &&
	    queue_get_producer(qp->sq.queue, qp->sq.queue->type) !=
	    queue_get_consumer(qp->sq.queue, qp->sq.queue->type)) {
		spin_lock_irqsave(&qp->state_lock, flags);
		qp->req.need_retry = 1;
		qp->req.wait_for_rnr_timer = 0;
		spin_unlock_irqrestore(&qp->state_lock, flags);
		rxe_sched_task(&qp->send_task);
		kick_send = true;
	}

	if (!skb_queue_empty(&qp->req_pkts)) {
		rxe_sched_task(&qp->recv_task);
		kick_recv = true;
	}

	rxe_dbg_qp(qp,
		   "thaw: state=%d sq(prod=%u cons=%u) kick_send=%d kick_recv=%d\n",
		   qp_state(qp),
		   qp->sq.queue ?
			queue_get_producer(qp->sq.queue, qp->sq.queue->type) : 0,
		   qp->sq.queue ?
			queue_get_consumer(qp->sq.queue, qp->sq.queue->type) : 0,
		   kick_send, kick_recv);
}

/* move the qp to the error state */
void rxe_qp_error(struct rxe_qp *qp)
{
	unsigned long flags;

	spin_lock_irqsave(&qp->state_lock, flags);
	qp->attr.qp_state = IB_QPS_ERR;

	/* drain work and packet queues */
	rxe_sched_task(&qp->recv_task);
	rxe_sched_task(&qp->send_task);
	spin_unlock_irqrestore(&qp->state_lock, flags);
}

static void rxe_qp_sqd(struct rxe_qp *qp, struct ib_qp_attr *attr,
		       int mask)
{
	unsigned long flags;

	spin_lock_irqsave(&qp->state_lock, flags);
	qp->attr.sq_draining = 1;
	rxe_sched_task(&qp->send_task);
	spin_unlock_irqrestore(&qp->state_lock, flags);
}

/* caller should hold qp->state_lock */
static int __qp_chk_state(struct rxe_qp *qp, struct ib_qp_attr *attr,
			    int mask)
{
	enum ib_qp_state cur_state;
	enum ib_qp_state new_state;

	cur_state = (mask & IB_QP_CUR_STATE) ?
				attr->cur_qp_state : qp->attr.qp_state;
	new_state = (mask & IB_QP_STATE) ?
				attr->qp_state : cur_state;

	if (!ib_modify_qp_is_ok(cur_state, new_state, qp_type(qp), mask))
		return -EINVAL;

	if (mask & IB_QP_STATE && cur_state == IB_QPS_SQD) {
		if (qp->attr.sq_draining && new_state != IB_QPS_ERR)
			return -EINVAL;
	}

	return 0;
}

static const char *const qps2str[] = {
	[IB_QPS_RESET]	= "RESET",
	[IB_QPS_INIT]	= "INIT",
	[IB_QPS_RTR]	= "RTR",
	[IB_QPS_RTS]	= "RTS",
	[IB_QPS_SQD]	= "SQD",
	[IB_QPS_SQE]	= "SQE",
	[IB_QPS_ERR]	= "ERR",
};

/* called by the modify qp verb */
int rxe_qp_from_attr(struct rxe_qp *qp, struct ib_qp_attr *attr, int mask,
		     struct ib_udata *udata)
{
	int err;

	if (mask & IB_QP_CUR_STATE)
		qp->attr.cur_qp_state = attr->qp_state;

	if (mask & IB_QP_STATE) {
		unsigned long flags;

		spin_lock_irqsave(&qp->state_lock, flags);
		err = __qp_chk_state(qp, attr, mask);
		if (!err) {
			qp->attr.qp_state = attr->qp_state;
			rxe_dbg_qp(qp, "state -> %s\n",
					qps2str[attr->qp_state]);
		}
		spin_unlock_irqrestore(&qp->state_lock, flags);

		if (err)
			return err;

		switch (attr->qp_state) {
		case IB_QPS_RESET:
			rxe_qp_reset(qp);
			break;
		case IB_QPS_SQD:
			rxe_qp_sqd(qp, attr, mask);
			break;
		case IB_QPS_ERR:
			rxe_qp_error(qp);
			break;
		default:
			break;
		}
	}

	if (mask & IB_QP_MAX_QP_RD_ATOMIC) {
		int max_rd_atomic = attr->max_rd_atomic ?
			roundup_pow_of_two(attr->max_rd_atomic) : 0;

		qp->attr.max_rd_atomic = max_rd_atomic;
		atomic_set(&qp->req.rd_atomic, max_rd_atomic);
	}

	if (mask & IB_QP_MAX_DEST_RD_ATOMIC) {
		int max_dest_rd_atomic = attr->max_dest_rd_atomic ?
			roundup_pow_of_two(attr->max_dest_rd_atomic) : 0;

		qp->attr.max_dest_rd_atomic = max_dest_rd_atomic;

		/*
		 * Not gated by IB_QP_STATE, so the responder task is live.
		 * Quiesce recv_task like rxe_qp_reset() before swapping the
		 * rd_atomic array, so rxe_receiver() cannot race the free/
		 * realloc.
		 */
		rxe_disable_task(&qp->recv_task);
		free_rd_atomic_resources(qp);
		err = alloc_rd_atomic_resources(qp, max_dest_rd_atomic);
		/*
		 * On ENOMEM leave recv_task quiesced: qp->resp.resources is
		 * NULL and rxe_prepare_res()/find_resource() would deref it.
		 * Re-enable only after a fresh array is installed.
		 */
		if (err)
			return err;
		rxe_enable_task(&qp->recv_task);
	}

	if (mask & IB_QP_EN_SQD_ASYNC_NOTIFY)
		qp->attr.en_sqd_async_notify = attr->en_sqd_async_notify;

	if (mask & IB_QP_ACCESS_FLAGS)
		qp->attr.qp_access_flags = attr->qp_access_flags;

	if (mask & IB_QP_PKEY_INDEX)
		qp->attr.pkey_index = attr->pkey_index;

	if (mask & IB_QP_PORT)
		qp->attr.port_num = attr->port_num;

	if (mask & IB_QP_QKEY)
		qp->attr.qkey = attr->qkey;

	if (mask & IB_QP_AV)
		rxe_init_av(&attr->ah_attr, &qp->pri_av);

	if (mask & IB_QP_ALT_PATH) {
		rxe_init_av(&attr->alt_ah_attr, &qp->alt_av);
		qp->attr.alt_port_num = attr->alt_port_num;
		qp->attr.alt_pkey_index = attr->alt_pkey_index;
		qp->attr.alt_timeout = attr->alt_timeout;
	}

	if (mask & IB_QP_PATH_MTU) {
		qp->attr.path_mtu = attr->path_mtu;
		qp->mtu = ib_mtu_enum_to_int(attr->path_mtu);
	}

	if (mask & IB_QP_TIMEOUT) {
		qp->attr.timeout = attr->timeout;
		if (attr->timeout == 0) {
			qp->qp_timeout_jiffies = 0;
		} else {
			/* According to the spec, timeout = 4.096 * 2 ^ attr->timeout [us] */
			int j = nsecs_to_jiffies(4096ULL << attr->timeout);

			qp->qp_timeout_jiffies = j ? j : 1;
		}
	}

	if (mask & IB_QP_RETRY_CNT) {
		qp->attr.retry_cnt = attr->retry_cnt;
		qp->comp.retry_cnt = attr->retry_cnt;
		rxe_dbg_qp(qp, "set retry count = %d\n", attr->retry_cnt);
	}

	if (mask & IB_QP_RNR_RETRY) {
		qp->attr.rnr_retry = attr->rnr_retry;
		qp->comp.rnr_retry = attr->rnr_retry;
		rxe_dbg_qp(qp, "set rnr retry count = %d\n", attr->rnr_retry);
	}

	if (mask & IB_QP_RQ_PSN) {
		qp->attr.rq_psn = (attr->rq_psn & BTH_PSN_MASK);
		qp->resp.psn = qp->attr.rq_psn;
		rxe_dbg_qp(qp, "set resp psn = 0x%x\n", qp->resp.psn);
	}

	if (mask & IB_QP_MIN_RNR_TIMER) {
		qp->attr.min_rnr_timer = attr->min_rnr_timer;
		rxe_dbg_qp(qp, "set min rnr timer = 0x%x\n",
			 attr->min_rnr_timer);
	}

	if (mask & IB_QP_SQ_PSN) {
		qp->attr.sq_psn = (attr->sq_psn & BTH_PSN_MASK);
		qp->req.psn = qp->attr.sq_psn;
		qp->comp.psn = qp->attr.sq_psn;
		rxe_dbg_qp(qp, "set req psn = 0x%x\n", qp->req.psn);
	}

	if (mask & IB_QP_PATH_MIG_STATE)
		qp->attr.path_mig_state = attr->path_mig_state;

	if (mask & IB_QP_DEST_QPN)
		qp->attr.dest_qp_num = attr->dest_qp_num;

	return 0;
}

/* called by the query qp verb */
int rxe_qp_to_attr(struct rxe_qp *qp, struct ib_qp_attr *attr, int mask)
{
	unsigned long flags;

	*attr = qp->attr;

	attr->rq_psn				= qp->resp.psn;
	attr->sq_psn				= qp->req.psn;

	attr->cap.max_send_wr			= qp->sq.max_wr;
	attr->cap.max_send_sge			= qp->sq.max_sge;
	attr->cap.max_inline_data		= qp->sq.max_inline;

	if (!qp->srq) {
		attr->cap.max_recv_wr		= qp->rq.max_wr;
		attr->cap.max_recv_sge		= qp->rq.max_sge;
	}

	rxe_av_to_attr(&qp->pri_av, &attr->ah_attr);
	rxe_av_to_attr(&qp->alt_av, &attr->alt_ah_attr);

	/* Applications that get this state typically spin on it.
	 * Yield the processor
	 */
	spin_lock_irqsave(&qp->state_lock, flags);
	attr->cur_qp_state = qp_state(qp);
	if (qp->attr.sq_draining) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		cond_resched();
	} else {
		spin_unlock_irqrestore(&qp->state_lock, flags);
	}

	return 0;
}

int rxe_qp_chk_destroy(struct rxe_qp *qp)
{
	/* See IBA o10-2.2.3
	 * An attempt to destroy a QP while attached to a mcast group
	 * will fail immediately.
	 */
	if (atomic_read(&qp->mcg_num)) {
		rxe_dbg_qp(qp, "Attempt to destroy while attached to multicast group\n");
		return -EBUSY;
	}

	return 0;
}

/* called when the last reference to the qp is dropped */
static void rxe_qp_do_cleanup(struct work_struct *work)
{
	struct rxe_qp *qp = container_of(work, typeof(*qp), cleanup_work.work);
	unsigned long flags;

	spin_lock_irqsave(&qp->state_lock, flags);
	qp->valid = 0;
	spin_unlock_irqrestore(&qp->state_lock, flags);
	qp->qp_timeout_jiffies = 0;

	/* In the function timer_setup, .function is initialized. If .function
	 * is NULL, it indicates the function timer_setup is not called, the
	 * timer is not initialized. Or else, the timer is initialized.
	 */
	if (qp_type(qp) == IB_QPT_RC && qp->retrans_timer.function &&
		qp->rnr_nak_timer.function) {
		timer_delete_sync(&qp->retrans_timer);
		timer_delete_sync(&qp->rnr_nak_timer);
	}

	if (qp->recv_task.func)
		rxe_cleanup_task(&qp->recv_task);

	if (qp->send_task.func)
		rxe_cleanup_task(&qp->send_task);

	/* flush out any receive wr's or pending requests */
	rxe_sender(qp);
	rxe_receiver(qp);

	if (qp->sq.queue)
		rxe_queue_cleanup(qp->sq.queue);

	if (qp->srq)
		rxe_put(qp->srq);

	if (qp->rq.queue)
		rxe_queue_cleanup(qp->rq.queue);

	if (qp->scq) {
		atomic_dec(&qp->scq->num_wq);
		rxe_put(qp->scq);
	}

	if (qp->rcq) {
		atomic_dec(&qp->rcq->num_wq);
		rxe_put(qp->rcq);
	}

	if (qp->pd)
		rxe_put(qp->pd);

	if (qp->resp.mr)
		rxe_put(qp->resp.mr);

	free_rd_atomic_resources(qp);

	if (qp->sk) {
		if (qp_type(qp) == IB_QPT_RC)
			sk_dst_reset(qp->sk->sk);

		kernel_sock_shutdown(qp->sk, SHUT_RDWR);
		sock_release(qp->sk);
	}
}

/* called when the last reference to the qp is dropped */
void rxe_qp_cleanup(struct rxe_pool_elem *elem)
{
	struct rxe_qp *qp = container_of(elem, typeof(*qp), elem);

	execute_in_process_context(rxe_qp_do_cleanup, &qp->cleanup_work);
}
