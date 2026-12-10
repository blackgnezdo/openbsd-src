/*
 * P4: a pagein that is busy past VOP_READ, interleaved with ffs_write.
 * Claimed gap of commit b6e22099b: uvn_free_clean skips busy pages; a
 * pagein (uvn_get -> uvn_io) holds its page busy while it reads the file
 * and until the fault has installed it; if the write's uncache runs in
 * that time, the page is skipped, then holds the data read BEFORE the write
 * and stays cached clean after it.
 *
 * (Line numbers of kernel code below are those of the tree's files; the
 * patched uvm_vnode.c has the same text 17 lines further down from uvn_detach on.)
 *
 * Thread R (real code): ffs_write (patched or tree), as in
 * uncache_range_stale: one block, off0 in [0, PAGE_SIZE), n0 bytes, the
 * uvn valid with one reference (the faulting mapping's), no page resident.
 * R holds the vnode lock for the whole write (vn_write, vfs_vnops.c:410):
 * the harness takes it before ffs_write (after an interleaving point,
 * where the pagein may already have run) and drops it after.
 *
 * Environment thread F (t 0, copies of kernel statements, one step per
 * lock section or vnode-lock section; checked by reading):
 *   pc 0 [object lock]  uvm_fault_lower_io's pgo_get call with the lower
 *        lock held (uvm_fault.c:1602-1613), uvn_get step 2 (uvm_vnode.c:
 *        1013-1031: no page at the offset, uvm_pagealloc: busy, fake),
 *        uvn_io up to the unlock of the object (1135-1181: u_nio++,
 *        rw_exit).
 *   pc 1 [vnode lock]   uvn_io 1224-1240: vn_lock(LK_EXCLUSIVE |
 *        LK_RECURSEFAIL | LK_NOWAIT).  If R holds the vnode lock it fails
 *        (EBUSY) and F goes to pc 5.  Otherwise VOP_READ (the page now
 *        holds the file's data as it is at this moment: ghost version 1,
 *        or 2 if the write already released its buffer), VOP_UNLOCK.
 *   pc 2 [object lock]  uvn_io 1264-1270 (pagermapout, rw_enter, u_nio--, return OK)
 *        and uvn_get 1100-1118 (clear PG_FAKE, pmap_clear_modify, rw_exit).
 *   pc 3 [object lock]  uvm_fault_lower_io 1634-1650: rw_enter, activate,
 *        wake PG_WANTED, clear PG_BUSY|PG_WANTED; then the fault maps the
 *        page (pmap_enter: pgmapped).
 *   pc 5 [object lock]  the failure path: uvn_io returns VM_PAGER_AGAIN,
 *        uvn_get 1076-1086 (wake, clear, uvm_pagefree, rw_exit); the
 *        fault restarts later (not modelled: no page is installed).
 * The pagein is one thread; R's interleaving points are uvmsched.h's
 * (every rw_enter, rw_exit and mutex of uvm_vnp_uncache_range and
 * uvn_free_clean, and the point before the vnode lock).  A step is enabled
 * when the object lock (pc 0, 2, 3, 5) and the page queue lock (3) are
 * free.  ffs_write is not split into steps of its own: F runs at its
 * lock operations (uvmsched.h), which is where the object and page state
 * change.  F never touches the buffer cache except through VOP_READ, which
 * needs the vnode lock that R holds from before ffs_write to after it, so
 * R's other statements commute with F's steps.
 *
 * Properties:
 *   P4: after both threads finish, no resident page overlapping the
 *       written range holds version 1 (pre-write) unless it is in E (busy,
 *       wired, not clean, modified).
 *   P4b: if such a page remains, R's uvm_pagelookup met it busy (the
 *       model.h flag saw_busy_lookup): the only way a patched uncache
 *       leaves it is the busy test.  On the tree it fails also: there
 *       the page stays without any race.
 *   the harness: both threads finished, R's write released the buffer.
 *
 * The kernel lock (r_kl): vn_write holds it from before vn_lock to after
 * VOP_UNLOCK (vfs_vnops.c:399, 425); uvn_io holds it round vn_lock,
 * VOP_READ and VOP_UNLOCK (uvm_vnode.c:1224-1240) and drops it before the
 * pager mapping is removed and the object relocked.  So F's step 1
 * cannot run while R holds the kernel lock, except when R sleeps (a sleep
 * gives it up: sched_bsd.c:363), and the window between F's VOP_READ and
 * its relock (steps 2 and 3) is open to R's whole write.  sys_pwrite is
 * NOLOCK (syscalls.master:322): nothing else orders the two.  The harness's
 * KERNEL_LOCK is the r_kl flag, since uvmsched.h's is a no-op here.
 * On a uniprocessor kernel F is not preempted between its KERNEL_UNLOCK
 * and its rw_enter, so the schedule needs a second CPU (MULTIPROCESSOR),
 * or a sleep in F's window (uvm_pagermapout, rw_enter on a held lock).
 *
 * Not covered: more than one page or pagein, the fault's relock failing
 * (ERESTART with the page left), uvm_pagerasync, the pagedaemon, a pageout
 * busy page, uvn_get's wait for a busy page, a second write, a write that
 * extends the file (uvm_vnp_setsize is a model that fails if reached).
 */
