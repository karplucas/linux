// SPDX-License-Identifier: GPL-2.0
/*
 * Replay a complete RXE device with both ends of an RC connection.
 * Run on an otherwise unused RXE device with the device and GID index.
 * Advance one receive halfway through a SEND in the saved image.
 */

#include "../../../../include/uapi/rdma/ib_user_ioctl_cmds.h"
#include "../../../../include/uapi/rdma/rxe_user_ioctl_cmds.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <infiniband/verbs.h>
#include <rdma/ib_user_verbs.h>
#include <rdma/rdma_user_ioctl_cmds.h>

/* Older installed <linux/stddef.h> lack it; the tree's rxe header uses it. */
#ifndef __DECLARE_FLEX_ARRAY
#define __DECLARE_FLEX_ARRAY(T, member) T member[0]
#endif
#include "../../../../include/uapi/rdma/rdma_user_rxe.h"

#define MSG		2048
#define HALF		(MSG / 2)
#define BUF		4096
#define RECV_WR_ID	7
#define OLD		0x11	/* M before the SEND */
#define FIRST_HALF	0xaa
#define SECOND_HALF	0xbb

/* struct rxe_alloc_ucontext_req */
struct rxe_uctx_req {
	uint32_t flags;
	uint32_t ufile_id;
	uint32_t reserved;
};
#define RXE_RESTORE_MODE (1u << 0)

#define QPT_RC		2	/* enum ib_qp_type */
#define QPS_RTS		3	/* enum ib_qp_state */
#define WC_RECV		128	/* enum ib_wc_opcode */
#define OP_SEND_FIRST	0	/* IB_OPCODE_RC_SEND_FIRST */
#define PSN_MASK	0xffffff

struct call {
	struct ib_uverbs_ioctl_hdr hdr;
	struct ib_uverbs_attr attrs[20];
};

static struct ibv_context *ctx;
static int sgid_index;
static int failed;

static void check(bool ok, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void check(bool ok, const char *fmt, ...)
{
	va_list ap;

	printf("  %-4s ", ok ? "ok" : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	if (!ok)
		failed = 1;
}

static bool is_rxe(const char *ibdev)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "/sys/class/infiniband/%s/parent", ibdev);
	return !access(path, F_OK);
}

static void call_init(struct call *c, uint16_t object, uint16_t method)
{
	memset(c, 0, sizeof(*c));
	c->hdr.object_id = object;
	c->hdr.method_id = method;
	c->hdr.driver_id = RDMA_DRIVER_RXE;
}

static struct ib_uverbs_attr *attr(struct call *c, uint16_t id, uint16_t len)
{
	struct ib_uverbs_attr *a = &c->attrs[c->hdr.num_attrs++];

	a->attr_id = id;
	a->len = len;
	a->flags = UVERBS_ATTR_F_MANDATORY;
	return a;
}

/* IDR, FD and const attributes carry the value itself. */
static void attr_val(struct call *c, uint16_t id, uint64_t val)
{
	attr(c, id, 0)->data = val;
}

/* Inputs of up to 8 bytes travel inline. */
static void attr_in(struct call *c, uint16_t id, const void *p, uint16_t len)
{
	struct ib_uverbs_attr *a = attr(c, id, len);

	if (len <= sizeof(a->data))
		memcpy(&a->data, p, len);
	else
		a->data = (uintptr_t)p;
}

static void attr_out(struct call *c, uint16_t id, void *p, uint16_t len)
{
	attr(c, id, len)->data = (uintptr_t)p;
}

static int call_do(int fd, struct call *c)
{
	c->hdr.length = sizeof(c->hdr) + c->hdr.num_attrs * sizeof(c->attrs[0]);
	return ioctl(fd, RDMA_VERBS_IOCTL, c) ? -errno : 0;
}

#include "rxe_vhca_probe.h"

static int restore_context(int fd)
{
	struct rxe_uctx_req req = { .flags = RXE_RESTORE_MODE, .ufile_id = 1 };
	uint8_t resp[512];
	struct call c;

	call_init(&c, UVERBS_OBJECT_DEVICE, UVERBS_METHOD_GET_CONTEXT);
	attr_in(&c, UVERBS_ATTR_UHW_IN, &req, sizeof(req));
	attr_out(&c, UVERBS_ATTR_UHW_OUT, resp, sizeof(resp));
	return call_do(fd, &c);
}

