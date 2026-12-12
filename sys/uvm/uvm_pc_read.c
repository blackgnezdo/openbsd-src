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
 * FFS locks the vnode to find a contiguous physical extent for read-ahead.
 * Two dedicated workers retain each request, busy pages, vnode reference and
 * u_nio count until I/O finishes. Worker submission and completion never take
 * the vnode lock. A thread draining I/O for truncate or reclaim may hold it.
 * Vnode release follows release of all pages, mappings and I/O references.
 * Strategy can sleep, so it runs on the worker rather than systq or in an
 * interrupt. Demand reads report their own synchronous errors.
 */

#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/mount.h>
#include <sys/mutex.h>
#include <sys/smr.h>
#include <sys/task.h>
#include <sys/vnode.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>

#define UPC_READ_JOBS	8
#define UPC_READ_OBJECT_JOBS 2
#define UPC_READ_PAGES	(MIN(MAXBSIZE, MAXPHYS) / PAGE_SIZE)
/* Eight current 64-KiB requests bound speculative file pages to 512 KiB. */

/*
 * Locks used to protect struct members:
 *
 * [m] upc_read_mtx.
 * [q] private to the read while the slot is reserved.
 */
struct upc_read_job {
	struct task ur_task;		/* [] */
	struct buf ur_buf;		/* [] */
	/* [m] object selected for this request */
	struct uvm_object *ur_uobj;
	/* [m] vnode selected for this request */
	struct vnode *ur_vp;
	/* [q] pages kept busy for the read */
	struct vm_page *ur_pages[UPC_READ_PAGES];
	vaddr_t ur_kva;			/* [q] temporary mapping */
	size_t ur_mapsize;		/* [q] reserved mapping length */
	size_t ur_len;			/* [q] number of file bytes to read */
	voff_t ur_off;			/* [q] starting file offset */
	int ur_npages;			/* [q] number of pages */
	int ur_busy;			/* [m] slot reserved */
};

/*
 * upc_read_mtx protects slot reservations. The reserved slot belongs to a
 * single request.
 */
static struct mutex upc_read_mtx = MUTEX_INITIALIZER(IPL_VM);
static struct upc_read_job upc_read_jobs[UPC_READ_JOBS];
static struct taskq *upc_read_taskq;
static struct task upc_read_start_task;
static int upc_read_started;

static void uvm_pc_read_start(void *);
static void uvm_pc_read_worker(void *);
static void uvm_pc_read_finish(struct upc_read_job *, int);

void
uvm_pc_read_init(void)
{
	int i;

	upc_read_taskq = taskq_create("upcread", 2, IPL_VM, TASKQ_MPSAFE);
	if (upc_read_taskq == NULL)
		return;
	for (i = 0; i < UPC_READ_JOBS; i++)
		task_set(&upc_read_jobs[i].ur_task, uvm_pc_read_worker,
		    &upc_read_jobs[i]);
	/*
	 * Queue creation does not guarantee deferred kthread creation succeeds.
	 */
	task_set(&upc_read_start_task, uvm_pc_read_start, NULL);
	(void)task_add(upc_read_taskq, &upc_read_start_task);
}

static void
uvm_pc_read_start(void *arg)
{
	(void)arg;
	membar_producer();
	WRITE_ONCE(upc_read_started, 1);
}

/* Two windows may overlap in time. The object lookup excludes page overlap. */
static struct upc_read_job *
uvm_pc_read_slot(struct uvm_object *uobj, int claim)
{
	struct upc_read_job *freejob = NULL;
	int i, active = 0;

	/*
	 * Do not allocate VM, lock an object, call a vnode operation or
	 * sleep with upc_read_mtx held.
	 */
	mtx_enter(&upc_read_mtx);
	for (i = 0; i < UPC_READ_JOBS; i++) {
		if (upc_read_jobs[i].ur_busy) {
			if (upc_read_jobs[i].ur_uobj == uobj) {
				if (++active == UPC_READ_OBJECT_JOBS) {
					freejob = NULL;
					break;
				}
			}
		} else if (freejob == NULL)
			freejob = &upc_read_jobs[i];
	}
	if (freejob != NULL && claim) {
		freejob->ur_busy = 1;
		freejob->ur_uobj = uobj;
	}
	mtx_leave(&upc_read_mtx);
	/* With claim == 0 the returned address is only an availability hint. */
	return freejob;
}

/* The request and vnode must no longer be in use when the slot becomes free. */
static void
uvm_pc_read_release(struct upc_read_job *job)
{

	mtx_enter(&upc_read_mtx);
	KASSERT(job->ur_busy);
	job->ur_uobj = NULL;
	job->ur_vp = NULL;
	job->ur_busy = 0;
	mtx_leave(&upc_read_mtx);
}

