// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright (c) 2016 Mellanox Technologies Ltd. All rights reserved.
 * Copyright (c) 2015 System Fabric Works, Inc. All rights reserved.
 */

#include <linux/dma-mapping.h>
#include <net/addrconf.h>
#include <rdma/uverbs_ioctl.h>

#include "rxe.h"
#include "rxe_queue.h"
#include "rxe_hw_counters.h"

/* Driver-private RXE_IB_OBJECT_MIGRATE uverbs object (rxe_migrate.c). */
extern const struct uapi_definition rxe_migrate_defs[];

static int post_one_recv(struct rxe_rq *rq, const struct ib_recv_wr *ibwr);

/* dev */
static int rxe_query_device(struct ib_device *ibdev,
			    struct ib_device_attr *attr,
			    struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	int err;

	err = ib_no_udata_io(udata);
	if (err)
		return err;

	memcpy(attr, &rxe->attr, sizeof(*attr));

	return 0;
}

static int rxe_query_port(struct ib_device *ibdev,
			  u32 port_num, struct ib_port_attr *attr)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	struct net_device *ndev;
	int err, ret;

	if (port_num != 1) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "bad port_num = %d\n", port_num);
		goto err_out;
	}

	ndev = ib_device_get_netdev(ibdev, 1);
	if (!ndev) {
		err = -ENODEV;
		goto err_out;
	}

	memcpy(attr, &rxe->port.attr, sizeof(*attr));

	mutex_lock(&rxe->usdev_lock);
	ret = ib_get_eth_speed(ibdev, port_num, &attr->active_speed,
			       &attr->active_width);

	attr->state = ib_get_curr_port_state(ndev);
	if (attr->state == IB_PORT_ACTIVE)
		attr->phys_state = IB_PORT_PHYS_STATE_LINK_UP;
	else if (netif_get_flags(ndev) & IFF_UP)
		attr->phys_state = IB_PORT_PHYS_STATE_POLLING;
	else
		attr->phys_state = IB_PORT_PHYS_STATE_DISABLED;

	mutex_unlock(&rxe->usdev_lock);

	dev_put(ndev);
	return ret;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_query_gid(struct ib_device *ibdev, u32 port, int idx,
			 union ib_gid *gid)
{
	struct rxe_dev *rxe = to_rdev(ibdev);

	/* subnet_prefix == interface_id == 0; */
	memset(gid, 0, sizeof(*gid));
	memcpy(gid->raw, rxe->raw_gid, ETH_ALEN);

	return 0;
}

static int rxe_query_pkey(struct ib_device *ibdev,
			  u32 port_num, u16 index, u16 *pkey)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	int err;

	if (index != 0) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "bad pkey index = %d\n", index);
		goto err_out;
	}

	*pkey = IB_DEFAULT_PKEY_FULL;
	return 0;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_modify_device(struct ib_device *ibdev,
			     int mask, struct ib_device_modify *attr)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	int err;

	if (mask & ~(IB_DEVICE_MODIFY_SYS_IMAGE_GUID |
		     IB_DEVICE_MODIFY_NODE_DESC)) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "unsupported mask = 0x%x\n", mask);
		goto err_out;
	}

	if (mask & IB_DEVICE_MODIFY_SYS_IMAGE_GUID)
		rxe->attr.sys_image_guid = cpu_to_be64(attr->sys_image_guid);

	if (mask & IB_DEVICE_MODIFY_NODE_DESC) {
		memcpy(rxe->ib_dev.node_desc,
		       attr->node_desc, sizeof(rxe->ib_dev.node_desc));
	}

	return 0;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_modify_port(struct ib_device *ibdev, u32 port_num,
			   int mask, struct ib_port_modify *attr)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	struct rxe_port *port;
	int err;

	if (port_num != 1) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "bad port_num = %d\n", port_num);
		goto err_out;
	}

	//TODO is shutdown useful
	if (mask & ~(IB_PORT_RESET_QKEY_CNTR)) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "unsupported mask = 0x%x\n", mask);
		goto err_out;
	}

	port = &rxe->port;
	port->attr.port_cap_flags |= attr->set_port_cap_mask;
	port->attr.port_cap_flags &= ~attr->clr_port_cap_mask;

	if (mask & IB_PORT_RESET_QKEY_CNTR)
		port->attr.qkey_viol_cntr = 0;

	return 0;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static enum rdma_link_layer rxe_get_link_layer(struct ib_device *ibdev,
					       u32 port_num)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	int err;

	if (port_num != 1) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "bad port_num = %d\n", port_num);
		goto err_out;
	}

	return IB_LINK_LAYER_ETHERNET;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_port_immutable(struct ib_device *ibdev, u32 port_num,
			      struct ib_port_immutable *immutable)
{
	struct rxe_dev *rxe = to_rdev(ibdev);
	struct ib_port_attr attr = {};
	int err;

	if (port_num != 1) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "bad port_num = %d\n", port_num);
		goto err_out;
	}

	err = ib_query_port(ibdev, port_num, &attr);
	if (err)
		goto err_out;

	immutable->core_cap_flags = RDMA_CORE_PORT_IBA_ROCE_UDP_ENCAP;
	immutable->pkey_tbl_len = attr.pkey_tbl_len;
	immutable->gid_tbl_len = attr.gid_tbl_len;
	immutable->max_mad_size = IB_MGMT_MAD_SIZE;

	return 0;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

/* uc */
static int rxe_alloc_ucontext(struct ib_ucontext *ibuc, struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibuc->device);
	struct rxe_ucontext *uc = to_ruc(ibuc);
	struct rxe_alloc_ucontext_req req = {};
	int err;

	/*
	 * Older librxe userspace passes inlen=0 (no req) and gets default
	 * behaviour. Newer userspace may opt into CRIU-restore mode via
	 * RXE_ALLOC_UCTX_RESTORE_MODE, which latches uc->restore_mode so
	 * rxe_ucontext_is_restore_mode() reports true to the generic
	 * UVERBS_METHOD_RESTORE_<TYPE> dispatchers.
	 */
	if (udata && udata->inlen) {
		err = ib_copy_from_udata(&req, udata,
					 min_t(size_t, udata->inlen,
					       sizeof(req)));
		if (err)
			return err;
		if (req.flags & ~RXE_ALLOC_UCTX_RESTORE_MODE)
			return -EOPNOTSUPP;
		if (req.reserved)
			return -EINVAL;
		if (req.flags & RXE_ALLOC_UCTX_RESTORE_MODE)
			uc->restore_mode = true;
	}

	err = rxe_add_to_pool(&rxe->uc_pool, uc);
	if (err)
		rxe_err_dev(rxe, "unable to create uc\n");

	return err;
}

static bool rxe_ucontext_is_restore_mode(struct ib_ucontext *ibuc)
{
	return to_ruc(ibuc)->restore_mode;
}

static void rxe_dealloc_ucontext(struct ib_ucontext *ibuc)
{
	struct rxe_ucontext *uc = to_ruc(ibuc);
	int err;

	err = rxe_cleanup(uc);
	if (err)
		rxe_err_uc(uc, "cleanup failed, err = %d\n", err);
}

static void rxe_disassociate_ucontext(struct ib_ucontext *ibuc)
{
}

/* pd */
static int rxe_alloc_pd(struct ib_pd *ibpd, struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibpd->device);
	struct rxe_pd *pd = to_rpd(ibpd);
	int err;

	err = rxe_add_to_pool(&rxe->pd_pool, pd);
	if (err) {
		rxe_dbg_dev(rxe, "unable to alloc pd\n");
		goto err_out;
	}

	return 0;

err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_dealloc_pd(struct ib_pd *ibpd, struct ib_udata *udata)
{
	struct rxe_pd *pd = to_rpd(ibpd);
	int err;

	err = rxe_cleanup(pd);
	if (err)
		rxe_err_pd(pd, "cleanup failed, err = %d\n", err);

	return 0;
}

/*
 * CRIU-restore variant of rxe_alloc_pd. rxe has no hw-side id whose
 * value must be preserved across restore, so the @target_handle hint
 * is intentionally ignored here: the generic dispatcher has already
 * reserved the requested ufile handle via
 * rdma_alloc_begin_uobject_at_handle(); rxe's job is just to make the
 * pd hw-usable, which is the same work rxe_alloc_pd() does.
 */
static int rxe_restore_pd(struct ib_pd *ibpd, u32 target_handle,
			  struct ib_udata *udata)
{
	return rxe_alloc_pd(ibpd, udata);
}

/* ah */
static int rxe_create_ah(struct ib_ah *ibah,
			 struct rdma_ah_init_attr *init_attr,
			 struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibah->device);
	struct rxe_ah *ah = to_rah(ibah);
	struct rxe_create_ah_resp __user *uresp = NULL;
	int err, cleanup_err;

	if (udata) {
		/* test if new user provider */
		if (udata->outlen >= sizeof(*uresp))
			uresp = udata->outbuf;
		ah->is_user = true;
	} else {
		ah->is_user = false;
	}

	err = rxe_add_to_pool_ah(&rxe->ah_pool, ah,
			init_attr->flags & RDMA_CREATE_AH_SLEEPABLE);
	if (err) {
		rxe_dbg_dev(rxe, "unable to create ah\n");
		goto err_out;
	}

	/* create index > 0 */
	ah->ah_num = ah->elem.index;

	err = rxe_ah_chk_attr(ah, init_attr->ah_attr);
	if (err) {
		rxe_dbg_ah(ah, "bad attr\n");
		goto err_cleanup;
	}

	if (uresp) {
		/* only if new user provider */
		err = copy_to_user(&uresp->ah_num, &ah->ah_num,
					 sizeof(uresp->ah_num));
		if (err) {
			err = -EFAULT;
			rxe_dbg_ah(ah, "unable to copy to user\n");
			goto err_cleanup;
		}
	} else if (ah->is_user) {
		/* only if old user provider */
		ah->ah_num = 0;
	}

	rxe_init_av(init_attr->ah_attr, &ah->av);
	rxe_finalize(ah);

	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(ah);
	if (cleanup_err)
		rxe_err_ah(ah, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_ah(ah, "returned err = %d\n", err);
	return err;
}

