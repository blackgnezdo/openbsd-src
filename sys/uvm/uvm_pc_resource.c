/*
 * Copyright (c) 2026 Chris Cappuccio
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Accounting for file-page resources and updates.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/mutex.h>
#include <sys/malloc.h>
#include <sys/smr.h>
#include <sys/percpu.h>
#include <sys/atomic.h>
#include <sys/vnode.h>
#include <sys/specdev.h>
#include <sys/uio.h>
#include <machine/atomic.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#include <uvm/uvm_pc_trace.h>

/*
 * A writable PTE keeps its page charged until write access is revoked and the
 * page is cleaned. Wired pages remain charged but are excluded from the
 * pageable allowance. The object lock protects page flags and dirty queues.
 * Atomic counters cover total, pageable and device charges. The dirty mutex
 * protects sleepers, device registration and completion-rate updates.
 *
 * Buffered writes may exceed a sampled allowance after entering v_iolock.
 * User faults reserve space with compare-and-swap before granting a writable
 * PTE. A failed reservation changes no page state.
 *
 * Device pointers and list traversal use SMR. A waiter keeps its record until
 * it returns, even after the last mount has removed the device pointer.
 */
/*
 * Locks used to protect struct members:
 *	D	dirty_pages_mtx (rates and references may be sampled)
 *	a	atomic operations
 *	s	SMR
 */
struct uvm_pc_budget {
	SMR_SLIST_ENTRY(uvm_pc_budget) ub_link;	/* [D,s] device list */
	struct smr_entry ub_smr;	/* [s] delayed free */
	/* [a] pageable charges and throttle bit */
	unsigned long ub_pages;
	unsigned long ub_recent;	/* [D] decaying output bytes */
	unsigned int ub_ticks;		/* [D] hardclock count for rate decay */
	unsigned int ub_refs;		/* [D] mounted filesystems */
	unsigned int ub_waiters;	/* [D] threads waiting for space */
};

/* The high bit is outside the maximum managed-page count. */
#define UPC_DIRTY_THROTTLED	(ULONG_MAX - (ULONG_MAX >> 1))
#define UPC_DIRTY_COUNT		(ULONG_MAX >> 1)
CTASSERT(UPC_DIRTY_COUNT >= INT_MAX);

static struct mutex dirty_pages_mtx = MUTEX_INITIALIZER(IPL_VM);
static unsigned long upc_dirty_pages;
static unsigned int upc_dirty_waiters;
static unsigned int upc_dirty_event;
static SMR_SLIST_HEAD(, uvm_pc_budget) upc_dirty_devices =
    SMR_SLIST_HEAD_INITIALIZER(upc_dirty_devices);

static unsigned long
upc_dirty_used(unsigned long *counter)
{
	return atomic_load_long(counter) & UPC_DIRTY_COUNT;
}

/* Keep the count and its high-to-low state in the same atomic word. */
static unsigned long
upc_dirty_state(unsigned long *counter, unsigned long high, unsigned long low)
{
	unsigned long old, state, pages, actual;

	old = atomic_load_long(counter);
	for (;;) {
		pages = old & UPC_DIRTY_COUNT;
		state = old;
		if (pages >= high)
			state |= UPC_DIRTY_THROTTLED;
		else if (pages <= low)
			state &= ~UPC_DIRTY_THROTTLED;
		if (state == old)
			return state;
		actual = atomic_cas_ulong(counter, old, state);
		if (actual == old)
			return state;
		old = actual;
	}
}

static void
upc_dirty_device_free(void *arg)
{
	struct uvm_pc_budget *budget = arg;

	free(budget, M_DEVBUF, sizeof(*budget));
}

/* Mount setup runs before file vnodes can acquire device charges. */
void
uvm_pc_dirty_device_register(struct vnode *devvp)
{
	struct uvm_pc_budget *budget, *new;

	KERNEL_ASSERT_LOCKED();

	new = malloc(sizeof(*new), M_DEVBUF, M_WAITOK | M_ZERO);
	smr_init(&new->ub_smr);
	new->ub_refs = 1;
	new->ub_ticks = READ_ONCE(ticks);

	mtx_enter(&dirty_pages_mtx);
	budget = SMR_PTR_GET_LOCKED(&devvp->v_dirty_budget);
	if (budget != NULL) {
		KASSERT(budget->ub_refs != 0 && budget->ub_refs != UINT_MAX);
		WRITE_ONCE(budget->ub_refs, budget->ub_refs + 1);
	} else {
		SMR_SLIST_INSERT_HEAD_LOCKED(&upc_dirty_devices, new, ub_link);
		SMR_PTR_SET_LOCKED(&devvp->v_dirty_budget, new);
		new = NULL;
	}
	mtx_leave(&dirty_pages_mtx);

	if (new != NULL)
		free(new, M_DEVBUF, sizeof(*new));
}

