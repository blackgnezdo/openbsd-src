/*	$OpenBSD: uvm_pager.c,v 1.102 2026/11/20 16:48:12 renaud Exp $	*/
/*	$NetBSD: uvm_pager.c,v 1.36 2000/11/27 18:26:41 chs Exp $	*/

/*
 * Copyright (c) 1997 Charles D. Cranor and Washington University.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * from: Id: uvm_pager.c,v 1.1.2.23 1998/02/02 20:38:06 chuck Exp
 */

/*
 * uvm_pager.c: generic functions used to assist the pagers.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/buf.h>
#include <sys/atomic.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>

const struct uvm_pagerops *uvmpagerops[] = {
	&aobj_pager,
	&uvm_deviceops,
	&uvm_vnodeops,
};

/*
 * the pager map: provides KVA for I/O
 *
 * Each uvm_pseg has room for MAX_PAGERMAP_SEGS pager io space of
 * MAXBSIZE bytes.
 *
 * The number of uvm_pseg instances is dynamic using an array segs.
 * At most UVM_PSEG_COUNT instances can exist.
 *
 * psegs[0/1] always exist (so that the pager can always map in pages).
 * psegs[0/1] element 0/1 are always reserved for the pagedaemon.
 *
 * Any other pseg is automatically created when no space is available
 * and automatically destroyed when it is no longer in use.
 */
#define MAX_PAGER_SEGS	16
#define PSEG_NUMSEGS	(PAGER_MAP_SIZE / MAX_PAGER_SEGS / MAXBSIZE)
struct uvm_pseg {
	/* Start of virtual space; 0 if not inited. */
	vaddr_t	start;
	/* Bitmap of the segments in use in this pseg. */
	int	use;
};
struct	mutex uvm_pseg_lck;
struct	uvm_pseg psegs[PSEG_NUMSEGS];

#define UVM_PSEG_FULL(pseg)	((pseg)->use == (1 << MAX_PAGER_SEGS) - 1)
#define UVM_PSEG_EMPTY(pseg)	((pseg)->use == 0)
#define UVM_PSEG_INUSE(pseg,id)	(((pseg)->use & (1 << (id))) != 0)

void		uvm_pseg_init(struct uvm_pseg *);
vaddr_t		uvm_pseg_get(int);
void		uvm_pseg_release(vaddr_t);

/*
 * uvm_pager_init: init pagers (at boot time)
 */
void
uvm_pager_init(void)
{
	int lcv;

	/* init pager map */
	uvm_pseg_init(&psegs[0]);
	uvm_pseg_init(&psegs[1]);
	mtx_init(&uvm_pseg_lck, IPL_VM);

	/* init ASYNC I/O queue */
	TAILQ_INIT(&uvm.aio_done);

	/* call pager init functions */
	for (lcv = 0 ; lcv < sizeof(uvmpagerops)/sizeof(struct uvm_pagerops *);
	    lcv++) {
		if (uvmpagerops[lcv]->pgo_init)
			uvmpagerops[lcv]->pgo_init();
	}
}

/*
 * Initialize a uvm_pseg.
 *
 * May fail, in which case seg->start == 0.
 *
 * Caller locks uvm_pseg_lck.
 */
void
uvm_pseg_init(struct uvm_pseg *pseg)
{
	KASSERT(pseg->start == 0);
	KASSERT(pseg->use == 0);
	pseg->start = (vaddr_t)km_alloc(MAX_PAGER_SEGS * MAXBSIZE,
	    &kv_any, &kp_none, &kd_trylock);
}

int
uvm_pseg_reserve_available(void)
{
	int count = 0;
	int i, j;

	KASSERT(curproc == uvm.pagedaemon_proc);

	for (i = 0; i < 2; i++) {
		for (j = 0; j < 2; j++) {
			if (!UVM_PSEG_INUSE(&psegs[i], j))
				count++;
		}
	}

	return count;
}

/*
 * Acquire a pager map segment.
 *
 * Returns a vaddr for paging. 0 on failure.
 *
 * Caller does not lock.
 */
