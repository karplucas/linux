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

struct rxe_vhca_writer {
	u8 *data;
	size_t capacity;
	size_t length;
};

struct rxe_vhca_reader {
	const u8 *data;
	size_t length;
	size_t offset;
};

struct rxe_vhca_record {
	const u8 *payload;
	size_t length;
	u32 type;
	u32 flags;
};

struct rxe_restore_qp_req;
struct resp_res;
struct rxe_dev;
struct rxe_ucontext;
struct rxe_qp;

bool rxe_vhca_qp_can_snapshot(const struct rxe_qp *qp);
int rxe_restore_receive(struct rxe_qp *qp, const struct rxe_vhca_recv *recv);
int rxe_vhca_writer_init(struct rxe_vhca_writer *writer, void *data,
			 size_t capacity);
int rxe_vhca_write_record(struct rxe_vhca_writer *writer, u32 type,
			  u32 flags, const void *payload, size_t length);
int rxe_vhca_reader_init(struct rxe_vhca_reader *reader, const void *data,
			 size_t length);
int rxe_vhca_read_record(struct rxe_vhca_reader *reader,
			 struct rxe_vhca_record *record);
int rxe_vhca_validate_contexts(const void *data, size_t length);
int rxe_vhca_index_contexts(struct rxe_dev *rxe);
int rxe_vhca_load_file(struct rxe_dev *rxe, struct file *image);
void rxe_vhca_clear_contexts(struct rxe_dev *rxe);
int rxe_vhca_bind_context(struct rxe_dev *rxe, struct rxe_ucontext *uc);
void rxe_vhca_unbind_context(struct rxe_dev *rxe, u32 ufile_id);
bool rxe_vhca_ready(struct rxe_dev *rxe);
int rxe_vhca_find_cq(void *data, size_t length, u32 ufile_id,
		     u32 uobject_handle, struct rxe_vhca_cq *cq);
int rxe_vhca_find_srq(void *data, size_t length, u32 ufile_id,
		     u32 uobject_handle, struct rxe_vhca_srq *srq);
int rxe_vhca_find_qp(void *data, size_t length, u32 ufile_id,
		     u32 uobject_handle, struct rxe_restore_qp_req *state,
		     struct resp_res **resources,
		     struct rxe_vhca_qp_timers *timers,
		     struct rxe_vhca_qp_runtime *runtime);
int rxe_vhca_encode_resp_resource(struct rxe_vhca_resp_resource *record,
				  u32 slot, const struct resp_res *resource);
int rxe_vhca_decode_resp_resource(const struct rxe_vhca_resp_resource *record,
				  u32 slots, struct resp_res *resource);
int rxe_vhca_encode_qp_state(struct rxe_vhca_qp_state *image,
			     const struct rxe_restore_qp_req *state);
int rxe_vhca_decode_qp_state(const struct rxe_vhca_qp_state *image,
			     struct rxe_restore_qp_req *state);

#endif /* RXE_VHCA_H */
