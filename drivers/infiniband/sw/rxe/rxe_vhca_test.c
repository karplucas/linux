// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB

#include <kunit/test.h>
#include <linux/unaligned.h>

#include "rxe.h"
#include "rxe_queue.h"
#include "rxe_vhca.h"

static void rxe_vhca_record_roundtrip_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.cq_count = cpu_to_le32(1),
		.qp_count = cpu_to_le32(2),
	};
	struct rxe_vhca_record record;
	struct rxe_vhca_reader reader;
	struct rxe_vhca_writer writer;
	u8 image[128];
	int err;

	err = rxe_vhca_writer_init(&writer, image, sizeof(image));
	KUNIT_ASSERT_EQ(test, err, 0);
	err = rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
				    &context, sizeof(context));
	KUNIT_ASSERT_EQ(test, err, 0);

	err = rxe_vhca_reader_init(&reader, image, writer.length);
	KUNIT_ASSERT_EQ(test, err, 0);
	err = rxe_vhca_read_record(&reader, &record);
	KUNIT_ASSERT_EQ(test, err, 1);
	KUNIT_EXPECT_EQ(test, record.type, (u32)RXE_VHCA_RECORD_CONTEXT);
	KUNIT_EXPECT_EQ(test, record.flags, 0U);
	KUNIT_EXPECT_EQ(test, record.length, sizeof(context));
	KUNIT_EXPECT_MEMEQ(test, record.payload, &context, sizeof(context));
	KUNIT_EXPECT_EQ(test, rxe_vhca_read_record(&reader, &record), 0);
}

static void rxe_vhca_bad_magic_test(struct kunit *test)
{
	struct rxe_vhca_reader reader;
	__le32 image = 0;

	KUNIT_EXPECT_EQ(test,
			rxe_vhca_reader_init(&reader, &image, sizeof(image)),
			-EBADMSG);
}

static void rxe_vhca_truncated_record_test(struct kunit *test)
{
	struct rxe_vhca_record record;
	struct rxe_vhca_reader reader;
	u8 image[sizeof(struct rxe_vhca_image_header) + 1];

	put_unaligned_le32(RXE_VHCA_IMAGE_MAGIC, image);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_reader_init(&reader, image, sizeof(image)), 0);
	KUNIT_EXPECT_EQ(test, rxe_vhca_read_record(&reader, &record),
			-EBADMSG);
}

static void rxe_vhca_record_length_test(struct kunit *test)
{
	struct rxe_vhca_record_header *header;
	struct rxe_vhca_record record;
	struct rxe_vhca_reader reader;
	u8 image[sizeof(struct rxe_vhca_image_header) + sizeof(*header)];

	put_unaligned_le32(RXE_VHCA_IMAGE_MAGIC, image);
	header = (void *)(image + sizeof(struct rxe_vhca_image_header));
	put_unaligned_le32(RXE_VHCA_RECORD_QP, &header->type);
	put_unaligned_le32(0, &header->flags);
	put_unaligned_le64(U64_MAX, &header->length);

	KUNIT_ASSERT_EQ(test,
			rxe_vhca_reader_init(&reader, image, sizeof(image)), 0);
	KUNIT_EXPECT_EQ(test, rxe_vhca_read_record(&reader, &record),
			-EBADMSG);
}

static void rxe_vhca_cq_lookup_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.cq_count = cpu_to_le32(1),
	};
	struct rxe_vhca_cq source = {
		.uobject_handle = cpu_to_le32(11),
		.notify = cpu_to_le32(IB_CQ_SOLICITED),
	};
	struct rxe_vhca_cq found = {};
	struct rxe_vhca_writer writer;
	u8 image[128];

	KUNIT_ASSERT_EQ(test,
			rxe_vhca_writer_init(&writer, image, sizeof(image)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT,
					      0, &context, sizeof(context)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CQ, 0,
					      &source, sizeof(source)), 0);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_find_cq(image, writer.length, 7, 11, &found), 0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(found.notify), IB_CQ_SOLICITED);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_find_cq(image, writer.length, 7, 12, &found),
			-ENOENT);
}

