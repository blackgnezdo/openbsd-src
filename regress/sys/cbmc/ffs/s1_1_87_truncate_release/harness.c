/*
 * Harness: ffs_truncate() (#included with ffs_indirtrunc) shortening a
 * UFS1 file that has direct blocks and single, double and triple indirect
 * blocks, with the inode update (UFS_UPDATE), the writes of the shortened
 * indirect blocks (bwrite) and the reads of indirect blocks (biowait)
 * failing nondeterministically.
 * Properties:
 *  - ffs_blkfree() is never called for a block whose pointer removal is
 *    not on disk: if the nearest ancestor indirect block that was
 *    rewritten (bwrite) failed, or, with no such ancestor (pointer in the
 *    inode), if UFS_UPDATE failed.
 *  - No block is freed twice.
 *  - With no injected failure, ffs_truncate returns 0 and every block (and
 *    direct frag tail) beyond the new length is freed exactly once,
 *    nothing else is freed (checked for one arbitrary block name).
 *  - Any injected failure is returned; after a failed inode update,
 *    indirect write or indirect read FS_UNCLEAN is set, else it is not.
 *  - A rewritten indirect block holds exactly the pointers below the new
 *    length, and one whose bwrite failed is restored to that image with
 *    bdwrite.
 * Model: 4 pointers per indirect block of 16 bytes (fs_nindir 4), 2 frags
 * of 8 bytes per block, block numbers are names: a child of block id at
 * index j is id*8+j+1 (roots 1, 2, 3 for single, double, triple), direct
 * block i is 1000+4*i (its freed frag tail 1000+4*i+1), so ancestors and
 * the file position follow from the number.  Which pointers of an indirect
 * block are non-zero is arbitrary but fixed (g_mask).  getblk/bwrite/
 * bawrite/bdwrite/brelse buffers are heap objects consumed by the write
 * models; bawrite and bdwrite cannot report errors (an MNT_ASYNC mount
 * takes the bawrite path).  length is 16*k, or 16*k+8 (partial block path,
 * through UFS_BUF_ALLOC which may fail), k 0..40, below osize: reaches the
 * single, double and triple indirect cuts and the whole-subtree frees of
 * all three levels.
 * Not covered: UFS2 (8 byte pointers), block accounting and quotas
 * (btodb of a 16 byte block is 0), getinoquota and vinvalbuf failures
 * (modelled as succeeding), the buffer cache itself, real NINDIR (2048).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/resourcevar.h>
#include "cbmc_harness.h"

static struct cpu_info g_cpu;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_cpu)

struct bcachestats bcstats;

#include "ffs_inode.c"

unsigned int nondet_uint(void);

/* indirect blocks rewritten so far (a chain of at most three) */
static daddr_t w_id[4];
static int w_failed[4], nw;
static int g_upd_failed, g_nbuf;
static int g_read_failed, g_data_failed, g_balloc_failed;
static int g_bw_failed, g_restored, w_restored[4];
static int32_t w_img[4][4];
static struct buf *g_databuf;
static unsigned char g_mask[256];	/* non-zero pointers per block */
static daddr_t g_keep;			/* file blocks below the new length */
static daddr_t g_probe;			/* arbitrary block name */
static int g_probe_frees;

#define ISDIRECT(a)	((a) >= 1000 && (a) < 1000 + 4 * NDADDR)

/*
 * For the indirect tree block name x: its first file block, and whether
 * the file references it (all pointers on the path are non-zero).
 */
static int
tree_block(daddr_t x, const int32_t *ib, daddr_t *startp)
{
	static const daddr_t base[4] = { 0, 12, 16, 32 };
	daddr_t a = x;
	int idx[3], depth = 0, present = 1, root, t;

	for (t = 0; t < 3 && a > 3; t++) {
		int j = (a - 1) & 7;

		a = (a - 1) >> 3;
		if (j >= 4 || a < 1 || a >= 256)
			return (0);
		idx[depth++] = j;
		present &= (g_mask[a] >> j) & 1;
	}
	if (a < 1 || a > 3 || depth > a)
		return (0);
	root = a;
	present &= ib[root - 1] != 0;
	*startp = base[root];
	for (t = 1; t <= depth; t++)
		*startp += (daddr_t)idx[depth - t] << (2 * (root - t));
	return (present);
}