#include "cbmc_harness.h"

#include <sys/mutex.h>
#undef MUTEX_ASSERT_LOCKED
#define MUTEX_ASSERT_LOCKED(mtx)					\
	__CPROVER_assert((mtx)->mtx_owner != 0, "MUTEX_ASSERT_LOCKED")

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/rwlock.h>
#include "vnode.h"		/* staged: the override dir's, with the prototype */
#include "ffs_vnops.c"
#include <uvm/uvm.h>
#include "uvm_vnode.h"		/* staged copy: the override dir's header */
#include "uvm_vnode.c"

#define ENV_NTHR	1
#define ENV_FINISH	5
#define ENV_BURST	2
static int env_enabled(int);
static void env_step(int);
static int env_done(int);
#include "../uncache_range_safety/uvmsched.h"
#include "../uncache_range_safety/model.h"
#include "../uncache_range_safety/ffsmodel.h"

#define OVERLAP(i)							\
	((voff_t)(i) * PAGE_SIZE < off0 + (voff_t)n0 &&			\
	    ((voff_t)(i) + 1) * PAGE_SIZE > off0)

static struct uvm_vnode uvn;
static struct rwlock vmobjlock;
static int f_pc;
static struct vm_page *f_pg;
static int r_kl;	/* R holds the kernel lock: vn_write 399-425 take it round the whole write */

static int
in_E(int i)
{
	return (pgs[i]->pg_flags & PG_BUSY) != 0 || pgs[i]->wire_count != 0 ||
	    (pgs[i]->pg_flags & PG_CLEAN) == 0 || pgmod[i];
}

/* uvm_pagewait, uvm_page.c:1029-1037 (the variant of uvn_free_clean uses it) */
void
uvm_pagewait(struct vm_page *pg, struct rwlock *lock, const char *wmesg)
{
	KASSERT(rw_lock_held(lock));
	KASSERT((pg->pg_flags & PG_BUSY) != 0);
	atomic_setbits_int(&pg->pg_flags, PG_WANTED);
	r_kl = 0;		/* a sleep gives up the kernel lock (sched_bsd.c:363) */
	rwsleep_nsec(pg, lock, PVM | PNORELOCK, wmesg, INFSLP);
	r_kl = 1;
}

/*
 * replace: uvn_detach:model_uvn_detach.  The uvn has a reference that nothing
 * here drops (the mapping's), so uvm_vnp_uncache's kill path (refs == 0)
 * and uvn_detach are not reachable; the model says so, and keeps the
 * kill of the uvn (uvn_flush with its sleeps) out of the formula.
 */
void
model_uvn_detach(struct uvm_object *uobj)
{
	__CPROVER_assert(0, "harness: uvn_detach is not reached (refs > 0)");
}

/*
 * replace: uvm_vnp_setsize:model_uvm_vnp_setsize.  ffs_write calls it when
 * the write extends the file (ffs_vnops.c:350-353); the block exists and
 * the write ends inside it (model_buf_alloc asserts it), so the call is
 * not reached.  Replaced so that uvn_flush (with its sleeps) stays out of
 * the formula under the interleaving.
 */
void
model_uvm_vnp_setsize(struct vnode *vp, off_t newsize)
{
	__CPROVER_assert(0, "harness: the write does not extend the file");
}

static int
env_done(int t)
{
	return f_pc == 4 || f_pc == 6;
}

