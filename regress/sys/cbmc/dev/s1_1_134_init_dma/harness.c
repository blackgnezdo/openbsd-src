/*
 * dev/s1_1_134_init_dma: mfii_initialise_firmware() in sys/dev/pci/mfii.c
 * (patch 1.134) fills the IOC_INIT descriptor with the CPU and the
 * controller reads it, so the descriptor's dma map must be synced
 * BUS_DMASYNC_PREWRITE before the controller is started and
 * BUS_DMASYNC_POSTWRITE when the transfer is over (bus_dma(9)).
 *
 * mfii.c is included and the real function runs on a static softc.  The
 * dma area of the descriptor comes from the mfii_dmamem_alloc model (a
 * CBMC_NEW area of the requested size with its own dma map); the other
 * areas the function touches (reply queue, sense, requests) are prepared
 * by the harness.  bus_dmamap_sync goes through the tag's _dmamap_sync,
 * a model that records, for the descriptor's map only, which sync
 * operations covered the whole area.  mfii_mfa_poll (the controller
 * reads the descriptor while it runs) is a model that asserts the
 * PREWRITE sync was done and then fails or succeeds; mfii_dmamem_free of
 * the descriptor asserts that the POSTWRITE sync was done after the poll.
 * scsi_io_get may fail (the function then returns early, not under test).
 *
 * Property: the descriptor is synced PREWRITE over its whole length
 * before the controller is started, and POSTWRITE over its whole length
 * before the dma memory is released, for either result of the poll.
 *
 * Not covered: the contents of the descriptor; the sync of the other
 * areas (reply queue, 1.135's sense and frame syncs); real cache
 * behaviour (the model only checks the calls); the leak of the dma
 * area when scsi_io_get fails (review note).
 */
#include "cbmc_harness.h"
#include "mfii.c"

static struct mfii_softc g_sc;
static struct mfii_dmamem g_other;
static struct bus_dmamap g_other_map;
static struct bus_dmamap *g_init_map;
static size_t g_init_size;
static int g_prewrite, g_postwrite, g_polled;

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o, bus_size_t l, int op)
{
	if (m != g_init_map)
		return;
	if (o == 0 && l == g_init_size) {
		if (op & BUS_DMASYNC_PREWRITE)
			g_prewrite = 1;
		if ((op & BUS_DMASYNC_POSTWRITE) && g_polled)
			g_postwrite = 1;
	}
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_sync,
};

struct mfii_dmamem *
model_dmamem_alloc(struct mfii_softc *sc, size_t size)
{
	struct mfii_dmamem *m = CBMC_NEW(struct mfii_dmamem);

	m->mdm_size = size;
	m->mdm_kva = CBMC_NEW_ARRAY(char, size);
	m->mdm_map = CBMC_NEW(struct bus_dmamap);
	g_init_map = m->mdm_map;
	g_init_size = size;
	return (m);
}

void
model_dmamem_free(struct mfii_softc *sc, struct mfii_dmamem *m)
{
	__CPROVER_assert(g_postwrite,
	    "the descriptor is synced POSTWRITE before its dma memory is released");
}

int
model_mfa_poll(struct mfii_softc *sc, struct mfii_ccb *ccb)
{
	__CPROVER_assert(g_prewrite,
	    "the descriptor is synced PREWRITE before the controller reads it");
	g_polled = 1;
	return (nondet_int());
}

void *
model_io_get(struct scsi_iopool *iopool, int flags)
{
	struct mfii_ccb *ccb;

	if (nondet_bool())
		return (NULL);
	ccb = CBMC_NEW(struct mfii_ccb);
	ccb->ccb_request = CBMC_NEW_ARRAY(char, MFII_REQUEST_SIZE);
	return (ccb);
}

void
model_scrub(struct mfii_ccb *ccb)
{
	/* mfii_scrub_ccb without the memsets of the frames (not under test) */
}

int
main(void)
{
	g_sc.sc_dmat = &g_tag;
	g_other_map.dm_segs[0].ds_addr = 0x1000;
	g_other.mdm_map = &g_other_map;
	g_other.mdm_size = 64;
	g_sc.sc_sense = &g_other;
	g_sc.sc_reply_postq = &g_other;
	g_sc.sc_requests = &g_other;
	g_sc.sc_reply_postq_depth = 16;

	mfii_initialise_firmware(&g_sc);
	return (0);
}
