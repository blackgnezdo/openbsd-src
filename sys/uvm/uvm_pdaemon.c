/*	$OpenBSD: uvm_pdaemon.c,v 1.163 2026/10/18 13:24:28 kettenis Exp $	*/
/*	$NetBSD: uvm_pdaemon.c,v 1.23 2000/08/20 10:24:14 bjh21 Exp $	*/

/*
 * Copyright (c) 1997 Charles D. Cranor and Washington University.
 * Copyright (c) 1991, 1993, The Regents of the University of California.
 *
 * All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * The Mach Operating System project at Carnegie-Mellon University.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 *	@(#)vm_pageout.c        8.5 (Berkeley) 2/14/94
 * from: Id: uvm_pdaemon.c,v 1.1.2.32 1998/02/06 05:26:30 chs Exp
 *
 *
 * Copyright (c) 1987, 1990 Carnegie-Mellon University.
 * All rights reserved.
 *
 * Permission to use, copy, modify and distribute this software and
 * its documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 *
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND
 * FOR ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 *
 * Carnegie Mellon requests users of this software to return to
 *
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 *
 * any improvements or extensions that they make and grant Carnegie the
 * rights to redistribute these changes.
 */

/*
 * uvm_pdaemon.c: the page daemon
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/mount.h>
#include <sys/atomic.h>

#ifdef HIBERNATE
#include <sys/hibernate.h>
#endif

#include <uvm/uvm.h>
#include <uvm/uvm_swap.h>
#include <uvm/uvm_vnode.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_backing.h>


/* Cleaner I/O frees nothing.  Nested providers can need another pageout. */
static int
uvmpd_expected_pages(void)
{
	int paging = READ_ONCE(uvmexp.paging);
	unsigned int nofree = uvm_pc_nofree_pending();

	return paging > 0 && (unsigned int)paging > nofree ?
	    paging - (int)nofree : 0;
}
#endif
#ifndef UPC
#define uvmpd_expected_pages()	READ_ONCE(uvmexp.paging)
#endif

#include "drm.h"

#if NDRM > 0
extern unsigned long drmbackoff(long);
#endif

/*
 * UVMPD_NUMDIRTYREACTS is how many dirty pages the pagedaemon will reactivate
 * in a pass thru the inactive list when swap is full.  the value should be
 * "small"... if it's too large we'll cycle the active pages thru the inactive
 * queue too quickly to for them to be referenced and avoid being freed.
 */

#define UVMPD_NUMDIRTYREACTS 16

/*
 * local prototypes
 */

struct rwlock	*uvmpd_trylockowner(struct vm_page *);
unsigned int	uvmpd_scan(int, int);
int		uvmpd_scan_inactive(struct uvm_pageq_node *, int, unsigned int *);
void		uvmpd_tune(void);
void		uvmpd_drop(struct uvm_pageq_node *, struct pglist *);
static unsigned int uvmpd_scan_node(struct uvm_pageq_node *, int *,
		    int *);
int		uvmpd_dropswap(struct vm_page *);

#ifdef UPC
/* Neighbour clustering must not spend the same class surplus repeatedly. */
static int
uvmpd_cluster_limit(struct vm_page *pg, int maximum, unsigned int reserved,
    int relaxed)
{
	int n;

	if (relaxed)
		return maximum;
	for (n = 1; n < maximum && uvm_reclaim_allow(pg, reserved + n); n++)
		;
	return n;
}

#endif
/*
 * uvm_wait: wait (sleep) for the page daemon to free some pages
 *
 * => should be called with all locks released
 * => should _not_ be called by the page daemon (to avoid deadlock)
 */
volatile int uvm_wait_counter;
#ifdef UPC
/* New constrained-allocation demand, protected by uvm.fpageqlock. */
static unsigned int uvmpd_wait_generation;
/* Track scan progress separately from the page-queue locks. */
static struct mutex uvmpd_reclaim_lock = MUTEX_INITIALIZER(IPL_VM);
static unsigned int uvmpd_reclaim_active;
static unsigned int uvmpd_reclaim_inactive;
static uint64_t uvmpd_reclaim_active_nodes;
static uint64_t uvmpd_reclaim_inactive_nodes;
/* Atomic readers can observe fault demand without taking fpageq. */
static unsigned int uvmpd_reclaim_waiters;
/*
 * With swap full, a fault waits at most UVMPD_FAULT_WAITS times (about
 * 5 s at 125 ms) before ENOMEM kills its process, however much pageout
 * progress other threads make: file writers can keep freeing and
 * consuming clean pages forever.
 */
#define UVMPD_FAULT_WAITS	40
static int uvmpd_reclaim_wait(struct uvm_reclaim_state *, const char *,
	    int, int, int);
#endif

void
uvm_wait(const char *wmsg)
{
	uint64_t timo = INFSLP;

#ifdef DIAGNOSTIC
	if (curproc == &proc0)
		panic("%s: cannot sleep for memory during boot", __func__);
#endif

	/*
	 * check for page daemon going to sleep (waiting for itself)
	 */
	if (curproc == uvm.pagedaemon_proc) {
		printf("uvm_wait emergency bufbackoff\n");
		if (bufbackoff(NULL, 4) >= 4)
			return;
		/*
		 * now we have a problem: the pagedaemon wants to go to
		 * sleep until it frees more memory.   but how can it
		 * free more memory if it is asleep?  that is a deadlock.
		 * we have two options:
		 *  [1] panic now
		 *  [2] put a timeout on the sleep, thus causing the
		 *      pagedaemon to only pause (rather than sleep forever)
		 *
		 * note that option [2] will only help us if we get lucky
		 * and some other process on the system breaks the deadlock
		 * by exiting or freeing memory (thus allowing the pagedaemon
		 * to continue).  for now we panic if DEBUG is defined,
		 * otherwise we hope for the best with option [2] (better
		 * yet, this should never happen in the first place!).
		 */

		printf("pagedaemon: deadlock detected!\n");
		timo = MSEC_TO_NSEC(125);	/* set timeout */
#if defined(DEBUG)
		/* DEBUG: panic so we can debug it */
		panic("pagedaemon deadlock");
#endif
	}

	uvm_lock_fpageq();
	atomic_inc_int(&uvm_wait_counter);
#ifdef UPC
	uvmpd_wait_generation++;
#endif
	wakeup(&uvm.pagedaemon);		/* wake the daemon! */
	msleep_nsec(&uvmexp.free, &uvm.fpageqlock, PVM | PNORELOCK, wmsg, timo);
	atomic_dec_int(&uvm_wait_counter);
}

#ifdef UPC
/* A cohort contains one completed round from every populated node. */
static void
uvmpd_reclaim_snapshot(u_int *active, u_int *inactive, u_int *freed)
{
	mtx_enter(&uvmpd_reclaim_lock);
	*active = uvmpd_reclaim_active;
	*inactive = uvmpd_reclaim_inactive;
	*freed = atomic_load_int(&uvmexp.pdfreed);
	mtx_leave(&uvmpd_reclaim_lock);
}

/*
 * Count one wait of a fault.  True once the fault has waited its limit
 * with swap full; the caller then fails the fault with ENOMEM.
 */
int
uvm_reclaim_fault_expired(struct uvm_reclaim_state *state)
{
	if (!uvm_swapisfull())
		return 0;
	return ++state->waits > UVMPD_FAULT_WAITS;
}

/*
 * A physical allocation gets two unproductive active-to-inactive pairs.
 * Each phase waits for three rounds over all nodes. This excludes a node
 * already counted in the current round and its next scan already in
 * progress. Every node must finish a scan begun after the phase started.
 * A skipped locked or busy page prevents that scan from completing the
 * round. Release every map and object lock and busy page before calling.
 */
int
uvm_reclaim_wait(struct uvm_reclaim_state *state, const char *wmsg)
{
	int error;

	error = uvmpd_reclaim_wait(state, wmsg, uvmexp.reserve_kernel + 1,
	    0, 1);
	return error == 0 ? ERESTART : error;
}

/*
 * An allocator calls here only after a failed no-wait allocation with free
 * pages at or below minfree. Include the reserve and the entire refill.
 * Existing fault pressure covers these bounded requests. Swap capacity alone
 * does not count as progress for an allocation. Return zero to retry so an
 * interrupted sleep can retain its EINTR or ERESTART result.
 */
int
uvm_reclaim_wait_alloc(struct uvm_reclaim_state *state, const char *wmsg,
    int minfree, int sleepflags)
{

	KASSERT(minfree > 0);
	KASSERT((sleepflags & ~PCATCH) == 0);
	return uvmpd_reclaim_wait(state, wmsg, minfree, sleepflags, 0);
}

