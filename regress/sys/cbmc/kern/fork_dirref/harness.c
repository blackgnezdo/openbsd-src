/*
 * kern/fork_dirref: a child that fork copies the parent's current or root
 * directory into is not missed by checkdirs() of a concurrent mount.
 *
 * Commit: "fork: take directory references after sleeping allocations.
 * checkdirs() can miss a child that has copied its directory references
 * but has yet to appear in allprocess."
 *
 * Actors:
 *  - F, fork: the real process_new() (kern_fork.c), with the real
 *    fdcopy()/fdinit()/fdshare() (kern_descrip.c) below it, run by the
 *    parent P.  It ends with the child C on allprocess.
 *  - M, mount(2) of a filesystem over the directory vnode OLD: the real
 *    checkdirs(OLD, NEW) of vfs_syscalls.c, NEW being the root vnode of
 *    the new filesystem with the reference VFS_ROOT() gave
 *    dosysmount() (released by checkdirs' last vrele).
 *
 * Interleaving: sys_fork, sys_vfork, sys___tfork and sys_mount are
 * locked syscalls (kern/syscalls.master: STD without NOLOCK), and neither
 * process_new() nor dosysmount()/checkdirs() releases the kernel lock
 * itself, so F and M switch only where one of them sleeps.  checkdirs()
 * does not sleep between the start of its allprocess walk and the end of
 * it (mtx_enter of fd_dirmtx spins; vref does not sleep), so every
 * schedule of F and M is F's code with the walk put whole at one of F's
 * sleep points, or before F, or after it.  The sleep points of F modelled
 * here are every call on its path that can sleep:
 *	pool_get(PR_WAITOK)		process_pool, fdesc_pool (fdinit)
 *	mallocarray(M_WAITOK)		fd_ofiles of a parent with
 *					fd_lastfile >= NDFILE
 *	rw_enter_write			fdplock(fdp)
 *	sigactsinit, uvmspace_fork, uvmspace_share
 * Each is a model (replace file) that may run M there, once.  Functions
 * process_new() calls before its first sigactsinit()/fdcopy() call and
 * that have no body here (lim_fork, unveil_copy, allocpid,
 * process_initialize) may sleep too; they come before the fdcopy/fdshare
 * call in both orders, so a walk there is the same as a walk at the
 * pool_get of process_pool.
 *
 * State built (each choice nondeterministic):
 *  - vnodes OLD (covered directory), NEW (root of the new mount) and X
 *    (some other directory, also rootvnode);
 *  - P's fd_cdir in {OLD, X}, fd_rdir in {NULL, OLD, X}; a bystander
 *    process B on allprocess with its own filedesc, same choices;
 *  - P's fd_lastfile 0 or NDFILE (so fdcopy's mallocarray of fd_ofiles
 *    runs or not); no open files (fd_ofiles all NULL);
 *  - FORK_SHAREFILES set or clear; FORK_SHAREVM set or clear.
 *  - v_usecount of each vnode: one per fd_cdir/fd_rdir of a distinct
 *    filedesc that names it, plus the holder outside the processes:
 *    OLD 1 (the mount's reference on the covered vnode), NEW 1 (the
 *    VFS_ROOT reference handed to checkdirs), X 1 (rootvnode).
 *
 * Properties:
 *  P1 "stale directory": after F and M have both finished, no process on
 *     allprocess has OLD as fd_cdir or fd_rdir.  (A process left there
 *     keeps working in the covered directory under the mount.)
 *  P2 "refcount": after both, each vnode's v_usecount equals its holder
 *     outside the processes (OLD 1, NEW 0, X 1) plus the number of
 *     fd_cdir/fd_rdir fields of distinct filedescs on allprocess that
 *     name it: no reference leaked or lost.
 *  P3 "vref used where vget required" / "vrele below zero": no vref of a
 *     vnode with no reference (vfs_subr.c vref() panics there), no vrele
 *     of one.
 *  plus "child on allprocess".
 *
 * Not covered: chdir(2), fchdir(2), chroot(2) by other threads of P
 * (NOLOCK syscalls, serialised with fdcopy and checkdirs only by
 * fd_dirmtx); they cannot install OLD by a path lookup once the mount
 * covers it, and fchdir to an open descriptor of OLD is a legitimate way
 * to be there.  The race of a chdir whose namei() returned OLD before
 * the mount covered it is a different window (not fork's) and is not
 * modelled.  Open files (FREF), kqueue, more than one mount, one fork.
 */
