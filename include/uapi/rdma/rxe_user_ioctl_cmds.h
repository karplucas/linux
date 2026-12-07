/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB) */
/*
 * Copyright (c) 2026, rxe CRIU migration. All rights reserved.
 *
 * Driver-private uverbs ioctl namespace for the Soft-RoCE (rxe) device.
 * Object/method/attr ids are scoped to the rxe driver (RDMA_DRIVER_RXE)
 * and never collide with another provider's ids.
 *
 * QUERY_CQ and QUERY_QP report queue offsets and allocation lengths.
 * The vHCA stream carries private device state. CRIU saves the mapped
 * pages through its normal memory path.
 *
 *   QUERY_SRQ  dump-side query for a basic user SRQ: its ring mmap
 *             offset, size, limit and cursors as a struct
 *             rxe_restore_srq_req, its userspace handle and, optionally,
 *             the image of the receives posted but not yet consumed.
 */
#ifndef RXE_USER_IOCTL_CMDS_H
#define RXE_USER_IOCTL_CMDS_H

#include <linux/types.h>
#include "rxe_vhca_ioctl.h"

enum rxe_ib_objects {
	RXE_IB_OBJECT_MIGRATE = (1U << UVERBS_ID_NS_SHIFT),
};

enum rxe_ib_migrate_methods {
	/* Keep method IDs append-only. */
	RXE_IB_METHOD_QUERY_QP = (1U << UVERBS_ID_NS_SHIFT) + 1,
	RXE_IB_METHOD_QUERY_CQ = (1U << UVERBS_ID_NS_SHIFT) + 2,
	RXE_IB_METHOD_QUERY_SRQ = (1U << UVERBS_ID_NS_SHIFT) + 4,
};

enum rxe_ib_query_qp_attrs {
	RXE_IB_ATTR_QUERY_QP_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	RXE_IB_ATTR_QUERY_QP_RESP_BLOB,
	/*
	 * The QP's userspace async-event cookie (ib_qp_user_handle), which
	 * is not standard-queryable.
	 */
	RXE_IB_ATTR_QUERY_QP_RESP_USER_HANDLE,
	/*
	 * In-flight SQ ring image (optional): the live [consumer, producer)
	 * subspan, round-tripped opaquely into the RESTORE_QP UHW_IN tail.
	 * Byte length is reported in rxe_restore_qp_req::sq_image_bytes;
	 * absent/zero-length for a drained QP. Attr ids +4/+5 (RQ / responder
	 * resources) are added by the following commits.
	 */
	RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE,
	/*
	 * In-flight RQ ring image (optional): the live [consumer, producer)
	 * subspan, sized by rxe_restore_qp_req::rq_image_bytes. Absent for a
	 * drained or SRQ-fed QP. Attr id +5 (responder resources) is added by
	 * the following commit.
	 */
	RXE_IB_ATTR_QUERY_QP_RESP_RQ_IMAGE,
	/*
	 * In-flight responder-resources image (optional): the RC responder's
	 * max_dest_rd_atomic-entry duplicate-read / atomic replay table,
	 * emitted verbatim. Byte length is reported in
	 * rxe_restore_qp_req::res_image_bytes; absent for a drained QP or one
	 * with no inbound RDMA-read/atomic capacity.
	 */
	RXE_IB_ATTR_QUERY_QP_RESP_RES,
	/*
	 * The message the responder is part way through (optional), a
	 * struct rxe_qp_resp_image of rxe_restore_qp_req::resp_image_bytes.
	 * Absent between messages. The query fails with -EAGAIN for a SEND
	 * in progress that holds no receive, which the datapath never leaves.
	 */
	RXE_IB_ATTR_QUERY_QP_RESP_RESPONDER,
};

enum rxe_ib_query_cq_attrs {
	RXE_IB_ATTR_QUERY_CQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	RXE_IB_ATTR_QUERY_CQ_RESP_BLOB,
	/*
	 * In-flight CQE ring image (optional): a variable-length raw byte
	 * region appended on QUERY_CQ. Length is reported in
	 * rxe_query_cq_resp::cqe_image_bytes. Declared now so the ABI is
	 * stable, but left unfilled (zero-length) until the in-flight CQ
	 * slice; a drained CQ carries no unreaped completions.
	 */
	RXE_IB_ATTR_QUERY_CQ_RESP_CQE_IMAGE,
};

enum rxe_ib_query_srq_attrs {
	RXE_IB_ATTR_QUERY_SRQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	/* struct rxe_restore_srq_req */
	RXE_IB_ATTR_QUERY_SRQ_RESP_BLOB,
	/* The SRQ's userspace async-event cookie (ib_srq_user_handle). */
	RXE_IB_ATTR_QUERY_SRQ_RESP_USER_HANDLE,
	/*
	 * In-flight WQE image (optional): the receives posted but not yet
	 * consumed, the ring's [consumer, producer) span in order, sized by
	 * rxe_restore_srq_req::wqe_image_bytes. Absent for an empty SRQ.
	 */
	RXE_IB_ATTR_QUERY_SRQ_RESP_WQE_IMAGE,
};

#endif