/* File-vnode and device-I/O drains precede the final mount release. */
void
uvm_pc_dirty_device_unregister(struct vnode *devvp)
{
	struct uvm_pc_budget *budget;
	int release;

	KERNEL_ASSERT_LOCKED();
	mtx_enter(&dirty_pages_mtx);
	budget = SMR_PTR_GET_LOCKED(&devvp->v_dirty_budget);
	KASSERT(budget != NULL && budget->ub_refs != 0);
	WRITE_ONCE(budget->ub_refs, budget->ub_refs - 1);
	if (budget->ub_refs != 0) {
		mtx_leave(&dirty_pages_mtx);
		return;
	}
	KASSERT(upc_dirty_used(&budget->ub_pages) == 0);
	SMR_SLIST_REMOVE_LOCKED(&upc_dirty_devices, budget, uvm_pc_budget,
	    ub_link);
	SMR_PTR_SET_LOCKED(&devvp->v_dirty_budget, NULL);
	release = budget->ub_waiters == 0;
	if (!release)
		wakeup(&upc_dirty_event);
	mtx_leave(&dirty_pages_mtx);
	if (release)
		smr_call(&budget->ub_smr, upc_dirty_device_free, budget);
}

/*
 * Free/active/inactive pages exclude wired and off-queue kernel allocations.
 * Leave the free target/kernel reserve out and use a fifth of the remainder.
 * Counters are sampled separately, so bound their sum by managed memory.
 * The two-window progress floor is an allowance, not a physical reservation.
 */
static unsigned long
upc_dirty_high(void)
{
	uint64_t available;
	unsigned long pages, reserve;

	available = (uint64_t)(u_int)READ_ONCE(uvmexp.free) +
	    (u_int)READ_ONCE(uvmexp.active) + (u_int)READ_ONCE(uvmexp.inactive);
	pages = MIN(available, (u_int)uvmexp.npages);
	reserve = MAX(uvmexp.freetarg, uvmexp.reserve_kernel);
	pages -= MIN(pages, reserve);
	return MAX(pages / 5, 2UL * atop(MAXBSIZE));
}

/* Rate samples use native words so readers cannot observe a torn value. */
static unsigned long
upc_dirty_recent(struct uvm_pc_budget *budget, unsigned int now)
{
	unsigned int periods = (now - READ_ONCE(budget->ub_ticks)) / hz;
	unsigned long recent = READ_ONCE(budget->ub_recent);

	return periods >= sizeof(recent) * NBBY ? 0 : recent >> periods;
}

/*
 * A quarter remains for arriving devices. The remaining pages have an equal
 * minimum plus a share proportional to recent successful output. Only devices
 * with pageable charges, and the device being checked, enter the sample.
 * Device records remain readable through the SMR section without vnode holds.
 */
static unsigned long
upc_dirty_share(struct uvm_pc_budget *target, unsigned long high)
{
	struct uvm_pc_budget *budget;
	uint64_t completions, weight, sample;
	unsigned long pool, base, share;
	unsigned int devices = 1, now = READ_ONCE(ticks);

	KASSERT(target != NULL);
	completions = weight = upc_dirty_recent(target, now);
	smr_read_enter();
	SMR_SLIST_FOREACH(budget, &upc_dirty_devices, ub_link) {
		if (budget == target || upc_dirty_used(&budget->ub_pages) == 0)
			continue;
		sample = upc_dirty_recent(budget, now);
		completions += MIN(sample, UINT64_MAX - completions);
		devices++;
	}
	smr_read_leave();
	KASSERT(devices != 0);
	pool = high - high / 4;
	base = pool / 4;
	if (completions == 0)
		share = pool / devices;
	else {
		while (completions > UINT_MAX) {
			completions >>= 1;
			weight >>= 1;
		}
		share = base / devices +
		    (uint64_t)(pool - base) * weight / completions;
	}
	return MAX(share, 1UL);
}

unsigned long
uvm_pc_dirty_limit(struct vnode *devvp)
{
	struct uvm_pc_budget *budget;
	unsigned long limit = 0;

	KASSERT(devvp != NULL);
	smr_read_enter();
	budget = SMR_PTR_GET(&devvp->v_dirty_budget);
	if (budget != NULL && READ_ONCE(budget->ub_refs) != 0)
		limit = upc_dirty_share(budget, upc_dirty_high());
	smr_read_leave();
	return limit;
}

