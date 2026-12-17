/*
 * kern/exit_checkdirs: checkdirs() of a mount does not use the filedesc of
 * a process that exit1() is tearing down.
 *
 * Found by KASAN in the F1 runtime batch (forkmount on a kernel with the
 * old fork order): checkdirs+0x85 -> mtx_enter on a filedesc freed by
 * exit1() (fdescpl pool use-after-free).  exit1() calls fdfree(), which
 * frees the filedesc but clears only p->p_fd, leaving pr->ps_fd; it then
 * releases the kernel lock for uvm_purge() and only afterwards takes the
 * process off allprocess.  checkdirs() walks allprocess under the kernel
 * lock and dereferences pr->ps_fd of every process.
 *
 * Actors (kernel-locked: sys_exit and sys_mount are STD syscalls, so they
 * switch only where one of them sleeps; the checkdirs() walk does not):
 *  - E, the exit of process B from fdfree() to LIST_REMOVE(pr, ps_list)
 *    (kern_exit.c): the real fdfree() (kern_descrip.c), then uvm_purge()
 *    with the kernel lock released (a sleep), then the removal.  B has
 *    PS_EXITING: exit1() sets it before fdfree() (at its start for
 *    EXIT_NORMAL; with threads, the last thread sets it before the main
 *    thread leaves its "thrdeath" wait).
 *  - M, a mount over the directory vnode OLD: the real checkdirs(OLD, NEW).
 *    M runs whole before E, at any sleep of E, or after E.  E sleeps in
 *    vrele() of a last reference (VOP_INACTIVE) and in uvm_purge().
 *
 * State built (each choice nondeterministic): a process P (not exiting)
 * and B on allprocess, each with its own filedesc, fd_cdir in {OLD, X, Y},
 * fd_rdir in {NULL, OLD, X, Y}.  OLD has the mount's reference, NEW the
 * VFS_ROOT() reference checkdirs releases, X a reference of rootvnode, Y
 * only the processes' (so B's vrele of Y can be the last and sleep).
 *
 * Properties:
 *  - pointer checks: no access to the freed filedesc (pool_put is the
 *    common model, CBMC's free);
 *  - "stale directory": P does not keep OLD;
 *  - "refcount": each v_usecount equals its holders (OLD 1, NEW 0, X 1,
 *    Y 0, plus fd_cdir/fd_rdir of the filedescs still alive);
 *  - vref only of a referenced vnode, no vrele below zero.
 *
 * Not covered: open files of B (fdfree's closef loop), knotes, other
 * walkers of allprocess (sysctl_file skips PS_EXITING already), one exit
 * and one mount.
 */
#include "vfs_syscalls.c"
#include "kern_descrip.c"
#include "cbmc_harness.h"

/* Defined in files this target does not compile. */
struct processlist allprocess;
struct vnode *rootvnode;

static struct vnode *OLD, *NEW, *X, *Y;
static struct process *bpr;
static struct proc *bproc;
static int mount_pending = 1, exit_done;

static void
mount_walk(void)
{
	mount_pending = 0;
	checkdirs(OLD, NEW);
}

/* A sleep of E: M may walk here, once. */
static void
sleep_point(void)
{
	if (mount_pending && nondet_bool())
		mount_walk();
}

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
	if (vp->v_usecount == 0)
		sleep_point();		/* VOP_INACTIVE of the last reference */
	return 0;
}

static struct vnode *
pick_dir(int allow_null)
{
	switch (nondet_uint() % 4) {
	case 0:
		return OLD;
	case 1:
		return X;
	case 2:
		return Y;
	default:
		return allow_null ? NULL : OLD;
	}
}

static struct filedesc *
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
	return fdp;
}

static unsigned int
refs(struct vnode *vp, struct filedesc *f1, struct filedesc *f2)
{
	unsigned int n = (f1->fd_cdir == vp) + (f1->fd_rdir == vp);

	if (f2 != NULL)
		n += (f2->fd_cdir == vp) + (f2->fd_rdir == vp);
	return n;
}

int
main(void)
{
	struct process *ppr;
	struct filedesc *pfd, *bfd;

	OLD = CBMC_NEW(struct vnode);
	NEW = CBMC_NEW(struct vnode);
	X = CBMC_NEW(struct vnode);
	Y = CBMC_NEW(struct vnode);
	OLD->v_type = NEW->v_type = X->v_type = Y->v_type = VDIR;
	OLD->v_usecount = 1;		/* the mount's reference */
	NEW->v_usecount = 1;		/* VFS_ROOT's reference */
	X->v_usecount = 1;		/* rootvnode */
	rootvnode = X;
	fdesc_pool.pr_size = sizeof(struct filedesc0);

	ppr = CBMC_NEW(struct process);
	pfd = make_fd();
	ppr->ps_fd = pfd;

	bpr = CBMC_NEW(struct process);
	bfd = make_fd();
	bpr->ps_fd = bfd;
	bpr->ps_flags = PS_EXITING;
	bproc = CBMC_NEW(struct proc);
	bproc->p_p = bpr;
	bproc->p_fd = bfd;

	LIST_INIT(&allprocess);
	LIST_INSERT_HEAD(&allprocess, bpr, ps_list);
	LIST_INSERT_HEAD(&allprocess, ppr, ps_list);

	/* E, with M before it, at one of its sleeps, or after it */
	sleep_point();
	fdfree(bproc);
	sleep_point();			/* uvm_purge() with the kernel lock released */
	LIST_REMOVE(bpr, ps_list);
	exit_done = 1;
	if (mount_pending)
		mount_walk();

	__CPROVER_assert(pfd->fd_cdir != OLD && pfd->fd_rdir != OLD,
	    "stale directory: P keeps the covered vnode");
	__CPROVER_assert(OLD->v_usecount == 1 + refs(OLD, pfd, NULL),
	    "refcount: OLD");
	__CPROVER_assert(NEW->v_usecount == refs(NEW, pfd, NULL),
	    "refcount: NEW");
	__CPROVER_assert(X->v_usecount == 1 + refs(X, pfd, NULL),
	    "refcount: X");
	__CPROVER_assert(Y->v_usecount == refs(Y, pfd, NULL),
	    "refcount: Y");
	return 0;
}
