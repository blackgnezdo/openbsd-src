/*
 * dev/s1_1_108_abort_link: the abort queue of sys/dev/pci/mfii.c
 * (patch 1.108).  A timed out command sits on sc_abort_list until
 * mfii_abort_task runs; a completion that arrives before that puts the
 * ccb on mfii_postq's local completion list, which must not use the link
 * the abort list uses.
 *
 * mfii.c is included.  Two in-flight ccbs A, B (smid 1, 2, each with an
 * xs on an LD bus), both timed out in that order by the real
 * mfii_scsi_cmd_tmo.  Then the real mfii_postq runs over a reply post
 * queue holding a completion for an arbitrary subset of {A, B} (the
 * ccbs' done callback is a model that only counts), then the real
 * mfii_abort_task runs.  Free ccbs for the abort commands come from
 * sc_ccb_freeq through the real mfii_get_ccb (scsi_io_get is a model
 * for it); mfii_start is a model that records which smid a task
 * management request aborts.
 *
 * Property: every command that timed out gets exactly one abort,
 * whether or not it completed before the abort task ran (the completion
 * does not lose the abort of the other command).
 *
 * Not covered: more than two ccbs, timeouts after the abort task took
 * the list, concurrency (the three steps run one after another in the
 * one order in which the race matters), what mfii_scsi_cmd_abort_done
 * does, the polled and PD paths.
 */
#include "cbmc_harness.h"
#include "mfii.c"

#define NCMD 2
#define NCCB 4

static struct mfii_softc g_sc;
static struct mfii_ccb g_ccbs[NCCB];
static struct scsi_xfer g_xs[NCMD];
static struct scsi_link g_link;
static struct scsibus_softc g_bus;
static struct mfii_pd_softc g_pd;
static struct mfii_pd_dev_handles g_handles;
static struct bus_dmamap g_map;
static struct mfii_dmamem g_mdm, g_postq_mdm;
static struct mpii_reply_descr g_postq[NCCB];
static int g_aborted[NCCB + 1];
static int g_completed[NCMD];

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o, bus_size_t l, int op)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_sync,
};

void
model_done(struct mfii_softc *sc, struct mfii_ccb *ccb)
{
	g_completed[ccb->ccb_smid - 1] = 1;
}

void
model_start(struct mfii_softc *sc, struct mfii_ccb *ccb)
{
	struct mfii_task_mgmt *msg = ccb->ccb_request;

	if (msg->mpii_request.function == MPII_FUNCTION_SCSI_TASK_MGMT &&
	    msg->mpii_request.task_type == MPII_SCSI_TASK_ABORT_TASK)
		g_aborted[lemtoh16(&msg->mpii_request.task_mid)]++;
}

void
model_scrub(struct mfii_ccb *ccb)
{
	/* mfii_scrub_ccb without the memsets of the frames (not under test) */
	ccb->ccb_cookie = NULL;
	ccb->ccb_done = NULL;
	ccb->ccb_flags = 0;
	ccb->ccb_refcnt = 1;
}

void *
model_io_get(struct scsi_iopool *iopool, int flags)
{
	return (mfii_get_ccb(&g_sc));
}

static void
scenario(int a, int b)
{
	int i;

	memset(&g_sc, 0, sizeof(g_sc));
	memset(g_aborted, 0, sizeof(g_aborted));
	memset(g_completed, 0, sizeof(g_completed));
	g_sc.sc_dmat = &g_tag;
	g_map.dm_segs[0].ds_addr = 0x1000;
	g_mdm.mdm_map = &g_map;
	g_sc.sc_sense = &g_mdm;
	g_sc.sc_mfi = &g_mdm;
	g_sc.sc_requests = &g_mdm;
	g_sc.sc_sgl = &g_mdm;
	g_postq_mdm.mdm_map = &g_map;
	g_postq_mdm.mdm_kva = (caddr_t)g_postq;
	g_postq_mdm.mdm_size = sizeof(g_postq);
	g_sc.sc_reply_postq = &g_postq_mdm;
	g_sc.sc_reply_postq_depth = NCCB;
	g_sc.sc_ccb = g_ccbs;
	g_sc.sc_pd = &g_pd;
	g_handles.pd_handles[0] = 1;
	g_pd.pd_dev_handles = &g_handles;
	SIMPLEQ_INIT(&g_sc.sc_ccb_freeq);
	SIMPLEQ_INIT(&g_sc.sc_abort_list);
	g_bus.sc_dev.dv_cfdata = NULL;
	g_link.bus = (struct scsibus_softc *)&g_bus;
	g_link.bus->sb_adapter_softc = &g_sc;
	g_link.bus->sb_adapter = &mfii_switch;
	g_link.target = 0;
	for (i = 0; i < NCCB; i++) {
		g_ccbs[i].ccb_smid = i + 1;
		g_ccbs[i].ccb_request = CBMC_NEW_ARRAY(char, MFII_REQUEST_SIZE);
		g_ccbs[i].ccb_mfi = CBMC_NEW_ARRAY(char, MFI_FRAME_SIZE);
		g_ccbs[i].ccb_done = model_done;
		g_ccbs[i].ccb_refcnt = 2;
		if (i < NCMD) {
			g_xs[i].sc_link = &g_link;
			g_xs[i].io = &g_ccbs[i];
			g_ccbs[i].ccb_cookie = &g_xs[i];
		} else
			SIMPLEQ_INSERT_TAIL(&g_sc.sc_ccb_freeq, &g_ccbs[i],
			    ccb_link);
	}

	/* step 1: both commands time out */
	for (i = 0; i < NCMD; i++)
		mfii_scsi_cmd_tmo(&g_xs[i]);

	/* step 2: an arbitrary subset completes */
	for (i = 0; i < NCCB; i++) {
		g_postq[i].reply_flags = MPII_REPLY_DESCR_UNUSED;
		g_postq[i].data = 0xffffffff;
	}
	if (a || b) {
		g_postq[0].reply_flags = MPII_REPLY_DESCR_SCSI_IO_SUCCESS;
		g_postq[0].smid = a ? 1 : 2;
		g_postq[0].data = 0;
	}
	if (a && b) {
		g_postq[1].reply_flags = MPII_REPLY_DESCR_SCSI_IO_SUCCESS;
		g_postq[1].smid = 2;
		g_postq[1].data = 0;
	}
	mfii_postq(&g_sc);

	/* step 3: the abort task */
	mfii_abort_task(&g_sc);

	for (i = 0; i < NCMD; i++)
		__CPROVER_assert(g_aborted[i + 1] == 1,
		    "every timed out command gets one abort");
}

int
main(void)
{
	/*
	 * the four subsets of {A, B} that complete before the abort task;
	 * a separate run each, so that no ccb index is symbolic (a symbolic
	 * index into the ccb array was 7 million variables)
	 */
	switch (nondet_uint() & 3) {
	case 0:
		scenario(0, 0);
		break;
	case 1:
		scenario(1, 0);
		break;
	case 2:
		scenario(0, 1);
		break;
	default:
		scenario(1, 1);
		break;
	}
	return (0);
}
