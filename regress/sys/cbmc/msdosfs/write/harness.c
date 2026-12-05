/*
 * Harness: msdosfs_write() of sys/msdosfs/msdosfs_vnops.c (#included) on a
 * regular file, the other caller of pcbmap that 8e23a26ff changed
 * (assume/guarantee: pcbmap is a model with the outcomes msdosfs/pcbmap
 * proves, common/msdosfs_contract.h).
 *
 * Until 8e23a26ff, a failed pcbmap in the whole-cluster path marked the
 * buffer b_blkno = -1 and released it still valid, so the cache kept a
 * zeroed buffer that claimed to be the cluster; a later read of the
 * cluster skipped pcbmap() (b_blkno != b_lblkno) and got zeroes, and a
 * later write through it was dropped.  Now the buffer is marked B_INVAL
 * before it is released, and msdosfs_strategy fails the I/O
 * (msdosfs/strategy).  mutant_prefix/ is the file before 8e23a26ff.
 *
 * Properties, for every outcome of pcbmap, bread and the buffer cache:
 *   - a buffer pcbmap could not map is released with B_INVAL ("write: a
 *     buffer pcbmap failed on is released B_INVAL"), is not written or
 *     delayed and nothing is moved into it ("write: nothing is written
 *     through a buffer pcbmap failed on");
 *   - every buffer is released exactly once, by brelse or by one of the
 *     three writes, and none is held on return (an assertion in each model,
 *     --memory-leak-check);
 *   - a buffer is mapped (pcbmap succeeded, bread's strategy mapped it, or
 *     the cache had it mapped) before it is written or delayed ("write: a
 *     buffer is mapped before it is written"): msdosfs_write maps it here
 *     "since pcbmap needs buffers for the fat table (see
 *     msdosfs_strategy)";
 *   - pcbmap is asked only for an unmapped buffer, with &b_blkno and
 *     b_lblkno ("write: pcbmap only for an unmapped buffer");
 *   - the result of a write that stopped at a block pcbmap or bread
 *     failed on: nothing taken from the caller (uio_resid, uio_offset
 *     unchanged) and the error is returned; after earlier blocks were
 *     taken, a partial write reports success (0), and with IO_UNIT the
 *     error with the uio restored ("write: result after a failed block");
 *   - a write that did not fail takes everything and returns 0 (not with
 *     IO_SYNC: deupdat has no body here).
 *
 * Models, from the source of each kernel function.
 *
 * pcbmap(dep, findcn, bnp, cnp, sp)  see msdosfs_contract.h; asserts the
 * call is for the buffer in hand with &b_blkno and b_lblkno, cnp and sp
 * NULL.
 * getblk(vp, blkno, size, slpflag, slptimeo)  (kern/vfs_bio.c): returns a
 * busy buffer for (vp, blkno), size bytes of data, never NULL here (no
 * PCATCH, no timeout).  Either a new buffer (buf_get: b_blkno = b_lblkno =
 * blkno, no B_DONE, data arbitrary) or one found in the cache (valid, not
 * B_INVAL, B_CACHE|B_DONE, b_blkno unmapped or a block pcbmap stored,
 * data arbitrary).  The model produces both.  It does not produce:
 * sleeping for a busy buffer, B_DELWRI cached buffers.
 * bread(vp, blkno, size, &bp)  (kern/vfs_bio.c): returns the buffer in *bpp
 * in both cases; 0 with valid data (the read went through
 * msdosfs_strategy: mapped, B_DONE), or an error with B_ERROR and b_error
 * set.  The model produces both, any non-zero error.
 * brelse(bp)  (kern/vfs_bio.c): a B_ERROR or B_NOCACHE buffer is marked
 * B_INVAL; a B_INVAL buffer is dropped from the cache and freed, any
 * other stays in the cache.  The model checks the first assertion above
 * at this point and frees the buffer in both cases (the cache is not
 * kept).
 * bwrite(bp), bawrite(bp), bdwrite(bp)  (kern/vfs_bio.c): take the buffer
 * (start the write, or mark it delayed) and release it.  The model
 * checks the buffer is mapped and not failed, frees it.  bwrite returns 0
 * (the real one returns the I/O error, which msdosfs_write ignores:
 * "(void) bwrite").
 * uiomove(cp, n, uio)  (kern/kern_subr.c): copies n bytes between cp and
 * the user's iovec, reduces uio_resid and advances uio_offset by n.  The
 * model checks the n bytes at cp are inside the current buffer and does
 * the accounting; it does not copy and always succeeds (not covered: a
 * fault, which copies a part and returns EFAULT).
 * extendfile(dep, count, bpp, ncp, flags)  (msdosfs/msdosfs_fat.c): chains
 * count more clusters.  The model succeeds and sets the last cluster of
 * the file's cache entry (FC_LASTFC) to the last cluster of the new size;
 * it does not write de_FileSize (the real one does not).  Not covered:
 * ENOSPC and other failures, a partial extension.
 * vn_fsizechk(vp, uio, ioflag, &overrun)  (kern/vfs_vnops.c): the rlimit
 * clamp; the model returns 0 with overrun 0 (not covered: RLIMIT_FSIZE).
 * detrunc, deupdat, uvm_vnp_setsize, uvm_vnp_uncache, knote_locked,
 * printf, splraise, spllower, splx: nobody (no state the target looks at;
 * detrunc's truncation of the chain after an error is not covered).
 *
 * The cluster size is 512 bytes (real: 512 to 65536; the code uses
 * pm_bpcluster, pm_crbomask and pm_cnshift as a size, a mask and a shift).
 * The file is up to 3 clusters, the offset anywhere in the file (a write
 * past the end calls deextend, not covered), the write up to 2 clusters,
 * so up to 3 blocks, some of them past the end of the file.  IO_SYNC,
 * IO_UNIT and IO_APPEND are arbitrary.  The vnode is VREG (VDIR returns
 * EISDIR before any buffer).
 *
 * Not covered: the data (the buffers hold no checked bytes), a write
 * that extends the file when extendfile fails, writes past the end of
 * the file, larger clusters, the block cache's real state, locks.
 */
