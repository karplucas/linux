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

#include <linux/fs.h>
#include <rdma/uverbs_ioctl.h>
#include <rdma/uverbs_std_types.h>
#include <rdma/uverbs_types.h>
#include <rdma/rxe_user_ioctl_cmds.h>

#include "rxe.h"
#include "rxe_queue.h"
#include "rxe_vhca.h"

#define UVERBS_MODULE_NAME rdma_rxe
#include <rdma/uverbs_named_ioctl.h>

#define RXE_VHCA_MAX_IMAGE_LENGTH	SZ_1G

enum rxe_vhca_stream_mode {
	RXE_VHCA_STREAM_SAVE,
	RXE_VHCA_STREAM_LOAD,
};

struct rxe_vhca_stream {
	struct ib_uobject uobject;
	struct mutex lock; /* protects stream state and contents */
	struct rxe_dev *rxe;
	void *data;
	size_t length;
	size_t written;
	enum rxe_vhca_stream_mode mode;
	bool committed;
};

bool rxe_vhca_qp_can_snapshot(const struct rxe_qp *qp)
{
	/*
	 * The image carries replay slots, but not an active resource or its
	 * request packet. A failed READ reply can leave the active slot set
	 * after the task drains.
	 */
	return qp->dp_frozen && !qp->resp.res &&
	       (!qp->attr.max_dest_rd_atomic || qp->resp.resources);
}

static int rxe_snapshot_receive(struct rxe_vhca_recv *recv, struct rxe_qp *qp)
{
	const struct rxe_recv_wqe *wqe = qp->resp.wqe;
	unsigned int i;

	if (!(rxe_resp_mid_message(qp->resp.opcode) & RXE_SEND_MASK))
		return 0;
	if (!wqe || wqe->dma.num_sge > ARRAY_SIZE(recv->sge))
		return -EAGAIN;

	recv->wr_id = cpu_to_le64(wqe->wr_id);
	recv->length = cpu_to_le32(wqe->dma.length);
	recv->resid = cpu_to_le32(wqe->dma.resid);
	recv->cur_sge = cpu_to_le32(wqe->dma.cur_sge);
	recv->num_sge = cpu_to_le32(wqe->dma.num_sge);
	recv->sge_offset = cpu_to_le32(wqe->dma.sge_offset);
	for (i = 0; i < wqe->dma.num_sge; i++) {
		recv->sge[i].addr = cpu_to_le64(wqe->dma.sge[i].addr);
		recv->sge[i].length = cpu_to_le32(wqe->dma.sge[i].length);
		recv->sge[i].lkey = cpu_to_le32(wqe->dma.sge[i].lkey);
	}
	return 0;
}

static void rxe_snapshot_queue(struct rxe_vhca_queue *desc, const struct rxe_queue *q)
{
	desc->offset = cpu_to_le64(q->ip->info.offset);
	desc->index_mask = cpu_to_le32(q->index_mask);
	desc->elem_size = cpu_to_le32(q->elem_size);
	desc->log2_elem_size = cpu_to_le32(q->log2_elem_size);
	desc->map_size = cpu_to_le32(q->ip->info.size);
}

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

