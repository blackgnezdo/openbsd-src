/*
 * dev/s1_1_90_mpii_tmo_queue: the timeout queue of sys/dev/pci/mpii.c
 * (patch 1.90).  A ccb that has timed out sits on sc_ccb_tmos linked
 * through ccb_link; a completion that arrives before the timeout handler
 * runs must take it off that queue, because mpii_intr reuses ccb_link
 * for its local list of completed commands.
 *
 * mpii.c is included.  Three in-flight ccbs (state QUEUED, dev_handle
 * 1..3).  Step 1: three times, mpii_scsi_cmd_tmo is run on an arbitrary
 * ccb or on none (so any subset in any order, repeats being no-ops).
 * Step 2: the real mpii_intr runs over a reply post queue holding a
 * completion (SCSI IO success descriptor, smid = ccb number) for an
 * arbitrary subset of the ccbs, in ascending order; the ccbs' done
 * callback is a model.  Step 3: mpii_scsi_cmd_tmo_handler runs with a
 * task management ccb.  mpii_start, mpii_write (hardware writes),
 * mpii_read_db, scsi_ioh_add and the mutexes have no effect.
 *
 * Properties, before the handler: sc_ccb_tmos reaches NULL within three
 * entries and every entry is a ccb that timed out and has not
 * completed (state MPII_CCB_TIMEOUT); after it: if such a ccb exists the
 * handler takes one and writes its dev_handle into the target reset,
 * otherwise it takes none; the ccb it takes is never one that
 * completed.
 *
 * Not covered: completion of a ccb after the handler took it (state
 * QUEUED again, then an ordinary completion), more than three ccbs,
 * the poll/wait completions (never on the timeout queue), real
 * concurrency (the steps are the interleavings with the timeout
 * callback, the interrupt and the handler running one after another in
 * every order of the timeouts and completions), mpii_scsi_cmd_done.
 */
#include "cbmc_harness.h"
#include "mpii.c"

#define NCCB 3

static struct mpii_softc g_sc;
static struct mpii_ccb g_ccbs[NCCB];
static struct bus_dmamap g_map;
static struct mpii_dmamem g_postq_mdm, g_req_mdm;
static struct mpii_reply_descr g_postq[NCCB + 1];
static int g_completed[NCCB];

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
}
static const struct x86_bus_space_ops g_ops = {
	.write_4 = model_write4,
};

static void
model_ccb_done(struct mpii_ccb *ccb)
{
	g_completed[ccb - g_ccbs] = 1;
}

static void
model_delay(int us)
{
}
void (*delay_func)(int) = model_delay;

int
main(void)
{
	static struct mpii_ccb tccb;
	static struct mpii_msg_scsi_task_request stq;
	struct mpii_ccb *p;
	int i, j, n, timedout[NCCB], live;

	g_sc.sc_dmat = &g_tag;
	g_sc.sc_iot = &g_ops;
	g_sc.sc_ccbs = g_ccbs;
	SIMPLEQ_INIT(&g_sc.sc_ccb_tmos);
	g_map.dm_segs[0].ds_addr = 0x1000;
	g_postq_mdm.mdm_map = &g_map;
	g_req_mdm.mdm_map = &g_map;
	g_sc.sc_reply_postq = &g_postq_mdm;
	g_sc.sc_requests = &g_req_mdm;
	g_sc.sc_reply_postq_kva = g_postq;
	g_sc.sc_reply_post_qdepth = NCCB + 1;
	for (i = 0; i < NCCB; i++) {
		g_ccbs[i].ccb_sc = &g_sc;
		g_ccbs[i].ccb_dev_handle = i + 1;
		g_ccbs[i].ccb_smid = i + 1;
		g_ccbs[i].ccb_state = MPII_CCB_QUEUED;
		g_ccbs[i].ccb_done = model_ccb_done;
		timedout[i] = 0;
	}

	/* step 1: timeouts */
	for (j = 0; j < NCCB; j++) {
		n = nondet_uint() % (NCCB + 1);
		if (n < NCCB) {
			if (g_ccbs[n].ccb_state == MPII_CCB_QUEUED)
				timedout[n] = 1;
			mpii_scsi_cmd_tmo(&g_ccbs[n]);
		}
	}

	/* step 2: completions, packed at the start of the post queue */
	for (i = 0; i < NCCB + 1; i++)
		g_postq[i].reply_flags = MPII_REPLY_DESCR_UNUSED;
	j = 0;
	for (i = 0; i < NCCB; i++) {
		if (nondet_bool()) {
			g_postq[j].reply_flags = MPII_REPLY_DESCR_SCSI_IO_SUCCESS;
			g_postq[j].smid = i + 1;
			g_postq[j].data = 0;
			j++;
		}
	}
	mpii_intr(&g_sc);

	/* state before the handler */
	live = 0;
	for (i = 0; i < NCCB; i++)
		if (timedout[i] && !g_completed[i])
			live++;
	n = 0;
	for (p = SIMPLEQ_FIRST(&g_sc.sc_ccb_tmos); n < NCCB + 1 && p != NULL;
	    p = SIMPLEQ_NEXT(p, ccb_link)) {
		n++;
		__CPROVER_assert(p >= g_ccbs && p < g_ccbs + NCCB &&
		    p->ccb_state == MPII_CCB_TIMEOUT &&
		    timedout[p - g_ccbs] && !g_completed[p - g_ccbs],
		    "timeout queue holds only timed out, uncompleted ccbs");
	}
	__CPROVER_assert(p == NULL && n == live,
	    "timeout queue is a list of the live timed out ccbs");

	/* step 3: the handler resets the device of the first one */
	stq.dev_handle = 0xffff;
	tccb.ccb_sc = &g_sc;
	tccb.ccb_cmd = &stq;
	mpii_scsi_cmd_tmo_handler(&g_sc, &tccb);

	if (live > 0) {
		__CPROVER_assert(tccb.ccb_done == mpii_scsi_cmd_tmo_done &&
		    stq.dev_handle >= 1 && stq.dev_handle <= NCCB,
		    "handler resets a device when a command timed out");
		i = stq.dev_handle - 1;
		__CPROVER_assert(i >= 0 && i < NCCB && timedout[i] &&
		    !g_completed[i],
		    "handler resets the device of a command that is still timed out");
	} else {
		__CPROVER_assert(tccb.ccb_done != mpii_scsi_cmd_tmo_done,
		    "handler resets nothing when no command is timed out");
	}
	return (0);
}
