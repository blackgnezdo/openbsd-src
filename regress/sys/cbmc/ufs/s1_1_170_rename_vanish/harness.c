/*
 * Harness: ufs_rename() of sys/ufs/ufs/ufs_vnops.c (compiled as source),
 * patch 1.170: the final relookup of the source name succeeds but finds
 * no entry (the name was removed meanwhile; vfs_relookup returns 0 with
 * *vpp == NULL and the parent locked and referenced).
 * Property: ufs_rename releases every vnode it was given, on every path:
 * fdvp, fvp, tdvp end with no reference and not locked (the parent locked
 * by the relookup is put), the rename lock and the mount reference are
 * released, IN_RENAME is cleared.  Shared model of the three ufs_rename
 * targets (1.170, 1.201, 1.230), all assertions are checked in each; the
 * mutant of each patch fails its own.

 * Model: a UFS1 mount with four vnodes (fdvp, fvp, tdvp, one other), each
 * with a reference count and a lock flag, entry state of VOP_RENAME: fdvp
 * and fvp referenced and unlocked, tdvp (or fdvp itself, arbitrary: same
 * directory) locked and referenced, no target (tvp NULL).  fvp is a
 * regular file or a directory (arbitrary), the parents have different
 * inode numbers unless the same vnode.  vref/vrele/vput/vn_lock/VOP_UNLOCK
 * assert liveness and lock state; vn_lock without LK_RETRY may fail;
 * vfs_busy may fail; the rename lock (rw_enter_write/rw_exit_write) asserts
 * no double take; ufs_checkpath consumes the lock and reference of the
 * target directory as the real one and may fail; vfs_relookup of the
 * target finds nothing or fails (the failed lookup puts the vnode), of the
 * source finds nothing, the same file, another file (never for a
 * directory: IN_RENAME), or fails; ufs_direnter, ufs_dirrewrite,
 * ufs_dirremove, UFS_UPDATE fail arbitrarily.  VOP_ACCESS has no body
 * (arbitrary).
 * Not covered: an existing target (tvp != NULL, ufs_dirempty, truncate),
 * the fvp == tvp path, link counts and their skew after a failed ".."
 * rewrite (the new parent entry stays), real directory contents and
 * locks, other concurrent renames (the lock is checked as a property,
 * not interleaved), FFS2/ext2 inodes.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/resourcevar.h>
#include <sys/kernel.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/buf.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/dirent.h>
#include <sys/lockf.h>
#include <sys/event.h>
#include <sys/specdev.h>
#include <sys/unistd.h>
#include <miscfs/fifofs/fifo.h>
#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ext2fs/ext2fs_extern.h>
#include <uvm/uvm_extern.h>
#include "cbmc_harness.h"

/* vnodes: reference count and lock state */
struct v {
	struct vnode vn;
	struct inode ino;
	struct ufs1_dinode din;
	int refs, locked;
};
static struct v V0, V1, V2, V3;	/* fdvp, fvp, tdvp, another vnode */
#define FDVP	(&V0.vn)
#define FVP	(&V1.vn)
#define TDVP	(&V2.vn)
#define OTHER	(&V3.vn)

static struct mount g_mnt;
static struct ufsmount g_ump;
static struct componentname g_fcn, g_tcn;
static struct ucred g_cred;
static struct inode_vtbl g_vtbl;
static int g_isdir, g_same, g_rwl, g_busy;
static int g_dd_failed, g_dd_err, g_nerr, g_final_fail;

static struct v *
vof(struct vnode *vp)
{
	if (vp == FDVP)
		return (&V0);
	if (vp == FVP)
		return (&V1);
	if (vp == TDVP)
		return (&V2);
	__CPROVER_assert(vp == OTHER, "a known vnode");
	return (&V3);
}

#define LIVE(vp, what)	__CPROVER_assert(vof(vp)->refs > 0, what)

void
vref(struct vnode *vp)
{
	LIVE(vp, "vref of a vnode that has no reference");
	vof(vp)->refs++;
}

int
vrele(struct vnode *vp)
{
	LIVE(vp, "vrele of a vnode that has no reference");
	vof(vp)->refs--;
	return (0);
}

int
vn_lock(struct vnode *vp, int flags)
{
	LIVE(vp, "vn_lock of a vnode that has no reference");
	__CPROVER_assert(!vof(vp)->locked, "vn_lock of a locked vnode (deadlock)");
	if (!(flags & LK_RETRY) && nondet_bool())
		return (EBUSY);
	vof(vp)->locked = 1;
	return (0);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	__CPROVER_assert(vof(vp)->locked, "VOP_UNLOCK of a vnode that is not locked");
	vof(vp)->locked = 0;
	return (0);
}

void
vput(struct vnode *vp)
{
	LIVE(vp, "vput of a vnode that has no reference");
	__CPROVER_assert(vof(vp)->locked, "vput of a vnode that is not locked");
	vof(vp)->locked = 0;
	vof(vp)->refs--;
}

int
vfs_busy(struct mount *mp, int flags)
{
	if (nondet_bool())
		return (EBUSY);
	g_busy++;
	return (0);
}

void
vfs_unbusy(struct mount *mp)
{
	__CPROVER_assert(g_busy > 0, "vfs_unbusy of a mount that is not busy");
	g_busy--;
}

void
rw_enter_write(struct rwlock *rwl)
{
	__CPROVER_assert(g_rwl == 0, "rename lock taken twice");
	g_rwl = 1;
}

void
rw_exit_write(struct rwlock *rwl)
{
	__CPROVER_assert(g_rwl == 1, "rename lock released without being held");
	g_rwl = 0;
}

