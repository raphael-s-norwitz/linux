// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * The CHECKPOINT_* methods of UVERBS_OBJECT_RESTORE: read-only queries a
 * checkpointer runs on a live context to capture state the create verbs
 * set up and no other query reports. They sit beside the RESTORE methods
 * so that every out-of-tree method ID is in one object.
 */

#include <rdma/uverbs_std_types.h>
#include <rdma/uverbs_ioctl.h>
#include "rdma_core.h"
#include "uverbs.h"

/* Counter and number of events queued on @ev_queue from @obj_list. */
static void read_events(struct ib_uverbs_event_queue *ev_queue, u32 *counter,
			struct list_head *obj_list, __u32 *reported,
			__u32 *queued)
{
	spin_lock_irq(&ev_queue->lock);
	*reported = *counter;
	*queued = list_count_nodes(obj_list);
	spin_unlock_irq(&ev_queue->lock);
}

static void read_uevent(struct ib_uevent_object *uevent,
			struct ib_uverbs_uobj_events *resp)
{
	struct ib_uverbs_async_event_file *async_file = uevent->event_file;

	resp->user_handle = uevent->uobject.user_handle;
	if (!async_file)
		return;
	resp->async_file_id = async_file->ev_queue.id;
	read_events(&async_file->ev_queue, &uevent->events_reported,
		    &uevent->event_list, &resp->async_events_reported,
		    &resp->async_events_queued);
}

static int UVERBS_HANDLER(UVERBS_METHOD_CHECKPOINT_QUERY_EVENTS)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uverbs_uobj_events resp = {};
	struct ib_uobject *cq_uobj, *qp_uobj, *srq_uobj;

	cq_uobj = uverbs_attr_get_uobject(
		attrs, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_CQ_HANDLE);
	qp_uobj = uverbs_attr_get_uobject(
		attrs, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_QP_HANDLE);
	srq_uobj = uverbs_attr_get_uobject(
		attrs, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_SRQ_HANDLE);
	if (!IS_ERR(cq_uobj) + !IS_ERR(qp_uobj) + !IS_ERR(srq_uobj) != 1)
		return -EINVAL;

	if (!IS_ERR(cq_uobj)) {
		struct ib_ucq_object *ucq = container_of(
			cq_uobj, struct ib_ucq_object, uevent.uobject);
		struct ib_cq *cq = cq_uobj->object;
		struct ib_uverbs_event_queue *channel = cq->cq_context;

		read_uevent(&ucq->uevent, &resp);
		if (channel) {
			resp.comp_channel_id = channel->id;
			read_events(channel, &ucq->comp_events_reported,
				    &ucq->comp_list, &resp.comp_events_reported,
				    &resp.comp_events_queued);
		}
	} else if (!IS_ERR(qp_uobj)) {
		struct ib_uqp_object *uqp = container_of(
			qp_uobj, struct ib_uqp_object, uevent.uobject);

		read_uevent(&uqp->uevent, &resp);
	} else {
		struct ib_usrq_object *usrq = container_of(
			srq_uobj, struct ib_usrq_object, uevent.uobject);

		read_uevent(&usrq->uevent, &resp);
	}

	return uverbs_copy_to_struct_or_zero(
		attrs, UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_RESP, &resp,
		sizeof(resp));
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_CHECKPOINT_QUERY_EVENTS,
	UVERBS_ATTR_IDR(UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_RESP,
			    UVERBS_ATTR_STRUCT(struct ib_uverbs_uobj_events,
					       comp_events_queued),
			    UA_MANDATORY),
	UVERBS_ATTR_IDR(UVERBS_ATTR_CHECKPOINT_QUERY_EVENTS_SRQ_HANDLE,
			UVERBS_OBJECT_SRQ,
			UVERBS_ACCESS_READ,
			UA_OPTIONAL));

