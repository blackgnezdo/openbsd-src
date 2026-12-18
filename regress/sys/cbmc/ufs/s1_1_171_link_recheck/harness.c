/*
 * Harness: ufs_link() of sys/ufs/ufs/ufs_vnops.c (patch 1.171), the
 * dvp != vp case.
 *
 * vn_lock() is replaced by a model of what can happen to the source vnode
 * while link sleeps for its lock: nothing, it is revoked (vclean: v_data
 * NULL, v_op = dead vnode operations, whose vop_lock is not ufs_lock),
 * or it is recycled for a file of another mount (other v_mount, other
 * inode).  In every case the lock is then granted (vn_lock returns 0 for
 * a dead vnode: deadfs lock succeeds).
 * Properties: ufs_link does not dereference a NULL v_data (CBMC null
 * pointer check), and if the source is not the vnode it was looked up as
 * (dead or foreign) it returns ENOENT and changes no inode (nlink,
 * effnlink unchanged for both the original and the foreign inode).
 * The source vnode is always locked on entry and ufs_link unlocks it
 * (VOP_UNLOCK count is asserted to be 1).
 *
 * Model: UFS1 inodes (FFS2 compiled out of the DIP choice is irrelevant
 * to the check), VOP_ABORTOP, UFS_UPDATE, ufs_direnter, ufs_makedirentry,
 * vput, knote and pool_put are no-ops or arbitrary.  Not covered: a
 * revoke between the check and the end of ufs_link (the vnode lock is
 * held, vclean waits for it), ext2fs inodes, the directory vnode being
 * revoked.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/errno.h>
#include <sys/lock.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#include "cbmc_harness.h"

static struct mount mnt_a, mnt_b;
static struct vnode dvn, svn;
static struct vops ufs_ops, dead_ops;
static struct ufsmount ump;
static struct inode dino, sino, fino;
static struct ufs1_dinode sdin, fdin, ddin;
static struct inode_vtbl vtbl;
static struct vop_link_args args;
static struct componentname cn;
static int g_unlocks;

static int
model_update(struct inode *ip, int waitfor)
{
	return (nondet_int());
}

/* A dead vnode's lock operation: deadfs. */
static int
model_dead_lock(void *v)
{
	return (0);
}

int
vn_lock(struct vnode *vp, int flags)
{
	int k = nondet_int();

	if (k == 1) {			/* revoked */
		vp->v_data = NULL;
		vp->v_op = &dead_ops;
	} else if (k == 2) {		/* recycled for another mount */
		vp->v_mount = &mnt_b;
		vp->v_data = &fino;
	}
	return (0);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	g_unlocks++;
	return (0);
}

int
main(void)
{
	nlink_t nl0, fnl0;
	int32_t en0, fen0;
	int error, k_ok;

	vtbl.iv_update = model_update;
	ufs_ops.vop_lock = ufs_lock;
	dead_ops.vop_lock = model_dead_lock;
	ump.um_fstype = UM_UFS1;

	dvn.v_mount = &mnt_a;
	dvn.v_data = &dino;
	dino.i_vnode = &dvn;
	dino.i_ump = &ump;
	dino.i_din1 = &ddin;
	dino.i_vtbl = &vtbl;

	svn.v_mount = &mnt_a;
	svn.v_op = &ufs_ops;
	svn.v_data = &sino;
	sino.i_vnode = &svn;
	sino.i_ump = &ump;
	sino.i_din1 = &sdin;
	sino.i_vtbl = &vtbl;
	sdin.di_nlink = nondet_ushort();
	sino.i_effnlink = nondet_short();
	sdin.di_flags = nondet_uint();

	fino.i_vnode = &svn;
	fino.i_ump = &ump;
	fino.i_din1 = &fdin;
	fino.i_vtbl = &vtbl;
	fdin.di_nlink = nondet_ushort();
	fino.i_effnlink = nondet_short();

	nl0 = sdin.di_nlink;
	en0 = sino.i_effnlink;
	fnl0 = fdin.di_nlink;
	fen0 = fino.i_effnlink;

	cn.cn_flags = HASBUF;
	args.a_dvp = &dvn;
	args.a_vp = &svn;
	args.a_cnp = &cn;

	error = ufs_link(&args);

	if (svn.v_data != &sino) {
		/* revoked or recycled: source is not the vnode looked up */
		__CPROVER_assert(error == ENOENT,
		    "ufs_link: revoked or recycled source returns ENOENT");
		__CPROVER_assert(sdin.di_nlink == nl0 && sino.i_effnlink == en0 &&
		    fdin.di_nlink == fnl0 && fino.i_effnlink == fen0,
		    "ufs_link: no inode changed for a revoked source");
	}
	__CPROVER_assert(g_unlocks == 1, "ufs_link: source unlocked once");
	return (0);
}