static void rxe_vhca_qp_lookup_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.qp_count = cpu_to_le32(1),
	};
	struct rxe_vhca_qp qp = {
		.header.uobject_handle = cpu_to_le32(13),
		.header.resp_resource_count = cpu_to_le32(1),
		.state.qpn = cpu_to_le32(19),
		.state.max_dest_rd_atomic = cpu_to_le32(1),
		.state.retrans_pending = 1,
		.state.retrans_remaining_ns = cpu_to_le64(5000),
		.state.resp_va = cpu_to_le64(0x12340000),
		.state.resp_offset = cpu_to_le64(1024),
		.state.resp_resid = cpu_to_le32(3072),
		.state.resp_rkey = cpu_to_le32(0x1234),
		.state.resp_length = cpu_to_le32(4096),
	};
	struct rxe_vhca_resp_resource resource = {};
	struct rxe_restore_qp_req state = {};
	struct rxe_vhca_qp_timers timers = {};
	struct rxe_vhca_qp_runtime runtime = {};
	struct resp_res *resources;
	struct rxe_vhca_writer writer;
	u8 *image = kunit_kzalloc(test, 1280, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, image);
	KUNIT_ASSERT_EQ(test, rxe_vhca_writer_init(&writer, image, 1280), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_QP, 0,
					      &qp, sizeof(qp)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer,
					      RXE_VHCA_RECORD_RESP_RESOURCE, 0,
					      &resource, sizeof(resource)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_find_qp(image, writer.length, 7, 13, &state,
					 &resources, &timers, &runtime), 0);
	KUNIT_EXPECT_EQ(test, state.qpn, 19U);
	KUNIT_EXPECT_EQ(test, resources[0].type, 0);
	KUNIT_EXPECT_TRUE(test, timers.retrans_pending);
	KUNIT_EXPECT_EQ(test, timers.retrans_remaining_ns, 5000ULL);
	KUNIT_EXPECT_EQ(test, runtime.resp_va, 0x12340000ULL);
	KUNIT_EXPECT_EQ(test, runtime.resp_offset, 1024ULL);
	KUNIT_EXPECT_EQ(test, runtime.resp_resid, 3072U);
	KUNIT_EXPECT_EQ(test, runtime.resp_rkey, 0x1234U);
	KUNIT_EXPECT_EQ(test, runtime.resp_length, 4096U);
	kfree(resources);
}

static void rxe_vhca_duplicate_context_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
	};
	struct rxe_vhca_writer writer;
	u8 image[128];

	KUNIT_ASSERT_EQ(test,
			rxe_vhca_writer_init(&writer, image, sizeof(image)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), -EBADMSG);
}

static void rxe_vhca_duplicate_cq_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.cq_count = cpu_to_le32(2),
	};
	struct rxe_vhca_cq cq = {
		.uobject_handle = cpu_to_le32(11),
	};
	struct rxe_vhca_writer writer;
	u8 image[160];

	KUNIT_ASSERT_EQ(test,
			rxe_vhca_writer_init(&writer, image, sizeof(image)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CQ, 0,
					      &cq, sizeof(cq)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CQ, 0,
					      &cq, sizeof(cq)), 0);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), -EBADMSG);
}

static void rxe_vhca_incorrect_count_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.cq_count = cpu_to_le32(1),
	};
	struct rxe_vhca_writer writer;
	u8 image[64];

	KUNIT_ASSERT_EQ(test,
			rxe_vhca_writer_init(&writer, image, sizeof(image)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), -EBADMSG);
}

static void rxe_vhca_duplicate_resource_slot_test(struct kunit *test)
{
	struct rxe_vhca_context_header context = {
		.ufile_id = cpu_to_le32(7),
		.qp_count = cpu_to_le32(1),
	};
	struct rxe_vhca_qp qp = {
		.header.uobject_handle = cpu_to_le32(13),
		.header.resp_resource_count = cpu_to_le32(2),
		.state.max_dest_rd_atomic = cpu_to_le32(2),
	};
	struct rxe_vhca_resp_resource resource = {};
	struct rxe_vhca_writer writer;
	u8 *image = kunit_kzalloc(test, 1280, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, image);
	KUNIT_ASSERT_EQ(test, rxe_vhca_writer_init(&writer, image, 1280), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT, 0,
					      &context, sizeof(context)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_QP, 0,
					      &qp, sizeof(qp)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer,
					      RXE_VHCA_RECORD_RESP_RESOURCE, 0,
					      &resource, sizeof(resource)), 0);
	KUNIT_ASSERT_EQ(test,
			rxe_vhca_write_record(&writer,
					      RXE_VHCA_RECORD_RESP_RESOURCE, 0,
					      &resource, sizeof(resource)), 0);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_validate_contexts(image, writer.length), -EBADMSG);
}