static int
uvmpd_reclaim_wait(struct uvm_reclaim_state *state, const char *wmsg,
    int minfree, int sleepflags, int fault)
{
	u_int active, inactive, freed, completion, pending;
	int error, free, paging, progress;

#ifdef DIAGNOSTIC
	if (curproc == &proc0)
		panic("%s: cannot sleep for memory during boot", __func__);
#endif
	if (curproc == uvm.pagedaemon_proc) {
		if (!fault)
			return ENOMEM;
		uvm_wait(wmsg);
		return 0;
	}
	if (fault && uvm_reclaim_fault_expired(state))
		return ENOMEM;

	/*
	 * Inactive scan completion follows the update to the freed-page count.
	 */
	uvmpd_reclaim_snapshot(&active, &inactive, &freed);
	free = atomic_load_sint(&uvmexp.free);
	paging = uvmpd_expected_pages();
	/* The worker mutex protects completed and pending physical jobs. */
	uvm_pc_reclaim_status(&completion, &pending);
	/* A scan can finish while the worker slots are being observed. */
	freed = atomic_load_int(&uvmexp.pdfreed);
	free = MAX(free, atomic_load_sint(&uvmexp.free));
	paging = MAX(paging, uvmpd_expected_pages());

	progress = state->phase == 0 || free > state->free ||
	    freed != state->freed || completion != state->completion;
	if (progress || free > minfree || (fault && !uvm_swapisfull())) {
		/* Counting starts after the worker reports progress. */
		uvmpd_reclaim_snapshot(&active, &inactive, &freed);
		state->phase = 1;
		state->rounds = 0;
		state->active = active;
		state->inactive = inactive;
	} else {
		if (state->phase == 1 && active - state->active >= 3) {
			state->phase = 2;
			state->inactive = inactive;
		} else if (state->phase == 2 &&
		    inactive - state->inactive >= 3) {
			if (state->rounds < 2)
				state->rounds++;
			state->phase = 1;
			state->active = active;
		}
		/* Pending I/O delays a verdict but is not itself progress. */
		if (state->rounds == 2 && pending == 0 && paging == 0) {
			/*
			 * Physical jobs may have changed while sampling scan
			 * and completion counters.
			 */
			uvm_pc_reclaim_status(&completion, &pending);
			freed = atomic_load_int(&uvmexp.pdfreed);
			free = MAX(free, atomic_load_sint(&uvmexp.free));
			paging = uvmpd_expected_pages();
			if (freed != state->freed ||
			    completion != state->completion || free > state->free ||
			    free > minfree || (fault && !uvm_swapisfull())) {
				uvmpd_reclaim_snapshot(&active, &inactive, &freed);
				state->phase = 1;
				state->rounds = 0;
				state->active = active;
				state->inactive = inactive;
			} else if (pending == 0 && paging == 0)
				return ENOMEM;
		}
	}

	state->free = free;
	state->freed = freed;
	state->completion = completion;

	uvm_lock_fpageq();
	atomic_inc_int(&uvm_wait_counter);
	atomic_inc_int(&uvmpd_reclaim_waiters);
	uvmpd_wait_generation++;
	wakeup(&uvm.pagedaemon);

	/* A short sleep lets other threads and nested I/O run. */
	error = msleep_nsec(&uvmexp.free, &uvm.fpageqlock,
	    PVM | PNORELOCK | sleepflags, wmsg, MSEC_TO_NSEC(125));
	atomic_dec_int(&uvmpd_reclaim_waiters);
	atomic_dec_int(&uvm_wait_counter);
	return error == EWOULDBLOCK ? 0 : error;
}

static int
uvmpd_fault_pressure(void)
{
	return atomic_load_int(&uvmpd_reclaim_waiters) != 0 &&
	    atomic_load_sint(&uvmexp.free) <= uvmexp.reserve_kernel + 1;
}
#endif

/*
 * uvmpd_tune: tune paging parameters
 */
void
uvmpd_tune(void)
{
	int val;

	val = uvmexp.npages / 30;

	/* XXX:  what are these values good for? */
	val = max(val, (16*1024) >> PAGE_SHIFT);

	/* Make sure there's always a user page free. */
	if (val < uvmexp.reserve_kernel + 1)
		val = uvmexp.reserve_kernel + 1;
	uvmexp.freemin = val;

	/* Calculate free target. */
	val = (uvmexp.freemin * 4) / 3;
	if (val <= uvmexp.freemin)
		val = uvmexp.freemin + 1;
	uvmexp.freetarg = val;

	uvmexp.wiredmax = uvmexp.npages / 3;
}

#ifdef UPC
#define UVMPD_BACKOFF_SLICES 4

/* [p] Changed only by the page daemon. */
struct uvmpd_backoff {
	unsigned int wait_generation;	/* [p] */
	unsigned int last_ticks;	/* [p] */
	int skipped;			/* [p] */
	int empty;			/* [p] */
	int progressed;			/* [p] */
	int level;			/* [p] */
	int pressure;			/* [p] */
};

/*
 * Empty legacy reclaim need not take the kernel lock for every short UPC
 * slice while page reclaim is productive. Do not infer that buffer/DRM
 * resources stay empty: bound suppression, and retry immediately for new
 * demand, deeper physical pressure or a scan interval without actual frees.
 * Page daemon wakeups retain the state. An elapsed 100 ms interval expires
 * it as well, so a long idle period cannot hide new legacy work.
 * bufbackoff's return is a budget reduction, not an actual-free counter.
 */
static int
uvmpd_backoff_due(struct uvmpd_backoff *backoff, unsigned int generation,
    unsigned int now, int free, int shortage)
{
	int due, level;

	level = free <= uvmexp.reserve_kernel ? 3 :
	    free < uvmexp.freemin ? 2 : free < uvmexp.freetarg ? 1 : 0;
	due = !backoff->empty || !backoff->progressed ||
	    generation != backoff->wait_generation || level > backoff->level ||
	    level == 3 || (shortage > 0 && !backoff->pressure) ||
	    backoff->skipped == UVMPD_BACKOFF_SLICES ||
	    now - backoff->last_ticks >= (unsigned int)MAX(1, hz / 10);
	backoff->level = level;
	backoff->pressure = shortage > 0;
	if (due) {
		backoff->wait_generation = generation;
		backoff->last_ticks = now;
		backoff->skipped = 0;
	} else
		backoff->skipped++;
	return due;
}
#endif

/*
 * uvm_pageout: the main loop for the pagedaemon
 *
 * Sleeping pmemrange allocations may have multi-page alignment
 * requirements which can't be satisfied by the simplistic freeing of
 * pages.  Our free list could be large enough that we don't need to
 * free more, but too fragmented to satisfy a pending allocation.  So
 * we overshoot creation of inactive and free pages each time through
 * the loop, which will eventually create some defragmention and
 * satisfy the complex requirement.
 */
void
uvm_pageout(void *arg)
{
	int shortage, inactive_shortage;
#ifdef UPC
	unsigned int full, generation;
	struct uvmpd_backoff backoff = { 0 };
#endif

	/* ensure correct priority and set paging parameters... */
	uvm.pagedaemon_proc = curproc;
	(void) spl0();
	uvmpd_tune();
#if defined(UPC) && defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	/* Only audited CPUs may reclaim outside the kernel lock. */
	if (pmap_mpsafe_io_copy())
		KERNEL_UNLOCK();
#endif

	for (;;) {
		long size = 0;
#ifdef UPC

		unsigned int wait_generation;
		int free, freed_before;
		long legacy;
#endif

		uvm_lock_fpageq();
		if (uvm_wait_counter == 0) {
			msleep_nsec(&uvm.pagedaemon, &uvm.fpageqlock, PVM,
			    "pgdaemon", INFSLP);
			atomic_inc_int(&uvmexp.pdwoke);
		}

#ifdef UPC
		wait_generation = uvmpd_wait_generation;
		free = READ_ONCE(uvmexp.free);
#endif

		size = MAX(size, 128);

		/* How many pages do we need to free during this round? */
		shortage = uvmexp.freetarg - atomic_load_sint(&uvmexp.free);
		uvm_unlock_fpageq();

		/*
		 * Global targets use atomic samples of the counts of pages
		 * already linked on each node.
		 */
		atomic_store_int(&uvmexp.inactarg,
		    (atomic_load_sint(&uvmexp.active) +
		    atomic_load_sint(&uvmexp.inactive)) / 3);
		if (atomic_load_sint(&uvmexp.inactarg) <= uvmexp.freetarg) {
			atomic_store_int(&uvmexp.inactarg, uvmexp.freetarg + 1);
		}
		inactive_shortage =
		    atomic_load_sint(&uvmexp.inactarg) -
		    atomic_load_sint(&uvmexp.inactive);
#ifdef UPC
		/*
		 * Reclaim pressure must also age pages beyond the normal
		 * target.
		 */
		if (uvmpd_fault_pressure())
			inactive_shortage = MAX(inactive_shortage,
			    atomic_load_sint(&uvmexp.active));
#endif

		/* Reclaim pages from the buffer cache if possible. */
		if (shortage > 0)
			size += shortage;

#ifdef UPC
		if (uvmpd_backoff_due(&backoff, wait_generation,
		    (unsigned int)READ_ONCE(ticks), free, shortage)) {
			/*
			 * Legacy reclaim still requires kernel serialization.
			 */
			KERNEL_LOCK();
			legacy = bufbackoff(NULL, size * 2);
			shortage -= legacy;
#if NDRM > 0
			if (shortage > 0) {
				long reclaimed = drmbackoff(size * 2);
				legacy += reclaimed;
				shortage -= reclaimed;
			}
#endif
			backoff.empty = legacy == 0;
			KERNEL_UNLOCK();
		}
#else
		shortage -= bufbackoff(NULL, size * 2);
#if NDRM > 0
		if (shortage > 0)
			shortage -= drmbackoff(size * 2);
#endif
#endif
		if (shortage > 0)
			shortage -= uvm_pmr_cache_drain();

		shortage = MAX(shortage, size);

#ifdef UPC
		/*
		 * Sampling the completion generation before checking the queue
		 * prevents a missed wakeup.
		 */
		generation = uvm_pc_reclaim_gen();
		freed_before = READ_ONCE(uvmexp.pdfreed);
		full = uvmpd_scan(shortage, inactive_shortage);
		backoff.progressed = READ_ONCE(uvmexp.pdfreed) !=
		    freed_before;
#else
		uvmpd_scan(shortage, inactive_shortage);
#endif

		/*
		 * if there's any free memory to be had,
		 * wake up any waiters.
		 */
		uvm_lock_fpageq();
		if (atomic_load_sint(&uvmexp.free) > uvmexp.reserve_kernel ||
		    uvmpd_expected_pages() == 0)
			wakeup(&uvmexp.free);
		uvm_unlock_fpageq();

#ifdef UPC
		/*
		 * All local swap work is submitted.  No page/object/kernel lock
		 * held.
		 */
		if (full != 0)
			uvm_pc_reclaim_wait(generation, full);

		/*
		 * The scan, swap updates and allocator wakeups precede this
		 * wait.
		 */
		yield();
#else
		sched_pause(yield);
#endif
	}
	/*NOTREACHED*/
}