vaddr_t
uvm_pseg_get(int flags)
{
	struct uvm_pseg *pseg;
	int i, use_reserve = 0;

	mtx_enter(&uvm_pseg_lck);

pager_seg_restart:
	/* Find first pseg that has room. */
	for (pseg = &psegs[0]; pseg != &psegs[PSEG_NUMSEGS]; pseg++) {
		if (UVM_PSEG_FULL(pseg))
			continue;

		if (pseg->start == 0) {
			/* Need initialization. */
			uvm_pseg_init(pseg);
			if (pseg->start == 0)
				goto pager_seg_fail;
		}

		/* Keep indexes 0,1 reserved for pagedaemon. */
		if ((pseg == &psegs[0] || pseg == &psegs[1]) && !use_reserve)
			i = 2;
		else
			i = 0;

		for (; i < MAX_PAGER_SEGS; i++) {
			if (!UVM_PSEG_INUSE(pseg, i)) {
				pseg->use |= 1 << i;
				mtx_leave(&uvm_pseg_lck);
				return pseg->start + i * MAXBSIZE;
			}
		}
	}

	/*
	 * Let the pagdeamon dig into its reserve if we couldn't get a
	 * "normal" slot.
	 */
	if (curproc == uvm.pagedaemon_proc && !use_reserve) {
		use_reserve = 1;
		goto pager_seg_restart;
	}

pager_seg_fail:
	if ((flags & UVMPAGER_MAPIN_WAITOK) != 0) {
		msleep_nsec(&psegs, &uvm_pseg_lck, PVM, "pagerseg", INFSLP);
		goto pager_seg_restart;
	}

	mtx_leave(&uvm_pseg_lck);
	return 0;
}

/*
 * Release a pager map segment.
 *
 * Caller does not lock.
 *
 * Deallocates pseg if it is no longer in use.
 */
void
uvm_pseg_release(vaddr_t segaddr)
{
	int id;
	struct uvm_pseg *pseg;
	vaddr_t va = 0;

	mtx_enter(&uvm_pseg_lck);
	for (pseg = &psegs[0]; pseg != &psegs[PSEG_NUMSEGS]; pseg++) {
		if (pseg->start <= segaddr &&
		    segaddr < pseg->start + MAX_PAGER_SEGS * MAXBSIZE)
			break;
	}
	KASSERT(pseg != &psegs[PSEG_NUMSEGS]);

	id = (segaddr - pseg->start) / MAXBSIZE;
	KASSERT(id >= 0 && id < MAX_PAGER_SEGS);

	/* test for no remainder */
	KDASSERT(segaddr == pseg->start + id * MAXBSIZE);


	KASSERT(UVM_PSEG_INUSE(pseg, id));

	pseg->use &= ~(1 << id);
	wakeup(&psegs);

	if ((pseg != &psegs[0] && pseg != &psegs[1]) && UVM_PSEG_EMPTY(pseg)) {
		va = pseg->start;
		pseg->start = 0;
	}

	mtx_leave(&uvm_pseg_lck);

	if (va) {
		km_free((void *)va, MAX_PAGER_SEGS * MAXBSIZE,
		    &kv_any, &kp_none);
	}
}

/*
 * uvm_pagermapin: map pages into KVA for I/O that needs mappings
 *
 * We basically just km_valloc a blank map entry to reserve the space in the
 * kernel map and then use pmap_enter() to put the mappings in by hand.
 */
vaddr_t
uvm_pagermapin(struct vm_page **pps, int npages, int flags)
{
	vaddr_t kva, cva;
	vm_prot_t prot;
	vsize_t size;
	struct vm_page *pp;

#if defined(__HAVE_PMAP_DIRECT)
	/*
	 * Use direct mappings for single page, unless there is a risk
	 * of aliasing.
	 */
	if (npages == 1 && PMAP_PREFER_ALIGN() == 0) {
		KASSERT(pps[0]);
		KASSERT(pps[0]->pg_flags & PG_BUSY);
		return pmap_map_direct(pps[0]);
	}
#endif

	prot = PROT_READ;
	if (flags & UVMPAGER_MAPIN_READ)
		prot |= PROT_WRITE;
	size = ptoa(npages);

	KASSERT(size <= MAXBSIZE);

	kva = uvm_pseg_get(flags);
	if (kva == 0)
		return 0;

	for (cva = kva ; size != 0 ; size -= PAGE_SIZE, cva += PAGE_SIZE) {
		pp = *pps++;
		KASSERT(pp);
		KASSERT(pp->pg_flags & PG_BUSY);
		while (pmap_enter(pmap_kernel(), cva, VM_PAGE_TO_PHYS(pp),
		    prot, PMAP_WIRED | PMAP_CANFAIL | prot) != 0) {
		    	if (flags & UVMPAGER_MAPIN_WAITOK)
		    		uvm_wait("pgrmapin");
			else {
				pmap_remove(pmap_kernel(), kva, cva);
				pmap_update(pmap_kernel());
				uvm_pseg_release(kva);
				return 0;
			}
		}
	}
	pmap_update(pmap_kernel());
	return kva;
}

