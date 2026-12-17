/* SPDX-License-Identifier: GPL-2.0 */
#ifndef RXE_VHCA_PROBE_H
#define RXE_VHCA_PROBE_H

#include <endian.h>
#include <sys/stat.h>
#include "../../../../drivers/infiniband/sw/rxe/rxe_vhca_image.h"

struct ring_image {
	uint64_t offset;
	size_t size;
	void *data;
};

struct cq_image {
	struct ring_image ring;
	uint32_t handle, cqe;
};

struct qp_image {
	struct rxe_restore_qp_req blob;
	struct ring_image sq, rq;
	uint64_t user_handle;
	struct ib_uverbs_qp_cap cap;
	uint32_t handle, qpn;
};

/* Two QPs, two CQs and one responder resource per QP. */
static uint8_t image[16384];
static size_t image_len;

static int suspend_vhca(int fd, uint8_t suspend)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_SUSPEND_VHCA);
	attr_in(&c, RXE_IB_ATTR_SUSPEND_VHCA, &suspend, sizeof(suspend));
	return call_do(fd, &c);
}

static int resume_vhca(int fd)
{
	struct call c;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_RESUME_VHCA);
	return call_do(fd, &c);
}

static int save_vhca(int fd)
{
	uint32_t id = 1;
	struct call c;
	ssize_t len;
	int stream;

	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_REGISTER_CONTEXT);
	attr_in(&c, RXE_IB_ATTR_REGISTER_CONTEXT_UFILE_ID, &id, sizeof(id));
	if (call_do(fd, &c))
		return -1;
	call_init(&c, RXE_IB_OBJECT_VHCA_STREAM, RXE_IB_METHOD_CREATE_SAVE_FD);
	attr_val(&c, RXE_IB_ATTR_CREATE_SAVE_FD_HANDLE, 0);
	if (call_do(fd, &c))
		return -1;
	stream = c.attrs[0].data;
	len = read(stream, image, sizeof(image));
	close(stream);
	if (len <= 0 || len == sizeof(image))
		return -1;
	image_len = len;
	return 0;
}

static int load_vhca(int fd)
{
	uint64_t len = image_len;
	struct call c;
	int stream, ret;

	call_init(&c, RXE_IB_OBJECT_VHCA_STREAM, RXE_IB_METHOD_CREATE_LOAD_FD);
	attr_val(&c, RXE_IB_ATTR_CREATE_LOAD_FD_HANDLE, 0);
	attr_in(&c, RXE_IB_ATTR_CREATE_LOAD_FD_LENGTH, &len, sizeof(len));
	if (call_do(fd, &c))
		return -1;
	stream = c.attrs[0].data;
	ret = -1;
	if (write(stream, image, image_len) == (ssize_t)image_len) {
		call_init(&c, RXE_IB_OBJECT_VHCA_STREAM, RXE_IB_METHOD_LOAD_VHCA);
		attr_val(&c, RXE_IB_ATTR_LOAD_VHCA_HANDLE, stream);
		ret = call_do(fd, &c);
	}
	close(stream);
	return ret;
}

/* Locate the provider's existing mapping by cdev inode and byte offset. */
static int capture_ring(int fd, struct ring_image *ring, uint64_t offset, size_t size)
{
	unsigned long start, end, pgoff, ino;
	struct stat st;
	char line[512];
	FILE *maps;

	if (!offset || !size || fstat(fd, &st))
		return -1;
	maps = fopen("/proc/self/maps", "r");
	if (!maps)
		return -1;
	while (fgets(line, sizeof(line), maps)) {
		if (sscanf(line, "%lx-%lx %*s %lx %*s %lu", &start, &end, &pgoff, &ino) != 4 ||
		    ino != st.st_ino || offset != pgoff || size != end - start)
			continue;
		ring->data = malloc(size);
		if (ring->data) {
			memcpy(ring->data, (void *)start, size);
			ring->offset = offset;
			ring->size = size;
		}
		break;
	}
	fclose(maps);
	return ring->data ? 0 : -1;
}

static int capture_pair(struct ibv_qp *qp, struct ibv_cq *cq, struct qp_image *q,
			struct cq_image *completion)
{
	struct rxe_query_cq_resp blob = {};
	struct ibv_qp_init_attr init;
	int fd = qp->context->cmd_fd;
	struct ibv_qp_attr a;
	struct call c;

	completion->handle = cq->handle;
	completion->cqe = cq->cqe;
	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_CQ);
	attr_val(&c, RXE_IB_ATTR_QUERY_CQ_HANDLE, cq->handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_CQ_RESP_BLOB, &blob, sizeof(blob));
	if (call_do(fd, &c) ||
	    capture_ring(fd, &completion->ring, blob.vm_pgoff, blob.queue_size))
		return -1;
	q->handle = qp->handle;
	q->qpn = qp->qp_num;
	call_init(&c, RXE_IB_OBJECT_MIGRATE, RXE_IB_METHOD_QUERY_QP);
	attr_val(&c, RXE_IB_ATTR_QUERY_QP_HANDLE, qp->handle);
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_BLOB, &q->blob, sizeof(q->blob));
	attr_out(&c, RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE, &q->user_handle,
		 sizeof(q->user_handle));
	if (call_do(fd, &c) || ibv_query_qp(qp, &a, IBV_QP_CAP, &init) ||
	    capture_ring(fd, &q->sq, q->blob.sq_vm_pgoff, q->blob.sq_queue_size))
		return -1;
	q->cap.max_send_wr = a.cap.max_send_wr;
	q->cap.max_send_sge = a.cap.max_send_sge;
	q->cap.max_inline_data = a.cap.max_inline_data;
	if (qp->srq)
		return 0;
	q->cap.max_recv_wr = a.cap.max_recv_wr;
	q->cap.max_recv_sge = a.cap.max_recv_sge;
	return capture_ring(fd, &q->rq, q->blob.rq_vm_pgoff, q->blob.rq_queue_size);
}

