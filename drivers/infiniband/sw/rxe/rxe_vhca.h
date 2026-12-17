/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
#ifndef RXE_VHCA_H
#define RXE_VHCA_H

#include <linux/bits.h>
#include <linux/types.h>
#include <rdma/rdma_user_rxe.h>

#include "rxe_vhca_image.h"

struct rxe_vhca_qp_timers {
	bool retrans_pending;
	bool rnr_pending;
	u64 retrans_remaining_ns;
	u64 rnr_remaining_ns;
};

struct rxe_vhca_qp_runtime {
	struct rxe_vhca_recv recv;
	u64 resp_va;
	u64 resp_offset;
	u32 resp_resid;
	u32 resp_rkey;
	u32 resp_length;
};

enum rxe_vhca_resp_resource_type {
	RXE_VHCA_RESP_RESOURCE_EMPTY,
	RXE_VHCA_RESP_RESOURCE_READ,
	RXE_VHCA_RESP_RESOURCE_ATOMIC,
	RXE_VHCA_RESP_RESOURCE_ATOMIC_WRITE,
	RXE_VHCA_RESP_RESOURCE_FLUSH,
};

enum rxe_vhca_resp_resource_state {
	RXE_VHCA_RESP_RESOURCE_NEXT,
	RXE_VHCA_RESP_RESOURCE_NEW,
	RXE_VHCA_RESP_RESOURCE_REPLAY,
};

#define RXE_VHCA_RESP_RESOURCE_F_REPLAY	BIT(0)

struct rxe_vhca_resp_resource {
	__le32 slot;
	__le32 type;
	__le32 flags;
	__le32 state;
	__le32 first_psn;
	__le32 last_psn;
	__le32 cur_psn;
	__le32 reserved;
	union {
		struct {
			__le64 va_org;
			__le64 va;
			__le32 rkey;
			__le32 length;
			__le32 resid;
			__le32 reserved;
		} read;
		struct {
			__le64 orig_val;
			__le64 reserved[3];
		} atomic;
		struct {
			__le64 va;
			__le32 length;
			u8 type;
			u8 level;
			__le16 reserved;
			__le64 reserved2[2];
		} flush;
		u8 raw[32];
	} data;
};

#endif /* RXE_VHCA_H */
