// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/*
 * Copyright (c) 2026 rxe CRIU migration. All rights reserved.
 *
 * Driver-private RXE_IB_OBJECT_MIGRATE uverbs object: the RXE arm of the
 * CRIU checkpoint and restore choreography. Generic object creation lives
 * in UVERBS_OBJECT_RESTORE; this object carries RXE-private queries and
 * vHCA suspend and resume operations.
 *
 * QUERY_QP and QUERY_CQ are the dump-side counterparts to
 * UVERBS_METHOD_RESTORE_QP and UVERBS_METHOD_RESTORE_CQ.
 */

#include <rdma/uverbs_ioctl.h>
#include <rdma/uverbs_std_types.h>
#include <rdma/uverbs_types.h>
#include <rdma/rxe_user_ioctl_cmds.h>

#include "rxe.h"
#include "rxe_queue.h"
#include "rxe_vhca.h"

#define UVERBS_MODULE_NAME rdma_rxe
#include <rdma/uverbs_named_ioctl.h>

static void rxe_snapshot_qp(struct rxe_qp *qp,
			    struct rxe_restore_qp_req *state)
{
	memset(state, 0, sizeof(*state));
	state->qpn = qp->ibqp.qp_num;
	if (qp->sq.queue->ip)
		state->sq_vm_pgoff = qp->sq.queue->ip->info.offset;
	if (qp->rq.queue && qp->rq.queue->ip)
		state->rq_vm_pgoff = qp->rq.queue->ip->info.offset;
	state->sq_queue_size = qp->sq.queue->ip->info.size;
	if (qp->rq.queue)
		state->rq_queue_size = qp->rq.queue->ip->info.size;
	memcpy(&state->av, &qp->pri_av, sizeof(state->av));
	state->dest_qp_num = qp->attr.dest_qp_num;
	state->qkey = qp->attr.qkey;
	state->sq_psn = qp->attr.sq_psn;
	state->rq_psn = qp->attr.rq_psn;
	state->qp_access_flags = qp->attr.qp_access_flags;
	state->max_rd_atomic = qp->attr.max_rd_atomic;
	state->max_dest_rd_atomic = qp->attr.max_dest_rd_atomic;
	state->pkey_index = qp->attr.pkey_index;
	state->path_mtu = qp->attr.path_mtu;
	state->retry_cnt = qp->attr.retry_cnt;
	state->rnr_retry = qp->attr.rnr_retry;
	state->retry_cnt_left = qp->comp.retry_cnt;
	state->rnr_retry_left = qp->comp.rnr_retry;
	state->min_rnr_timer = qp->attr.min_rnr_timer;
	state->timeout = qp->attr.timeout;
	state->port_num = qp->attr.port_num;
	state->sq_sig_all = qp->sq_sig_type == IB_SIGNAL_ALL_WR;
	state->req_psn = qp->req.psn;
	state->comp_psn = qp->comp.psn;
	state->resp_psn = qp->resp.psn;
	state->resp_msn = qp->resp.msn;
	state->req_wqe_index = qp->req.wqe_index;
	state->ssn = atomic_read(&qp->ssn);
	state->resp_ack_psn = qp->resp.ack_psn;
	state->resp_opcode = qp->resp.opcode;
	state->resp_status = qp->resp.status;
	state->resp_aeth_syndrome = qp->resp.aeth_syndrome;
	state->res_head = qp->resp.res_head;
	state->res_tail = qp->resp.res_tail;
	if (qp->resp.resources && qp->attr.max_dest_rd_atomic)
		state->res_image_bytes = qp->attr.max_dest_rd_atomic *
					 sizeof(struct resp_res);
}

/*
 * RXE freeze drops packets that race with the context gate. Only RC has
 * retransmission and duplicate suppression to recover them safely.
 */
static int rxe_migrate_chk_qp_type(const struct ib_qp *ibqp)
{
	if (ibqp->qp_type == IB_QPT_RC)
		return 0;

	return -EOPNOTSUPP;
}

