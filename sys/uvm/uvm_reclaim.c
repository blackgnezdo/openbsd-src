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

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/percpu.h>
#include <sys/mutex.h>
#include <sys/vnode.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>

#define UVM_REFAULT_AGE		(30ULL * 1000000000)
#define UVM_REFAULT_SAMPLE	1000000000ULL
#define UVM_REFAULT_MIN		64
#define UVM_REFAULT_RUN		3
#define UVM_REFAULT_PAGES_PER_OWNER 4

/*
 * Each entry records an object, page offset and serial. A hash collision
 * replaces older history. It cannot create a false match. The object
 * pointer is never dereferenced here. Object tags also check the vnode
 * identity and use serials that are never reused. Explicit invalidation
 * rejects history after truncate or vnode reuse.
 *
 * Both tables share one boot allocation, with four page entries per
 * object tag. Including page rounding and the control structure, they
 * use at most eight bytes per managed physical page.
 *
 * [I] fixed during boot.
 * [m] uvm_history.lock.
 */
struct uvm_reclaim_entry {
	struct uvm_object *object;	/* [m] object key */
	voff_t offset;			/* [m] page offset */
	uint64_t serial;		/* [m] object tag serial */
	uint64_t when;			/* [m] eviction time */
};

struct uvm_reclaim_owner {
	struct uvm_object *object;	/* [m] object key */
	u_int id;			/* [m] vnode identity */
	uint64_t serial;		/* [m] serial for this object */
};

static struct {
	struct mutex lock;		/* [] protects both history tables */
	struct uvm_reclaim_entry *entries;	/* [I] page history */
	struct uvm_reclaim_owner *owners;	/* [I] object tags */
	size_t mask;			/* [I] page table mask */
	size_t ownermask;		/* [I] object table mask */
	uint64_t serial;		/* [m] last object serial */
	uint64_t sample;		/* [m] last rate sample */
	uint64_t evicted;		/* [m] evictions since sample */
	uint64_t refaulted;		/* [m] refaults since sample */
	u_int run;			/* [m] qualifying rate samples */
	int bias;			/* [m] sustained refaults */
} uvm_history = { .lock = MUTEX_INITIALIZER(IPL_VM) };

/* Only the page daemon reads or changes these scan counts. */
static uint64_t uvm_reclaim_pages[UVM_PAGE_NCLASSES];
static unsigned int uvm_reclaim_pending;

/* Use percentages directly, without rounding them to 1/256 first. */
static uint64_t
uvm_reclaim_min(int pct)
{

	return (uint64_t)uvmexp.npages * pct / 100;
}

/*
 * The page's object or anon is write locked. Reserve detached clean pages
 * and unsubmitted swap pages as well as output pending at the start of
 * this scan. The scanner can relax the preferences after a bounded pass.
 */
int
uvm_reclaim_allow(struct vm_page *pg, unsigned int reserved)
{
	int type = uvm_page_classify(pg), pct;

	switch (type) {
	case UVM_PAGE_ANON:
		pct = atomic_load_sint(&uvmexp.anonminpct);
		break;
	case UVM_PAGE_VNODE:
		pct = atomic_load_sint(&uvmexp.vnodeminpct);
		break;
	case UVM_PAGE_VTEXT:
		pct = atomic_load_sint(&uvmexp.vtextminpct);
		break;
	default:
		return 1;
	}
	if (uvm_reclaim_pages[type] <= uvm_reclaim_min(pct) +
	    reserved + uvm_reclaim_pending)
		return 0;
	/*
	 * vm.filemax: while file pages exceed this share of memory, reclaim
	 * them before anonymous pages, as the buffer cache's bufcachepercent
	 * and bufbackoff() do on kernels without UPC. A relaxed scan round
	 * still takes anonymous pages when file pages cannot be freed.
	 */
	pct = atomic_load_sint(&uvmexp.filemaxpct);
	if (type == UVM_PAGE_ANON && pct != 0 &&
	    uvm_reclaim_pages[UVM_PAGE_VNODE] +
	    uvm_reclaim_pages[UVM_PAGE_VTEXT] >
	    uvm_reclaim_min(pct) + uvm_reclaim_pending)
		return 0;
	if (type != UVM_PAGE_ANON &&
	    atomic_load_sint(&uvmexp.refaultbias) &&
	    uvm_reclaim_pages[UVM_PAGE_ANON] > uvm_reclaim_pending +
	    uvm_reclaim_min(atomic_load_sint(&uvmexp.anonminpct)))
		return 0;
	return 1;
}