/* A written indirect block must keep exactly the pointers below g_keep. */
static void
check_image(daddr_t id, const int32_t *p)
{
	static const int32_t roots[3] = { 1, 2, 3 };
	daddr_t start;
	int j;

	for (j = 0; j < 4; j++) {
		int32_t want = 0;

		start = 0;
		if (tree_block(id * 8 + j + 1, roots, &start) &&
		    start < g_keep)
			want = id * 8 + j + 1;
		__CPROVER_assert(p[j] == want,
		    "write: pointers below the new length, and no others");
	}
}
static struct vnode g_vn;

struct buf *
model_getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct buf *b = CBMC_NEW(struct buf);

	__CPROVER_assert(size == 16, "getblk: one block");
	b->b_data = CBMC_NEW_ARRAY(char, 16);
	b->b_bufsize = 16;
	b->b_bcount = size;
	b->b_vp = vp;
	b->b_lblkno = blkno;
	g_nbuf++;
	return (b);
}

int
model_strategy(struct vnode *vp, struct buf *bp)
{
	int32_t *p = (int32_t *)bp->b_data;
	daddr_t id = bp->b_blkno;
	int j;

	__CPROVER_assert(id >= 1 && id < 256, "strategy: an indirect block");
	if (id < 1 || id >= 256)
		return (0);
	for (j = 0; j < 4; j++)
		p[j] = (g_mask[id] >> j) & 1 ? (int32_t)(id * 8 + j + 1) : 0;
	return (0);
}

int
model_biowait(struct buf *bp)
{
	int error = nondet_bool() ? EIO : 0;

	if (error)
		g_read_failed = 1;
	return (error);
}

static void
model_free_buf(struct buf *bp)
{
	g_nbuf--;
	free(bp->b_data, M_TEMP, 0);
	free(bp, M_TEMP, 0);
}

int
model_bwrite(struct buf *bp)
{
	daddr_t id = bp->b_blkno;
	int error = nondet_bool() ? EIO : 0;
	int32_t *p = (int32_t *)bp->b_data;
	int j;

	if (bp == g_databuf) {
		if (error)
			g_data_failed = 1;
		model_free_buf(bp);
		return (error);
	}
	check_image(id, p);
	__CPROVER_assert(nw < 4, "bwrite: at most three rewritten blocks");
	if (nw < 4) {
		for (j = 0; j < 4; j++)
			w_img[nw][j] = p[j];
		w_id[nw] = id;
		w_failed[nw++] = error != 0;
	}
	if (error)
		g_bw_failed++;
	model_free_buf(bp);
	return (error);
}

void
model_bawrite(struct buf *bp)
{
	daddr_t id = bp->b_blkno;

	if (bp == g_databuf) {
		model_free_buf(bp);
		return;
	}
	check_image(id, (int32_t *)bp->b_data);
	__CPROVER_assert(nw < 4, "bawrite: at most three rewritten blocks");
	if (nw < 4) {
		w_id[nw] = id;
		w_failed[nw++] = 0;	/* errors are not reported */
	}
	model_free_buf(bp);
}

void
model_bdwrite(struct buf *bp)
{
	int32_t *p = (int32_t *)bp->b_data;
	int j, r, found = 0;

	for (r = 0; r < nw; r++)
		if (w_id[r] == bp->b_blkno && w_failed[r] && !w_restored[r]) {
			found = 1;
			w_restored[r] = 1;
			g_restored++;
			for (j = 0; j < 4; j++)
				__CPROVER_assert(p[j] == w_img[r][j],
				    "restore: the shortened image");
		}
	__CPROVER_assert(found, "bdwrite: restores a failed write");
	model_free_buf(bp);
}

void
model_brelse(struct buf *bp)
{
	model_free_buf(bp);
}

void
ffs_blkfree(struct inode *ip, daddr_t bn, long size)
{
	daddr_t a = bn;
	int k, r, gov = 0, bad = 0;

	__CPROVER_assert(size == (ISDIRECT(bn) && ((bn - 1000) & 3) == 1 ?
	    8 : 16), "ffs_blkfree: size");
	if (bn == g_probe) {
		g_probe_frees++;
		__CPROVER_assert(g_probe_frees == 1,
		    "ffs_blkfree: block freed twice");
	}

	for (k = 0; k < 3 && !gov; k++) {
		if (a <= 0 || ISDIRECT(a))
			break;
		a = (a - 1) >> 3;
		if (a <= 0)
			break;
		for (r = 0; r < nw; r++)
			if (w_id[r] == a) {
				gov = 1;
				bad = w_failed[r];
			}
	}
	if (gov)
		__CPROVER_assert(!bad,
		    "ffs_blkfree: pointer removed by a failed indirect block write");
	else
		__CPROVER_assert(!g_upd_failed,
		    "ffs_blkfree: pointer removed by a failed inode update");
}