static int UVERBS_HANDLER(RXE_IB_METHOD_SUSPEND_VHCA)(struct uverbs_attr_bundle *attrs)
{
	struct rxe_pool_elem *elem;
	struct ib_device *ibdev;
	unsigned long index = 0;
	struct rxe_dev *rxe;
	u8 suspend;
	int err;

	err = uverbs_copy_from(&suspend, attrs,
			       RXE_IB_ATTR_SUSPEND_VHCA);
	if (err)
		return err;
	if (suspend > 1)
		return -EINVAL;
	ibdev = uverbs_attr_get_ibdev(attrs);
	if (!ibdev)
		return -ENODEV;
	rxe = to_rdev(ibdev);

	mutex_lock(&rxe->vhca_lock);
	if (suspend) {
		rcu_read_lock();
		for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX,
				    XA_PRESENT); elem;
		     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
					  XA_PRESENT)) {
			struct rxe_ucontext *uc = elem->obj;

			if (uc->restore_mode) {
				rcu_read_unlock();
				mutex_unlock(&rxe->vhca_lock);
				return -EBUSY;
			}
		}
		rcu_read_unlock();
		if (rxe->vhca_source_suspended) {
			mutex_unlock(&rxe->vhca_lock);
			return -EALREADY;
		}
	} else if (!rxe->vhca_source_suspended) {
		mutex_unlock(&rxe->vhca_lock);
		return -EINVAL;
	}

	index = 0;
	rcu_read_lock();
	for (elem = xa_find(&rxe->qp_pool.xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&rxe->qp_pool.xa, &index, ULONG_MAX,
				  XA_PRESENT)) {
		struct rxe_qp *qp = elem->obj;

		if (!kref_get_unless_zero(&elem->ref_cnt))
			continue;
		rcu_read_unlock();
		if (qp->is_user) {
			if (suspend)
				rxe_qp_pause(qp);
			else
				rxe_qp_resume(qp);
		}
		rxe_put(qp);
		rcu_read_lock();
	}
	rcu_read_unlock();

	rxe->vhca_source_suspended = suspend;
	mutex_unlock(&rxe->vhca_lock);
	return 0;
}

static int UVERBS_HANDLER(RXE_IB_METHOD_QUERY_QP)(
	struct uverbs_attr_bundle *attrs)
{
	struct rxe_restore_qp_req blob = {};
	struct ib_uobject *uobject;
	struct ib_qp *ibqp;
	u64 user_handle;
	struct rxe_qp *qp;
	int err;

	ibqp = uverbs_attr_get_obj(attrs, RXE_IB_ATTR_QUERY_QP_HANDLE);
	if (IS_ERR(ibqp))
		return PTR_ERR(ibqp);

	err = rxe_migrate_chk_qp_type(ibqp);
	if (err)
		return err;

	qp = to_rqp(ibqp);
	uobject = uverbs_attr_get_uobject(attrs, RXE_IB_ATTR_QUERY_QP_HANDLE);

	/* No user-side wire state to emit for kernel QPs. */
	if (!qp->is_user || !qp->sq.queue || !qp->sq.queue->ip ||
	    (!qp->srq && (!qp->rq.queue || !qp->rq.queue->ip)))
		return -ENXIO;

	rxe_snapshot_qp(qp, &blob);

	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_QP_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;

	/*
	 * The async-event cookie the source's ibv_create_qp recorded on
	 * the QP uobject. Not standard-queryable, so CRIU must preserve it
	 * through the kernel-sourced dump.
	 */
	user_handle = ib_qp_user_handle(ibqp);
	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE,
			     &user_handle, sizeof(user_handle));
	if (err)
		return err;

	qp->migration_state = blob;
	qp->migration_uobject_handle = uobject->id;
	qp->migration_captured = true;
	return 0;
}

static int UVERBS_HANDLER(RXE_IB_METHOD_QUERY_CQ)(
	struct uverbs_attr_bundle *attrs)
{
	struct rxe_query_cq_resp blob = {};
	struct ib_uobject *uobject;
	struct rxe_cq *cq;
	struct ib_cq *ibcq;
	int err;

	ibcq = uverbs_attr_get_obj(attrs, RXE_IB_ATTR_QUERY_CQ_HANDLE);
	if (IS_ERR(ibcq))
		return PTR_ERR(ibcq);

	cq = to_rcq(ibcq);
	uobject = uverbs_attr_get_uobject(attrs, RXE_IB_ATTR_QUERY_CQ_HANDLE);

	/* Kernel-mode CQs have no user mmap ring to identify. */
	if (!cq->is_user || !cq->queue || !cq->queue->ip)
		return -ENXIO;

	blob.vm_pgoff = cq->queue->ip->info.offset;
	blob.cqe      = ibcq->cqe;
	blob.queue_size = cq->queue->ip->info.size;
	spin_lock_irq(&cq->cq_lock);
	blob.notify = cq->notify;
	spin_unlock_irq(&cq->cq_lock);
	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_CQ_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;

	cq->migration_uobject_handle = uobject->id;
	cq->migration_captured = true;
	return 0;
}