/* A buffered write may proceed from a sample below both low watermarks. */
static int
upc_dirty_low(struct uvm_pc_budget *budget, unsigned long pages)
{
	unsigned long high, low, used;

	if (budget == NULL || READ_ONCE(budget->ub_refs) == 0)
		return 0;
	high = upc_dirty_high();
	low = high - high / 8;
	used = upc_dirty_state(&upc_dirty_pages, high, low);
	if ((used & UPC_DIRTY_THROTTLED) || used > low || pages > low - used)
		return 0;
	high = upc_dirty_share(budget, high);
	low = high - high / 4;
	used = upc_dirty_state(&budget->ub_pages, high, low);
	return !(used & UPC_DIRTY_THROTTLED) && used <= low &&
	    pages <= low - used;
}

int
uvm_pc_dirty_low(struct vnode *devvp, unsigned long pages)
{
	int low;

	if (devvp == NULL)
		return 0;
	smr_read_enter();
	low = upc_dirty_low(SMR_PTR_GET(&devvp->v_dirty_budget), pages);
	smr_read_leave();
	return low;
}

/* Each successful page image is credited once, never per physical extent. */
void
uvm_pc_dirty_completed(struct uvm_object *uobj, uint64_t bytes)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_budget *budget;
	unsigned long recent, add;
	unsigned int now;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (uvn->u_io_class != UVM_PC_IO_PHYSICAL || bytes == 0)
		return;
	KASSERT(uvn->u_wb_devvp != NULL);
	mtx_enter(&dirty_pages_mtx);
	budget = SMR_PTR_GET_LOCKED(&uvn->u_wb_devvp->v_dirty_budget);
	KASSERT(budget != NULL);
	now = READ_ONCE(ticks);
	recent = upc_dirty_recent(budget, now);
	add = MIN(bytes, ULONG_MAX - recent);
	WRITE_ONCE(budget->ub_recent, recent + add);
	WRITE_ONCE(budget->ub_ticks, now - (now - budget->ub_ticks) % hz);
	mtx_leave(&dirty_pages_mtx);
}

static unsigned long
upc_dirty_pressure(struct uvm_pc_budget *budget, unsigned long high)
{
	unsigned long share = high;

	(void)upc_dirty_state(&upc_dirty_pages, high, high - high / 8);
	if (budget != NULL) {
		share = upc_dirty_share(budget, high);
		(void)upc_dirty_state(&budget->ub_pages, share,
		    share - share / 4);
	}
	return share;
}

/* Pair the counter decrease with registration before a sleeper's last check. */
static void
upc_dirty_released(struct vnode *devvp)
{
	membar_sync();
	if (READ_ONCE(upc_dirty_waiters) == 0)
		return;

	mtx_enter(&dirty_pages_mtx);
	if (upc_dirty_waiters != 0) {
		(void)upc_dirty_pressure(devvp != NULL ?
		    SMR_PTR_GET_LOCKED(&devvp->v_dirty_budget) : NULL,
		    upc_dirty_high());
		wakeup(&upc_dirty_event);
	}
	mtx_leave(&dirty_pages_mtx);
}

/* Samples are individual native-word loads, not a transaction. */
static void
upc_device_trace(struct vnode *devvp, enum uvm_pc_trace event)
{
	struct uvm_pc_budget *budget;
	unsigned long pages;

	smr_read_enter();
	budget = SMR_PTR_GET(&devvp->v_dirty_budget);
	pages = budget != NULL ? upc_dirty_used(&budget->ub_pages) : 0;
	smr_read_leave();
	uvm_pc_trace(event, devvp->v_rdev, 0, pages,
	    atomic_load_int(&devvp->v_writeback_pages),
	    READ_ONCE(devvp->v_dirty_waits));
}

void
uvm_pc_writeback_enter(struct vnode *vp, voff_t off, unsigned int pages)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct vnode *devvp = uvn->u_wb_devvp;

	atomic_add_int(&uvmexp.filewriteback, pages);
	if (devvp != NULL) {
		atomic_add_int(&devvp->v_writeback_pages, pages);
		upc_device_trace(devvp, UVM_PC_TRACE_DEVICE);
	} else
		uvm_pc_domain_writeback(&uvn->u_obj, pages);
	uvm_pc_trace(UVM_PC_TRACE_SUBMIT,
	    devvp != NULL ? devvp->v_rdev : NODEV,
	    uvn->u_fileid, off, pages, 0);
}

/* May run at IPL_BIO before the collector finishes the logical output. */
void
uvm_pc_writeback_leave(struct vnode *vp, voff_t off, unsigned int pages,
    int error)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct vnode *devvp = uvn->u_wb_devvp;

	atomic_sub_int(&uvmexp.filewriteback, pages);
	if (devvp != NULL) {
		atomic_sub_int(&devvp->v_writeback_pages, pages);
		upc_device_trace(devvp, UVM_PC_TRACE_DEVICE);
	} else
		uvm_pc_domain_writeback(&uvn->u_obj, -(int)pages);
	uvm_pc_trace(UVM_PC_TRACE_COMPLETE,
	    devvp != NULL ? devvp->v_rdev : NODEV,
	    uvn->u_fileid, off, pages, error);
}

