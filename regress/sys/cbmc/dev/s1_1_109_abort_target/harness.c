/*
 * dev/s1_1_109_abort_target: the abort of a timed out command in
 * sys/dev/pci/mfii.c (patch 1.109): mfii_abort_task must abort the
 * device the command was sent to, with the task management flag of the
 * command's bus (logical or physical drive).
 *
 * mfii.c is included.  One command, built by the real request builder of
 * each kind in turn (a separate scenario each): mfii_scsi_cmd_io (LD read
 * or write), mfii_scsi_cmd_cdb (LD other command), mfii_pd_scsi_cmd_cdb
 * (PD command, its handle looked up in the PD handle table for target
 * 0..3, whose entries are arbitrary).  The handle the controller was
 * given is read back from the request frame (io->dev_handle).  Then the
 * handle table is changed to arbitrary values (a handle refresh between
 * submit and timeout), the real mfii_scsi_cmd_tmo queues the abort and
 * the real mfii_abort_task runs.  Free ccbs come from sc_ccb_freeq
 * through the real mfii_get_ccb (scsi_io_get is a model); mfii_start is a
 * model that records the task management request it is given.
 *
 * Properties: exactly one abort is sent; its dev_handle is the handle
 * the command was sent with; its flags are LD for a command of the LD
 * bus and PD for one of the PD bus; the abort names the command's smid.
 *
 * Not covered: the firmware's answer; mfii_scsi_cmd_abort_done; polled
 * commands; commands with data (ccb_len 0: no dmamap, no sgl); other
 * ccbs, concurrency.
 */
#include "cbmc_harness.h"
#include "mfii.c"

#define NCCB 2

static struct mfii_softc g_sc;
static struct mfii_ccb g_ccbs[NCCB];
static struct scsi_xfer g_xs;
static struct scsi_link g_link;
static struct scsibus_softc g_bus;
static struct mfii_pd_softc g_pd;
static struct mfii_pd_dev_handles g_handles;
static struct bus_dmamap g_map;
static struct mfii_dmamem g_mdm;
static int g_aborts;
static uint16_t g_sent_handle;
static int g_pd_bus;

static void
model_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o, bus_size_t l, int op)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_sync,
};

void
model_start(struct mfii_softc *sc, struct mfii_ccb *ccb)
{
	struct mfii_task_mgmt *msg = ccb->ccb_request;

	if (msg->mpii_request.function == MPII_FUNCTION_SCSI_TASK_MGMT &&
	    msg->mpii_request.task_type == MPII_SCSI_TASK_ABORT_TASK) {
		g_aborts++;
		__CPROVER_assert(msg->mpii_request.dev_handle == g_sent_handle,
		    "the abort goes to the handle the command was sent with");
		__CPROVER_assert(msg->flags == htole32(g_pd_bus ?
		    MFII_TASK_MGMT_FLAGS_PD : MFII_TASK_MGMT_FLAGS_LD),
		    "the abort flags are those of the command's bus");
		__CPROVER_assert(lemtoh16(&msg->mpii_request.task_mid) ==
		    g_ccbs[0].ccb_smid, "the abort names the command's smid");
	}
}

void *
model_io_get(struct scsi_iopool *iopool, int flags)
{
	return (mfii_get_ccb(&g_sc));
}

static void
scenario(int kind)
{
	struct mpii_msg_scsi_io *io;
	int i, rv;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iop = &mfii_iop_35;
	g_map.dm_segs[0].ds_addr = 0x1000;
	g_mdm.mdm_map = &g_map;
	g_sc.sc_sense = &g_mdm;
	g_sc.sc_mfi = &g_mdm;
	g_sc.sc_requests = &g_mdm;
	g_sc.sc_sgl = &g_mdm;
	g_sc.sc_ccb = g_ccbs;
	g_sc.sc_pd = &g_pd;
	g_pd.pd_dev_handles = &g_handles;
	for (i = 0; i < 4; i++)
		g_handles.pd_handles[i] = nondet_ushort();
	SIMPLEQ_INIT(&g_sc.sc_ccb_freeq);
	SIMPLEQ_INIT(&g_sc.sc_abort_list);
	g_pd_bus = (kind == 2);
	g_link.bus = &g_bus;
	g_link.bus->sb_adapter_softc = &g_sc;
	g_link.bus->sb_adapter = g_pd_bus ? &mfii_pd_switch : &mfii_switch;
	g_link.target = nondet_uint() & 3;
	g_link.lun = 0;
	for (i = 0; i < NCCB; i++) {
		g_ccbs[i].ccb_smid = i + 1;
		g_ccbs[i].ccb_request = CBMC_NEW_ARRAY(char, MFII_REQUEST_SIZE);
		g_ccbs[i].ccb_mfi = CBMC_NEW_ARRAY(char, MFI_FRAME_SIZE);
	}
	SIMPLEQ_INSERT_TAIL(&g_sc.sc_ccb_freeq, &g_ccbs[1], ccb_link);

	/* the command, as mfii_scsi_cmd / mfii_pd_scsi_cmd start it */
	g_xs.sc_link = &g_link;
	g_xs.io = &g_ccbs[0];
	g_xs.cmdlen = 10;
	g_xs.datalen = 0;
	mfii_scrub_ccb(&g_ccbs[0]);
	g_ccbs[0].ccb_cookie = &g_xs;
	g_ccbs[0].ccb_len = 0;
	switch (kind) {
	case 0:
		rv = mfii_scsi_cmd_io(&g_sc, &g_xs);
		break;
	case 1:
		rv = mfii_scsi_cmd_cdb(&g_sc, &g_xs);
		break;
	default:
		rv = mfii_pd_scsi_cmd_cdb(&g_sc, &g_xs);
		break;
	}
	if (rv != 0)
		return;		/* not sent: nothing to abort */
	g_ccbs[0].ccb_refcnt = 2;
	io = g_ccbs[0].ccb_request;
	g_sent_handle = io->dev_handle;

	/* a handle refresh between submit and timeout */
	for (i = 0; i < 4; i++)
		g_handles.pd_handles[i] = nondet_ushort();

	mfii_scsi_cmd_tmo(&g_xs);
	mfii_abort_task(&g_sc);

	__CPROVER_assert(g_aborts == 1, "the timed out command is aborted once");
}

int
main(void)
{
	switch (nondet_uint() & 3) {
	case 0:
		scenario(0);
		break;
	case 1:
		scenario(1);
		break;
	default:
		scenario(2);
		break;
	}
	return (0);
}