static void rxe_vhca_resp_resource_roundtrip_test(struct kunit *test)
{
	static const int types[] = {
		RXE_READ_MASK,
		RXE_ATOMIC_MASK,
		RXE_ATOMIC_WRITE_MASK,
		RXE_FLUSH_MASK,
	};
	struct rxe_vhca_resp_resource record;
	struct resp_res restored;
	struct resp_res source;
	int err;
	int i;

	for (i = 0; i < ARRAY_SIZE(types); i++) {
		memset(&source, 0, sizeof(source));
		source.type = types[i];
		source.replay = 1;
		source.first_psn = 11;
		source.last_psn = 13;
		source.cur_psn = 12;
		source.state = rdatm_res_state_replay;

		if (source.type == RXE_READ_MASK) {
			source.read.va_org = 0x1000;
			source.read.va = 0x1100;
			source.read.rkey = 0x1234;
			source.read.length = 1024;
			source.read.resid = 768;
		} else if (source.type == RXE_ATOMIC_MASK) {
			source.atomic.orig_val = 0x1122334455667788;
		} else if (source.type == RXE_FLUSH_MASK) {
			source.flush.va = 0x2000;
			source.flush.length = 4096;
			source.flush.type = IB_FLUSH_GLOBAL;
			source.flush.level = IB_FLUSH_RANGE;
		}

		err = rxe_vhca_encode_resp_resource(&record, 3, &source);
		KUNIT_ASSERT_EQ(test, err, 0);
		memset(&restored, 0, sizeof(restored));
		err = rxe_vhca_decode_resp_resource(&record, 4, &restored);
		KUNIT_ASSERT_EQ(test, err, 0);
		KUNIT_EXPECT_MEMEQ(test, &restored, &source, sizeof(source));
	}
}

static void rxe_vhca_resp_resource_validation_test(struct kunit *test)
{
	struct rxe_vhca_resp_resource record = {};
	struct resp_res resource = {};

	record.slot = cpu_to_le32(2);
	record.type = cpu_to_le32(RXE_VHCA_RESP_RESOURCE_READ);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_decode_resp_resource(&record, 2, &resource),
			-EINVAL);

	record.slot = 0;
	record.type = cpu_to_le32(U32_MAX);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_decode_resp_resource(&record, 2, &resource),
			-EBADMSG);

	record.type = cpu_to_le32(RXE_VHCA_RESP_RESOURCE_READ);
	record.data.read.length = cpu_to_le32(8);
	record.data.read.resid = cpu_to_le32(9);
	KUNIT_EXPECT_EQ(test,
			rxe_vhca_decode_resp_resource(&record, 2, &resource),
			-EBADMSG);
}

