/*
 * Harness: sys_mount() MNT_UPDATE path in sys/kern/vfs_syscalls.c, consumer
 * half of patch 1.214 (paired with ffs/s1_1_214_keep_rdonly).
 *
 * Properties (bidirectional):
 *  (a) When VFS_MOUNT fails on MNT_UPDATE after setting MNT_KEEPRDONLY
 *      (even on an initially writable mount), sys_mount returns the error,
 *      mp->mnt_flag ends with MNT_RDONLY set and all MNT_OP_FLAGS (including
 *      MNT_KEEPRDONLY) cleared, and any syncer vnode is torn down.
 *  (b) When VFS_MOUNT fails on MNT_UPDATE without setting MNT_KEEPRDONLY,
 *      sys_mount returns the error, mp->mnt_flag restores its original
 *      MNT_RDONLY bit (an initially writable mount stays writable) and
 *      clears all MNT_OP_FLAGS.
 *  (c) When VFS_MOUNT succeeds (error == 0), sys_mount returns 0 with
 *      mp->mnt_flag updated to the requested MNT_RDONLY state, all
 *      MNT_OP_FLAGS cleared, and mnt_syncer matching the final mode.
 *  (d) On all paths (including vfs_busy failures), all MNT_OP_FLAGS are
 *      cleared, mount busy count returns to 0, and the root vnode is
 *      unlocked with its reference count restored.
 *
 * Model:
 *  - Root vnode (VROOT, v_mount == &g_mp, v_usecount == 1 + extra, locked on
 *    entry).  Initial mount flags have arbitrary MNT_RDONLY, MNT_ASYNC,
 *    MNT_NOATIME, and MNT_LOCAL, with no MNT_OP_FLAGS set initially (no
 *    concurrent mount op in progress).  mnt_syncer is non-NULL iff initially
 *    read-write.
 *  - Requested syscall flags always include MNT_UPDATE, plus arbitrary
 *    MNT_RDONLY, MNT_ASYNC, MNT_FORCE, MNT_NOATIME.
 *  - suser, copyinstr, copyin, namei succeed; vfs_busy nondeterministically
 *    returns EBUSY or increments g_busy_mp; vfs_unbusy decrements g_busy_mp.
 *  - model_vfs_mount simulates the filesystem contract: on failure (EIO),
 *    when transitioning to MNT_RDONLY it nondeterministically sets
 *    MNT_KEEPRDONLY or leaves it unset; on success it returns 0.
 *  - vfs_allocate_syncvnode always succeeds and installs &g_syncer; vgone
 *    verifies the syncer pointer.
 *
 * Not covered: non-MNT_UPDATE mount path (covered by
 * vfs/s1_1_14_mount_root_error), MNT_RELOAD, suser/copyinstr/copyin/namei
 * errors, vfs_allocate_syncvnode failing on ro->rw upgrade, real filesystem
 * VFS_MOUNT implementation (proved in paired producer target
 * ffs/s1_1_214_keep_rdonly), dounmount, gettime (no body).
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
struct vnode *rootvnode;

struct v {
	struct vnode vn;
	int locked;
};

static struct v g_vp;
static struct vnode g_syncer;
static struct mount g_mp;
static struct vfsconf g_vfc;
static struct vfsops g_vops;
static int g_busy_mp;
static int g_vfs_mount_called;
static int g_vfs_mount_err;
static int g_keep_rdonly;
static int g_syncer_gone;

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
	ndp->ni_vp = &g_vp.vn;
	return (0);
}

struct vfsconf *
vfs_byname(const char *name)
{
	return (NULL);
}

int
vfs_busy(struct mount *mp, int flags)
{
	__CPROVER_assert(mp == &g_mp, "vfs_busy on known mount");
	if (nondet_bool())
		return (EBUSY);
	g_busy_mp++;
	return (0);
}

void
vfs_unbusy(struct mount *mp)
{
	__CPROVER_assert(mp == &g_mp && g_busy_mp > 0,
	    "vfs_unbusy on busy mount");
	g_busy_mp--;
}

int
vrele(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_vp.vn && vp->v_usecount > 0,
	    "vrele of root vnode with positive usecount");
	vp->v_usecount--;
	return (0);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_vp.vn && g_vp.locked,
	    "VOP_UNLOCK of locked root vnode");
	g_vp.locked = 0;
	return (0);
}

void
vput(struct vnode *vp)
{
	VOP_UNLOCK(vp);
	vrele(vp);
}

int
vfs_allocate_syncvnode(struct mount *mp)
{
	__CPROVER_assert(mp == &g_mp, "vfs_allocate_syncvnode on known mount");
	mp->mnt_syncer = &g_syncer;
	return (0);
}

void
vgone(struct vnode *vp)
{
	__CPROVER_assert(vp == &g_syncer, "vgone on syncer vnode");
	g_syncer_gone = 1;
}

static int
model_vfs_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	g_vfs_mount_called = 1;
	if (nondet_bool()) {
		g_vfs_mount_err = EIO;
		if ((mp->mnt_flag & MNT_RDONLY) && nondet_bool()) {
			g_keep_rdonly = 1;
			SET(mp->mnt_flag, MNT_KEEPRDONLY);
		}
		return (EIO);
	}
	g_vfs_mount_err = 0;
	return (0);
}

int
main(void)
{
	static struct proc p;
	static struct ucred cred;
	static struct sys_mount_args args;
	register_t retval;
	int error, extra;
	int init_flags, req_flags;

	p.p_ucred = &cred;
	g_vops.vfs_mount = model_vfs_mount;
	g_vfc.vfc_vfsops = &g_vops;
	g_vfc.vfc_datasize = 8;

	init_flags = MNT_LOCAL |
	    (nondet_bool() ? MNT_RDONLY : 0) |
	    (nondet_bool() ? MNT_ASYNC : 0) |
	    (nondet_bool() ? MNT_NOATIME : 0);
	g_mp.mnt_flag = init_flags;
	g_mp.mnt_vfc = &g_vfc;
	g_mp.mnt_op = &g_vops;
	g_mp.mnt_syncer = (init_flags & MNT_RDONLY) ? NULL : &g_syncer;

	extra = nondet_bool();
	g_vp.vn.v_type = VDIR;
	g_vp.vn.v_flag = VROOT;
	g_vp.vn.v_mount = &g_mp;
	g_vp.vn.v_usecount = 1 + extra;
	g_vp.locked = 1;

	req_flags = MNT_UPDATE |
	    (nondet_bool() ? MNT_RDONLY : 0) |
	    (nondet_bool() ? MNT_ASYNC : 0) |
	    (nondet_bool() ? MNT_FORCE : 0) |
	    (nondet_bool() ? MNT_NOATIME : 0);
	SCARG(&args, type) = NULL;
	SCARG(&args, path) = NULL;
	SCARG(&args, flags) = req_flags;
	SCARG(&args, data) = NULL;

	error = sys_mount(&p, &args, &retval);

	if (g_vfs_mount_called) {
		if (g_vfs_mount_err != 0) {
			__CPROVER_assert(error == g_vfs_mount_err,
			    "failed VFS_MOUNT returns error");
			if (g_keep_rdonly) {
				__CPROVER_assert(
				    (g_mp.mnt_flag & MNT_RDONLY) != 0,
				    "failed update with MNT_KEEPRDONLY keeps mount MNT_RDONLY");
				__CPROVER_assert(g_mp.mnt_syncer == NULL,
				    "failed update with MNT_KEEPRDONLY clears syncer");
			} else {
				__CPROVER_assert(
				    (g_mp.mnt_flag & MNT_RDONLY) ==
				    (init_flags & MNT_RDONLY),
				    "failed update without MNT_KEEPRDONLY restores original MNT_RDONLY");
				__CPROVER_assert(g_mp.mnt_flag == init_flags,
				    "failed update without MNT_KEEPRDONLY restores saved flags");
			}
		} else {
			__CPROVER_assert(error == 0,
			    "successful VFS_MOUNT returns 0");
			__CPROVER_assert(
			    (g_mp.mnt_flag & MNT_RDONLY) ==
			    (req_flags & MNT_RDONLY),
			    "successful update applies requested MNT_RDONLY");
			__CPROVER_assert(
			    ((req_flags & MNT_RDONLY) != 0) ==
			    (g_mp.mnt_syncer == NULL),
			    "successful update syncer matches MNT_RDONLY");
		}
	} else {
		__CPROVER_assert(error != 0,
		    "vfs_busy failure returns error");
		__CPROVER_assert(g_mp.mnt_flag == init_flags,
		    "vfs_busy failure preserves initial flags");
	}

	__CPROVER_assert((g_mp.mnt_flag & MNT_OP_FLAGS) == 0,
	    "all MNT_OP_FLAGS cleared on return");
	__CPROVER_assert(g_busy_mp == 0,
	    "mount busy count balanced");
	__CPROVER_assert(!g_vp.locked && g_vp.vn.v_usecount == extra,
	    "root vnode unlocked and reference released");
	return (0);
}