/*
 * uvm_aiodone_daemon:  main loop for the aiodone daemon.
 */
void
uvm_aiodone_daemon(void *arg)
{
	int s, free;
	struct buf *bp, *nbp;

	uvm.aiodoned_proc = curproc;
	KERNEL_UNLOCK();

	for (;;) {
		/*
		 * Check for done aio structures. If we've got structures to
		 * process, do so. Otherwise sleep while avoiding races.
		 */
		mtx_enter(&uvm.aiodoned_lock);
		while ((bp = TAILQ_FIRST(&uvm.aio_done)) == NULL)
			msleep_nsec(&uvm.aiodoned, &uvm.aiodoned_lock,
			    PVM, "aiodoned", INFSLP);
		/* Take the list for ourselves. */
		TAILQ_INIT(&uvm.aio_done);
		mtx_leave(&uvm.aiodoned_lock);

		/* process each i/o that's done. */
		KERNEL_LOCK();
		free = atomic_load_sint(&uvmexp.free);
		while (bp != NULL) {
			if (bp->b_flags & B_PDAEMON) {
				atomic_sub_int(&uvmexp.paging,
				    bp->b_bufsize >> PAGE_SHIFT);
			}
			nbp = TAILQ_NEXT(bp, b_freelist);
			s = splbio();	/* b_iodone must by called at splbio */
			(*bp->b_iodone)(bp);
			splx(s);
			bp = nbp;

			sched_pause(yield);
		}
		KERNEL_UNLOCK();
		uvm_lock_fpageq();
		wakeup(free <= uvmexp.reserve_kernel ? &uvm.pagedaemon :
		    &uvmexp.free);
		uvm_unlock_fpageq();
	}
}

/*
 * uvmpd_trylockowner: trylock the page's owner.
 *
 * => return the locked rwlock on success.  otherwise, return NULL.
 */
struct rwlock *
uvmpd_trylockowner(struct vm_page *pg)
{

	struct uvm_object *uobj = pg->uobject;
	struct rwlock *slock;
	u_int queue = pg->pg_flags & (PQ_ACTIVE|PQ_INACTIVE);
	int flags = RW_WRITE|RW_NOSLEEP|RW_NOSPIN;

	if (uobj != NULL) {
		slock = uobj->vmobjlock;
	} else {
		struct vm_anon *anon = pg->uanon;

		KASSERT(anon != NULL);
		slock = anon->an_lock;
	}

	if (rw_enter(slock, flags)) {
		return NULL;
	}
	/*
	 * Check the membership observed before taking the object or anon lock.
	 */
	if ((pg->pg_flags & (PQ_ACTIVE|PQ_INACTIVE)) != queue) {
		rw_exit(slock);
		return NULL;
	}

	return slock;
}

struct swapcluster {
	int swc_slot;
	int swc_nallocated;
	int swc_nused;
	struct vm_page *swc_pages[SWCLUSTPAGES];
};

void
swapcluster_init(struct swapcluster *swc)
{
	swc->swc_slot = 0;
	swc->swc_nused = 0;
}

int
swapcluster_allocslots(struct swapcluster *swc)
{
	int slot, npages;

	KERNEL_ASSERT_LOCKED();
	if (swc->swc_slot != 0)
		return 0;

	npages = SWCLUSTPAGES;
	slot = uvm_swap_alloc(&npages, TRUE);
	if (slot == 0)
		return ENOMEM;

	swc->swc_slot = slot;
	swc->swc_nallocated = npages;
	swc->swc_nused = 0;

	return 0;
}

int
swapcluster_add(struct swapcluster *swc, struct vm_page *pg)
{
	int slot;
	struct uvm_object *uobj;

	KASSERT(swc->swc_slot != 0);
	KASSERT(swc->swc_nused < swc->swc_nallocated);
	KASSERT((pg->pg_flags & PQ_SWAPBACKED) != 0);

	slot = swc->swc_slot + swc->swc_nused;
	uobj = pg->uobject;
	if (uobj == NULL) {
		KASSERT(rw_write_held(pg->uanon->an_lock));
		pg->uanon->an_swslot = slot;
	} else {
		int result;

		KASSERT(rw_write_held(uobj->vmobjlock));
		result = uao_set_swslot(uobj, pg->offset >> PAGE_SHIFT, slot);
		if (result == -1)
			return ENOMEM;
	}
	swc->swc_pages[swc->swc_nused] = pg;
	swc->swc_nused++;

	return 0;
}

int
swapcluster_flush(struct swapcluster *swc)
{
	int slot, nused, nallocated;
	int result;

	KERNEL_ASSERT_LOCKED();
	if (swc->swc_slot == 0)
		return 0;
	KASSERT(swc->swc_nused <= swc->swc_nallocated);

	slot = swc->swc_slot;
	nused = swc->swc_nused;
	nallocated = swc->swc_nallocated;

	if (nused < nallocated)
		uvm_swap_free(slot + nused, nallocated - nused);

	atomic_inc_int(&uvmexp.pdpageouts);
	result = uvm_swap_put(slot, swc->swc_pages, nused, 0);
	if (result != VM_PAGER_PEND) {
		KASSERT(result == VM_PAGER_AGAIN);
		uvm_swap_dropcluster(swc->swc_pages, nused, ENOMEM, 0);
		/*  for transient failures, free all the swslots */
		/* XXX daddr_t -> int */
		uvm_swap_free(slot, nused);
	}

	/*
	 * zero swslot to indicate that we are
	 * no longer building a swap-backed cluster.
	 */
	swapcluster_init(swc);

	return result;
}

static inline int
swapcluster_nused(struct swapcluster *swc)
{
	return swc->swc_nused;
}

/*
 * uvmpd_dropswap releases the page's swap slot and returns one if a slot was
 * present.  The caller holds the page's anon or object lock and the kernel lock
 * for swap-backed pages.
 */
int
uvmpd_dropswap(struct vm_page *pg)
{
	struct vm_anon *anon = pg->uanon;
	int slot, result = 0;

	if (pg->pg_flags & PQ_SWAPBACKED)
		KERNEL_ASSERT_LOCKED();
	if ((pg->pg_flags & PQ_ANON) && anon->an_swslot) {
		uvm_swap_free(anon->an_swslot, 1);
		anon->an_swslot = 0;
		result = 1;
	} else if (pg->pg_flags & PQ_AOBJ) {
		slot = uao_dropswap(pg->uobject, pg->offset >> PAGE_SHIFT);
		if (slot)
			result = 1;
	}

	return result;
}

struct vm_page *
uvmpd_iterator(struct pglist *pglst, struct vm_page *p, struct vm_page *iter)
{
	struct vm_page *nextpg = NULL;

	MUTEX_ASSERT_LOCKED(&uvm_pageq_nodeof(iter)->lock);

	/* p is null to signal final swap i/o. */
	if (p == NULL)
		return NULL;

	nextpg = TAILQ_NEXT(iter, pageq);
	while (nextpg && (nextpg->pg_flags & PQ_ITER))
		nextpg = TAILQ_NEXT(nextpg, pageq);

	if (nextpg) {
		TAILQ_REMOVE(pglst, iter, pageq);
		TAILQ_INSERT_AFTER(pglst, nextpg, iter, pageq);
	}

	return nextpg;
}

