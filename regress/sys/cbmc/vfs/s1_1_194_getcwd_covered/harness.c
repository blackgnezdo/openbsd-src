/*
 * Harness: vfs_getcwd_common() of sys/kern/vfs_getcwd.c (#included),
 * patch 1.194, for a directory that is the root of a mounted filesystem
 * (VROOT) so the walk steps up to the covered vnode.
 * Property: the covered vnode is referenced before the mount root is
 * released.  vput() can sleep (VOP_INACTIVE), and a forced unmount in that
 * window drops the mount's reference on the covered vnode (dounmount_leaf:
 * v_mountedhere = NULL; vrele); vref, vn_lock, vput and vrele are only
 * called on vnodes with a reference, and a NULL covered vnode ends the walk
 * with ENOENT without vref(NULL).
 * Model: three vnodes: lvp (VROOT of a mount, one reference from the
 * caller), rvp (the process root, VDIR, one reference) and cvp (the covered
 * vnode, VDIR, v_usecount 1 or 2, or no covered vnode).  vput(root) is the
 * sleep point: nondeterministically (once) the unmount runs and drops one
 * reference of cvp.  vref/vput/vrele/vn_lock assert v_usecount > 0 on their
 * vnode; vn_lock may fail.  The name cache and directory scan are models
 * that release lvp and fail (ENOENT) or ask for the scan (-1) which fails;
 * VOP_ACCESS has no body.  flags arbitrary, limit 4.
 * Not covered: more than one mount crossing, the successful path up to the
 * root (getcache/scandir contents), real locking, v_id changes.
 */
#include "cbmc_harness.h"

#include "vfs_getcwd.c"

static struct vnode *g_lvp, *g_rvp, *g_cvp;
static int g_unmounted;

#define live(vp, what)	__CPROVER_assert((vp)->v_usecount > 0, what)

void
model_vref(struct vnode *vp)
{
	live(vp, "vref of a vnode that has no reference");
	vp->v_usecount++;
}

int
model_vrele(struct vnode *vp)
{
	live(vp, "vrele of a vnode that has no reference");
	vp->v_usecount--;
	return (0);
}

void
model_vput(struct vnode *vp)
{
	live(vp, "vput of a vnode that has no reference");
	/* VOP_INACTIVE may sleep: a forced unmount may run now */
	if (vp == g_lvp && g_cvp != NULL && !g_unmounted && nondet_bool()) {
		g_unmounted = 1;
		g_cvp->v_usecount--;	/* dounmount_leaf: vrele(coveredvp) */
	}
	vp->v_usecount--;
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	live(vp, "vn_lock of a vnode that has no reference");
	return (nondet_bool() ? EBUSY : 0);
}

int
model_getcache(struct vnode **lvpp, struct vnode **uvpp, char **bpp,
    char *bufp)
{
	int error;

	if (nondet_bool())
		return (-1);
	error = ENOENT;
	model_vrele(*lvpp);
	*lvpp = NULL;
	return (error);
}

int
model_scandir(struct vnode **lvpp, struct vnode **uvpp, char **bpp,
    char *bufp, struct proc *p)
{
	model_vrele(*lvpp);
	*lvpp = NULL;
	return (EIO);
}

int
main(void)
{
	static struct proc p;
	static struct filedesc fdp;
	static struct mount mnt, cmnt;
	static struct vnode lvp, rvp, cvp;
	char buf[8], *bp = &buf[8];
	int error, extra;

	p.p_fd = &fdp;
	lvp.v_type = VDIR;
	lvp.v_flag = VROOT;
	lvp.v_usecount = 1;
	lvp.v_mount = &mnt;
	rvp.v_type = VDIR;
	rvp.v_usecount = 1;
	rvp.v_mount = &cmnt;
	cvp.v_type = VDIR;
	extra = nondet_bool();
	cvp.v_usecount = 1 + extra;
	cvp.v_mount = &cmnt;
	g_lvp = &lvp;
	g_rvp = &rvp;
	mnt.mnt_vnodecovered = nondet_bool() ? &cvp : NULL;
	g_cvp = mnt.mnt_vnodecovered;

	error = vfs_getcwd_common(&lvp, &rvp, &bp, buf, 4, nondet_int(), &p);

	__CPROVER_assert(rvp.v_usecount == 1, "root vnode reference balanced");
	if (g_cvp != NULL)
		__CPROVER_assert(cvp.v_usecount == 1 + extra - g_unmounted,
		    "covered vnode reference balanced");
	return (error == 12345);
}
