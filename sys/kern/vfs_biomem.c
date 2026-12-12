/*	$OpenBSD: vfs_biomem.c,v 1.56 2026/11/08 08:42:55 miod Exp $ */

/*
 * Copyright (c) 2007 Artur Grabowski <art@openbsd.org>
 * Copyright (c) 2012-2016,2019 Bob Beck <beck@openbsd.org>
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
#include <sys/buf.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/mount.h>

#include <uvm/uvm_extern.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#endif

/*
 * Take bufcache_mtx before buf_kva_mtx. The former protects list victims and
 * claims. The latter protects slots, idle mappings and waiter registration.
 * Drop both before calling pmap, pool or VM code.
 */
static struct mutex buf_kva_mtx = MUTEX_INITIALIZER(IPL_BIO);
static vaddr_t buf_kva_start, buf_kva_end;
static TAILQ_HEAD(,buf) buf_valist = TAILQ_HEAD_INITIALIZER(buf_valist);
static int buf_needva;
static uint64_t buf_kva_generation;
static int64_t buf_kva_reserved;

extern struct bcachestats bcstats;

static void buf_kva_check(void);
static void buf_kva_take(struct buf *);
static void buf_kva_notify(void);
static void buf_kva_wait(uint64_t);
static vaddr_t buf_unmap(struct buf *);

void
buf_mem_init(vsize_t size)
{
	buf_kva_start = vm_map_min(kernel_map);
	if (uvm_map(kernel_map, &buf_kva_start, size, NULL,
	    UVM_UNKNOWN_OFFSET, PAGE_SIZE, UVM_MAPFLAG(PROT_NONE,
	    PROT_NONE, MAP_INHERIT_NONE, MADV_NORMAL, 0)))
		panic("%s: can't reserve VM for buffers", __func__);
	buf_kva_end = buf_kva_start + size;
	bcstats.kvaslots = bcstats.kvaslots_avail = size / MAXPHYS;
}

/* Reservations include slots whose removal or installation is in flight. */
static void
buf_kva_check(void)
{

	MUTEX_ASSERT_LOCKED(&buf_kva_mtx);
	KASSERT(bcstats.kvaslots_avail >= 0);
	KASSERT(bcstats.busymapped >= 0);
	KASSERT(buf_kva_reserved >= 0);
	KASSERT(bcstats.kvaslots == bcstats.kvaslots_avail +
	    bcstats.busymapped + buf_kva_reserved);
}

int64_t
buf_kva_avail(void)
{
	int64_t avail;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	mtx_enter(&buf_kva_mtx);
	avail = bcstats.kvaslots_avail;
	mtx_leave(&buf_kva_mtx);
	return (avail);
}

void
buf_kva_stats(struct bcachestats *dst)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	mtx_enter(&buf_kva_mtx);
	dst->busymapped = bcstats.busymapped;
	dst->kvaslots = bcstats.kvaslots;
	dst->kvaslots_avail = bcstats.kvaslots_avail;
	mtx_leave(&buf_kva_mtx);
}

/* Threads that can use reserved slots wait for a different condition. */
static void
buf_kva_notify(void)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	MUTEX_ASSERT_LOCKED(&buf_kva_mtx);

	buf_kva_generation++;
	if (buf_needva) {
		buf_needva = 0;
		wakeup(&buf_needva);
	}
	bufcache_kva_wakeup(bcstats.kvaslots_avail);
}

/* Also called when clearing the final claim makes a mapping available. */
void
buf_kva_wakeup(void)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	mtx_enter(&buf_kva_mtx);
	buf_kva_notify();
	mtx_leave(&buf_kva_mtx);
}

/*
 * The scan took the cache mutex before the KVA mutex. Drop them in reverse
 * order before waiting. A newly available slot advances the generation even
 * if no waiter has yet registered.
 */
static void
buf_kva_wait(uint64_t generation)
{

	mtx_enter(&buf_kva_mtx);
	if (generation == buf_kva_generation) {
		buf_needva = 1;
		(void)msleep_nsec(&buf_needva, &buf_kva_mtx, PRIBIO,
		    "buf_needva", INFSLP);
	}
	mtx_leave(&buf_kva_mtx);
}

