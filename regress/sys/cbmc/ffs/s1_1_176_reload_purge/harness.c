/*
 * Harness: ffs_reload_vnode() of ffs_vfsops.c (the per-vnode step of
 * mount -u -o reload), patch 1.176.
 *
 * Property: for an in-use vnode whose inode has been re-read from the disk
 * (return 0 after the inode copy), the vnode's name cache entries are
 * purged while the vnode is still held (cache_purge before vput, not after
 * the release), so that no name resolved from the old directory contents
 * survives; the vnode is released once and no buffer is held on return.
 * Model: one vnode with an inode (UFS1, number 2) and a flag standing for
 * "the vnode has cache entries" (set at the start, cleared by
 * cache_purge); usecount 0 or 1; vget fails or holds the vnode; bread
 * returns a zeroed 8 KB block or fails; vinvalbuf succeeds; geometry:
 * 8 KB blocks, 64 inodes per block, one cylinder group.
 * Not covered: the namecache itself (entries of other vnodes that name
 * this one, which cache_purge also removes), vfs_mount_foreach_vnode,
 * UFS2 (the changed line is common to both), ffs_reload as a whole.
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
int nondet_int(void);

static struct vnode g_vp;
static struct buf g_buf;
static char g_blk[8192];
static int g_held, g_bheld, g_cached, g_reread, g_purged_late, g_released;

int
model_vget(struct vnode *vp, int flags)
{
	if (nondet_bool())
		return (EBUSY);
	g_held = 1;
	return (0);
}

void
model_vput(struct vnode *vp)
{
	__CPROVER_assert(g_held && !g_released, "vput of a held vnode, once");
	g_held = 0;
	g_released = 1;
}

int
model_vinvalbuf(struct vnode *vp, int flags, struct ucred *cred, struct proc *p,
    int slpflag, uint64_t slptimeo)
{
	return (0);
}

void
model_cache_purge(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_vp && g_held && !g_released,
	    "cache_purge on a vnode that is still held");
	g_cached = 0;
}

int
model_bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	__CPROVER_assert(size == 8192 && !g_bheld, "bread: block size, one buffer");
	g_bheld = 1;
	memset(&g_buf, 0, sizeof(g_buf));
	g_buf.b_data = g_blk;
	*bpp = &g_buf;
	if (nondet_bool())
		return (EIO);
	g_reread = 1;
	return (0);
}

void
model_brelse(struct buf *bp)
{
	__CPROVER_assert(bp == &g_buf && g_bheld, "brelse of the held buffer");
	g_bheld = 0;
}

struct ffs_reload_args {
	struct fs *fs;
	struct proc *p;
	struct ucred *cred;
	struct vnode *devvp;
};

int ffs_reload_vnode(struct vnode *, void *);

int
main(void)
{
	static struct inode ip;
	static struct ufs1_dinode din;
	static struct ufsmount ump;
	static struct fs fs;
	static struct vnode devvp;
	static struct ffs_reload_args fra;
	int error, inuse;

	fs.fs_magic = FS_UFS1_MAGIC;
	fs.fs_bsize = 8192;
	fs.fs_fsize = 1024;
	fs.fs_frag = 8;
	fs.fs_fragshift = 3;
	fs.fs_fsbtodb = 1;
	fs.fs_ipg = 64;
	fs.fs_inopb = 64;
	fs.fs_fpg = 1024;
	fs.fs_iblkno = 3;
	fs.fs_ncg = 1;
	ump.um_fstype = UM_UFS1;
	ip.i_ump = &ump;
	ip.i_fs = &fs;
	ip.i_din1 = &din;
	ip.i_number = 2;
	ip.i_vnode = &g_vp;
	g_vp.v_data = &ip;
	inuse = nondet_bool();
	g_vp.v_usecount = inuse ? 1 : 0;
	fra.fs = &fs;
	fra.devvp = &devvp;
	g_cached = 1;

	error = ffs_reload_vnode(&g_vp, &fra);

	if (error == 0 && g_reread)
		__CPROVER_assert(!g_cached,
		    "reloaded inode: cached names of the vnode are purged");
	__CPROVER_assert(!g_bheld, "no buffer held on return");
	return (0);
}