static void rxe_vhca_queue_adoption_test(struct kunit *test)
{
	struct rxe_vhca_context_header header = {
		.ufile_id = cpu_to_le32(7),
		.cq_count = cpu_to_le32(1),
	};
	struct rxe_vhca_cq cq = {
		.uobject_handle = cpu_to_le32(11),
		.queue.offset = cpu_to_le64(PAGE_SIZE),
		.queue.index_mask = cpu_to_le32(3),
		.queue.elem_size = cpu_to_le32(sizeof(struct rxe_cqe)),
	};
	struct rxe_vhca_writer writer;
	struct rxe_ucontext *uc;
	struct rxe_dev *rxe;
	struct rxe_queue *q;
	unsigned int shift;
	int count = 3;
	u8 image[128];

	shift = order_base_2(max_t(u32, cache_line_size(), sizeof(struct rxe_cqe)));
	cq.queue.log2_elem_size = cpu_to_le32(shift);
	cq.queue.map_size = cpu_to_le32(PAGE_ALIGN(sizeof(struct rxe_queue_buf) + (4 << shift)));
	KUNIT_ASSERT_EQ(test, rxe_vhca_writer_init(&writer, image, sizeof(image)), 0);
	KUNIT_ASSERT_EQ(test, rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CONTEXT,
						    0, &header, sizeof(header)), 0);
	KUNIT_ASSERT_EQ(test, rxe_vhca_write_record(&writer, RXE_VHCA_RECORD_CQ,
						    0, &cq, sizeof(cq)), 0);
	rxe = kunit_kzalloc(test, sizeof(*rxe), GFP_KERNEL);
	uc = kunit_kzalloc(test, sizeof(*uc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rxe);
	KUNIT_ASSERT_NOT_NULL(test, uc);
	xa_init(&rxe->vhca_contexts);
	mutex_init(&rxe->vhca_lock);
	spin_lock_init(&rxe->pending_lock);
	spin_lock_init(&rxe->mmap_offset_lock);
	INIT_LIST_HEAD(&rxe->pending_mmaps);
	INIT_LIST_HEAD(&rxe->mmap_infos);
	uc->ibuc.device = &rxe->ib_dev;
	uc->migration_ufile_id = 7;
	rxe->vhca_image = image;
	rxe->vhca_image_length = writer.length;
	KUNIT_ASSERT_EQ(test, rxe_vhca_index_contexts(rxe), 0);
	KUNIT_EXPECT_FALSE(test, rxe_vhca_ready(rxe));
	KUNIT_EXPECT_EQ(test, rxe_vhca_bind_context(rxe, uc), 0);
	KUNIT_EXPECT_EQ(test, rxe_vhca_bind_context(rxe, uc), -EALREADY);
	q = rxe_vhca_get_queue(&uc->ibuc, PAGE_SIZE, &count, sizeof(struct rxe_cqe),
			       QUEUE_TYPE_TO_CLIENT);
	KUNIT_EXPECT_NOT_NULL(test, q);
	if (q) {
		KUNIT_EXPECT_PTR_EQ(test, q->buf, q->ip->obj);
		KUNIT_EXPECT_FALSE(test, rxe_vhca_ready(rxe));
		rxe_queue_mark_adopted(q);
		KUNIT_EXPECT_TRUE(test, rxe_vhca_ready(rxe));
		rxe_queue_cleanup(q);
		KUNIT_EXPECT_FALSE(test, rxe_vhca_ready(rxe));
	}
	rxe_vhca_clear_contexts(rxe);
	KUNIT_EXPECT_TRUE(test, list_empty(&rxe->mmap_infos));
	mutex_destroy(&rxe->vhca_lock);
}

static void rxe_vhca_partial_send_test(struct kunit *test)
{
	struct rxe_vhca_recv recv = {
		.length = cpu_to_le32(2048),
		.resid = cpu_to_le32(1024),
		.num_sge = cpu_to_le32(1),
		.sge_offset = cpu_to_le32(1024),
		.sge[0].length = cpu_to_le32(2048),
	};
	struct rxe_vhca_recv empty = {};
	struct rxe_queue queue = {
		.type = QUEUE_TYPE_FROM_CLIENT,
		.index_mask = 3,
	};
	struct rxe_qp *qp;

	qp = kunit_kzalloc(test, sizeof(*qp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, qp);
	queue.buf = kunit_kzalloc(test, sizeof(*queue.buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, queue.buf);
	qp->rq.queue = &queue;
	qp->rq.max_sge = 1;
	qp->resp.opcode = -1;
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	qp->resp.opcode = IB_OPCODE_RC_RDMA_WRITE_FIRST;
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	qp->resp.opcode = IB_OPCODE_RC_SEND_FIRST;
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &empty), -EINVAL);
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	queue.buf->producer_index = 1;
	recv.num_sge = cpu_to_le32(2);
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	recv.num_sge = cpu_to_le32(1);
	recv.cur_sge = cpu_to_le32(2);
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	recv.cur_sge = 0;
	recv.resid = cpu_to_le32(2049);
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	recv.resid = cpu_to_le32(1024);
	recv.sge_offset = cpu_to_le32(512);
	KUNIT_EXPECT_EQ(test, rxe_restore_receive(qp, &recv), -EINVAL);
	recv.sge_offset = cpu_to_le32(1024);
	KUNIT_ASSERT_EQ(test, rxe_restore_receive(qp, &recv), 0);
	KUNIT_EXPECT_EQ(test, qp->resp.wqe->dma.resid, 1024U);
}

static void rxe_qp_free_test_resources(void *data)
{
	struct rxe_qp *qp = data;

	kfree(qp->resp.resources);
}