#ifdef UPC
#define UVMPD_SCAN_SLICE 64
#define UVMPD_SCAN_BUDGET 1024
#define UVMPD_CLEAN_BATCH 16
#define UVMPD_CLEAN_PASSES 4

/*
 * The queue markers retain a scan position across calls without retaining a
 * page, object reference or lock. The end marker bounds one pass even if new
 * pages keep arriving at the tail. The page queue lock protects both markers.
 */
/* [q] Page queue node lock. [p] Changed only by the page daemon. */
struct uvmpd_scan_queue {
	struct vm_page iter;		/* [q] */
	struct vm_page end;		/* [q] */
	int linked;			/* [p] */
	int blocked;			/* [p] */
	int reported;			/* [p] */
	int pending;			/* [p] */
	unsigned int policy_generation;	/* [p] */
	int policy_skipped;		/* [p] */
};

static struct uvmpd_scan_queue uvmpd_inactive_queue[UVM_PAGEQ_MAXNODES];
static struct uvmpd_scan_queue uvmpd_active_queue[UVM_PAGEQ_MAXNODES];
/* The pagedaemon's clean-first pass must not reset the mixed scan. */
static struct uvmpd_scan_queue uvmpd_clean_queue[UVM_PAGEQ_MAXNODES];
/* Single pagedaemon caller. Cap successive passes spent only on clean UPC. */
static unsigned int uvmpd_clean_passes[UVM_PAGEQ_MAXNODES];

/* Single page daemon: each phase visits every populated node first. */
struct uvmpd_policy_round {
	uint64_t completed;		/* [p] */
	uint64_t skipped;		/* [p] */
	unsigned int generation;	/* [p] */
	int relaxed;			/* [p] */
};
static struct uvmpd_policy_round uvmpd_policy_active;
static struct uvmpd_policy_round uvmpd_policy_inactive;

struct uvmpd_scan_state {
	struct uvm_pageq_node *node;	/* [p] */
	unsigned int budget;		/* [p] */
	unsigned int visits;		/* [p] */
	unsigned int attempts;		/* [p] */
	unsigned int full;		/* [p] */
	struct vm_page *end;		/* [p] */
	struct uvmpd_scan_queue *policy;	/* [p] */

	int kernel;			/* [p] */
	int active;			/* [p] */
	int service;			/* [p] */
};

static struct uvmpd_policy_round *
uvmpd_policy_for(struct uvmpd_scan_queue *queue, unsigned int node)
{

	if (queue == &uvmpd_active_queue[node])
		return &uvmpd_policy_active;
	if (queue == &uvmpd_inactive_queue[node])
		return &uvmpd_policy_inactive;
	return NULL;
}

/* A clean-only probe never authorizes relaxing the mixed scan. */
static int
uvmpd_policy_allow(struct vm_page *pg, unsigned int reserved,
    struct uvmpd_scan_state *scan)
{
	struct uvmpd_policy_round *round =
	    uvmpd_policy_for(scan->policy, scan->node->index);

	if (round != NULL && round->relaxed)
		return 1;
	if (uvm_reclaim_allow(pg, reserved))
		return 1;
	if (round != NULL) {
		scan->policy->policy_skipped = 1;
		round->skipped |= 1ULL << scan->node->index;
	}
	return 0;
}

/*
 * Policy skips end a preferred round, but cannot certify that memory is
 * exhausted. A relaxed round removes only the preference: locked and busy
 * pages still block the allocator's existing exhaustion accounting.
 */
static void
uvmpd_policy_advance(struct uvmpd_policy_round *round, int needed)
{
	uint64_t required = 0;
	unsigned int i;

	for (i = 0; i < uvm_pageq_nnodes; i++)
		if (uvm_pageq_nodes[i].boot_pages != 0)
			required |= 1ULL << i;
	if (needed && (round->completed & required) != required)
		return;
	round->relaxed = needed && !round->relaxed && round->skipped != 0;
	round->generation++;
	round->completed = round->skipped = 0;
}

/*
 * Each populated node receives one scan attempt. Physical page counts apportion
 * the rest.
 */
static unsigned int
uvmpd_scan_budget(struct uvm_pageq_node *node)
{
	uint64_t total = 0, before = 0;
	unsigned int i, populated = 0, remaining;

	for (i = 0; i < uvm_pageq_nnodes; i++) {
		if (uvm_pageq_nodes[i].boot_pages != 0)
			populated++;
		if (i < node->index)
			before += uvm_pageq_nodes[i].boot_pages;
		total += uvm_pageq_nodes[i].boot_pages;
	}
	KASSERT(total != 0 && populated <= UVMPD_SCAN_BUDGET);
	if (node->boot_pages == 0)
		return 0;
	remaining = UVMPD_SCAN_BUDGET - populated;
	return 1 + (before + node->boot_pages) * remaining / total -
	    before * remaining / total;
}

/* A fast node cannot stand in for an unscanned or blocked node. */
static void
uvmpd_reclaim_record(struct uvm_pageq_node *node, int active)
{
	uint64_t required = 0, *seen;
	unsigned int i;

	MUTEX_ASSERT_LOCKED(&node->lock);
	if (node->boot_pages == 0)
		return;
	for (i = 0; i < uvm_pageq_nnodes; i++)
		if (uvm_pageq_nodes[i].boot_pages != 0)
			required |= 1ULL << i;
	mtx_enter(&uvmpd_reclaim_lock);
	seen = active ? &uvmpd_reclaim_active_nodes :
	    &uvmpd_reclaim_inactive_nodes;
	*seen |= 1ULL << node->index;
	if (*seen == required) {
		if (active)
			uvmpd_reclaim_active++;
		else
			uvmpd_reclaim_inactive++;
		*seen = 0;
	}
	mtx_leave(&uvmpd_reclaim_lock);
}

/* A scan is complete only if it skipped no locked or busy pages. */
static void
uvmpd_scan_complete(struct uvmpd_scan_queue *queue,
    struct uvmpd_scan_state *scan)
{
	struct uvmpd_policy_round *round =
	    uvmpd_policy_for(queue, scan->node->index);

	MUTEX_ASSERT_LOCKED(&scan->node->lock);
	if (queue->reported)
		return;
	queue->reported = 1;
	if (round != NULL &&
	    queue->policy_generation == round->generation)
		round->completed |= 1ULL << scan->node->index;
	if (queue->policy_skipped)
		return;
	if (queue->blocked)
		return;
	if (queue == &uvmpd_active_queue[scan->node->index])
		uvmpd_reclaim_record(scan->node, 1);
	else if (queue == &uvmpd_inactive_queue[scan->node->index])
		queue->pending = 1;
}

/* The caller has counted every physical free from this node's scan. */
static void
uvmpd_scan_publish(struct uvm_pageq_node *node)
{
	struct uvmpd_scan_queue *queue = &uvmpd_inactive_queue[node->index];

	MUTEX_ASSERT_LOCKED(&node->lock);

	if (queue->pending) {
		queue->pending = 0;
		uvmpd_reclaim_record(node, 0);
	}
}

/*
 * The marker stays before the candidate until selection. If the budget expires,
 * the next pass can resume here.
 */
static struct vm_page *
uvmpd_scan_select(struct pglist *pglst, struct vm_page *p,
    struct vm_page *iter, struct uvmpd_scan_state *scan)
{
	struct vm_page *next;

	MUTEX_ASSERT_LOCKED(&scan->node->lock);

	if (p == NULL)
		return NULL;

	for (next = TAILQ_NEXT(iter, pageq);
	    next != NULL && (next->pg_flags & PQ_ITER);
	    next = TAILQ_NEXT(next, pageq)) {
		if (next == scan->end)
			return NULL;
	}
	return next;
}

static struct vm_page *
uvmpd_scan_start(struct pglist *pglst, struct uvmpd_scan_queue *queue,
    struct uvmpd_scan_state *scan)
{
	struct vm_page *p;
	struct uvmpd_policy_round *round =
	    uvmpd_policy_for(queue, scan->node->index);

	MUTEX_ASSERT_LOCKED(&scan->node->lock);

	scan->end = &queue->end;
	if (round != NULL && queue->linked &&
	    queue->policy_generation != round->generation) {
		TAILQ_REMOVE(pglst, &queue->iter, pageq);
		TAILQ_REMOVE(pglst, &queue->end, pageq);
		queue->linked = 0;
	}
	if (queue->linked) {
		p = uvmpd_scan_select(pglst, &queue->iter, &queue->iter, scan);
		if (p != NULL)
			return p;
		uvmpd_scan_complete(queue, scan);
		/* The fixed round is over. Include newly appended pages now. */
		TAILQ_REMOVE(pglst, &queue->iter, pageq);
		TAILQ_REMOVE(pglst, &queue->end, pageq);
	} else {
		queue->iter.pg_flags = PQ_ITER;
		queue->end.pg_flags = PQ_ITER;
		queue->iter.offset = scan->node->index;
		queue->end.offset = scan->node->index;
		queue->linked = 1;
	}

