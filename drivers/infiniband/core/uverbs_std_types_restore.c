// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * UVERBS_OBJECT_RESTORE namespace -- CRIU-restore-specific uverbs
 * methods. Each method installs a new uobject of a concrete class
 * (PD / CQ / QP / MR / SRQ / AH / COMP_CHANNEL / ASYNC_EVENT) at a
 * caller-chosen ufile handle (atomic xa_insert via the core helper
 * rdma_alloc_begin_uobject_at_handle()), then dispatches through a
 * driver-specific ib_device_ops.restore_<type> callback that makes
 * the hw side usable. The caller is responsible for having opened
 * the parent ucontext in CRIU-restore mode; the dispatcher rejects
 * any other ucontext with -EPERM via the per-driver
 * ib_device_ops.ucontext_is_restore_mode predicate.
 *
 * See tools/testing/criu_rdma/design/uobject_restore.md.
 */

#include <rdma/uverbs_std_types.h>
#include <rdma/uverbs_ioctl.h>
#include <rdma/uverbs_types.h>
#include "core_priv.h"
#include "rdma_core.h"
#include "uverbs.h"
#include "restrack.h"

/*
 * Per-method (ucontext) gate. Returns 0 on success, -errno otherwise.
 * Splits out the two checks the dispatchers all share so the
 * per-class handlers stay tight.
 */
static int restore_check_ucontext(struct uverbs_attr_bundle *attrs,
				  struct ib_ucontext **out_ctx)
{
	struct ib_ucontext *ctx;

	ctx = ib_uverbs_get_ucontext(attrs);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/*
	 * Opt-in default: missing callback => no ucontext on this
	 * device may restore. See ib_device_ops.ucontext_is_restore_mode
	 * in include/rdma/ib_verbs.h for the contract.
	 */
	if (!ctx->device->ops.ucontext_is_restore_mode ||
	    !ctx->device->ops.ucontext_is_restore_mode(ctx))
		return -EPERM;

	*out_ctx = ctx;
	return 0;
}

/*
 * Without an EVENT_FD attr an object falls back to the default async event
 * file. A restorer that creates objects before the image's default would
 * silently leave them with no async file, so refuse that.
 */
static int restore_check_event_fd(struct uverbs_attr_bundle *attrs, u16 id)
{
	if (!uverbs_attr_is_valid(attrs, id) &&
	    !READ_ONCE(attrs->ufile->default_async_file))
		return -EINVAL;
	return 0;
}

static int restore_get_u32_or_zero(u32 *val, struct uverbs_attr_bundle *attrs,
				   u16 id)
{
	*val = 0;
	if (!uverbs_attr_is_valid(attrs, id))
		return 0;
	return uverbs_copy_from(val, attrs, id);
}

static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_PD)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_ucontext *ctx;
	struct ib_device *ib_dev;
	struct ib_uobject *uobj;
	struct ib_pd *pd;
	u32 target_handle;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;
	ib_dev = ctx->device;
	if (!ib_dev->ops.restore_pd)
		return -EOPNOTSUPP;

	ret = uverbs_copy_from(&target_handle, attrs,
			       UVERBS_ATTR_RESTORE_PD_HANDLE);
	if (ret)
		return ret;

	/*
	 * Reserve the target ufile handle atomically. Returns -EBUSY if
	 * the handle is already taken (concurrent ALLOC_PD, prior
	 * RESTORE_* with the same target, etc.). The returned uobj is
	 * pre-locked with usecnt = -1, mirroring uobj_alloc().
	 */
	uobj = rdma_alloc_begin_uobject_at_handle(attrs, UVERBS_OBJECT_PD,
						  target_handle);
	if (IS_ERR(uobj))
		return PTR_ERR(uobj);

	pd = rdma_zalloc_drv_obj(ib_dev, ib_pd);
	if (!pd) {
		ret = -ENOMEM;
		goto err_uobj;
	}

	pd->device = ib_dev;
	pd->uobject = uobj;
	atomic_set(&pd->usecnt, 0);

	rdma_restrack_new(&pd->res, RDMA_RESTRACK_PD);
	rdma_restrack_set_name(&pd->res, NULL);

	ret = ib_dev->ops.restore_pd(pd, target_handle, &attrs->driver_udata);
	if (ret)
		goto err_restrack;
	rdma_restrack_add(&pd->res);

	uobj->object = pd;
	rdma_alloc_commit_uobject(uobj, attrs);
	return 0;

err_restrack:
	rdma_restrack_put(&pd->res);
	kfree(pd);
err_uobj:
	rdma_alloc_abort_uobject(uobj, attrs, false);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_PD,
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_PD_HANDLE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_UHW());

