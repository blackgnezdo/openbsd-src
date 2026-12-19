/*
 * dev/s1_1_126_write_count: v_numoutput accounting of softraid member
 * writes, sys/dev/softraid.c (patch 1.126).
 *
 * Property: a chunk vnode's v_numoutput equals the number of write bufs
 * submitted to it with VOP_STRATEGY (each is decremented once by
 * biodone), whatever happens to the ccbs that are prepared but not
 * submitted: a workunit whose later ccb allocation fails has its ccbs
 * released (sr_wu_release_ccbs, as sr_wu_put does after "wu is unwound
 * by sr_wu_put" in sr_raid1_scsi_rw) and must leave v_numoutput at 0.
 *
 * Model (raid1-like write path, quoted from sr_raid1_scsi_rw):
 * two chunks with one vnode each; the ccb free list has 1 or 2 ccbs
 * (arbitrary), the workunit asks sr_ccb_rw for one write (or read)
 * ccb per chunk and sr_wu_enqueue_ccb's each; if one allocation fails
 * the workunit is released with sr_wu_release_ccbs, otherwise it is
 * started with sr_raid_startwu.  VOP_STRATEGY is a model that counts the
 * write bufs per vnode (the vnode's biodone is not run).
 * Not covered: the requeue of a collided workunit (sr_raid_recreate_wu,
 * the double count of the review's case b); the vnode's biodone; real
 * disciplines' chunk selection; ccbs of a workunit already started.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include "cbmc_harness.h"
#include <sys/proc.h>

static struct cpu_info g_ci;
static struct proc g_p0;
#undef curcpu
#define curcpu() (&g_ci)
#include "softraid.c"

#define NCHUNK 2
static struct vnode g_vn[NCHUNK];
static int g_submitted[NCHUNK];

int
model_strategy(struct vnode *vp, struct buf *bp)
{
	int i;

	for (i = 0; i < NCHUNK; i++)
		if (vp == &g_vn[i])
			break;
	__CPROVER_assert(i < NCHUNK, "strategy on a chunk vnode");
	if (!ISSET(bp->b_flags, B_READ))
		g_submitted[i]++;
	return (0);
}

static void
run(int nfree, int xsflags)
{
	struct sr_discipline *sd = CBMC_NEW(struct sr_discipline);
	struct sr_softc *sc = CBMC_NEW(struct sr_softc);
	struct sr_metadata *meta = CBMC_NEW(struct sr_metadata);
	struct sr_chunk **chunks = CBMC_NEW_ARRAY(struct sr_chunk *, NCHUNK);
	struct sr_workunit *wu = CBMC_NEW(struct sr_workunit);
	struct sr_ccb *ccb;
	u_int8_t data[8];
	int i, bad = 0;

	g_ci.ci_curproc = &g_p0;
	sd->sd_sc = sc;
	sd->sd_meta = meta;
	sd->sd_vol.sv_chunks = chunks;
	TAILQ_INIT(&sd->sd_ccb_freeq);
	TAILQ_INIT(&sd->sd_wu_pendq);
	TAILQ_INIT(&wu->swu_ccb);
	wu->swu_dis = sd;
	wu->swu_state = SR_WU_INPROGRESS;

	for (i = 0; i < NCHUNK; i++) {
		chunks[i] = CBMC_NEW(struct sr_chunk);
		chunks[i]->src_vn = &g_vn[i];
	}
	for (i = 0; i < nfree; i++) {
		ccb = CBMC_NEW(struct sr_ccb);
		ccb->ccb_dis = sd;
		TAILQ_INSERT_TAIL(&sd->sd_ccb_freeq, ccb, ccb_link);
	}

	for (i = 0; i < NCHUNK; i++) {
		ccb = sr_ccb_rw(sd, i, 0, 8, data, xsflags, 0);
		if (ccb == NULL) {
			bad = 1;
			break;
		}
		sr_wu_enqueue_ccb(wu, ccb);
	}

	if (bad)
		sr_wu_release_ccbs(wu);
	else
		sr_raid_startwu(wu);

	for (i = 0; i < NCHUNK; i++)
		__CPROVER_assert(g_vn[i].v_numoutput == g_submitted[i],
		    "softraid: v_numoutput counts exactly the submitted writes");
}

/*
 * One path per combination, with constant arguments: a free list whose
 * length is a merge of two cases makes every list pointer symbolic and
 * the struct buf fields behind them ran the solver out of memory.
 */
int
main(void)
{
	switch (nondet_uint() % 4) {
	case 0: run(1, SCSI_DATA_OUT); break;
	case 1: run(2, SCSI_DATA_OUT); break;
	case 2: run(1, SCSI_DATA_IN); break;
	default: run(2, SCSI_DATA_IN); break;
	}
	return (0);
}
