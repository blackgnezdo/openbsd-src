/*
 * Harness (series1 1.175): uvn_io() of sys/uvm/uvm_vnode.c, the vnode
 * lock around VOP_READ/VOP_WRITE.
 *
 * UVM_VNODE_VNISLOCKED is set by uvn_terminate for the terminating
 * thread, which is the only thread that may rely on it: a page-in that
 * runs concurrently (PGO_NOWAIT, uvn_get's read of a missing page) must
 * take the vnode lock itself.  g_locked says whether the calling thread
 * holds the vnode lock.  Caller contract (assumed through the initial
 * value): a call without PGO_NOWAIT with VNISLOCKED set is the
 * terminator's own flush, which does hold the lock (uvn_terminate sets
 * VNISLOCKED right after vn_lock); a call with PGO_NOWAIT never does.
 * vn_lock models the lock (arbitrary failure, EBUSY only with
 * LK_NOWAIT), VOP_UNLOCK releases it.  VOP_READ/VOP_WRITE are models
 * that assert the calling thread holds the lock (VOP_ASSERT_LOCKED) and
 * return an arbitrary short result.
 * One uvm_vnode, one page, u_flags arbitrary VNISLOCKED, read or write,
 * flags arbitrary PGO_SYNCIO/PGO_NOWAIT (a write with NOWAIT is
 * included, the property is the same).
 * Properties: VOP_READ/VOP_WRITE only run with the vnode locked by the
 * caller; when the caller took the lock it is released again.
 * Not covered: the terminator thread itself, IOSYNC sleeping, netlock,
 * real VOPs, LK_RECURSEFAIL recursion (vn_lock model fails arbitrarily).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/rwlock.h>
#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <sys/atomic.h>
#include "cbmc_harness.h"

/* curproc is curcpu()->ci_curproc; cpu_info_primary is not compiled */
static struct cpu_info g_ci;
#undef curcpu
#define curcpu() (&g_ci)

#undef atomic_setbits_int
#undef atomic_clearbits_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))

#include "uvm_vnode.c"

struct uvm uvm;
struct uvmexp uvmexp;
int rebooting;

static char *g_kva;
static int g_locked;		/* this thread holds the vnode lock */
static int g_took;		/* this thread took it through vn_lock */
static int g_vops;

vaddr_t
model_pagermapin(struct vm_page **pps, int npages, int flags)
{
	return ((vaddr_t)g_kva);
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	__CPROVER_assert(!g_locked, "uvn_io: vn_lock on a vnode already locked by us");
	if (nondet_int()) {
		g_locked = 1;
		g_took = 1;
		return (0);
	}
	return ((flags & LK_NOWAIT) ? EBUSY : ENOENT);
}

int
model_vop_unlock(struct vnode *vp)
{
	__CPROVER_assert(g_locked, "uvn_io: VOP_UNLOCK of a vnode not locked");
	g_locked = 0;
	g_took = 0;
	return (0);
}

int
model_rw_write_held(const struct rwlock *rwl)
{
	return (1);
}

static int
short_io(struct uio *uio)
{
	size_t r = nondet_ulong();

	__CPROVER_assert(g_locked,
	    "uvn_io: VOP_READ/VOP_WRITE only with the vnode locked by this thread");
	g_vops++;
	if (r > uio->uio_resid)
		r = uio->uio_resid;
	uio->uio_resid -= r;
	return (nondet_int() ? 0 : EIO);
}

int
model_vop_write(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	return (short_io(uio));
}

int
model_vop_read(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	return (short_io(uio));
}

int
main(void)
{
	static struct proc p0;
	static struct vnode vn;
	static struct mount mnt;
	static struct rwlock lk;
	struct uvm_vnode *uvn = CBMC_NEW(struct uvm_vnode);
	struct vm_page *pps[1];
	enum uio_rw rw;
	int flags, r, terminator_flag;

	g_ci.ci_curproc = &p0;
	g_kva = CBMC_NEW_ARRAY(char, PAGE_SIZE);
	vn.v_mount = &mnt;
	uvn->u_vnode = &vn;
	uvn->u_size = 1 + nondet_uint() % PAGE_SIZE;
	uvn->u_obj.vmobjlock = &lk;
	terminator_flag = nondet_int();
	if (terminator_flag)
		uvn->u_flags |= UVM_VNODE_VNISLOCKED;
	pps[0] = CBMC_NEW(struct vm_page);
	pps[0]->offset = 0;
	flags = 0;
	if (nondet_int())
		flags |= PGO_SYNCIO;
	if (nondet_int())
		flags |= PGO_NOWAIT;
	rw = nondet_int() ? UIO_WRITE : UIO_READ;
	/* caller contract: only the terminator's own (non-NOWAIT) call holds it */
	g_locked = terminator_flag && (flags & PGO_NOWAIT) == 0;

	r = uvn_io(uvn, pps, 1, flags, rw);

	__CPROVER_assert(!g_took, "uvn_io: a vnode lock taken here is released");
	return (0);
}