/* Count reclaim and reuse, not truncation or disposal of failed writes. */
void
uvm_pc_reclaimed(struct vm_page *pg)
{
	struct uvm_vnode *uvn;
	struct vnode *devvp;

	uvm_reclaim_evict(pg);
	if ((pg->pg_flags & PG_FILECACHE) == 0)
		return;
	KASSERT(pg->pg_flags & PG_CLEAN);
	uvn = (struct uvm_vnode *)pg->uobject;
	devvp = uvn->u_wb_devvp;
	counters_inc(uvmexp_counters, file_reclaimed);
	if (curproc == uvm.pagedaemon_proc)
		atomic_inc_int(&uvmexp.pdfilefreed);
	uvm_pc_trace(UVM_PC_TRACE_RECLAIM,
	    devvp != NULL ? devvp->v_rdev : NODEV,
	    uvn->u_fileid, pg->offset, 1, 0);
}

/* getnewvnode calls this after resetting a recycled vnode. */

void
uvm_pc_dirty_vnode_init(struct vnode *vp)
{
	KASSERT(SMR_PTR_GET_LOCKED(&vp->v_dirty_budget) == NULL);
	KASSERT(vp->v_wbjobs == 0);
	KASSERT(vp->v_writeback_pages == 0);

	vp->v_dirty_waits = 0;
	WRITE_ONCE(vp->v_wbopenings, 0);
}

/* The mounted provider outlives every charge, even a withdrawn extent map. */
static struct vnode *
upc_dirty_device(struct vm_page *pg)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(uvn->u_io_class == UVM_PC_IO_LOGICAL ||
	    uvn->u_wb_devvp != NULL);
	return uvn->u_io_class == UVM_PC_IO_PHYSICAL ? uvn->u_wb_devvp : NULL;
}

static void
upc_dirty_device_add(struct vnode *devvp, unsigned int pages)
{
	struct uvm_pc_budget *budget = SMR_PTR_GET(&devvp->v_dirty_budget);

	KASSERT(budget != NULL);

	if (pages != 0)
		atomic_add_long(&budget->ub_pages, pages);
	upc_device_trace(devvp, UVM_PC_TRACE_DEVICE);
}

static void
upc_dirty_device_drop(struct vnode *devvp)
{
	struct uvm_pc_budget *budget = SMR_PTR_GET(&devvp->v_dirty_budget);

	KASSERT(budget != NULL);
	KASSERT(upc_dirty_used(&budget->ub_pages) != 0);

	atomic_dec_long(&budget->ub_pages);
	upc_device_trace(devvp, UVM_PC_TRACE_DEVICE);
}

/*
 * Call with no object/map lock, BUSY page or partially charged chunk. The
 * device reference survives this nonwaiting check. A file fault guard may
 * remain held. Only pressure needs the bounded driver topology walk. A
 * dependent provider retains progress rather than waiting on itself. Keep
 * that exemption distinct from available space for a strict user-fault grant.
 */
int
uvm_pc_dirty_throttled(struct vnode *devvp)
{
	struct uvm_pc_budget *budget;
	int pressure = UVM_PC_DIRTY_BYPASS, held;

	if (devvp == NULL)
		return UVM_PC_DIRTY_BYPASS;
	smr_read_enter();
	budget = SMR_PTR_GET(&devvp->v_dirty_budget);
	if (budget != NULL && READ_ONCE(budget->ub_refs) != 0) {
		pressure = 0;
		if (!upc_dirty_low(budget, 0)) {
			(void)upc_dirty_pressure(budget, upc_dirty_high());
			pressure = (atomic_load_long(&upc_dirty_pages) &
			    UPC_DIRTY_THROTTLED) ||
			    (atomic_load_long(&budget->ub_pages) &
			    UPC_DIRTY_THROTTLED);
		}
	}
	smr_read_leave();
	if (pressure <= 0)
		return pressure;
	held = vfs_kernel_enter();
	pressure = uvm_pc_throttle_eligible(devvp) ? 1 : UVM_PC_DIRTY_BYPASS;
	if (held)
		KERNEL_UNLOCK();
	return pressure;
}

