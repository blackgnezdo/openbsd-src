/*
 * Harness: ffs_truncate() (#included with ffs_indirtrunc) shortening a
 * UFS1 file that has direct blocks and single, double and triple indirect
 * blocks, with the inode update (UFS_UPDATE) and the writes of the
 * shortened indirect blocks (bwrite) failing nondeterministically.
 * Property: ffs_blkfree() is never called for a block whose pointer
 * removal is not on disk: if the nearest ancestor indirect block that was
 * rewritten (bwrite) failed, or, with no such ancestor (pointer in the
 * inode), if UFS_UPDATE failed.
 * Model: 4 pointers per indirect block of 16 bytes (fs_nindir 4), block
 * numbers are names: a child of block id at index j is id*8+j+1 (roots
 * 1, 2, 3 for single, double, triple), direct blocks 1000+i, so ancestors
 * follow from the number.  The strategy model fills an indirect block
 * with arbitrary zero/non-zero pointers.  getblk/bwrite/bawrite/bdwrite/
 * brelse buffers are heap objects consumed by the write models; bwrite
 * may fail (EIO), bawrite and bdwrite cannot report errors (an MNT_ASYNC
 * mount takes the bawrite path).  length is a multiple of the block size
 * below osize (the partial block path of ffs_truncate is not covered), at
 * most 40 blocks (reaches the single and double indirect cuts and the
 * whole-subtree frees of all three levels).
 * Not covered: UFS2 (8 byte pointers), fragments, partial last block,
 * quotas, vinvalbuf and the buffer cache itself, real NINDIR (2048).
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
		p[j] = nondet_bool() ? 0 : (int32_t)(id * 8 + j + 1);
	return (0);
}

int
model_biowait(struct buf *bp)
{
	return (nondet_bool() ? EIO : 0);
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

	__CPROVER_assert(nw < 4, "bwrite: at most three rewritten blocks");
	if (nw < 4) {
		w_id[nw] = id;
		w_failed[nw++] = error != 0;
	}
	model_free_buf(bp);
	return (error);
}

void
model_bawrite(struct buf *bp)
{
	daddr_t id = bp->b_blkno;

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

	for (k = 0; k < 3 && !gov; k++) {
		if (a <= 0 || a >= 1000)
			break;
		a = (a - 1) / 8;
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
main(void)
{
	static struct inode ip;
	static struct ufsmount ump;
	static struct fs fs;
	static struct ufs1_dinode din;
	static struct inode_vtbl vtbl;
	static struct mount mnt;
	int i;

	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = 16;
	fs.fs_fsize = 16;
	fs.fs_frag = 1;
	fs.fs_bshift = 4;
	fs.fs_fshift = 4;
	fs.fs_qbmask = 15;
	fs.fs_qfmask = 15;
	fs.fs_bmask = ~15;
	fs.fs_fmask = ~15;
	fs.fs_nindir = 4;
	fs.fs_fsbtodb = 0;
	fs.fs_maxfilesize = (u_int64_t)1 << 40;
	ump.um_fstype = UM_UFS1;
	vtbl.iv_update = model_update;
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
		din.di_db[i] = nondet_bool() ? 0 : 1000 + i;
	for (i = 0; i < NIADDR; i++)
		din.di_ib[i] = nondet_bool() ? 0 : i + 1;

	(void)ffs_truncate(&ip, 16 * (nondet_uint() % 41), 0, NULL);

	__CPROVER_assert(g_nbuf == 0, "all buffers released or consumed");
	return (0);
}