/*
 * uvm_pagermapout: remove KVA mapping
 *
 * We remove our mappings by hand and then remove the mapping.
 */
void
uvm_pagermapout(vaddr_t kva, int npages)
{
#if defined(__HAVE_PMAP_DIRECT)
	/*
	 * Use direct mappings for single page, unless there is a risk
	 * of aliasing.
	 */
	if (npages == 1 && PMAP_PREFER_ALIGN() == 0) {
		pmap_unmap_direct(kva);
		return;
	}
#endif

	pmap_remove(pmap_kernel(), kva, kva + ((vsize_t)npages << PAGE_SHIFT));
	pmap_update(pmap_kernel());
	uvm_pseg_release(kva);

}

/*
 * uvm_mk_pcluster builds a pageout cluster. A pager can use this routine,
 * supply its own pgo_mk_pcluster, or leave the hook NULL to disable clustering.
 * The caller write-locks the object, marks the center page busy, write-protects
 * it and enters with no page queue node lock. Each neighbouring page's deferred
 * queue operations use its own node lock. The object stays locked through pmap
 * operations and return. The cluster pages are returned busy. If the caller
 * drops the object lock it must check PG_WANTED and PG_RELEASED when making
 * them available again.
 *
 * PGO_ALLPAGES allows any offset in the object. Otherwise lo and hi bound the
 * range. PGO_DOACTCLUST includes active pages. PGO_FREE marks pages PG_RELEASED
 * for asynchronous disposal and the caller must clean up on error. Clearing the
 * PG_CLEANCHK hint when using PGO_DOACTCLUST reduces unnecessary pmap calls.
 */

struct vm_page **
uvm_mk_pcluster(struct uvm_object *uobj, struct vm_page **pps, int *npages,
    struct vm_page *center, int flags, voff_t mlo, voff_t mhi)
{
	struct vm_page **ppsp, *pclust;
	voff_t lo, hi, curoff;
	int center_idx, forward, incr, modified;

	KASSERT(rw_write_held(uobj->vmobjlock));

	/* 
	 * center page should already be busy and write protected.  XXX:
	 * suppose page is wired?  if we lock, then a process could
	 * fault/block on it.  if we don't lock, a process could write the
	 * pages in the middle of an I/O.  (consider an msync()).  let's
	 * lock it for now (better to delay than corrupt data?).
	 */
	/* get cluster boundaries, check sanity, and apply our limits as well.*/
	uobj->pgops->pgo_cluster(uobj, center->offset, &lo, &hi);
	if ((flags & PGO_ALLPAGES) == 0) {
		if (lo < mlo)
			lo = mlo;
		if (hi > mhi)
			hi = mhi;
	}
	if ((hi - lo) >> PAGE_SHIFT > *npages) { /* pps too small, bail out! */
		pps[0] = center;
		*npages = 1;
		return pps;
	}

	/* now determine the center and attempt to cluster around the edges */
	center_idx = (center->offset - lo) >> PAGE_SHIFT;
	pps[center_idx] = center;	/* plug in the center page */
	ppsp = &pps[center_idx];
	*npages = 1;