/* At most one sleep, with no object, map, busy page or partial charge held. */
int
uvm_pc_dirty_wait(struct vnode *devvp, int sleepflags)
{
	struct uvm_pc_budget *budget;
	unsigned long high, share;
	int error = 0, release;

	if (uvm_pc_dirty_throttled(devvp) <= 0)
		return 0;

	mtx_enter(&dirty_pages_mtx);
	budget = SMR_PTR_GET_LOCKED(&devvp->v_dirty_budget);
	if (budget == NULL) {
		mtx_leave(&dirty_pages_mtx);
		return 0;
	}
	KASSERT(budget->ub_refs != 0);
	KASSERT(upc_dirty_waiters != UINT_MAX &&
	    budget->ub_waiters != UINT_MAX);

	WRITE_ONCE(upc_dirty_waiters, upc_dirty_waiters + 1);
	budget->ub_waiters++;
	membar_sync();
	high = upc_dirty_high();
	share = upc_dirty_pressure(budget, high);
	if ((atomic_load_long(&upc_dirty_pages) & UPC_DIRTY_THROTTLED) ||
	    (atomic_load_long(&budget->ub_pages) & UPC_DIRTY_THROTTLED)) {
		if (uvm_pc_writeback_ready(NULL, UVM_PC_IO_PHYSICAL))
			uvm_pc_cleaner_request();
		devvp->v_dirty_waits++;
		counters_inc(uvmexp_counters, file_budgetwaits);
		uvm_pc_trace(UVM_PC_TRACE_BUDGET, devvp->v_rdev, high, share,
		    upc_dirty_used(&budget->ub_pages),
		    upc_dirty_used(&upc_dirty_pages));
		error = msleep_nsec(&upc_dirty_event, &dirty_pages_mtx,
		    PVM | (sleepflags & PCATCH), "upcdirty", MSEC_TO_NSEC(10));
	}

	KASSERT(upc_dirty_waiters != 0 && budget->ub_waiters != 0);
	WRITE_ONCE(upc_dirty_waiters, upc_dirty_waiters - 1);
	budget->ub_waiters--;
	release = budget->ub_refs == 0 && budget->ub_waiters == 0;
	mtx_leave(&dirty_pages_mtx);

	if (release)
		smr_call(&budget->ub_smr, upc_dirty_device_free, budget);
	return error == EWOULDBLOCK ? 0 : error;
}

/* Reserve one counter without crossing its limit. */
static int
upc_dirty_trycharge(unsigned long *counter, unsigned long pages,
    unsigned long limit)
{
	unsigned long used, actual;

	used = atomic_load_long(counter);
	for (;;) {
		if ((used & UPC_DIRTY_THROTTLED) || used > limit ||
		    pages > limit - used)
			return 0;
		actual = atomic_cas_ulong(counter, used, used + pages);
		if (actual == used)
			return 1;
		used = actual;
	}
}

/*
 * Charging requires the object lock and an installed map for every surviving
 * page. The maps and charges must be set without an intervening failure or
 * unlock. Each non-NULL entry names a different page. A window keeps its pages
 * busy. For a resident writable PTE the caller keeps the object write locked
 * from the idle-page check through pmap_enter(). Neither case waits. The lock
 * keeps the page set and previous charges stable. Fully charged batches skip
 * accounting and the cleaner check. Only user PTE grants require available
 * allowance: already charged pages and pages wired by another mapping need
 * no new pageable allowance. This helper accepts a pmap copy vector,
 * including the extra page touched by an unaligned MAXBSIZE write.
 * Device I/O windows have a separate page-count limit.
 */
