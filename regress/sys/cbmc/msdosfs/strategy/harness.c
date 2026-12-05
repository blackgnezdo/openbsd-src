/*
 * Harness: msdosfs_strategy() of sys/msdosfs/msdosfs_vnops.c (#included) on
 * one buffer of an msdosfs vnode, the caller side of msdosfs/pcbmap
 * (assume/guarantee: pcbmap is a model with the outcomes that target
 * proves).
 *
 * Why it matters.  VOP_STRATEGY's return value is ignored by bio_doread(),
 * bwrite() and the pager (kern/vfs_bio.c): the only way a strategy routine
 * reports a failed I/O is B_ERROR and b_error on the buffer, completed with
 * biodone().  biowait() then returns b_error (or EIO), and brelse() drops a
 * B_ERROR buffer from the cache.  Until 8e23a26ff msdosfs_strategy turned
 * a pcbmap failure into the mark b_blkno = -1, cleared the buffer and
 * completed it without B_ERROR, so a read through a damaged FAT chain
 * returned zeroes.  mutant_prefix/ is that file.
 *
 * Properties, for every state of the buffer and every outcome of pcbmap:
 *   - pcbmap is asked only for a buffer that is not mapped yet
 *     (b_blkno == b_lblkno), with b_lblkno and &b_blkno, and no other
 *     out-parameter ("pcbmap only for an unmapped buffer");
 *   - a buffer that is mapped, or that pcbmap mapped, is handed to the
 *     device exactly once, at a block number in [0, 2^32) (never -1), and
 *     is not completed here ("device I/O at a mapped block", "no
 *     completion for a buffer handed to the device");
 *   - a buffer pcbmap could not map is completed exactly once ("a failed
 *     buffer is completed once": biodone panics "biodone already" on a
 *     second call, the model asserts it), with B_ERROR and a non-zero
 *     b_error ("a failed buffer carries B_ERROR"), the damage as EIO, not
 *     E2BIG ("a damaged chain is EIO"), any other error of pcbmap as it
 *     is, the same value is returned, nothing is given to the device ("no
 *     device I/O for a failed buffer") and b_blkno is not changed, so it
 *     is not -1 and a later call maps it again ("b_blkno is left unmapped").
 *
 * Models, each from the source of the real function.
 *
 * pcbmap(dep, findcn, bnp, cnp, sp)  (msdosfs/msdosfs_fat.c, proven by
 * msdosfs/pcbmap): common/msdosfs_contract.h has its outcomes (a block
 * number in [0, 2^32) written to *bnp, or E2BIG, EIO or another error with
 * *bnp left alone).  The model asserts that it is called for this buffer
 * with the arguments the caller passes.  *cnp and *sp are NULL here and
 * not written.  It does not produce: sleeping, a changed fat cache.
 * biodone(bp)  (kern/vfs_bio.c): panics if B_DONE is set, sets B_DONE, calls
 * b_iodone for B_CALL (not covered: the harness never sets B_CALL), releases
 * the buffer with brelse() for B_ASYNC, otherwise wakes the sleeper in
 * biowait().  The model records the buffer's flags, b_error and b_blkno at
 * that moment and frees the buffer for B_ASYNC, so that a use after
 * biodone is reported.  A B_ASYNC buffer is released by the real biodone
 * only through brelse(), whose B_ERROR test invalidates the buffer: not
 * modelled, the harness frees it.
 * VOP_STRATEGY(vp, bp)  (kern/vfs_vops.c): the device's strategy routine;
 * the model records the call and the block number and asserts the
 * buffer is not B_DONE or B_ERROR and that the vnode is the file system's
 * device.  The device completes the buffer later: the harness frees it.
 * splbio, splx (splraise, spllower): nobody (no state the target looks at).
 *
 * The input buffer, as its callers produce it: b_vp is the msdosfs vnode of
 * a regular file or directory (never a device: the "msdosfs_strategy:
 * spec" panic needs a VBLK or VCHR vnode, which has no msdosfs v_data),
 * B_DONE and B_ERROR clear (bio_doread starts I/O only for a buffer without
 * B_DONE|B_DELWRI, bwrite clears B_READ|B_DONE|B_ERROR, buf_get returns a
 * buffer with b_blkno == b_lblkno), B_READ and B_ASYNC arbitrary.  b_lblkno
 * is a 32 bit cluster number (msdosfs_read, msdosfs_write and extendfile
 * pass uint32_t cluster numbers to bread/getblk), b_blkno either equals it
 * (not mapped) or is a block number pcbmap stored (a value in [0, 2^32):
 * msdosfs/pcbmap).  No __CPROVER_assume: the values are built by clamping.
 *
 * Not covered: the value of b_dev (strategy copies vp->v_rdev, a field of
 * the device vnode's specinfo; CBMC reads that member through the union
 * v_un as a whole and returns bits that are not in the object, so the
 * harness does not compare it), B_CALL buffers, a vnode of another type, b_blkno values
 * outside [0, 2^32) at entry (no caller produces one: pcbmap writes
 * 32 bit values, buf_get stores b_lblkno), the device's own strategy
 * routine, the splbio/splx level.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/malloc.h>
#include "msdosfs_contract.h"
#include "msdosfs_vnops.c"

static struct denode	g_dep;
static struct vnode	g_vp, g_devvp;
static struct specinfo	g_si;
static struct buf	*g_bp;

static int	g_pcbmap_calls, g_pcbmap_err, g_pcbmap_ok;
static daddr_t	g_pcbmap_bn;
static int	g_io, g_done, g_freed;
static daddr_t	g_io_blkno;
static int	g_done_flags, g_done_error;
static daddr_t	g_done_blkno;

int
model_pcbmap(struct denode *dep, uint32_t findcn, daddr_t *bnp,
    uint32_t *cnp, int *sp)
{
	__CPROVER_assert(dep == &g_dep && bnp == &g_bp->b_blkno &&
	    findcn == (uint32_t)g_bp->b_lblkno && cnp == NULL && sp == NULL,
	    "pcbmap: asked for this buffer, with &b_blkno and b_lblkno");
	__CPROVER_assert(g_bp->b_blkno == g_bp->b_lblkno,
	    "pcbmap: only for an unmapped buffer");
	g_pcbmap_calls++;
	return (msdosfs_pcbmap_outcome(bnp, &g_pcbmap_ok, &g_pcbmap_bn,
	    &g_pcbmap_err));
}

void
model_biodone(struct buf *bp)
{
	__CPROVER_assert(bp == g_bp, "biodone: the strategy's buffer");
	__CPROVER_assert(!ISSET(bp->b_flags, B_DONE), "biodone: not already done (the kernel panics)");
	SET(bp->b_flags, B_DONE);
	g_done++;
	g_done_flags = bp->b_flags;
	g_done_error = bp->b_error;
	g_done_blkno = bp->b_blkno;
	if (ISSET(bp->b_flags, B_ASYNC)) {
		free(bp->b_data, M_TEMP, 16);
		free(bp, M_TEMP, sizeof(*bp));
		g_freed = 1;
	}
}

int
model_vop_strategy(struct vnode *vp, struct buf *bp)
{
	__CPROVER_assert(vp == &g_devvp && bp == g_bp, "VOP_STRATEGY: the device vnode and the buffer");
	__CPROVER_assert(!ISSET(bp->b_flags, B_DONE | B_ERROR),
	    "VOP_STRATEGY: buffer not completed and not failed");
	__CPROVER_assert(bp->b_blkno >= 0 && bp->b_blkno <= 0xffffffffLL,
	    "VOP_STRATEGY: block number in [0, 2^32), never -1");
	g_io++;
	g_io_blkno = bp->b_blkno;
	return (0);
}

int
main(void)
{
	struct vop_strategy_args ap;
	struct buf *bp;
	int r, mapped, flags;
	daddr_t blkno0, lblkno0;

	g_vp.v_type = nondet_bool() ? VREG : VDIR;
	g_vp.v_data = &g_dep;
	g_si.si_rdev = 0x1234;
	g_devvp.v_un.vu_specinfo = &g_si;
	g_dep.de_devvp = &g_devvp;

	bp = malloc(sizeof(*bp), M_TEMP, M_WAITOK | M_ZERO);
	g_bp = bp;
	bp->b_data = malloc(16, M_TEMP, M_WAITOK);	/* a (small) cluster */
	bp->b_bcount = bp->b_bufsize = 16;
	bp->b_vp = &g_vp;
	bp->b_lblkno = (daddr_t)nondet_uint();
	mapped = nondet_bool();
	bp->b_blkno = mapped ? (daddr_t)nondet_uint() : bp->b_lblkno;
	flags = 0;
	if (nondet_bool())
		flags |= B_READ;
	if (nondet_bool())
		flags |= B_ASYNC;
	bp->b_flags = flags;
	blkno0 = bp->b_blkno;
	lblkno0 = bp->b_lblkno;

	ap.a_vp = &g_vp;
	ap.a_bp = bp;
	r = msdosfs_strategy(&ap);

	if (blkno0 != lblkno0) {
		/* already mapped */
		__CPROVER_assert(g_pcbmap_calls == 0,
		    "mapped: pcbmap is not called");
		__CPROVER_assert(g_io == 1 && r == 0 && g_done == 0,
		    "mapped: one device I/O, no completion, result 0");
		__CPROVER_assert(g_io_blkno == blkno0,
		    "mapped: device I/O at its b_blkno");
	} else if (g_pcbmap_ok) {
		__CPROVER_assert(g_pcbmap_calls == 1 && g_io == 1 && r == 0 &&
		    g_done == 0,
		    "pcbmap mapped it: one device I/O, no completion, result 0");
		__CPROVER_assert(g_io_blkno == g_pcbmap_bn,
		    "pcbmap mapped it: device I/O at the block pcbmap stored");
	} else {
		__CPROVER_assert(g_pcbmap_calls == 1,
		    "failed: pcbmap is called once");
		__CPROVER_assert(g_done == 1, "failed: completed once");
		__CPROVER_assert(g_io == 0, "failed: no device I/O");
		__CPROVER_assert((g_done_flags & B_ERROR) != 0 &&
		    g_done_error != 0, "failed: B_ERROR and a non-zero b_error");
		__CPROVER_assert(g_done_error != E2BIG,
		    "failed: a damaged chain is EIO, not E2BIG");
		__CPROVER_assert(g_done_error ==
		    (g_pcbmap_err == E2BIG ? EIO : g_pcbmap_err),
		    "failed: b_error is EIO for E2BIG, else pcbmap's error");
		__CPROVER_assert(r == g_done_error,
		    "failed: the result is b_error");
		__CPROVER_assert(g_done_blkno == lblkno0 && g_done_blkno != -1,
		    "failed: b_blkno is left as it was, not -1");
	}
	if (!g_freed) {
		free(bp->b_data, M_TEMP, 16);
		free(bp, M_TEMP, sizeof(*bp));
	}
	return (0);
}
