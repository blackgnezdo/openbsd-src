/*
 * Harness: vn_lock() of sys/kern/vfs_vnops.c (patches 1.98 and 1.99).
 *
 * One vnode, arbitrary initial v_lflag VXLOCK and v_lockcount 0..1 (other
 * lockers), flags = LK_EXCLUSIVE with LK_RETRY and LK_NOWAIT arbitrary.
 * Models of what other threads may do at the points where vn_lock lets go
 * of vnode_mtx:
 *  - VOP_LOCK: vclean may start (VXLOCK set) while the lock is acquired,
 *    and the lock attempt may fail.  It succeeds from the third call on
 *    (a retry loop with LK_RETRY must end for the bounded check; a real
 *    caller retries until the filesystem lock is granted).
 *  - msleep_nsec: vclean finishes, VXLOCK is cleared.
 *  - VOP_UNLOCK: vclean waits for v_lockcount == 0 and then drains the
 *    lock and frees the inode (vfs_subr.c vclean); so v_lockcount must be
 *    above 0 while a filesystem operation on the vnode is in progress.
 * Properties (all asserted in the models or after the call):
 *  1.98  vn_lock with LK_NOWAIT never sleeps (msleep_nsec not called),
 *        returns EBUSY when VXLOCK is set at entry, and does not call
 *        VOP_LOCK a second time.
 *  1.99  VOP_UNLOCK is called with v_lockcount > 0 (vclean cannot have
 *        freed the vnode's private data yet); v_lockcount is back to its
 *        initial value on return.
 * Not covered: real concurrency (vclean interleavings other than at the
 * three calls), wakeup_one/VXWANT handshakes, the filesystem lock itself.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/errno.h>
#include "cbmc_harness.h"

struct mutex vnode_mtx = MUTEX_INITIALIZER(IPL_BIO);

static int	g_nowait, g_nlock, g_vclean_started;

int
VOP_LOCK(struct vnode *vp, int flags)
{
	int error;

	g_nlock++;
	__CPROVER_assert(!g_nowait || g_nlock <= 1,
	    "vn_lock: LK_NOWAIT does not retry a failed VOP_LOCK");
	/* vclean may start while the lock is being acquired */
	if (!g_vclean_started && nondet_int()) {
		g_vclean_started = 1;
		vp->v_lflag |= VXLOCK;
	}
	if (g_nlock >= 3)
		return (0);
	error = nondet_int() ? 0 : EAGAIN;
	return (error);
}

int
VOP_UNLOCK(struct vnode *vp)
{
	__CPROVER_assert(vp->v_lockcount > 0,
	    "vn_lock: VOP_UNLOCK with v_lockcount held (vclean not past drain)");
	return (0);
}

int
msleep_nsec(const volatile void *ident, struct mutex *mtx, int prio,
    const char *wmesg, uint64_t nsecs)
{
	__CPROVER_assert(!g_nowait, "vn_lock: LK_NOWAIT does not sleep");
	/* vclean has finished */
	((struct vnode *)ident)->v_lflag &= ~(VXLOCK | VXWANT);
	return (0);
}

int
main(void)
{
	static struct vnode vn;
	int flags, error, lc0, x0;

	flags = LK_EXCLUSIVE;
	if (nondet_int())
		flags |= LK_RETRY;
	if (nondet_int())
		flags |= LK_NOWAIT;
	g_nowait = (flags & LK_NOWAIT) != 0;
	lc0 = nondet_int() ? 1 : 0;
	vn.v_lockcount = lc0;
	x0 = nondet_int() != 0;
	if (x0)
		vn.v_lflag |= VXLOCK;
	else
		vn.v_lflag &= ~VXLOCK;

	error = vn_lock(&vn, flags);

	__CPROVER_assert(!(g_nowait && x0) || error == EBUSY,
	    "vn_lock: LK_NOWAIT on a VXLOCK vnode returns EBUSY");
	__CPROVER_assert(vn.v_lockcount == lc0,
	    "vn_lock: v_lockcount balanced on return");
	return (0);
}