	queue->blocked = queue->reported = 0;
	queue->policy_skipped = 0;
	if (round != NULL)
		queue->policy_generation = round->generation;
	TAILQ_INSERT_HEAD(pglst, &queue->iter, pageq);
	TAILQ_INSERT_TAIL(pglst, &queue->end, pageq);
	return uvmpd_scan_select(pglst, &queue->iter, &queue->iter, scan);
}

/* Every attempt counts, including a recheck after taking the kernel lock. */
static int
uvmpd_scan_admit(struct pglist *pglst, struct vm_page *p,
    struct vm_page *iter, struct uvmpd_scan_state *scan)
{
	MUTEX_ASSERT_LOCKED(&scan->node->lock);

	if (scan->attempts == scan->budget) {
		return 0;
	}
	scan->attempts++;

	TAILQ_REMOVE(pglst, iter, pageq);
	TAILQ_INSERT_AFTER(pglst, p, iter, pageq);
	return 1;
}

/*
 * Acquire the kernel lock for one pager/swap operation, never while holding
 * the page queue or a page lock. Leave the iterator before the candidate and
 * reselect after locking: another CPU may have freed or moved the page
 * meanwhile. The caller must recheck the page lock, busy state and backing
 * on the result.
 */
static struct vm_page *
uvmpd_scan_kernel(struct pglist *pglst, struct vm_page *p,
    struct vm_page *iter, struct uvmpd_scan_state *scan)
{
	MUTEX_ASSERT_LOCKED(&scan->node->lock);
	KASSERT(!scan->kernel);

	TAILQ_REMOVE(pglst, iter, pageq);
	TAILQ_INSERT_BEFORE(p, iter, pageq);
	uvm_pageq_unlock(scan->node);

	KERNEL_LOCK();
	scan->kernel = 1;
	uvm_pageq_lock(scan->node);
	return uvmpd_scan_select(pglst, iter, iter, scan);
}

/*
 * No anon or object lock remains held between candidates or at the end of a
 * pass.
 */
static void
uvmpd_scan_unlock(struct uvmpd_scan_state *scan)
{
	MUTEX_ASSERT_LOCKED(&scan->node->lock);

	if (!scan->kernel)
		return;

	uvm_pageq_unlock(scan->node);
	scan->kernel = 0;
	KERNEL_UNLOCK();
	uvm_pageq_lock(scan->node);
}

/*
 * Scan without the kernel lock. Limit time under the queue lock when many
 * candidates are busy or locked. Select the next page only after relocking.
 * The iterator remains linked across the service point. The fixed end marker
 * bounds rotation without retaining an unlocked candidate pointer.
 */
static struct vm_page *
uvmpd_scan_next(struct pglist *pglst, struct vm_page *p, struct vm_page *iter,
    struct uvmpd_scan_state *scan)
{
	uvmpd_scan_unlock(scan);
	if (++scan->visits == UVMPD_SCAN_SLICE || scan->service) {
		uvm_pageq_unlock(scan->node);
		if (scan->service)
			yield();
		else
			sched_pause(yield);
		uvm_pageq_lock(scan->node);
		scan->visits = 0;
		scan->service = 0;
	}

	return uvmpd_scan_select(pglst, p, iter, scan);
}

/* The page queue and this page's anon or object are write-locked. */
static int
uvmpd_clean_eligible(struct vm_page *pg, struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	unsigned int required = PG_TABLED|PG_CLEAN|PG_FILECACHE|PQ_INACTIVE;

	MUTEX_ASSERT_LOCKED(&uvm_pageq_nodeof(pg)->lock);
	KASSERT(uobj != NULL && rw_write_held(uobj->vmobjlock));
	if (pg->uobject != uobj || !UVM_OBJ_IS_VNODE(uobj) ||
	    (pg->pg_flags & required) != required || pg->wire_count != 0 ||
	    (pg->pg_flags & (PG_BUSY|PG_FAKE|PG_RELEASED|PG_DEV|
	    PG_DIRTYCHARGED|PG_WRITEGRANTED|PQ_SWAPBACKED|PQ_ACTIVE|PQ_ITER)))
		return 0;
	/*
	 * This uses the same resize range as the dirty scanner. Growth leaves
	 * the barrier at LLONG_MAX and marks new or relocating pages busy.
	 * Existing clean pages can still be reclaimed in batches. Shrink
	 * excludes the affected suffix. The object lock keeps size and barrier
	 * stable.
	 */
	return (uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_PC|
	    UVM_VNODE_BLOCKED)) == (UVM_VNODE_VALID|UVM_VNODE_PC) &&
	    pg->offset < uvn->u_size &&
	    !uvm_pc_page_blocked(uvn, pg->offset);
}

/*
 * Reclaim a bounded run of consecutive clean pages from one object. Count
 * every candidate against the scan and service budgets. Leave the iterator
 * before the first marker or ineligible page. Hold the object lock while
 * unlinking pages under the queue mutex. Drop the queue mutex before pmap
 * operations, removing pages from the object, and returning memory. Finish
 * all detached pages before releasing the object lock. Drop the lock before
 * scan_next yields. Carry no page pointer, swap work or kernel lock across
 * that interval.
 */
static int
uvmpd_scan_clean(struct pglist *pglst, struct vm_page *p,
    struct vm_page *iter, struct uvm_object *uobj,
    struct uvmpd_scan_state *scan, int shortage)
{
	struct vm_page *freepages[UVMPD_CLEAN_BATCH];
	int nfree = 0, freed = 0, examined = 0, i;

	MUTEX_ASSERT_LOCKED(&scan->node->lock);
	if (pmap_mpsafe_io_copy())
		KERNEL_ASSERT_UNLOCKED();
	else
		/* The page daemon already holds the kernel lock. */
		KERNEL_ASSERT_LOCKED();
	KASSERT(!scan->kernel && uvmpd_clean_eligible(p, uobj));

	for (;;) {
		if (!uvmpd_policy_allow(p, nfree, scan))
			break;
		if (++examined == UVMPD_CLEAN_BATCH ||
		    scan->visits + 1 == UVMPD_SCAN_SLICE)
			scan->service = 1;
		KASSERT(examined <= UVMPD_CLEAN_BATCH);
		uvm_pageq_unlock(scan->node);
		if (uvm_page_referenced(p, 1) || pmap_is_referenced(p)) {
			uvm_pageactivate(p);
			uvm_pageq_lock(scan->node);
			atomic_inc_int(&uvmexp.pdreact);
			break;
		}
		pmap_page_protect(p, PROT_NONE);
		uvm_pageq_lock(scan->node);
		atomic_inc_int(&uvmexp.pdobscan);
		uvm_pagedequeue(p);
		KASSERT(nfree < nitems(freepages));
		freepages[nfree++] = p;

		if (scan->service)
			break;
		if (nfree >= shortage ||
		    uvmpd_expected_pages() >= shortage - nfree ||
		    scan->attempts == scan->budget)
			break;
		p = TAILQ_NEXT(iter, pageq);
		if (p == NULL || (p->pg_flags & PQ_ITER) ||
		    !uvmpd_clean_eligible(p, uobj))
			break;
		if (!uvmpd_scan_admit(pglst, p, iter, scan))
			break;
		/*
		 * scan_next counts the last candidate after dropping its
		 * lock.
		 */
		scan->visits++;
		atomic_inc_int(&uvmexp.pdscans);
	}

	if (nfree != 0) {
		/*
		 * The mappings have been removed and the pages are off the
		 * queues. Their common anon or object lock stays held while
		 * pageclean removes tree entries and resident charges and
		 * pagefree may drain a CPU magazine into the physical
		 * allocator. Neither operation holds the page queue lock. No
		 * page pointer survives free. Only then can the caller count
		 * freed pages as allocator progress, unlock the object or anon,
		 * or wake a waiter.
		 */
		uvm_pageq_unlock(scan->node);
		KASSERT(rw_write_held(uobj->vmobjlock));
		for (i = 0; i < nfree; i++) {
			KASSERT(freepages[i]->uobject == uobj);
			KASSERT((freepages[i]->pg_flags &
			    (PQ_ACTIVE|PQ_INACTIVE)) == 0);
			uvm_pc_reclaimed(freepages[i]);
			uvm_reclaim_take(uvm_page_classify(freepages[i]), 1);
			freed += uvm_pagefree(freepages[i]);
		}
		uvm_pageq_lock(scan->node);
	}
	return freed;
}

/*
 * Under low memory or a waiting physical allocation the page daemon first looks
 * for clean file pages it can free immediately. This can avoid writing
 * anonymous pages to swap. File-cache size does not trigger the scan. The
 * expected-page allowance matches the mixed scan. Only pages actually freed
 * reduce the shortage. A referenced page is reactivated.
 *
 * A separate cursor and fixed end let later scans pass busy or locked pages at
 * the front. The mixed scan still receives time for other objects, dirty pages
 * and constrained or fragmented allocations. The first probe receives one
 * slice. Only pages actually freed earn another slice, up to the shared pass
 * limit. Merely finding or reactivating a file page earns no more time. An
 * ineligible prefix therefore costs one slice and the next probe starts farther
 * along.
 *
 * No copy buffer is allocated or waited for. No private object or page
 * reference survives return. The caller holds the page queue lock on entry and
 * return under the pagedaemon's pmap rules.
 */