static void
buf_kva_take(struct buf *bp)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	MUTEX_ASSERT_LOCKED(&buf_kva_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	KASSERT(bp->b_data != NULL);
	KASSERT(bp->b_valist.tqe_prev != NULL);

	TAILQ_REMOVE(&buf_valist, bp, b_valist);
	bp->b_valist.tqe_next = NULL;
	bp->b_valist.tqe_prev = NULL;
	bcstats.kvaslots_avail--;
}

/* A claimed buffer keeps its mapping and private page object stable. */
int
buf_map_mpsafe(struct buf *bp)
{

	if (bp->b_data != NULL)
		return (1);
#ifdef __HAVE_PMAP_MPSAFE_KENTER
	/* Temporary bread_cluster aliases still need the kernel lock. */
	return (bp->b_pobj == &bp->b_uobj);
#else
	return (0);
#endif
}

/*
 * The caller has claimed and dequeued the header. Keep an existing kernel
 * lock. Acquire it only for MD or shared-object mappings that require it.
 * Drop cache and KVA mutexes before mapping or entering VM.
 */
void
buf_acquire(struct buf *bp)
{
	int ownkernel = 0;

	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	KASSERT((bp->b_flags & B_BUSY) == 0);
	mtx_enter(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	mtx_leave(&bufcache_mtx);
#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held() && !buf_map_mpsafe(bp);
#endif
	if (ownkernel)
		KERNEL_LOCK();
	SET(bp->b_flags, B_BUSY);
	buf_map(bp);
	if (ownkernel)
		KERNEL_UNLOCK();
}

/* Acquire without allocating a mapping. Preserve any mapping it had. */
void
buf_acquire_nomap(struct buf *bp)
{

	splassert(IPL_BIO);
	mtx_enter(&bufcache_mtx);
	buf_acquire_nomap_locked(bp);
	mtx_leave(&bufcache_mtx);
}

/*
 * Called under the buffer-cache mutex after claiming and dequeuing. Never
 * sleeps or allocates a mapping.
 */
void
buf_acquire_nomap_locked(struct buf *bp)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	KASSERT((bp->b_flags & B_BUSY) == 0);

	SET(bp->b_flags, B_BUSY);
	mtx_enter(&buf_kva_mtx);
	if (bp->b_data != NULL) {
		buf_kva_take(bp);
		bcstats.busymapped++;
	}
	buf_kva_check();
	mtx_leave(&buf_kva_mtx);
}

void
buf_map(struct buf *bp)
{
	struct buf *vbp;
	struct vm_page *pg;
	vaddr_t va = 0;
	uint64_t generation;
	unsigned long i;

	KASSERT(!ISSET(READ_ONCE(bp->b_flags), B_PAGEIO));
	KASSERT(ISSET(READ_ONCE(bp->b_flags), B_BUSY));
	/*
	 * Other machine-dependent implementations and shared objects require
	 * the caller to hold the kernel lock.
	 */
	if (!buf_map_mpsafe(bp))
		KERNEL_ASSERT_LOCKED();

	for (;;) {
		mtx_enter(&bufcache_mtx);
		mtx_enter(&buf_kva_mtx);
		KASSERT(bp->b_cflags & BUF_CLAIMED);
		if (bp->b_data != NULL) {
			buf_kva_take(bp);
			bcstats.busymapped++;
			buf_kva_check();
			mtx_leave(&buf_kva_mtx);
			mtx_leave(&bufcache_mtx);
			return;
		}

		vbp = NULL;
		/*
		 * First use the preallocated space until we run out.
		 * Then take a slot from an idle buffer, keeping the last
		 * few slots for the syncer and the cleaner.
		 */
		if (buf_kva_start < buf_kva_end) {
			va = buf_kva_start;
			buf_kva_start += MAXPHYS;
			bcstats.kvaslots_avail--;
		} else if (curproc == syncerproc || curproc == cleanerproc ||
		    bcstats.kvaslots_avail > RESERVE_SLOTS) {
			TAILQ_FOREACH(vbp, &buf_valist, b_valist) {
				if (bp == vbp || (vbp->b_cflags & BUF_CLAIMED))
					continue;
				vbp->b_cflags |= BUF_CLAIMED;
				va = (vaddr_t)vbp->b_data;
				buf_kva_take(vbp);
				break;
			}
		}
		if (va != 0) {
			buf_kva_reserved++;
			buf_kva_check();
			mtx_leave(&buf_kva_mtx);
			mtx_leave(&bufcache_mtx);
			break;
		}
		generation = buf_kva_generation;
		mtx_leave(&buf_kva_mtx);
		mtx_leave(&bufcache_mtx);
		buf_kva_wait(generation);
	}

	/* The victim and its VA stay private through the full shootdown. */
	if (vbp != NULL)
		va = buf_unmap(vbp);
	for (i = 0; i < atop(bp->b_bufsize); i++) {
		pg = uvm_pagelookup(bp->b_pobj, bp->b_poffs + ptoa(i));
		KASSERT(pg != NULL);
		KASSERT(pg->wire_count == 1);
		pmap_kenter_pa(va + ptoa(i), VM_PAGE_TO_PHYS(pg),
		    PROT_READ | PROT_WRITE);
	}
	pmap_update(pmap_kernel());

	mtx_enter(&buf_kva_mtx);
	bp->b_data = (caddr_t)va;
	buf_kva_reserved--;
	bcstats.busymapped++;
	buf_kva_check();
	mtx_leave(&buf_kva_mtx);
}

