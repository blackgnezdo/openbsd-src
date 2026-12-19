/*
 * dev/s1_1_124_dma_sync: the dma syncs of sys/dev/pci/mpii.c (patch
 * 1.124) around request and reply storage.
 *
 * mpii.c is included.  One in-flight ccb (smid 1, request frame at
 * offset 256 of the request area) and two reply frames (frame size 128,
 * the ccb's reply is frame 1, so the sync offsets are not zero).  The
 * controller has posted an address reply descriptor for smid 1 in the
 * reply post queue (depth 2).  The real mpii_intr runs (mpii_reply,
 * mpii_complete_ccb, the callbacks); the ccb's done callback is a model
 * that checks the sync state and then does what mpii completion
 * callbacks do with their reply, mpii_push_reply(sc, ccb->ccb_rcb).
 * bus_dmamap_sync goes through the tag's _dmamap_sync, a model that
 * records, per area, the sync of exactly the range the code works on;
 * the write of the reply free host index (the controller is told it has
 * a frame again) is a model too.
 *
 * Properties: (1) when the done callback runs, the ccb's request frame
 * has been synced POSTREAD|POSTWRITE (it holds the sense data the
 * callback reads); (2) when the controller is told about the returned
 * reply frame, the frame (offset = its dva - replies dva, size
 * reply_size) has been synced PREREAD and the free queue entry just
 * written (offset 4 * index, size 4) has been synced PREWRITE; (3) no
 * POST sync of a reply post queue descriptor happens after mpii_reply
 * cleared it with memset (it can discard the clear on a non-coherent
 * machine): a POST sync of the post queue must not cover a cleared
 * descriptor.
 *
 * Not covered: real cache behaviour (only the sync calls are checked);
 * the poll and wait completion paths (untouched by the patch); event
 * replies (smid 0); more than one completion per interrupt; the sync of
 * the post queue by the bulk POST/PRE around the loop (that the removed
 * sync was redundant with it is checked only through (3) and the harness
 * model of the loop's own syncs).
 */
#include "cbmc_harness.h"
#include "mpii.c"

#define REQ_OFF 256
#define RFID 1
#define NQ 2

static struct mpii_softc g_sc;
static struct mpii_ccb g_ccb;
static struct mpii_rcb g_rcbs[2];
static struct bus_dmamap g_postq_map, g_req_map, g_replies_map, g_freeq_map;
static struct mpii_dmamem g_postq_mdm, g_req_mdm, g_replies_mdm, g_freeq_mdm;
static struct mpii_reply_descr g_postq[NQ];
static u_int32_t g_freeq[NQ];
static int g_req_post, g_reply_pre, g_freeq_pre;

static void
model_dmamap_sync(bus_dma_tag_t t, bus_dmamap_t m, bus_addr_t o,
    bus_size_t l, int op)
{
	int k;

	if (m == &g_req_map) {
		if (o == REQ_OFF && l == g_sc.sc_request_size &&
		    (op & (BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE)) ==
		    (BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE))
			g_req_post = 1;
	} else if (m == &g_replies_map) {
		if (o == RFID * 128 && l == g_sc.sc_reply_size &&
		    (op & BUS_DMASYNC_PREREAD))
			g_reply_pre = 1;
	} else if (m == &g_freeq_map) {
		if (o == 0 && l == sizeof(u_int32_t) &&
		    (op & BUS_DMASYNC_PREWRITE))
			g_freeq_pre = 1;
	} else if (m == &g_postq_map) {
		if (op & (BUS_DMASYNC_POSTREAD | BUS_DMASYNC_POSTWRITE)) {
			for (k = 0; k < NQ; k++)
				__CPROVER_assert(!(k * 8 < o + l &&
				    o < k * 8 + 8) || g_postq[k].data !=
				    0xffffffff,
				    "no POST sync of the post queue covers a cleared descriptor");
		}
	}
}

static struct bus_dma_tag g_tag = {
	._dmamap_sync = model_dmamap_sync,
};

static void
model_write4(bus_space_handle_t h, bus_size_t o, u_int32_t v)
{
	if (o == MPII_REPLY_FREE_HOST_INDEX) {
		__CPROVER_assert(g_reply_pre,
		    "reply frame synced PREREAD before it is handed back to the controller");
		__CPROVER_assert(g_freeq_pre,
		    "free queue entry synced PREWRITE before the controller is told");
	}
}
static const struct x86_bus_space_ops g_ops = {
	.write_4 = model_write4,
};

static void
model_ccb_done(struct mpii_ccb *ccb)
{
	__CPROVER_assert(g_req_post,
	    "request frame synced POSTREAD|POSTWRITE before the done callback");
	mpii_push_reply(ccb->ccb_sc, ccb->ccb_rcb);
}

int
main(void)
{
	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iot = &g_ops;
	g_sc.sc_ccbs = &g_ccb;
	g_sc.sc_rcbs = g_rcbs;
	SIMPLEQ_INIT(&g_sc.sc_ccb_tmos);
	g_postq_map.dm_segs[0].ds_addr = 0x1000;
	g_req_map.dm_segs[0].ds_addr = 0x2000;
	g_replies_map.dm_segs[0].ds_addr = 0x3000;
	g_freeq_map.dm_segs[0].ds_addr = 0x4000;
	g_postq_mdm.mdm_map = &g_postq_map;
	g_req_mdm.mdm_map = &g_req_map;
	g_replies_mdm.mdm_map = &g_replies_map;
	g_freeq_mdm.mdm_map = &g_freeq_map;
	g_freeq_mdm.mdm_kva = (caddr_t)g_freeq;
	g_sc.sc_reply_postq = &g_postq_mdm;
	g_sc.sc_requests = &g_req_mdm;
	g_sc.sc_replies = &g_replies_mdm;
	g_sc.sc_reply_freeq = &g_freeq_mdm;
	g_sc.sc_reply_postq_kva = g_postq;
	g_sc.sc_reply_post_qdepth = NQ;
	g_sc.sc_reply_free_qdepth = NQ;
	g_sc.sc_reply_size = 128;
	g_sc.sc_request_size = 128;
	g_rcbs[RFID].rcb_reply_dva =
	    (u_int32_t)MPII_DMA_DVA(g_sc.sc_replies) + RFID * 128;

	g_ccb.ccb_sc = &g_sc;
	g_ccb.ccb_smid = 1;
	g_ccb.ccb_offset = REQ_OFF;
	g_ccb.ccb_state = MPII_CCB_QUEUED;
	g_ccb.ccb_done = model_ccb_done;

	g_postq[0].reply_flags = MPII_REPLY_DESCR_ADDRESS_REPLY;
	g_postq[0].smid = 1;
	g_postq[0].data = 0;
	g_postq[0].frame_addr = g_rcbs[RFID].rcb_reply_dva;
	g_postq[1].reply_flags = MPII_REPLY_DESCR_UNUSED;
	g_postq[1].data = 0;

	mpii_intr(&g_sc);
	return (0);
}