static int rxe_modify_ah(struct ib_ah *ibah, struct rdma_ah_attr *attr)
{
	struct rxe_ah *ah = to_rah(ibah);
	int err;

	err = rxe_ah_chk_attr(ah, attr);
	if (err) {
		rxe_dbg_ah(ah, "bad attr\n");
		goto err_out;
	}

	rxe_init_av(attr, &ah->av);

	return 0;

err_out:
	rxe_err_ah(ah, "returned err = %d\n", err);
	return err;
}

static int rxe_query_ah(struct ib_ah *ibah, struct rdma_ah_attr *attr)
{
	struct rxe_ah *ah = to_rah(ibah);

	memset(attr, 0, sizeof(*attr));
	attr->type = ibah->type;
	rxe_av_to_attr(&ah->av, attr);

	return 0;
}

static int rxe_destroy_ah(struct ib_ah *ibah, u32 flags)
{
	struct rxe_ah *ah = to_rah(ibah);
	int err;

	err = rxe_cleanup_ah(ah, flags & RDMA_DESTROY_AH_SLEEPABLE);
	if (err)
		rxe_err_ah(ah, "cleanup failed, err = %d\n", err);

	return 0;
}

/* srq */
static int rxe_create_srq(struct ib_srq *ibsrq, struct ib_srq_init_attr *init,
			  struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibsrq->device);
	struct rxe_pd *pd = to_rpd(ibsrq->pd);
	struct rxe_srq *srq = to_rsrq(ibsrq);
	struct rxe_create_srq_resp __user *uresp = NULL;
	int err, cleanup_err;

	if (udata) {
		if (udata->outlen < sizeof(*uresp)) {
			err = -EINVAL;
			rxe_err_dev(rxe, "malformed udata\n");
			goto err_out;
		}
		uresp = udata->outbuf;
	}

	if (init->srq_type != IB_SRQT_BASIC) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "srq type = %d, not supported\n",
				init->srq_type);
		goto err_out;
	}

	err = rxe_srq_chk_init(rxe, init);
	if (err) {
		rxe_dbg_dev(rxe, "invalid init attributes\n");
		goto err_out;
	}

	err = rxe_add_to_pool(&rxe->srq_pool, srq);
	if (err) {
		rxe_dbg_dev(rxe, "unable to create srq, err = %d\n", err);
		goto err_out;
	}

	rxe_get(pd);
	srq->pd = pd;

	err = rxe_srq_from_init(rxe, srq, init, udata, uresp, 0);
	if (err) {
		rxe_dbg_srq(srq, "create srq failed, err = %d\n", err);
		goto err_cleanup;
	}

	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(srq);
	if (cleanup_err)
		rxe_err_srq(srq, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_modify_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr,
			  enum ib_srq_attr_mask mask,
			  struct ib_udata *udata)
{
	struct rxe_srq *srq = to_rsrq(ibsrq);
	struct rxe_dev *rxe = to_rdev(ibsrq->device);
	struct rxe_modify_srq_cmd cmd = {};
	int err;

	if (udata) {
		err = ib_copy_validate_udata_in(udata, cmd, mmap_info_addr);
		if (err)
			goto err_out;
	}

	err = rxe_srq_chk_attr(rxe, srq, attr, mask);
	if (err) {
		rxe_dbg_srq(srq, "bad init attributes\n");
		goto err_out;
	}

	err = rxe_srq_from_attr(rxe, srq, attr, mask, &cmd, udata);
	if (err) {
		rxe_dbg_srq(srq, "bad attr\n");
		goto err_out;
	}

	return 0;

err_out:
	rxe_err_srq(srq, "returned err = %d\n", err);
	return err;
}

static int rxe_query_srq(struct ib_srq *ibsrq, struct ib_srq_attr *attr)
{
	struct rxe_srq *srq = to_rsrq(ibsrq);
	int err;

	if (srq->error) {
		err = -EINVAL;
		rxe_dbg_srq(srq, "srq in error state\n");
		goto err_out;
	}

	attr->max_wr = srq->rq.queue->buf->index_mask;
	attr->max_sge = srq->rq.max_sge;
	attr->srq_limit = srq->limit;
	return 0;

err_out:
	rxe_err_srq(srq, "returned err = %d\n", err);
	return err;
}

static int rxe_post_srq_recv(struct ib_srq *ibsrq, const struct ib_recv_wr *wr,
			     const struct ib_recv_wr **bad_wr)
{
	int err = 0;
	struct rxe_srq *srq = to_rsrq(ibsrq);
	unsigned long flags;

	spin_lock_irqsave(&srq->rq.producer_lock, flags);

	while (wr) {
		err = post_one_recv(&srq->rq, wr);
		if (unlikely(err))
			break;
		wr = wr->next;
	}

	spin_unlock_irqrestore(&srq->rq.producer_lock, flags);

	if (err) {
		*bad_wr = wr;
		rxe_err_srq(srq, "returned err = %d\n", err);
	}

	return err;
}

static int rxe_destroy_srq(struct ib_srq *ibsrq, struct ib_udata *udata)
{
	struct rxe_srq *srq = to_rsrq(ibsrq);
	int err;

	err = rxe_cleanup(srq);
	if (err)
		rxe_err_srq(srq, "cleanup failed, err = %d\n", err);

	return 0;
}