static int
upc_dirty_enter_batch(struct uvm_object *uobj, struct vm_page **pps,
    int npages, int user, int reserved)
{
	struct vnode *devvp;
	struct uvm_pc_budget *budget = NULL;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vm_page *pg;
	int i, charged = 0, wired = 0, request = 0;

	KASSERT(uobj != NULL && rw_write_held(uobj->vmobjlock));
	KASSERT(npages > 0 && npages <= PMAP_COPY_MAXPAGES);
	for (i = 0; i < npages; i++) {
		pg = pps[i];
		if (pg == NULL)
			continue;
		KASSERT(pg->uobject == uobj);
		KASSERT((pg->pg_flags & (PG_FAKE|PG_RELEASED)) == 0);
		if (pg->pg_flags & PG_DIRTYCHARGED)
			continue;
		KASSERT(pg->pg_filemap != NULL && pg->pg_filemap->um_page == NULL);
		charged++;
		if (pg->wire_count != 0)
			wired++;
	}
	KASSERT(reserved < 0 || charged == reserved);
	if (charged == 0)
		goto publish;

	KASSERT(uvn->u_io_class == UVM_PC_IO_LOGICAL ||
	    uvn->u_wb_devvp != NULL);
	devvp = uvn->u_io_class == UVM_PC_IO_PHYSICAL ?
	    uvn->u_wb_devvp : NULL;
	if (devvp != NULL) {
		budget = SMR_PTR_GET(&devvp->v_dirty_budget);
		KASSERT(budget != NULL);
	}
	if (uvn->u_io_class == UVM_PC_IO_LOGICAL && reserved < 0 &&
	    !uvm_pc_domain_charge(uobj, charged))
		return 0;
	if (user && charged != wired) {
		unsigned long high = upc_dirty_high();
		unsigned long share = upc_dirty_pressure(budget, high);
		unsigned long pages = charged - wired;

		KASSERT(uvn->u_io_class == UVM_PC_IO_PHYSICAL);
		KASSERT(devvp != NULL && budget != NULL);
		if ((atomic_load_long(&upc_dirty_pages) &
		    UPC_DIRTY_THROTTLED) ||
		    (atomic_load_long(&budget->ub_pages) &
		    UPC_DIRTY_THROTTLED) ||
		    !upc_dirty_trycharge(&upc_dirty_pages, pages, high))
			return 0;
		if (!upc_dirty_trycharge(&budget->ub_pages, pages, share)) {
			atomic_sub_long(&upc_dirty_pages, pages);
			upc_dirty_released(NULL);
			return 0;
		}
		upc_device_trace(devvp, UVM_PC_TRACE_DEVICE);
	} else {
		if (charged != wired)
			atomic_add_long(&upc_dirty_pages, charged - wired);
		if (devvp != NULL)
			upc_dirty_device_add(devvp, charged - wired);
	}
	atomic_add_int(&uvmexp.filedirtypages, charged);
	/*
	 * A full clean cache does not require writeback. The page daemon
	 * submits dirty pages when clean reclaim cannot satisfy a shortage.
	 */
	request = upc_dirty_used(&upc_dirty_pages) >= upc_dirty_high() / 2 ||
	    (budget != NULL && upc_dirty_used(&budget->ub_pages) >=
	    upc_dirty_share(budget, upc_dirty_high()) / 2);

	/*
	 * The object lock protects the page and map queues. After the global
	 * and device counters have been updated, queue insertion completes the
	 * charge. The object cannot be unlocked and no operation can fail
	 * between the two steps.
	 */
publish:
	uvn->u_dirty_pages += charged;
	for (i = 0; i < npages; i++) {
		pg = pps[i];
		if (pg == NULL)
			continue;
		if (!(pg->pg_flags & PG_DIRTYCHARGED))
			atomic_setbits_int(&pg->pg_flags, PG_DIRTYCHARGED);
		/* An old image retains the charge, not later writable grants. */
		if (pg->pg_filemap->um_queue == NULL)
			uvm_pc_dirty_queue(pg, &uvn->u_dirtyq);
		if (pg->pg_flags & PG_CLEAN)
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
	}
	/*
	 * The first dirty charge schedules a LOGICAL vnode on the syncer wheel.
	 */
	if (uvn->u_io_class == UVM_PC_IO_LOGICAL && charged != 0 &&
	    uvn->u_dirty_pages == (unsigned int)charged)
		vn_syncer_dirty_pages(uvn->u_vnode, 1);

	if (request)
		WRITE_ONCE(uvn->u_wb_pending, 1);
	/*
	 * Each newly charged window checks whether a writeback slot is
	 * available. A pending bit can remain set after a busy page, retry
	 * delay or full queue prevented submission, so testing for a change in
	 * that bit would miss work.
	 */
	if (request && uvm_vnp_writeback_ready(&uvn->u_obj) &&
	    uvm_pc_writeback_ready(&uvn->u_obj, uvn->u_io_class))
		uvm_pc_cleaner_request();
	return 1;
}

void
uvm_pc_dirty_enter_batch(struct uvm_object *uobj, struct vm_page **pps,
    int npages)
{
	int admitted;

	admitted = upc_dirty_enter_batch(uobj, pps, npages, 0, -1);
	KASSERT(admitted);
}

/* No byte or PTE grant can precede this fallible logical reservation. */
int
uvm_pc_dirty_tryenter_logical(struct uvm_object *uobj, struct vm_page **pps,
    int npages)
{
	KASSERT(((struct uvm_vnode *)uobj)->u_io_class == UVM_PC_IO_LOGICAL);
	return upc_dirty_enter_batch(uobj, pps, npages, 0, -1);
}

/* Installing logical maps reserved these pages with the object locked. */
void
uvm_pc_dirty_publish_logical(struct uvm_object *uobj, struct vm_page **pps,
    int npages, int reserved)
{
	int admitted;

	KASSERT(((struct uvm_vnode *)uobj)->u_io_class == UVM_PC_IO_LOGICAL);
	KASSERT(reserved >= 0);

	admitted = upc_dirty_enter_batch(uobj, pps, npages, 0, reserved);
	KASSERT(admitted);
}