static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_MR)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_ucontext *ctx;
	struct ib_device *ib_dev;
	struct ib_uobject *uobj;
	struct ib_pd *pd;
	struct ib_mr *mr;
	u32 target_handle, lkey_hint, rkey_hint, access_flags;
	u32 restore_flags = 0;
	u64 addr = 0, length, iova;
	bool has_addr, has_dmabuf;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;
	ib_dev = ctx->device;
	if (!ib_dev->ops.restore_mr)
		return -EOPNOTSUPP;

	/*
	 * Parent PD: resolved by the IDR attr machinery using the
	 * caller-supplied ufile handle; the read-side refcount is
	 * auto-managed across the call.
	 */
	pd = uverbs_attr_get_obj(attrs, UVERBS_ATTR_RESTORE_MR_PD_HANDLE);
	if (IS_ERR(pd))
		return PTR_ERR(pd);
	if (pd->device != ib_dev)
		return -EINVAL;

	ret = uverbs_copy_from(&target_handle, attrs,
			       UVERBS_ATTR_RESTORE_MR_HANDLE);
	if (ret)
		return ret;

	/*
	 * Pick the lane. RESTORE_MR takes the union of the arguments the
	 * three registration verbs accept, and the caller says which kind of
	 * MR this is by supplying that verb's argument. Nothing here infers
	 * a lane from a value: an MR with no user VA is what a DMA-BUF MR,
	 * a device-memory MR and an implicit ODP MR all look like.
	 */
	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_RESTORE_MR_FLAGS)) {
		ret = uverbs_get_flags32(&restore_flags, attrs,
					 UVERBS_ATTR_RESTORE_MR_FLAGS,
					 IB_UVERBS_RESTORE_MR_DMABUF);
		if (ret)
			return ret;
	}
	has_dmabuf = restore_flags & IB_UVERBS_RESTORE_MR_DMABUF;
	has_addr = uverbs_attr_is_valid(attrs, UVERBS_ATTR_RESTORE_MR_ADDR);

	if (has_addr == has_dmabuf)
		return -EINVAL;

	if (has_addr) {
		ret = uverbs_copy_from(&addr, attrs,
				       UVERBS_ATTR_RESTORE_MR_ADDR);
		if (ret)
			return ret;
	}

	ret = uverbs_copy_from(&length, attrs,
			       UVERBS_ATTR_RESTORE_MR_LENGTH);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&iova, attrs, UVERBS_ATTR_RESTORE_MR_IOVA);
	if (ret)
		return ret;
	ret = uverbs_get_flags32(&access_flags, attrs,
				 UVERBS_ATTR_RESTORE_MR_ACCESS_FLAGS,
				 IB_ACCESS_SUPPORTED);
	if (ret)
		return ret;
	ret = ib_check_mr_access(ib_dev, access_flags);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&lkey_hint, attrs,
			       UVERBS_ATTR_RESTORE_MR_LKEY_HINT);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&rkey_hint, attrs,
			       UVERBS_ATTR_RESTORE_MR_RKEY_HINT);
	if (ret)
		return ret;

	/*
	 * Reserve the target ufile handle for the new MR uobject. Same
	 * atomic xa_insert pattern as RESTORE_PD; -EBUSY on collision.
	 */
	uobj = rdma_alloc_begin_uobject_at_handle(attrs, UVERBS_OBJECT_MR,
						  target_handle);
	if (IS_ERR(uobj))
		return PTR_ERR(uobj);

	mr = ib_dev->ops.restore_mr(pd, target_handle, addr, length, iova,
				    access_flags, lkey_hint, rkey_hint,
				    restore_flags, &attrs->driver_udata);
	if (IS_ERR(mr)) {
		ret = PTR_ERR(mr);
		goto err_uobj;
	}

	mr->device = ib_dev;
	mr->pd = pd;
	mr->type = IB_MR_TYPE_USER;
	mr->uobject = uobj;
	mr->iova = iova;
	mr->length = length;
	mr->user_addr = addr;
	mr->access_flags = access_flags;
	atomic_inc(&pd->usecnt);

	rdma_restrack_new(&mr->res, RDMA_RESTRACK_MR);
	rdma_restrack_set_name(&mr->res, NULL);
	rdma_restrack_add(&mr->res);

	uobj->object = mr;
	rdma_alloc_commit_uobject(uobj, attrs);

	/*
	 * Return the actual installed lkey/rkey. Equals the caller's
	 * hint when the driver honoured it (mlx5 v0); differs when
	 * the driver assigned its own (rxe). Userspace compares to
	 * detect the latter case.
	 */
	ret = uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_MR_RESP_LKEY,
			     &mr->lkey, sizeof(mr->lkey));
	if (ret)
		return ret;
	ret = uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_MR_RESP_RKEY,
			     &mr->rkey, sizeof(mr->rkey));
	return ret;

