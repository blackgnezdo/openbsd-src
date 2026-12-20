/*
 * ext2fs/s1_1_178_count_reads: ext2fs_bmaparray() of
 * sys/ufs/ext2fs/ext2fs_bmap.c (patch 1.178) reads an indirect block with
 * VOP_STRATEGY.  The buffer cache statistics bcstats.pendingreads and
 * numreads must count the read before it is submitted: the strategy
 * routine may complete the I/O inline, and biodone() then decrements
 * pendingreads (kern/vfs_bio.c).
 *
 * ext2fs_bmap.c is included and the real ext2fs_bmaparray runs on a
 * static inode/vnode/mount with one level of indirection (ufs_getlbns is a
 * model that returns two levels, the indirect block's address being in
 * i_e2fs_blocks[NDADDR]).  getblk returns a buffer that is already valid
 * (cache hit: no I/O) or not (read); VOP_STRATEGY is a model that checks
 * the counters at submission and may complete the read inline (what
 * biodone does to the counters, B_DONE); biowait completes a read that is
 * still pending (the later biodone) and may report an error.
 *
 * Properties: when the strategy routine is called, the read has been
 * counted in pendingreads (it is at least 1) and in numreads (one more than
 * before); biodone never decrements a count that was not charged
 * (pendingreads never goes below 0); at the end pendingreads is back to 0
 * and numreads counts exactly the reads submitted.
 *
 * Not covered: the data read (buffer contents are zero); more than one
 * level of indirection (the same statement runs once per level); the
 * accounting in other file systems; B_DELWRI buffers.
 */
#include "cbmc_harness.h"
/*
 * CBMC 6.8 reads a non-first member of a union of pointers through a
 * struct pointer as garbage (diffblue/cbmc#9447): struct inode keeps
 * i_e2fs/i_e2din in such unions.  They do not alias here, so make them
 * separate members.
 */
#define union struct
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <machine/cpu.h>

static struct cpu_info g_ci;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_ci)

#include "ext2fs_bmap.c"

static struct ext2fs_dinode din;
static struct inode *pino;
static int g_reads;
static long long g_numreads_before, g_pending_before;

int
model_getlbns(struct vnode *vp, daddr_t bn, struct indir *ap, int *nump)
{

	*nump = 2;
	ap[0].in_lbn = bn;
	ap[0].in_off = 0;
	ap[1].in_lbn = -1;	/* the indirect block: not the block asked for */
	ap[1].in_off = 0;
	return (0);
}

struct buf *
model_incore(struct vnode *vp, daddr_t blkno)
{
	static struct buf cached;

	return (nondet_bool() ? &cached : NULL);
}

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *bp = CBMC_NEW(struct buf);

	bp->b_vp = vp;
	bp->b_data = CBMC_NEW_ARRAY(char, 4096);
	if (nondet_bool())
		bp->b_flags |= B_DONE;		/* cache hit */
	return (bp);
}

void
model_brelse(struct buf *bp)
{
	free(bp->b_data, M_DEVBUF, 0);
	free(bp, M_DEVBUF, 0);
}

static void
model_biodone_counters(struct buf *bp)
{
	/* biodone() of a read: pendingreads was charged at submission */
	__CPROVER_assert(bcstats.pendingreads > 0,
	    "biodone decrements a pending read that was counted");
	bcstats.pendingreads--;
	bp->b_flags |= B_DONE;
}

int
model_strategy(struct vnode *vp, struct buf *bp)
{
	g_reads++;
	__CPROVER_assert(bcstats.pendingreads >= 1,
	    "the read is counted in pendingreads before it is submitted");
	__CPROVER_assert(bcstats.numreads == g_numreads_before + g_reads,
	    "the read is counted in numreads before it is submitted");
	if (nondet_bool())
		model_biodone_counters(bp);	/* completes inline */
	return (0);
}

int
model_biowait(struct buf *bp)
{
	if (!(bp->b_flags & B_DONE))
		model_biodone_counters(bp);
	return (nondet_bool() ? EIO : 0);
}

int
main(void)
{

	static struct vnode vn, devvp;
	static struct mount mp;
	static struct ufsmount ump;
	static struct indir ap[NIADDR + 1];
	int num, error;
	daddr_t bn, bno;

	g_ci.ci_curproc = &g_proc;
	mp.mnt_data = &ump;
	mp.mnt_stat.f_iosize = 4096;
	ump.um_devvp = &devvp;
	ump.um_bptrtodb = 1;
	vn.v_mount = &mp;
	pino = CBMC_NEW(struct inode);
	vn.v_data = pino;
	pino->i_vnode = &vn;
	pino->i_ump = &ump;
	pino->i_e2din = &din;
	din.e2di_blocks[NDADDR] = nondet_uint() | 1;	/* assigned */
	__CPROVER_assert(pino->i_e2fs_blocks[NDADDR] != 0, "setup");

	bcstats.pendingreads = nondet_bool() ? 0 : 5;
	bcstats.numreads = 100;
	g_pending_before = bcstats.pendingreads;
	g_numreads_before = bcstats.numreads;
	bn = NDADDR + nondet_uint() % 4;

	error = ext2fs_bmaparray(&vn, bn, &bno, ap, &num, NULL);

	__CPROVER_assert(bcstats.numreads == g_numreads_before + g_reads,
	    "numreads counts every read submitted");
	__CPROVER_assert(bcstats.pendingreads == g_pending_before,
	    "pendingreads is balanced after the reads completed");
	return (0);
}