/* qp */
static int rxe_create_qp(struct ib_qp *ibqp, struct ib_qp_init_attr *init,
			 struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibqp->device);
	struct rxe_pd *pd = to_rpd(ibqp->pd);
	struct rxe_qp *qp = to_rqp(ibqp);
	struct rxe_create_qp_resp __user *uresp = NULL;
	int err, cleanup_err;

	if (udata) {
		if (udata->inlen) {
			err = -EINVAL;
			rxe_dbg_dev(rxe, "malformed udata, err = %d\n", err);
			goto err_out;
		}

		if (udata->outlen < sizeof(*uresp)) {
			err = -EINVAL;
			rxe_dbg_dev(rxe, "malformed udata, err = %d\n", err);
			goto err_out;
		}

		qp->is_user = true;
		uresp = udata->outbuf;
	} else {
		qp->is_user = false;
	}

	if (init->create_flags) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "unsupported create_flags, err = %d\n", err);
		goto err_out;
	}

	err = rxe_qp_chk_init(rxe, init);
	if (err) {
		rxe_dbg_dev(rxe, "bad init attr, err = %d\n", err);
		goto err_out;
	}

	err = rxe_add_to_pool(&rxe->qp_pool, qp);
	if (err) {
		rxe_dbg_dev(rxe, "unable to create qp, err = %d\n", err);
		goto err_out;
	}

	err = rxe_qp_from_init(rxe, qp, pd, init, uresp, ibqp->pd, udata, 0, 0);
	if (err) {
		rxe_dbg_qp(qp, "create qp failed, err = %d\n", err);
		goto err_cleanup;
	}

	rxe_finalize(qp);
	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(qp);
	if (cleanup_err)
		rxe_err_qp(qp, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

/*
 * CRIU-restore variant of rxe_create_qp. The generic
 * UVERBS_METHOD_RESTORE_QP dispatcher has already gated on
 * ucontext_is_restore_mode(), reserved @target_handle in the ufile idr
 * via rdma_alloc_begin_uobject_at_handle(), validated qp_type against
 * the v0 set {RC,UC,UD}, validated qp_state against {RESET,INIT,RTR,RTS},
 * rejected any SRQ reference (no RESTORE_SRQ at v0), and pre-stamped the
 * ib_qp shell (device/pd/qp_type/send_cq/recv_cq/event handlers,
 * qp_num=0). It passes the hw-agnostic @cap, captured @qp_state, and
 * @create_flags; the rxe-private wire state rides in the UHW
 * (struct rxe_restore_qp_req).
 *
 * Unlike mlx5 -- whose QPC is preserved verbatim by LOAD_VHCA_STATE --
 * rxe has no firmware, so this handler reconstructs the entire QP from
 * scratch and stamps every wire-relevant byte from the UHW: it installs
 * the QP at the *source qpn* (rxe qpns are wire-visible, BTH DestQP, so
 * the peer's in-flight packets must keep addressing the same number --
 * the QP analogue of rxe_restore_mr's lkey/rkey identity contract),
 * binds the SQ/RQ ring mmaps at the source vm_pgoffs, then lands the QP
 * directly at its captured final state via rxe_qp_restore_wire_state
 * with no ib_modify_qp chain.
 *
 * A drained source ships the fixed rxe_restore_qp_req header alone and
 * takes the cursor-only fast path. A non-drained source appends its live
 * SQ/RQ ring subspans and responder-resources array in the UHW_IN tail
 * (located by the header's {sq,rq,res}_image_bytes); rxe_restore_qp_inflight
 * slices and applies them. The restored QP is installed datapath-frozen
 * so the replay does not fire until the orchestrator thaws the ucontext.
 */
static int rxe_restore_qp_inflight(struct rxe_qp *qp,
				   const struct rxe_restore_qp_req *req,
				   struct ib_udata *udata)
{
	const void *sq_image = NULL, *rq_image = NULL, *res_image = NULL;
	const void *resp_image = NULL;
	const size_t hdr = sizeof(*req);
	size_t tail, off;
	void *buf;
	int err;

	tail = (size_t)req->sq_image_bytes + req->rq_image_bytes +
	       req->res_image_bytes + req->resp_image_bytes;
	/* Caller only invokes this for a tail; a header-sized inlen is drained. */
	if (tail == 0 || udata->inlen != hdr + tail)
		return -EINVAL;

	buf = kvmalloc(udata->inlen, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	err = ib_copy_from_udata(buf, udata, udata->inlen);
	if (err)
		goto out;

	off = hdr;
	if (req->sq_image_bytes) {
		sq_image = buf + off;
		off += req->sq_image_bytes;
	}
	if (req->rq_image_bytes) {
		rq_image = buf + off;
		off += req->rq_image_bytes;
	}
	if (req->res_image_bytes) {
		res_image = buf + off;
		off += req->res_image_bytes;
	}
	if (req->resp_image_bytes)
		resp_image = buf + off;

	err = rxe_qp_restore_inflight(qp, req, sq_image, rq_image, res_image,
				      resp_image);
out:
	kvfree(buf);
	return err;
}

static int rxe_restore_qp(struct ib_qp *ibqp, u32 target_handle,
			  const struct ib_qp_cap *cap,
			  enum ib_qp_state qp_state, u32 create_flags,
			  struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibqp->device);
	struct rxe_pd *pd = to_rpd(ibqp->pd);
	struct rxe_qp *qp = to_rqp(ibqp);
	struct rxe_create_qp_resp __user *uresp = NULL;
	struct rxe_restore_qp_req req = {};
	struct ib_qp_init_attr init = {};
	int err, cleanup_err;
	size_t n;

	/* rxe has no create_flags support (matches rxe_create_qp). */
	if (create_flags) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "unsupported create_flags, err = %d\n", err);
		goto err_out;
	}

	/* Restore is always userspace-driven and must publish mminfo. */
	if (!udata) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "restore qp requires udata, err = %d\n", err);
		goto err_out;
	}
	if (udata->outlen < sizeof(*uresp)) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "malformed udata outbuf, err = %d\n", err);
		goto err_out;
	}
	uresp = udata->outbuf;
	qp->is_user = true;

	/*
	 * UHW_IN carries the full rxe wire state (struct rxe_restore_qp_req).
	 * Same inline-attr-threshold discipline as rxe_restore_cq: the
	 * struct is sized strictly larger than __u64 so the dispatcher
	 * takes the copy_from_user pointer path; reject anything in the
	 * inline range to surface a malformed caller loudly.
	 */
	if (udata->inlen <= sizeof(__u64)) {
		err = -EINVAL;
		rxe_dbg_dev(rxe,
			    "restore qp req inbuf must exceed inline-attr threshold (got %zu, need > %zu)\n",
			    udata->inlen, sizeof(__u64));
		goto err_out;
	}
	n = min_t(size_t, udata->inlen, sizeof(req));
	err = ib_copy_from_udata(&req, udata, n);
	if (err) {
		rxe_dbg_dev(rxe, "bad restore qp req, err = %d\n", err);
		goto err_out;
	}
	if (req.reserved || req.reserved2) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "restore qp req reserved must be 0\n");
		goto err_out;
	}
	if (req.qpn == 0) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "restore qp req qpn must be non-zero\n");
		goto err_out;
	}
	/* A QP on an SRQ has no receive queue for these to describe. */
	if (ibqp->srq && (req.rq_vm_pgoff || req.rq_producer ||
			  req.rq_consumer || req.rq_image_bytes)) {
		err = -EINVAL;
		rxe_dbg_dev(rxe, "restore qp on an srq names a receive queue\n");
		goto err_out;
	}
	/*
	 * The packets that continue a message expect the receive and
	 * cursors its start set up, so only the image may supply them.
	 */
	if (!rxe_resp_mid_message(req.resp_opcode) != !req.resp_image_bytes) {
		err = -EINVAL;
		rxe_dbg_dev(rxe,
			    "restore qp responder opcode %d with %u image bytes\n",
			    req.resp_opcode, req.resp_image_bytes);
		goto err_out;
	}

	/*
	 * Build init attrs from the generic method args + the dispatcher's
	 * pre-stamped object refs. The PSN/AV/etc. captured state is applied
	 * later by rxe_qp_restore_wire_state; init only needs the create-time
	 * shape (type, cqs, cap, sig policy, port).
	 */
	init.qp_type		 = ibqp->qp_type;
	init.send_cq		 = ibqp->send_cq;
	init.recv_cq		 = ibqp->recv_cq;
	init.srq		 = ibqp->srq;
	init.sq_sig_type	 = req.sq_sig_all ? IB_SIGNAL_ALL_WR :
						    IB_SIGNAL_REQ_WR;
	init.port_num		 = req.port_num ? req.port_num : 1;
	init.cap.max_send_wr	 = cap->max_send_wr;
	init.cap.max_recv_wr	 = cap->max_recv_wr;
	init.cap.max_send_sge	 = cap->max_send_sge;
	init.cap.max_recv_sge	 = cap->max_recv_sge;
	init.cap.max_inline_data = cap->max_inline_data;

	err = rxe_qp_chk_init(rxe, &init);
	if (err) {
		rxe_dbg_dev(rxe, "bad init attr, err = %d\n", err);
		goto err_out;
	}

	/*
	 * Install at the source qpn. __rxe_add_to_pool_at_index range-checks
	 * the qpn against the pool limits (-EINVAL) and returns -EBUSY if the
	 * slot is occupied -- the per-verb collision shape CRIU expects.
	 */
	err = rxe_add_to_pool_at_index(&rxe->qp_pool, qp, req.qpn);
	if (err) {
		rxe_dbg_dev(rxe,
			    "restore qp: pool install at qpn 0x%x failed, err = %d\n",
			    req.qpn, err);
		goto err_out;
	}

	err = rxe_qp_from_init(rxe, qp, pd, &init, uresp, ibqp->pd, udata,
			       req.sq_vm_pgoff, req.rq_vm_pgoff);
	if (err) {
		rxe_dbg_qp(qp, "restore qp init failed, err = %d\n", err);
		goto err_cleanup;
	}

	err = rxe_qp_restore_wire_state(qp, &req, qp_state);
	if (err) {
		rxe_dbg_qp(qp, "restore qp wire state failed, err = %d\n", err);
		goto err_cleanup;
	}

	/*
	 * A UHW tail beyond the fixed header carries the source's in-flight
	 * SQ/RQ ring images + responder resources; apply them over the rings
	 * rxe_qp_from_init just built. Drained restores skip this.
	 */
	if (udata->inlen > sizeof(req)) {
		err = rxe_restore_qp_inflight(qp, &req, udata);
		if (err) {
			rxe_dbg_qp(qp, "restore qp inflight failed, err = %d\n",
				   err);
			goto err_cleanup;
		}
	}

	/*
	 * Install the QP datapath-frozen, before rxe_finalize() makes it
	 * reachable to rxe_rcv(). Neither the requester nor the responder
	 * runs until the orchestrator thaws the whole ucontext with
	 * FREEZE_CONTEXT(freeze=0) once the restore tree is consistent.
	 *
	 * Do NOT kick send_task here to replay a restored in-flight window:
	 * at this point the rest of the tree is still being rebuilt -- peer
	 * QPs may not exist yet and SGE-referenced MR pages are not populated
	 * until CRIU's post-VMA phase -- so transmitting now would fire at a
	 * nonexistent peer (retry burst) or put stale bytes on the wire. The
	 * replay is driven from rxe_qp_resume() at thaw instead.
	 */
	rxe_qp_pause(qp);

	rxe_finalize(qp);
	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(qp);
	if (cleanup_err)
		rxe_err_qp(qp, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

static int rxe_modify_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
			 int mask, struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibqp->device);
	struct rxe_qp *qp = to_rqp(ibqp);
	int err;

	if (mask & ~IB_QP_ATTR_STANDARD_BITS) {
		err = -EOPNOTSUPP;
		rxe_dbg_qp(qp, "unsupported mask = 0x%x, err = %d\n",
			   mask, err);
		goto err_out;
	}

	err = rxe_qp_chk_attr(rxe, qp, attr, mask);
	if (err) {
		rxe_dbg_qp(qp, "bad mask/attr, err = %d\n", err);
		goto err_out;
	}

	err = rxe_qp_from_attr(qp, attr, mask, udata);
	if (err) {
		rxe_dbg_qp(qp, "modify qp failed, err = %d\n", err);
		goto err_out;
	}

	if ((mask & IB_QP_AV) && (attr->ah_attr.ah_flags & IB_AH_GRH))
		qp->src_port = rdma_get_udp_sport(attr->ah_attr.grh.flow_label,
						  qp->ibqp.qp_num,
						  qp->attr.dest_qp_num);

	return 0;

err_out:
	rxe_err_qp(qp, "returned err = %d\n", err);
	return err;
}

static int rxe_query_qp(struct ib_qp *ibqp, struct ib_qp_attr *attr,
			int mask, struct ib_qp_init_attr *init)
{
	struct rxe_qp *qp = to_rqp(ibqp);

	rxe_qp_to_init(qp, init);
	rxe_qp_to_attr(qp, attr, mask);

	return 0;
}

static int rxe_destroy_qp(struct ib_qp *ibqp, struct ib_udata *udata)
{
	struct rxe_qp *qp = to_rqp(ibqp);
	int err;

	err = rxe_qp_chk_destroy(qp);
	if (err) {
		rxe_dbg_qp(qp, "unable to destroy qp, err = %d\n", err);
		goto err_out;
	}

	err = rxe_cleanup(qp);
	if (err)
		rxe_err_qp(qp, "cleanup failed, err = %d\n", err);

	return 0;

err_out:
	rxe_err_qp(qp, "returned err = %d\n", err);
	return err;
}