static int map_ring(int fd, struct ring_image *ring)
{
	void *data;

	if (!ring->size)
		return 0;
	data = mmap(NULL, ring->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, ring->offset);
	if (data == MAP_FAILED)
		return -1;
	memcpy(data, ring->data, ring->size);
	free(ring->data);
	ring->data = data;
	return 0;
}

static int map_pair(int fd, struct qp_image *q, struct cq_image *cq)
{
	return map_ring(fd, &cq->ring) || map_ring(fd, &q->sq) || map_ring(fd, &q->rq);
}

static void unmap_pair(struct qp_image *q, struct cq_image *cq)
{
	munmap(cq->ring.data, cq->ring.size);
	munmap(q->sq.data, q->sq.size);
	if (q->rq.size)
		munmap(q->rq.data, q->rq.size);
}

static int restore_cq(int fd, const struct cq_image *q, int event_fd, bool with_uhw_out)
{
	struct rxe_create_cq_resp out = {};
	uint32_t vector = 0, resp_cqe;
	uint64_t user_handle = 0;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_CQ);
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_HANDLE, &q->handle, sizeof(q->handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_CQE, &q->cqe, sizeof(q->cqe));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_USER_HANDLE, &user_handle, sizeof(user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_CQ_COMP_VECTOR, &vector, sizeof(vector));
	attr_out(&c, UVERBS_ATTR_RESTORE_CQ_RESP_CQE, &resp_cqe, sizeof(resp_cqe));
	attr_val(&c, UVERBS_ATTR_RESTORE_CQ_EVENT_FD, event_fd);
	if (with_uhw_out)
		attr_out(&c, UVERBS_ATTR_UHW_OUT, &out, sizeof(out));
	return call_do(fd, &c);
}

static int restore_qp(int fd, const struct qp_image *q, uint32_t pd_handle,
		      uint32_t cq_handle, uint32_t srq_handle, int event_fd,
		      uint32_t *qpn, bool with_uhw_out)
{
	struct rxe_create_qp_resp out = {};
	uint64_t type = QPT_RC, state = QPS_RTS;
	uint32_t reported = 0;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_QP);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_HANDLE, &q->handle, sizeof(q->handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_PD_HANDLE, pd_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_SEND_CQ_HANDLE, cq_handle);
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_RECV_CQ_HANDLE, cq_handle);
	if (srq_handle)
		attr_val(&c, UVERBS_ATTR_RESTORE_QP_SRQ_HANDLE, srq_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_TYPE, &type, sizeof(type));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_STATE, &state, sizeof(state));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_USER_HANDLE, &q->user_handle,
		sizeof(q->user_handle));
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_CAP, &q->cap, sizeof(q->cap));
	attr_val(&c, UVERBS_ATTR_RESTORE_QP_EVENT_FD, event_fd);
	attr_in(&c, UVERBS_ATTR_RESTORE_QP_ASYNC_EVENTS_REPORTED, &reported,
		sizeof(reported));
	attr_out(&c, UVERBS_ATTR_RESTORE_QP_RESP_QPN, qpn, sizeof(*qpn));
	if (with_uhw_out)
		attr_out(&c, UVERBS_ATTR_UHW_OUT, &out, sizeof(out));
	return call_do(fd, &c);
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

/* Post directly to the pre-replay mapping and ring the RXE doorbell. */
static int send_restored(int fd, struct qp_image *sender, struct rxe_queue_buf *cq,
			 void *data, uint32_t length, uint32_t lkey)
{
	struct {
		struct ib_uverbs_cmd_hdr hdr;
		struct ib_uverbs_post_send core;
	} cmd = {};
	struct rxe_queue_buf *sq = sender->sq.data;
	struct ib_uverbs_post_send_resp resp;
	uint32_t prod = sq->producer_index;
	struct ib_uverbs_wc wc = {};
	struct rxe_send_wqe *wqe;

	wqe = (void *)(sq->data + ((size_t)prod << sq->log2_elem_size));
	memset(wqe, 0, 1U << sq->log2_elem_size);
	wqe->wr.opcode = IBV_WR_SEND;
	wqe->wr.send_flags = IBV_SEND_SIGNALED;
	if (length) {
		wqe->dma.num_sge = 1;
		wqe->dma.length = length;
		wqe->dma.resid = length;
		wqe->dma.sge[0].addr = (uintptr_t)data;
		wqe->dma.sge[0].length = length;
		wqe->dma.sge[0].lkey = lkey;
	}
	__atomic_store_n(&sq->producer_index, (prod + 1) & sq->index_mask, __ATOMIC_RELEASE);
	cmd.hdr.command = IB_USER_VERBS_CMD_POST_SEND;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.hdr.out_words = sizeof(resp) / 4;
	cmd.core.response = (uintptr_t)&resp;
	cmd.core.qp_handle = sender->handle;
	cmd.core.wqe_size = sizeof(struct ibv_send_wr);
	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd))
		return -1;
	return ring_poll(cq, &wc) || wc.status;
}

#endif /* RXE_VHCA_PROBE_H */