#include "vfs_syscalls.c"
#include "kern_descrip.c"
#include "kern_fork.c"
#include <sys/pool.h>
#include <sys/malloc.h>
#include <sys/rwlock.h>
#include <sys/signalvar.h>
#include <uvm/uvm_extern.h>
#include "cbmc_harness.h"

/* Defined in files this target does not compile. */
struct processlist allprocess;
struct pool process_pool;
struct vnode *rootvnode;

static struct vnode *OLD, *NEW, *X;
static int mount_pending = 1;		/* checkdirs has not run yet */

static void
mount_walk(void)
{
	mount_pending = 0;
	checkdirs(OLD, NEW);
}

/* A sleep of F: M may run its walk here, once. */
static void
sleep_point(void)
{
	if (mount_pending && nondet_bool())
		mount_walk();
}

void *
h_pool_get(struct pool *pp, int flags)
{
	if (flags & PR_WAITOK)
		sleep_point();
	__CPROVER_assert((flags & PR_WAITOK) != 0,
	    "pool_get on the fork path is PR_WAITOK");
	if (pp == &process_pool)
		return CBMC_NEW(struct process);
	__CPROVER_assert(pp == &fdesc_pool, "pool_get of a known pool");
	return CBMC_NEW(struct filedesc0);
}

void *
h_mallocarray(size_t n, size_t size, int type, int flags)
{
	(void)type;
	if (flags & M_WAITOK)
		sleep_point();
	__CPROVER_assert((flags & M_WAITOK) != 0,
	    "mallocarray on the fork path is M_WAITOK");
	return CBMC_NEW_ARRAY(char, n * size);
}

void
h_rw_enter_write(struct rwlock *rwl)
{
	(void)rwl;
	sleep_point();
}

struct sigacts *
h_sigactsinit(struct process *pr)
{
	(void)pr;
	sleep_point();
	return CBMC_NEW(struct sigacts);
}

struct vmspace *
h_uvmspace_fork(struct process *pr)
{
	(void)pr;
	sleep_point();
	return CBMC_NEW(struct vmspace);
}

struct vmspace *
h_uvmspace_share(struct process *pr)
{
	(void)pr;
	sleep_point();
	return CBMC_NEW(struct vmspace);
}

/* vfs_subr.c vref()/vrele() on the use count alone. */
void
h_vref(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount != 0, "vref used where vget required");
	vp->v_usecount++;
}

int
h_vrele(struct vnode *vp)
{
	__CPROVER_assert(vp->v_usecount != 0, "vrele below zero");
	vp->v_usecount--;
	return 0;
}

static struct vnode *
pick_dir(int allow_null)
{
	switch (nondet_uint() % 3) {
	case 0:
		return OLD;
	case 1:
		return X;
	default:
		return allow_null ? NULL : OLD;
	}
}

static struct filedesc0 *
make_fd(void)
{
	struct filedesc0 *f0 = CBMC_NEW(struct filedesc0);
	struct filedesc *fdp = &f0->fd_fd;

	fdp->fd_refcnt = 1;
	fdp->fd_ofiles = f0->fd_dfiles;
	fdp->fd_ofileflags = f0->fd_dfileflags;
	fdp->fd_nfiles = NDFILE;
	fdp->fd_himap = f0->fd_dhimap;
	fdp->fd_lomap = f0->fd_dlomap;
	fdp->fd_cdir = pick_dir(0);
	fdp->fd_rdir = pick_dir(1);
	if (fdp->fd_cdir)
		fdp->fd_cdir->v_usecount++;
	if (fdp->fd_rdir)
		fdp->fd_rdir->v_usecount++;
	return f0;
}

