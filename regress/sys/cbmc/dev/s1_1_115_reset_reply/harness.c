/*
 * dev/s1_1_115_reset_reply: mpii_scsi_cmd_tmo_done() in sys/dev/pci/mpii.c
 * (patch 1.115) must give back the reply frame of a completed target
 * reset before it reuses the reset's ccb.
 *
 * mpii.c is included.  Two ccbs in sc_ccbs: ccb 0 (smid 1) is a timed
 * out SCSI command on the timeout queue (put there by the real
 * mpii_scsi_cmd_tmo), ccb 1 (smid 2) is the task management ccb, and
 * sc_rcbs has one reply frame (rcb 0, dva = the replies' dva).  Optionally
 * a second ccb (smid 3) has timed out too.  The real
 * mpii_scsi_cmd_tmo_handler starts the reset on ccb 1 (mpii_start is a
 * hardware access without body).  Then the controller answers with an
 * address reply descriptor for smid 2 that carries reply frame 0, and
 * the real mpii_intr -> mpii_reply -> mpii_complete_ccb -> ccb_done
 * (mpii_scsi_cmd_tmo_done) -> mpii_scsi_cmd_tmo_handler runs.  Without
 * another timed out command the handler returns the ccb with scsi_io_put,
 * a model that does what mpii_put_ccb does to the ccb (state, cookie, done,
 * ccb_rcb cleared); with one it starts another reset on the same ccb.
 * The hardware write of the reply free host index is a model that counts
 * the frames handed back.
 *
 * Property: when mpii_intr returns, the one reply frame the controller
 * consumed for the reset is back in the reply free queue (free queue
 * entry 0 holds its address and the host index moved by one), whether the
 * handler ended the recovery or started another reset.
 *
 * Not covered: replies with a bad status, resets that never complete,
 * more than two timed out commands, the free queue wrapping, dma syncs
 * (1.124), concurrency (the steps run one after another).
 */
#include "cbmc_harness.h"
#include "mpii.c"

#define NCCB 3

static struct mpii_softc g_sc;
static struct mpii_ccb g_ccbs[NCCB];
static struct mpii_rcb g_rcb;
static struct bus_dmamap g_map;
static struct mpii_dmamem g_postq_mdm, g_req_mdm, g_replies_mdm, g_freeq_mdm;
static struct mpii_reply_descr g_postq[2];
static u_int32_t g_freeq[2];
static int g_frames_returned;

static void
model_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o,
    bus_size_t l, int op)
{
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_dmamap_sync,
};

static void
model_write4(bus_space_handle_t h, bus_size_t o, u_int32_t v)
{
	if (o == MPII_REPLY_FREE_HOST_INDEX)
		g_frames_returned++;
}
static const struct x86_bus_space_ops g_ops = {
	.write_4 = model_write4,
};

void
model_io_put(struct scsi_iopool *iopool, void *io)
{
	mpii_put_ccb(&g_sc, io);
}

int
main(void)
{
	int i;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iot = &g_ops;
	g_sc.sc_ccbs = g_ccbs;
	g_sc.sc_rcbs = &g_rcb;
	SIMPLEQ_INIT(&g_sc.sc_ccb_tmos);
	SIMPLEQ_INIT(&g_sc.sc_ccb_free);
	g_map.dm_segs[0].ds_addr = 0x1000;
	g_postq_mdm.mdm_map = &g_map;
	g_req_mdm.mdm_map = &g_map;
	g_replies_mdm.mdm_map = &g_map;
	g_freeq_mdm.mdm_map = &g_map;
	g_freeq_mdm.mdm_kva = (caddr_t)g_freeq;
	g_sc.sc_reply_postq = &g_postq_mdm;
	g_sc.sc_requests = &g_req_mdm;
	g_sc.sc_replies = &g_replies_mdm;
	g_sc.sc_reply_freeq = &g_freeq_mdm;
	g_sc.sc_reply_postq_kva = g_postq;
	g_sc.sc_reply_post_qdepth = 2;
	g_sc.sc_reply_free_qdepth = 2;
	g_sc.sc_reply_size = 128;
	g_sc.sc_request_size = 128;
	g_rcb.rcb_reply_dva = (u_int32_t)MPII_DMA_DVA(g_sc.sc_replies);

	for (i = 0; i < NCCB; i++) {
		g_ccbs[i].ccb_sc = &g_sc;
		g_ccbs[i].ccb_dev_handle = i + 1;
		g_ccbs[i].ccb_smid = i + 1;
		g_ccbs[i].ccb_state = MPII_CCB_QUEUED;
		g_ccbs[i].ccb_cmd = CBMC_NEW_ARRAY(char, 128);
	}

	/* ccb 0 (and maybe ccb 2) timed out, the handler starts the reset */
	mpii_scsi_cmd_tmo(&g_ccbs[0]);
	if (nondet_bool())
		mpii_scsi_cmd_tmo(&g_ccbs[2]);
	mpii_scsi_cmd_tmo_handler(&g_sc, &g_ccbs[1]);
	__CPROVER_assert(g_ccbs[1].ccb_done == mpii_scsi_cmd_tmo_done,
	    "the reset command is started");

	/* the controller completes the reset with an address reply */
	g_postq[0].reply_flags = MPII_REPLY_DESCR_ADDRESS_REPLY;
	g_postq[0].smid = 2;
	g_postq[0].data = 0;
	g_postq[0].frame_addr = g_rcb.rcb_reply_dva;
	g_postq[1].reply_flags = MPII_REPLY_DESCR_UNUSED;
	g_postq[1].data = 0;
	mpii_intr(&g_sc);

	__CPROVER_assert(g_frames_returned == 1 &&
	    g_sc.sc_reply_free_host_index == 1 &&
	    g_freeq[0] == g_rcb.rcb_reply_dva,
	    "the reply frame consumed by the reset is returned to the free queue");
	return (0);
}
