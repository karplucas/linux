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
	/* Reserved compatibility attributes. RXE no longer emits queue data. */
	RXE_IB_ATTR_QUERY_QP_RESP_SQ_IMAGE,
	RXE_IB_ATTR_QUERY_QP_RESP_RQ_IMAGE,
};

enum rxe_ib_query_cq_attrs {
	RXE_IB_ATTR_QUERY_CQ_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	RXE_IB_ATTR_QUERY_CQ_RESP_BLOB,
	/* Reserved compatibility attribute. RXE no longer emits queue data. */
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
	/* Request staging in SAVE/LOAD_VHCA and return the mmap length. */
	RXE_IB_ATTR_QUERY_SRQ_RESP_QUEUE_SIZE,
};

#endif