/* Returns the event file's FD, or -errno. */
static int async_alloc(int fd)
{
	struct call c;
	int ret;

	call_init(&c, UVERBS_OBJECT_ASYNC_EVENT, UVERBS_METHOD_ASYNC_EVENT_ALLOC);
	attr_val(&c, UVERBS_ATTR_ASYNC_EVENT_ALLOC_FD_HANDLE, 0);
	ret = call_do(fd, &c);
	return ret ? ret : (int)c.attrs[0].data;
}

static int write_alloc_pd(int fd, uint32_t *handle)
{
	struct {
		struct ib_uverbs_cmd_hdr hdr;
		struct ib_uverbs_alloc_pd core;
	} cmd = {};
	struct {
		struct ib_uverbs_alloc_pd_resp core;
		uint8_t drv[64];
	} resp = {};

	cmd.hdr.command = IB_USER_VERBS_CMD_ALLOC_PD;
	cmd.hdr.in_words = sizeof(cmd) / 4;
	cmd.hdr.out_words = sizeof(resp) / 4;
	cmd.core.response = (uintptr_t)&resp;
	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd))
		return -errno;
	*handle = resp.core.pd_handle;
	return 0;
}

static int restore_mr(int fd, uint32_t handle, uint32_t pd_handle, void *addr,
		      uint32_t key, uint32_t *lkey)
{
	uint64_t a = (uintptr_t)addr, length = BUF;
	uint32_t access = IBV_ACCESS_LOCAL_WRITE, rkey;
	struct call c;

	call_init(&c, UVERBS_OBJECT_RESTORE, UVERBS_METHOD_RESTORE_MR);
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_HANDLE, &handle, sizeof(handle));
	attr_val(&c, UVERBS_ATTR_RESTORE_MR_PD_HANDLE, pd_handle);
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_ADDR, &a, sizeof(a));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_LENGTH, &length, sizeof(length));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_IOVA, &a, sizeof(a));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_ACCESS_FLAGS, &access, sizeof(access));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_LKEY_HINT, &key, sizeof(key));
	attr_in(&c, UVERBS_ATTR_RESTORE_MR_RKEY_HINT, &key, sizeof(key));
	attr_out(&c, UVERBS_ATTR_RESTORE_MR_RESP_LKEY, lkey, sizeof(*lkey));
	attr_out(&c, UVERBS_ATTR_RESTORE_MR_RESP_RKEY, &rkey, sizeof(rkey));
	return call_do(fd, &c);
}

/* Returns events_reported, or -errno. */
static int destroy_qp(int fd, uint32_t handle)
{
	struct ib_uverbs_destroy_qp_resp resp = {};
	struct call c;
	int ret;

	call_init(&c, UVERBS_OBJECT_QP, UVERBS_METHOD_QP_DESTROY);
	attr_val(&c, UVERBS_ATTR_DESTROY_QP_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_DESTROY_QP_RESP, &resp, sizeof(resp));
	ret = call_do(fd, &c);
	return ret ? ret : (int)resp.events_reported;
}

static int destroy_cq(int fd, uint32_t handle)
{
	struct ib_uverbs_destroy_cq_resp resp = {};
	struct call c;

	call_init(&c, UVERBS_OBJECT_CQ, UVERBS_METHOD_CQ_DESTROY);
	attr_val(&c, UVERBS_ATTR_DESTROY_CQ_HANDLE, handle);
	attr_out(&c, UVERBS_ATTR_DESTROY_CQ_RESP, &resp, sizeof(resp));
	return call_do(fd, &c);
}

