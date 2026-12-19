/*
 * Harness: sys_mount() of sys/kern/vfs_syscalls.c (compiled as source with
 * mount_abort and checkdirs), patch 1.14: a new (not MNT_UPDATE) mount
 * whose filesystem cannot supply its root vnode (VFS_ROOT fails after
 * VFS_MOUNT succeeded).
 * Property: a mount whose root cannot be read is not left mounted without
 * a report: the call returns an error and the mount is not published
 * (covered vnode's v_mountedhere NULL, mountlist empty, the mount freed),
 * unless the undo (VFS_UNMOUNT) itself failed, in which case it is
 * published consistently (v_mountedhere set, on mountlist, not freed).
 * In every case the return value matches the state, the busy counts of
 * the new mount and of the covered mount are back to 0, the root vnode is
 * released and unlocked, the covered vnode is unlocked and keeps one
 * reference only when the mount is published, and the "mount: lost mount"
 * panic of checkdirs is not reached.
 * Model: a covered directory (one VOP_UNLOCK-able vnode, v_usecount 1 plus
 * 0 or 1 other users, locked on entry), a parent mount, a filesystem type
 * with a vfsops model: VFS_MOUNT may fail, VFS_ROOT fails always or never
 * (chosen up front, the root is readable or not), VFS_UNMOUNT may fail;
 * mount_abort's rw_enter may fail (EBUSY); namei, copyin(str), suser,
 * vfs_byname, vfs_mount_alloc/free, vfs_busy/unbusy, vnode reference
 * functions, vinvalbuf are models; allprocess is empty, mountlist starts
 * empty; VFS_START, VFS_STATFS succeed; flags: MNT_RDONLY or not.
 * Not covered: MNT_UPDATE, the real rwlock and revoke races (rw_enter is
 * a nondeterministic model), processes whose cwd/root is the covered
 * vnode or "/" (checkdirs' loop body and the rootvnode switch: allprocess
 * is empty, rootvnode NULL, only the usecount test and the call), real filesystem unmount code (its tolerance of a
 * mount that was never in mountlist is not checked), vfs_allocate_syncvnode.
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

struct mntlist mountlist = TAILQ_HEAD_INITIALIZER(mountlist);
struct processlist allprocess = LIST_HEAD_INITIALIZER(allprocess);
struct vnode *rootvnode;	/* NULL: the covered vnode is not "/" */

struct v {
	struct vnode vn;
	int locked;
};
static struct v g_cov, g_root;
static struct mount g_pmnt;	/* mount the covered vnode lives on */
static struct mount *g_mp;	/* the new mount */
static struct vfsconf g_vfc;
static struct vfsops g_vops;
static int g_root_ok, g_mounted, g_umount_called, g_umount_failed;
static int g_busy_mp, g_busy_parent, g_freed, g_nfree;

static struct v *
vof(struct vnode *vp)
{
	if (vp == &g_cov.vn)
		return (&g_cov);
	__CPROVER_assert(vp == &g_root.vn, "a known vnode");
	return (&g_root);
}

int
suser(struct proc *p)
{
	return (0);
}

int
copyinstr(const void *from, void *to, size_t len, size_t *done)
{
	((char *)to)[0] = '/';
	((char *)to)[1] = '\0';
	return (0);
}

int
copyin(const void *from, void *to, size_t len)
{
	return (0);
}

int
namei(struct nameidata *ndp)
{
	ndp->ni_vp = &g_cov.vn;
	return (0);
}

int
vinvalbuf(struct vnode *vp, int flags, struct ucred *cred, struct proc *p,
    int slpflag, uint64_t slptimeo)
{
	return (0);
}

struct vfsconf *
vfs_byname(const char *name)
{
	return (&g_vfc);
}

struct mount *
vfs_mount_alloc(struct vnode *vp, struct vfsconf *vfsp)
{
	g_mp = CBMC_NEW(struct mount);
	g_mp->mnt_vnodecovered = vp;
	g_mp->mnt_vfc = vfsp;
	g_mp->mnt_op = vfsp->vfc_vfsops;
	g_busy_mp = 1;		/* returned busy */
	return (g_mp);
}

void
vfs_mount_free(struct mount *mp)
{
	__CPROVER_assert(mp == g_mp && g_nfree == 0, "mount freed once");
	g_nfree++;
	g_freed = 1;
	free(mp, M_MOUNT, sizeof(*mp));
}