static int rxe_vhca_build_context_image(struct rxe_dev *rxe, void **data, size_t *length)
{
	struct rxe_vhca_context_header context = {};
	struct rxe_vhca_writer writer;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;
	size_t image_length;
	size_t cq_image_length, srq_image_length;
	size_t qp_image_length = 0;
	u32 context_count = 0;
	u32 cq_count = 0, srq_count = 0;
	void *image;
	int err;

	mutex_lock(&rxe->vhca_lock);
	if (!rxe->vhca_source_suspended) {
		err = -EAGAIN;
		goto out_unlock;
	}
	rcu_read_lock();
	for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
				  XA_PRESENT)) {
		struct rxe_ucontext *uc = elem->obj;

		if (!uc->migration_registered) {
			err = -EINVAL;
			goto out_rcu;
		}
		{
			struct rxe_pool_elem *cq_elem;
			unsigned long cq_index = 0;

			for (cq_elem = xa_find(&rxe->cq_pool.xa, &cq_index,
					       ULONG_MAX, XA_PRESENT);
			     cq_elem;
			     cq_elem = xa_find_after(&rxe->cq_pool.xa, &cq_index,
						     ULONG_MAX, XA_PRESENT)) {
				struct rxe_cq *cq = cq_elem->obj;

				if (ib_cq_ucontext(&cq->ibcq) != &uc->ibuc)
					continue;
				if (!cq->migration_captured) {
					err = -EINVAL;
					goto out_rcu;
				}
				cq_count++;
			}
		}
		{
			struct rxe_pool_elem *srq_elem;
			unsigned long srq_index;

			xa_for_each(&rxe->srq_pool.xa, srq_index, srq_elem) {
				struct rxe_srq *srq = srq_elem->obj;

				if (ib_srq_ucontext(&srq->ibsrq) == &uc->ibuc &&
				    srq->migration_captured)
					srq_count++;
			}
		}
		{
			struct rxe_pool_elem *qp_elem;
			unsigned long qp_index = 0;

			for (qp_elem = xa_find(&rxe->qp_pool.xa, &qp_index,
					       ULONG_MAX, XA_PRESENT);
			     qp_elem;
			     qp_elem = xa_find_after(&rxe->qp_pool.xa, &qp_index,
						     ULONG_MAX, XA_PRESENT)) {
				struct rxe_qp *qp = qp_elem->obj;
				size_t resource_length;
				size_t qp_length;

				if (ib_qp_ucontext(&qp->ibqp) != &uc->ibuc)
					continue;
				if (!qp->migration_captured) {
					err = -EINVAL;
					goto out_rcu;
				}
				resource_length = sizeof(struct rxe_vhca_record_header) +
						  sizeof(struct rxe_vhca_resp_resource);
				if (check_mul_overflow((size_t)qp->attr.max_dest_rd_atomic,
						       resource_length, &qp_length) ||
				    check_add_overflow(qp_length,
						       sizeof(struct rxe_vhca_record_header) +
						       sizeof(struct rxe_vhca_qp),
						       &qp_length) ||
				    check_add_overflow(qp_image_length, qp_length,
						       &qp_image_length)) {
					err = -EOVERFLOW;
					goto out_rcu;
				}
			}
		}
		context_count++;
	}
	rcu_read_unlock();

	if (!context_count) {
		err = -ENODATA;
		goto out_unlock;
	}
	if (check_mul_overflow((size_t)cq_count,
			       sizeof(struct rxe_vhca_record_header) +
			       sizeof(struct rxe_vhca_cq),
			       &cq_image_length) ||
	    check_mul_overflow((size_t)context_count,
			       sizeof(struct rxe_vhca_record_header) +
			       sizeof(context), &image_length) ||
	    check_add_overflow(image_length,
			       sizeof(struct rxe_vhca_image_header),
			       &image_length) ||
	    check_mul_overflow((size_t)srq_count,
			       sizeof(struct rxe_vhca_record_header) +
			       sizeof(struct rxe_vhca_srq), &srq_image_length) ||
	    check_add_overflow(image_length, srq_image_length, &image_length) ||
	    check_add_overflow(image_length, cq_image_length, &image_length) ||
	    check_add_overflow(image_length, qp_image_length, &image_length)) {
		err = -EOVERFLOW;
		goto out_unlock;
	}

	image = kvmalloc(image_length, GFP_KERNEL);
	if (!image) {
		err = -ENOMEM;
		goto out_unlock;
	}
	err = rxe_vhca_writer_init(&writer, image, image_length);
	if (err)
		goto out_free;

	index = 0;
	rcu_read_lock();
	for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
				  XA_PRESENT)) {
		struct rxe_ucontext *uc = elem->obj;
		struct rxe_pool_elem *cq_elem;
		unsigned long cq_index = 0;
		u32 uc_cq_count = 0;
		struct rxe_pool_elem *qp_elem;
		unsigned long qp_index = 0;
		u32 uc_qp_count = 0;
		struct rxe_pool_elem *srq_elem;
		unsigned long srq_index;
		u32 uc_srq_count = 0;

		for (cq_elem = xa_find(&rxe->cq_pool.xa, &cq_index, ULONG_MAX,
				       XA_PRESENT);
		     cq_elem;
		     cq_elem = xa_find_after(&rxe->cq_pool.xa, &cq_index,
					     ULONG_MAX, XA_PRESENT)) {
			struct rxe_cq *cq = cq_elem->obj;

			if (ib_cq_ucontext(&cq->ibcq) == &uc->ibuc &&
			    cq->migration_captured)
				uc_cq_count++;
		}
		for (qp_elem = xa_find(&rxe->qp_pool.xa, &qp_index, ULONG_MAX,
				       XA_PRESENT);
		     qp_elem;
		     qp_elem = xa_find_after(&rxe->qp_pool.xa, &qp_index,
					     ULONG_MAX, XA_PRESENT)) {
			struct rxe_qp *qp = qp_elem->obj;

			if (ib_qp_ucontext(&qp->ibqp) == &uc->ibuc &&
			    qp->migration_captured)
				uc_qp_count++;
		}

		xa_for_each(&rxe->srq_pool.xa, srq_index, srq_elem) {
			struct rxe_srq *srq = srq_elem->obj;

			if (ib_srq_ucontext(&srq->ibsrq) == &uc->ibuc &&
			    srq->migration_captured)
				uc_srq_count++;
		}

		context.srq_count = cpu_to_le32(uc_srq_count);
		context.ufile_id = cpu_to_le32(uc->migration_ufile_id);
		context.cq_count = cpu_to_le32(uc_cq_count);
		context.qp_count = cpu_to_le32(uc_qp_count);
		err = rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					    &context, sizeof(context));
		if (err)
			goto out_free_rcu;

		cq_index = 0;
		for (cq_elem = xa_find(&rxe->cq_pool.xa, &cq_index, ULONG_MAX,
				       XA_PRESENT);
		     cq_elem;
		     cq_elem = xa_find_after(&rxe->cq_pool.xa, &cq_index,
					     ULONG_MAX, XA_PRESENT)) {
			struct rxe_vhca_cq image_cq = {};
			struct rxe_cq *cq = cq_elem->obj;

			if (ib_cq_ucontext(&cq->ibcq) != &uc->ibuc ||
			    !cq->migration_captured)
				continue;
			image_cq.uobject_handle =
				cpu_to_le32(cq->migration_uobject_handle);
			spin_lock_irq(&cq->cq_lock);
			rxe_snapshot_queue(&image_cq.queue, cq->queue);
			image_cq.notify = cpu_to_le32(cq->notify);
			spin_unlock_irq(&cq->cq_lock);
			err = rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CQ,
						    0, &image_cq,
						    sizeof(image_cq));
			if (err)
				goto out_free_rcu;
		}

		xa_for_each(&rxe->srq_pool.xa, srq_index, srq_elem) {
			struct rxe_vhca_srq image_srq = {};
			struct rxe_srq *srq = srq_elem->obj;

			if (ib_srq_ucontext(&srq->ibsrq) != &uc->ibuc ||
			    !srq->migration_captured)
				continue;
			image_srq.uobject_handle = cpu_to_le32(srq->migration_uobject_handle);
			spin_lock_irq(&srq->rq.consumer_lock);
			rxe_snapshot_queue(&image_srq.queue, srq->rq.queue);
			image_srq.limit = cpu_to_le32(srq->limit);
			spin_unlock_irq(&srq->rq.consumer_lock);
			err = rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_SRQ, 0,
						    &image_srq, sizeof(image_srq));
			if (err)
				goto out_free_rcu;
		}

		qp_index = 0;
		for (qp_elem = xa_find(&rxe->qp_pool.xa, &qp_index, ULONG_MAX,
				       XA_PRESENT);
		     qp_elem;
		     qp_elem = xa_find_after(&rxe->qp_pool.xa, &qp_index,
					     ULONG_MAX, XA_PRESENT)) {
			struct rxe_vhca_qp image_qp = {};
			struct rxe_qp *qp = qp_elem->obj;
			u32 i;

			if (ib_qp_ucontext(&qp->ibqp) != &uc->ibuc ||
			    !qp->migration_captured)
				continue;

			if (!rxe_vhca_qp_can_snapshot(qp)) {
				err = -EAGAIN;
				goto out_free_rcu;
			}
			image_qp.header.uobject_handle =
				cpu_to_le32(qp->migration_uobject_handle);
			image_qp.header.resp_resource_count =
				cpu_to_le32(qp->attr.max_dest_rd_atomic);
			err = rxe_snapshot_receive(&image_qp.recv, qp);
			if (err)
				goto out_free_rcu;
			rxe_snapshot_queue(&image_qp.header.sq, qp->sq.queue);
			if (!qp->srq)
				rxe_snapshot_queue(&image_qp.header.rq, qp->rq.queue);
			rxe_snapshot_qp(qp, &qp->migration_state);
			err = rxe_vhca_encode_qp_state(&image_qp.state,
						       &qp->migration_state);
			if (err)
				goto out_free_rcu;
			image_qp.state.resp_va = cpu_to_le64(qp->resp.va);
			image_qp.state.resp_offset = cpu_to_le64(qp->resp.offset);
			image_qp.state.resp_resid = cpu_to_le32(qp->resp.resid);
			image_qp.state.resp_rkey = cpu_to_le32(qp->resp.rkey);
			image_qp.state.resp_length = cpu_to_le32(qp->resp.length);
			if (timer_pending(&qp->retrans_timer)) {
				unsigned long remaining = 0;

				if (time_after(qp->retrans_timer.expires, jiffies))
					remaining = qp->retrans_timer.expires - jiffies;
				image_qp.state.retrans_pending = 1;
				image_qp.state.retrans_remaining_ns =
					cpu_to_le64(jiffies_to_nsecs(remaining));
			}
			if (timer_pending(&qp->rnr_nak_timer)) {
				unsigned long remaining = 0;

				if (time_after(qp->rnr_nak_timer.expires, jiffies))
					remaining = qp->rnr_nak_timer.expires - jiffies;
				image_qp.state.rnr_pending = 1;
				image_qp.state.rnr_remaining_ns =
					cpu_to_le64(jiffies_to_nsecs(remaining));
			}
			err = rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_QP, 0,
						    &image_qp,
						    sizeof(image_qp));
			if (err)
				goto out_free_rcu;
			for (i = 0; i < qp->attr.max_dest_rd_atomic; i++) {
				struct rxe_vhca_resp_resource resource;
				struct resp_res *resp_resource;
				u32 type = RXE_VHCA_RECORD_RESP_RESOURCE;

				resp_resource = &qp->resp.resources[i];
				err = rxe_vhca_encode_resp_resource(&resource, i, resp_resource);
				if (err)
					goto out_free_rcu;
				err = rxe_vhca_write_record(&writer, type, 0, &resource,
							    sizeof(resource));
				if (err)
					goto out_free_rcu;
			}
		}
	}
	rcu_read_unlock();

	*data = image;
	*length = writer.length;
	mutex_unlock(&rxe->vhca_lock);
	return 0;