/* Do not reuse this scan's class surplus after free or pageout. */
void
uvm_reclaim_take(int type, unsigned int npages)
{

	if (type < 0)
		return;
	KASSERT(type < UVM_PAGE_NCLASSES);
	uvm_reclaim_pages[type] -= MIN(uvm_reclaim_pages[type], npages);
}

void
uvm_reclaim_init(void)
{
	uint64_t limit = (uint64_t)uvmexp.npages * 8;
	size_t owners, maxowners, slots, bytes;
	size_t unit = UVM_REFAULT_PAGES_PER_OWNER *
	    sizeof(struct uvm_reclaim_entry) + sizeof(struct uvm_reclaim_owner);

	uvmexp.refaulthistbytes = sizeof(uvm_history);
	if (limit <= sizeof(uvm_history) + PAGE_SIZE)
		return;

	limit -= sizeof(uvm_history);
	limit = MIN(limit, (uint64_t)SIZE_MAX - PAGE_MASK);
	maxowners = trunc_page(limit) / unit;
	for (owners = 1; owners <= maxowners / 2; owners *= 2)
		;

	/* The boot allocator cannot wait for the page daemon. */
	while (owners != 0) {
		slots = owners * UVM_REFAULT_PAGES_PER_OWNER;
		bytes = round_page(owners * unit);
		uvm_history.entries = km_alloc(bytes, &kv_any, &kp_zero,
		    &kd_nowait);
		if (uvm_history.entries != NULL) {
			uvm_history.owners = (struct uvm_reclaim_owner *)
			    (uvm_history.entries + slots);
			uvm_history.mask = slots - 1;
			uvm_history.ownermask = owners - 1;
			uvmexp.refaultslots = slots;
			uvmexp.refaulthistbytes += bytes;
			return;
		}
		if (bytes == PAGE_SIZE)
			break;
		owners /= 2;
	}
	printf("uvm: no memory for file refault history\n");
}

/* Stafford's Mix13 finalizer, also used by SplitMix64. */
static uint64_t
uvm_reclaim_hash(uint64_t hash)
{

	hash ^= hash >> 30;
	hash *= 0xbf58476d1ce4e5b9ULL;
	hash ^= hash >> 27;
	hash *= 0x94d049bb133111ebULL;
	hash ^= hash >> 31;
	return hash;
}

/* The history mutex protects object tags and the next serial. */
static struct uvm_reclaim_owner *
uvm_reclaim_owner(struct uvm_object *uobj, u_int id, int create)
{
	struct uvm_reclaim_owner *owner;
	uint64_t hash;

	MUTEX_ASSERT_LOCKED(&uvm_history.lock);
	hash = uvm_reclaim_hash(((uintptr_t)uobj >> 4) ^ ((uint64_t)id << 32));
	owner = &uvm_history.owners[hash & uvm_history.ownermask];
	if (owner->object == uobj && owner->id == id)
		return owner;
	/* Exhaustion loses future history rather than reusing an old serial. */
	if (!create || uvm_history.serial == UINT64_MAX)
		return NULL;
	owner->object = uobj;
	owner->id = id;
	owner->serial = ++uvm_history.serial;
	return owner;
}

static struct uvm_reclaim_entry *
uvm_reclaim_slot(struct vm_page *pg, struct uvm_reclaim_owner *owner)
{
	uint64_t hash;

	hash = uvm_reclaim_hash(((uintptr_t)pg->uobject >> 4) ^
	    (pg->offset >> PAGE_SHIFT) ^ owner->serial);
	return &uvm_history.entries[hash & uvm_history.mask];
}

/* Invalidation neither allocates an object tag nor visits page records. */
void
uvm_reclaim_invalidate(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_reclaim_owner *owner;
	u_int id;

	KASSERT(UVM_OBJ_IS_VNODE(uobj) && rw_write_held(uobj->vmobjlock));
	if (uvm_history.entries == NULL)
		return;
	id = READ_ONCE(uvn->u_vnode->v_id);
	mtx_enter(&uvm_history.lock);
	owner = uvm_reclaim_owner(uobj, id, 0);
	if (owner != NULL)
		owner->object = NULL;
	mtx_leave(&uvm_history.lock);
}

