/*
 * dev/s1_1_135_frame_dma: mfii_start() and mfii_done() in
 * sys/dev/pci/mfii.c (patch 1.135) must sync the command's sense buffer
 * and MFI frame (separate areas of sc_sense and sc_mfi) as well as its
 * request frame: PREREAD|PREWRITE before the command is posted to the
 * controller, POSTREAD|POSTWRITE before the command is completed.
 *
 * mfii.c is included.  One static ccb (smid 1) with its sense and frame
 * offsets inside three dma areas with their own maps; bus_dmamap_sync
 * goes through the tag's _dmamap_sync, a model that records PRE and POST
 * syncs of the ccb's sense and frame ranges (exact offset and size).  The
 * doorbell write (sc_iot->write_8, in mfii_start) is a model that asserts
 * both PRE syncs were done.  The real command flow runs: mfii_start, then
 * mfii_postq (an interrupt reaping the reply descriptor of smid 1).
 * mfii_poll is this flow with a polling loop around mfii_postq and
 * mfii_poll_done as the callback.  ccb_done is a model that asserts
 * both POST syncs were done.
 *
 * Property: a command that goes through mfii_start and the completion
 * path (mfii_postq -> mfii_done) has the PRE syncs
 * of sense and frame before the doorbell write and the POST syncs of
 * sense and frame before its done callback.
 *
 * Not covered: mfii_mfa_poll, which starts a command (so it does the PRE
 * syncs) and polls for completion without mfii_done, so it never does
 * the POST syncs of sense and frame (review concern): it is only used for
 * the IOC INIT frame in mfii_initialise_firmware, which uses neither
 * area; commands with data or sgl (their syncs are older code); real
 * cache behaviour; several ccbs.
 */
#include "cbmc_harness.h"
#include "mfii.c"

#define SENSE_OFF	(MFI_SENSE_SIZE * 3)
#define FRAME_OFF	(MFI_FRAME_SIZE * 3)

static struct mfii_softc g_sc;
static struct mfii_ccb g_ccb;
static struct mfii_dmamem g_sense, g_mfi, g_requests, g_postq_mdm;
static struct bus_dmamap g_sense_map, g_mfi_map, g_requests_map, g_postq_map;
static struct mpii_reply_descr g_postq[1];
static int g_pre_sense, g_pre_mfi, g_post_sense, g_post_mfi;

#define PRE (BUS_DMASYNC_PREREAD | BUS_DMASYNC_PREWRITE)
#define POST (BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE)

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o, bus_size_t l, int op)
{
	if (m == &g_sense_map && o == SENSE_OFF && l == MFI_SENSE_SIZE) {
		if ((op & PRE) == PRE)
			g_pre_sense = 1;
		if ((op & POST) == POST)
			g_post_sense = 1;
	}
	if (m == &g_mfi_map && o == FRAME_OFF && l == MFI_FRAME_SIZE) {
		if ((op & PRE) == PRE)
			g_pre_mfi = 1;
		if ((op & POST) == POST)
			g_post_mfi = 1;
	}
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_sync,
};

static void
model_write8(bus_space_handle_t h, bus_size_t o, u_int64_t v)
{
	__CPROVER_assert(g_pre_sense,
	    "sense buffer synced PREREAD|PREWRITE before the command is posted");
	__CPROVER_assert(g_pre_mfi,
	    "MFI frame synced PREREAD|PREWRITE before the command is posted");
}

static const struct x86_bus_space_ops g_ops = {
	.write_8 = model_write8,
};

static void
model_done(struct mfii_softc *sc, struct mfii_ccb *ccb)
{
	__CPROVER_assert(g_post_sense,
	    "sense buffer synced POSTREAD|POSTWRITE before the command completes");
	__CPROVER_assert(g_post_mfi,
	    "MFI frame synced POSTREAD|POSTWRITE before the command completes");
}

int
main(void)
{
	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iot = &g_ops;
	g_sense.mdm_map = &g_sense_map;
	g_mfi.mdm_map = &g_mfi_map;
	g_requests.mdm_map = &g_requests_map;
	g_sc.sc_sense = &g_sense;
	g_sc.sc_mfi = &g_mfi;
	g_sc.sc_requests = &g_requests;
	g_postq_mdm.mdm_map = &g_postq_map;
	g_postq_mdm.mdm_kva = (caddr_t)g_postq;
	g_postq_mdm.mdm_size = sizeof(g_postq);
	g_sc.sc_reply_postq = &g_postq_mdm;
	g_sc.sc_reply_postq_depth = 1;
	g_sc.sc_ccb = &g_ccb;

	g_ccb.ccb_smid = 1;
	g_ccb.ccb_sense_offset = SENSE_OFF;
	g_ccb.ccb_mfi_offset = FRAME_OFF;
	g_ccb.ccb_request_offset = MFII_REQUEST_SIZE;
	g_ccb.ccb_done = model_done;

	/* the controller's reply for smid 1 is already in the queue */
	g_postq[0].reply_flags = MPII_REPLY_DESCR_SCSI_IO_SUCCESS;
	g_postq[0].smid = 1;
	g_postq[0].data = 0;

	mfii_start(&g_sc, &g_ccb);
	mfii_postq(&g_sc);
	return (0);
}
