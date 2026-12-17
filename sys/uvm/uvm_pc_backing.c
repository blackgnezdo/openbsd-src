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
 * A metadata group consists of up to MAXBSIZE logically consecutive bytes. Its
 * physical pages need not be consecutive. The filesystem names and orders
 * groups and supplies the lock for the embedded VM object. Access the
 * bytes under this lock or hold the mapping and exclude conflicting
 * access until the last user finishes. Reclaim can free
 * clean pages independently. The removal hook prevents new views of an
 * incomplete group. Dirty groups stay wired until the filesystem acknowledges
 * their current generation. Pageout cannot write changing metadata directly.
 *
 * The group's managed KVA reservation survives reclaim of a clean page. Its
 * mappings participate in pmap_page_protect(), unlike mappings installed by
 * pmap_kenter_pa(). Aging preserves the nonfaulting mapping. Reclaim removes it
 * under the object's borrowed lock before detaching the page.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/atomic.h>
#include <sys/buf.h>
#include <sys/vnode.h>

#include <uvm/uvm.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_backing.h>

#define UPC_BACKING_SECTORS (MAXBSIZE / DEV_BSIZE)
#define UPC_BACKING_WORDS howmany(UPC_BACKING_SECTORS, 32)

CTASSERT(MAXBSIZE % PAGE_SIZE == 0);
CTASSERT(PAGE_SIZE % DEV_BSIZE == 0);

/*
 * Locks used to protect struct members:
 * [I] fixed at allocation.
 * [v] backing object's write lock.
 */
struct uvm_pc_backing {
	/* [] embedded object, identified by its pager */
	struct uvm_object ub_obj;
	vaddr_t		ub_kva;		/* [I] reserved kernel address */
	size_t		ub_size;	/* [I] length in bytes */
	size_t		ub_capacity;	/* [I] page-rounded length */
	unsigned int	ub_npages;	/* [I] number of page slots */
	unsigned int	ub_views;	/* [v] outstanding CPU views */
	/* The first import or hold initialized the entire image. */
	int		ub_imported;
	int		ub_held;
	int		ub_complete;	/* [v] all pages contain valid data */
	int		ub_dirty;	/* [v] changes await writeback */
	int		ub_pinned;	/* [v] resident pages are wired */
	int		ub_dying;	/* [v] being destroyed */
	/* [v] resident frames, NULL after removal */
	struct vm_page	*ub_pages[UVM_PC_IO_MAXPAGES];
	uint32_t	ub_valid[UPC_BACKING_WORDS];	/* [v] valid sectors */
	/* [v] modified sectors */
	uint32_t	ub_dirtybits[UPC_BACKING_WORDS];
	/* [v] software reference bits */
	uint32_t	ub_accessed[howmany(UVM_PC_IO_MAXPAGES, 32)];
};

/*
 * This pager vector identifies metadata objects. Their dirty pages are wired
 * and never reach generic pageout.
 */
const struct uvm_pagerops uvm_pc_backing_pager = { 0 };

static void
upc_backing_bits(uint32_t *bits, size_t offset, size_t len, int set)
{
	unsigned int i, last;
	uint32_t mask;

	KASSERT(len != 0 && offset <= MAXBSIZE - len);
	last = howmany(offset + len, DEV_BSIZE);
	for (i = offset / DEV_BSIZE; i < last; i++) {
		mask = (uint32_t)1 << (i % 32);
		if (set)
			bits[i / 32] |= mask;
		else
			bits[i / 32] &= ~mask;
	}
}

size_t
uvm_pc_backing_charge(size_t size)
{

	if (size == 0 || size > MAXBSIZE)
		return 0;
	return round_page(size) + round_page(sizeof(struct uvm_pc_backing));
}