#include "cbmc_harness.h"
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/systm.h>
/* curproc is only passed to detrunc (nobody): no per-CPU data */
static struct proc	harness_proc;
#undef curproc
#define curproc		(&harness_proc)
#include "msdosfs_contract.h"
#include "msdosfs_vnops.c"

#define BPC	512

static struct denode		g_dep;
static struct vnode		g_vp;
static struct msdosfsmount	g_pmp;

/* the one buffer in hand */
static struct buf	*g_cur;
static int		g_cur_mapped, g_cur_failed;
static int		g_live;
static off_t		g_ext_end;		/* uio_offset + resid of the write */

static int	g_failed;		/* a pcbmap or bread failed */
static int	g_err;			/* its error */
static int	g_pcbmap_ok;
static daddr_t	g_pcbmap_bn;

static struct buf *
new_buf(daddr_t blkno, int size)
{
	struct buf *bp;

	__CPROVER_assert(g_live == 0, "write: one buffer in hand at a time");
	__CPROVER_assert(size == BPC, "write: buffers are one cluster");
	bp = malloc(sizeof(*bp), M_TEMP, M_WAITOK | M_ZERO);
	bp->b_data = malloc(BPC, M_TEMP, M_WAITOK);
	bp->b_bcount = bp->b_bufsize = BPC;
	bp->b_vp = &g_vp;
	bp->b_lblkno = blkno;
	bp->b_blkno = blkno;
	g_live = 1;
	g_cur = bp;
	g_cur_mapped = g_cur_failed = 0;
	return (bp);
}

static void
drop_buf(struct buf *bp)
{
	__CPROVER_assert(bp == g_cur && g_live == 1,
	    "write: a buffer is released once");
	g_live = 0;
	g_cur = NULL;
	free(bp->b_data, M_TEMP, BPC);
	free(bp, M_TEMP, sizeof(*bp));
}

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *bp;

	__CPROVER_assert(vp == &g_vp, "write: getblk of the file's vnode");
	bp = new_buf(blkno, size);
	if (nondet_bool()) {
		/* found in the cache: valid, as released earlier */
		bp->b_flags = B_CACHE | B_DONE;
		if (nondet_bool()) {
			bp->b_blkno = (daddr_t)nondet_uint();
			g_cur_mapped = 1;
		}
	}
	return (bp);
}

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *bp;
	int e;

	__CPROVER_assert(vp == &g_vp, "write: bread of the file's vnode");
	bp = new_buf(blkno, size);
	*bpp = bp;
	if (nondet_bool()) {
		e = nondet_int();
		if (e == 0)
			e = EIO;
		bp->b_flags = B_DONE | B_ERROR | B_READ;
		bp->b_error = e;
		g_failed = 1;
		g_err = e;
		return (e);
	}
	bp->b_flags = B_DONE | B_READ;
	bp->b_blkno = (daddr_t)nondet_uint();		/* msdosfs_strategy */
	g_cur_mapped = 1;
	return (0);
}

int
model_pcbmap(struct denode *dep, uint32_t findcn, daddr_t *bnp,
    uint32_t *cnp, int *sp)
{
	int r;

	__CPROVER_assert(g_live == 1 && dep == &g_dep &&
	    bnp == &g_cur->b_blkno && findcn == (uint32_t)g_cur->b_lblkno &&
	    cnp == NULL && sp == NULL,
	    "write: pcbmap for the buffer in hand, with &b_blkno and b_lblkno");
	__CPROVER_assert(g_cur->b_blkno == g_cur->b_lblkno,
	    "write: pcbmap only for an unmapped buffer");
	r = msdosfs_pcbmap_outcome(bnp, &g_pcbmap_ok, &g_pcbmap_bn, &g_err);
	if (r == 0) {
		g_cur_mapped = 1;
	} else {
		g_cur_failed = 1;
		g_failed = 1;
	}
	return (r);
}

