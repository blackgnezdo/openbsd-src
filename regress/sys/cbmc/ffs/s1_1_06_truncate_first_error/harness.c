/*
 * Harness: ffs_truncate() (#included with ffs_indirtrunc) lengthening or
 * shortening a UFS1 file whose last-block write (bwrite of the partial
 * block), inode update (UFS_UPDATE), vinvalbuf, and the reads and writes
 * of its indirect blocks (biowait, bwrite in ffs_indirtrunc) fail
 * nondeterministically, each with a distinct error number.
 * Property: ffs_truncate returns the FIRST error that happened, in time
 * order, and 0 when nothing failed: a later success or a later failure
 * must not replace it.  Every injected failure takes the next number from
 * g_nerr; the first one is kept in g_first.
 * Model: 4 pointers per indirect block of 16 bytes (fs_nindir 4), block
 * numbers are names (child of id at index j is id*8+j+1, roots 1, 2 for
 * single and double indirect, direct blocks 1000+i), the strategy model
 * fills an indirect block with arbitrary zero/non-zero pointers.
 * getblk/bwrite/bawrite/bdwrite/brelse buffers are heap objects consumed
 * by the write models.  UFS_BUF_ALLOC returns a 16 byte buffer or an
 * error.  Vnode is a regular file or a directory, IO_SYNC arbitrary,
 * MNT_ASYNC arbitrary.  length is arbitrary in 0..20 blocks plus a byte
 * offset (partial last block included), osize is 256 blocks, so every
 * call either lengthens or shortens (an equal length returns early).
 * ffs_blkfree, getinoquota, ufs_quota_free_blocks are no-op models.
 * Not covered: UFS2 (8 byte pointers), triple indirect block, symlinks,
 * quotas, the buffer cache itself, real NINDIR (2048), length beyond
 * 20 blocks.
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

static int g_nerr, g_first, g_nbuf;
static struct vnode g_vn;

/* an injected failure: a fresh nonzero error number, the first is kept */
static int
fail(void)
{
	g_nerr++;
	if (g_first == 0)
		g_first = g_nerr;
	return (g_nerr);
}

static int
maybe_fail(void)
{
	return (nondet_bool() ? fail() : 0);
}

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
	return (maybe_fail());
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
	int error = maybe_fail();

	model_free_buf(bp);
	return (error);
}

void
model_bawrite(struct buf *bp)
{
	model_free_buf(bp);	/* errors are not reported */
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
}

int
model_getinoquota(struct inode *ip)
{
	return (0);
}

int
model_quota_free(struct inode *ip, daddr_t change, struct ucred *cred,
    enum ufs_quota_flags flags)
{
	return (0);
}

int
model_vinvalbuf(struct vnode *vp, int flags, struct ucred *cred,
    struct proc *p, int slpflag, uint64_t slptimeo)
{
	return (maybe_fail());
}

int
model_update(struct inode *ip, int waitfor)
{
	return (maybe_fail());
}

int
model_buf_alloc(struct inode *ip, off_t off, int size, struct ucred *cred,
    int flags, struct buf **bpp)
{
	int error = maybe_fail();

	if (error)
		return (error);
	*bpp = model_getblk(ITOV(ip), 0, 16, 0, 0);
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
	int i, ret;
	off_t length;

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
	vtbl.iv_buf_alloc = model_buf_alloc;
	g_cpu.ci_curproc = &g_proc;
	mnt.mnt_flag = nondet_bool() ? MNT_ASYNC : 0;
	g_vn.v_type = nondet_bool() ? VREG : VDIR;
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
	din.di_ib[0] = nondet_bool() ? 0 : 1;
	din.di_ib[1] = nondet_bool() ? 0 : 2;

	length = nondet_uint() % (16 * 20 + 16);
	ret = ffs_truncate(&ip, length, nondet_bool() ? IO_SYNC : 0, NULL);

	__CPROVER_assert(ret == g_first,
	    "ffs_truncate returns the first error, 0 if none");
	__CPROVER_assert(g_nbuf == 0, "all buffers released or consumed");
	return (0);
}
