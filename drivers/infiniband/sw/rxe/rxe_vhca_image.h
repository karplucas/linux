/* SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB */
#ifndef RXE_VHCA_IMAGE_H
#define RXE_VHCA_IMAGE_H

#include <linux/types.h>

#define RXE_VHCA_IMAGE_MAGIC	0x56455852

enum rxe_vhca_record_type {
	RXE_VHCA_RECORD_CONTEXT = 1,
	RXE_VHCA_RECORD_CQ,
	RXE_VHCA_RECORD_QP,
	RXE_VHCA_RECORD_RESP_RESOURCE,
	RXE_VHCA_RECORD_SRQ,
};

struct rxe_vhca_image_header {
	__le32 magic;
};

struct rxe_vhca_record_header {
	__le32 type;
	__le32 flags;
	__le64 length;
};

struct rxe_vhca_context_header {
	__le32 ufile_id;
	__le32 cq_count;
	__le32 qp_count;
	__le32 srq_count;
};

/* Offsets are bytes. A zero RQ descriptor identifies an SRQ-backed QP. */
struct rxe_vhca_queue {
	__le64 offset;
	__le32 index_mask;
	__le32 elem_size;
	__le32 log2_elem_size;
	__le32 map_size;
};

struct rxe_vhca_cq {
	struct rxe_vhca_queue queue;
	__le32 uobject_handle;
	__le32 notify;
};

struct rxe_vhca_srq {
	struct rxe_vhca_queue queue;
	__le32 uobject_handle;
	__le32 limit;
};

struct rxe_vhca_qp_header {
	struct rxe_vhca_queue sq;
	struct rxe_vhca_queue rq;
	__le32 uobject_handle;
	__le32 resp_resource_count;
};

struct rxe_vhca_ip_address {
	__le16 family;
	__le16 port;
	__le32 flowinfo;
	__u8 address[16];
	__le32 scope_id;
};

struct rxe_vhca_av {
	__u8 port_num;
	__u8 network_type;
	__u8 dmac[6];
	__u8 dgid[16];
	__le32 flow_label;
	__u8 sgid_index;
	__u8 hop_limit;
	__u8 traffic_class;
	__u8 reserved;
	struct rxe_vhca_ip_address sgid_addr;
	struct rxe_vhca_ip_address dgid_addr;
};

struct rxe_vhca_qp_state {
	struct rxe_vhca_av av;
	__le64 sq_vm_pgoff;
	__le64 rq_vm_pgoff;
	__le32 qpn;
	__le32 dest_qp_num;
	__le32 qkey;
	__le32 sq_psn;
	__le32 rq_psn;
	__le32 qp_access_flags;
	__le32 max_rd_atomic;
	__le32 max_dest_rd_atomic;
	__le32 req_psn;
	__le32 comp_psn;
	__le32 resp_psn;
	__le32 resp_msn;
	__le32 req_wqe_index;
	__le32 ssn;
	__le32 resp_ack_psn;
	__le32 resp_opcode;
	__le32 resp_status;
	__le64 resp_va;
	__le64 resp_offset;
	__le32 resp_resid;
	__le32 resp_rkey;
	__le32 resp_length;
	__le32 reserved3;
	__le32 res_head;
	__le32 res_tail;
	__le16 pkey_index;
	__u8 path_mtu;
	__u8 retry_cnt;
	__u8 rnr_retry;
	__u8 retry_cnt_left;
	__u8 rnr_retry_left;
	__u8 min_rnr_timer;
	__u8 timeout;
	__u8 port_num;
	__u8 sq_sig_all;
	__u8 resp_aeth_syndrome;
	__u8 retrans_pending;
	__u8 rnr_pending;
	__u8 reserved[2];
	__le64 retrans_remaining_ns;
	__le64 rnr_remaining_ns;
};

struct rxe_vhca_recv {
	__le64 wr_id;
	__le32 length;
	__le32 resid;
	__le32 cur_sge;
	__le32 num_sge;
	__le32 sge_offset;
	__le32 reserved;
	struct {
		__le64 addr;
		__le32 length;
		__le32 lkey;
	} sge[32];
};

struct rxe_vhca_qp {
	struct rxe_vhca_recv recv;
	struct rxe_vhca_qp_header header;
	struct rxe_vhca_qp_state state;
};

#endif /* RXE_VHCA_IMAGE_H */