	/*
	 * attempt to cluster around the left [backward], and then 
	 * the right side [forward].    
	 *
	 * note that for inactive pages (pages that have been deactivated)
	 * there are no valid mappings and PG_CLEAN should be up to date.
	 * [i.e. there is no need to query the pmap with pmap_is_modified
	 * since there are no mappings].
	 */
	for (forward  = 0 ; forward <= 1 ; forward++) {
		incr = forward ? PAGE_SIZE : -PAGE_SIZE;
		curoff = center->offset + incr;
		for ( ;(forward == 0 && curoff >= lo) ||
		       (forward && curoff < hi);
		      curoff += incr) {

			pclust = uvm_pagelookup(uobj, curoff); /* lookup page */
			if (pclust == NULL) {
				break;			/* no page */
			}
			/*
			 * Wired pages cannot be added to the cluster. Their
			 * mappings must survive until unwire, and a protection
			 * fault would acquire another wire.
			 */
			if (pclust->wire_count != 0 ||
			    (pclust->pg_flags & PG_WRITEIMAGE))
				break;
			/* handle active pages */
			/* NOTE: inactive pages don't have pmap mappings */
			if ((uvm_pageq_state(pclust) & PQ_INACTIVE) == 0) {
				if ((flags & PGO_DOACTCLUST) == 0) {
					/* dont want mapped pages at all */
					break;
				}

				/* make sure "clean" bit is sync'd */
				if ((pclust->pg_flags & PG_CLEANCHK) == 0) {
					if ((pclust->pg_flags & (PG_CLEAN|PG_BUSY))
					   == PG_CLEAN) {
						modified = pmap_is_modified(pclust);
						if (modified)
							atomic_clearbits_int(
							    &pclust->pg_flags,
							    PG_CLEAN);
					}
					/* now checked */
					atomic_setbits_int(&pclust->pg_flags,
					    PG_CLEANCHK);
				}
			}

			/* is page available for cleaning and does it need it */
			if ((pclust->pg_flags & (PG_CLEAN|PG_BUSY)) != 0) {
				break;	/* page is already clean or is busy */
			}

			/* yes!   enroll the page in our array */
			uvm_page_busy_enter(pclust);
			UVM_PAGE_OWN(pclust, "uvm_mk_pcluster");

			/*
			 * If we want to free after io is done, and we're
			 * async, set the released flag
			 */
			if ((flags & (PGO_FREE|PGO_SYNCIO|PGO_PUTSYNC)) == PGO_FREE)
				atomic_setbits_int(&pclust->pg_flags,
				    PG_RELEASED);

			/*
			 * The object lock and BUSY state retain this neighbor.
			 */
			pmap_page_protect(pclust, PROT_READ);
			if (!forward) {
				ppsp--;			/* back up one page */
				*ppsp = pclust;
			} else {
				/* move forward one page */
				ppsp[*npages] = pclust;
			}
			(*npages)++;
		}
	}
	
	/*
	 * done!  return the cluster array to the caller!!!
	 */
	return ppsp;
}

/*
 * uvm_pager_put writes the dirty, busy center page pg to backing storage for
 * uobj, clustering neighbouring pages where possible. The caller holds the
 * center page's node lock and supplies ppsp_ptr with space for npages pointers.
 * PGO_ALLPAGES selects the whole object. Otherwise start and stop limit the
 * range. PGO_DOACTCLUST includes active pages. PGO_SYNCIO requests synchronous
 * I/O. PGO_PDFREECLUST drops the cluster after success for the pagedaemon.
 * PGO_FREE requests that asynchronous completion free the pages.
 *
 * The routine returns the pager status with the page queues unlocked. An error
 * other than VM_PAGER_PEND or VM_PAGER_OK drops the cluster, leaving only the
 * center page for the caller to unbusy. On success without PGO_PDFREECLUST, the
 * caller receives busy pages and handles wanted and released pages when
 * unbusying them.
 */
int
uvm_pager_put(struct uvm_object *uobj, struct vm_page *pg,
    struct vm_page ***ppsp_ptr, int *npages, int flags,
    voff_t start, voff_t stop)
{
	int result;
	struct vm_page **ppsp = *ppsp_ptr;

	KASSERT(uobj != NULL && pg != NULL);
	KASSERT(rw_write_held(uobj->vmobjlock));
	/* Neighbors can belong to other nodes. Never nest node locks. */
	uvm_pageq_unlock(uvm_pageq_nodeof(pg));

	/* Synchronous return is distinct from permission to wait for KVA. */
	if (UVM_OBJ_IS_VNODE(uobj)
#ifdef UPC
	    && ((((struct uvm_vnode *)uobj)->u_flags & UVM_VNODE_PC) == 0)
#endif
	    )
		flags |= PGO_PUTSYNC;

	/*
	 * attempt to build a cluster for pageout using its
	 * make-put-cluster function (if it has one).
	 */
	if (uobj->pgops->pgo_mk_pcluster) {
		ppsp = uobj->pgops->pgo_mk_pcluster(uobj, ppsp,
		    npages, pg, flags, start, stop);
		*ppsp_ptr = ppsp;  /* update caller's pointer */
	} else {
		ppsp[0] = pg;
		*npages = 1;
	}


	/*
	 * now attempt the I/O.   if we have a failure and we are
	 * clustered, we will drop the cluster and try again.
	 */
	result = uobj->pgops->pgo_put(uobj, ppsp, *npages, flags);

	/*
	 * we have attempted the I/O.
	 *
	 * if the I/O was a success then:
	 * 	if !PGO_PDFREECLUST, we return the cluster to the 
	 *		caller (who must un-busy all pages)
	 *	else we un-busy cluster pages for the pagedaemon
	 *
	 * if I/O is pending (async i/o) then we return the pending code.
	 * [in this case the async i/o done function must clean up when
	 *  i/o is done...]
	 */
	if (result == VM_PAGER_PEND || result == VM_PAGER_OK) {
		if (result == VM_PAGER_OK && (flags & PGO_PDFREECLUST)) {
			/* drop cluster */
			uvm_pager_dropcluster(uobj, ppsp, npages,
			    PGO_PDFREECLUST);
		}
		return (result);
	}

	/*
	 * a pager error occurred (even after dropping the cluster, if there
	 * was one).
	 */
	uvm_pager_dropcluster(uobj, ppsp, npages, 0);

	return result;
}