static int UVERBS_HANDLER(UVERBS_METHOD_CHECKPOINT_QUERY_DEFAULT_ASYNC)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uverbs_async_event_file *async_file;
	struct ib_ucontext *ucontext;
	u32 id = 0;

	ucontext = ib_uverbs_get_ucontext(attrs);
	if (IS_ERR(ucontext))
		return PTR_ERR(ucontext);

	async_file = READ_ONCE(attrs->ufile->default_async_file);
	if (async_file)
		id = async_file->ev_queue.id;

	return uverbs_copy_to(
		attrs, UVERBS_ATTR_CHECKPOINT_QUERY_DEFAULT_ASYNC_ID,
		&id, sizeof(id));
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_CHECKPOINT_QUERY_DEFAULT_ASYNC,
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CHECKPOINT_QUERY_DEFAULT_ASYNC_ID,
			    UVERBS_ATTR_TYPE(u32), UA_MANDATORY));

static void peek_event(struct ib_uverbs_event *event,
		       struct ib_uverbs_queued_event *out)
{
	struct ib_uevent_object *uevent;

	out->element = event->desc.async.element;
	out->event_type = event->desc.async.event_type;
	/* Only an object's events count, in its uevent's events_reported. */
	if (!event->counter)
		return;
	uevent = container_of(event->counter, struct ib_uevent_object,
			      events_reported);
	out->obj_type = uobj_get_object_id(&uevent->uobject);
	out->obj_handle = uevent->uobject.id;
}

static int UVERBS_HANDLER(UVERBS_METHOD_CHECKPOINT_PEEK_EVENTS)(
	struct uverbs_attr_bundle *attrs)
{
	struct ib_uverbs_async_event_file *async_file;
	struct ib_uverbs_queued_event *buf = NULL;
	struct ib_uverbs_event *event;
	u32 max = 0, n = 0, total = 0;
	ssize_t len;
	int ret = 0;

	async_file = container_of(
		uverbs_attr_get_uobject(attrs,
					UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_FD),
		struct ib_uverbs_async_event_file, uobj);

	if (uverbs_attr_is_valid(attrs, UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_LIST)) {
		len = uverbs_attr_get_len(attrs,
					  UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_LIST);
		if (len % sizeof(*buf))
			return -EINVAL;
		max = len / sizeof(*buf);
		buf = kcalloc(max, sizeof(*buf), GFP_KERNEL);
		if (!buf)
			return -ENOMEM;
	}

	spin_lock_irq(&async_file->ev_queue.lock);
	list_for_each_entry(event, &async_file->ev_queue.event_list, list) {
		if (n < max)
			peek_event(event, &buf[n++]);
		total++;
	}
	spin_unlock_irq(&async_file->ev_queue.lock);

	if (n)
		ret = uverbs_copy_to(attrs,
				     UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_LIST,
				     buf, n * sizeof(*buf));
	if (!ret)
		ret = uverbs_copy_to(attrs,
				     UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_TOTAL,
				     &total, sizeof(total));
	kfree(buf);
	return ret;
}

DECLARE_UVERBS_NAMED_METHOD(
	UVERBS_METHOD_CHECKPOINT_PEEK_EVENTS,
	UVERBS_ATTR_FD(UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_FD,
		       UVERBS_OBJECT_ASYNC_EVENT,
		       UVERBS_ACCESS_READ,
		       UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_LIST,
			    UVERBS_ATTR_MIN_SIZE(sizeof(struct ib_uverbs_queued_event)),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(UVERBS_ATTR_CHECKPOINT_PEEK_EVENTS_TOTAL,
			    UVERBS_ATTR_TYPE(u32),
			    UA_MANDATORY));

DECLARE_UVERBS_GLOBAL_METHODS(
	UVERBS_OBJECT_RESTORE,
	&UVERBS_METHOD(UVERBS_METHOD_CHECKPOINT_QUERY_EVENTS),
	&UVERBS_METHOD(UVERBS_METHOD_CHECKPOINT_QUERY_DEFAULT_ASYNC),
	&UVERBS_METHOD(UVERBS_METHOD_CHECKPOINT_PEEK_EVENTS));

const struct uapi_definition uverbs_def_obj_checkpoint[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(UVERBS_OBJECT_RESTORE),
	{},
};
