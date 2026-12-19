/*
 * Harness: ffs_vget() of sys/ufs/ffs/ffs_vfsops.c (compiled as source),
 * patch 1.164, for an inode that is not in the hash and whose block read
 * by bread() succeeds with a residual count (b_resid != 0, no error), or
 * fails, or is complete.
 * Property: a short inode block is never used: ffs_vget returns EIO with
 * *vpp == NULL, the buffer is released with B_INVAL (so the partly read
 * block is not cached as valid), and no inode data is built from it
 * (no vnode is handed out).  A complete read returns the vnode.
 * Model: UFS1, fs_bsize 256 (2 inodes per block, 16 inodes per group,
 * geometry by arithmetic, inode number arbitrary 0..31); getnewvnode,
 * pool_get (typed inode / dinode objects), ufs_ihashget (miss),
 * ufs_ihashins (success), vput/vrele (count), ffs_vinit (may fail),
 * arc4random (nonzero) are models; bread returns a buffer of the block
 * size with b_resid arbitrary 0..bsize (or an error); the buffer content
 * is arbitrary (zero under CBMC).  brelse asserts that a buffer with
 * b_resid != 0 carries B_INVAL.
 * Not covered: UFS2 (FFS2 is not compiled), the hash retry (EEXIST),
 * getnewvnode failure, the real buffer cache and ihash, ffs_vinit's
 * work, the old inode format fix up (fs_inodefmt >= FS_44INODEFMT).
 */
/* Same headers as ffs_vfsops.c, so that struct types match at link time. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/mbuf.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/sysctl.h>
#include <sys/pool.h>
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/specdev.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/dirhash.h>
#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <uvm/uvm_extern.h>
#include "cbmc_harness.h"

_Bool nondet_bool(void);
unsigned int nondet_uint(void);

#define BSIZE	256

extern struct pool ffs_ino_pool, ffs_dinode1_pool;

static int g_held, g_vnodes;
static int g_short;
static struct vnode g_devvp;

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *b;

	__CPROVER_assert(size == BSIZE, "bread called with the block size");
	b = CBMC_NEW(struct buf);
	b->b_data = CBMC_NEW_ARRAY(char, BSIZE);
	b->b_bufsize = size;
	b->b_bcount = size;
	g_held++;
	*bpp = b;
	if (nondet_bool())
		return (EIO);
	b->b_resid = nondet_uint() % (BSIZE + 1);
	g_short = b->b_resid != 0;
	return (0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(g_held == 1, "brelse of a held buffer, once");
	if (bp->b_resid != 0)
		__CPROVER_assert(bp->b_flags & B_INVAL,
		    "short buffer is released invalid");
	g_held--;
	free(bp->b_data, M_TEMP, 0);
	free(bp, M_TEMP, sizeof(*bp));
}

int
model_getnewvnode(enum vtagtype tag, struct mount *mp,
    const struct vops *vops, struct vnode **vpp)
{
	*vpp = CBMC_NEW(struct vnode);
	(*vpp)->v_mount = mp;
	g_vnodes++;
	return (0);
}

struct vnode *
model_ihashget(dev_t dev, ufsino_t inum)
{
	return (NULL);
}

int
model_ihashins(struct inode *ip)
{
	return (0);
}

void *
model_pool_get(struct pool *pp, int flags)
{
	if (pp == &ffs_ino_pool)
		return (CBMC_NEW(struct inode));
	__CPROVER_assert(pp == &ffs_dinode1_pool, "pool_get: a known pool");
	return (CBMC_NEW(struct ufs1_dinode));
}

void
model_vput(struct vnode *vp)
{
	__CPROVER_assert(g_vnodes == 1, "vput of the vnode, once");
	g_vnodes--;
	free(vp->v_data, M_TEMP, 0);
	free(vp, M_TEMP, 0);
}

int
model_vrele(struct vnode *vp)
{
	model_vput(vp);
	return (0);
}

int
model_vinit(struct mount *mp, struct vnode **vpp)
{
	return (nondet_bool() ? EIO : 0);
}

u_int32_t
model_arc4random(void)
{
	return (1);
}

int ffs_vget(struct mount *, ino_t, struct vnode **);

int
main(void)
{
	static struct mount mnt;
	static struct ufsmount ump;
	static struct fs fs;
	struct vnode *vp = NULL;
	int error;

	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = BSIZE;
	fs.fs_fsize = BSIZE;
	fs.fs_frag = 1;
	fs.fs_fragshift = 0;
	fs.fs_fsbtodb = 0;
	fs.fs_ipg = 16;
	fs.fs_inopb = 2;
	fs.fs_fpg = 64;
	fs.fs_iblkno = 8;
	fs.fs_cgmask = ~0;
	fs.fs_inodefmt = FS_44INODEFMT;
	ump.um_fs = &fs;
	ump.um_fstype = UM_UFS1;
	ump.um_devvp = &g_devvp;
	mnt.mnt_data = &ump;

	error = ffs_vget(&mnt, nondet_uint() % 32, &vp);

	if (g_short) {
		__CPROVER_assert(error == EIO && vp == NULL,
		    "short inode block read: EIO and no vnode");
	}
	if (error == 0) {
		__CPROVER_assert(vp != NULL, "success returns a vnode");
		__CPROVER_assert(!g_short, "no vnode from a short read");
	} else
		__CPROVER_assert(vp == NULL, "failure returns no vnode");
	__CPROVER_assert(g_held == 0, "inode block buffer released");
	return (0);
}