/* send wr */

/* sanity check incoming send work request */
static int validate_send_wr(struct rxe_qp *qp, const struct ib_send_wr *ibwr,
			    unsigned int *maskp, unsigned int *lengthp)
{
	int num_sge = ibwr->num_sge;
	struct rxe_sq *sq = &qp->sq;
	unsigned int mask = 0;
	unsigned long length = 0;
	int err = -EINVAL;
	int i;

	do {
		mask = wr_opcode_mask(ibwr->opcode, qp);
		if (!mask) {
			rxe_err_qp(qp, "bad wr opcode for qp type\n");
			break;
		}

		if (num_sge > sq->max_sge) {
			rxe_err_qp(qp, "num_sge > max_sge\n");
			break;
		}

		length = 0;
		for (i = 0; i < ibwr->num_sge; i++)
			length += ibwr->sg_list[i].length;

		if (length > RXE_PORT_MAX_MSG_SZ) {
			rxe_err_qp(qp, "message length too long\n");
			break;
		}

		if (mask & WR_ATOMIC_MASK) {
			if (length != 8) {
				rxe_err_qp(qp, "atomic length != 8\n");
				break;
			}
			if (atomic_wr(ibwr)->remote_addr & 0x7) {
				rxe_err_qp(qp, "misaligned atomic address\n");
				break;
			}
		}
		if (ibwr->send_flags & IB_SEND_INLINE) {
			if (!(mask & WR_INLINE_MASK)) {
				rxe_err_qp(qp, "opcode doesn't support inline data\n");
				break;
			}
			if (length > sq->max_inline) {
				rxe_err_qp(qp, "inline length too big\n");
				break;
			}
		}

		err = 0;
	} while (0);

	*maskp = mask;
	*lengthp = (int)length;

	return err;
}

static int init_send_wr(struct rxe_qp *qp, struct rxe_send_wr *wr,
			 const struct ib_send_wr *ibwr)
{
	wr->wr_id = ibwr->wr_id;
	wr->opcode = ibwr->opcode;
	wr->send_flags = ibwr->send_flags;

	if (qp_type(qp) == IB_QPT_UD ||
	    qp_type(qp) == IB_QPT_GSI) {
		struct ib_ah *ibah = ud_wr(ibwr)->ah;

		wr->wr.ud.remote_qpn = ud_wr(ibwr)->remote_qpn;
		wr->wr.ud.remote_qkey = ud_wr(ibwr)->remote_qkey;
		wr->wr.ud.ah_num = to_rah(ibah)->ah_num;
		if (qp_type(qp) == IB_QPT_GSI)
			wr->wr.ud.pkey_index = ud_wr(ibwr)->pkey_index;

		switch (wr->opcode) {
		case IB_WR_SEND_WITH_IMM:
			wr->ex.imm_data = ibwr->ex.imm_data;
			break;
		case IB_WR_SEND:
			break;
		default:
			rxe_err_qp(qp, "bad wr opcode %d for UD/GSI QP\n",
					wr->opcode);
			return -EINVAL;
		}
	} else {
		switch (wr->opcode) {
		case IB_WR_RDMA_WRITE_WITH_IMM:
			wr->ex.imm_data = ibwr->ex.imm_data;
			fallthrough;
		case IB_WR_RDMA_READ:
		case IB_WR_RDMA_WRITE:
			wr->wr.rdma.remote_addr = rdma_wr(ibwr)->remote_addr;
			wr->wr.rdma.rkey	= rdma_wr(ibwr)->rkey;
			break;
		case IB_WR_SEND_WITH_IMM:
			wr->ex.imm_data = ibwr->ex.imm_data;
			break;
		case IB_WR_SEND_WITH_INV:
			wr->ex.invalidate_rkey = ibwr->ex.invalidate_rkey;
			break;
		case IB_WR_RDMA_READ_WITH_INV:
			wr->ex.invalidate_rkey = ibwr->ex.invalidate_rkey;
			wr->wr.rdma.remote_addr = rdma_wr(ibwr)->remote_addr;
			wr->wr.rdma.rkey	= rdma_wr(ibwr)->rkey;
			break;
		case IB_WR_ATOMIC_CMP_AND_SWP:
		case IB_WR_ATOMIC_FETCH_AND_ADD:
			wr->wr.atomic.remote_addr =
				atomic_wr(ibwr)->remote_addr;
			wr->wr.atomic.compare_add =
				atomic_wr(ibwr)->compare_add;
			wr->wr.atomic.swap = atomic_wr(ibwr)->swap;
			wr->wr.atomic.rkey = atomic_wr(ibwr)->rkey;
			break;
		case IB_WR_LOCAL_INV:
			wr->ex.invalidate_rkey = ibwr->ex.invalidate_rkey;
			break;
		case IB_WR_REG_MR:
			wr->wr.reg.mr = reg_wr(ibwr)->mr;
			wr->wr.reg.key = reg_wr(ibwr)->key;
			wr->wr.reg.access = reg_wr(ibwr)->access;
			break;
		case IB_WR_SEND:
		case IB_WR_BIND_MW:
		case IB_WR_FLUSH:
		case IB_WR_ATOMIC_WRITE:
			break;
		default:
			rxe_err_qp(qp, "unsupported wr opcode %d\n",
					wr->opcode);
			return -EINVAL;
		}
	}

	return 0;
}

static void copy_inline_data_to_wqe(struct rxe_send_wqe *wqe,
				    const struct ib_send_wr *ibwr)
{
	struct ib_sge *sge = ibwr->sg_list;
	u8 *p = wqe->dma.inline_data;
	int i;

	for (i = 0; i < ibwr->num_sge; i++, sge++) {
		memcpy(p, ib_virt_dma_to_ptr(sge->addr), sge->length);
		p += sge->length;
	}
}

static int init_send_wqe(struct rxe_qp *qp, const struct ib_send_wr *ibwr,
			 unsigned int mask, unsigned int length,
			 struct rxe_send_wqe *wqe)
{
	int num_sge = ibwr->num_sge;
	int err;

	err = init_send_wr(qp, &wqe->wr, ibwr);
	if (err)
		return err;

	/* local operation */
	if (unlikely(mask & WR_LOCAL_OP_MASK)) {
		wqe->mask = mask;
		wqe->state = wqe_state_posted;
		return 0;
	}

	if (unlikely(ibwr->send_flags & IB_SEND_INLINE))
		copy_inline_data_to_wqe(wqe, ibwr);
	else
		memcpy(wqe->dma.sge, ibwr->sg_list,
		       num_sge * sizeof(struct ib_sge));

	wqe->iova = mask & WR_ATOMIC_MASK ? atomic_wr(ibwr)->remote_addr :
		mask & WR_READ_OR_WRITE_MASK ? rdma_wr(ibwr)->remote_addr : 0;
	wqe->mask		= mask;
	wqe->dma.length		= length;
	wqe->dma.resid		= length;
	wqe->dma.num_sge	= num_sge;
	wqe->dma.cur_sge	= 0;
	wqe->dma.sge_offset	= 0;
	wqe->state		= wqe_state_posted;
	wqe->ssn		= atomic_add_return(1, &qp->ssn);

	return 0;
}

static int post_one_send(struct rxe_qp *qp, const struct ib_send_wr *ibwr)
{
	int err;
	struct rxe_sq *sq = &qp->sq;
	struct rxe_send_wqe *send_wqe;
	unsigned int mask;
	unsigned int length;
	int full;

	err = validate_send_wr(qp, ibwr, &mask, &length);
	if (err)
		return err;

	full = queue_full(sq->queue, QUEUE_TYPE_FROM_ULP);
	if (unlikely(full)) {
		rxe_err_qp(qp, "send queue full\n");
		return -ENOMEM;
	}

	send_wqe = queue_producer_addr(sq->queue, QUEUE_TYPE_FROM_ULP);
	err = init_send_wqe(qp, ibwr, mask, length, send_wqe);
	if (!err)
		queue_advance_producer(sq->queue, QUEUE_TYPE_FROM_ULP);

	return err;
}

static int rxe_post_send_kernel(struct rxe_qp *qp,
				const struct ib_send_wr *ibwr,
				const struct ib_send_wr **bad_wr)
{
	int err = 0;
	unsigned long flags;
	int good = 0;

	spin_lock_irqsave(&qp->sq.sq_lock, flags);
	while (ibwr) {
		err = post_one_send(qp, ibwr);
		if (err) {
			*bad_wr = ibwr;
			break;
		} else {
			good++;
		}
		ibwr = ibwr->next;
	}
	spin_unlock_irqrestore(&qp->sq.sq_lock, flags);

	/* kickoff processing of any posted wqes */
	if (good)
		rxe_sched_task(&qp->send_task);

	return err;
}

static int rxe_post_send(struct ib_qp *ibqp, const struct ib_send_wr *wr,
			 const struct ib_send_wr **bad_wr)
{
	struct rxe_qp *qp = to_rqp(ibqp);
	int err;
	unsigned long flags;

	spin_lock_irqsave(&qp->state_lock, flags);
	/* caller has already called destroy_qp */
	if (WARN_ON_ONCE(!qp->valid)) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		rxe_err_qp(qp, "qp has been destroyed\n");
		return -EINVAL;
	}

	if (unlikely(qp_state(qp) < IB_QPS_RTS)) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		*bad_wr = wr;
		rxe_err_qp(qp, "qp not ready to send\n");
		return -EINVAL;
	}
	spin_unlock_irqrestore(&qp->state_lock, flags);

	if (qp->is_user) {
		/* Utilize process context to do protocol processing */
		rxe_sched_task(&qp->send_task);
	} else {
		err = rxe_post_send_kernel(qp, wr, bad_wr);
		if (err)
			return err;
	}

	return 0;
}