static struct uvm_pc_backing *
upc_backing_alloc(size_t size, struct rwlock *owner, int wait)
{
	const struct kmem_dyn_mode *kd = &kd_trylock;
	struct uvm_pc_backing *ub;
	struct vm_page *pg;
	unsigned int i;
	int paging, pgaflags = 0;

	KERNEL_ASSERT_LOCKED();
	KASSERT(owner != NULL && rw_write_held(owner));

	/*
	 * kd_nowait sleeps on the map lock but never waits for kernel VA.
	 * Paging threads keep the trylock: a map lock holder may itself be
	 * waiting for them.
	 */
	paging = curproc == uvm.pagedaemon_proc ||
	    uvm_pc_reclaim_worker_p(curproc);
	if (wait && !paging)
		kd = &kd_nowait;
	if (wait && (paging || curproc == syncerproc))
		pgaflags = UVM_PGA_USERESERVE;
	if (uvm_pc_backing_charge(size) == 0)
		return NULL;
	ub = malloc(sizeof(*ub), M_TEMP, M_NOWAIT | M_ZERO);
	if (ub == NULL)
		return NULL;

	/*
	 * Passing NULL pgops avoids allocating a lock. The object will share
	 * the caller's lock.
	 */
	uvm_obj_init(&ub->ub_obj, NULL, 1);
	uvm_obj_setlock(&ub->ub_obj, owner);
	ub->ub_obj.pgops = &uvm_pc_backing_pager;
	ub->ub_size = size;
	ub->ub_capacity = round_page(size);
	ub->ub_npages = atop(ub->ub_capacity);
	ub->ub_pinned = 1;
	ub->ub_kva = (vaddr_t)km_alloc(ub->ub_capacity, &kv_any, &kp_none, kd);
	if (ub->ub_kva == 0)
		goto fail;

	for (i = 0; i < ub->ub_npages; i++) {
		pg = uvm_pagealloc(&ub->ub_obj, ptoa(i), NULL, pgaflags);
		if (pg == NULL)
			goto fail;
		ub->ub_pages[i] = pg;

		uvm_pagewire(pg);
		/*
		 * Managed aliases, with optional PV allocation on every port.
		 */
		if (pmap_enter(pmap_kernel(), ub->ub_kva + ptoa(i),
		    VM_PAGE_TO_PHYS(pg), PROT_READ | PROT_WRITE,
		    PMAP_WIRED | PMAP_CANFAIL | PROT_READ | PROT_WRITE) != 0)
			goto fail;
	}
	pmap_update(pmap_kernel());
	return ub;

fail:
	uvm_pc_backing_free(ub, 0);
	return NULL;
}

struct uvm_pc_backing *
uvm_pc_backing_alloc(size_t size, struct rwlock *owner)
{

	return upc_backing_alloc(size, owner, 0);
}

/*
 * The allocation fails only for lack of free pages or kernel VA, not
 * because another thread holds the kernel_map lock.  The page daemon
 * and reclaim workers still never wait for the map lock.  The caller
 * needs the backing to make progress, so a thread that may use the
 * page daemon's reserve in uvm_pmr_getpages() (the page daemon,
 * reclaim workers and the syncer) takes the pages from the reserve.
 */
struct uvm_pc_backing *
uvm_pc_backing_alloc_wait(size_t size, struct rwlock *owner)
{

	return upc_backing_alloc(size, owner, 1);
}

/*
 * Keep the backing object locked while moving individual frames between
 * queues.
 */
static void
upc_backing_pin(struct uvm_pc_backing *ub)
{
	struct vm_page *pg;
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_complete && !ub->ub_pinned);
	for (i = 0; i < ub->ub_npages; i++) {
		pg = ub->ub_pages[i];
		KASSERT(pg != NULL && pg->wire_count == 0);
		KASSERT((pg->pg_flags & (PG_BUSY | PG_FAKE |
		    PG_FILECACHE | PG_DIRTYCHARGED)) == 0);
		uvm_pagewire(pg);
	}
	ub->ub_pinned = 1;
}

static void
upc_backing_dirty(struct uvm_pc_backing *ub, size_t offset, size_t len)
{
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_complete);

	if (!ub->ub_pinned)
		upc_backing_pin(ub);
	if (!ub->ub_dirty) {
		for (i = 0; i < ub->ub_npages; i++)
			atomic_clearbits_int(&ub->ub_pages[i]->pg_flags,
			    PG_CLEAN);
		ub->ub_dirty = 1;
	}
	upc_backing_bits(ub->ub_dirtybits, offset, len, 1);
}