/* Release the mapping and buffer together under bufcache_mtx. */
void
buf_release(struct buf *bp)
{
	int clean, mapped;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	KASSERT(!ISSET(READ_ONCE(bp->b_flags), B_PAGEIO));
	KASSERT(ISSET(READ_ONCE(bp->b_flags), B_BUSY));
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	mtx_enter(&buf_kva_mtx);
	mapped = bp->b_data != NULL;
	if (mapped) {
		KASSERT(bp->b_valist.tqe_prev == NULL);
		bcstats.busymapped--;
		TAILQ_INSERT_TAIL(&buf_valist, bp, b_valist);
		bcstats.kvaslots_avail++;
		buf_kva_check();
	}
	CLR(bp->b_flags,
	    B_BUSY | B_AGE | B_ASYNC | B_NOCACHE | B_DEFERRED | B_BACKGROUND);
	clean = buf_unclaim_locked(bp);
	if (mapped)
		buf_kva_notify();
	else if (clean)
		bufcache_kva_wakeup(bcstats.kvaslots_avail);
	mtx_leave(&buf_kva_mtx);
}

/*
 * Keep the claim and a private KVA reservation while freeing pages. A
 * detached header with a slot becomes a placeholder only after removing pmap
 * mappings and freeing VM pages. buf_put then drops the claim.
 *
 * We cannot discard the slot because there is no way to recover its
 * address. Put the header at the front of the list so the next buffer
 * can reuse the slot without taking a mapping from a cached buffer.
 * Return nonzero if the header must be freed later.
 */