/* A strict user fault can fail only before adding any dirty charge. */
int
uvm_pc_dirty_tryenter_user(struct uvm_object *uobj, struct vm_page **pps,
    int npages)
{
	KASSERT(((struct uvm_vnode *)uobj)->u_io_class == UVM_PC_IO_PHYSICAL);
	return upc_dirty_enter_batch(uobj, pps, npages, 1, -1);
}

#ifdef DIAGNOSTIC
/* Fresh FAKE fills may contain kernel stores without dirty file data. */
void
uvm_pc_assert_charged(struct vm_page *pg)
{
	if ((pg->pg_flags & (PG_FILECACHE | PG_FAKE)) != PG_FILECACHE)
		return;

	KASSERT(pg->uobject != NULL);
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(!pmap_is_modified(pg) || (pg->pg_flags & PG_DIRTYCHARGED));
}
#endif

/* Move, enqueue or dequeue a generation without changing its dirty charge. */
void
uvm_pc_dirty_queue(struct vm_page *pg, struct uvm_pc_dirtyq *queue)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;
	struct uvm_pc_map *map = pg->pg_filemap;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT((pg->pg_flags & PG_DIRTYCHARGED) && map != NULL);
	KASSERT(map->um_queue != NULL ? map->um_page == pg :
	    map->um_page == NULL);
	if (map->um_queue == queue)
		return;
	if (map->um_queue != NULL) {
		TAILQ_REMOVE(map->um_queue, map, um_dirtyq);
		KASSERT(uvn->u_queued_maps != 0);
		uvn->u_queued_maps--;
	}
	map->um_page = queue != NULL ? pg : NULL;
	map->um_queue = queue;
	if (queue != NULL) {
		TAILQ_INSERT_TAIL(queue, map, um_dirtyq);
		uvn->u_queued_maps++;
		if (pg->pg_flags & PG_WRITEIMAGE)
			WRITE_ONCE(uvn->u_wb_pending, 1);
	}
}

/* Final discard may release a wired page. */
void
uvm_pc_dirty_drop(struct vm_page *pg)
{
	struct vnode *devvp;
	struct uvm_vnode *uvn;

	uvm_pc_assert_charged(pg);
	if ((pg->pg_flags & PG_DIRTYCHARGED) == 0)
		return;
	KASSERT(pg->uobject != NULL);
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	uvn = (struct uvm_vnode *)pg->uobject;
	devvp = upc_dirty_device(pg);
	if (pg->pg_filemap != NULL) {
		/* Output retains an unqueued charge until its last request completes. */
		KASSERT(pg->pg_filemap->um_queue != NULL ||
		    (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)));
		uvm_pc_dirty_queue(pg, NULL);
	}
	KASSERT(READ_ONCE(uvmexp.filedirtypages) != 0);
	atomic_dec_int(&uvmexp.filedirtypages);
	KASSERT(uvn->u_dirty_pages != 0);
	uvn->u_dirty_pages--;
	if (pg->wire_count == 0) {
		KASSERT(upc_dirty_used(&upc_dirty_pages) != 0);
		atomic_dec_long(&upc_dirty_pages);
		if (devvp != NULL)
			upc_dirty_device_drop(devvp);
	}
	atomic_clearbits_int(&pg->pg_flags, PG_DIRTYCHARGED);
	upc_dirty_released(devvp);

	/* Completion errors retain the charge and never get here. */
	if (uvn->u_io_class == UVM_PC_IO_LOGICAL) {
		uvm_pc_domain_uncharge(&uvn->u_obj, 1);
		if (uvn->u_dirty_pages == 0)
			vn_syncer_dirty_pages(uvn->u_vnode, 0);
	}
}

void
uvm_pc_dirty_leave(struct vm_page *pg)
{
	KASSERT(pg->uobject != NULL);
	KASSERT(rw_write_held(pg->uobject->vmobjlock));

	/* Wired PTEs may still permit a store without another UVM grant. */
	if (pg->wire_count != 0)
		return;

	KASSERT((pg->pg_flags & PG_WRITEGRANTED) == 0);
	uvm_pc_dirty_drop(pg);
}

/* Called immediately before the first wire is installed. */
void
uvm_pc_dirty_wire(struct vm_page *pg)
{
	struct vnode *devvp;

	KASSERT(pg->wire_count == 0);

	if ((pg->pg_flags & PG_DIRTYCHARGED) == 0)
		return;

	devvp = upc_dirty_device(pg);
	KASSERT(upc_dirty_used(&upc_dirty_pages) != 0);
	atomic_dec_long(&upc_dirty_pages);
	if (devvp != NULL)
		upc_dirty_device_drop(devvp);
	upc_dirty_released(devvp);
}