err_uobj:
	rdma_alloc_abort_uobject(uobj, attrs, false);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_MR,
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_HANDLE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_MR_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_ADDR,
			   UVERBS_ATTR_TYPE(__u64), UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_LENGTH,
			   UVERBS_ATTR_TYPE(__u64), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_IOVA,
			   UVERBS_ATTR_TYPE(__u64), UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_RESTORE_MR_ACCESS_FLAGS,
			     enum ib_access_flags,
			     UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_LKEY_HINT,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_MR_RKEY_HINT,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_MR_RESP_LKEY,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_MR_RESP_RKEY,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_RESTORE_MR_FLAGS,
			     enum ib_uverbs_restore_mr_flags,
			     UA_OPTIONAL),
	UVERBS_ATTR_UHW());

static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_CQ)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uverbs_completion_event_file *ev_file = NULL;
	u32 comp_reported, async_reported, comp_queued;
	struct ib_ucontext *ctx;
	struct ib_device *ib_dev;
	struct ib_uobject *uobj, *ev_file_uobj;
	struct ib_ucq_object *obj;
	struct ib_cq_init_attr attr = {};
	struct ib_cq *cq;
	u32 target_handle;
	u64 user_handle;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;
	ib_dev = ctx->device;
	/*
	 * destroy_cq is checked alongside restore_cq because the cleanup
	 * path (uverbs_free_cq -> ib_destroy_cq_user) calls it
	 * unconditionally on any CQ uobject -- including ones we just
	 * created here via restore. A driver that lacks destroy_cq would
	 * leak the kernel object on uobject teardown; reject up front.
	 */
	if (!ib_dev->ops.restore_cq || !ib_dev->ops.destroy_cq)
		return -EOPNOTSUPP;

	ret = restore_check_event_fd(attrs, UVERBS_ATTR_RESTORE_CQ_EVENT_FD);
	if (ret)
		return ret;
	ret = restore_get_u32_or_zero(&comp_reported, attrs,
				      UVERBS_ATTR_RESTORE_CQ_COMP_EVENTS_REPORTED);
	if (ret)
		return ret;
	ret = restore_get_u32_or_zero(&async_reported, attrs,
				      UVERBS_ATTR_RESTORE_CQ_ASYNC_EVENTS_REPORTED);
	if (ret)
		return ret;
	ret = restore_get_u32_or_zero(&comp_queued, attrs,
				      UVERBS_ATTR_RESTORE_CQ_COMP_EVENTS_QUEUED);
	if (ret)
		return ret;
	ev_file_uobj = uverbs_attr_get_uobject(attrs,
					       UVERBS_ATTR_RESTORE_CQ_COMP_CHANNEL);
	if (!IS_ERR(ev_file_uobj))
		ev_file = container_of(ev_file_uobj,
				       struct ib_uverbs_completion_event_file,
				       uobj);
	if (comp_queued && !ev_file)
		return -EINVAL;

	ret = uverbs_copy_from(&target_handle, attrs,
			       UVERBS_ATTR_RESTORE_CQ_HANDLE);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&attr.cqe, attrs,
			       UVERBS_ATTR_RESTORE_CQ_CQE);
	if (ret || !attr.cqe)
		return ret ? : -EINVAL;
	ret = uverbs_copy_from(&user_handle, attrs,
			       UVERBS_ATTR_RESTORE_CQ_USER_HANDLE);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&attr.comp_vector, attrs,
			       UVERBS_ATTR_RESTORE_CQ_COMP_VECTOR);
	if (ret)
		return ret;
	ret = uverbs_get_flags32(&attr.flags, attrs,
				 UVERBS_ATTR_RESTORE_CQ_FLAGS,
				 IB_UVERBS_CQ_FLAGS_TIMESTAMP_COMPLETION |
					 IB_UVERBS_CQ_FLAGS_IGNORE_OVERRUN);
	if (ret)
		return ret;
	if (attr.comp_vector >= attrs->ufile->device->num_comp_vectors)
		return -EINVAL;

	/*
	 * Reserve the target ufile handle for the new CQ uobject. The
	 * idr-class allocator returns the embedded ib_uobject inside a
	 * heap-allocated struct ib_ucq_object (size set by the
	 * UVERBS_TYPE_ALLOC_IDR_SZ in DECLARE_UVERBS_NAMED_OBJECT for
	 * UVERBS_OBJECT_CQ). container_of() reaches the wider obj.
	 */
	uobj = rdma_alloc_begin_uobject_at_handle(attrs, UVERBS_OBJECT_CQ,
						  target_handle);
	if (IS_ERR(uobj))
		return PTR_ERR(uobj);
	obj = container_of(uobj, struct ib_ucq_object, uevent.uobject);

	INIT_LIST_HEAD(&obj->comp_list);
	INIT_LIST_HEAD(&obj->uevent.event_list);
	obj->uevent.event_file =
		ib_uverbs_get_async_event(attrs,
					  UVERBS_ATTR_RESTORE_CQ_EVENT_FD);
	obj->uevent.events_reported = async_reported;
	obj->comp_events_reported = comp_reported;
	uobj->user_handle = user_handle;
	if (ev_file)
		uverbs_uobject_get(ev_file_uobj);

	/*
	 * The driver may enable event delivery as soon as restore_cq runs, so
	 * the queued events go in first to stay ahead of the CQ's live ones.
	 */
	if (ev_file) {
		ret = ib_uverbs_queue_comp_events(ev_file, obj, user_handle,
						  comp_queued);
		if (ret)
			goto err_event_file;
	}

	cq = rdma_zalloc_drv_obj(ib_dev, ib_cq);
	if (!cq) {
		ret = -ENOMEM;
		goto err_event_file;
	}

	cq->device = ib_dev;
	cq->uobject = obj;
	cq->comp_handler = ib_uverbs_comp_handler;
	cq->event_handler = ib_uverbs_cq_event_handler;
	cq->cq_context = ev_file ? &ev_file->ev_queue : NULL;
	atomic_set(&cq->usecnt, 0);

	rdma_restrack_new(&cq->res, RDMA_RESTRACK_CQ);
	rdma_restrack_set_name(&cq->res, NULL);

	ret = ib_dev->ops.restore_cq(cq, target_handle, &attr,
				     &attrs->driver_udata);
	if (ret)
		goto err_restrack;
	rdma_restrack_add(&cq->res);

	uobj->object = cq;
	rdma_alloc_commit_uobject(uobj, attrs);

	return uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_CQ_RESP_CQE,
			      &cq->cqe, sizeof(cq->cqe));