void
uvm_pc_backing_clean(struct uvm_pc_backing *ub)
{
	struct vm_page *pg;
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_complete && ub->ub_views == 0 && !ub->ub_held);

	if (!ub->ub_pinned) {
		KASSERT(!ub->ub_dirty);
		return;
	}

	/*
	 * Track references and modifications in software. A metadata view
	 * cannot fault its managed kernel mapping back in on ports that
	 * emulate cleared pmap bits. Keep the original permissions until
	 * reclaim. Hold the backing object lock when marking it clean to
	 * exclude accesses through a view.
	 */
	for (i = 0; i < ub->ub_npages; i++) {
		pg = ub->ub_pages[i];
		KASSERT(pg != NULL && pg->wire_count == 1);
		KASSERT((pg->pg_flags & (PG_BUSY | PG_FAKE |
		    PQ_ACTIVE | PQ_INACTIVE)) == 0);
		atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
	}
	memset(ub->ub_dirtybits, 0, sizeof(ub->ub_dirtybits));

	/*
	 * Write completion is not a VM aging event: retain real metadata use.
	 */
	ub->ub_dirty = 0;
	for (i = 0; i < ub->ub_npages; i++) {
		pg = ub->ub_pages[i];
		pg->wire_count = 0;
		uvm_pageq_inactive(pg);
	}
	atomic_sub_int(&uvmexp.wired, ub->ub_npages);
	ub->ub_pinned = 0;
}

static void
upc_backing_init(struct uvm_pc_backing *ub, const void *data)
{
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(!ub->ub_imported && ub->ub_pinned && ub->ub_views == 0);
	KASSERT(ub->ub_obj.uo_npages == ub->ub_npages);

	if (data == NULL)
		memset((void *)ub->ub_kva, 0, ub->ub_size);
	else
		memcpy((void *)ub->ub_kva, data, ub->ub_size);
	if (ub->ub_size != ub->ub_capacity)
		memset((void *)(ub->ub_kva + ub->ub_size), 0,
		    ub->ub_capacity - ub->ub_size);

	upc_backing_bits(ub->ub_valid, 0, ub->ub_size, 1);
	for (i = 0; i < ub->ub_npages; i++)
		atomic_clearbits_int(&ub->ub_pages[i]->pg_flags, PG_FAKE);
	uvm_page_unbusy(ub->ub_pages, ub->ub_npages);
	ub->ub_imported = ub->ub_complete = 1;
}

void
uvm_pc_backing_import(struct uvm_pc_backing *ub, const void *data, int dirty)
{
	KASSERT(data != NULL);
	upc_backing_init(ub, data);

	if (dirty)
		upc_backing_dirty(ub, 0, ub->ub_size);
	else
		uvm_pc_backing_clean(ub);
}

void *
uvm_pc_backing_hold(struct uvm_pc_backing *ub)
{
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(!ub->ub_dying && !ub->ub_held && ub->ub_views == 0);
	if (!ub->ub_imported)
		upc_backing_init(ub, NULL);
	if (!uvm_pc_backing_valid(ub))
		return NULL;
	if (!ub->ub_pinned)
		upc_backing_pin(ub);
	for (i = 0; i < ub->ub_npages; i++)
		ub->ub_accessed[i / 32] |= (uint32_t)1 << (i % 32);
	ub->ub_held = 1;
	return (void *)ub->ub_kva;
}

void
uvm_pc_backing_drop(struct uvm_pc_backing *ub, int dirty)
{
	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_held && ub->ub_pinned && ub->ub_views == 0);
	ub->ub_held = 0;
	if (dirty)
		upc_backing_dirty(ub, 0, ub->ub_size);
	else
		uvm_pc_backing_clean(ub);
}

/*
 * Submit a stack request for the mapped pages. The caller keeps
 * other users of the device from caching the same disk sectors.
 */
static int
upc_backing_transfer(struct uvm_pc_backing *ub, struct vnode *vp,
    daddr_t blkno, int write, struct bio_provider *provider, size_t off,
    size_t len)
{
	struct buf req = { 0 };
	void *data = (void *)(ub->ub_kva + off);
	int error, held = 0;

	if (provider != NULL && ISSET(provider->bp_caps, BIO_CAP_PAGEIO)) {
		if (!bio_provider_matches(provider, vp))
			return ENXIO;
		error = bio_pageio_prepare_provider(&req, vp, provider,
		    &ub->ub_obj, off, blkno, data, len);
	} else {
		held = vfs_kernel_enter();
		error = bio_pageio_prepare(&req, vp, vp, &ub->ub_obj, off,
		    blkno, data, len);
	}
	if (error == 0) {
		error = bio_pageio_submit_mp(&req,
		    write ? UIO_WRITE : UIO_READ, NULL);
		if (error)
			(void)bio_pageio_cancel(&req);
	}
	if (held)
		KERNEL_UNLOCK();
	if (error)
		return error;
	error = bio_pageio_wait(&req);
	bio_pageio_complete(&req, 0);
	return error;
}