static int
uvmpd_scan_cache(struct uvm_pageq_node *node, int shortage)
{
	struct uvmpd_scan_state scan = { .node = node,
	    .budget = uvmpd_scan_budget(node) };
	struct pglist *pglst = &node->inactive;
	struct vm_page *p, *iter = &uvmpd_clean_queue[node->index].iter;
	struct uvm_object *uobj;
	struct rwlock *slock;
	unsigned int limit = MIN(UVMPD_SCAN_SLICE, scan.budget);
	int freed = 0, n;

	MUTEX_ASSERT_LOCKED(&node->lock);
	p = uvmpd_scan_start(pglst, &uvmpd_clean_queue[node->index], &scan);
	for (; p != NULL && uvmpd_expected_pages() < shortage - freed;
	    p = uvmpd_scan_next(pglst, p, iter, &scan)) {
		if (scan.attempts == limit) {

			break;
		}
		if (!uvmpd_scan_admit(pglst, p, iter, &scan))
			break;
		atomic_inc_int(&uvmexp.pdscans);
		if ((p->pg_flags & PG_FILECACHE) == 0 ||
		    p->uobject == NULL)
			continue;
		slock = uvmpd_trylockowner(p);
		if (slock == NULL) {

			continue;
		}
		uobj = p->uobject;
		if (uvmpd_clean_eligible(p, uobj)) {
			n = uvmpd_scan_clean(pglst, p, iter, uobj, &scan,
			    shortage - freed);
			freed += n;
			if (n != 0)
				limit = MIN(scan.budget,
				    scan.attempts + UVMPD_SCAN_SLICE);
		}
		rw_exit(slock);
		p = iter;
	}
	return freed;
}
#else
#define uvmpd_scan_next(pglst, p, iter, scan) \
	uvmpd_iterator((pglst), (p), (iter))
#endif

/*
 * uvmpd_scan_inactive scans the locked inactive queue for pages to clean or
 * free to meet the free-page target. It also builds swap-backed clusters. The
 * return value counts freed pages. full records a full UPC writeback queue.
 */
