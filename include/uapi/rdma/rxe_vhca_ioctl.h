/* SPDX-License-Identifier: ((GPL-2.0 WITH Linux-syscall-note) OR Linux-OpenIB) */
#ifndef RXE_VHCA_IOCTL_H
#define RXE_VHCA_IOCTL_H

#include <rdma/ib_user_ioctl_cmds.h>

/*
 * SUSPEND_VHCA parks (1) or releases (0) all source user QPs.
 * REGISTER_CONTEXT associates the source ufile ID with its image records.
 * CREATE_SAVE_FD returns an immutable snapshot of the suspended device.
 * Write the entire image to CREATE_LOAD_FD before submitting LOAD_VHCA.
 * LOAD_VHCA binds restore contexts and exposes inactive queue mappings at
 * saved byte offsets. Restore the pages and replay objects before calling
 * RESUME_VHCA to validate the queues and enable execution.
 */
enum rxe_ib_vhca_objects {
	RXE_IB_OBJECT_VHCA_STREAM = (1U << UVERBS_ID_NS_SHIFT) + 1,
};

enum rxe_ib_vhca_methods {
	RXE_IB_METHOD_REGISTER_CONTEXT = (1U << UVERBS_ID_NS_SHIFT) + 5,
	RXE_IB_METHOD_SUSPEND_VHCA = (1U << UVERBS_ID_NS_SHIFT) + 6,
	RXE_IB_METHOD_RESUME_VHCA = (1U << UVERBS_ID_NS_SHIFT) + 7,
};

enum rxe_ib_suspend_vhca_attrs {
	RXE_IB_ATTR_SUSPEND_VHCA = (1U << UVERBS_ID_NS_SHIFT),
};

enum rxe_ib_register_context_attrs {
	RXE_IB_ATTR_REGISTER_CONTEXT_UFILE_ID = (1U << UVERBS_ID_NS_SHIFT),
};

enum rxe_ib_vhca_stream_methods {
	RXE_IB_METHOD_CREATE_SAVE_FD = (1U << UVERBS_ID_NS_SHIFT),
	RXE_IB_METHOD_CREATE_LOAD_FD = (1U << UVERBS_ID_NS_SHIFT) + 1,
	RXE_IB_METHOD_LOAD_VHCA = (1U << UVERBS_ID_NS_SHIFT) + 2,
};

enum rxe_ib_create_save_fd_attrs {
	RXE_IB_ATTR_CREATE_SAVE_FD_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

enum rxe_ib_create_load_fd_attrs {
	RXE_IB_ATTR_CREATE_LOAD_FD_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
	RXE_IB_ATTR_CREATE_LOAD_FD_LENGTH,
};

enum rxe_ib_load_vhca_attrs {
	RXE_IB_ATTR_LOAD_VHCA_HANDLE = (1U << UVERBS_ID_NS_SHIFT),
};

#endif