/* recv wr */
static int post_one_recv(struct rxe_rq *rq, const struct ib_recv_wr *ibwr)
{
	int i;
	unsigned long length;
	struct rxe_recv_wqe *recv_wqe;
	int num_sge = ibwr->num_sge;
	int full;
	int err;

	full = queue_full(rq->queue, QUEUE_TYPE_FROM_ULP);
	if (unlikely(full)) {
		err = -ENOMEM;
		rxe_dbg("queue full\n");
		goto err_out;
	}

	if (unlikely(num_sge > rq->max_sge)) {
		err = -EINVAL;
		rxe_dbg("bad num_sge > max_sge\n");
		goto err_out;
	}

	length = 0;
	for (i = 0; i < num_sge; i++)
		length += ibwr->sg_list[i].length;

	if (length > RXE_PORT_MAX_MSG_SZ) {
		err = -EINVAL;
		rxe_dbg("message length too long\n");
		goto err_out;
	}

	recv_wqe = queue_producer_addr(rq->queue, QUEUE_TYPE_FROM_ULP);

	recv_wqe->wr_id = ibwr->wr_id;
	recv_wqe->dma.length = length;
	recv_wqe->dma.resid = length;
	recv_wqe->dma.num_sge = num_sge;
	recv_wqe->dma.cur_sge = 0;
	recv_wqe->dma.sge_offset = 0;
	memcpy(recv_wqe->dma.sge, ibwr->sg_list,
	       num_sge * sizeof(struct ib_sge));

	queue_advance_producer(rq->queue, QUEUE_TYPE_FROM_ULP);

	return 0;

err_out:
	rxe_dbg("returned err = %d\n", err);
	return err;
}

static int rxe_post_recv(struct ib_qp *ibqp, const struct ib_recv_wr *wr,
			 const struct ib_recv_wr **bad_wr)
{
	int err = 0;
	struct rxe_qp *qp = to_rqp(ibqp);
	struct rxe_rq *rq = &qp->rq;
	unsigned long flags;

	spin_lock_irqsave(&qp->state_lock, flags);
	/* caller has already called destroy_qp */
	if (WARN_ON_ONCE(!qp->valid)) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		rxe_err_qp(qp, "qp has been destroyed\n");
		return -EINVAL;
	}

	/* see C10-97.2.1 */
	if (unlikely((qp_state(qp) < IB_QPS_INIT))) {
		spin_unlock_irqrestore(&qp->state_lock, flags);
		*bad_wr = wr;
		rxe_dbg_qp(qp, "qp not ready to post recv\n");
		return -EINVAL;
	}
	spin_unlock_irqrestore(&qp->state_lock, flags);

	if (unlikely(qp->srq)) {
		*bad_wr = wr;
		rxe_dbg_qp(qp, "qp has srq, use post_srq_recv instead\n");
		return -EINVAL;
	}

	spin_lock_irqsave(&rq->producer_lock, flags);

	while (wr) {
		err = post_one_recv(rq, wr);
		if (unlikely(err)) {
			*bad_wr = wr;
			break;
		}
		wr = wr->next;
	}

	spin_unlock_irqrestore(&rq->producer_lock, flags);

	spin_lock_irqsave(&qp->state_lock, flags);
	if (qp_state(qp) == IB_QPS_ERR)
		rxe_sched_task(&qp->recv_task);
	spin_unlock_irqrestore(&qp->state_lock, flags);

	return err;
}

/* cq */
static int rxe_create_cq(struct ib_cq *ibcq, const struct ib_cq_init_attr *attr,
			 struct uverbs_attr_bundle *attrs)
{
	struct ib_udata *udata = &attrs->driver_udata;
	struct ib_device *dev = ibcq->device;
	struct rxe_dev *rxe = to_rdev(dev);
	struct rxe_cq *cq = to_rcq(ibcq);
	struct rxe_create_cq_resp __user *uresp = NULL;
	int err, cleanup_err;

	if (udata) {
		if (udata->outlen < sizeof(*uresp)) {
			err = -EINVAL;
			rxe_dbg_dev(rxe, "malformed udata, err = %d\n", err);
			goto err_out;
		}
		uresp = udata->outbuf;
	}

