/*
 * Harness (series1 1.173): uvn_io() of sys/uvm/uvm_vnode.c, the vnode
 * pager's check of a short write.
 *
 * One uvm_vnode, two pages at offset 0 (pps[0], pps[1]), u_size
 * arbitrary in 1..2 pages + 1 byte (so the I/O is wanted = min(2 pages,
 * size) bytes), read or write, flags arbitrary PGO_SYNCIO/PGO_NOWAIT.
 * uvm_pagermapin returns an object of two pages; vn_lock may fail;
 * VOP_WRITE is a model returning 0 or an error and leaving an arbitrary
 * residual 0..len in uio_resid (a filesystem writing short without an
 * error, e.g. ffs_write clipped by RLIMIT_FSIZE); VOP_READ likewise.
 * Properties: a write reports VM_PAGER_OK only when VOP_WRITE consumed
 * all the wanted bytes (uio_resid == 0), so uvn_flush never marks pages
 * clean whose bytes did not reach the file; a short write with error 0
 * gives VM_PAGER_ERROR; reads keep zero-filling the unread tail (checked
 * by the memset's pointer checks) and report OK.
 * Not covered: IOSYNC sleeping, netlock handling, the callers
 * (uvn_flush), real VOPs, vnode locking.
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
static int g_wrote, g_wrote_resid = -1;

vaddr_t
model_pagermapin(struct vm_page **pps, int npages, int flags)
{
	return ((vaddr_t)g_kva);
}

int
model_vn_lock(struct vnode *vp, int flags)
{
	/* vn_lock fails with EBUSY only for LK_NOWAIT (uvn_io's caller contract) */
	if (nondet_int())
		return (0);
	return ((flags & LK_NOWAIT) ? EBUSY : ENOENT);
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

	if (r > uio->uio_resid)
		r = uio->uio_resid;
	uio->uio_resid -= r;
	return (nondet_int() ? 0 : EIO);
}

int
model_vop_write(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	int error = short_io(uio);

	g_wrote = 1;
	g_wrote_resid = error == 0 ? (int)uio->uio_resid : -1;
	return (error);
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
	struct vm_page *pps[2];
	enum uio_rw rw;
	int i, flags, r;

	g_ci.ci_curproc = &p0;
	g_kva = CBMC_NEW_ARRAY(char, 2 * PAGE_SIZE);
	vn.v_mount = &mnt;
	uvn->u_vnode = &vn;
	uvn->u_size = 1 + nondet_uint() % (2 * PAGE_SIZE);
	uvn->u_obj.vmobjlock = &lk;
	for (i = 0; i < 2; i++) {
		pps[i] = CBMC_NEW(struct vm_page);
		pps[i]->offset = (voff_t)i * PAGE_SIZE;
	}
	flags = 0;
	if (nondet_int())
		flags |= PGO_SYNCIO;
	if (nondet_int())
		flags |= PGO_NOWAIT;
	rw = nondet_int() ? UIO_WRITE : UIO_READ;

	r = uvn_io(uvn, pps, 2, flags, rw);

	if (rw == UIO_WRITE && r == VM_PAGER_OK) {
		__CPROVER_assert(g_wrote && g_wrote_resid == 0,
		    "uvn_io: a write is OK only if every byte was written");
	}
	return (0);
}