int
buf_dealloc_mem(struct buf *bp)
{
	caddr_t data;
	int ownkernel = 0;

	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	splassert(IPL_BIO);

	mtx_enter(&bufcache_mtx);
	mtx_enter(&buf_kva_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	data = bp->b_data;
	if (data != NULL) {
		if (ISSET(bp->b_flags, B_BUSY)) {
			KASSERT(bp->b_valist.tqe_prev == NULL);
			bcstats.busymapped--;
		} else
			buf_kva_take(bp);
		buf_kva_reserved++;
		bp->b_data = NULL;
	}
	buf_kva_check();
	mtx_leave(&buf_kva_mtx);
	mtx_leave(&bufcache_mtx);

	/* Only MD removal that requires the kernel lock takes it here. */
#if defined(MULTIPROCESSOR) && !defined(__HAVE_PMAP_MPSAFE_KENTER)
	ownkernel = data != NULL && !_kernel_lock_held();
#endif
	if (ownkernel)
		KERNEL_LOCK();
	if (data != NULL) {
		pmap_kremove((vaddr_t)data, bp->b_bufsize);
		pmap_update(pmap_kernel());
	}
	if (ownkernel)
		KERNEL_UNLOCK();
	if (bp->b_pobj != NULL)
		buf_free_pages(bp);
	if (data == NULL)
		return (0);

	CLR(bp->b_flags, B_BUSY);
	SET(bp->b_flags, B_RELEASED);
	mtx_enter(&bufcache_mtx);
	mtx_enter(&buf_kva_mtx);
	bp->b_data = data;
	buf_kva_reserved--;
	TAILQ_INSERT_HEAD(&buf_valist, bp, b_valist);
	bcstats.kvaslots_avail++;
	buf_kva_check();
	buf_kva_notify();
	mtx_leave(&buf_kva_mtx);
	mtx_leave(&bufcache_mtx);
	return (1);
}

/* Used only by bread_cluster with its existing buffer and VM locking. */
void
buf_fix_mapping(struct buf *bp, vsize_t newsize)
{
	vaddr_t va = (vaddr_t)bp->b_data;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	if (newsize < bp->b_bufsize) {
		pmap_kremove(va + newsize, bp->b_bufsize - newsize);
		pmap_update(pmap_kernel());
		/* Lost pages belong to the other buffers in the cluster. */
		bp->b_bufsize = newsize;
	}
}

/* The caller already detached and reserved the claimed victim's slot. */
static vaddr_t
buf_unmap(struct buf *bp)
{
	vaddr_t va = (vaddr_t)bp->b_data;
	int released;

#ifndef __HAVE_PMAP_MPSAFE_KENTER
	KERNEL_ASSERT_LOCKED();
#endif
	KASSERT(!ISSET(READ_ONCE(bp->b_flags), B_PAGEIO));
	KASSERT(!ISSET(READ_ONCE(bp->b_flags), B_BUSY));
	KASSERT(va != 0);
	KASSERT(bp->b_valist.tqe_prev == NULL);
	released = ISSET(READ_ONCE(bp->b_flags), B_RELEASED);
	if (!released) {
		pmap_kremove(va, bp->b_bufsize);
		pmap_update(pmap_kernel());
	}
	bp->b_data = NULL;
	buf_unclaim(bp);
	/*
	 * The released buffer header is no longer in a lookup tree or on a
	 * list.
	 */
	if (released)
		pool_put(&bufpool, bp);
	return (va);
}

/*
 * Keep the new header and object private until buf_attach. The reservation
 * covers all pages while allocating without cache or KVA mutexes.
 */
void
buf_alloc_pages(struct buf *bp, vsize_t size)
{
	int i;

	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	KASSERT(size == round_page(size));
	KASSERT(bp->b_pobj == NULL);
	KASSERT(bp->b_data == NULL);
	KASSERT(bp->b_vp == NULL);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	uvm_obj_init(&bp->b_uobj, &bufcache_pager, 1);

	/*
	 * Try to allocate without waiting. If that fails, discard some
	 * clean buffers and try again. Finally, let the page daemon find
	 * memory for us.
	 */
	do {
		i = uvm_pagealloc_multi(&bp->b_uobj, 0, size,
		    UVM_PLA_NOWAIT | UVM_PLA_NOWAKE);
		if (i == 0)
			break;
	} while (bufbackoff(&dma_constraint, atop(size)) >= atop(size));
	if (i != 0)
		i = uvm_pagealloc_multi(&bp->b_uobj, 0, size, UVM_PLA_WAITOK);
	if (i != 0)
		panic("uvm_pagealloc_multi unable to allocate a buf_object "
		    "of size %lu", size);

	bp->b_pobj = &bp->b_uobj;
	bp->b_poffs = 0;
	bp->b_bufsize = size;
	bufcache_countpages(atop(size));
}

void
buf_free_pages(struct buf *bp)
{
	struct uvm_object *uobj = bp->b_pobj;
#ifdef DIAGNOSTIC
	struct vm_page *pg;
#endif

	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	KASSERT(bp->b_data == NULL);
	KASSERT(uobj == &bp->b_uobj);
	KASSERT(uobj->uo_refs == 1);
	KASSERT(uobj->uo_npages == atop(bp->b_bufsize));
#ifdef DIAGNOSTIC
	mtx_enter(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	mtx_leave(&bufcache_mtx);
	/*
	 * Cluster children retain their original
	 * nonzero offset after partition.
	 */
	pg = RBT_MIN(uvm_objtree, &uobj->memt);
	KASSERT(pg != NULL && pg->offset == bp->b_poffs);
#endif

	/*
	 * Only this complete claimed object is freed
	 * (never a live cluster alias).
	 */
	uvm_obj_free(uobj);
	bp->b_pobj = NULL;
	bp->b_poffs = 0;
	bufcache_countpages(-(int64_t)atop(bp->b_bufsize));
}