static void rxe_qp_resp_resource_resize_test(struct kunit *test)
{
	struct ib_qp_attr attr = { .max_dest_rd_atomic = 1 };
	struct rxe_qp *qp;
	int mask = IB_QP_MAX_DEST_RD_ATOMIC;

	qp = kunit_kzalloc(test, sizeof(*qp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, qp);
	kref_init(&qp->elem.ref_cnt);
	KUNIT_ASSERT_EQ(test, rxe_init_task(&qp->recv_task, qp, rxe_receiver), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			rxe_qp_free_test_resources, qp), 0);

	KUNIT_ASSERT_EQ(test, rxe_qp_from_attr(qp, &attr, mask, NULL), 0);
	KUNIT_ASSERT_NOT_NULL(test, qp->resp.resources);
	qp->resp.res = &qp->resp.resources[0];
	qp->resp.res->type = RXE_READ_MASK;

	attr.max_dest_rd_atomic = 5;
	KUNIT_ASSERT_EQ(test, rxe_qp_from_attr(qp, &attr, mask, NULL), 0);
	KUNIT_ASSERT_NOT_NULL(test, qp->resp.resources);
	KUNIT_EXPECT_EQ(test, qp->attr.max_dest_rd_atomic, 8U);
	KUNIT_EXPECT_PTR_EQ(test, qp->resp.res, NULL);
	KUNIT_EXPECT_EQ(test, qp->resp.res_head, 0U);
	KUNIT_EXPECT_EQ(test, qp->resp.res_tail, 0U);
	KUNIT_EXPECT_EQ(test, qp->resp.resources[7].type, 0);

	attr.max_dest_rd_atomic = 0;
	KUNIT_ASSERT_EQ(test, rxe_qp_from_attr(qp, &attr, mask, NULL), 0);
	KUNIT_EXPECT_EQ(test, qp->attr.max_dest_rd_atomic, 0U);
	KUNIT_EXPECT_PTR_EQ(test, qp->resp.resources, NULL);
}

static void rxe_vhca_resp_snapshot_test(struct kunit *test)
{
	struct resp_res resource = { .type = RXE_READ_MASK };
	struct rxe_qp *qp;

	qp = kunit_kzalloc(test, sizeof(*qp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, qp);
	KUNIT_EXPECT_FALSE(test, rxe_vhca_qp_can_snapshot(qp));

	qp->dp_frozen = true;
	qp->attr.max_dest_rd_atomic = 1;
	KUNIT_EXPECT_FALSE(test, rxe_vhca_qp_can_snapshot(qp));

	qp->resp.resources = &resource;
	qp->resp.res = &resource;
	KUNIT_EXPECT_FALSE(test, rxe_vhca_qp_can_snapshot(qp));

	qp->resp.res = NULL;
	KUNIT_EXPECT_TRUE(test, rxe_vhca_qp_can_snapshot(qp));

	qp->attr.max_dest_rd_atomic = 0;
	qp->resp.resources = NULL;
	qp->resp.opcode = IB_OPCODE_RC_RDMA_WRITE_FIRST;
	qp->resp.length = 2048;
	qp->resp.resid = 1024;
	KUNIT_EXPECT_TRUE(test, rxe_vhca_qp_can_snapshot(qp));
}

static struct kunit_case rxe_vhca_test_cases[] = {
	KUNIT_CASE(rxe_vhca_resp_snapshot_test),
	KUNIT_CASE(rxe_qp_resp_resource_resize_test),
	KUNIT_CASE(rxe_vhca_partial_send_test),
	KUNIT_CASE(rxe_vhca_queue_adoption_test),
	KUNIT_CASE(rxe_vhca_record_roundtrip_test),
	KUNIT_CASE(rxe_vhca_bad_magic_test),
	KUNIT_CASE(rxe_vhca_truncated_record_test),
	KUNIT_CASE(rxe_vhca_record_length_test),
	KUNIT_CASE(rxe_vhca_cq_lookup_test),
	KUNIT_CASE(rxe_vhca_qp_lookup_test),
	KUNIT_CASE(rxe_vhca_duplicate_context_test),
	KUNIT_CASE(rxe_vhca_duplicate_cq_test),
	KUNIT_CASE(rxe_vhca_incorrect_count_test),
	KUNIT_CASE(rxe_vhca_duplicate_resource_slot_test),
	KUNIT_CASE(rxe_vhca_resp_resource_roundtrip_test),
	KUNIT_CASE(rxe_vhca_resp_resource_validation_test),
	{}
};

static struct kunit_suite rxe_vhca_test_suite = {
	.name = "rxe_vhca",
	.test_cases = rxe_vhca_test_cases,
};

kunit_test_suite(rxe_vhca_test_suite);