/*
 * uvm_pager_dropcluster: drop a cluster we have built (because we 
 * got an error, or, if PGO_PDFREECLUST we are un-busying the
 * cluster pages on behalf of the pagedaemon).
 *
 * => uobj is a non-swap-backed object
 * => page queues are not locked
 * => pg is our page of interest (the one we clustered around, can be null)
 * => ppsp/npages is our current cluster
 * => flags: PGO_PDFREECLUST: pageout was a success: un-busy cluster
 *	pages on behalf of the pagedaemon.
 */
void
uvm_pager_dropcluster(struct uvm_object *uobj, struct vm_page **ppsp,
    int *npages, int flags)
{
	int lcv;

	KASSERT(rw_write_held(uobj->vmobjlock));

	for (lcv = 0 ; lcv < *npages ; lcv++) {
		/* skip empty slot */
		if (ppsp[lcv] == NULL)
			continue;

		/* did someone want the page while we had it busy-locked? */
		if (ppsp[lcv]->pg_flags & PG_WANTED) {
			wakeup(ppsp[lcv]);
		}

		/* if page was released, release it.  otherwise un-busy it */
		if (ppsp[lcv]->pg_flags & PG_RELEASED &&
		    ppsp[lcv]->pg_flags & PQ_ANON) {
				/* kills anon and frees pg */
				uvm_anon_release(ppsp[lcv]->uanon);
				continue;
		} else {
			/*
			 * if we were planning on async io then we would
			 * have PG_RELEASED set, clear that with the others.
			 */
			uvm_page_busy_leave(ppsp[lcv], PG_BUSY|PG_WANTED|PG_FAKE|PG_RELEASED);
			UVM_PAGE_OWN(ppsp[lcv], NULL);
		}

		/*
		 * if we are operating on behalf of the pagedaemon and we 
		 * had a successful pageout update the page!
		 */
		if (flags & PGO_PDFREECLUST) {
#ifdef UPC
			/* UPC retains the dirty charge until its output completes. */
			KASSERT((ppsp[lcv]->pg_flags & PG_FILECACHE) == 0);
#endif
			pmap_clear_reference(ppsp[lcv]);
			pmap_clear_modify(ppsp[lcv]);
			atomic_setbits_int(&ppsp[lcv]->pg_flags, PG_CLEAN);
		}
	}
}

/*
 * interrupt-context iodone handler for single-buf i/os
 * or the top-level buf of a nested-buf i/o.
 *
 * => must be at splbio().
 */

void
uvm_aio_biodone(struct buf *bp)
{
	splassert(IPL_BIO);

	/* reset b_iodone for when this is a single-buf i/o. */
	bp->b_iodone = uvm_aio_aiodone;

	mtx_enter(&uvm.aiodoned_lock);
	TAILQ_INSERT_TAIL(&uvm.aio_done, bp, b_freelist);
	wakeup(&uvm.aiodoned);
	mtx_leave(&uvm.aiodoned_lock);
}

/*
 * uvm_swap_dropcluster: drop a cluster we have built (because we
 * got an error, or, we are un-busying the cluster pages on behalf
 * of the pagedaemon.
 */