int
vfs_busy(struct mount *mp, int flags)
{
	if (mp == &g_pmnt) {
		if (nondet_bool())
			return (EBUSY);
		g_busy_parent++;
	} else
		g_busy_mp++;
	return (0);
}

void
vfs_unbusy(struct mount *mp)
{
	if (mp == &g_pmnt) {
		__CPROVER_assert(g_busy_parent > 0, "unbusy of the parent mount");
		g_busy_parent--;
	} else {
		__CPROVER_assert(g_busy_mp > 0, "unbusy of the new mount");
		g_busy_mp--;
	}
}

void
vref(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vref of a vnode that has no reference");
	vp->v_usecount++;
}

int
vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount > 0, "vrele of a vnode that has no reference");
	vp->v_usecount--;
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
	VOP_UNLOCK(vp);
	vrele(vp);
}

int
rw_enter(struct rwlock *rwl, int flags)
{
	if (flags & RW_DOWNGRADE)
		return (0);
	return (nondet_bool() ? EBUSY : 0);
}

static int
model_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	int error = nondet_bool() ? EIO : 0;

	g_mounted = error == 0;
	return (error);
}

static int
model_root(struct mount *mp, struct vnode **vpp)
{
	if (!g_root_ok)
		return (EIO);
	g_root.vn.v_usecount++;
	g_root.locked = 1;
	*vpp = &g_root.vn;
	return (0);
}

static int
model_unmount(struct mount *mp, int flags, struct proc *p)
{
	int error = nondet_bool() ? EBUSY : 0;

	__CPROVER_assert(g_mounted, "unmount of a mounted filesystem");
	g_umount_called = 1;
	g_umount_failed = error != 0;
	return (error);
}

static int
model_ok1(struct mount *mp, int a, struct proc *p)
{
	return (0);
}

static int
model_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	return (0);
}

static int
model_sync(struct mount *mp, int waitfor, int stall, struct ucred *cred,
    struct proc *p)
{
	return (0);
}

int
main(void)
{
	static struct proc p;
	static struct ucred cred;
	static struct sys_mount_args args;
	register_t retval;
	int error, extra, published;

	p.p_ucred = &cred;
	g_vops.vfs_mount = model_mount;
	g_vops.vfs_start = model_ok1;
	g_vops.vfs_unmount = model_unmount;
	g_vops.vfs_root = model_root;
	g_vops.vfs_statfs = model_statfs;
	g_vops.vfs_sync = model_sync;
	g_vfc.vfc_vfsops = &g_vops;
	g_vfc.vfc_datasize = 8;
	g_root_ok = nondet_bool();
	extra = nondet_bool();
	g_cov.vn.v_type = VDIR;
	g_cov.vn.v_mount = &g_pmnt;
	g_cov.vn.v_usecount = 1 + extra;
	g_cov.locked = 1;
	g_root.vn.v_type = VDIR;
	g_root.vn.v_flag = VROOT;
	SCARG(&args, type) = NULL;
	SCARG(&args, path) = NULL;
	SCARG(&args, flags) = nondet_bool() ? MNT_RDONLY : 0;
	SCARG(&args, data) = NULL;

	error = sys_mount(&p, &args, &retval);

	published = g_cov.vn.v_mountedhere != NULL;
	if (error == 0) {
		__CPROVER_assert(published && !TAILQ_EMPTY(&mountlist) && !g_freed,
		    "success: the mount is published and kept");
	} else {
		__CPROVER_assert(!published && TAILQ_EMPTY(&mountlist) && g_freed,
		    "failure: the mount is not published and is freed");
	}
	if (!g_root_ok && g_mounted)
		__CPROVER_assert(error != 0 || g_umount_failed,
		    "a mount whose root cannot be read is undone or reported");
	__CPROVER_assert(g_busy_mp == 0 && g_busy_parent == 0,
	    "busy counts released");
	__CPROVER_assert(g_root.vn.v_usecount == 0 && !g_root.locked,
	    "root vnode released");
	__CPROVER_assert(!g_cov.locked && g_cov.vn.v_usecount ==
	    extra + published,
	    "covered vnode unlocked, one reference kept only if published");
	return (0);
}