out_free_rcu:
	rcu_read_unlock();
out_free:
	kvfree(image);
out_unlock:
	mutex_unlock(&rxe->vhca_lock);
	return err;
out_rcu:
	rcu_read_unlock();
	goto out_unlock;
}

static ssize_t rxe_vhca_stream_read(struct file *file, char __user *buffer,
				    size_t length, loff_t *offset)
{
	struct ib_uobject *uobject = file->private_data;
	struct rxe_vhca_stream *stream;

	if (!uobject)
		return -EBADF;

	stream = container_of(uobject, struct rxe_vhca_stream, uobject);
	if (stream->mode != RXE_VHCA_STREAM_SAVE)
		return -EBADF;

	return simple_read_from_buffer(buffer, length, offset, stream->data,
				       stream->length);
}

static ssize_t rxe_vhca_stream_write(struct file *file,
				     const char __user *buffer, size_t length,
				     loff_t *offset)
{
	struct ib_uobject *uobject = file->private_data;
	struct rxe_vhca_stream *stream;
	ssize_t ret;

	if (!uobject)
		return -EBADF;

	stream = container_of(uobject, struct rxe_vhca_stream, uobject);
	if (stream->mode != RXE_VHCA_STREAM_LOAD)
		return -EBADF;

	mutex_lock(&stream->lock);
	if (stream->committed) {
		ret = -EBUSY;
		goto out;
	}
	if (*offset != stream->written) {
		ret = -ESPIPE;
		goto out;
	}
	if (length > stream->length - stream->written) {
		ret = -EFBIG;
		goto out;
	}
	if (copy_from_user((u8 *)stream->data + stream->written, buffer,
			   length)) {
		ret = -EFAULT;
		goto out;
	}

	stream->written += length;
	*offset += length;
	ret = length;
out:
	mutex_unlock(&stream->lock);
	return ret;
}