/* Pages at or below the free target are reserved for demand work. */
static int
uvm_pc_read_pressure(void)
{
	return READ_ONCE(uvmexp.free) <=
	    uvmexp.freetarg + UPC_READ_PAGES;
}

static int
uvm_pc_read_valid(struct uvm_vnode *uvn, voff_t off, size_t len)
{
	KASSERT(rw_lock_held(uvn->u_obj.vmobjlock));
	return (uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_PC|
	    UVM_VNODE_CANPERSIST|UVM_VNODE_BLOCKED|UVM_VNODE_RESIZING|
	    UVM_VNODE_WRITING)) ==
	    (UVM_VNODE_VALID|UVM_VNODE_PC|UVM_VNODE_CANPERSIST) &&
	    off <= uvn->u_size && len <= uvn->u_size - off;
}

/*
 * Before reserving a request, the caller checks for a missing first page.
 * A referenced vnode and an I/O guard or vnode lock keep v_uvm allocated.
 * The load pairs with uvn_attach(). vmobjlock protects the validity check
 * and page lookup. Any existing page, including a busy PG_FAKE page,
 * suppresses read-ahead. A later lookup retries after a page has been freed
 * or a lock was busy. No page pointer or reference is retained. Capacity,
 * device and extent checks, and another lookup under the vnode lock,
 * precede actual reservation.
 */
int
uvm_pc_read_missing(struct vnode *vp, off_t off)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj;
	int missing;

	KASSERT(rw_lock_held(&vp->v_iolock) ||
	    VOP_ISLOCKED(vp) == LK_SHARED ||
	    VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (uvn == NULL || off < 0 || ((voff_t)off & PAGE_MASK) != 0)
		return 0;
	membar_consumer();
	uobj = &uvn->u_obj;
	if (rw_enter(uobj->vmobjlock, RW_READ|RW_NOSLEEP|RW_NOSPIN) != 0)
		return 0;
	KASSERT(uvn->u_vnode == vp);
	missing = uvm_pc_read_valid(uvn, off, PAGE_SIZE) &&
	    uvm_pagelookup(uobj, off) == NULL;
	rw_exit(uobj->vmobjlock);
	return missing;
}

/* Resource hint before BMAP. The slot claim and object checks repeat it. */
int
uvm_pc_readahead_ready(struct vnode *vp, off_t off)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);

	KASSERT(VOP_ISLOCKED(vp) == LK_SHARED ||
	    VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (!READ_ONCE(upc_read_started))
		return 0;

	membar_consumer();
	if (uvn == NULL || uvm_pc_read_pressure() ||
	    uvm_pc_read_slot(&uvn->u_obj, 0) == NULL)
		return 0;
	return uvm_pc_read_missing(vp, off);
}

/*
 * The caller holds a shared or exclusive vnode lock and has checked that
 * the supplied extent is contiguous and entirely before EOF. All resources
 * are optional/NOWAIT. Only absent pages are allocated. The first existing
 * page ends the run. BUSY pins the physical extent just as it does for a
 * demand window: allocation, truncate and forced reclaim drain affected
 * pages before changing it.
 */