int
uvm_swap_dropcluster(struct vm_page **pgs, int npages, int error, vaddr_t kva)
{
	struct vm_page *pg;
	struct rwlock *slock = NULL;
	int i, slot = -1, freed = 0, swpgonly = 0;
#ifdef UVM_SWAP_ENCRYPT
	struct swapdev *sdp = NULL;
#endif

	for (i = 0; i < npages; i++) {
		int anon_disposed = 0;

		pg = pgs[i];
		KASSERT((pg->pg_flags & PG_FAKE) == 0);
		KASSERT((pg->uanon != NULL && pg->uobject == NULL) ||
			(pg->pg_flags & PQ_AOBJ) != 0);
		/*
		 * lock each page's object (or anon) individually since
		 * each page may need a different lock.
		 */
		if (pg->uobject != NULL) {
			slock = pg->uobject->vmobjlock;
		} else {
			slock = pg->uanon->an_lock;
		}

		rw_enter(slock, RW_WRITE);
		/*
		 * If the corresponding anon has been freed while this
		 * page was PG_BUSY, free it below.
		 */
		anon_disposed = (pg->pg_flags & PG_RELEASED) != 0;
		KASSERT(!anon_disposed || pg->uobject != NULL ||
		    pg->uanon->an_ref == 0);

		if (error) {
			/*
			 * ENOMEM indicates a shortage of resources in
			 * which case no I/O have been initiated for the
			 * given cluster.
			 */
			if (error != ENOMEM && i == 0) {
				if (pg->uobject != NULL) {
					slot = uao_find_swslot(pg->uobject,
					    pg->offset >> PAGE_SHIFT);
				} else {
					slot = pg->uanon->an_swslot;
				}
				/* for hard failures return the first slot. */
				KASSERT(slot);
			}
#ifdef UVM_SWAP_ENCRYPT
			/* IO failed, decrypt the page before unbusying it. */
			if (error != ENOMEM && (pg->pg_flags & PQ_ENCRYPT)) {
				caddr_t data;
				int rv __unused;

				if (sdp == NULL)
					sdp = uvm_swap_getsdp(slot);

				data = (caddr_t)(kva + (vsize_t)i * PAGE_SIZE);
				rv = uvm_swap_decryptpg(sdp, data, data,
				    slot + i);
				KASSERT(rv == 0);
				atomic_clearbits_int(&pg->pg_flags, PQ_ENCRYPT);
			}
#endif
			/*
			 * for failed swap-backed pageouts we need to
			 * reset pg's swslot to 0.
			 */
			if (pg->uobject != NULL)
				uao_set_swslot(pg->uobject,
				    pg->offset >> PAGE_SHIFT, 0);
			else
				pg->uanon->an_swslot = 0;
		} else if (pg->uobject != NULL || !anon_disposed) {
			/*
			 * The page has been successfully written to swap.
			 * Release it now: mark it PG_RELEASED and let
			 * uvm_page_unbusy() free it.
			 */
			atomic_setbits_int(&pg->pg_flags, PG_RELEASED);
			freed++;
			swpgonly++;
		}

		if (pg->uobject == NULL && anon_disposed) {
			uvm_anon_release(pg->uanon);
			continue;
		} else {
			uvm_page_unbusy(&pg, 1);
		}
		rw_exit(slock);
	}

	atomic_add_int(&uvmexp.pdfreed, freed);
	atomic_add_int(&uvmexp.swpgonly, swpgonly);

	return slot;
}

/*
 * uvm_aio_aiodone: do iodone processing for async i/os.
 * this should be called in thread context, not interrupt context.
 */
void
uvm_aio_aiodone(struct buf *bp)
{
	int npages = bp->b_bufsize >> PAGE_SHIFT;
	struct vm_page *pgs[SWCLUSTPAGES];
	int i, error, slot;
	vaddr_t kva;

	KASSERT(npages <= SWCLUSTPAGES);
	KASSERT((bp->b_flags & B_READ) == 0);
	splassert(IPL_BIO);

	error = (bp->b_flags & B_ERROR) ? EIO : 0;
	kva = (vaddr_t)bp->b_data;
	for (i = 0; i < npages; i++)
		pgs[i] = uvm_atopg(kva + ((vsize_t)i << PAGE_SHIFT));
	slot = uvm_swap_dropcluster(pgs, npages, error, kva);
	uvm_pagermapout(kva, npages);

	/*
	 * for hard errors on swap-backed pageouts, mark the swslots as
	 * bad.  note that we do not free swslots that we mark bad.
	 */
	if (error) {
		/* XXX daddr_t -> int */
		uvm_swap_markbad(slot, npages);
	}
	uvm_swap_buf_put(bp);
}