static const struct file_operations rxe_vhca_stream_fops = {
	.owner = THIS_MODULE,
	.read = rxe_vhca_stream_read,
	.write = rxe_vhca_stream_write,
	.llseek = noop_llseek,
	.release = uverbs_uobject_fd_release,
};

static void rxe_vhca_stream_destroy(struct ib_uobject *uobject,
				    enum rdma_remove_reason why)
{
	struct rxe_vhca_stream *stream =
		container_of(uobject, struct rxe_vhca_stream, uobject);

	kvfree(stream->data);
	mutex_destroy(&stream->lock);
}

static int
UVERBS_HANDLER(RXE_IB_METHOD_CREATE_SAVE_FD)(struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *uobject;
	struct rxe_vhca_stream *stream;
	struct ib_device *ibdev;
	const u16 handle_attr = RXE_IB_ATTR_CREATE_SAVE_FD_HANDLE;
	int err;

	ibdev = uverbs_attr_get_ibdev(attrs);
	if (!ibdev)
		return -ENODEV;

	uobject = uverbs_attr_get_uobject(attrs, handle_attr);
	stream = container_of(uobject, struct rxe_vhca_stream, uobject);
	err = rxe_vhca_build_context_image(to_rdev(ibdev), &stream->data,
					   &stream->length);
	if (err)
		return err;

	mutex_init(&stream->lock);
	stream->rxe = to_rdev(ibdev);
	stream->mode = RXE_VHCA_STREAM_SAVE;
	uverbs_finalize_uobj_create(attrs, RXE_IB_ATTR_CREATE_SAVE_FD_HANDLE);

	return 0;
}