int
uvmpd_scan_inactive(struct uvm_pageq_node *node, int shortage,
    unsigned int *full)
{
	struct pglist *pglst = &node->inactive;
	int result, freed = 0;
	struct vm_page *p, *iter;
	struct uvm_object *uobj;
	struct vm_page *pps[SWCLUSTPAGES], **ppsp;
	int npages;
#ifdef UPC
	int pageout_accounted;
	struct uvmpd_scan_state scan = { .node = node,
	    .budget = uvmpd_scan_budget(node),
	    .policy = &uvmpd_inactive_queue[node->index] };
#else
	struct vm_page localiter = { .pg_flags = PQ_ITER };
#endif
	struct swapcluster swc;
	struct rwlock *slock;
	struct vm_anon *anon;
	boolean_t swap_backed;
	int dirtyreacts, swap_busy = 0;
#ifdef UPC
	int pgclass;
#endif

	/*
	 * swslot is non-zero if we are building a swap cluster.  we want
	 * to stay in the loop while we have a page to scan or we have
	 * a swap-cluster to build.
	 */
	swapcluster_init(&swc);
	dirtyreacts = 0;
	*full = 0;

#ifdef UPC
	iter = &uvmpd_inactive_queue[node->index].iter;
	p = uvmpd_scan_start(pglst, &uvmpd_inactive_queue[node->index], &scan);
#else
	localiter.offset = node->index;
	iter = &localiter;
	p = TAILQ_FIRST(pglst);
	while (p != NULL && (p->pg_flags & PQ_ITER))
		p = TAILQ_NEXT(p, pageq);
#endif
	if (p == NULL) {
#ifdef UPC
		uvmpd_scan_complete(&uvmpd_inactive_queue[node->index], &scan);
#endif
		return 0;
	}

#ifndef UPC
	/* Insert iterator. */
	TAILQ_INSERT_AFTER(pglst, p, iter, pageq);
#endif
	for (; p != NULL; p = uvmpd_scan_next(pglst, p, iter, &scan)) {
#ifdef UPC
retry:
#endif
		/*
		 * see if we've met our target
		 */
		if (uvmpd_expected_pages() + swapcluster_nused(&swc) >=
		    (shortage - freed) ||
		    (dirtyreacts >= UVMPD_NUMDIRTYREACTS
#ifdef UPC
		    && !uvmpd_fault_pressure()
#endif
		    )) {
			break;
		}
#ifdef UPC
		if (!uvmpd_scan_admit(pglst, p, iter, &scan))
			break;
#endif
		/*
		 * we are below target and have a new page to consider.
		 */
		atomic_inc_int(&uvmexp.pdscans);

		anon = p->uanon;
		uobj = p->uobject;

		/*
		 * first we attempt to lock the object that this page
		 * belongs to.  if our attempt fails we skip on to
		 * the next page (no harm done).  it is important to
		 * "try" locking the object as we are locking in the
		 * wrong order (pageq -> object) and we don't want to
		 * deadlock.
		 */
		slock = uvmpd_trylockowner(p);
		if (slock == NULL) {
#ifdef UPC
			uvmpd_inactive_queue[node->index].blocked = 1;

#endif
			continue;
		}

		if (p->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			rw_exit(slock);
			atomic_inc_int(&uvmexp.pdbusy);
#ifdef UPC
			uvmpd_inactive_queue[node->index].blocked = 1;

#endif
			continue;
		}

#ifdef UPC
		if (!uvmpd_policy_allow(p, swapcluster_nused(&swc), &scan)) {
			rw_exit(slock);
			continue;
		}

			/*
			 * The batch can include only clean file pages when no
			 * local swap work is pending.
			 */
			if (!scan.kernel && swc.swc_slot == 0 && uobj != NULL &&
			    uvmpd_clean_eligible(p, uobj)) {
				freed += uvmpd_scan_clean(pglst, p, iter, uobj, &scan,
				    shortage - freed);
				rw_exit(slock);
				/*
				 * Only the linked cursor may survive a service
				 * point.
				 */
				p = iter;
				continue;
			}

		/*
		 * A full lane cannot make this dirty page useful now. Keep
		 * searching for clean pages and other providers, without
		 * repeatedly doing pmap work or probing that same lane.
		 * Class lives in the map protected by the object lock, not
		 * pg_flags. Rotate refusals past the fixed round boundary.
		 * The common attempt budget also covers skipped locked or
		 * busy pages.
		 */
		if (!(p->pg_flags & PG_CLEAN) && uobj != NULL &&
		    UVM_OBJ_IS_VNODE(uobj) &&
		    (((struct uvm_vnode *)uobj)->u_flags & UVM_VNODE_PC) &&
		    !uvm_pc_reclaim_ready(p, &scan.full)) {

			TAILQ_REMOVE(pglst, p, pageq);
			TAILQ_INSERT_TAIL(pglst, p, pageq);
			rw_exit(slock);
			continue;
		}
#endif

		/*
		 * The page's anon or object write lock prevents reclaim and
		 * queue changes while pmap walks the mappings. The page queue
		 * lock at IPL_VM must be dropped first. The iterator stays
		 * linked and is advanced only after reacquiring that lock. Busy
		 * pages stay queued until their I/O completes.
		 */
		uvm_pageq_unlock(node);
		if (
#ifdef UPC
		    uobj != NULL && UVM_OBJ_IS_PC_BACKING(uobj) ?
		    uvm_pc_backing_page_referenced(p, 0) :
		    uvm_page_referenced(p, 1) ||
#endif
		    pmap_is_referenced(p)) {
			uvm_pageactivate(p);
			rw_exit(slock);
			uvm_pageq_lock(node);
			atomic_inc_int(&uvmexp.pdreact);
			continue;
		}
		uvm_pageq_lock(node);

		/* does the page belong to an object? */
		if (uobj != NULL) {
			atomic_inc_int(&uvmexp.pdobscan);
		} else {
			KASSERT(anon != NULL);
			atomic_inc_int(&uvmexp.pdanscan);
		}

		/*
		 * we now have the page queues locked.
		 * the page is not busy.   if the page is clean we
		 * can free it now and continue.
		 */
		if (p->pg_flags & PG_CLEAN) {
			if (p->pg_flags & PQ_SWAPBACKED) {
				/* this page now lives only in swap */
				atomic_inc_int(&uvmexp.swpgonly);
			}

			/* zap all mappings with pmap_page_protect... */
			uvm_pageq_unlock(node);
			pmap_page_protect(p, PROT_NONE);
			uvm_pageq_lock(node);
			/* dequeue first to prevent lock recursion */
			if (p->pg_flags & (PQ_ACTIVE|PQ_INACTIVE))
				uvm_pagedequeue(p);
			uvm_pageq_unlock(node);
#ifdef UPC
			uvm_pc_reclaimed(p);
			uvm_reclaim_take(uvm_page_classify(p), 1);
#endif
			freed += uvm_pagefree(p);
			uvm_pageq_lock(node);

			if (anon) {

				/*
				 * an anonymous page can only be clean
				 * if it has backing store assigned.
				 */

				KASSERT(anon->an_swslot != 0);

				/* remove from object */
				anon->an_page = NULL;
			}
			rw_exit(slock);
			continue;
		}

		/*
		 * this page is dirty, skip it if we'll have met our
		 * free target when all the current pageouts complete.
		 */
		if (uvmpd_expected_pages() > (shortage - freed)) {
			rw_exit(slock);
			continue;
		}

#ifdef UPC
		/*
		 * The classic pagers need a paging-map slot. UPC workers use
		 * a direct mapping or their preallocated image, so continue
		 * scanning for those pages even when all psegs are occupied.
		 */
		if (uvm_pseg_reserve_available() < 1 &&
		    (uobj == NULL || !UVM_OBJ_IS_VNODE(uobj) ||
		    ((((struct uvm_vnode *)uobj)->u_flags & UVM_VNODE_PC) == 0))) {
			rw_exit(slock);
			atomic_inc_int(&uvmexp.swpskip);
			continue;
		}

#else
		/* No reserved pseg means a swap cluster cannot be mapped. */
		if (uvm_pseg_reserve_available() < 1) {
			rw_exit(slock);
			atomic_inc_int(&uvmexp.swpskip);
			break;
		}
#endif

		/* Keep scanning for clean pages and file writeback. */
		if (swap_busy && (p->pg_flags & PQ_SWAPBACKED)) {
			rw_exit(slock);
			continue;
		}

		/*
		 * this page is dirty, but we can't page it out
		 * since all pages in swap are only in swap.
		 * reactivate it so that we eventually cycle
		 * all pages thru the inactive queue.
		 */
		if ((p->pg_flags & PQ_SWAPBACKED) && uvm_swapisfull()) {
			dirtyreacts++;
			uvm_pageq_unlock(node);
			uvm_pageactivate(p);
			rw_exit(slock);
			uvm_pageq_lock(node);
			continue;
		}

#ifdef UPC
		/*
		 * Slot allocation and pager callbacks require the kernel lock.
		 */
		if (!scan.kernel) {
			rw_exit(slock);
			p = uvmpd_scan_kernel(pglst, p, iter, &scan);
			if (p == NULL)
				break;
			goto retry;
		}
#endif

		/*
		 * if the page is swap-backed and dirty and swap space
		 * is full, free any swap allocated to the page
		 * so that other pages can be paged out.
		 */
		if ((p->pg_flags & PQ_SWAPBACKED) && uvm_swapisfilled())
			uvmpd_dropswap(p);

		/*
		 * the page we are looking at is dirty.   we must
		 * clean it before it can be freed.  to do this we
		 * first mark the page busy so that no one else will
		 * touch the page.   we write protect all the mappings
		 * of the page so that no one touches it while it is
		 * in I/O.  if the page is swap-backed we remove the
		 * mappings completely to prevent reading pages that
		 * are being encrypted.
		 */
		swap_backed = ((p->pg_flags & PQ_SWAPBACKED) != 0);
		uvm_page_busy_enter(p);
		UVM_PAGE_OWN(p, "scan_inactive");
		uvm_pageq_unlock(node);
		if (swap_backed)
			pmap_page_protect(p, PROT_NONE);
		else
			pmap_page_protect(p, PROT_READ);
		uvm_pageq_lock(node);
		atomic_inc_int(&uvmexp.pgswapout);

		/*
		 * for swap-backed pages we need to (re)allocate
		 * swap space.
		 */
		if (swap_backed) {
			/* free old swap slot (if any) */
			uvmpd_dropswap(p);

			/* start new cluster (if necessary) */
			if (swapcluster_allocslots(&swc)) {
				uvm_page_busy_leave(p, PG_BUSY);
				UVM_PAGE_OWN(p, NULL);
				dirtyreacts++;
				uvm_pageq_unlock(node);
				uvm_pageactivate(p);
				rw_exit(slock);
				uvm_pageq_lock(node);
				continue;
			}

			/* add block to cluster */
			if (swapcluster_add(&swc, p)) {
				uvm_page_busy_leave(p, PG_BUSY);
				UVM_PAGE_OWN(p, NULL);
				dirtyreacts++;
				uvm_pageq_unlock(node);
				uvm_pageactivate(p);
				rw_exit(slock);
				uvm_pageq_lock(node);
				continue;
			}
			rw_exit(slock);

			/* cluster not full yet? */
			if (swc.swc_nused < swc.swc_nallocated)
				continue;
		}

		/*
		 * now consider doing the pageout.
		 *
		 * for swap-backed pages, we do the pageout if we have either
		 * filled the cluster or run out of pages.
		 *
		 * for object pages, we always do the pageout.
		 */
		atomic_inc_int(&uvmexp.pdpageouts);
#ifdef UPC
		pageout_accounted = 0;
#endif
		if (swap_backed) {
			uvm_pageq_unlock(node);
			/* starting I/O now... set up for it */
			npages = swc.swc_nused;
#ifdef UPC
			pgclass = UVM_PAGE_ANON;
#endif
			result = swapcluster_flush(&swc);
			swap_busy = result == VM_PAGER_AGAIN;
		} else {
			/* normal object pageout */
			ppsp = pps;
#ifdef UPC
			npages = uvmpd_cluster_limit(p, nitems(pps),
			    swapcluster_nused(&swc),
			    uvmpd_policy_inactive.relaxed);
			/*
			 * UPC accounts for pending output before making the job
			 * runnable.
			 */
			pageout_accounted = UVM_OBJ_IS_VNODE(uobj) &&
			    (((struct uvm_vnode *)uobj)->u_flags & UVM_VNODE_PC);
#else
			npages = nitems(pps);
#endif

			/*
			 * uvm_pager_put() will call the object's "make put
			 * cluster" function to build a cluster on our behalf.
			 * we pass the PGO_PDFREECLUST flag to uvm_pager_put()
			 * to instruct it to free the cluster pages for us on
			 * a successful I/O (it always does this for un-
			 * successful I/O requests).  this allows us to do
			 * clustered pageout without having to deal with
			 * cluster pages at this level.
			 */
#ifdef UPC
			pgclass = uvm_page_classify(p);
#endif
			result = uvm_pager_put(uobj, p, &ppsp, &npages,
			    PGO_ALLPAGES|PGO_PDFREECLUST, 0, 0);
			rw_exit(slock);
		}
#ifdef UPC
		if (result == VM_PAGER_PEND)
			uvm_reclaim_take(pgclass, npages);
#endif

		uvm_pageq_lock(node);
		if (result == VM_PAGER_PEND) {
#ifdef UPC
			if (!pageout_accounted)
#endif
				atomic_add_int(&uvmexp.paging, npages);
			atomic_inc_int(&uvmexp.pdpending);
		}
	}
#ifdef UPC
	if (p == NULL)
		uvmpd_scan_complete(&uvmpd_inactive_queue[node->index], &scan);
	uvmpd_scan_unlock(&scan);
	*full = scan.full;
#else
	TAILQ_REMOVE(pglst, iter, pageq);
#endif

	/* final swap-backed clustered pageout */
	if (swc.swc_slot > 0) {
		uvm_pageq_unlock(node);
#ifdef UPC
		KERNEL_LOCK();
		scan.kernel = 1;
#endif
		npages = swc.swc_nused;
		result = swapcluster_flush(&swc);
#ifdef UPC
		if (result == VM_PAGER_PEND)
			uvm_reclaim_take(UVM_PAGE_ANON, npages);
#endif
		uvm_pageq_lock(node);
		if (result == VM_PAGER_PEND) {
			atomic_add_int(&uvmexp.paging, npages);
			atomic_inc_int(&uvmexp.pdpending);
		}
#ifdef UPC
		/*
		 * The pending count must be visible before the aiodone thread
		 * can run.
		 */
		uvmpd_scan_unlock(&scan);
#endif
	}

	return freed;
}

/*
 * uvmpd_scan tries to reach the free and inactive targets.  The dispatcher
 * locks one page queue node at a time.
 */

/*
 * The starting node rotates so that a shortage reaches every page queue.
 */
unsigned int
uvmpd_scan(int shortage, int inactive_shortage)
{
	static unsigned int first;
	struct uvm_pageq_node *node;
	unsigned int n, start = first, full = 0;
	int freed = atomic_load_sint(&uvmexp.pdfreed);

#ifdef UPC
	uvm_reclaim_update(uvmpd_expected_pages());
#endif
	atomic_inc_int(&uvmexp.pdrevs);
	first = (first + 1) % uvm_pageq_nnodes;
	for (n = 0; n < uvm_pageq_nnodes; n++) {
		node = &uvm_pageq_nodes[(start + n) % uvm_pageq_nnodes];
		uvm_pageq_lock(node);
		full |= uvmpd_scan_node(node, &shortage, &inactive_shortage);
		uvm_pageq_unlock(node);
	}
#ifdef UPC
	/* Do not wait on writeback while a policy pass still owes alternatives. */
	if (uvmpd_policy_inactive.skipped != 0)
		full = 0;
	uvmpd_policy_advance(&uvmpd_policy_inactive,
	    shortage > uvmpd_expected_pages());
	uvmpd_policy_advance(&uvmpd_policy_active, inactive_shortage > 0);
#endif
	return atomic_load_sint(&uvmexp.pdfreed) != freed ? 0 : full;
}

