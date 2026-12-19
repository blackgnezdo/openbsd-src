/*
 * Harness: vfs_lookup() of sys/kern/vfs_lookup.c (#included with
 * vfs_lookup_internal), patch 1.194, for the path ".." started in the root
 * directory of a mounted filesystem (VROOT, not the process root, not
 * rootvnode) so the lookup steps up to the covered vnode.
 * Property: the covered vnode is referenced before the mount root is
 * released.  vput() can sleep (VOP_INACTIVE), and a forced unmount in that
 * window drops the mount's reference on the covered vnode (dounmount_leaf:
 * v_mountedhere = NULL; vrele); vref, vput, vrele, vn_lock are only called
 * on vnodes with a reference, and a mount without covered vnode fails with
 * ENOENT instead of vref(NULL).
 * Model: three vnodes: the start directory (VROOT of a mount, one
 * reference), the process root (VDIR) and rootvnode, and the covered vnode
 * (VDIR, v_usecount 1 or 2, or no covered vnode).  vput of the mount root
 * is the sleep point: nondeterministically (once) the unmount runs and
 * drops one reference of the covered vnode.  vref/vput/vrele/vn_lock
 * assert v_usecount > 0; VOP_LOOKUP is a model that fails (ENOENT) after
 * the step up.  unveil_check_component has no body; NOCROSSMOUNT, flags
 * otherwise as for a plain LOOKUP.
 * Not covered: the rest of the path walk (VOP_LOOKUP success, symlinks,
 * mounted-on directories going down), more than one mount crossing,
 * unveil, real locking.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include "cbmc_harness.h"

static struct cpu_info g_cpu;
static struct proc g_proc;
#undef curcpu
#define curcpu()	(&g_cpu)


#include "vfs_lookup.c"

static struct vnode *g_lvp, *g_cvp;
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
model_vop_lookup(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp)
{
	return (ENOENT);
}

int
main(void)
{
	static struct nameidata nd;
	static struct mount mnt, cmnt;
	static struct vnode lvp, rvp, cvp, rootv;
	static char path[3] = "..";
	int error, extra;

	g_cpu.ci_curproc = &g_proc;
	lvp.v_type = VDIR;
	lvp.v_flag = VROOT;
	lvp.v_usecount = 1;
	lvp.v_mount = &mnt;
	rvp.v_type = VDIR;
	rvp.v_usecount = 1;
	rvp.v_mount = &cmnt;
	rootv.v_type = VDIR;
	rootv.v_usecount = 1;
	rootv.v_mount = &cmnt;
	rootvnode = &rootv;
	cvp.v_type = VDIR;
	extra = nondet_bool();
	cvp.v_usecount = 1 + extra;
	cvp.v_mount = &cmnt;
	g_lvp = &lvp;
	mnt.mnt_vnodecovered = nondet_bool() ? &cvp : NULL;
	g_cvp = mnt.mnt_vnodecovered;

	nd.ni_cnd.cn_nameiop = LOOKUP;
	nd.ni_cnd.cn_flags = nondet_bool() ? NOCACHE : 0;
	nd.ni_cnd.cn_pnbuf = path;
	nd.ni_cnd.cn_nameptr = path;
	nd.ni_pathlen = 3;
	nd.ni_startdir = &lvp;
	nd.ni_rootdir = &rvp;

	error = vfs_lookup(&nd);

	__CPROVER_assert(error != 0, "lookup of .. in this model fails after the step up");
	if (g_cvp != NULL)
		__CPROVER_assert(cvp.v_usecount == 1 + extra - g_unmounted,
		    "covered vnode reference balanced");
	return (error == 12345);
}
