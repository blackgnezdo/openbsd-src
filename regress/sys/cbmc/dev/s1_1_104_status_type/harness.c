/*
 * dev/s1_1_104_status_type: the completion handlers of sys/dev/ic/nvme.c
 * changed by patch 1.104 report success only when the CQE status has
 * status code type 0 (generic) and status code 0 (successful).
 *
 * nvme.c is included, with HIBERNATE defined so that
 * nvme_hibernate_admin_cmd (one of the four sites) is compiled.  main
 * runs one of three handlers with an arbitrary 16 bit CQE flags word
 * (phase bit, SC bits 8:1, SCT bits 11:9, CRD/M/DNR bits 15:12 all
 * arbitrary): nvme_scsi_io_done and nvme_scsi_sync_done on a ccb with a
 * scsi_xfer cookie (scsi_done has no body: only xs->error is
 * observed), and nvme_hibernate_admin_cmd on an admin queue whose CQ
 * slot holds the flags (phase bit chosen as the queue expects, cid
 * matching or not).  The bus_dma and bus_space tags are models whose
 * methods do nothing; the admin queue ops are the kernel's.
 *
 * Property, stated with the NVMe layout (SC = bits 8:1, SCT = bits
 * 11:9) and not the kernel's macros: xs->error is XS_NOERROR exactly
 * when SCT == 0 and SC == 0 (else XS_DRIVER_STUFFUP); nvme_hibernate_
 * admin_cmd returns 0 exactly when SCT == 0, SC == 0 and the CQE's cid
 * is the command's, else EIO.
 *
 * Not covered: nvme_hibernate_io (its failing-status test is the same
 * expression; it needs the hibernate page, the scsibus walk and the
 * sleepless polling state, and is only checked by reading), the SQ side,
 * data transfer handling in nvme_scsi_io_done (dm_nsegs 0..3 only).
 */
#define HIBERNATE 1
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvme_softc g_sc;
static struct bus_dmamap g_map;

static void
model_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o,
    bus_size_t l, int op)
{
}

static void
model_dmamap_unload(bus_dma_tag_t t, bus_dmamap_t m)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_dmamap_sync,
	._dmamap_unload = model_dmamap_unload,
};

static void
model_write4(bus_space_handle_t h, bus_size_t o, u_int32_t v)
{
}
static const struct x86_bus_space_ops g_ops = {
	.write_4 = model_write4,
};

static void
model_delay(int us)
{
}
void (*delay_func)(int) = model_delay;

static const struct nvme_ops g_nvme_ops = {
	.op_sq_enter_locked = nvme_op_sq_enter_locked,
	.op_sq_leave_locked = nvme_op_sq_leave_locked,
};

#define SC_(f)	(((f) >> 1) & 0xff)
#define SCT_(f)	(((f) >> 9) & 0x7)

int
main(void)
{
	static struct scsi_xfer xs;
	static struct nvme_ccb ccb;
	static struct nvme_queue q;
	static struct nvme_dmamem sqm, cqm;
	static struct nvme_sqe sqring[2], sqe;
	static struct nvme_cqe cqring[2], cqe;
	unsigned which = nondet_uint() % 3;
	u_int16_t flags = nondet_ushort();
	int rv, cidok;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iot = &g_ops;
	g_sc.sc_ops = &g_nvme_ops;
	g_map.dm_nsegs = nondet_uint() % 4;

	if (which < 2) {
		ccb.ccb_cookie = &xs;
		ccb.ccb_dmamap = &g_map;
		ccb.ccb_cqe_flags = flags;
		xs.error = nondet_int();
		if (which == 0) {
			static struct nvme_dmamem prpls;
			prpls.ndm_map = &g_map;
			g_sc.sc_ccb_prpls = &prpls;
			nvme_scsi_io_done(&g_sc, &ccb);
		} else
			nvme_scsi_sync_done(&g_sc, &ccb);
		__CPROVER_assert((xs.error == XS_NOERROR) ==
		    (SCT_(flags) == 0 && SC_(flags) == 0),
		    "xs->error is XS_NOERROR exactly for status type 0, code 0");
		__CPROVER_assert(xs.error == XS_NOERROR ||
		    xs.error == XS_DRIVER_STUFFUP, "xs->error is set");
	} else {
		int cid = 1 + nondet_uint() % 2;

		q.q_entries = 2;
		q.q_cq_head = nondet_uint() % 2;
		q.q_cq_phase = nondet_bool() ? NVME_CQE_PHASE : 0;
		sqm.ndm_kva = (caddr_t)sqring;
		sqm.ndm_map = &g_map;
		cqm.ndm_kva = (caddr_t)cqring;
		cqm.ndm_map = &g_map;
		q.q_sq_dmamem = &sqm;
		q.q_cq_dmamem = &cqm;
		g_sc.sc_admin_q = &q;
		cqring[q.q_cq_head].flags = (flags & ~NVME_CQE_PHASE) |
		    q.q_cq_phase;
		cqring[q.q_cq_head].cid = nondet_bool() ? cid : cid + 1;
		flags = cqring[q.q_cq_head].flags;
		cidok = cqring[q.q_cq_head].cid == cid;
		rv = nvme_hibernate_admin_cmd(&g_sc, &sqe, &cqe, cid);
		__CPROVER_assert((rv == 0) == (SCT_(flags) == 0 &&
		    SC_(flags) == 0 && cidok),
		    "hibernate admin cmd: success only for status type 0, code 0");
	}
	return (0);
}