static unsigned int
uvmpd_scan_node(struct uvm_pageq_node *node, int *shortagep,
    int *inactive_shortagep)
{
	int shortage = *shortagep, inactive_shortage = *inactive_shortagep;
	int swap_shortage, pages_freed;
	unsigned int full;
	struct pglist *pglst = &node->active;
	struct vm_page *p, *iter;
	struct rwlock *slock;
#ifdef UPC
	struct uvmpd_scan_state scan = { .active = 1,
	    .node = node, .budget = uvmpd_scan_budget(node),
	    .policy = &uvmpd_active_queue[node->index] };
#else
	struct vm_page localiter = { .pg_flags = PQ_ITER };
#endif

	MUTEX_ASSERT_LOCKED(&node->lock);

	/*
	 * now we want to work on meeting our targets.   first we work on our
	 * free target by converting inactive pages into free pages.  then
	 * we work on meeting our inactive target by converting active pages
	 * to inactive ones.
	 */
#ifdef UPC
	/*
	 * A stream can replenish clean cache while a constrained or fragmented
	 * allocation remains unsatisfied by those frees.  Even when the stale
	 * numeric shortage was met, advance the mixed cursor periodically so
	 * such a stream cannot indefinitely exclude other page classes.
	 */
	if (shortage > 0 && !uvmpd_policy_inactive.relaxed &&
	    uvmpd_clean_passes[node->index] < UVMPD_CLEAN_PASSES)
		pages_freed = uvmpd_scan_cache(node, shortage);
	else
		pages_freed = 0;
	full = 0;
	if (pages_freed < shortage) {
		uvmpd_clean_passes[node->index] = 0;
		pages_freed += uvmpd_scan_inactive(node, shortage - pages_freed,
		    &full);
	} else if (shortage > 0)
		uvmpd_clean_passes[node->index]++;
#else
	pages_freed = uvmpd_scan_inactive(node, shortage, &full);
#endif
	atomic_add_int(&uvmexp.pdfreed, pages_freed);
#ifdef UPC
	uvmpd_scan_publish(node);
#endif
	shortage -= pages_freed;
	*shortagep = shortage;
#ifdef UPC
	/* A productive pass need not wait for the lanes it skipped. */
	if (pages_freed != 0)
		full = 0;
#endif
	/*
	 * A full writeback queue still permits aging active pages.  Its device
	 * may need memory that is on the active list.  UPC scanning runs
	 * without the kernel lock, allowing queued jobs to proceed.
	 */

	/*
	 * we have done the scan to get free pages.   now we work on meeting
	 * our inactive target.
	 *
	 * detect if we're not going to be able to page anything out
	 * until we free some swap resources from active pages.
	 */
	swap_shortage = 0;
	if ((shortage > 0) && uvm_swapisfilled() && !uvm_swapisfull() &&
	    pages_freed == 0) {
		swap_shortage = shortage;
	}

#ifdef UPC
	iter = &uvmpd_active_queue[node->index].iter;
	p = uvmpd_scan_start(pglst, &uvmpd_active_queue[node->index], &scan);
#else
	localiter.offset = node->index;
	iter = &localiter;
	p = TAILQ_FIRST(pglst);
	while (p != NULL && (p->pg_flags & PQ_ITER))
		p = TAILQ_NEXT(p, pageq);
#endif
	if (p == NULL) {
#ifdef UPC
		uvmpd_scan_complete(&uvmpd_active_queue[node->index], &scan);
#endif
		return full;
	}

#ifndef UPC
	/* Insert iterator. */
	TAILQ_INSERT_AFTER(pglst, p, iter, pageq);
#endif
	for (; p != NULL && (inactive_shortage > 0 || swap_shortage > 0);
	     p = uvmpd_scan_next(pglst, p, iter, &scan)) {
#ifdef UPC
retry:
		if (!uvmpd_scan_admit(pglst, p, iter, &scan))
			break;
		if (p->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			uvmpd_active_queue[node->index].blocked = 1;

			continue;
		}
#else
		if (p->pg_flags & PG_BUSY) {
			continue;
		}
#endif

		/*
		 * lock the page's owner.
		 */
		slock = uvmpd_trylockowner(p);
		if (slock == NULL) {
#ifdef UPC
			uvmpd_active_queue[node->index].blocked = 1;

#endif
			continue;
		}

		/*
		 * skip this page if it's busy.
		 */
#ifdef UPC
		if ((p->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) != 0) {
			rw_exit(slock);
			uvmpd_active_queue[node->index].blocked = 1;

			continue;
		}
#else
		if ((p->pg_flags & PG_BUSY) != 0) {
			rw_exit(slock);
			continue;
		}
#endif

		/*
		 * if there's a shortage of swap, free any swap allocated
		 * to this page so that other pages can be paged out.
		 */
		if (swap_shortage > 0) {
#ifdef UPC
			/*
			 * uvm_swap_free also serializes encryption-key state.
			 */
			if ((p->pg_flags & PQ_SWAPBACKED) && !scan.kernel) {
				rw_exit(slock);
				p = uvmpd_scan_kernel(pglst, p, iter, &scan);
				if (p == NULL)
					break;
				goto retry;
			}
#endif
			if (uvmpd_dropswap(p)) {
				atomic_clearbits_int(&p->pg_flags, PG_CLEAN);
				swap_shortage--;
			}
		}

		/*
		 * deactivate this page if there's a shortage of
		 * inactive pages.
		 */
		if (inactive_shortage > 0) {
#ifdef UPC
			if (!uvmpd_policy_allow(p, 0, &scan)) {
				rw_exit(slock);
				continue;
			}
#endif
			uvm_pageq_unlock(node);
			uvm_pagedeactivate(p);
			uvm_pageq_lock(node);
			atomic_inc_int(&uvmexp.pddeact);
			inactive_shortage--;
			*inactive_shortagep = inactive_shortage;
		}

		/*
		 * we're done with this page.
		 */
		rw_exit(slock);
	}
#ifdef UPC
	if (p == NULL)
		uvmpd_scan_complete(&uvmpd_active_queue[node->index], &scan);
	uvmpd_scan_unlock(&scan);
#else
	TAILQ_REMOVE(pglst, iter, pageq);
#endif
	return full;
}

#ifdef HIBERNATE

/*
 * uvmpd_drop: drop clean pages from list
 */
void
uvmpd_drop(struct uvm_pageq_node *node, struct pglist *pglst)
{
	struct vm_page iter = { .pg_flags = PQ_ITER };
	struct vm_page *p;
	struct uvm_object *uobj;
	struct rwlock *slock;

	iter.offset = node->index;
	uvm_pageq_lock(node);
	TAILQ_INSERT_HEAD(pglst, &iter, pageq);
	while ((p = TAILQ_NEXT(&iter, pageq)) != NULL) {
		TAILQ_REMOVE(pglst, &iter, pageq);
		TAILQ_INSERT_AFTER(pglst, p, &iter, pageq);
		if (p->pg_flags & (PQ_ITER|PQ_ANON|PG_BUSY|PG_WRITEIMAGE) ||
		    p->uobject == NULL || !(p->pg_flags & PG_CLEAN))
			continue;
		slock = uvmpd_trylockowner(p);
		if (slock == NULL)
			continue;
		uobj = p->uobject;
		if ((p->pg_flags & (PG_CLEAN|PG_BUSY|PG_WRITEIMAGE)) != PG_CLEAN ||
		    p->wire_count != 0) {
			rw_exit(slock);
			continue;
		}
		if (p->pg_flags & PQ_SWAPBACKED)
			atomic_inc_int(&uvmexp.swpgonly);
		uvm_pageq_unlock(node);
		pmap_page_protect(p, PROT_NONE);
		uvm_pageq_lock(node);
		uvm_pagedequeue(p);
		uvm_pageq_unlock(node);
		KASSERT(p->uobject == uobj);
#ifdef UPC
		uvm_pc_reclaimed(p);
#endif
		uvm_pagefree(p);
		rw_exit(slock);
		uvm_pageq_lock(node);
	}
	TAILQ_REMOVE(pglst, &iter, pageq);
	uvm_pageq_unlock(node);
}

void
uvmpd_hibernate(void)
{
	struct uvm_pageq_node *node;
	unsigned int n;

	for (n = 0; n < uvm_pageq_nnodes; n++) {
		node = &uvm_pageq_nodes[n];
		uvmpd_drop(node, &node->inactive);
		uvmpd_drop(node, &node->active);
	}
}

#endif