static int
env_enabled(int t)
{
	switch (f_pc) {
	case 0:
	case 2:
	case 5:
		return vmobjlock.rwl_owner == 0;
	case 3:
		return vmobjlock.rwl_owner == 0 && uvm.pageqlock.mtx_owner == 0;
	case 1:
		return !r_kl;	/* uvn_io takes the kernel lock (uvm_vnode.c:1224) */
	default:
		return 1;
	}
}

static void
env_step(int t)
{
	struct vm_page *ptmp;
	int saved = free_idle_check;

	free_idle_check = 0;	/* F frees its own busy page on failure */
	switch (f_pc) {
	case 0:
		rw_enter(&vmobjlock, RW_WRITE);
		ptmp = uvm_pagelookup(&uvn.u_obj, 0);
		__CPROVER_assert(ptmp == NULL, "harness: the page is not resident");
		f_pg = uvm_pagealloc(&uvn.u_obj, 0, NULL, 0);
		uvn.u_nio++;
		rw_exit(&vmobjlock);
		f_pc = 1;
		break;
	case 1:
		if (fip.i_lock.rrwl_lock.rwl_owner != 0) {
			/* vn_lock(LK_NOWAIT) fails: EBUSY */
			f_pc = 5;
		} else {
			/* vn_lock; VOP_READ; VOP_UNLOCK */
			pgver[0] = blk_new[0] ? 2 : 1;
			f_pc = 2;
		}
		break;
	case 2:
		rw_enter(&vmobjlock, RW_WRITE);
		uvn.u_nio--;
		atomic_clearbits_int(&f_pg->pg_flags, PG_FAKE);
		pmap_clear_attrs(f_pg, PG_M);
		rw_exit(&vmobjlock);
		f_pc = 3;
		break;
	case 3:
		rw_enter(&vmobjlock, RW_WRITE);
		KASSERT((f_pg->pg_flags & PG_BUSY) != 0);
		uvm_pageactivate(f_pg);
		if (f_pg->pg_flags & PG_WANTED)
			wakeup(f_pg);
		atomic_clearbits_int(&f_pg->pg_flags, PG_BUSY | PG_WANTED);
		rw_exit(&vmobjlock);
		pgmapped[0] = 1;	/* pmap_enter */
		f_pc = 4;
		break;
	case 5:
		rw_enter(&vmobjlock, RW_WRITE);
		uvn.u_nio--;
		if (f_pg->pg_flags & PG_WANTED)
			wakeup(f_pg);
		atomic_clearbits_int(&f_pg->pg_flags, PG_WANTED | PG_BUSY);
		pgmapped[0] = 0;
		uvm_pagefree(f_pg);
		rw_exit(&vmobjlock);
		f_pc = 6;
		break;
	}
	free_idle_check = saved;
}

static int
uiomove_hook(off_t lo, size_t n)
{
	return 0;
}

int
main(void)
{
	int i, ret, done;

	free_idle_check = 1;
	off0 = nondet_uint() % PAGE_SIZE;
	n0 = 1 + nondet_uint() % (8192 - off0);
	ffs_setup(off0, n0);

	uvn.u_obj.vmobjlock = &vmobjlock;
	uvn.u_vnode = &fvp;
	uvn.u_obj.uo_refs = 1;
	uvn.u_flags = UVM_VNODE_VALID;
	uvn.u_size = 2 * PAGE_SIZE;
	fvp.v_uvm = &uvn;
	for (i = 0; i < NPG; i++)
		pgs[i] = NULL;
	f_pc = 0;

	env_run();			/* before vn_write takes the kernel lock */
	r_kl = 1;
	fip.i_lock.rrwl_lock.rwl_owner = 1;
	fip.i_lock.rrwl_wcnt = 1;
	ret = ffs_write(&fap);
	fip.i_lock.rrwl_lock.rwl_owner = 0;
	r_kl = 0;
	done = env_finish();

	__CPROVER_assert(done, "harness: the pagein thread finishes");
	__CPROVER_assert(ret == 0 && buf_released == 1 && wr_lo == off0 &&
	    wr_hi == off0 + (off_t)n0, "harness: the write completed");
	for (i = 0; i < NPG; i++) {
		if (pgs[i] == NULL || !OVERLAP(i))
			continue;
		__CPROVER_assert(pgver[i] == 2 || in_E(i),
		    "P4: no resident page of the range holds pre-write data except E");
		if (pgver[i] != 2 && !in_E(i))
			__CPROVER_assert(saw_busy_lookup,
			    "P4b: a stale page remains only if the uncache met it busy");
	}
	return 0;
}