err_restrack:
	rdma_restrack_put(&cq->res);
	kfree(cq);
err_event_file:
	/* Frees the queued events and drops both file references. */
	ib_uverbs_release_ucq(ev_file, obj);
	rdma_alloc_abort_uobject(uobj, attrs, false);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_CQ,
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_HANDLE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_CQE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_USER_HANDLE,
			   UVERBS_ATTR_TYPE(__u64), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_COMP_VECTOR,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_RESTORE_CQ_FLAGS,
			     enum ib_uverbs_ex_create_cq_flags),
	UVERBS_ATTR_FD(UVERBS_ATTR_RESTORE_CQ_COMP_CHANNEL,
		       UVERBS_OBJECT_COMP_CHANNEL,
		       UVERBS_ACCESS_READ,
		       UA_OPTIONAL),
	UVERBS_ATTR_FD(UVERBS_ATTR_RESTORE_CQ_EVENT_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_CQ_RESP_CQE,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_COMP_EVENTS_REPORTED,
			   UVERBS_ATTR_TYPE(__u32), UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_ASYNC_EVENTS_REPORTED,
			   UVERBS_ATTR_TYPE(__u32), UA_OPTIONAL),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_CQ_COMP_EVENTS_QUEUED,
			   UVERBS_ATTR_TYPE(__u32), UA_OPTIONAL),
	UVERBS_ATTR_UHW());