static int
UVERBS_HANDLER(RXE_IB_METHOD_REGISTER_CONTEXT)(struct uverbs_attr_bundle *attrs)
{
	struct ib_ucontext *ucontext = ib_uverbs_get_ucontext(attrs);
	struct rxe_ucontext *uc;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;
	struct rxe_dev *rxe;
	u32 ufile_id;
	int err;

	if (IS_ERR(ucontext))
		return PTR_ERR(ucontext);
	err = uverbs_copy_from(&ufile_id, attrs,
			       RXE_IB_ATTR_REGISTER_CONTEXT_UFILE_ID);
	if (err)
		return err;
	if (!ufile_id)
		return -EINVAL;

	uc = to_ruc(ucontext);
	if (uc->restore_mode)
		return -EINVAL;
	rxe = to_rdev(ucontext->device);
	mutex_lock(&rxe->vhca_lock);
	rcu_read_lock();
	for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
				  XA_PRESENT)) {
		struct rxe_ucontext *other = elem->obj;

		if (other != uc && other->migration_registered &&
		    other->migration_ufile_id == ufile_id) {
			err = -EEXIST;
			goto out_rcu;
		}
	}
	rcu_read_unlock();
	if (uc->migration_registered && uc->migration_ufile_id != ufile_id) {
		err = -EALREADY;
	} else {
		uc->migration_ufile_id = ufile_id;
		uc->migration_registered = true;
		err = 0;
	}
	mutex_unlock(&rxe->vhca_lock);

	return err;
out_rcu:
	rcu_read_unlock();
	mutex_unlock(&rxe->vhca_lock);
	return err;
}

static int
UVERBS_HANDLER(RXE_IB_METHOD_CREATE_LOAD_FD)(struct uverbs_attr_bundle *attrs)
{
	struct ib_uobject *uobject;
	struct rxe_vhca_stream *stream;
	struct ib_device *ibdev;
	const u16 handle_attr = RXE_IB_ATTR_CREATE_LOAD_FD_HANDLE;
	u64 length;
	int err;

	err = uverbs_copy_from(&length, attrs,
			       RXE_IB_ATTR_CREATE_LOAD_FD_LENGTH);
	if (err)
		return err == -EINVAL ? -EMSGSIZE : err;
	if (length < sizeof(struct rxe_vhca_image_header))
		return -ENODATA;
	if (length > RXE_VHCA_MAX_IMAGE_LENGTH)
		return -E2BIG;
	if (length > SIZE_MAX)
		return -EOVERFLOW;

	ibdev = uverbs_attr_get_ibdev(attrs);
	if (!ibdev)
		return -ENODEV;

	uobject = uverbs_attr_get_uobject(attrs, handle_attr);
	stream = container_of(uobject, struct rxe_vhca_stream, uobject);
	stream->data = kvzalloc(length, GFP_KERNEL);
	if (!stream->data)
		return -ENOMEM;

	mutex_init(&stream->lock);
	stream->rxe = to_rdev(ibdev);
	stream->length = length;
	stream->mode = RXE_VHCA_STREAM_LOAD;
	uverbs_finalize_uobj_create(attrs, RXE_IB_ATTR_CREATE_LOAD_FD_HANDLE);

	return 0;
}

static int rxe_vhca_bind_preloaded_contexts(struct rxe_dev *rxe)
{
	struct rxe_pool_elem *elem;
	unsigned long index = 0;
	int err = 0;

	rcu_read_lock();
	for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
				  XA_PRESENT)) {
		struct rxe_ucontext *uc = elem->obj;

		if (!uc->restore_mode) {
			err = -EBUSY;
			break;
		}
		err = rxe_vhca_bind_context(rxe, uc);
		if (err)
			break;
		uc->restore_bound = true;
	}
	if (err) {
		index = 0;
		for (elem = xa_find(&rxe->uc_pool.xa, &index, ULONG_MAX,
				    XA_PRESENT);
		     elem;
		     elem = xa_find_after(&rxe->uc_pool.xa, &index, ULONG_MAX,
					  XA_PRESENT)) {
			struct rxe_ucontext *uc = elem->obj;

			if (!uc->restore_bound)
				continue;
			uc->restore_bound = false;
		}
	}
	rcu_read_unlock();

	return err;
}