void
model_brelse(struct buf *bp)
{
	if (ISSET(bp->b_flags, B_NOCACHE | B_ERROR))
		SET(bp->b_flags, B_INVAL);
	if (g_cur_failed)
		__CPROVER_assert(ISSET(bp->b_flags, B_INVAL),
		    "write: a buffer pcbmap failed on is released B_INVAL");
	drop_buf(bp);
}

static void
written(struct buf *bp)
{
	__CPROVER_assert(!g_cur_failed,
	    "write: nothing is written through a buffer pcbmap failed on");
	__CPROVER_assert(g_cur_mapped || bp->b_blkno != bp->b_lblkno,
	    "write: a buffer is mapped before it is written");
	drop_buf(bp);
}

int
model_bwrite(struct buf *bp)
{
	written(bp);
	return (0);
}

void
model_bawrite(struct buf *bp)
{
	written(bp);
}

void
model_bdwrite(struct buf *bp)
{
	written(bp);
}

int
model_uiomove(void *cp, size_t n, struct uio *uio)
{
	__CPROVER_assert(g_live == 1 && !g_cur_failed,
	    "write: nothing is written through a buffer pcbmap failed on");
	__CPROVER_assert((char *)cp >= (char *)g_cur->b_data &&
	    n <= (size_t)BPC &&
	    (size_t)((char *)cp - (char *)g_cur->b_data) <= BPC - n,
	    "write: uiomove inside the buffer");
	__CPROVER_assert(n <= uio->uio_resid, "write: uiomove at most uio_resid");
	uio->uio_resid -= n;
	uio->uio_offset += n;
	return (0);
}

int
model_extendfile(struct denode *dep, uint32_t count, struct buf **bpp,
    uint32_t *ncp, int flags)
{
	__CPROVER_assert(dep == &g_dep && bpp == NULL && ncp == NULL &&
	    flags == 0, "write: extendfile arguments");
	dep->de_fc[FC_LASTFC].fc_frcn = de_clcount(&g_pmp,
	    g_ext_end) - 1;
	return (0);
}

int
model_vn_fsizechk(struct vnode *vp, struct uio *uio, int ioflag,
    ssize_t *overrunp)
{
	*overrunp = 0;
	return (0);
}

int
main(void)
{
	struct vop_write_args ap;
	struct uio uio;
	struct ucred cred;
	unsigned int fs, off, resid0, ioflag;
	off_t off0;
	int r, consumed;

	g_pmp.pm_bpcluster = BPC;
	g_pmp.pm_crbomask = BPC - 1;
	g_pmp.pm_cnshift = 9;
	g_dep.de_pmp = &g_pmp;
	g_vp.v_type = VREG;
	g_vp.v_data = &g_dep;
	g_dep.de_fc[FC_LASTFC].fc_frcn = FCE_EMPTY;

	fs = nondet_uint();
	if (fs > 3 * BPC)
		fs = 3 * BPC;
	g_dep.de_FileSize = fs;
	ioflag = 0;
	if (nondet_bool())
		ioflag |= IO_UNIT;
	if (nondet_bool())
		ioflag |= IO_SYNC;
	if (nondet_bool())
		ioflag |= IO_APPEND;
	off = nondet_uint();
	if (off > fs)
		off = fs;
	resid0 = nondet_uint();
	if (resid0 > 2 * BPC)
		resid0 = 2 * BPC;
	uio.uio_offset = off;
	uio.uio_resid = resid0;
	uio.uio_rw = UIO_WRITE;
	ap.a_vp = &g_vp;
	ap.a_uio = &uio;
	ap.a_ioflag = ioflag;
	ap.a_cred = &cred;
	off0 = (ioflag & IO_APPEND) ? fs : off;
	g_ext_end = off0 + resid0;

	r = msdosfs_write(&ap);

	__CPROVER_assert(g_live == 0, "write: no buffer held on return");
	consumed = resid0 - uio.uio_resid;
	if (g_failed) {
		if (ioflag & IO_UNIT)
			__CPROVER_assert(r == g_err && uio.uio_resid == resid0 &&
			    uio.uio_offset == off0, "write: result after a failed block");
		else if (consumed == 0)
			__CPROVER_assert(r == g_err && uio.uio_offset == off0,
			    "write: result after a failed block");
		else
			__CPROVER_assert(r == 0, "write: result after a failed block");
	} else if (resid0 != 0) {
		__CPROVER_assert(uio.uio_resid == 0 && uio.uio_offset == off0 + resid0,
		    "write: a write that did not fail takes everything");
		if (!(ioflag & IO_SYNC))
			__CPROVER_assert(r == 0, "write: a write that did not fail returns 0");
	}
	return (0);
}