/* Called immediately after the last wire has been removed. */
void
uvm_pc_dirty_unwire(struct vm_page *pg)
{
	struct vnode *devvp;

	KASSERT(pg->wire_count == 0);

	if ((pg->pg_flags & PG_DIRTYCHARGED) == 0)
		return;

	devvp = upc_dirty_device(pg);
	atomic_inc_long(&upc_dirty_pages);
	if (devvp != NULL)
		upc_dirty_device_add(devvp, 1);

	/*
	 * The next cleaner revokes the former wired grant before releasing it.
	 */
	uvm_pc_cleaner_request();
}

/*
 * PROT_NONE removes mappings before the kernel changes a file page. It also
 * clears the MD executable-page tag, causing a later executable pmap_enter to
 * synchronize the instruction cache. Writing through a direct mapping alone
 * would skip that step.
 */
int
uvm_pc_page_unmap(struct vm_page *pg)
{
	KASSERT(pg->uobject != NULL);
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(pg->pg_flags & PG_BUSY);

	if (pg->wire_count != 0)
		return EBUSY;

	pmap_page_protect(pg, PROT_NONE);
	uvm_pc_assert_charged(pg);
	if (pg->pg_flags & PG_WRITEGRANTED)
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
	return 0;
}

/*
 * Reserve two page windows, their replacement maps, two allocation images
 * and one fill image. The byte count includes private iovecs and an
 * optional MAXPHYS image for a source mapping of the destination vnode.
 * Release vnode locks, busy pages and busy maps before waiting.
 */
static unsigned long
upc_write_charge(size_t size)
{
	size_t mapbytes = sizeof(struct uvm_pc_map);
	unsigned long windowpages = 2UL * atop(MAXBSIZE);
	unsigned long mappages;

	mappages = atop(round_page(4UL * windowpages * mapbytes));
	return atop(round_page(size)) + windowpages + mappages +
	    3UL * atop(MAXBSIZE);
}

static struct mutex upc_write_lock = MUTEX_INITIALIZER(IPL_VM);
static unsigned long upc_write_pages;
static unsigned int upc_write_waiters;

/* Reserve pages without waiting. */
static int
upc_write_trycharge(unsigned long pages)
{
	unsigned long used, actual;
	unsigned long limit = MAX((unsigned long)uvmexp.npages / 64,
	    upc_write_charge(MAXPHYS + IOV_MAX * sizeof(struct iovec)));

	used = atomic_load_long(&upc_write_pages);
	for (;;) {
		KASSERT(used <= limit);
		if (pages > limit - used)
			return 0;
		actual = atomic_cas_ulong(&upc_write_pages, used, used + pages);
		if (actual == used)
			return 1;
		used = actual;
	}
}

int
uvm_pc_write_tryenter(size_t size)
{

	KASSERT(size > 0 && size <= MAXPHYS + IOV_MAX * sizeof(struct iovec));
	/* A resident-copy recovery may already hold the I/O guard. */
	return upc_write_trycharge(upc_write_charge(size)) ? 0 : ENOMEM;
}

int
uvm_pc_write_enter(size_t size, int sleepflags)
{
	unsigned long pages = upc_write_charge(size);
	int error = 0;

	KASSERT(size > 0 && size <= MAXPHYS + IOV_MAX * sizeof(struct iovec));
	KASSERT((sleepflags & ~PCATCH) == 0);
	if (upc_write_trycharge(pages))
		return 0;
	mtx_enter(&upc_write_lock);
	KASSERT(upc_write_waiters != UINT_MAX);
	WRITE_ONCE(upc_write_waiters, upc_write_waiters + 1);
	/* Register before the final space check to avoid a missed wakeup. */
	membar_sync();
	while (!upc_write_trycharge(pages)) {
		error = msleep_nsec(&upc_write_pages, &upc_write_lock,
		    PVM | sleepflags, "upcwmem", INFSLP);
		if (error != 0)
			break;
	}
	KASSERT(upc_write_waiters != 0);
	WRITE_ONCE(upc_write_waiters, upc_write_waiters - 1);
	mtx_leave(&upc_write_lock);
	return error;
}

/* Return reserved storage after releasing the I/O lock. */
static void
upc_write_release(unsigned long pages)
{
	KASSERT(atomic_load_long(&upc_write_pages) >= pages);
	atomic_sub_long(&upc_write_pages, pages);
	membar_sync();
	if (READ_ONCE(upc_write_waiters) == 0)
		return;

	mtx_enter(&upc_write_lock);
	if (upc_write_waiters != 0)
		wakeup(&upc_write_pages);
	mtx_leave(&upc_write_lock);
}

void
uvm_pc_write_leave(size_t size)
{
	KASSERT(size > 0 && size <= MAXPHYS + IOV_MAX * sizeof(struct iovec));
	upc_write_release(upc_write_charge(size));
}