static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_QP)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_ucontext *ctx;
	struct ib_device *ib_dev;
	struct ib_uobject *uobj;
	struct ib_uqp_object *obj;
	struct ib_uverbs_qp_cap cap = {};
	struct ib_qp_cap kcap = {};
	struct ib_pd *pd;
	struct ib_cq *send_cq, *recv_cq;
	struct ib_srq *srq = NULL;
	struct ib_qp *qp;
	enum ib_qp_type qp_type;
	enum ib_qp_state qp_state;
	u32 target_handle, create_flags = 0, async_reported;
	u64 user_handle;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;
	ib_dev = ctx->device;
	/*
	 * destroy_qp is checked alongside restore_qp because the
	 * cleanup path (uverbs_free_qp -> ib_destroy_qp_user) calls it
	 * unconditionally on any QP uobject -- including ones we just
	 * created here via restore. A driver that lacks destroy_qp
	 * would leak the kernel object on uobject teardown.
	 */
	if (!ib_dev->ops.restore_qp || !ib_dev->ops.destroy_qp)
		return -EOPNOTSUPP;

	ret = restore_check_event_fd(attrs, UVERBS_ATTR_RESTORE_QP_EVENT_FD);
	if (ret)
		return ret;
	ret = restore_get_u32_or_zero(&async_reported, attrs,
				      UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED);
	if (ret)
		return ret;

	ret = uverbs_copy_from(&target_handle, attrs,
			       UVERBS_ATTR_RESTORE_QP_HANDLE);
	if (ret)
		return ret;
	ret = uverbs_get_const(&qp_type, attrs, UVERBS_ATTR_RESTORE_QP_TYPE);
	if (ret)
		return ret;
	ret = uverbs_get_const(&qp_state, attrs,
			       UVERBS_ATTR_RESTORE_QP_STATE);
	if (ret)
		return ret;
	ret = uverbs_copy_from(&user_handle, attrs,
			       UVERBS_ATTR_RESTORE_QP_USER_HANDLE);
	if (ret)
		return ret;
	ret = uverbs_copy_from_or_zero(&cap, attrs, UVERBS_ATTR_RESTORE_QP_CAP);
	if (ret)
		return ret;
	ret = uverbs_get_flags32(&create_flags, attrs,
				 UVERBS_ATTR_RESTORE_QP_CREATE_FLAGS,
				 IB_UVERBS_QP_CREATE_BLOCK_MULTICAST_LOOPBACK |
				 IB_UVERBS_QP_CREATE_SCATTER_FCS |
				 IB_UVERBS_QP_CREATE_CVLAN_STRIPPING |
				 IB_UVERBS_QP_CREATE_PCI_WRITE_END_PADDING |
				 IB_UVERBS_QP_CREATE_SQ_SIG_ALL);
	if (ret)
		return ret;

	/*
	 * v0 QP types: RC, UC, UD. XRC, GSI, RAW_PACKET, DRIVER
	 * (DCT/DCI) are reserved for later stages with the matching
	 * driver-private UHW shape.
	 */
	switch (qp_type) {
	case IB_QPT_RC:
	case IB_QPT_UD:
	case IB_QPT_UC:
		break;
	default:
		return -EOPNOTSUPP;
	}

	/*
	 * v0 captured states. ERR is excluded -- a destroyed-mid-error
	 * QP serializes through a different rung.
	 */
	switch (qp_state) {
	case IB_QPS_RESET:
	case IB_QPS_INIT:
	case IB_QPS_RTR:
	case IB_QPS_RTS:
		break;
	default:
		return -EOPNOTSUPP;
	}

	pd = uverbs_attr_get_obj(attrs, UVERBS_ATTR_RESTORE_QP_PD_HANDLE);
	if (IS_ERR(pd))
		return PTR_ERR(pd);
	if (pd->device != ib_dev)
		return -EINVAL;

	send_cq = uverbs_attr_get_obj(attrs,
				      UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE);
	if (IS_ERR(send_cq))
		return PTR_ERR(send_cq);
	if (send_cq->device != ib_dev)
		return -EINVAL;

	recv_cq = uverbs_attr_get_obj(attrs,
				      UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE);
	if (IS_ERR(recv_cq))
		return PTR_ERR(recv_cq);
	if (recv_cq->device != ib_dev)
		return -EINVAL;

	/*
	 * Only basic SRQs restore (UVERBS_METHOD_RESTORE_SRQ). The IDR
	 * lookup already confined the handle to this context.
	 */
	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE)) {
		srq = uverbs_attr_get_obj(attrs,
					  UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE);
		if (IS_ERR(srq))
			return PTR_ERR(srq);
		if (srq->device != ib_dev)
			return -EINVAL;
		if (srq->srq_type != IB_SRQT_BASIC)
			return -EOPNOTSUPP;
	}

	uobj = rdma_alloc_begin_uobject_at_handle(attrs, UVERBS_OBJECT_QP,
						  target_handle);
	if (IS_ERR(uobj))
		return PTR_ERR(uobj);
	obj = container_of(uobj, struct ib_uqp_object, uevent.uobject);

	INIT_LIST_HEAD(&obj->uevent.event_list);
	INIT_LIST_HEAD(&obj->mcast_list);
	mutex_init(&obj->mcast_lock);
	obj->uevent.event_file =
		ib_uverbs_get_async_event(attrs,
					  UVERBS_ATTR_RESTORE_QP_EVENT_FD);
	obj->uevent.events_reported = async_reported;
	uobj->user_handle = user_handle;

	qp = rdma_zalloc_drv_obj_numa(ib_dev, ib_qp);
	if (!qp) {
		ret = -ENOMEM;
		goto err_event_file;
	}

	qp->device = ib_dev;
	qp->pd = pd;
	qp->uobject = obj;
	qp->real_qp = qp;
	qp->qp_type = qp_type;
	qp->qp_num = 0;	/* driver fills in from UHW source qpn */
	qp->srq = srq;
	qp->event_handler = ib_qp_event_handler;
	qp->registered_event_handler = ib_uverbs_qp_event_handler;
	qp->qp_context = NULL;
	qp->send_cq = send_cq;
	qp->recv_cq = recv_cq;
	atomic_set(&qp->usecnt, 0);

	spin_lock_init(&qp->mr_lock);
	xa_init(&qp->comp_cntrs);
	INIT_LIST_HEAD(&qp->rdma_mrs);
	INIT_LIST_HEAD(&qp->sig_mrs);
	init_completion(&qp->srq_completion);

	rdma_restrack_new(&qp->res, RDMA_RESTRACK_QP);
	rdma_restrack_set_name(&qp->res, NULL);

	kcap.max_send_wr = cap.max_send_wr;
	kcap.max_recv_wr = cap.max_recv_wr;
	kcap.max_send_sge = cap.max_send_sge;
	kcap.max_recv_sge = cap.max_recv_sge;
	kcap.max_inline_data = cap.max_inline_data;

	ret = ib_dev->ops.restore_qp(qp, target_handle, &kcap, qp_state,
				     create_flags, &attrs->driver_udata);
	if (ret)
		goto err_restrack;

	ret = ib_create_qp_security(qp, ib_dev);
	if (ret)
		goto err_destroy;

	rdma_restrack_add(&qp->res);
	ib_qp_usecnt_inc(qp);

	uobj->object = qp;
	rdma_alloc_commit_uobject(uobj, attrs);

	return uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_QP_RESP_QPN,
			      &qp->qp_num, sizeof(qp->qp_num));