	if (attr->flags) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "bad attr->flags, err = %d\n", err);
		goto err_out;
	}

	if (attr->cqe > rxe->attr.max_cqe)
		return -EINVAL;

	err = rxe_add_to_pool(&rxe->cq_pool, cq);
	if (err) {
		rxe_dbg_dev(rxe, "unable to create cq, err = %d\n", err);
		goto err_out;
	}

	err = rxe_cq_from_init(rxe, cq, attr->cqe, attr->comp_vector, udata,
			       uresp, 0);
	if (err) {
		rxe_dbg_cq(cq, "create cq failed, err = %d\n", err);
		goto err_cleanup;
	}

	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(cq);
	if (cleanup_err)
		rxe_err_cq(cq, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

/*
 * CRIU-restore variant of rxe_create_cq. The generic
 * UVERBS_METHOD_RESTORE_CQ dispatcher has already gated on
 * ucontext_is_restore_mode(), reserved @target_handle in the ufile
 * idr via rdma_alloc_begin_uobject_at_handle(), and rejected any
 * comp_channel reference (v0 has no RESTORE_COMP_CHANNEL).
 *
 * rxe has no wire-spec cqn whose value must be preserved across
 * restore: a CQ is purely a poll target on this device, with no
 * RDMA-protocol identity (cf. rxe MRs, whose lkey/rkey ARE wire
 * visible -- see rxe_restore_mr's index-honouring contract). The
 * rxe_pool elem index is internal restrack metadata only, so we
 * deliberately ignore @target_handle here for hw-id purposes and
 * behave identically to rxe_create_cq: cyclic pool slot allocation
 * + queue init.
 *
 * @udata->outbuf carries struct rxe_create_cq_resp for mminfo
 * publication (same as rxe_create_cq). @udata->inbuf optionally
 * carries struct rxe_restore_cq_req: when present and req.vm_pgoff
 * is non-zero, rxe binds the new CQ's mmap region at that exact
 * source-side vm_pgoff so userspace (CRIU's pie restorer) can
 * mmap() the dumped-VMA-pgoff against this restored CQ. This is
 * the kernel half of the "honor source identity or fail" contract
 * (mirrors RESTORE_PD's pdn handling); rxe rejects -EEXIST if a
 * sibling pending mmap has already claimed the offset. When the
 * UHW_IN attr is absent, we fall back to the monotonic counter --
 * legal for CRIU plugins that don't (yet) plumb pgoff replay, and
 * for unit-test probes that round-trip through the kernel without
 * a userspace mmap step.
 *
 * @attr carries the legacy ib_cq_init_attr triple; rxe rejects
 * non-zero attr->flags (no rxe-side support for IB_UVERBS_CQ_FLAGS_*)
 * the same as rxe_create_cq.
 */
/*
 * CRIU in-flight CQ restore: scatter the captured in-flight CQE image (the
 * [consumer, producer) subspan QUERY_CQ emitted, in logical order) back
 * into the freshly-created ring, landing each entry at its source slot so
 * the resumed client's cached consumer index still points at the right
 * CQEs. A CQ has a single ring so there is one image. The image geometry
 * must match what rxe_cq_from_init just built (validated by
 * queue_inflight_restore against the cursors); a mismatch is rejected
 * rather than silently corrupting the ring. The caller seeds the cursors
 * (rxe_cq_seed_ring) once this returns -- the producer/consumer live in the
 * ring header, disjoint from buf->data, so order does not matter.
 */
static int rxe_restore_cq_inflight(struct rxe_cq *cq,
				   const struct rxe_restore_cq_req *req,
				   struct ib_udata *udata)
{
	const size_t hdr = sizeof(*req);
	void *buf;
	int err;

	if (udata->inlen != hdr + req->cqe_image_bytes)
		return -EINVAL;

	buf = kvmalloc(udata->inlen, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	err = ib_copy_from_udata(buf, udata, udata->inlen);
	if (err)
		goto out;

	err = queue_inflight_restore(cq->queue, req->producer, req->consumer,
				     buf + hdr, req->cqe_image_bytes);
out:
	kvfree(buf);
	return err;
}

static int rxe_restore_cq(struct ib_cq *ibcq, u32 target_handle,
			  const struct ib_cq_init_attr *attr,
			  struct ib_udata *udata)
{
	struct ib_device *dev = ibcq->device;
	struct rxe_dev *rxe = to_rdev(dev);
	struct rxe_cq *cq = to_rcq(ibcq);
	struct rxe_create_cq_resp __user *uresp = NULL;
	struct rxe_restore_cq_req req = {};
	u64 forced_vm_pgoff = 0;
	int err, cleanup_err;

	if (udata) {
		if (udata->outlen < sizeof(*uresp)) {
			err = -EINVAL;
			rxe_dbg_dev(rxe, "malformed udata outbuf, err = %d\n", err);
			goto err_out;
		}
		uresp = udata->outbuf;

		/*
		 * UHW_IN is optional.
		 *   inlen == 0      -- legacy / pgoff-agnostic restore;
		 *                      forced_vm_pgoff stays 0.
		 *   inlen >= 8B+1   -- userspace shipped a real
		 *                      rxe_restore_cq_req (the struct is
		 *                      sized strictly larger than __u64
		 *                      to escape the inline-attr trap;
		 *                      see the size note in
		 *                      include/uapi/rdma/rdma_user_rxe.h).
		 *                      Copy the prefix we understand
		 *                      (sizeof(req) here, capped to
		 *                      what userspace shipped) and
		 *                      validate forward-compat reserved
		 *                      bits are zero. Tolerate trailing
		 *                      bytes silently for ABI evolution.
		 *   0 < inlen <= 8B -- malformed: would land in the
		 *                      inline-attr path and the kernel
		 *                      would read attr->data verbatim
		 *                      as the payload (almost certainly
		 *                      a userspace pointer, never the
		 *                      pgoff the caller meant). Reject
		 *                      to surface the bug loudly.
		 */
		if (udata->inlen > sizeof(__u64)) {
			size_t n = min_t(size_t, udata->inlen, sizeof(req));

			err = ib_copy_from_udata(&req, udata, n);
			if (err) {
				rxe_dbg_dev(rxe,
					    "bad restore cq req, err = %d\n",
					    err);
				goto err_out;
			}
			if (req.reserved) {
				err = -EINVAL;
				rxe_dbg_dev(rxe,
					    "restore cq req reserved must be 0\n");
				goto err_out;
			}
			forced_vm_pgoff = req.vm_pgoff;
		} else if (udata->inlen != 0) {
			err = -EINVAL;
			rxe_dbg_dev(rxe,
				    "restore cq req inbuf must exceed inline-attr threshold (got %zu, need > %zu)\n",
				    udata->inlen, sizeof(__u64));
			goto err_out;
		}
	}

	if (attr->flags) {
		err = -EOPNOTSUPP;
		rxe_dbg_dev(rxe, "bad attr->flags, err = %d\n", err);
		goto err_out;
	}

	if (attr->cqe > rxe->attr.max_cqe)
		return -EINVAL;

	err = rxe_add_to_pool(&rxe->cq_pool, cq);
	if (err) {
		rxe_dbg_dev(rxe, "unable to restore cq, err = %d\n", err);
		goto err_out;
	}

	err = rxe_cq_from_init(rxe, cq, attr->cqe, attr->comp_vector, udata,
			       uresp, forced_vm_pgoff);
	if (err) {
		rxe_dbg_cq(cq, "restore cq failed, err = %d\n", err);
		goto err_cleanup;
	}

	/*
	 * CRIU: round-trip the in-flight CQE ring. The CQ ring is a shared cdev
	 * VMA that CRIU does not snapshot (it is remapped, not written back),
	 * so unreaped CQEs and the cursors are shipped through
	 * QUERY_CQ/RESTORE_CQ instead (mirrors the QP SQ/RQ image path). The
	 * cursors are validated and seeded unconditionally (cheap, and correct
	 * for a wrapped-but-empty ring); the ring image, when present
	 * (cqe_image_bytes > 0 and an UHW_IN tail), is blitted first. The user
	 * CQ ring is QUEUE_TYPE_TO_CLIENT so the seed goes through
	 * rxe_cq_seed_ring (kernel-owned producer), NOT queue_seed_from_client
	 * -- see the helper for why reuse would clobber slot 0.
	 */
	if (req.producer > cq->queue->index_mask ||
	    req.consumer > cq->queue->index_mask) {
		err = -EINVAL;
		rxe_dbg_cq(cq, "restore cq: cursor out of range (prod=%u cons=%u mask=%u)\n",
			   req.producer, req.consumer, cq->queue->index_mask);
		goto err_cleanup;
	}

	if (req.cqe_image_bytes) {
		err = rxe_restore_cq_inflight(cq, &req, udata);
		if (err) {
			rxe_dbg_cq(cq, "restore cq image failed, err = %d\n", err);
			goto err_cleanup;
		}
	}

	rxe_cq_seed_ring(cq->queue, req.producer, req.consumer);

	/*
	 * Cold-path, dynamic-debug gated: log the geometry, whether a source
	 * pgoff was plumbed (0 => the mmap cannot alias the source page) and
	 * the seeded cursors (read in the ring's own TO_CLIENT direction).
	 */
	rxe_dbg_cq(cq,
		   "restore cq: cqe=%d forced_vm_pgoff=0x%llx image_bytes=%u q(prod=%u cons=%u)\n",
		   attr->cqe, (unsigned long long)forced_vm_pgoff,
		   req.cqe_image_bytes,
		   queue_get_producer(cq->queue, cq->queue->type),
		   queue_get_consumer(cq->queue, cq->queue->type));

	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(cq);
	if (cleanup_err)
		rxe_err_cq(cq, "cleanup failed, err = %d\n", cleanup_err);
err_out:
	rxe_err_dev(rxe, "returned err = %d\n", err);
	return err;
}

/*
 * CRIU restore of a basic user SRQ. The UHW is the struct
 * rxe_restore_srq_req that RXE_IB_METHOD_QUERY_SRQ emitted, followed by its
 * wqe_image_bytes of WQE image. CRIU remaps the SRQ ring rather than
 * writing it back, so build the ring again at the source's mmap offset,
 * write the receives still posted back to their slots and seed the
 * cursors. The limit is core's, the source's srq->limit at dump. The SRQ
 * number is a new pool index, which only XRC would expose.
 */
static int rxe_restore_srq(struct ib_srq *ibsrq, u32 target_handle,
			   struct ib_srq_init_attr *init,
			   struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibsrq->device);
	struct rxe_pd *pd = to_rpd(ibsrq->pd);
	struct rxe_srq *srq = to_rsrq(ibsrq);
	struct rxe_restore_srq_req req = {};
	const size_t hdr = sizeof(req);
	void *buf = NULL;
	int err, cleanup_err;

	if (init->srq_type != IB_SRQT_BASIC)
		return -EOPNOTSUPP;
	if (udata->outlen < sizeof(struct rxe_create_srq_resp) ||
	    udata->inlen < hdr)
		return -EINVAL;
	err = ib_copy_from_udata(&req, udata, hdr);
	if (err)
		return err;
	if (udata->inlen != hdr + req.wqe_image_bytes)
		return -EINVAL;
	if (req.max_wr != init->attr.max_wr ||
	    req.max_sge != init->attr.max_sge ||
	    req.limit != init->attr.srq_limit)
		return -EINVAL;

	err = rxe_srq_chk_init(rxe, init);
	if (err)
		return err;

	if (req.wqe_image_bytes) {
		buf = kvmalloc(udata->inlen, GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
		err = ib_copy_from_udata(buf, udata, udata->inlen);
		if (err)
			goto err_free;
	}

	(void)target_handle;

	err = rxe_add_to_pool(&rxe->srq_pool, srq);
	if (err)
		goto err_free;
	rxe_get(pd);
	srq->pd = pd;

	err = rxe_srq_from_init(rxe, srq, init, udata, udata->outbuf,
				req.vm_pgoff);
	if (err)
		goto err_cleanup;

	/* rxe_queue_init() rounds up; a source ring always comes back whole. */
	if (init->attr.max_wr != req.max_wr ||
	    req.producer > srq->rq.queue->index_mask ||
	    req.consumer > srq->rq.queue->index_mask) {
		err = -EINVAL;
		goto err_cleanup;
	}
	if (buf) {
		err = queue_inflight_restore(srq->rq.queue, req.producer,
					     req.consumer, buf + hdr,
					     req.wqe_image_bytes);
		if (err)
			goto err_cleanup;
	} else if (req.producer != req.consumer) {
		err = -EINVAL;
		goto err_cleanup;
	}
	queue_seed_from_client(srq->rq.queue, req.producer, req.consumer);
	kvfree(buf);

	rxe_dbg_srq(srq,
		    "restored: max_wr %u max_sge %u limit %u pgoff 0x%llx prod %u cons %u\n",
		    req.max_wr, req.max_sge, req.limit,
		    (unsigned long long)req.vm_pgoff, req.producer,
		    req.consumer);
	return 0;

err_cleanup:
	cleanup_err = rxe_cleanup(srq);
	if (cleanup_err)
		rxe_err_srq(srq, "cleanup failed, err = %d\n", cleanup_err);
err_free:
	kvfree(buf);
	return err;
}

static int rxe_resize_cq(struct ib_cq *ibcq, unsigned int cqe,
			 struct ib_udata *udata)
{
	struct rxe_cq *cq = to_rcq(ibcq);
	struct rxe_dev *rxe = to_rdev(ibcq->device);
	struct rxe_resize_cq_resp __user *uresp = NULL;
	int err;

	if (udata) {
		if (udata->outlen < sizeof(*uresp)) {
			err = -EINVAL;
			rxe_dbg_cq(cq, "malformed udata\n");
			goto err_out;
		}
		uresp = udata->outbuf;
	}

	if (cqe > rxe->attr.max_cqe ||
	    cqe < queue_count(cq->queue, QUEUE_TYPE_TO_CLIENT))
		return -EINVAL;

	err = rxe_cq_resize_queue(cq, cqe, uresp, udata);
	if (err) {
		rxe_dbg_cq(cq, "resize cq failed, err = %d\n", err);
		goto err_out;
	}

	return 0;

err_out:
	rxe_err_cq(cq, "returned err = %d\n", err);
	return err;
}

static int rxe_poll_cq(struct ib_cq *ibcq, int num_entries, struct ib_wc *wc)
{
	int i;
	struct rxe_cq *cq = to_rcq(ibcq);
	struct rxe_cqe *cqe;
	unsigned long flags;

	spin_lock_irqsave(&cq->cq_lock, flags);
	for (i = 0; i < num_entries; i++) {
		cqe = queue_head(cq->queue, QUEUE_TYPE_TO_ULP);
		if (!cqe)
			break;	/* queue empty */

		memcpy(wc++, &cqe->ibwc, sizeof(*wc));
		queue_advance_consumer(cq->queue, QUEUE_TYPE_TO_ULP);
	}
	spin_unlock_irqrestore(&cq->cq_lock, flags);

	return i;
}

static int rxe_peek_cq(struct ib_cq *ibcq, int wc_cnt)
{
	struct rxe_cq *cq = to_rcq(ibcq);
	int count;

	count = queue_count(cq->queue, QUEUE_TYPE_TO_ULP);

	return (count > wc_cnt) ? wc_cnt : count;
}

static int rxe_req_notify_cq(struct ib_cq *ibcq, enum ib_cq_notify_flags flags)
{
	struct rxe_cq *cq = to_rcq(ibcq);
	int ret = 0;
	int empty;
	unsigned long irq_flags;

	spin_lock_irqsave(&cq->cq_lock, irq_flags);
	cq->notify |= flags & IB_CQ_SOLICITED_MASK;
	empty = queue_empty(cq->queue, QUEUE_TYPE_TO_ULP);

	if ((flags & IB_CQ_REPORT_MISSED_EVENTS) && !empty)
		ret = 1;

	spin_unlock_irqrestore(&cq->cq_lock, irq_flags);

	return ret;
}

static int rxe_destroy_cq(struct ib_cq *ibcq, struct ib_udata *udata)
{
	struct rxe_cq *cq = to_rcq(ibcq);
	int err;

	/* See IBA C11-17: The CI shall return an error if this Verb is
	 * invoked while a Work Queue is still associated with the CQ.
	 */
	if (atomic_read(&cq->num_wq)) {
		err = -EINVAL;
		rxe_dbg_cq(cq, "still in use\n");
		goto err_out;
	}

	err = rxe_cleanup(cq);
	if (err)
		rxe_err_cq(cq, "cleanup failed, err = %d\n", err);

	return 0;

err_out:
	rxe_err_cq(cq, "returned err = %d\n", err);
	return err;
}

/* mr */
static struct ib_mr *rxe_get_dma_mr(struct ib_pd *ibpd, int access)
{
	struct rxe_dev *rxe = to_rdev(ibpd->device);
	struct rxe_pd *pd = to_rpd(ibpd);
	struct rxe_mr *mr;
	int err;

	mr = kzalloc_obj(*mr);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	err = rxe_add_to_pool(&rxe->mr_pool, mr);
	if (err) {
		rxe_dbg_dev(rxe, "unable to create mr\n");
		goto err_free;
	}

	rxe_get(pd);
	mr->ibmr.pd = ibpd;
	mr->ibmr.device = ibpd->device;

	rxe_mr_init_dma(access, mr);
	rxe_finalize(mr);
	return &mr->ibmr;

err_free:
	kfree(mr);
	rxe_err_pd(pd, "returned err = %d\n", err);
	return ERR_PTR(err);
}

static struct ib_mr *rxe_reg_user_mr(struct ib_pd *ibpd, u64 start,
				     u64 length, u64 iova, int access,
				     struct ib_dmah *dmah,
				     struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibpd->device);
	struct rxe_pd *pd = to_rpd(ibpd);
	struct rxe_mr *mr;
	int err, cleanup_err;

	if (dmah)
		return ERR_PTR(-EOPNOTSUPP);

	if (access & ~RXE_ACCESS_SUPPORTED_MR) {
		rxe_err_pd(pd, "access = %#x not supported (%#x)\n", access,
				RXE_ACCESS_SUPPORTED_MR);
		return ERR_PTR(-EOPNOTSUPP);
	}

	mr = kzalloc_obj(*mr);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	err = rxe_add_to_pool(&rxe->mr_pool, mr);
	if (err) {
		rxe_dbg_pd(pd, "unable to create mr\n");
		goto err_free;
	}

	rxe_get(pd);
	mr->ibmr.pd = ibpd;
	mr->ibmr.device = ibpd->device;

	if (access & IB_ACCESS_ON_DEMAND)
		err = rxe_odp_mr_init_user(rxe, start, length, iova, access, mr);
	else
		err = rxe_mr_init_user(rxe, start, length, access, mr);
	if (err) {
		rxe_dbg_mr(mr, "reg_user_mr failed, err = %d\n", err);
		goto err_cleanup;
	}

	rxe_finalize(mr);
	return &mr->ibmr;

err_cleanup:
	cleanup_err = rxe_cleanup(mr);
	if (cleanup_err)
		rxe_err_mr(mr, "cleanup failed, err = %d\n", cleanup_err);
err_free:
	kfree(mr);
	rxe_err_pd(pd, "returned err = %d\n", err);
	return ERR_PTR(err);
}

/*
 * CRIU-restore variant of rxe_reg_user_mr. The generic dispatcher
 * has already gated on ucontext_is_restore_mode(), resolved the
 * parent @pd, reserved @target_handle in the ufile idr, and
 * validated @access_flags. rxe's job is to install the MR pool elem
 * at the slot demanded by @lkey_hint / @rkey_hint, pin the user
 * pages at (@addr, @length) into the destination process's mm, and
 * stamp the hint key onto the struct ib_mr so the wire-visible
 * lkey/rkey is byte-identical to the source.
 *
 * Identity-hint contract on rxe. lkey and rkey share the same 32-bit
 * layout: bits 31:8 are the rxe_mr_pool elem index, bits 7:0 are an
 * 8-bit nonce. CRIU passes the source MR's lkey/rkey verbatim;
 * the dispatcher only enforces lkey_hint == rkey_hint here (in
 * keeping with rxe_mr_init's own invariant that ibmr.lkey ==
 * ibmr.rkey on first install). The pool primitive used is
 * __rxe_add_to_pool_at_index, which xa_inserts a placeholder at the
 * requested index and returns -EBUSY on collision (CRIU's expected
 * shape for "this restore's hint conflicts with an existing
 * uobject"). The nonce comes straight from the hint's low byte.
 *
 * Why we don't preserve rxe_mr_init's freshness invariant for the
 * nonce on restore: the nonce is per-MR-create entropy against
 * key reuse for objects whose lkey/rkey was *previously* in flight
 * on this rxe instance. A CRIU-restored MR is a brand-new instance
 * on this rxe (this process's prior uverbsfd was closed before
 * restore), so reusing the source's nonce introduces no fresh
 * collision risk. The contract matters at registration: from this
 * point on, the pool's xa_alloc_cyclic guarantees uniqueness on
 * subsequent fresh allocations the normal way.
 *
 * @target_handle is unused at this layer -- the dispatcher already
 * reserved the ufile slot. @iova is copied into ibmr->iova by the
 * dispatcher post-success. @udata is reserved for future
 * driver-private UHW payloads (none defined for rxe today).
 *
 * IB_ACCESS_ON_DEMAND is out of scope for v0 CRIU restore.
 */
static struct ib_mr *rxe_restore_mr(struct ib_pd *ibpd, u32 target_handle,
				    u64 addr, u64 length, u64 iova,
				    int access, u32 lkey_hint, u32 rkey_hint,
				    u32 restore_flags,
				    struct ib_udata *udata)
{
	struct rxe_dev *rxe = to_rdev(ibpd->device);
	struct rxe_pd *pd = to_rpd(ibpd);
	struct rxe_mr *mr;
	u32 index_hint;
	int err, cleanup_err;

	/* rxe has no DMA-BUF support to restore. */
	if (restore_flags & IB_UVERBS_RESTORE_MR_DMABUF)
		return ERR_PTR(-EOPNOTSUPP);
	if (access & IB_ACCESS_ON_DEMAND)
		return ERR_PTR(-EOPNOTSUPP);
	if (access & ~RXE_ACCESS_SUPPORTED_MR)
		return ERR_PTR(-EOPNOTSUPP);
	if (lkey_hint != rkey_hint)
		return ERR_PTR(-EINVAL);

	index_hint = lkey_hint >> 8;

	mr = kzalloc(sizeof(*mr), GFP_KERNEL);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	err = rxe_add_to_pool_at_index(&rxe->mr_pool, mr, index_hint);
	if (err) {
		/*
		 * -EBUSY here means "another MR (live or recently parked)
		 * already occupies index_hint." The dispatcher surfaces it
		 * to userspace as the per-verb collision shape -- exactly
		 * what CRIU wants to see when its bookkeeping disagrees
		 * with the kernel about ufile state.
		 */
		rxe_dbg_pd(pd,
			   "pool install at index 0x%x failed, err = %d\n",
			   index_hint, err);
		goto err_free;
	}

	rxe_get(pd);
	mr->ibmr.pd = ibpd;
	mr->ibmr.device = ibpd->device;

	err = rxe_mr_init_user(rxe, addr, length, access, mr);
	if (err) {
		rxe_dbg_mr(mr, "rxe_mr_init_user failed, err = %d\n",
			   err);
		goto err_cleanup;
	}

	/*
	 * rxe_mr_init (called from rxe_mr_init_user) wrote a randomly
	 * keyed lkey/rkey using rxe_get_next_key(-1). Overwrite with
	 * the hint so the wire-visible identity matches the source.
	 * Safe because mr is unreachable from any lookup until
	 * rxe_finalize() stores the pool elem.
	 */
	mr->lkey = lkey_hint;
	mr->ibmr.lkey = lkey_hint;
	mr->rkey = rkey_hint;
	mr->ibmr.rkey = rkey_hint;

	rxe_finalize(mr);
	return &mr->ibmr;

err_cleanup:
	cleanup_err = rxe_cleanup(mr);
	if (cleanup_err)
		rxe_err_mr(mr, "cleanup failed, err = %d\n",
			   cleanup_err);
err_free:
	kfree(mr);
	return ERR_PTR(err);
}

static struct ib_mr *rxe_rereg_user_mr(struct ib_mr *ibmr, int flags,
				       u64 start, u64 length, u64 iova,
				       int access, struct ib_pd *ibpd,
				       struct ib_udata *udata)
{
	struct rxe_mr *mr = to_rmr(ibmr);
	struct rxe_pd *old_pd = to_rpd(ibmr->pd);
	struct rxe_pd *pd = to_rpd(ibpd);
	int err;

	/* for now only support the two easy cases:
	 * rereg_pd and rereg_access
	 */
	if (flags & ~RXE_MR_REREG_SUPPORTED) {
		rxe_err_mr(mr, "flags = %#x not supported\n", flags);
		return ERR_PTR(-EOPNOTSUPP);
	}

	err = ib_umem_check_rereg(mr->umem, flags, access);
	if (err)
		return ERR_PTR(err);

	if (flags & IB_MR_REREG_PD) {
		rxe_put(old_pd);
		rxe_get(pd);
		mr->ibmr.pd = ibpd;
	}

	if (flags & IB_MR_REREG_ACCESS) {
		if (access & ~RXE_ACCESS_SUPPORTED_MR) {
			rxe_err_mr(mr, "access = %#x not supported\n", access);
			return ERR_PTR(-EOPNOTSUPP);
		}
		mr->access = access;
	}

	return NULL;
}

static struct ib_mr *rxe_alloc_mr(struct ib_pd *ibpd, enum ib_mr_type mr_type,
				  u32 max_num_sg)
{
	struct rxe_dev *rxe = to_rdev(ibpd->device);
	struct rxe_pd *pd = to_rpd(ibpd);
	struct rxe_mr *mr;
	int err, cleanup_err;

	if (mr_type != IB_MR_TYPE_MEM_REG) {
		err = -EINVAL;
		rxe_dbg_pd(pd, "mr type %d not supported, err = %d\n",
			   mr_type, err);
		goto err_out;
	}

	mr = kzalloc_obj(*mr);
	if (!mr)
		return ERR_PTR(-ENOMEM);

	err = rxe_add_to_pool(&rxe->mr_pool, mr);
	if (err)
		goto err_free;

	rxe_get(pd);
	mr->ibmr.pd = ibpd;
	mr->ibmr.device = ibpd->device;

	err = rxe_mr_init_fast(max_num_sg, mr);
	if (err) {
		rxe_dbg_mr(mr, "alloc_mr failed, err = %d\n", err);
		goto err_cleanup;
	}

	rxe_finalize(mr);
	return &mr->ibmr;

err_cleanup:
	cleanup_err = rxe_cleanup(mr);
	if (cleanup_err)
		rxe_err_mr(mr, "cleanup failed, err = %d\n", err);
err_free:
	kfree(mr);
err_out:
	rxe_err_pd(pd, "returned err = %d\n", err);
	return ERR_PTR(err);
}

static int rxe_dereg_mr(struct ib_mr *ibmr, struct ib_udata *udata)
{
	struct rxe_mr *mr = to_rmr(ibmr);
	int err, cleanup_err;

	/* See IBA 10.6.7.2.6 */
	if (atomic_read(&mr->num_mw) > 0) {
		err = -EINVAL;
		rxe_dbg_mr(mr, "mr has mw's bound\n");
		goto err_out;
	}

	cleanup_err = rxe_cleanup(mr);
	if (cleanup_err)
		rxe_err_mr(mr, "cleanup failed, err = %d\n", cleanup_err);

	kfree_rcu_mightsleep(mr);
	return 0;

err_out:
	rxe_err_mr(mr, "returned err = %d\n", err);
	return err;
}

static ssize_t parent_show(struct device *device,
			   struct device_attribute *attr, char *buf)
{
	struct rxe_dev *rxe =
		rdma_device_to_drv_device(device, struct rxe_dev, ib_dev);

	return sysfs_emit(buf, "%s\n", rxe_parent_name(rxe, 1));
}

static DEVICE_ATTR_RO(parent);

static struct attribute *rxe_dev_attributes[] = {
	&dev_attr_parent.attr,
	NULL
};

static const struct attribute_group rxe_attr_group = {
	.attrs = rxe_dev_attributes,
};

static int rxe_enable_driver(struct ib_device *ib_dev)
{
	struct rxe_dev *rxe = container_of(ib_dev, struct rxe_dev, ib_dev);
	struct net_device *ndev;

	ndev = ib_device_get_netdev(ib_dev, 1);
	if (!ndev)
		return -ENODEV;

	rxe_set_port_state(rxe);
	dev_info(&rxe->ib_dev.dev, "added %s\n", netdev_name(ndev));

	dev_put(ndev);
	return 0;
}

static const struct ib_device_ops rxe_dev_ops = {
	.owner = THIS_MODULE,
	.driver_id = RDMA_DRIVER_RXE,
	.uverbs_abi_ver = RXE_UVERBS_ABI_VERSION,

	.alloc_hw_port_stats = rxe_ib_alloc_hw_port_stats,
	.alloc_mr = rxe_alloc_mr,
	.alloc_mw = rxe_alloc_mw,
	.alloc_pd = rxe_alloc_pd,
	.alloc_ucontext = rxe_alloc_ucontext,
	.attach_mcast = rxe_attach_mcast,
	.create_ah = rxe_create_ah,
	.create_cq = rxe_create_cq,
	.create_qp = rxe_create_qp,
	.create_srq = rxe_create_srq,
	.create_user_ah = rxe_create_ah,
	.dealloc_driver = rxe_dealloc,
	.dealloc_mw = rxe_dealloc_mw,
	.dealloc_pd = rxe_dealloc_pd,
	.dealloc_ucontext = rxe_dealloc_ucontext,
	.dereg_mr = rxe_dereg_mr,
	.destroy_ah = rxe_destroy_ah,
	.destroy_cq = rxe_destroy_cq,
	.destroy_qp = rxe_destroy_qp,
	.destroy_srq = rxe_destroy_srq,
	.detach_mcast = rxe_detach_mcast,
	.device_group = &rxe_attr_group,
	.disassociate_ucontext = rxe_disassociate_ucontext,
	.enable_driver = rxe_enable_driver,
	.get_dma_mr = rxe_get_dma_mr,
	.get_hw_stats = rxe_ib_get_hw_stats,
	.get_link_layer = rxe_get_link_layer,
	.get_port_immutable = rxe_port_immutable,
	.map_mr_sg = rxe_map_mr_sg,
	.mmap = rxe_mmap,
	.modify_ah = rxe_modify_ah,
	.modify_device = rxe_modify_device,
	.modify_port = rxe_modify_port,
	.modify_qp = rxe_modify_qp,
	.modify_srq = rxe_modify_srq,
	.peek_cq = rxe_peek_cq,
	.poll_cq = rxe_poll_cq,
	.post_recv = rxe_post_recv,
	.post_send = rxe_post_send,
	.post_srq_recv = rxe_post_srq_recv,
	.process_mad = rxe_process_mad,
	.query_ah = rxe_query_ah,
	.query_device = rxe_query_device,
	.query_pkey = rxe_query_pkey,
	.query_gid = rxe_query_gid,
	.query_port = rxe_query_port,
	.query_qp = rxe_query_qp,
	.query_srq = rxe_query_srq,
	.reg_user_mr = rxe_reg_user_mr,
	.req_notify_cq = rxe_req_notify_cq,
	.rereg_user_mr = rxe_rereg_user_mr,
	.resize_user_cq = rxe_resize_cq,
	.restore_cq = rxe_restore_cq,
	.restore_mr = rxe_restore_mr,
	.restore_pd = rxe_restore_pd,
	.restore_qp = rxe_restore_qp,
	.restore_srq = rxe_restore_srq,
	.ucontext_is_restore_mode = rxe_ucontext_is_restore_mode,

	INIT_RDMA_OBJ_SIZE(ib_ah, rxe_ah, ibah),
	INIT_RDMA_OBJ_SIZE(ib_cq, rxe_cq, ibcq),
	INIT_RDMA_OBJ_SIZE(ib_pd, rxe_pd, ibpd),
	INIT_RDMA_OBJ_SIZE(ib_qp, rxe_qp, ibqp),
	INIT_RDMA_OBJ_SIZE(ib_srq, rxe_srq, ibsrq),
	INIT_RDMA_OBJ_SIZE(ib_ucontext, rxe_ucontext, ibuc),
	INIT_RDMA_OBJ_SIZE(ib_mw, rxe_mw, ibmw),
};

int rxe_register_device(struct rxe_dev *rxe, const char *ibdev_name,
						struct net_device *ndev)
{
	int err;
	struct ib_device *dev = &rxe->ib_dev;

	strscpy(dev->node_desc, "rxe", sizeof(dev->node_desc));

	dev->node_type = RDMA_NODE_IB_CA;
	dev->phys_port_cnt = 1;
	dev->num_comp_vectors = num_possible_cpus();
	dev->local_dma_lkey = 0;
	addrconf_addr_eui48((unsigned char *)&dev->node_guid,
			    rxe->raw_gid);

	dev->uverbs_cmd_mask |= BIT_ULL(IB_USER_VERBS_CMD_POST_SEND) |
				BIT_ULL(IB_USER_VERBS_CMD_REQ_NOTIFY_CQ);

	dev->driver_def = rxe_migrate_defs;

	ib_set_device_ops(dev, &rxe_dev_ops);
	err = ib_device_set_netdev(&rxe->ib_dev, ndev, 1);
	if (err)
		return err;

	err = ib_register_device(dev, ibdev_name, NULL);
	if (err)
		rxe_dbg_dev(rxe, "failed with error %d\n", err);

	/*
	 * Note that rxe may be invalid at this point if another thread
	 * unregistered it.
	 */
	return err;
}
