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

/*
 * Emit one optional ring image attr, shipping only the in-flight
 * [consumer, producer) subspan rather than the whole ring. @producer /
 * @consumer are the caller's coherent cursor snapshot; the emitted image
 * agrees byte-for-byte with the cursors carried in the resp blob. A level
 * ring (or a dumper that didn't ask for the attr) is a no-op; a
 * provided-but-too-small buffer is a hard error. Linearizing the live
 * subspan keeps a default ib_send_bw ring under the u16 uverbs attr
 * length that a whole-ring blit would overflow.
 */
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
 * Emit one optional fixed-length image attr verbatim (no ring cursors).
 * Used for the responder-resources array, which is a plain
 * max_dest_rd_atomic-entry table, not a producer/consumer ring. Same
 * optional / too-small-is-fatal contract as rxe_query_emit_ring().
 */
static int rxe_query_emit_image(struct uverbs_attr_bundle *attrs, u16 attr_id,
				const void *data, u32 len)
{
	int user_len;

	if (!uverbs_attr_is_valid(attrs, attr_id) || len == 0)
		return 0;

	user_len = uverbs_attr_get_len(attrs, attr_id);
	if (user_len < 0)
		return 0;
	if ((u32)user_len < len)
		return -ENOSPC;

	return uverbs_copy_to(attrs, attr_id, data, len);
}

static int UVERBS_HANDLER(RXE_IB_METHOD_QUERY_QP)(
	struct uverbs_attr_bundle *attrs)
{
	struct rxe_restore_qp_req blob = {};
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

	/* No user-side wire state to emit for kernel QPs. */
	if (!qp->is_user || !qp->sq.queue)
		return -ENXIO;

	/* Identity + ring mmap offsets. */
	blob.qpn = ibqp->qp_num;
	if (qp->sq.queue->ip)
		blob.sq_vm_pgoff = qp->sq.queue->ip->info.offset;
	if (qp->rq.queue && qp->rq.queue->ip)
		blob.rq_vm_pgoff = qp->rq.queue->ip->info.offset;

	/* ib_qp_attr-class wire state. */
	memcpy(&blob.av, &qp->pri_av, sizeof(blob.av));
	blob.dest_qp_num	= qp->attr.dest_qp_num;
	blob.qkey		= qp->attr.qkey;
	blob.sq_psn		= qp->attr.sq_psn;
	blob.rq_psn		= qp->attr.rq_psn;
	blob.qp_access_flags	= qp->attr.qp_access_flags;
	blob.max_rd_atomic	= qp->attr.max_rd_atomic;
	blob.max_dest_rd_atomic = qp->attr.max_dest_rd_atomic;
	blob.pkey_index		= qp->attr.pkey_index;
	blob.path_mtu		= qp->attr.path_mtu;
	blob.retry_cnt		= qp->attr.retry_cnt;
	blob.rnr_retry		= qp->attr.rnr_retry;
	blob.min_rnr_timer	= qp->attr.min_rnr_timer;
	blob.timeout		= qp->attr.timeout;
	blob.port_num		= qp->attr.port_num;
	blob.sq_sig_all		= (qp->sq_sig_type == IB_SIGNAL_ALL_WR) ? 1 : 0;

	/* Live cursors ib_modify_qp cannot express. */
	blob.req_psn		= qp->req.psn;
	blob.comp_psn		= qp->comp.psn;
	blob.resp_psn		= qp->resp.psn;
	blob.resp_msn		= qp->resp.msn;
	blob.req_wqe_index	= qp->req.wqe_index;
	blob.ssn		= atomic_read(&qp->ssn);

	/*
	 * In-flight SQ/RQ rings: the cursors locate the live
	 * [consumer, producer) work and {sq,rq}_image_bytes is that subspan's
	 * byte length (0 for a drained ring, where producer == consumer). An
	 * SRQ-fed QP has no private receive queue, so its RQ cursors stay
	 * zero. The responder scalars + resources array below carry the RC
	 * duplicate-read / atomic replay state. All these stay zero for a
	 * drained QP, so the drained dump path is unchanged.
	 */
	blob.sq_producer = queue_get_producer(qp->sq.queue, qp->sq.queue->type);
	blob.sq_consumer = queue_get_consumer(qp->sq.queue, qp->sq.queue->type);
	blob.sq_image_bytes = ((blob.sq_producer - blob.sq_consumer) &
			       qp->sq.queue->index_mask)
			      << qp->sq.queue->log2_elem_size;