static int rxe_query_emit_ring(struct uverbs_attr_bundle *attrs, u16 attr_id,
			       const struct rxe_queue *q,
			       u32 producer, u32 consumer)
{
	u32 count = (producer - consumer) & q->index_mask;
	size_t bytes = (size_t)count << q->log2_elem_size;
	int user_len, ret;
	void *tmp;

	if (!uverbs_attr_is_valid(attrs, attr_id) || bytes == 0)
		return 0;

	user_len = uverbs_attr_get_len(attrs, attr_id);
	if (user_len < 0)
		return 0;
	if ((u32)user_len < bytes)
		return -ENOSPC;

	tmp = kvmalloc(bytes, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	ret = queue_inflight_capture(q, producer, consumer, tmp, bytes);
	if (ret >= 0)
		ret = uverbs_copy_to(attrs, attr_id, tmp, bytes);

	kvfree(tmp);
	return ret;
}

/*
 * QUERY_SRQ: a basic user SRQ's ring offset, size, limit and cursors, and
 * optionally the receives posted but not yet consumed. The responder
 * consumes WQEs and clears the limit under consumer_lock, so the snapshot
 * is taken under it; the producer is the dumpee's, which is stopped. An
 * SRQ-fed QP's responder may also hold a copy of one consumed WQE for a
 * message still arriving; that copy belongs to the QP, not the SRQ.
 */
static int UVERBS_HANDLER(RXE_IB_METHOD_QUERY_SRQ)(
	struct uverbs_attr_bundle *attrs)
{
	struct rxe_restore_srq_req blob = {};
	struct ib_srq *ibsrq;
	struct rxe_queue *q;
	struct rxe_srq *srq;
	u64 user_handle;
	int err;

	ibsrq = uverbs_attr_get_obj(attrs, RXE_IB_ATTR_QUERY_SRQ_HANDLE);
	if (IS_ERR(ibsrq))
		return PTR_ERR(ibsrq);
	if (ibsrq->srq_type != IB_SRQT_BASIC)
		return -EOPNOTSUPP;

	srq = to_rsrq(ibsrq);
	q = srq->rq.queue;
	if (!q || !q->ip || !ibsrq->uobject)
		return -ENXIO;
	if (srq->error)
		return -EIO;

	blob.vm_pgoff = q->ip->info.offset;
	blob.max_wr = srq->rq.max_wr;
	blob.max_sge = srq->rq.max_sge;

	spin_lock_irq(&srq->rq.consumer_lock);
	blob.limit = srq->limit;
	blob.producer = queue_get_producer(q, q->type);
	blob.consumer = queue_get_consumer(q, q->type);
	spin_unlock_irq(&srq->rq.consumer_lock);

	blob.wqe_image_bytes = ((blob.producer - blob.consumer) & q->index_mask)
			       << q->log2_elem_size;

	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;

	user_handle = ib_srq_user_handle(ibsrq);
	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE,
			     &user_handle, sizeof(user_handle));
	if (err)
		return err;

	return rxe_query_emit_ring(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE,
				   q, blob.producer, blob.consumer);
}

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_SUSPEND_VHCA,
			    UVERBS_ATTR_PTR_IN(RXE_IB_ATTR_SUSPEND_VHCA,
					       UVERBS_ATTR_TYPE(u8),
					       UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(
	RXE_IB_METHOD_QUERY_QP,
	UVERBS_ATTR_IDR(RXE_IB_ATTR_QUERY_QP_HANDLE,
			UVERBS_OBJECT_QP,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_QP_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct rxe_restore_qp_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE,
			    UVERBS_ATTR_TYPE(u64),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_QP_RESP_RQ_IMAGE,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL));

DECLARE_UVERBS_NAMED_METHOD(
	RXE_IB_METHOD_QUERY_CQ,
	UVERBS_ATTR_IDR(RXE_IB_ATTR_QUERY_CQ_HANDLE,
			UVERBS_OBJECT_CQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_CQ_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct rxe_query_cq_resp),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_CQ_RESP_CQE_IMAGE,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL));

DECLARE_UVERBS_NAMED_METHOD(
	RXE_IB_METHOD_QUERY_SRQ,
	UVERBS_ATTR_IDR(RXE_IB_ATTR_QUERY_SRQ_HANDLE,
			UVERBS_OBJECT_SRQ,
			UVERBS_ACCESS_READ,
			UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB,
			    UVERBS_ATTR_TYPE(struct rxe_restore_srq_req),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE,
			    UVERBS_ATTR_TYPE(u64),
			    UA_MANDATORY),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE,
			    UVERBS_ATTR_MIN_SIZE(0),
			    UA_OPTIONAL));

DECLARE_UVERBS_GLOBAL_METHODS(
	RXE_IB_OBJECT_MIGRATE,
	&UVERBS_METHOD(RXE_IB_METHOD_SUSPEND_VHCA),
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_QP),
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_CQ),
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_SRQ));

const struct uapi_definition rxe_migrate_defs[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(RXE_IB_OBJECT_MIGRATE),
	{},
};
