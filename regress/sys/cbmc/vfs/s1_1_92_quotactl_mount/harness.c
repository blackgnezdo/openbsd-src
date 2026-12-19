/*
 * Harness: sys_quotactl() of sys/kern/vfs_syscalls.c (compiled as source),
 * patch 1.92.
 * Property: the mount is kept allocated until VFS_QUOTACTL has returned:
 * releasing the path vnode (vrele, which can sleep in VOP_INACTIVE) may
 * let a concurrent unmount drop the mount's own reference
 * (dounmount_leaf: vfs_mount_free), and VFS_QUOTACTL must not run on a
 * freed mount (ufs_quotactl's vfs_busy(mp) touches it).  A vnode without
 * mount returns ENOENT (no VFS_QUOTACTL on NULL).  The reference count is
 * balanced on return.
 * Model: one mount (CBMC_NEW heap object, mnt_op with a vfs_quotactl model
 * that reads the mount, as vfs_busy does) whose reference count starts at
 * 1 (the mount's own); vfs_mount_take/vfs_mount_rele count and free the
 * mount at zero; namei returns the vnode (v_mount the mount, or NULL), may
 * fail; vrele is the sleep point where, once, the unmount runs
 * (MNT_UNMOUNT set, the mount's own reference dropped).  VFS_QUOTACTL
 * may fail.
 * Not covered: the filesystem's quotactl code (ufs_quotactl), the unmount
 * itself beyond the reference drop, a second unmount, namei details,
 * unveil, real refcnt (single-threaded counter).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/filedesc.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/lock.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/pledge.h>
#include <sys/uio.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/ktrace.h>
#include <sys/unistd.h>
#include <sys/specdev.h>
#include <sys/resourcevar.h>
#include <sys/signalvar.h>
#include <sys/syscallargs.h>
#include "cbmc_harness.h"

static struct mount *g_mp;
static struct vnode g_vp;
static int g_refs, g_unmounted, g_nquotactl;

int
namei(struct nameidata *ndp)
{
	if (nondet_bool())
		return (ENOENT);
	ndp->ni_vp = &g_vp;
	return (0);
}

struct mount *
vfs_mount_take(struct mount *mp)
{
	g_refs++;
	return (mp);
}

void
vfs_mount_rele(struct mount *mp)
{
	__CPROVER_assert(g_refs > 0, "vfs_mount_rele without a reference");
	if (--g_refs == 0)
		free(mp, M_MOUNT, sizeof(*mp));
}

int
model_vrele(struct vnode *vp)
{
	/* VOP_INACTIVE may sleep: the unmount may run now */
	if (g_mp != NULL && !g_unmounted && nondet_bool()) {
		g_unmounted = 1;
		g_mp->mnt_flag |= MNT_UNMOUNT;	/* vfs_mount_free */
		vfs_mount_rele(g_mp);
	}
	return (0);
}

static int
model_quotactl(struct mount *mp, int cmd, uid_t uid, caddr_t arg,
    struct proc *p)
{
	g_nquotactl++;
	/* vfs_busy(mp) reads the mount */
	__CPROVER_assert(mp != NULL, "VFS_QUOTACTL on a mount");
	if (mp->mnt_flag & MNT_UNMOUNT)
		return (EBUSY);
	return (nondet_bool() ? EINVAL : 0);
}

int
main(void)
{
	static struct proc p;
	static struct vfsops vops;
	struct sys_quotactl_args args;
	register_t retval;
	int error;

	vops.vfs_quotactl = model_quotactl;
	g_mp = CBMC_NEW(struct mount);
	g_mp->mnt_op = &vops;
	g_refs = 1;
	g_vp.v_mount = nondet_bool() ? g_mp : NULL;
	SCARG(&args, path) = NULL;
	SCARG(&args, cmd) = nondet_int();
	SCARG(&args, uid) = nondet_int();
	SCARG(&args, arg) = NULL;

	error = sys_quotactl(&p, &args, &retval);

	if (g_vp.v_mount == NULL)
		__CPROVER_assert(g_nquotactl == 0, "no quotactl without a mount");
	else if (error != ENOENT || g_nquotactl != 0)
		__CPROVER_assert(g_refs == 1 - g_unmounted,
		    "mount reference balanced");
	return (error == 12345);
}