/* References to vp from the distinct filedescs on allprocess. */
static unsigned int
refs_from_procs(struct vnode *vp, struct filedesc *f1, struct filedesc *f2,
    struct filedesc *f3)
{
	unsigned int n = 0;

	n += (f1->fd_cdir == vp) + (f1->fd_rdir == vp);
	n += (f2->fd_cdir == vp) + (f2->fd_rdir == vp);
	if (f3 != f1 && f3 != f2)
		n += (f3->fd_cdir == vp) + (f3->fd_rdir == vp);
	return n;
}

int
main(void)
{
	struct process *parent, *bystander, *child, *pr;
	struct proc *p;
	struct filedesc *pfd, *bfd, *cfd;
	/* a parent with descriptors beyond NDFILE has a table of NDEXTENT */
	static struct file *bigfiles[NDEXTENT];
	static char bigflags[NDEXTENT];
	int flags, on_list = 0;

	OLD = CBMC_NEW(struct vnode);
	NEW = CBMC_NEW(struct vnode);
	X = CBMC_NEW(struct vnode);
	OLD->v_type = NEW->v_type = X->v_type = VDIR;
	OLD->v_usecount = 1;		/* the mount's reference */
	NEW->v_usecount = 1;		/* VFS_ROOT's reference */
	X->v_usecount = 1;		/* rootvnode */
	rootvnode = X;

	parent = CBMC_NEW(struct process);
	parent->ps_pgrp = CBMC_NEW(struct pgrp);
	parent->ps_pgrp->pg_session = CBMC_NEW(struct session);
	pfd = &make_fd()->fd_fd;
	if (nondet_bool()) {
		pfd->fd_ofiles = bigfiles;
		pfd->fd_ofileflags = bigflags;
		pfd->fd_nfiles = NDEXTENT;
		pfd->fd_lastfile = NDFILE;
	}
	parent->ps_fd = pfd;

	bystander = CBMC_NEW(struct process);
	bfd = &make_fd()->fd_fd;
	bystander->ps_fd = bfd;

	LIST_INIT(&allprocess);
	LIST_INSERT_HEAD(&allprocess, bystander, ps_list);
	LIST_INSERT_HEAD(&allprocess, parent, ps_list);

	flags = FORK_FORK;
	if (nondet_bool())
		flags |= FORK_SHAREFILES;
	if (nondet_bool())
		flags |= FORK_SHAREVM;

	p = CBMC_NEW(struct proc);
	p->p_ucred = CBMC_NEW(struct ucred);
	/* the parent's reference and thread_new()'s crhold(); crhold has no body */
	p->p_ucred->cr_refcnt.r_refs = 2;

	/* M before F, at one of F's sleeps, or after F */
	if (nondet_bool())
		mount_walk();
	child = process_new(p, parent, flags);
	if (mount_pending)
		mount_walk();

	LIST_FOREACH(pr, &allprocess, ps_list)
		if (pr == child)
			on_list = 1;
	__CPROVER_assert(on_list, "child on allprocess");

	cfd = child->ps_fd;
	__CPROVER_assert(cfd->fd_cdir != OLD && cfd->fd_rdir != OLD,
	    "stale directory: child keeps the covered vnode");
	__CPROVER_assert(pfd->fd_cdir != OLD && pfd->fd_rdir != OLD &&
	    bfd->fd_cdir != OLD && bfd->fd_rdir != OLD,
	    "stale directory: parent or bystander keeps the covered vnode");

	__CPROVER_assert(OLD->v_usecount ==
	    1 + refs_from_procs(OLD, pfd, bfd, cfd), "refcount: OLD");
	__CPROVER_assert(NEW->v_usecount ==
	    refs_from_procs(NEW, pfd, bfd, cfd), "refcount: NEW");
	__CPROVER_assert(X->v_usecount ==
	    1 + refs_from_procs(X, pfd, bfd, cfd), "refcount: X");
	return 0;
}
