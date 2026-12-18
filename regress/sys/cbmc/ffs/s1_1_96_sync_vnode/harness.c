/*
 * Harness: ffs_sync_vnode() (#included) for one vnode of a mount scan, as
 * called from vfs_mount_foreach_vnode() by ffs_sync().
 * Properties: the inode is never dereferenced when v_data is NULL (vnode
 * being reclaimed); UFS_UPDATE (which can sleep and so let the vnode be
 * reclaimed) and VOP_FSYNC run only with the vnode held (vget succeeded)
 * and v_data valid, never on a VXLOCK vnode; on a MNT_WAIT sync a held
 * vnode with IN_LAZYMOD gets IN_MODIFIED before VOP_FSYNC (deferred
 * timestamps are flushed), and one with only IN_LAZYMOD is not skipped.
 * Model: vget, vrele, VOP_FSYNC, VOP_UNLOCK are replaced (vget may fail,
 * nondet); iv_update is a model that asserts the vnode is held.  The
 * reclaim race itself is not modelled, only the guards: v_type, v_data
 * and v_lflag are arbitrary at entry.
 */
#include "cbmc_harness.h"

struct vnode *rootvp;
#include "ffs_vfsops.c"

int nondet_int(void);
unsigned int nondet_uint(void);

static struct vnode vn;
static struct inode ino;
static int g_held, g_fsync, g_wait_lazy;

int
model_vget(struct vnode *vp, int flags)
{
	__CPROVER_assert(vp->v_data != NULL, "vget: vnode not reclaimed");
	__CPROVER_assert(!(vp->v_lflag & VXLOCK), "vget: vnode not VXLOCK");
	if (nondet_bool())
		return (EBUSY);
	g_held = 1;
	return (0);
}

int
model_vrele(struct vnode *vp)
{
	__CPROVER_assert(g_held == 0, "vrele after unlock");
	return (0);
}

int
model_unlock(struct vnode *vp)
{
	__CPROVER_assert(g_held, "unlock of a held vnode");
	g_held = 0;
	return (0);
}

int
model_fsync(struct vnode *vp, struct ucred *cred, int waitfor, struct proc *p)
{
	__CPROVER_assert(g_held, "VOP_FSYNC with the vnode held and locked");
	__CPROVER_assert(vp->v_data == &ino, "VOP_FSYNC with a live inode");
	if (g_wait_lazy)
		__CPROVER_assert(ino.i_flag & IN_MODIFIED,
		    "deferred timestamp flushed by VOP_FSYNC");
	g_fsync = 1;
	g_held = 1;
	return (nondet_bool() ? EIO : 0);
}

int
model_update(struct inode *ip, int waitfor)
{
	__CPROVER_assert(g_held, "UFS_UPDATE with the vnode held");
	__CPROVER_assert(ip->i_vnode->v_data == ip, "UFS_UPDATE on a live inode");
	return (0);
}

int
main(void)
{
	static struct inode_vtbl vtbl;
	static struct ffs_sync_args fsa;
	static struct mount mnt;

	vtbl.iv_update = model_update;
	ino.i_vtbl = &vtbl;
	ino.i_vnode = &vn;
	ino.i_flag = nondet_int();
	ino.i_effnlink = nondet_int();
	vn.v_type = nondet_bool() ? VNON : VREG;
	vn.v_data = nondet_bool() ? &ino : NULL;
	vn.v_lflag = nondet_bool() ? VXLOCK : 0;
	if (nondet_bool())
		LIST_INIT(&vn.v_dirtyblkhd);
	else
		vn.v_dirtyblkhd.lh_first = (struct buf *)&ino;
	fsa.waitfor = nondet_bool() ? MNT_WAIT : MNT_NOWAIT;
	fsa.inflight = 0;
	fsa.nlink0 = nondet_uint() % 1000;
	g_wait_lazy = fsa.waitfor == MNT_WAIT && (ino.i_flag & IN_LAZYMOD) &&
	    vn.v_data != NULL && vn.v_type != VNON;

	(void)ffs_sync_vnode(&vn, &fsa);

	/* a live, unreclaimed vnode with deferred timestamps on a MNT_WAIT
	   sync is either flushed or counted as unfinished */
	if (g_wait_lazy && !(vn.v_lflag & VXLOCK))
		__CPROVER_assert(g_fsync || fsa.inflight != 0,
		    "LAZYMOD vnode is flushed or counted as in flight");
	__CPROVER_assert(!g_held, "vnode released");
	return (0);
}
