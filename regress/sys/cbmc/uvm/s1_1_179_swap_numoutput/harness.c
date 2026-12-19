/*
 * Harness (series1 1.179): uvm_swap_io() of sys/uvm/uvm_swap.c, the
 * output count (v_numoutput) of the swap vnodes for a pageout.
 *
 * Swap device is a block device (VBLK).  buf_replacevnode is a model of
 * the real function (vfs_subr.c): when the buf is not a read and not
 * done it counts one output on the new vnode and vwakeup()s (drops one
 * output of) the old vnode, then moves bp->b_vp.  VOP_STRATEGY is a
 * model: on swapdev_vp (/dev/drum) it runs the real swstrategy() (which
 * moves the buf to the device vnode with buf_replacevnode); on the
 * device vnode it just records the I/O.  biowait is a model of biodone
 * for a sync I/O: a finished write drops one output of the vnode the buf
 * is on (vwakeup in biodone) and sets B_DONE, B_ERROR arbitrary.  An
 * async write is left in flight (uvm_aio_biodone drops its one output
 * later).  uvm_swap_getsdp returns the one swapdev (drum offset 0),
 * pool_get returns a buf or fails (VM_PAGER_AGAIN), uvm_pagermapin
 * returns a kva or 0.
 * Properties: after uvm_swap_io of npages 1..2 pages to a swap slot,
 * read or write, sync or async: the output counts are balanced
 * (swapdev_vp 0 and the device vnode 0 after a sync write or a read; one
 * output in flight on the device vnode and 0 on swapdev_vp after an
 * async write), so each pageout is counted exactly once.
 * Not covered: swap files (VREG: sw_reg_get / sw_reg_queue / worker),
 * UVM_SWAP_ENCRYPT, the real biodone/vwakeup (wakeups of waiters), the
 * pagedaemon-vs-other-process split (curproc is not the pagedaemon), real
 * VOP_STRATEGY of the device.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/atomic.h>
#include <uvm/uvm.h>
#include "cbmc_harness.h"

/* curproc is curcpu()->ci_curproc; cpu_info_primary is not compiled */
static struct cpu_info g_ci;
#undef curcpu
#define curcpu() (&g_ci)

#undef atomic_setbits_int
#undef atomic_clearbits_int
#define atomic_setbits_int(p, b)	((void)(*(p) |= (b)))
#define atomic_clearbits_int(p, b)	((void)(*(p) &= ~(b)))

#include "uvm_swap.c"

struct uvm uvm;
struct uvmexp uvmexp;
struct vnode *swapdev_vp;
struct proc proc0;

static struct swapdev *g_sdp;
static struct buf *g_buf;
static int g_started;

struct swapdev *
model_getsdp(int slot)
{
	return (g_sdp);
}

vaddr_t
model_pagermapin(struct vm_page **pps, int npages, int flags)
{
	return (nondet_int() ? 0x1000 : 0);
}

void *
model_pool_get(struct pool *pp, int flags)
{
	return (nondet_int() ? g_buf : NULL);
}

void
model_replacevnode(struct buf *bp, struct vnode *newvp)
{
	struct vnode *oldvp = bp->b_vp;

	if ((bp->b_flags & (B_READ | B_DONE)) == 0) {
		newvp->v_numoutput++;
		if (oldvp != NULL) {
			__CPROVER_assert(oldvp->v_numoutput != 0,
			    "vwakeup: no negative numoutput");
			oldvp->v_numoutput--;
		}
	}
	bp->b_vp = newvp;
}

int
model_vop_strategy(struct vnode *vp, struct buf *bp)
{
	g_started++;
	if (vp == swapdev_vp)
		swstrategy(bp);
	return (0);
}

int
model_biowait(struct buf *bp)
{
	if ((bp->b_flags & B_READ) == 0 && (bp->b_flags & B_DONE) == 0) {
		__CPROVER_assert(bp->b_vp->v_numoutput != 0,
		    "biodone: no negative numoutput");
		bp->b_vp->v_numoutput--;
	}
	bp->b_flags |= B_DONE;
	if (nondet_int())
		bp->b_flags |= B_ERROR;
	return (0);
}

int
model_kernel_lock_held(void)
{
	return (1);
}

int
main(void)
{
	static struct proc p0;
	static struct vnode drum, dev;
	struct vm_page *pps[2];
	int npages = 1 + nondet_uint() % 2, flags = 0, slot, r, i;

	g_ci.ci_curproc = &p0;
	drum.v_type = VBLK;
	dev.v_type = VBLK;
	swapdev_vp = &drum;
	g_sdp = CBMC_NEW(struct swapdev);
	g_sdp->swd_vp = &dev;
	g_buf = CBMC_NEW(struct buf);
	for (i = 0; i < npages; i++)
		pps[i] = CBMC_NEW(struct vm_page);
	slot = nondet_uint() % 16;
	if (nondet_int())
		flags |= B_READ;
	if (nondet_int())
		flags |= B_ASYNC;

	r = uvm_swap_io(pps, slot, npages, flags);

	__CPROVER_assert(drum.v_numoutput == 0,
	    "uvm_swap_io: no output left counted on the swap drum vnode");
	if (r == VM_PAGER_PEND) {
		__CPROVER_assert(dev.v_numoutput == ((flags & B_READ) ? 0 : 1),
		    "uvm_swap_io: async pageout counted once");
	} else {
		__CPROVER_assert(dev.v_numoutput == 0,
		    "uvm_swap_io: sync I/O leaves no output counted");
	}
	return (0);
}