err_destroy:
	{
		struct ib_udata dummy = {};

		ib_dev->ops.destroy_qp(qp, &dummy);
	}
err_restrack:
	rdma_restrack_put(&qp->res);
	kfree(qp);
err_event_file:
	if (obj->uevent.event_file)
		uverbs_uobject_put(&obj->uevent.event_file->uobj);
	rdma_alloc_abort_uobject(uobj, attrs, false);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_QP,
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_QP_HANDLE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_QP_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE,
			UVERBS_OBJECT_SRQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_RESTORE_QP_TYPE, enum ib_qp_type,
			     UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_RESTORE_QP_STATE, enum ib_qp_state,
			     UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_QP_USER_HANDLE,
			   UVERBS_ATTR_TYPE(__u64), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_QP_CAP,
			   UVERBS_ATTR_STRUCT(struct ib_uverbs_qp_cap,
					      max_inline_data),
			   UA_MANDATORY),
	UVERBS_ATTR_FLAGS_IN(UVERBS_ATTR_RESTORE_QP_CREATE_FLAGS,
			     enum ib_uverbs_qp_create_flags),
	UVERBS_ATTR_FD(UVERBS_ATTR_RESTORE_QP_EVENT_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_QP_RESP_QPN,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED,
			   UVERBS_ATTR_TYPE(__u32), UA_OPTIONAL),
	UVERBS_ATTR_UHW());

static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_SRQ)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_srq_init_attr init_attr = {};
	struct ib_usrq_object *obj;
	struct ib_ucontext *ctx;
	struct ib_device *ib_dev;
	struct ib_uobject *uobj;
	u32 target_handle, async_reported;
	struct ib_srq *srq;
	struct ib_pd *pd;
	u64 user_handle;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;
	ib_dev = ctx->device;
	/* uverbs_free_srq() destroys the restored SRQ through destroy_srq. */
	if (!ib_dev->ops.restore_srq || !ib_dev->ops.destroy_srq)
		return -EOPNOTSUPP;

	ret = restore_check_event_fd(attrs, UVERBS_ATTR_RESTORE_SRQ_EVENT_FD);
	if (ret)
		return ret;
	ret = restore_get_u32_or_zero(&async_reported, attrs,
				      UVERBS_ATTR_RESTORE_SRQ_ASYNC_EVENTS_REPORTED);
	if (ret)
		return ret;

	ret = uverbs_copy_from(&target_handle, attrs,
			       UVERBS_ATTR_RESTORE_SRQ_HANDLE);
	if (!ret)
		ret = uverbs_get_const(&init_attr.srq_type, attrs,
				       UVERBS_ATTR_RESTORE_SRQ_TYPE);
	if (!ret)
		ret = uverbs_copy_from(&init_attr.attr.max_wr, attrs,
				       UVERBS_ATTR_RESTORE_SRQ_MAX_WR);
	if (!ret)
		ret = uverbs_copy_from(&init_attr.attr.max_sge, attrs,
				       UVERBS_ATTR_RESTORE_SRQ_MAX_SGE);
	if (!ret)
		ret = uverbs_copy_from(&init_attr.attr.srq_limit, attrs,
				       UVERBS_ATTR_RESTORE_SRQ_LIMIT);
	if (!ret)
		ret = uverbs_copy_from(&user_handle, attrs,
				       UVERBS_ATTR_RESTORE_SRQ_USER_HANDLE);
	if (ret)
		return ret;

	/* XRC SRQs need their XRC domain restored, tag-matching ones a CQ. */
	if (init_attr.srq_type != IB_SRQT_BASIC)
		return -EOPNOTSUPP;
	if (init_attr.attr.srq_limit > init_attr.attr.max_wr)
		return -EINVAL;

	pd = uverbs_attr_get_obj(attrs, UVERBS_ATTR_RESTORE_SRQ_PD_HANDLE);
	if (IS_ERR(pd))
		return PTR_ERR(pd);
	if (pd->device != ib_dev)
		return -EINVAL;

	uobj = rdma_alloc_begin_uobject_at_handle(attrs, UVERBS_OBJECT_SRQ,
						  target_handle);
	if (IS_ERR(uobj))
		return PTR_ERR(uobj);
	obj = container_of(uobj, struct ib_usrq_object, uevent.uobject);

	INIT_LIST_HEAD(&obj->uevent.event_list);
	obj->uevent.event_file =
		ib_uverbs_get_async_event(attrs,
					  UVERBS_ATTR_RESTORE_SRQ_EVENT_FD);
	obj->uevent.events_reported = async_reported;
	uobj->user_handle = user_handle;

	srq = rdma_zalloc_drv_obj(ib_dev, ib_srq);
	if (!srq) {
		ret = -ENOMEM;
		goto err_event_file;
	}

	/* As ib_create_srq_user() fills it in for a basic SRQ. */
	srq->device = ib_dev;
	srq->pd = pd;
	srq->event_handler = ib_uverbs_srq_event_handler;
	srq->srq_type = init_attr.srq_type;
	srq->uobject = obj;
	init_attr.event_handler = srq->event_handler;

	rdma_restrack_new(&srq->res, RDMA_RESTRACK_SRQ);
	rdma_restrack_parent_name(&srq->res, &pd->res);

	ret = ib_dev->ops.restore_srq(srq, target_handle, &init_attr,
				      &attrs->driver_udata);
	if (ret)
		goto err_restrack;
	atomic_inc(&pd->usecnt);
	rdma_restrack_add(&srq->res);

	uobj->object = srq;
	rdma_alloc_commit_uobject(uobj, attrs);

	ret = uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_WR,
			     &init_attr.attr.max_wr,
			     sizeof(init_attr.attr.max_wr));
	if (ret)
		return ret;
	return uverbs_copy_to(attrs, UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_SGE,
			      &init_attr.attr.max_sge,
			      sizeof(init_attr.attr.max_sge));