int
uvm_pc_backing_io(struct uvm_pc_backing *ub, struct vnode *vp,
    daddr_t blkno, int write, struct bio_provider *provider, size_t limit)
{
	size_t off, len;
	int error;

	KASSERT(ub->ub_held && ub->ub_pinned);
	if (limit == 0 || limit % DEV_BSIZE || ub->ub_size % DEV_BSIZE ||
	    blkno < 0 || blkno > LLONG_MAX - btodb(ub->ub_size))
		return EINVAL;
	for (off = 0; off < ub->ub_size; off += len) {
		len = MIN(ub->ub_size - off, limit);
		error = upc_backing_transfer(ub, vp, blkno + btodb(off),
		    write, provider, off, len);
		if (error)
			return error;
	}
	return 0;
}

/*
 * The backing object's write lock excludes views and removal throughout
 * allocation, I/O and installation. All missing pages are reserved before
 * calling the consumer to refill the missing runs. New pages stay busy and off
 * the queues. Resident pages, mappings and references are preserved.
 */
int
uvm_pc_backing_refill(struct uvm_pc_backing *ub,
    int (*read)(void *, size_t, void *, size_t), void *cookie)
{
	struct vm_page *pages[UVM_PC_IO_MAXPAGES] = { NULL }, *pg;
	size_t offset, len;
	unsigned int i, first;
	int error = ENOMEM;

	KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_imported && !ub->ub_dying && !ub->ub_held);
	KASSERT(ub->ub_views == 0);

	if (ub->ub_complete)
		return 0;

	KASSERT(!ub->ub_dirty && !ub->ub_pinned && read != NULL);
	for (i = 0; i < ub->ub_npages; i++) {
		if (ub->ub_pages[i] != NULL)
			continue;
		pg = uvm_pagealloc(&ub->ub_obj, ptoa(i), NULL, 0);
		if (pg == NULL)
			goto fail;
		pages[i] = ub->ub_pages[i] = pg;

		if (pmap_enter(pmap_kernel(), ub->ub_kva + ptoa(i),
		    VM_PAGE_TO_PHYS(pg), PROT_READ | PROT_WRITE,
		    PMAP_WIRED | PMAP_CANFAIL | PROT_READ | PROT_WRITE) != 0)
			goto fail;
	}
	pmap_update(pmap_kernel());

	for (i = 0; i < ub->ub_npages; ) {
		if (pages[i] == NULL) {
			i++;
			continue;
		}
		first = i++;
		while (i < ub->ub_npages && pages[i] != NULL)
			i++;
		offset = ptoa(first);
		len = MIN(ptoa(i), ub->ub_size) - offset;
		error = read(cookie, offset, (void *)(ub->ub_kva + offset), len);
		if (error != 0)
			goto fail;
	}
	if (pages[ub->ub_npages - 1] != NULL &&
	    ub->ub_size != ub->ub_capacity)
		memset((void *)(ub->ub_kva + ub->ub_size), 0,
		    ub->ub_capacity - ub->ub_size);

	for (i = 0; i < ub->ub_npages; i++) {
		if ((pg = pages[i]) == NULL)
			continue;
		upc_backing_bits(ub->ub_valid, ptoa(i),
		    MIN(PAGE_SIZE, ub->ub_size - ptoa(i)), 1);
		atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
		atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
	}
	uvm_page_unbusy(pages, ub->ub_npages);

	for (i = 0; i < ub->ub_npages; i++) {
		if ((pg = pages[i]) == NULL)
			continue;
		KASSERT(pg->wire_count == 0 &&
		    (pg->pg_flags & (PQ_ACTIVE | PQ_INACTIVE)) == 0);
		uvm_pageq_inactive(pg);
	}

	KASSERT(ub->ub_obj.uo_npages == ub->ub_npages);
	ub->ub_complete = 1;
	return 0;

fail:
	/*
	 * The managed aliases must be removed before detaching pages from the
	 * object.
	 */
	for (i = 0; i < ub->ub_npages; i++) {
		if (pages[i] != NULL)
			pmap_remove(pmap_kernel(), ub->ub_kva + ptoa(i),
			    ub->ub_kva + ptoa(i + 1));
	}
	pmap_update(pmap_kernel());
	for (i = 0; i < ub->ub_npages; i++) {
		if (pages[i] != NULL)
			uvm_pagefree(pages[i]);
	}
	return error;
}

int
uvm_pc_backing_valid(struct uvm_pc_backing *ub)
{

	rw_assert_anylock(ub->ub_obj.vmobjlock);
	KASSERT(!ub->ub_complete || ub->ub_obj.uo_npages == ub->ub_npages);
	return ub->ub_complete;
}

