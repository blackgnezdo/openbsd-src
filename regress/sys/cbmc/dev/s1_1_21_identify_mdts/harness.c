/*
 * dev/s1_1_21_identify_mdts: nvme_identify() of sys/dev/ic/nvme.c (patch
 * 1.21) derives a usable transfer limit from the controller's MDTS.
 *
 * nvme.c is included.  The softc is one static object set up as
 * nvme_attach leaves it before the call: sc_mps = 1 << (mpsmin + j)
 * with mpsmin = 12 .. PAGE_SHIFT (CAP.MPSMIN is already a shift,
 * nvmereg.h; nvme_attach rejects MPSMIN > PAGE_SHIFT) and
 * sc_mps <= 1 << PAGE_SHIFT, sc_mdts = MAXPHYS, sc_max_prpl =
 * sc_mdts / sc_mps, one free ccb on the list.  The controller's
 * Identify data is a CBMC_NEW struct nvm_identify_controller returned by
 * the nvme_dmamem_alloc model; mdts is an arbitrary u8, as a controller
 * supplies it.  nvme_poll completes the command (returns 0; the CQE
 * status of the command is covered by other targets).  Shift and signed
 * overflow checks are on, as the review states the stock expression is
 * undefined for mdts >= 31.
 *
 * Property: if nvme_identify succeeds, the limit it leaves is usable:
 * sc_mdts is a multiple of sc_mps, at least sc_mps and at most
 * NVME_MAXPHYS, sc_max_prpl >= 1 and equals sc_mdts / sc_mps; for MDTS 0
 * (no limit) the attach defaults stay; the ccb is returned.
 *
 * Not covered: architectures with PAGE_SHIFT > 12 (this is amd64: only
 * mpsmin = 12 and sc_mps = 4096 occur; with larger pages and a small
 * MDTS the same arithmetic could give sc_mdts < sc_mps there), the rest
 * of nvme_attach, the contents of the other Identify fields.
 */
#include "cbmc_harness.h"
#include "nvme.c"

static struct nvm_identify_controller *g_id;

struct nvme_dmamem *
model_dmamem_alloc(struct nvme_softc *sc, size_t size)
{
	struct nvme_dmamem *ndm = CBMC_NEW(struct nvme_dmamem);

	__CPROVER_assert(size == sizeof(*g_id),
	    "identify buffer has the Identify data size");
	ndm->ndm_size = size;
	ndm->ndm_kva = (caddr_t)g_id;
	return (ndm);
}

void
model_dmamem_free(struct nvme_softc *sc, struct nvme_dmamem *ndm)
{
	/* nvme_dmamem_free without the bus_dma method calls */
	free(ndm, M_DEVBUF, sizeof *ndm);
}

int
model_poll(struct nvme_softc *sc, struct nvme_queue *q, struct nvme_ccb *ccb,
    void (*fill)(struct nvme_softc *, struct nvme_ccb *, void *),
    u_int32_t ms)
{
	return (0);
}

int
main(void)
{
	static struct nvme_softc sc;
	struct nvme_ccb *ccb = CBMC_NEW(struct nvme_ccb);
	u_int mpsmin = 12 + nondet_uint() % (PAGE_SHIFT - 12 + 1);
	u_int mpsshift = mpsmin + nondet_uint() % (PAGE_SHIFT - mpsmin + 1);
	int rv;

	g_id = CBMC_NEW(struct nvm_identify_controller);
	g_id->mdts = nondet_uchar();

	sc.sc_mps = (size_t)1 << mpsshift;
	sc.sc_mdts = MAXPHYS;
	sc.sc_max_prpl = sc.sc_mdts / sc.sc_mps;
	SIMPLEQ_INIT(&sc.sc_ccb_list);
	SIMPLEQ_INSERT_TAIL(&sc.sc_ccb_list, ccb, ccb_entry);

	rv = nvme_identify(&sc, mpsmin);

	__CPROVER_assert(SIMPLEQ_FIRST(&sc.sc_ccb_list) == ccb,
	    "nvme_identify returns its ccb");
	if (rv == 0) {
		__CPROVER_assert(sc.sc_mdts >= sc.sc_mps,
		    "identify: sc_mdts is at least one controller page");
		__CPROVER_assert(sc.sc_mdts <= NVME_MAXPHYS,
		    "identify: sc_mdts is at most NVME_MAXPHYS");
		__CPROVER_assert(sc.sc_mdts % sc.sc_mps == 0,
		    "identify: sc_mdts is a whole number of pages");
		__CPROVER_assert(sc.sc_max_prpl >= 1 &&
		    sc.sc_max_prpl == sc.sc_mdts / sc.sc_mps,
		    "identify: sc_max_prpl is at least 1 and sc_mdts / sc_mps");
		if (g_id->mdts == 0)
			__CPROVER_assert(sc.sc_mdts == MAXPHYS,
			    "identify: MDTS 0 keeps the default limit");
	}
	return (0);
}