err_restrack:
	rdma_restrack_put(&srq->res);
	kfree(srq);
err_event_file:
	if (obj->uevent.event_file)
		uverbs_uobject_put(&obj->uevent.event_file->uobj);
	rdma_alloc_abort_uobject(uobj, attrs, false);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_SRQ,
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_HANDLE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_RESTORE_SRQ_PD_HANDLE,
			UVERBS_OBJECT_PD,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_CONST_IN(UVERBS_ATTR_RESTORE_SRQ_TYPE,
			     enum ib_uverbs_srq_type,
			     UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_MAX_WR,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_MAX_SGE,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_LIMIT,
			   UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_USER_HANDLE,
			   UVERBS_ATTR_TYPE(__u64), UA_MANDATORY),
	UVERBS_ATTR_FD(UVERBS_ATTR_RESTORE_SRQ_EVENT_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_WR,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_RESTORE_SRQ_RESP_MAX_SGE,
			    UVERBS_ATTR_TYPE(__u32), UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_SRQ_ASYNC_EVENTS_REPORTED,
			   UVERBS_ATTR_TYPE(__u32), UA_OPTIONAL),
	UVERBS_ATTR_UHW());

/*
 * The object @in names, read-locked, if it is a CQ, QP or SRQ whose events
 * go to @async_file; NULL for a device or port event.
 */
static struct ib_uevent_object *
restore_event_object(struct uverbs_attr_bundle *attrs,
		     struct ib_uverbs_async_event_file *async_file,
		     const struct ib_uverbs_queued_event *in)
{
	struct ib_uevent_object *uevent;
	struct ib_uobject *uobj;

	if (in->reserved)
		return ERR_PTR(-EINVAL);
	if (!in->obj_type)
		return in->obj_handle ? ERR_PTR(-EINVAL) : NULL;
	if (in->obj_type != UVERBS_OBJECT_CQ &&
	    in->obj_type != UVERBS_OBJECT_QP &&
	    in->obj_type != UVERBS_OBJECT_SRQ)
		return ERR_PTR(-EINVAL);

	uobj = rdma_lookup_get_uobject(
		uapi_get_object(attrs->ufile->device->uapi, in->obj_type),
		attrs->ufile, in->obj_handle, UVERBS_LOOKUP_READ, attrs);
	if (IS_ERR(uobj))
		return ERR_CAST(uobj);
	uevent = container_of(uobj, struct ib_uevent_object, uobject);
	if (uevent->event_file != async_file) {
		rdma_lookup_put_uobject(uobj, UVERBS_LOOKUP_READ);
		return ERR_PTR(-EINVAL);
	}
	return uevent;
}

/*
 * Queue checkpointed async events on a restored async event file, as
 * ib_uverbs_async_handler() queues a new one, but ahead of what is queued.
 *
 * A queued event is on two lists: through ->list on the file's
 * ev_queue.event_list, the FIFO read() takes from the front of, and,
 * for a CQ, QP or SRQ event, through ->obj_list on the object's
 * uevent.event_list, so that destroying the object frees its unread
 * events (ib_uverbs_release_uevent()). ->counter is the object's
 * events_reported, which read() increments and the destroy verb returns.
 * A device or port event is on the file's list only, with no counter.
 */