	if (qp->rq.queue && !qp->srq) {
		blob.rq_producer = queue_get_producer(qp->rq.queue,
						      qp->rq.queue->type);
		blob.rq_consumer = queue_get_consumer(qp->rq.queue,
						      qp->rq.queue->type);
		blob.rq_image_bytes = ((blob.rq_producer - blob.rq_consumer) &
				       qp->rq.queue->index_mask)
				      << qp->rq.queue->log2_elem_size;
	}

	blob.resp_ack_psn	= qp->resp.ack_psn;
	blob.resp_opcode	= qp->resp.opcode;
	blob.resp_status	= qp->resp.status;
	blob.resp_aeth_syndrome	= qp->resp.aeth_syndrome;
	blob.res_head		= qp->resp.res_head;
	blob.res_tail		= qp->resp.res_tail;
	if (qp->resp.resources && qp->attr.max_dest_rd_atomic)
		blob.res_image_bytes = qp->attr.max_dest_rd_atomic *
				       sizeof(struct resp_res);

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

	/*
	 * In-flight images (optional PTR_OUT attrs): the live SQ/RQ ring
	 * subspans and the responder-resources array, round-tripped opaquely
	 * into the RESTORE_QP UHW_IN tail. Each is a no-op when its byte
	 * count is zero (drained) or the dumper didn't request the attr.
	 */
	err = rxe_query_emit_ring(attrs, RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE,
				  qp->sq.queue, blob.sq_producer,
				  blob.sq_consumer);
	if (err)
		return err;

	if (qp->rq.queue && !qp->srq) {
		err = rxe_query_emit_ring(attrs,
					  RXE_IB_ATTR_QUERY_QP_RESP_RQ_IMAGE,
					  qp->rq.queue, blob.rq_producer,
					  blob.rq_consumer);
		if (err)
			return err;
	}

	return rxe_query_emit_image(attrs, RXE_IB_ATTR_QUERY_QP_RESP_RES,
				    qp->resp.resources, blob.res_image_bytes);
}

static int UVERBS_HANDLER(RXE_IB_METHOD_QUERY_CQ)(
	struct uverbs_attr_bundle *attrs)
{
	struct rxe_query_cq_resp blob = {};
	struct rxe_cq *cq;
	struct ib_cq *ibcq;
	int err;

	ibcq = uverbs_attr_get_obj(attrs, RXE_IB_ATTR_QUERY_CQ_HANDLE);
	if (IS_ERR(ibcq))
		return PTR_ERR(ibcq);

	cq = to_rcq(ibcq);

	/* Kernel-mode CQs have no user mmap ring to round-trip. */
	if (!cq->is_user || !cq->queue || !cq->queue->ip)
		return -ENXIO;

	blob.vm_pgoff = cq->queue->ip->info.offset;
	blob.cqe      = ibcq->cqe;

	/*
	 * Snapshot the producer/consumer cursors coherently. cq_lock is an
	 * irqsave spinlock and the copy_to_user / image emit below fault to
	 * userspace and can sleep, so take it only long enough to read the
	 * two cursors, then drop it. In the real CRIU flow the dumpee is
	 * stopped and its feeding QPs are frozen, so the ring is quiescent
	 * and the post-drop image read is stable; the lock just closes a
	 * cross-context producer race.
	 */
	spin_lock_irq(&cq->cq_lock);
	blob.producer = queue_get_producer(cq->queue, cq->queue->type);
	blob.consumer = queue_get_consumer(cq->queue, cq->queue->type);
	spin_unlock_irq(&cq->cq_lock);

	/*
	 * cqe_image_bytes is the in-flight [consumer, producer) subspan
	 * (unreaped completions), not the whole ring: the whole ring
	 * overflows the u16 uverbs attr length for any non-trivial CQ.
	 */
	blob.cqe_image_bytes = ((blob.producer - blob.consumer) &
				cq->queue->index_mask)
			       << cq->queue->log2_elem_size;

	err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_CQ_RESP_BLOB,
			     &blob, sizeof(blob));
	if (err)
		return err;

	return rxe_query_emit_ring(attrs, RXE_IB_ATTR_QUERY_CQ_RESP_CQE_IMAGE,
				   cq->queue, blob.producer, blob.consumer);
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
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_QP_RESP_RES,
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