size_t
uvm_pc_read_ahead(struct vnode *vp, struct vnode *devvp, off_t off,
    daddr_t bn, size_t len)
{
	struct uvm_vnode *uvn;
	struct uvm_object *uobj;
	struct bio_provider *provider;
	struct upc_read_job *job;
	struct vm_page *pg;
	size_t queued;
	int i, error = 0, unmapped, locked = 1;

#ifdef MULTIPROCESSOR
	locked = _kernel_lock_held();
#endif
	KASSERT(VOP_ISLOCKED(vp) == LK_SHARED ||
	    VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (off < 0 || bn < 0 || ((voff_t)off & PAGE_MASK) != 0 ||
	    len == 0 || (len & PAGE_MASK) != 0 ||
	    len > MIN(MAXBSIZE, MAXPHYS) || off > LLONG_MAX - len ||
	    !uvm_pc_readahead_ready(vp, off))
		return 0;

	/*
	 * I/O without the kernel lock must use the provider retained by the
	 * mount.
	 */
	provider = vp->v_mount != NULL ? vp->v_mount->mnt_io_provider : NULL;
	if (!locked) {
		if (!pmap_mpsafe_io_copy())
			return 0;
		KASSERT(rw_lock_held(&vp->v_iolock));
		if (!bio_provider_matches(provider, devvp) ||
		    !bio_pageio_provider_unmapped(provider))
			return 0;
		unmapped = 1;
	} else {
		if (uvm_pc_provider_class(devvp) != UVM_PC_IO_PHYSICAL)
			return 0;
		unmapped = bio_pageio_unmapped(devvp);
	}

	uvn = vnode_uvm(vp);
	uobj = &uvn->u_obj;
	job = uvm_pc_read_slot(uobj, 1);
	if (job == NULL)
		return 0;
	job->ur_vp = vp;
	job->ur_off = off;
	job->ur_npages = 0;
	job->ur_len = 0;
	/* The previous completed/cancelled header must not be resubmitted. */
	memset(&job->ur_buf, 0, sizeof(job->ur_buf));
	job->ur_mapsize = len;
	job->ur_kva = 0;
	vref(vp);
	if (!unmapped) {
		job->ur_kva = (vaddr_t)km_alloc(len, &kv_any, &kp_none,
		    &kd_trylock);
		if (job->ur_kva == 0)
			goto failjob;
	}

	if (rw_enter(uobj->vmobjlock, RW_WRITE|RW_NOSLEEP) != 0)
		goto failva;
	if (!uvm_pc_read_valid(uvn, off, len) ||
	    uvm_pc_read_pressure()) {
		rw_exit(uobj->vmobjlock);
		goto failva;
	}

	for (i = 0; i < atop(len); i++) {
		if (uvm_pagelookup(uobj, off + ptoa(i)) != NULL)
			break;
		/* No UVM_PGA_USERESERVE, dirty credit or paging-map reserve. */
		pg = uvm_pagealloc(NULL, 0, NULL, 0);
		if (pg == NULL) {
			error = ENOMEM;
			break;
		}
		job->ur_pages[job->ur_npages++] = pg;
	}
	if (error != 0 || job->ur_npages == 0) {
		for (i = 0; i < job->ur_npages; i++)
			uvm_pagefree(job->ur_pages[i]);
		rw_exit(uobj->vmobjlock);
		goto failva;
	}

	uvm_pc_read_attach(uobj, off, job->ur_pages, job->ur_npages);
	job->ur_len = ptoa(job->ur_npages);
	/*
	 * A vnode reference keeps its storage allocated. An extra VM object
	 * reference would incorrectly keep VTEXT set after the last executable
	 * mapping disappears. Busy pages and u_nio prevent object teardown and
	 * provider detachment until I/O finishes.
	 */
	uvn->u_nio++;
	rw_exit(uobj->vmobjlock);

	for (i = 0; !unmapped && i < job->ur_npages; i++) {
		pg = job->ur_pages[i];
		if (pmap_enter(pmap_kernel(), job->ur_kva + ptoa(i),
		    VM_PAGE_TO_PHYS(pg), PROT_READ|PROT_WRITE,
		    PMAP_WIRED|PMAP_CANFAIL|PROT_READ|PROT_WRITE) != 0) {
			uvm_pc_read_finish(job, ENOMEM);
			return 0;
		}
	}
	if (!unmapped)
		pmap_update(pmap_kernel());

	/*
	 * The mount retains the device context. Busy pages and u_nio prevent
	 * unmount and block relocation through the worker's completion.
	 * Submission rechecks device availability.
	 */
	if (unmapped) {
		if (bio_provider_matches(provider, devvp))
			error = bio_pageio_prepare_provider_pages(&job->ur_buf,
			    vp, provider, uobj, off, bn, job->ur_pages,
			    job->ur_npages, 0, job->ur_len);
		else
			error = bio_pageio_prepare_pages(&job->ur_buf, vp, devvp,
			    uobj, off, bn, job->ur_pages, job->ur_npages, 0,
			    job->ur_len);
	} else if (bio_provider_matches(provider, devvp))
		error = bio_pageio_prepare_provider(&job->ur_buf, vp, provider,
		    uobj, off, bn, (caddr_t)job->ur_kva, job->ur_len);
	else
		error = bio_pageio_prepare(&job->ur_buf, vp, devvp, uobj, off,
		    bn, (caddr_t)job->ur_kva, job->ur_len);
	if (error != 0) {
		uvm_pc_read_finish(job, error);
		return 0;
	}

	/* The worker can finish and release the slot before task_add returns. */
	queued = job->ur_len;
	if (!task_add(upc_read_taskq, &job->ur_task))
		panic("upc: read-ahead job already queued");
	return queued;

failva:
	if (job->ur_kva != 0)
		km_free((void *)job->ur_kva, job->ur_mapsize, &kv_any, &kp_none);
failjob:
	/*
	 * Cancellation releases pages, the object lock and the provider
	 * reference.
	 */
	(void)vrele(vp);
	uvm_pc_read_release(job);
	return 0;
}

/*
 * The worker cannot acquire the vnode while it holds a mapping, busy pages or
 * an I/O reference. Resize or reclaim can cancel a request before submission
 * and otherwise waits for physical completion. Final vnode release follows that
 * drain and can run inactive cleanup.
 *
 * Requests prepared for the mount's device submit, wait and complete without
 * the kernel lock. If the device is closing, the worker cancels read-ahead. The
 * consumed buffer header cannot be retried through another strategy routine.
 * Busy pages and the u_nio count taken at queue time cover this interval. The
 * object lock suffices to finish unmapped pages. Mapping cleanup uses the
 * required machine-dependent lock, and final vnode release uses the vnode
 * interlock. Other MD hooks and legacy devices retain kernel locking.
 * bio_pageio_wait() handles inline and deferred completion. The worker retains
 * the buffer throughout, so B_ASYNC is unnecessary.
 */
static void
uvm_pc_read_worker(void *arg)
{
	struct upc_read_job *job = arg;
	struct uvm_object *uobj = job->ur_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct buf *bp = &job->ur_buf;
	int error, waiterror, valid, unlocked;

	unlocked = pmap_mpsafe_io_copy() && bp->b_pgprovider != NULL;
	if (!unlocked)
		KERNEL_LOCK();
	rw_enter(uobj->vmobjlock, RW_READ);
	valid = uvm_pc_read_valid(uvn, job->ur_off, job->ur_len);
	rw_exit(uobj->vmobjlock);

	if (!valid) {
		(void)bio_pageio_cancel(bp);
		error = ECANCELED;
	} else {
		error = bio_pageio_submit_mp(bp, UIO_READ, NULL);
		if (error != 0)
			(void)bio_pageio_cancel(bp);
		else {
			waiterror = bio_pageio_wait(bp);
			error = bio_pageio_result(bp);
			if (error == 0)
				error = waiterror;
			/* Read failures never latch vnode writeback errors. */
			bio_pageio_complete(bp, error);
		}
	}

	uvm_pc_read_finish(job, error);
	if (!unlocked)
		KERNEL_UNLOCK();
}

/*
 * The temporary mapping is removed before pages become valid. A failed or short
 * read keeps PG_FAKE set and discards the entire read-ahead request. A demand
 * fault can then read and report errors normally. New speculative pages enter
 * the inactive queue. A recognized refault retains its hot-page placement.
 */
static void
uvm_pc_read_finish(struct upc_read_job *job, int error)
{
	struct uvm_object *uobj = job->ur_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vnode *vp = job->ur_vp;
	struct vm_page *pg;
	struct uvm_pc_image *private_image;
	int i, held = 0;

	if (!pmap_mpsafe_io_copy())
		held = vfs_kernel_enter();

	/*
	 * km_free(kp_none) removes the mapping once, before any page becomes
	 * valid.
	 */
	if (job->ur_kva != 0) {
		int kvaheld = uvm_pc_kva_enter();

		km_free((void *)job->ur_kva, job->ur_mapsize, &kv_any, &kp_none);
		if (kvaheld)
			KERNEL_UNLOCK();
		job->ur_kva = 0;
	}

	rw_enter(uobj->vmobjlock, RW_WRITE);
	if (!uvm_pc_read_valid(uvn, job->ur_off, job->ur_len))
		error = ECANCELED;
	for (i = 0; i < job->ur_npages; i++) {
		pg = job->ur_pages[i];
		KASSERT((pg->pg_flags & (PG_BUSY|PG_FAKE)) ==
		    (PG_BUSY|PG_FAKE));
		KASSERT((pg->pg_flags & (PQ_ACTIVE|PQ_INACTIVE)) == 0);
		if (error != 0 || (pg->pg_flags & PG_RELEASED)) {
			if (pg->pg_flags & PG_WANTED)
				wakeup(pg);
			/* uvm_pageclean() leaves PG_WANTED, as in uvm_page_unbusy(). */
			atomic_clearbits_int(&pg->pg_flags, PG_WANTED);
			uvm_pagefree(pg);
		} else {
			atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
			pmap_clear_modify(pg);
			uvm_reclaim_refault(pg);
			/*
			 * Fresh speculative pages have no user aliases or
			 * access hit. Queue placement needs no general pmap
			 * aging operation.
			 */
			uvm_pagecache(pg, 0);
			uvm_page_unbusy(&pg, 1);
		}
		job->ur_pages[i] = NULL;
	}

	KASSERT(uvn->u_nio > 0);
	if (--uvn->u_nio == 0) {
		uvn->u_flags &= ~UVM_VNODE_IOSYNC;
		wakeup(&uvn->u_nio);
	}
	private_image = uvm_pc_reserve_reclaim(uvn);
	/*
	 * After unlocking, a waiting thread can finish tearing down this VM
	 * object.
	 */
	rw_exit(uobj->vmobjlock);
	uvm_pc_reserve_free(private_image);

	/*
	 * The worker has finished accessing the object, pages and mapping and
	 * has dropped u_nio. The slot stays busy through vrele() and possible
	 * vnode inactive cleanup. A new request cannot reuse this worker's slot
	 * while that completion tail is still using it.
	 */
	(void)vrele(vp);
	if (held)
		KERNEL_UNLOCK();
	uvm_pc_read_release(job);
}