static int UVERBS_HANDLER(UVERBS_METHOD_RESTORE_EVENTS)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uverbs_async_event_file *async_file;
	const struct ib_uverbs_queued_event *in;
	struct ib_uverbs_event *entry, *tmp;
	struct ib_uevent_object **objs;
	struct ib_ucontext *ctx;
	LIST_HEAD(events);
	u32 n, i;
	ssize_t len;
	int ret;

	ret = restore_check_ucontext(attrs, &ctx);
	if (ret)
		return ret;

	async_file = container_of(
		uverbs_attr_get_uobject(attrs, UVERBS_ATTR_RESTORE_EVENTS_FD),
		struct ib_uverbs_async_event_file, uobj);
	len = uverbs_attr_get_len(attrs, UVERBS_ATTR_RESTORE_EVENTS_LIST);
	if (len <= 0 || len % sizeof(*in))
		return -EINVAL;
	n = len / sizeof(*in);
	in = uverbs_attr_get_alloced_ptr(attrs, UVERBS_ATTR_RESTORE_EVENTS_LIST);
	if (IS_ERR(in))
		return PTR_ERR(in);

	objs = kcalloc(n, sizeof(*objs), GFP_KERNEL);
	if (!objs)
		return -ENOMEM;

	/*
	 * Look up and check every entry, and build its event on the local
	 * list @events, before queueing any, so a refused call changes
	 * nothing. The read locks taken here keep each object from being
	 * destroyed until its event is on its list.
	 */
	for (i = 0; i < n; i++) {
		objs[i] = restore_event_object(attrs, async_file, &in[i]);
		if (IS_ERR(objs[i])) {
			ret = PTR_ERR(objs[i]);
			objs[i] = NULL;
			goto out;
		}
		entry = kmalloc_obj(*entry, GFP_KERNEL_ACCOUNT);
		if (!entry) {
			ret = -ENOMEM;
			goto out;
		}
		entry->desc.async.element = in[i].element;
		entry->desc.async.event_type = in[i].event_type;
		entry->desc.async.reserved = 0;
		entry->counter = objs[i] ? &objs[i]->events_reported : NULL;
		list_add_tail(&entry->list, &events);
	}

	/* read(), the event handlers and destroy change both lists under it. */
	spin_lock_irq(&async_file->ev_queue.lock);
	if (async_file->ev_queue.is_closed) {
		spin_unlock_irq(&async_file->ev_queue.lock);
		ret = -EIO;
		goto out;
	}
	/* @events is in entry order, so the i-th event is for objs[i]. */
	i = 0;
	list_for_each_entry(entry, &events, list) {
		if (objs[i])
			list_add_tail(&entry->obj_list, &objs[i]->event_list);
		i++;
	}
	/*
	 * Move the events, in order, to the front of the file's queue, ahead
	 * of any the restored objects raised already, and leave @events
	 * empty so the cleanup below frees none of them.
	 */
	list_splice_init(&events, &async_file->ev_queue.event_list);
	spin_unlock_irq(&async_file->ev_queue.lock);

	/*
	 * As for a new event: wake a reader blocked in read() or poll() on
	 * the file, and send SIGIO if its owner set O_ASYNC.
	 */
	wake_up_interruptible(&async_file->ev_queue.poll_wait);
	kill_fasync(&async_file->ev_queue.async_queue, SIGIO, POLL_IN);

out:
	/* Nonempty only on failure: events built but never queued. */
	list_for_each_entry_safe(entry, tmp, &events, list)
		kfree(entry);
	for (i = 0; i < n; i++)
		if (objs[i])
			rdma_lookup_put_uobject(&objs[i]->uobject,
						UVERBS_LOOKUP_READ);
	kfree(objs);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_RESTORE_EVENTS,
	UVERBS_ATTR_FD(UVERBS_ATTR_RESTORE_EVENTS_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_MANDATORY),
	UVERBS_ATTR_PTR_IN(UVERBS_ATTR_RESTORE_EVENTS_LIST,
			   UVERBS_ATTR_MIN_SIZE(sizeof(struct ib_uverbs_queued_event)),
			   UA_MANDATORY,
			   UA_ALLOC_AND_COPY));

DECLARE_UVERBS_GLOBAL_METHODS(UVERBS_OBJECT_RESTORE,
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_PD),
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_MR),
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_CQ),
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_QP),
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_SRQ),
			      &UVERBS_METHOD(UVERBS_METHOD_RESTORE_EVENTS));

const struct uapi_definition uverbs_def_obj_restore[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(UVERBS_OBJECT_RESTORE),
	{},
};