static int to_rts(struct ibv_qp *qp, uint32_t dest_qpn)
{
	struct ibv_qp_attr a;
	union ibv_gid gid;

	if (ibv_query_gid(ctx, 1, sgid_index, &gid))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_INIT;
	a.port_num = 1;
	a.qp_access_flags = IBV_ACCESS_LOCAL_WRITE;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT |
			  IBV_QP_ACCESS_FLAGS))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTR;
	a.path_mtu = IBV_MTU_1024;
	a.dest_qp_num = dest_qpn;
	a.max_dest_rd_atomic = 1;
	a.min_rnr_timer = 12;
	a.ah_attr.is_global = 1;
	a.ah_attr.grh.dgid = gid;
	a.ah_attr.grh.sgid_index = sgid_index;
	a.ah_attr.grh.hop_limit = 64;
	a.ah_attr.port_num = 1;
	if (ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
			  IBV_QP_DEST_QPN | IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC |
			  IBV_QP_MIN_RNR_TIMER))
		return -1;

	memset(&a, 0, sizeof(a));
	a.qp_state = IBV_QPS_RTS;
	a.timeout = 14;
	a.retry_cnt = 7;
	a.rnr_retry = 7;
	a.max_rd_atomic = 1;
	return ibv_modify_qp(qp, &a, IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
			     IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
}

/* Poll @cq for one completion, for up to 10 s. */
static int advance_receive(struct qp_image *x, void *buf, uint32_t lkey)
{
	struct rxe_vhca_qp qp;
	struct rxe_queue_buf *rq = x->rq.data;
	const struct rxe_recv_wqe *slot = (const void *)rq->data;
	size_t offset = sizeof(struct rxe_vhca_image_header);

	if (slot->wr_id != RECV_WR_ID || slot->dma.sge[0].lkey != lkey)
		return -EINVAL;
	while (offset + sizeof(struct rxe_vhca_record_header) <= image_len) {
		struct rxe_vhca_record_header record;
		uint64_t len;

		memcpy(&record, image + offset, sizeof(record));
		offset += sizeof(record);
		len = le64toh(record.length);
		if (len > image_len - offset)
			return -EINVAL;
		if (le32toh(record.type) == RXE_VHCA_RECORD_QP && len == sizeof(qp)) {
			memcpy(&qp, image + offset, sizeof(qp));
			if (le32toh(qp.header.uobject_handle) == x->handle) {
				qp.state.resp_opcode = htole32(OP_SEND_FIRST);
				qp.state.resp_psn = htole32((x->blob.resp_psn + 1) & PSN_MASK);
				qp.recv.wr_id = htole64(RECV_WR_ID);
				qp.recv.length = htole32(MSG);
				qp.recv.resid = htole32(MSG - HALF);
				qp.recv.num_sge = htole32(1);
				qp.recv.sge_offset = htole32(HALF);
				qp.recv.sge[0].addr = htole64((uintptr_t)buf);
				qp.recv.sge[0].length = htole32(MSG);
				qp.recv.sge[0].lkey = htole32(lkey);
				memcpy(image + offset, &qp, sizeof(qp));
				return 0;
			}
		}
		offset += len;
	}
	return -ENOENT;
}

static bool all(const uint8_t *p, size_t n, uint8_t v)
{
	while (n--)
		if (*p++ != v)
			return false;
	return true;
}