/* Called only for reclaim/reuse, before removing a valid file page. */
void
uvm_reclaim_evict(struct vm_page *pg)
{
	struct uvm_vnode *uvn;
	struct uvm_reclaim_entry *entry;
	struct uvm_reclaim_owner *owner;
	uint64_t now;
	u_int id;

	if (uvm_history.entries == NULL || pg->uobject == NULL ||
	    !UVM_OBJ_IS_VNODE(pg->uobject) || (pg->pg_flags & PG_FAKE))
		return;
	uvn = (struct uvm_vnode *)pg->uobject;
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	if ((uvn->u_flags & UVM_VNODE_VALID) == 0 ||
	    pg->offset >= uvn->u_size)
		return;
	id = READ_ONCE(uvn->u_vnode->v_id);
	now = getnsecuptime();
	mtx_enter(&uvm_history.lock);
	owner = uvm_reclaim_owner(pg->uobject, id, 1);
	if (owner == NULL) {
		mtx_leave(&uvm_history.lock);
		return;
	}
	entry = uvm_reclaim_slot(pg, owner);
	entry->object = pg->uobject;
	entry->offset = pg->offset;
	entry->serial = owner->serial;
	entry->when = now;
	uvm_history.evicted++;
	mtx_leave(&uvm_history.lock);
	counters_inc(uvmexp_counters, file_evictions);
}

/*
 * Call after successful backing-store input with PG_FAKE cleared and the
 * object write locked. Failed reads and uninitialized write pages leave
 * history unchanged. Drop the history mutex before taking the page queue.
 */
void
uvm_reclaim_refault(struct vm_page *pg)
{
	struct uvm_vnode *uvn;
	struct uvm_reclaim_entry *entry;
	struct uvm_reclaim_owner *owner;
	uint64_t now;
	u_int id;
	int found = 0;

	if (uvm_history.entries == NULL || pg->uobject == NULL ||
	    !UVM_OBJ_IS_VNODE(pg->uobject))
		return;

	uvn = (struct uvm_vnode *)pg->uobject;
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT((pg->pg_flags & PG_FAKE) == 0);
	if ((pg->pg_flags & PG_RELEASED) ||
	    !(uvn->u_flags & UVM_VNODE_VALID) || pg->offset >= uvn->u_size)
		return;

	id = READ_ONCE(uvn->u_vnode->v_id);
	now = getnsecuptime();
	mtx_enter(&uvm_history.lock);
	owner = uvm_reclaim_owner(pg->uobject, id, 0);
	if (owner == NULL) {
		mtx_leave(&uvm_history.lock);
		return;
	}

	entry = uvm_reclaim_slot(pg, owner);
	if (entry->object == pg->uobject && entry->offset == pg->offset &&
	    entry->serial == owner->serial) {
		found = now >= entry->when &&
		    now - entry->when <= UVM_REFAULT_AGE;
		entry->object = NULL;
		if (found)
			uvm_history.refaulted++;
	}
	mtx_leave(&uvm_history.lock);

	if (found) {
		uvm_pageactivate(pg);
		counters_inc(uvmexp_counters, file_refaults);
	}
}

/*
 * The page daemon samples before taking a page queue or object lock. Three
 * successive one-second samples with at least 64 evictions and 25% quick
 * refaults enable the preference. Low samples drain the three-step score.
 * An idle gap clears it. No swap capacity or anon surplus clears the public
 * preference immediately. A single burst cannot start it.
 */
void
uvm_reclaim_update(unsigned int pending)
{
	uint64_t now = getnsecuptime(), elapsed;
	int bias;

	uvm_page_counts_read(uvm_reclaim_pages);
	uvm_reclaim_pending = pending;

	mtx_enter(&uvm_history.lock);
	elapsed = now - uvm_history.sample;
	if (elapsed >= UVM_REFAULT_SAMPLE) {
		if (uvm_history.sample == 0 || elapsed > 2 * UVM_REFAULT_SAMPLE)
			uvm_history.run = uvm_history.bias = 0;
		else if (uvm_history.evicted >= UVM_REFAULT_MIN &&
		    uvm_history.refaulted >= (uvm_history.evicted + 3) / 4) {
			if (uvm_history.run < UVM_REFAULT_RUN)
				uvm_history.run++;
			if (uvm_history.run == UVM_REFAULT_RUN)
				uvm_history.bias = 1;
		} else if (!uvm_history.bias)
			uvm_history.run = 0;
		else if (uvm_history.run != 0) {
			if (--uvm_history.run == 0)
				uvm_history.bias = 0;
		}
		uvm_history.evicted = uvm_history.refaulted = 0;
		uvm_history.sample = now;
	}
	bias = uvm_history.bias;
	mtx_leave(&uvm_history.lock);
	if (uvm_reclaim_pages[UVM_PAGE_ANON] <= pending +
	    uvm_reclaim_min(atomic_load_sint(&uvmexp.anonminpct)) ||
	    uvm_swapisfilled())
		bias = 0;
	atomic_store_int(&uvmexp.refaultbias, bias);
}