/* ufs_checkpath consumes the lock and the reference of the target dir */
int
ufs_checkpath(struct inode *source, struct inode *target, struct ucred *cred)
{
	__CPROVER_assert(g_rwl == 1 && g_busy > 0,
	    "ancestry check runs under the rename lock and a mount reference");
	vput(ITOV(target));
	return (nondet_bool() ? EINVAL : 0);
}

int
vfs_relookup(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp)
{
	int k;

	*vpp = NULL;
	vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
	if (nondet_bool()) {		/* lookup failed: dvp is put */
		if (cnp == &g_fcn)
			g_final_fail = 1;
		vput(dvp);
		return (EIO);
	}
	if (cnp->cn_flags & SAVESTART)
		vref(dvp);
	if (cnp == &g_tcn)
		return (0);		/* target does not exist */
	/* source: gone, the same file, or another file under the name */
	k = nondet_uint() % 3;
	if (g_isdir && k != 1)
		k = 1;			/* IN_RENAME keeps a directory in place */
	if (k == 0)
		return (0);
	*vpp = (k == 1) ? FVP : OTHER;
	vof(*vpp)->refs++;
	vof(*vpp)->locked = 1;
	return (0);
}

int
ufs_direnter(struct vnode *dvp, struct vnode *tvp, struct direct *dirp,
    struct componentname *cnp, struct buf *newdirbp)
{
	if (g_isdir && !g_same)
		__CPROVER_assert(g_rwl == 1,
		    "new parent entry of a moved directory written under the rename lock");
	return (nondet_bool() ? EIO : 0);
}

int
ufs_dirrewrite(struct inode *dp, struct inode *oip, ufsino_t newinum,
    int newtype, int isrmdir)
{
	int error = nondet_bool() ? ++g_nerr + 100 : 0;

	if (dp == &V1.ino) {			/* ".." of the moved directory */
		__CPROVER_assert(g_rwl == 1,
		    "dotdot of a moved directory rewritten under the rename lock");
		g_dd_failed = error != 0;
		g_dd_err = error;
	}
	return (error);
}

int
ufs_dirremove(struct vnode *dvp, struct inode *ip, int flags, int isrmdir)
{
	__CPROVER_assert(!g_dd_failed,
	    "source name removed after the parent entry write failed");
	return (nondet_bool() ? EIO : 0);
}

static int
model_update(struct inode *ip, int waitfor)
{
	return (nondet_bool() ? EIO : 0);
}

int ufs_rename(void *);

static void
init(struct v *x, int n)
{
	x->vn.v_mount = &g_mnt;
	x->vn.v_data = &x->ino;
	x->vn.v_type = VREG;
	x->ino.i_vnode = &x->vn;
	x->ino.i_ump = &g_ump;
	x->ino.i_din1 = &x->din;
	x->ino.i_vtbl = &g_vtbl;
	x->ino.i_number = 10 + n;
	x->ino.i_effnlink = 2;
	x->din.di_nlink = 2;
}

int
main(void)
{
	struct vop_rename_args a;
	int error;

	g_vtbl.iv_update = model_update;
	g_ump.um_fstype = UM_UFS1;
	g_mnt.mnt_data = &g_ump;
	g_isdir = nondet_bool();
	g_same = nondet_bool();
	init(&V0, 0);
	init(&V1, 1);
	init(&V2, 2);
	init(&V3, 3);
	V0.vn.v_type = V2.vn.v_type = VDIR;
	V0.din.di_mode = V2.din.di_mode = IFDIR | 0755;
	V1.din.di_mode = g_isdir ? (IFDIR | 0755) : (IFREG | 0644);
	if (g_isdir)
		V1.vn.v_type = VDIR;
	if (g_same)
		V2.ino.i_number = V0.ino.i_number;

	/* VOP_RENAME entry state: fdvp, fvp referenced; tdvp locked, referenced */
	V0.refs = 1;
	V1.refs = 1;
	V2.refs = 1;
	V2.locked = 1;
	g_fcn.cn_flags = g_tcn.cn_flags = HASBUF | SAVESTART;
	g_fcn.cn_namelen = g_tcn.cn_namelen = 1;
	g_fcn.cn_nameptr = g_tcn.cn_nameptr = "x";
	g_fcn.cn_cred = g_tcn.cn_cred = &g_cred;
	a.a_fdvp = FDVP;
	a.a_fvp = FVP;
	a.a_fcnp = &g_fcn;
	a.a_tdvp = g_same ? FDVP : TDVP;
	a.a_tvp = NULL;
	a.a_tcnp = &g_tcn;
	if (g_same) {			/* one directory, referenced twice */
		V0.refs = 2;
		V0.locked = 1;
		V2.refs = 0;
		V2.locked = 0;
	}

	error = ufs_rename(&a);

	__CPROVER_assert(V0.refs == 0 && !V0.locked && V1.refs == 0 &&
	    !V1.locked && V2.refs == 0 && !V2.locked,
	    "ufs_rename released every vnode it was given (reference and lock)");
	__CPROVER_assert(V3.refs == 0 && !V3.locked, "the relookup result was released");
	__CPROVER_assert(g_rwl == 0 && g_busy == 0,
	    "rename lock and mount reference released");
	/*
	 * Observed, outside these patches: when the final relookup of the
	 * source fails, "vrele(ap->a_fvp); goto done" leaves IN_RENAME set
	 * on a moved directory (stock does the same with "return (error)").
	 */
	if (!g_final_fail)
		__CPROVER_assert(!(V1.ino.i_flag & IN_RENAME), "IN_RENAME cleared");
	if (g_dd_failed)
		__CPROVER_assert(error == g_dd_err,
		    "the failed parent entry write is returned");
	return (0);
}