static int
upc_backing_view(struct uvm_pc_backing *ub, size_t offset, size_t len,
    struct uvm_pc_view *view, int snapshot)
{
	unsigned int i;

	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));

	KASSERT(!ub->ub_held);
	memset(view, 0, sizeof(*view));
	if (len == 0 || len > ub->ub_size || offset > ub->ub_size - len ||
	    !uvm_pc_backing_valid(ub))
		return 0;

	KASSERT(ub->ub_views != UINT_MAX);
	ub->ub_views++;
	view->uv_backing = ub;
	view->uv_data = (void *)(ub->ub_kva + offset);
	view->uv_offset = offset;
	view->uv_size = len;
	view->uv_snapshot = snapshot;

	if (!snapshot) {
		for (i = atop(offset); i < atop(round_page(offset + len)); i++)
			ub->ub_accessed[i / 32] |= (uint32_t)1 << (i % 32);
	}
	return 1;
}

int
uvm_pc_backing_get(struct uvm_pc_backing *ub, size_t offset, size_t len,
    struct uvm_pc_view *view)
{

	return upc_backing_view(ub, offset, len, view, 0);
}

int
uvm_pc_backing_snapshot(struct uvm_pc_backing *ub, size_t offset, size_t len,
    struct uvm_pc_view *view)
{

	return upc_backing_view(ub, offset, len, view, 1);
}

void
uvm_pc_backing_put(struct uvm_pc_view *view, int dirty)
{
	struct uvm_pc_backing *ub = view->uv_backing;

	KASSERT(ub != NULL && rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(ub->ub_complete && ub->ub_views != 0);
	KASSERT(!dirty || !view->uv_snapshot);

	if (dirty)
		upc_backing_dirty(ub, view->uv_offset, view->uv_size);
	ub->ub_views--;
	memset(view, 0, sizeof(*view));
}

void
uvm_pc_backing_page_remove(struct vm_page *pg)
{
	struct uvm_pc_backing *ub = (struct uvm_pc_backing *)pg->uobject;
	unsigned int i = atop(pg->offset);

	KASSERT(UVM_OBJ_IS_PC_BACKING(pg->uobject));
	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(i < ub->ub_npages && ub->ub_pages[i] == pg);
	KASSERT(ub->ub_views == 0);
	KASSERT(ub->ub_dying || (!ub->ub_dirty && !ub->ub_pinned &&
	    (pg->pg_flags & PG_CLEAN) && pg->wire_count == 0));
	/*
	 * A scanner can retain its own next-page pointer, so siblings must
	 * remain untouched.
	 */
	ub->ub_pages[i] = NULL;
	ub->ub_complete = 0;
	ub->ub_accessed[i / 32] &= ~((uint32_t)1 << (i % 32));
	upc_backing_bits(ub->ub_valid, ptoa(i), PAGE_SIZE, 0);

}

int
uvm_pc_backing_page_referenced(struct vm_page *pg, int clear)
{
	struct uvm_pc_backing *ub = (struct uvm_pc_backing *)pg->uobject;
	unsigned int i = atop(pg->offset);
	uint32_t mask = (uint32_t)1 << (i % 32);
	int referenced;

	KASSERT(UVM_OBJ_IS_PC_BACKING(pg->uobject));
	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(i < ub->ub_npages && ub->ub_pages[i] == pg);
	referenced = (ub->ub_accessed[i / 32] & mask) != 0;
	if (clear)
		ub->ub_accessed[i / 32] &= ~mask;
	return referenced;
}

void
uvm_pc_backing_free(struct uvm_pc_backing *ub, int discard)
{
	unsigned int i;

	KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(ub->ub_obj.vmobjlock));
	KASSERT(!ub->ub_held && ub->ub_views == 0);
	KASSERT(discard || !ub->ub_dirty);

	ub->ub_dying = 1;
	/* kp_none releases KVA through uvm_unmap's managed pmap removal. */
	if (ub->ub_kva != 0)
		km_free((void *)ub->ub_kva, ub->ub_capacity, &kv_any, &kp_none);

	for (i = 0; i < ub->ub_npages; i++) {
		if (ub->ub_pages[i] != NULL)
			uvm_pagefree(ub->ub_pages[i]);
	}

	KASSERT(ub->ub_obj.uo_npages == 0);
	KASSERT(RBT_EMPTY(uvm_objtree, &ub->ub_obj.memt));
	/* uvm_obj_destroy would free the borrowed, embedded consumer lock. */
	free(ub, M_TEMP, sizeof(*ub));
}