int
model_update(struct inode *ip, int waitfor)
{
	int error = nondet_bool() ? EIO : 0;

	g_upd_failed = error != 0;
	return (error);
}

int
model_balloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp)
{
	if (nondet_bool()) {
		g_balloc_failed = 1;
		return (EIO);
	}
	g_databuf = model_getblk(&g_vn, lblkno(ip->i_fs, off), 16, 0, 0);
	g_databuf->b_blkno = 900;
	*bpp = g_databuf;
	return (0);
}

int
model_getinoquota(struct inode *ip)
{
	return (0);
}

int
model_vinvalbuf(struct vnode *vp, int flags, struct ucred *cred,
    struct proc *p, int slpflag, uint64_t slptimeo)
{
	return (0);
}

int
main(void)
{
	static struct inode ip;
	static struct ufsmount ump;
	static struct fs fs;
	static struct ufs1_dinode din;
	static struct inode_vtbl vtbl;
	static struct mount mnt;
	int i, off, flags, ret, meta_failed, want;
	int32_t odb[NDADDR], oib[NIADDR];
	daddr_t k, start, lastblock;

	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = 16;
	fs.fs_fsize = 8;
	fs.fs_frag = 2;
	fs.fs_bshift = 4;
	fs.fs_fshift = 3;
	fs.fs_qbmask = 15;
	fs.fs_qfmask = 7;
	fs.fs_bmask = ~15;
	fs.fs_fmask = ~7;
	fs.fs_nindir = 4;
	fs.fs_fsbtodb = 0;
	fs.fs_maxfilesize = (u_int64_t)1 << 40;
	ump.um_fstype = UM_UFS1;
	vtbl.iv_update = model_update;
	vtbl.iv_buf_alloc = model_balloc;
	g_cpu.ci_curproc = &g_proc;
	mnt.mnt_flag = nondet_bool() ? MNT_ASYNC : 0;
	g_vn.v_type = VREG;
	g_vn.v_mount = &mnt;
	g_vn.v_data = &ip;
	ip.i_fs = &fs;
	ip.i_ump = &ump;
	ip.i_vnode = &g_vn;
	ip.i_vtbl = &vtbl;
	ip.i_din1 = &din;
	din.di_size = 4096;
	for (i = 0; i < NDADDR; i++)
		din.di_db[i] = odb[i] = nondet_bool() ? 0 : 1000 + 4 * i;
	for (i = 0; i < NIADDR; i++)
		din.di_ib[i] = oib[i] = nondet_bool() ? 0 : i + 1;
	__CPROVER_havoc_object(g_mask);
	k = nondet_uint() % 41;
	off = nondet_bool() ? 8 : 0;
	flags = nondet_bool() ? IO_SYNC : 0;
	g_keep = k + (off != 0);
	lastblock = g_keep - 1;
	g_probe = nondet_uint() % 1850;

	ret = ffs_truncate(&ip, 16 * k + off, flags, NULL);

	meta_failed = g_upd_failed || g_bw_failed || g_read_failed;
	__CPROVER_assert((ret != 0) ==
	    (meta_failed || g_data_failed || g_balloc_failed),
	    "return: an error exactly when something failed");
	__CPROVER_assert(!(fs.fs_flags & FS_UNCLEAN) == !meta_failed,
	    "FS_UNCLEAN exactly after a failed metadata update or read");
	__CPROVER_assert(g_restored == g_bw_failed,
	    "every failed indirect write is restored");

	start = 0;
	if (ISDIRECT(g_probe)) {
		int d = (g_probe - 1000) >> 2, r = (g_probe - 1000) & 3;

		want = odb[d] != 0 &&
		    ((r == 0 && d >= g_keep) ||
		    (r == 1 && off != 0 && d == lastblock));
	} else
		want = tree_block(g_probe, oib, &start) && start >= g_keep;
	if (!meta_failed && !g_data_failed && !g_balloc_failed)
		__CPROVER_assert(g_probe_frees == want,
		    "success: exactly the blocks beyond the length are freed");

	__CPROVER_assert(g_nbuf == 0, "all buffers released or consumed");
	return (0);
}