static int rxe_vhca_install_image(struct rxe_dev *rxe, void *data, size_t length)
{
	int err;

	err = rxe_vhca_validate_contexts(data, length);
	if (err)
		return err;

	mutex_lock(&rxe->vhca_lock);
	if (rxe->vhca_image) {
		err = -EBUSY;
		goto out;
	}

	rxe->vhca_image = data;
	rxe->vhca_image_length = length;
	err = rxe_vhca_index_contexts(rxe);
	if (!err)
		err = rxe_vhca_bind_preloaded_contexts(rxe);
	if (err) {
		rxe_vhca_clear_contexts(rxe);
		rxe->vhca_image = NULL;
		rxe->vhca_image_length = 0;
	}
out:
	mutex_unlock(&rxe->vhca_lock);
	return err;
}

int rxe_vhca_load_file(struct rxe_dev *rxe, struct file *image)
{
	loff_t length, pos = 0;
	void *data;
	ssize_t n;
	int err;

	if (!(image->f_mode & FMODE_READ))
		return -EBADF;
	if (!S_ISREG(file_inode(image)->i_mode))
		return -EINVAL;
	length = i_size_read(file_inode(image));
	if (length < (loff_t)sizeof(struct rxe_vhca_image_header))
		return -ENODATA;
	if (length > RXE_VHCA_MAX_IMAGE_LENGTH)
		return -E2BIG;

	data = kvmalloc(length, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	while (pos < length) {
		n = kernel_read(image, data + pos, length - pos, &pos);
		if (n <= 0) {
			err = n ? n : -ENODATA;
			goto free_data;
		}
	}
	if (length != i_size_read(file_inode(image))) {
		err = -EIO;
		goto free_data;
	}

	err = rxe_vhca_install_image(rxe, data, length);
	if (!err)
		return 0;
free_data:
	kvfree(data);
	return err;
}

static int
UVERBS_HANDLER(RXE_IB_METHOD_LOAD_VHCA)(struct uverbs_attr_bundle *attrs)
{
	const u16 handle_attr = RXE_IB_ATTR_LOAD_VHCA_HANDLE;
	struct rxe_vhca_stream *stream;
	struct ib_uobject *uobject;
	struct ib_device *ibdev;
	struct rxe_dev *rxe;
	int err;

	ibdev = uverbs_attr_get_ibdev(attrs);
	if (!ibdev)
		return -ENODEV;
	rxe = to_rdev(ibdev);
	uobject = uverbs_attr_get_uobject(attrs, handle_attr);
	stream = container_of(uobject, struct rxe_vhca_stream, uobject);

	mutex_lock(&stream->lock);
	if (stream->mode != RXE_VHCA_STREAM_LOAD || stream->rxe != rxe) {
		err = -EXDEV;
		goto out_stream;
	}
	if (stream->committed) {
		err = -EALREADY;
		goto out_stream;
	}
	if (stream->written != stream->length) {
		err = -ENODATA;
		goto out_stream;
	}

	err = rxe_vhca_install_image(rxe, stream->data, stream->length);
	if (err)
		goto out_stream;

	stream->data = NULL;
	stream->committed = true;
out_stream:
	mutex_unlock(&stream->lock);
	return err;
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

static int rxe_resume_vhca_cqs(struct rxe_dev *rxe)
{
	struct rxe_pool *pool = &rxe->cq_pool;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;
	int err = 0;

	rcu_read_lock();
	for (elem = xa_find(&pool->xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&pool->xa, &index, ULONG_MAX, XA_PRESENT)) {
		struct rxe_cq *cq = elem->obj;
		unsigned long flags;

		if (!kref_get_unless_zero(&elem->ref_cnt))
			continue;
		rcu_read_unlock();

		if (cq->is_user && ib_cq_ucontext(&cq->ibcq) &&
		    to_ruc(ib_cq_ucontext(&cq->ibcq))->restore_mode) {
			if (!cq->queue) {
				err = -EINVAL;
			} else {
				spin_lock_irqsave(&cq->cq_lock, flags);
				if (cq->restore_finalized) {
					err = 0;
				} else if (!cq->restore_pending) {
					err = -EINVAL;
				} else {
					err = rxe_queue_sync_for_restore(cq->queue);
					if (!err) {
						cq->notify = cq->restore_notify;
						cq->restore_pending = false;
						cq->restore_finalized = true;
					}
				}
				spin_unlock_irqrestore(&cq->cq_lock, flags);
			}
		}

		rxe_put(cq);
		if (err)
			return err;
		rcu_read_lock();
	}
	rcu_read_unlock();

	return 0;
}

static int rxe_resume_vhca_srqs(struct rxe_dev *rxe)
{
	struct rxe_pool_elem *elem;
	unsigned long index;
	int err = 0;

	rcu_read_lock();
	xa_for_each(&rxe->srq_pool.xa, index, elem) {
		struct rxe_srq *srq = elem->obj;
		unsigned long flags;

		if (!kref_get_unless_zero(&elem->ref_cnt))
			continue;
		rcu_read_unlock();

		if (srq->restore_pending) {
			spin_lock_irqsave(&srq->rq.consumer_lock, flags);
			err = rxe_queue_sync_for_restore(srq->rq.queue);
			if (!err)
				srq->restore_pending = false;
			spin_unlock_irqrestore(&srq->rq.consumer_lock, flags);
		}
		rxe_put(srq);
		if (err)
			return err;
		rcu_read_lock();
	}
	rcu_read_unlock();
	return 0;
}

static int rxe_resume_vhca_qps(struct rxe_dev *rxe)
{
	struct rxe_pool *pool = &rxe->qp_pool;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;
	int err = 0;

	rcu_read_lock();
	for (elem = xa_find(&pool->xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&pool->xa, &index, ULONG_MAX, XA_PRESENT)) {
		struct rxe_qp *qp = elem->obj;
		unsigned long flags;

		if (!kref_get_unless_zero(&elem->ref_cnt))
			continue;
		rcu_read_unlock();

		if (!qp->is_user || !ib_qp_ucontext(&qp->ibqp) ||
		    !to_ruc(ib_qp_ucontext(&qp->ibqp))->restore_mode)
			goto next;

		spin_lock_irqsave(&qp->state_lock, flags);
		if (!qp->dp_frozen)
			err = -EINVAL;
		spin_unlock_irqrestore(&qp->state_lock, flags);
		if (err)
			goto next;

		if (qp->sq.queue)
			err = rxe_queue_sync_for_restore(qp->sq.queue);
		if (!err && qp->rq.queue && !qp->srq)
			err = rxe_queue_sync_for_restore(qp->rq.queue);
		if (!err)
			err = rxe_qp_finalize_restore(qp);

next:
		rxe_put(qp);
		if (err)
			return err;
		rcu_read_lock();
	}
	rcu_read_unlock();

	return 0;
}

static void rxe_resume_vhca_contexts(struct rxe_dev *rxe)
{
	struct rxe_pool *pool = &rxe->uc_pool;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;

	rcu_read_lock();
	for (elem = xa_find(&pool->xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&pool->xa, &index, ULONG_MAX, XA_PRESENT)) {
		struct rxe_ucontext *uc = elem->obj;

		if (uc->restore_mode)
			WRITE_ONCE(uc->restore_finalized, true);
	}
	rcu_read_unlock();
}

static void rxe_resume_vhca_datapath(struct rxe_dev *rxe)
{
	struct rxe_pool *pool = &rxe->qp_pool;
	struct rxe_pool_elem *elem;
	unsigned long index = 0;

	rcu_read_lock();
	for (elem = xa_find(&pool->xa, &index, ULONG_MAX, XA_PRESENT);
	     elem;
	     elem = xa_find_after(&pool->xa, &index, ULONG_MAX, XA_PRESENT)) {
		struct rxe_qp *qp = elem->obj;

		if (!kref_get_unless_zero(&elem->ref_cnt))
			continue;
		rcu_read_unlock();

		if (qp->is_user && ib_qp_ucontext(&qp->ibqp) &&
		    to_ruc(ib_qp_ucontext(&qp->ibqp))->restore_mode) {
			rxe_qp_restore_timers(qp);
			rxe_qp_resume(qp);
		}

		rxe_put(qp);
		rcu_read_lock();
	}
	rcu_read_unlock();
}

static int UVERBS_HANDLER(RXE_IB_METHOD_RESUME_VHCA)(struct uverbs_attr_bundle *attrs)
{
	struct ib_ucontext *ucontext = ib_uverbs_get_ucontext(attrs);
	struct rxe_dev *rxe;
	int err;

	if (IS_ERR(ucontext))
		return PTR_ERR(ucontext);
	if (!to_ruc(ucontext)->restore_mode)
		return -EACCES;

	rxe = to_rdev(ucontext->device);
	mutex_lock(&rxe->vhca_lock);
	if (!rxe->vhca_image || !rxe_vhca_ready(rxe)) {
		mutex_unlock(&rxe->vhca_lock);
		return -ENODATA;
	}
	err = rxe_resume_vhca_cqs(rxe);
	if (!err)
		err = rxe_resume_vhca_srqs(rxe);
	if (!err)
		err = rxe_resume_vhca_qps(rxe);
	if (err) {
		mutex_unlock(&rxe->vhca_lock);
		return err;
	}

	rxe_resume_vhca_contexts(rxe);
	rxe_resume_vhca_datapath(rxe);
	rxe_vhca_clear_contexts(rxe);
	kvfree(rxe->vhca_image);
	rxe->vhca_image = NULL;
	rxe->vhca_image_length = 0;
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

	if (uverbs_attr_is_valid(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_QUEUE_SIZE)) {
		struct ib_uobject *uobject;
		u32 queue_size = q->ip->info.size;

		err = uverbs_copy_to(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_QUEUE_SIZE,
				     &queue_size, sizeof(queue_size));
		if (err)
			return err;
		uobject = uverbs_attr_get_uobject(attrs, RXE_IB_ATTR_QUERY_SRQ_HANDLE);
		srq->migration_uobject_handle = uobject->id;
		srq->migration_captured = true;
	}

	return rxe_query_emit_ring(attrs, RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE,
				   q, blob.producer, blob.consumer);
}

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_RESUME_VHCA);

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_SUSPEND_VHCA,
			    UVERBS_ATTR_PTR_IN(RXE_IB_ATTR_SUSPEND_VHCA,
					       UVERBS_ATTR_TYPE(u8),
					       UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_REGISTER_CONTEXT,
			    UVERBS_ATTR_PTR_IN(RXE_IB_ATTR_REGISTER_CONTEXT_UFILE_ID,
					       UVERBS_ATTR_TYPE(u32), UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_CREATE_SAVE_FD,
			    UVERBS_ATTR_FD(RXE_IB_ATTR_CREATE_SAVE_FD_HANDLE,
					   RXE_IB_OBJECT_VHCA_STREAM,
					   UVERBS_ACCESS_NEW, UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_CREATE_LOAD_FD,
			    UVERBS_ATTR_FD(RXE_IB_ATTR_CREATE_LOAD_FD_HANDLE,
					   RXE_IB_OBJECT_VHCA_STREAM,
					   UVERBS_ACCESS_NEW, UA_MANDATORY),
			    UVERBS_ATTR_PTR_IN(RXE_IB_ATTR_CREATE_LOAD_FD_LENGTH,
					       UVERBS_ATTR_TYPE(u64), UA_MANDATORY));

DECLARE_UVERBS_NAMED_METHOD(RXE_IB_METHOD_LOAD_VHCA,
			    UVERBS_ATTR_FD(RXE_IB_ATTR_LOAD_VHCA_HANDLE,
					   RXE_IB_OBJECT_VHCA_STREAM,
					   UVERBS_ACCESS_READ, UA_MANDATORY));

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
			    UA_OPTIONAL),
	UVERBS_ATTR_PTR_OUT(RXE_IB_ATTR_QUERY_SRQ_RESP_QUEUE_SIZE,
			    UVERBS_ATTR_TYPE(u32),
			    UA_OPTIONAL));

DECLARE_UVERBS_GLOBAL_METHODS(
	RXE_IB_OBJECT_MIGRATE,
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_QP),
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_CQ),
	&UVERBS_METHOD(RXE_IB_METHOD_QUERY_SRQ),
	&UVERBS_METHOD(RXE_IB_METHOD_RESUME_VHCA),
	&UVERBS_METHOD(RXE_IB_METHOD_REGISTER_CONTEXT),
	&UVERBS_METHOD(RXE_IB_METHOD_SUSPEND_VHCA));

DECLARE_UVERBS_NAMED_OBJECT(RXE_IB_OBJECT_VHCA_STREAM,
			    UVERBS_TYPE_ALLOC_FD(sizeof(struct rxe_vhca_stream),
						 rxe_vhca_stream_destroy,
						 &rxe_vhca_stream_fops,
						 "[rxe-vhca]", O_RDWR),
			    &UVERBS_METHOD(RXE_IB_METHOD_CREATE_SAVE_FD),
			    &UVERBS_METHOD(RXE_IB_METHOD_CREATE_LOAD_FD),
			    &UVERBS_METHOD(RXE_IB_METHOD_LOAD_VHCA));

const struct uapi_definition rxe_migrate_defs[] = {
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(RXE_IB_OBJECT_MIGRATE),
	UAPI_DEF_CHAIN_OBJ_TREE_NAMED(RXE_IB_OBJECT_VHCA_STREAM),
	{},
};
