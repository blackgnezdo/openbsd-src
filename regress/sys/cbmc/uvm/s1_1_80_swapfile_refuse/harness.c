/*
 * Harness (series1 1.80): uvm_swap_io() of sys/uvm/uvm_swap.c, a pageout
 * to a swap FILE (VREG) whose transfers are all in use.
 *
 * "Refuse excess pageout before mapping or encrypting the pages": the
 * pagedaemon (or an async writer) must not sleep or queue without bound
 * on a swap file; when swd_maxactive transfers are already outstanding
 * (swd_active == swd_maxactive, nothing free) the pageout is refused with
 * VM_PAGER_AGAIN, without mapping or touching the pages and without
 * starting any I/O.  A write that is async, or issued by the pagedaemon,
 * never waits (pflag PR_NOWAIT).
 * The sdp is zeroed except for the fields below, so its free list is
 * empty (this is written without the free-list fields, so that the same
 * harness also compiles against the pre-patch file, which has none).
 * Models: uvm_swap_getsdp returns the one swap file; pool_get (the
 * pre-patch buf source) succeeds; uvm_pagermapin returns a kva and
 * counts calls; VOP_STRATEGY counts calls and does nothing.
 * Properties: the call returns VM_PAGER_AGAIN, uvm_pagermapin was not
 * called, no I/O was started, swd_active did not exceed swd_maxactive.
 * Not covered: pageouts when a transfer is free (reservation, worker,
 * sw_reg_start, completions), the sleeping path of a sync pagein
 * (sw_reg_get with wait), swap_off draining, UVM_SWAP_ENCRYPT, block
 * devices (see s1_1_179_swap_numoutput), swd_waiters.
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
static int g_mapped, g_started;

struct swapdev *
model_getsdp(int slot)
{
	return (g_sdp);
}

vaddr_t
model_pagermapin(struct vm_page **pps, int npages, int flags)
{
	g_mapped++;
	return (0x1000);
}

void *
model_pool_get(struct pool *pp, int flags)
{
	return (g_buf);
}

int
model_vop_strategy(struct vnode *vp, struct buf *bp)
{
	g_started++;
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
	static struct vnode drum, file;
	struct vm_page *pps[2];
	int npages = 1 + nondet_uint() % 2, flags = 0, slot, r, i, async;

	g_ci.ci_curproc = &p0;
	drum.v_type = VBLK;
	file.v_type = VREG;
	swapdev_vp = &drum;
	g_sdp = CBMC_NEW(struct swapdev);
	g_sdp->swd_vp = &file;
	g_sdp->swd_bsize = 512;
	g_sdp->swd_maxactive = nondet_int() ? 2 : 8;	/* NFS or other file */
	g_sdp->swd_active = g_sdp->swd_maxactive;	/* all transfers in use */
	g_buf = CBMC_NEW(struct buf);
	for (i = 0; i < npages; i++)
		pps[i] = CBMC_NEW(struct vm_page);
	slot = nondet_uint() % 16;
	async = nondet_int();
	if (async)
		flags |= B_ASYNC;
	else
		uvm.pagedaemon_proc = &p0;	/* the pagedaemon never waits */

	r = uvm_swap_io(pps, slot, npages, flags);

	__CPROVER_assert(r == VM_PAGER_AGAIN,
	    "uvm_swap_io: pageout to a swap file with no free transfer is refused");
	__CPROVER_assert(g_mapped == 0,
	    "uvm_swap_io: refused pageout maps no pages");
	__CPROVER_assert(g_started == 0,
	    "uvm_swap_io: refused pageout starts no I/O");
	__CPROVER_assert(g_sdp->swd_active <= g_sdp->swd_maxactive,
	    "uvm_swap_io: outstanding transfers stay within the file's limit");
	return (0);
}