int main(int argc, char **argv)
{
	static struct qp_image x, sender;
	static struct cq_image xcq, scq;
	struct ibv_qp_init_attr qia;
	struct rxe_queue_buf *cq_ring;
	struct ibv_cq *x_cq, *s_cq;
	struct ibv_mr *m, *sm;
	struct ibv_qp *qx, *qs;
	struct ibv_device **list;
	uint32_t sm_handle, sm_key;
	struct ib_uverbs_wc rwc = {};
	struct ibv_pd *pd;
	char cdev[PATH_MAX];
	const char *ibdev;
	uint8_t *buf, *sbuf;
	uint32_t pd_handle = 0, m_handle, m_lkey, lkey = 0, qpn = 0, i;
	int n, ret, rfd, efd;

	if (argc != 3)
		return fprintf(stderr, "usage: %s <rxe ibdev> <sgid_index>\n", argv[0]), 2;
	ibdev = argv[1];
	sgid_index = atoi(argv[2]);
	if (!is_rxe(ibdev))
		return fprintf(stderr, "%s is not an rxe device, or does not exist\n", ibdev), 2;
	list = ibv_get_device_list(&n);
	for (i = 0; list && (int)i < n; i++)
		if (!strcmp(ibv_get_device_name(list[i]), ibdev)) {
			ctx = ibv_open_device(list[i]);
			snprintf(cdev, sizeof(cdev), "/dev/infiniband/%s", list[i]->dev_name);
		}
	if (!ctx)
		return fprintf(stderr, "cannot open %s\n", ibdev), 2;

	buf = aligned_alloc(BUF, BUF);
	sbuf = aligned_alloc(BUF, BUF);
	if (!buf || !sbuf)
		return fprintf(stderr, "buffers: %s\n", strerror(errno)), 2;
	memset(buf, OLD, BUF);
	memset(sbuf, FIRST_HALF, HALF);
	memset(sbuf + HALF, SECOND_HALF, MSG - HALF);

	pd = ibv_alloc_pd(ctx);
	x_cq = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	s_cq = ibv_create_cq(ctx, 4, NULL, NULL, 0);
	m = pd ? ibv_reg_mr(pd, buf, BUF, IBV_ACCESS_LOCAL_WRITE) : NULL;
	sm = pd ? ibv_reg_mr(pd, sbuf, BUF, 0) : NULL;
	if (!pd || !x_cq || !s_cq || !m || !sm)
		return fprintf(stderr, "pd/cq/mr: %s\n", strerror(errno)), 2;
	memset(&qia, 0, sizeof(qia));
	qia.send_cq = x_cq;
	qia.recv_cq = x_cq;
	qia.qp_type = IBV_QPT_RC;
	qia.cap.max_send_wr = 1;
	qia.cap.max_send_sge = 1;
	qia.cap.max_recv_wr = 2;
	qia.cap.max_recv_sge = 1;
	qx = ibv_create_qp(pd, &qia);
	qia.send_cq = s_cq;
	qia.recv_cq = s_cq;
	qs = ibv_create_qp(pd, &qia);
	if (!qx || !qs || to_rts(qx, qs->qp_num) || to_rts(qs, qx->qp_num))
		return fprintf(stderr, "RC pair on GID %d: %s\n", sgid_index,
			       strerror(errno)), 2;
	{
		struct ibv_sge sge = { .addr = (uintptr_t)buf, .length = MSG,
				       .lkey = m->lkey };
		struct ibv_recv_wr wr = { .wr_id = RECV_WR_ID, .sg_list = &sge,
					  .num_sge = 1 }, *bwr;

		if (ibv_post_recv(qx, &wr, &bwr))
			return fprintf(stderr, "post: %s\n", strerror(errno)), 2;
	}
	printf("== source: QP X 0x%x with a %u-byte receive posted, sender S 0x%x\n",
	       qx->qp_num, MSG, qs->qp_num);

	ret = suspend_vhca(ctx->cmd_fd, 1);
	if (ret)
		return fprintf(stderr, "SUSPEND_VHCA: %s\n", strerror(-ret)), 2;
	if (capture_pair(qx, x_cq, &x, &xcq) ||
	    capture_pair(qs, s_cq, &sender, &scq) || save_vhca(ctx->cmd_fd)) {
		suspend_vhca(ctx->cmd_fd, 0);
		return fprintf(stderr, "capture of the suspended device failed\n"), 2;
	}
	if (suspend_vhca(ctx->cmd_fd, 0))
		return fprintf(stderr, "source resume failed\n"), 2;
	m_handle = m->handle;
	m_lkey = m->lkey;
	sm_handle = sm->handle;
	sm_key = sm->lkey;
	if (advance_receive(&x, buf, m_lkey))
		return fprintf(stderr, "missing saved receive\n"), 2;
	if (ibv_destroy_qp(qx) ||
	    ibv_destroy_qp(qs) || ibv_dereg_mr(m) || ibv_dereg_mr(sm) ||
	    ibv_destroy_cq(x_cq) || ibv_destroy_cq(s_cq) ||
	    ibv_dealloc_pd(pd) || ibv_close_device(ctx))
		return fprintf(stderr, "source teardown failed\n"), 2;

	rfd = open(cdev, O_RDWR | O_CLOEXEC);
	ret = rfd < 0 ? -errno : restore_context(rfd);
	if (ret)
		return fprintf(stderr, "restore-mode GET_CONTEXT on %s: %s\n", cdev,
			       strerror(-ret)), 2;
	if (load_vhca(rfd) || map_pair(rfd, &x, &xcq) || map_pair(rfd, &sender, &scq))
		return fprintf(stderr, "LOAD_VHCA or pre-replay mmap failed\n"), 2;
	cq_ring = xcq.ring.data;
	ret = write_alloc_pd(rfd, &pd_handle);
	efd = ret ? ret : async_alloc(rfd);
	if (efd < 0)
		return fprintf(stderr, "PD or async file on the restore context: %s\n",
			       strerror(-efd)), 2;
	if (pd_handle == xcq.handle || pd_handle == m_handle || pd_handle == x.handle)
		return fprintf(stderr, "restore PD took a source handle %u\n", pd_handle), 2;

	printf("\n== restore\n");
	check(resume_vhca(rfd) == -ENODATA, "resume refuses incomplete replay");
	if (restore_cq(rfd, &scq, efd, false) ||
	    restore_qp(rfd, &sender, pd_handle, scq.handle, 0, efd, &qpn, false))
		return fprintf(stderr, "sender replay failed\n"), 2;
	ret = restore_cq(rfd, &xcq, efd, true);
	check(ret == -EOPNOTSUPP, "RESTORE_CQ rejects UHW_OUT: %s",
	      ret ? strerror(-ret) : "accepted");
	if (ret != -EOPNOTSUPP)
		return 2;
	ret = restore_cq(rfd, &xcq, efd, false);
	check(!ret, "RESTORE_CQ at handle %u: %s", xcq.handle, ret ? strerror(-ret) : "ok");
	ret = ret ? ret : restore_mr(rfd, m_handle, pd_handle, buf, m_lkey, &lkey);
	check(!ret && lkey == m_lkey, "RESTORE_MR at handle %u: lkey 0x%x (source 0x%x): %s",
	      m_handle, lkey, m_lkey, ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	if (restore_mr(rfd, sm_handle, pd_handle, sbuf, sm_key, &lkey) || lkey != sm_key)
		return fprintf(stderr, "sender MR replay failed\n"), 2;
	ret = restore_qp(rfd, &x, pd_handle, xcq.handle, 0, efd, &qpn, true);
	check(ret == -EOPNOTSUPP, "RESTORE_QP rejects UHW_OUT: %s",
	      ret ? strerror(-ret) : "accepted");
	if (ret != -EOPNOTSUPP)
		return 2;
	ret = restore_qp(rfd, &x, pd_handle, xcq.handle, 0, efd, &qpn, false);
	if (ret || qpn != x.qpn)
		return fprintf(stderr, "receiver replay failed\n"), 2;
	ret = resume_vhca(rfd);
	check(!ret, "thaw of the restore context: %s", ret ? strerror(-ret) : "ok");
	if (ret)
		return 2;
	ret = send_restored(rfd, &sender, scq.ring.data, sbuf, MSG, sm_key);
	check(!ret, "SEND from restored peer completes");
	ret = ring_poll(cq_ring, &rwc);
	check(!ret && !rwc.status && rwc.opcode == WC_RECV && rwc.qp_num == x.qpn &&
	      rwc.wr_id == RECV_WR_ID && rwc.byte_len == MSG,
	      "receive completion: wr_id %llu status %u opcode %u qpn 0x%x byte_len %u",
	      (unsigned long long)rwc.wr_id, rwc.status, rwc.opcode, rwc.qp_num,
	      rwc.byte_len);
	check(all(buf, HALF, OLD) && all(buf + HALF, MSG - HALF, SECOND_HALF) &&
	      all(buf + MSG, BUF - MSG, OLD),
	      "receive buffer: first half untouched, second half from the SEND's");
	printf("\n== destroy\n");
	ret = destroy_qp(rfd, x.handle);
	check(ret == 0, "QP: events_reported %d", ret);
	ret = destroy_cq(rfd, xcq.handle);
	check(!ret, "CQ: %s", ret ? strerror(-ret) : "ok");
	destroy_qp(rfd, sender.handle);
	destroy_cq(rfd, scq.handle);
	unmap_pair(&x, &xcq);
	unmap_pair(&sender, &scq);
	close(efd);
	close(rfd);
	free(buf);
	free(sbuf);
	printf("\n%s\n", failed ? "FAIL" : "PASS");
	return failed;
}
