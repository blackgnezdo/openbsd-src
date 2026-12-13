/*-
 * Copyright (c) 1996, 1997, 1998 The NetBSD Foundation, Inc.
 * All rights reserved.
 *
 * This code is derived from software contributed to The NetBSD Foundation
 * by Charles M. Hannum and by Jason R. Thorpe of the Numerical Aerospace
 * Simulation Facility, NASA Ames Research Center.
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
 * THIS SOFTWARE IS PROVIDED BY THE NETBSD FOUNDATION, INC. AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE FOUNDATION OR CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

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
 * MFS and vnd may sleep in another filesystem or address space. Their queues
 * run serially, separately from physical I/O. Nested I/O has its own transfer
 * buffer.
 *
 * Workers use an alias-safe direct map or copy through buffers reserved before
 * the first mount on their device class. This permits EOF padding and
 * single-page I/O if a larger buffer is unavailable, without allocating pages
 * or PTEs during writeback.
 *
 * Physical writers and workers share a bounded pool of jobs. A job can park
 * with I/O outstanding and free the worker for another job. The writer can
 * resume the job, or completion or the watchdog can queue it for a worker.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/task.h>
#include <sys/timeout.h>
#include <sys/mutex.h>
#include <sys/percpu.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/lock.h>
#include <sys/malloc.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#include <uvm/uvm_pc_trace.h>

#define UPC_CLASSES UVM_PC_IO_CLASSES
/* Separate queues reserve execution as well as descriptors for reclaim. */
#define UPC_LANES UVM_PC_IO_LANES
#define UPC_RECLAIM 0
#define UPC_WRITEBEHIND 1
#define UPC_QUEUES (UPC_CLASSES * UPC_LANES)
#define UPC_WORKERS UVM_PC_IO_WORKERS
#define UPC_PHYSICAL_WORKERS UVM_PC_IO_PHYSICAL_WORKERS
#define UPC_JOBS UVM_PC_WRITEBACK_JOBS
/* Metadata and transfer images share bounded kernel memory. */
#define UPC_WB_MAX 256
#define UPC_WB_FALLBACK 8
#define UPC_WB_FILE_FALLBACK 2
#define UPC_WB_LANE (UVM_PC_IO_PHYSICAL * UPC_LANES + UPC_WRITEBEHIND)
/* One fixed selected set. No executor may acquire a later page. */
#define UPC_BATCH_REQUESTS UVM_PC_IO_BATCH_REQUESTS
#define UPC_GROUP_PAGES (UVM_PC_IO_MAXPAGES)
#define UPC_IMAGE_PAGES (UVM_PC_IO_MAXPAGES)
/* An outer synchronous flush and two nested vnd backing layers. */
#define UPC_NEST_IMAGES 3
#define UPC_SYNC_IMAGES ((UPC_WORKERS + 2) * UPC_NEST_IMAGES)
/* Each nested allocator can retain a target and previous EOF block. */
#define UPC_ALLOC_NEST_IMAGES (2 * UPC_NEST_IMAGES)
#define UPC_ALLOC_IMAGES ((UPC_WORKERS + 2) * UPC_ALLOC_NEST_IMAGES)
#define UPC_ALLOC_IMAGE_BASE UPC_SYNC_IMAGES
#define UPC_CACHED_IMAGES MAX(4, MAXCPUS)

/*
 * Under writeback_jobs_mtx a single enqueuer can reserve a FREE slot, and a single
 * submitter or task can run a CLAIMED job. A FOREGROUND job is parked for the
 * writer, completion callback or watchdog. Readiness must be checked again
 * under the mutex before parking or queueing. The callback may read only the
 * fields shared with it.
 *
 * Locks used to protect struct members:
 * [j] writeback_jobs_mtx.
 * [I] fixed during initialization.
 * [x] private to the thread that reserved or claimed the job.
 * [v] uj_uobj->vmobjlock, from prepare through completion.
 * [a] atomic access.
 */
enum upc_job_state {
	UPC_JOB_FREE, UPC_JOB_RESERVED, UPC_JOB_FOREGROUND, UPC_JOB_CLAIMED
};

struct uvm_pc_job {
	struct task uj_task;		/* [] */
	SLIST_ENTRY(uvm_pc_job) uj_link;	/* [j] */
	LIST_ENTRY(uvm_pc_job) uj_object;	/* [v] prepared output */
	struct uvm_pc_flush *uj_flush;	/* [v] captured by this flush */
	/* [x] Maximum requests in this job's next wave. */
	u_int uj_requests;
	/* [I] domain assigned when the descriptor is initialized */
	struct uvm_pc_domain *uj_domain;
	struct proc *uj_proc;		/* [j] process executing the job */
	struct uvm_object *uj_uobj;	/* [j] */
	/* [j] saved vnode address until the slot is freed */
	struct vnode *uj_vp;
	struct vm_page *uj_pages[UVM_PC_WRITEBACK_PAGES];	/* [x] */
	int uj_status[UVM_PC_WRITEBACK_PAGES];	/* [x] */
	int uj_npages;			/* [x] */
	/* [x] selected subset still in dirty accounting */
	int uj_charged;
	int uj_flags;			/* [x] */
	/* atomic, reset under writeback_jobs_mtx on reservation */
	volatile u_int uj_urgent;	/* [a] */
	/* [j] reservation and execution state */
	enum upc_job_state uj_state;
	int uj_sync;			/* [j] selected sync boundary */
	int uj_syncclosed;		/* [j] closed to later sync requests */
	int uj_frozen;			/* [x] */
	int uj_cursor;			/* [x] next page in the fixed input */
	/* [x] requests prepared but not collected */
	int uj_wave;
	int uj_eligible;		/* [x] */
	int uj_error;			/* [x] */
	/* [x] writeback failure generation when queued */
	uint64_t uj_wbserial;
	int uj_progress;		/* [x] */
	/* [j] deadline for finishing a parked job */
	uint64_t uj_deadline;
	/* [j] completion observed while parked */
	int uj_completed;
	int uj_class;			/* [I] */
	int uj_lane;			/* [j] */
	int uj_worker;			/* [x] */
	/* private transfer images, physical writebehind */
	struct upc_batch *uj_batch;	/* [I] */
	voff_t uj_size;			/* [x] */
};

#define UPC_DOMAIN_CREDITS 8
#define UPC_DOMAIN_WORKERS 4
#define UPC_DOMAIN_PREPARES 8
#define UPC_WORKER_RECLAIM 0x100
#define UPC_WORKER_ACTIVE 0x01
/*
 * Locks used to protect struct members:
 *
 * [I] set at mount and unchanged while the domain is active.
 * [j] writeback_jobs_mtx.
 */
struct uvm_pc_domain {
	struct taskq *ud_taskq;		/* [I] */
	struct uvm_pc_image ud_images[UPC_DOMAIN_CREDITS];	/* [I] */
	struct uvm_pc_job ud_jobs[UPC_DOMAIN_CREDITS];	/* [] */
	unsigned int ud_njobs;		/* [I] output credits */
	unsigned int ud_active;		/* [j] output credits in use */
	unsigned int ud_preparing;	/* [j] write preparations in progress */
	unsigned int ud_refs;		/* [j] references held across waits */
	unsigned int ud_dirty;		/* [j] pages charged to the mount */
	unsigned long ud_budget_waits;	/* [j] cumulative sleeps */
	unsigned int ud_writeback;	/* [a] atomic: submitted pages */
	unsigned int ud_dirty_limit;	/* [I] mount dirty-page limit */
	int ud_closing;			/* [j] rejects new requests */
};

struct upc_batch {
	struct uvm_pc_image ub_images[UPC_BATCH_REQUESTS];	/* [I] */
	struct uvm_pc_io_batch *ub_io;	/* [I] */
	int ub_capacity;		/* [I] */
};

/*
 * Physical writeback increases the number of request descriptors without adding
 * worker threads.
 */
static struct uvm_pc_job upc_jobs[UPC_QUEUES - 1][UPC_JOBS];
static struct uvm_pc_job upc_wb_min[UPC_JOBS];
static struct uvm_pc_job *upc_writebehind = upc_wb_min;
static unsigned int upc_nwritebehind = UPC_JOBS;
static unsigned int upc_wb_max = UPC_JOBS;
static uint64_t upc_wb_wanted = UPC_WB_FALLBACK;
static unsigned int upc_wb_ndevices;
static int upc_wb_growing;
static SLIST_HEAD(, uvm_pc_job) upc_wb_free =
    SLIST_HEAD_INITIALIZER(upc_wb_free);
static struct taskq *upc_taskqs[UPC_QUEUES];
static struct rwlock upc_worker_lock = RWLOCK_INITIALIZER("upcinit");
static int upc_full_reserve;		/* [I] full boot reserve */
static size_t upc_alloc_size;		/* [upc_worker_lock] */
/* [I] workers per physical lane */
static unsigned int upc_physical_workers;
static unsigned long upc_workers[UPC_WORKERS];
static vaddr_t upc_imageva[UPC_WORKERS];
static struct vm_page *upc_imagepg[UPC_WORKERS][UPC_IMAGE_PAGES];
static int upc_imagenpages[UPC_WORKERS];
static int upc_imagemanaged[UPC_WORKERS];
static struct mutex upc_images_mtx = MUTEX_INITIALIZER(IPL_VM);
/* These never alias a worker's active outer transfer image. */
static struct uvm_pc_image upc_sync_images[UPC_SYNC_IMAGES];
static int upc_sync_busy[UPC_SYNC_IMAGES];	/* [upc_images_mtx] */
static struct uvm_pc_image upc_alloc_images[UPC_ALLOC_IMAGES];
static unsigned int upc_alloc_nimages[UPC_WORKERS + 2];	/* [upc_images_mtx] */
/*
 * Keep a small scratch cache to avoid remapping it on every allocation.
 * Reclaim has a separate reserve. The image mutex
 * protects the cache and the nested-image busy arrays. It is never held
 * across allocation, mapping changes or a wait for an image.
 */
static struct uvm_pc_image upc_cached_images[UPC_CACHED_IMAGES];
						/* [upc_images_mtx] */

/* Final device writeback cannot wait for an allocated image. */
#define UPC_TERMINAL_CLASSES 1
#define UPC_TERMINAL_IMAGE_BASE (UPC_ALLOC_IMAGE_BASE + UPC_ALLOC_IMAGES)
static struct uvm_pc_image upc_terminal_images[UPC_TERMINAL_CLASSES];
static struct proc *upc_terminal_proc[UPC_TERMINAL_CLASSES];
#ifdef __HAVE_PMAP_MPSAFE_IO_COPY
static unsigned long upc_batch_image_pages;
#endif
static unsigned int upc_terminal_waiters[UPC_TERMINAL_CLASSES];
static struct mutex upc_terminal_mtx;

static int
uvm_pc_scratch_required(void)
{
#if !defined(__HAVE_PMAP_COPY_MAPPED)
	return 0;
#elif defined(__HAVE_PMAP_DIRECT)
	return PMAP_PREFER_ALIGN() != 0;
#else
	return 1;
#endif
}
/*
 * Completion can return a detached image without the kernel lock. The free
 * task never waits for a vnode or provider I/O.
 */
/* [p] Used by one caller, then by the queued free task. */
struct upc_private_image {
	/* first, exported as the opaque handle */
	struct uvm_pc_image pi_image;	/* [p] */
	struct task pi_task;		/* [] */
};
static struct taskq *upc_free_taskq;
static void uvm_pc_private_free_task(void *);

static unsigned int upc_ncached_images;	/* [upc_images_mtx] */
static unsigned int upc_cached_limit;	/* set at boot */
static unsigned int upc_nofree;
static struct mutex writeback_jobs_mtx = MUTEX_INITIALIZER(IPL_VM);
static unsigned int upc_clean_deferred;
static unsigned int upc_reclaim_generation;
static unsigned int upc_physical_generation;

static void uvm_pc_worker(void *);
static int uvm_pc_worker_class_init(unsigned int, int);
static void uvm_pc_cleaner(void *);
static void uvm_pc_clean_tick(void *);
static struct taskq *upc_clean_taskq;
static struct task upc_clean_task;
static struct timeout upc_clean_timeout;
/* One deadline scan covers all reusable physical writebehind slots. */
static struct timeout upc_settle_timeout;
static int upc_settle_armed;		/* [writeback_jobs_mtx] */
static uint64_t upc_settle_deadline;	/* earliest armed scan, same lock */
#define UPC_SETTLE_MSEC 100
static void uvm_pc_settle_tick(void *);
static void uvm_pc_job_queue(struct uvm_pc_job *);
static void uvm_pc_job_image(struct uvm_pc_job *, struct uvm_pc_image *);
#ifdef __HAVE_PMAP_MPSAFE_IO_COPY
static void uvm_pc_job_notify(void *);
#endif

/* Leave extra descriptors disabled if boot could not reserve their images. */
static unsigned int
uvm_pc_lane_jobs(unsigned int lane, struct uvm_pc_job **jobs)
{

	if (lane >= UPC_QUEUES || upc_taskqs[lane] == NULL) {
		*jobs = NULL;
		return 0;
	}
	if (lane == UVM_PC_IO_PHYSICAL * UPC_LANES + UPC_WRITEBEHIND) {
		*jobs = upc_writebehind;
		return READ_ONCE(upc_nwritebehind);
	}
	*jobs = upc_jobs[lane > UPC_WRITEBEHIND ? lane - 1 : lane];
	return UPC_JOBS;
}

/*
 * Shared queues retain their software backlog while the adapter enforces
 * its command limit. Dedicated lanes bound outstanding request waves.
 */
static unsigned int
upc_wb_file_slots(unsigned int queue)
{
	unsigned int slots;

	if (queue == 0)
		return UPC_WB_FILE_FALLBACK;
	slots = MIN(UPC_WB_MAX, BIO_WB_OPENINGS(queue) / UPC_BATCH_REQUESTS);
	if (ISSET(queue, BIO_WB_SHARED))
		return MAX(UPC_WB_FILE_FALLBACK, slots);
	return MAX(1U, slots);
}

static unsigned int
upc_wb_device_slots(unsigned int queue)
{
	unsigned int slots;

	if (queue == 0)
		return UPC_WB_FALLBACK;
	slots = MIN(UPC_WB_MAX, 2 * upc_wb_file_slots(queue));
	if (ISSET(queue, BIO_WB_SHARED))
		return MAX(UPC_WB_FALLBACK, slots);
	return slots;
}

/*
 * Private images are another finite resource shared by devices. Reserve one
 * descriptor per registered device and for the fallback cohort before sharing
 * the remainder in proportion to their hardware demand. A small pool may not
 * cover every minimum. It still bounds all jobs, but cannot promise concurrent
 * progress for more devices than descriptors. Unregistered zero-opening
 * devices retain fallback bounds. No current job is revoked when limits shrink.
 */
static unsigned int
upc_wb_device_limit(unsigned int queue)
{
	unsigned int limit = upc_wb_device_slots(queue);
	uint64_t minimum = (uint64_t)upc_wb_ndevices + 1;

	MUTEX_ASSERT_LOCKED(&writeback_jobs_mtx);
	if (upc_nwritebehind >= upc_wb_wanted)
		return limit;
	if (upc_nwritebehind <= minimum)
		return 1;
	KASSERT(upc_wb_wanted > minimum);
	return MIN(limit, 1 + (upc_nwritebehind - minimum) *
	    (limit - 1) / (upc_wb_wanted - minimum));
}

/*
 * Reserve private pages and PV-tracked kernel mappings before making file
 * pages busy. The image keeps these mappings until freed. A transfer
 * allocates no PTE or PV records. Ports without COPY_MAPPED keep using
 * km_alloc(), as do ports with an alias-free direct map.
 */
static int
uvm_pc_image_alloc_managed(struct uvm_pc_image *image, size_t size,
    int waitok)
{
	struct pglist pages;
	struct vm_page *pg;
	vaddr_t va;
	int i, error;

	va = (vaddr_t)km_alloc(size, &kv_any, &kp_none,
	    waitok ? &kd_waitok : &kd_trylock);
	if (va == 0)
		return ENOMEM;
	TAILQ_INIT(&pages);
	error = uvm_pglistalloc(size, no_constraint.ucr_low,
	    no_constraint.ucr_high, PAGE_SIZE, 0, &pages, atop(size),
	    (waitok ? UVM_PLA_WAITOK : UVM_PLA_NOWAIT) | UVM_PLA_TRYCONTIG);
	if (error != 0) {
		km_free((void *)va, size, &kv_any, &kp_none);
		return error;
	}
	i = 0;
	TAILQ_FOREACH(pg, &pages, pageq) {
		error = pmap_enter(pmap_kernel(), va + ptoa(i),
		    VM_PAGE_TO_PHYS(pg), PROT_READ | PROT_WRITE,
		    PMAP_WIRED | PMAP_CANFAIL | PROT_READ | PROT_WRITE);
		if (error != 0) {
			/*
			 * Drop every managed alias before freeing any private
			 * page.
			 */
			km_free((void *)va, size, &kv_any, &kp_none);
			uvm_pglistfree(&pages);
			return error;
		}
		image->ui_pages[i++] = pg;
	}
	pmap_update(pmap_kernel());
	KASSERT(i == atop(size));
	while ((pg = TAILQ_FIRST(&pages)) != NULL)
		TAILQ_REMOVE(&pages, pg, pageq);
	image->ui_va = va;
	image->ui_npages = i;
	image->ui_page = image->ui_pages[0];
	image->ui_managed = 1;

	return 0;
}

static void
uvm_pc_image_free(struct uvm_pc_image *image)
{
	struct pglist pages;
	int i;

	if (image->ui_managed) {
		km_free((void *)image->ui_va, ptoa(image->ui_npages),
		    &kv_any, &kp_none);
		TAILQ_INIT(&pages);
		for (i = 0; i < image->ui_npages; i++)
			TAILQ_INSERT_TAIL(&pages, image->ui_pages[i], pageq);
		uvm_pglistfree(&pages);
	} else
		km_free((void *)image->ui_va, ptoa(image->ui_npages),
		    image->ui_npages == 1 ? &kv_page : &kv_any, &kp_dirty);

}

static int
uvm_pc_image_alloc(struct uvm_pc_image *image, size_t size, int waitok)
{
	const struct kmem_va_mode *kv;
	paddr_t pa;
	int i;

	KASSERT(size >= PAGE_SIZE && size <= MAXBSIZE &&
	    (size & PAGE_MASK) == 0);
	memset(image, 0, sizeof(*image));
	image->ui_reserve = -1;
	if (uvm_pc_scratch_required())
		return uvm_pc_image_alloc_managed(image, size, waitok);
	/* kv_page is single-page storage, not a contiguous multi-page image. */
	kv = size == PAGE_SIZE ? &kv_page : &kv_any;
	image->ui_va = (vaddr_t)km_alloc(size, kv, &kp_dirty,
	    waitok ? &kd_waitok : &kd_trylock);
	if (image->ui_va == 0)
		return ENOMEM;
	image->ui_npages = atop(size);
	for (i = 0; i < image->ui_npages; i++) {
		if (!pmap_extract(pmap_kernel(), image->ui_va + ptoa(i), &pa) ||
		    (image->ui_pages[i] = PHYS_TO_VM_PAGE(pa)) == NULL) {
			km_free((void *)image->ui_va, size, kv, &kp_dirty);
			memset(image, 0, sizeof(*image));
			return EIO;
		}
	}
	image->ui_page = image->ui_pages[0];

	return 0;
}

/*
 * Copy to the image's permanent kernel mapping in thread context. The
 * source stays busy and both pages stay resident and disjoint. No user
 * access or VM callback can reenter the per-CPU copy window here.
 */
void
uvm_pc_image_copy(struct vm_page *pg, struct vm_page *imagepg,
    vaddr_t imageva)
{
	size_t copied;
	int error;

	KASSERT(curproc != NULL && curcpu()->ci_idepth == 0);
	KASSERT(curcpu()->ci_inatomic == 0);
	KASSERT(pg != NULL && imagepg != NULL && pg != imagepg);
	KASSERT(pg->pg_flags & PG_BUSY);
	KASSERT((imagepg->pg_flags & PG_FILECACHE) == 0);
	KASSERT(imageva != 0 && (imageva & PAGE_MASK) == 0);
	atomic_clearbits_int(&imagepg->pg_flags, PG_CLEAN);
	error = pmap_copy_pages(&pg, 1, 0, (void *)imageva, PAGE_SIZE, 0,
	    &copied);
	if (error != 0 || copied != PAGE_SIZE)
		panic("upc image copy: %d", error);
}

/* One worker per 128 MiB of managed memory, with one required for progress. */
static unsigned int
uvm_pc_worker_count(unsigned long npages, unsigned int maximum)
{

	KASSERT(maximum != 0);

	if (upc_full_reserve)
		return maximum;
	return MIN(maximum, MAX(1UL, npages / atop(128 * 1024 * 1024)));
}

/* Give each physical worker 1/4096 of managed memory, at least one page. */
static unsigned int
uvm_pc_worker_pages(unsigned long npages)
{

	if (upc_full_reserve)
		return atop(MIN(MAXBSIZE, MAXPHYS));
	return MAX(1UL, MIN(atop(MIN(MAXBSIZE, MAXPHYS)), npages / 4096));
}

/*
 * A LOGICAL mount reserves two descriptors per worker, each with a MAXBSIZE
 * buffer. Memory limits it to one through four workers, which can block in
 * separate RPCs. Foreground output reserves one of the same slots before
 * taking pages busy, so even final dirty pages need no further buffer
 * allocation. The mount has a separate hard limit on dirty
 * pages. The filesystem's allocation arena and fixed slot counts bound saved
 * write data, RPC buffers and worker stacks. Eight additional slots bound
 * uncharged preparations without consuming output slots. The pool is
 * initialized before enabling vnode operations and disposed of after vflush.
 */
struct uvm_pc_domain *
uvm_pc_domain_create(unsigned int dirty_limit)
{
	struct uvm_pc_domain *domain;
	unsigned int i, workers;
	int waitok = curproc != &proc0;

	KERNEL_ASSERT_LOCKED();

	if (dirty_limit < UVM_PC_IO_MAXPAGES)
		return NULL;

	domain = malloc(sizeof(*domain), M_DEVBUF,
	    (waitok ? M_WAITOK : M_NOWAIT) | M_ZERO);
	if (domain == NULL)
		return NULL;

	domain->ud_dirty_limit = dirty_limit;
	workers = uvm_pc_worker_count(uvmexp.npages, UPC_DOMAIN_WORKERS);
	domain->ud_njobs = 2 * workers;
	for (i = 0; i < domain->ud_njobs; i++)
		if (uvm_pc_image_alloc(&domain->ud_images[i], MAXBSIZE,
		    waitok) != 0)
			goto failed;

	domain->ud_taskq = taskq_create("upclogical", workers,
	    IPL_VM, TASKQ_MPSAFE | TASKQ_REQUIRED);
	if (domain->ud_taskq == NULL)
		goto failed;
	for (i = 0; i < domain->ud_njobs; i++) {
		domain->ud_jobs[i].uj_domain = domain;
		domain->ud_jobs[i].uj_class = UVM_PC_IO_LOGICAL;
		domain->ud_jobs[i].uj_worker = -1;
		task_set(&domain->ud_jobs[i].uj_task, uvm_pc_worker,
		    &domain->ud_jobs[i]);
	}
	return domain;

failed:
	for (i = 0; i < domain->ud_njobs; i++)
		if (domain->ud_images[i].ui_va != 0)
			uvm_pc_image_free(&domain->ud_images[i]);
	free(domain, M_DEVBUF, sizeof(*domain));
	return NULL;
}

/* The unmount path has blocked new vnode operations and completed vflush. */
void
uvm_pc_domain_destroy(struct uvm_pc_domain *domain)
{
	unsigned int i;

	KERNEL_ASSERT_LOCKED();

	if (domain == NULL)
		return;

	mtx_enter(&writeback_jobs_mtx);
	domain->ud_closing = 1;
	wakeup(domain);
	while (domain->ud_active != 0 || domain->ud_preparing != 0 ||
	    domain->ud_refs != 0)
		(void)msleep_nsec(domain, &writeback_jobs_mtx, PVM, "upcdomend",
		    INFSLP);

	KASSERT(domain->ud_dirty == 0);
	KASSERT(domain->ud_writeback == 0);
	for (i = 0; i < domain->ud_njobs; i++)
		KASSERT(domain->ud_jobs[i].uj_proc == NULL);
	mtx_leave(&writeback_jobs_mtx);

	/* active==0 can precede the task's final return. Join that tail too. */
	taskq_destroy(domain->ud_taskq);
	for (i = 0; i < domain->ud_njobs; i++)
		uvm_pc_image_free(&domain->ud_images[i]);
	free(domain, M_DEVBUF, sizeof(*domain));
}

/* The VM keeps the mount valid while it has active objects or pages. */
static struct uvm_pc_domain *
uvm_pc_domain_lookup(struct uvm_object *uobj)
{
	struct mount *mp;

	if (uobj == NULL)
		return NULL;
	mp = ((struct uvm_vnode *)uobj)->u_vnode->v_mount;
	return mp == NULL ? NULL : READ_ONCE(mp->mnt_writeback_domain);
}

static void
upc_domain_trace(struct uvm_pc_domain *domain, enum uvm_pc_trace event)
{
	uvm_pc_trace(event, NODEV, (uintptr_t)domain,
	    READ_ONCE(domain->ud_dirty), atomic_load_int(&domain->ud_writeback),
	    READ_ONCE(domain->ud_budget_waits));
}

void
uvm_pc_domain_writeback(struct uvm_object *uobj, int pages)
{
	struct uvm_pc_domain *domain = uvm_pc_domain_lookup(uobj);

	if (domain == NULL)
		return;
	if (pages > 0)
		atomic_add_int(&domain->ud_writeback, pages);
	else
		atomic_sub_int(&domain->ud_writeback, -pages);
	upc_domain_trace(domain, UVM_PC_TRACE_DEVICE);
}

/* jobs_lock: a credit is shared by both lanes and every inline flush. */

static struct uvm_pc_job *
uvm_pc_domain_available(struct uvm_pc_domain *domain)
{
	unsigned int i;

	if (domain->ud_closing || domain->ud_active == domain->ud_njobs)
		return NULL;
	for (i = 0; i < domain->ud_njobs; i++)
		if (domain->ud_jobs[i].uj_state == UPC_JOB_FREE)
			return &domain->ud_jobs[i];
	return NULL;
}

/*
 * The caller holds the vnode exclusively, with no busy pages or object
 * locks.
 */
int
uvm_pc_domain_enter(struct vnode *vp, int flags,
    struct uvm_pc_job **token)
{
	struct uvm_pc_domain *domain;
	struct uvm_pc_job *job;
	int error = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE || vp->v_op == &dead_vops);
	*token = NULL;
	if (flags & ~(UVM_PC_DOMAIN_NOWAIT | UVM_PC_DOMAIN_TERMINAL |
	    UVM_PC_DOMAIN_DRAINED))
		return EINVAL;
	domain = vp->v_mount == NULL ? NULL :
	    READ_ONCE(vp->v_mount->mnt_writeback_domain);
	if (domain == NULL)
		return 0;
	KASSERT(vnode_uvm(vp) == NULL ||
	    !rw_write_held(vnode_uvm(vp)->u_obj.vmobjlock));

	/* Finishing a parked physical request needs no new domain credit. */
	if (vnode_uvm(vp) != NULL && !(flags & UVM_PC_DOMAIN_DRAINED))
		(void)uvm_pc_job_reap(&vnode_uvm(vp)->u_obj,
		    UVM_PC_REAP_DRAIN, 0);

	mtx_enter(&writeback_jobs_mtx);
	for (;;) {
		if (domain->ud_closing) {
			error = EIO;
			break;
		}
		job = uvm_pc_domain_available(domain);
		if (job != NULL) {
			domain->ud_active++;
			job->uj_uobj = NULL;
			job->uj_vp = vp;
			job->uj_proc = curproc;
			job->uj_state = UPC_JOB_RESERVED;
			*token = job;
			break;
		}
		if (flags & UVM_PC_DOMAIN_NOWAIT) {
			error = EAGAIN;
			break;
		}
		/*
		 * The independent domain worker acquires neither vnode nor
		 * credit.
		 */
		error = msleep_nsec(domain, &writeback_jobs_mtx,
		    PVM | ((flags & UVM_PC_DOMAIN_TERMINAL) ? 0 : PCATCH),
		    "upcdom", INFSLP);
		if (error != 0)
			break;
	}
	mtx_leave(&writeback_jobs_mtx);
	return error;
}

/* The fixed image belongs to this exact execution or foreground credit. */
void
uvm_pc_domain_image(struct uvm_pc_job *job, struct uvm_pc_image *image)
{
	struct uvm_pc_domain *domain = job->uj_domain;
	unsigned int slot = job - domain->ud_jobs;

	KASSERT(slot < domain->ud_njobs);
	KASSERT(job->uj_proc == curproc);
	*image = domain->ud_images[slot];
}

void
uvm_pc_domain_leave(struct uvm_pc_job *job)
{
	struct uvm_pc_domain *domain;

	if (job == NULL)
		return;
	domain = job->uj_domain;
	mtx_enter(&writeback_jobs_mtx);
	KASSERT(job->uj_state == UPC_JOB_RESERVED && job->uj_uobj == NULL);
	KASSERT(job->uj_proc == curproc && domain->ud_active != 0);
	job->uj_proc = NULL;
	job->uj_vp = NULL;
	job->uj_state = UPC_JOB_FREE;
	domain->ud_active--;
	wakeup(domain);
	mtx_leave(&writeback_jobs_mtx);
	uvm_pc_cleaner_request();
}

/*
 * Each preparation slot bounds the uncharged window, KVA, maps, pages and fill
 * RPCs that one request can retain. Separate output slots let workers drain
 * dirty pages even with every preparation slot in use. A full pool returns
 * immediately without allocation. The writer releases its locks before waiting
 * for capacity just as it does after exceeding the dirty-page limit.
 */
int
uvm_pc_domain_prepare(struct vnode *vp, struct uvm_pc_domain **token)
{
	struct uvm_pc_domain *domain;
	int error = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	*token = NULL;
	domain = vp->v_mount == NULL ? NULL :
	    READ_ONCE(vp->v_mount->mnt_writeback_domain);
	if (domain == NULL)
		return EIO;
	mtx_enter(&writeback_jobs_mtx);
	if (domain->ud_closing)
		error = EIO;
	else if (domain->ud_preparing == UPC_DOMAIN_PREPARES)
		error = UVM_PC_RETRYDIRTY;
	else {
		domain->ud_preparing++;
		*token = domain;
	}
	mtx_leave(&writeback_jobs_mtx);
	return error;
}

/*
 * Release the preparation credit after charging the window or unwinding all
 * failed setup.
 */
void
uvm_pc_domain_prepared(struct uvm_pc_domain *domain)
{
	if (domain == NULL)
		return;

	mtx_enter(&writeback_jobs_mtx);
	KASSERT(domain->ud_preparing != 0);
	domain->ud_preparing--;
	wakeup(domain);
	mtx_leave(&writeback_jobs_mtx);
}

/* Reference the domain before releasing the vnode or fault reference. */
struct uvm_pc_domain *
uvm_pc_domain_hold(struct vnode *vp)
{
	struct uvm_pc_domain *domain;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	domain = vp->v_mount == NULL ? NULL :
	    READ_ONCE(vp->v_mount->mnt_writeback_domain);
	if (domain != NULL) {
		mtx_enter(&writeback_jobs_mtx);
		if (domain->ud_closing)
			domain = NULL;
		else
			domain->ud_refs++;
		mtx_leave(&writeback_jobs_mtx);
	}
	return domain;
}

void
uvm_pc_domain_rele(struct uvm_pc_domain *domain)
{
	if (domain == NULL)
		return;

	mtx_enter(&writeback_jobs_mtx);
	KASSERT(domain->ud_refs != 0);
	domain->ud_refs--;
	wakeup(domain);
	mtx_leave(&writeback_jobs_mtx);
}

/*
 * A failed reservation has released all local windows and ended any resize. The
 * writer still has its input and its write(2) serialization, neither of which
 * is needed for output. The timed wait also lets it recheck forced reclaim if
 * the server never replies and no slot becomes free.
 */
int
uvm_pc_domain_wait(struct uvm_pc_domain *domain, int flags)
{
	int error = 0;

	if (domain == NULL)
		return EIO;
	uvm_pc_cleaner_request();
	mtx_enter(&writeback_jobs_mtx);
	KASSERT(domain->ud_refs != 0);
	if (domain->ud_closing)
		error = EIO;
	else if (domain->ud_dirty != 0 || domain->ud_preparing != 0) {
		domain->ud_budget_waits++;
		counters_inc(uvmexp_counters, file_budgetwaits);
		upc_domain_trace(domain, UVM_PC_TRACE_BUDGET);
		error = msleep_nsec(domain, &writeback_jobs_mtx, PVM | (flags & PCATCH),
		    "upcdirty", MSEC_TO_NSEC(10));
	}
	mtx_leave(&writeback_jobs_mtx);
	return error == EWOULDBLOCK ? 0 : error;
}

/* Hold the object lock while charging the mount budget. */
int
uvm_pc_domain_charge(struct uvm_object *uobj, unsigned int count)
{
	struct uvm_pc_domain *domain = uvm_pc_domain_lookup(uobj);
	int admitted, request;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(domain != NULL);
	mtx_enter(&writeback_jobs_mtx);
	admitted = !domain->ud_closing &&
	    count <= domain->ud_dirty_limit - domain->ud_dirty;
	if (admitted)
		domain->ud_dirty += count;
	request = domain->ud_dirty >= domain->ud_dirty_limit / 2;
	upc_domain_trace(domain, UVM_PC_TRACE_DEVICE);
	mtx_leave(&writeback_jobs_mtx);
	if (request) {
		WRITE_ONCE(((struct uvm_vnode *)uobj)->u_wb_pending, 1);
		uvm_pc_cleaner_request();
	}
	return admitted;
}

void
uvm_pc_domain_uncharge(struct uvm_object *uobj, unsigned int count)
{
	struct uvm_pc_domain *domain = uvm_pc_domain_lookup(uobj);

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(domain != NULL);

	mtx_enter(&writeback_jobs_mtx);
	KASSERT(count <= domain->ud_dirty);
	domain->ud_dirty -= count;
	upc_domain_trace(domain, UVM_PC_TRACE_DEVICE);
	wakeup(domain);
	mtx_leave(&writeback_jobs_mtx);
}

/* Private fallback only: immutable hardware leaves never allocate here. */
struct uvm_pc_image *
uvm_pc_private_alloc(int nowait)
{
	struct upc_private_image *private;

	KERNEL_ASSERT_LOCKED();
	CTASSERT(offsetof(struct upc_private_image, pi_image) == 0);

	private = malloc(sizeof(*private), M_TEMP,
	    (nowait ? M_NOWAIT : M_WAITOK) | M_ZERO);
	if (private == NULL)
		return NULL;
	if (uvm_pc_image_alloc(&private->pi_image, PAGE_SIZE, !nowait) != 0) {
		free(private, M_TEMP, sizeof(*private));
		return NULL;
	}

	task_set(&private->pi_task, uvm_pc_private_free_task, private);
	return &private->pi_image;
}

/*
 * The free task may run immediately, so the vnode, object and pages cannot be
 * used after queueing it.
 */
void
uvm_pc_private_free(struct uvm_pc_image *image)
{
	struct upc_private_image *private = (struct upc_private_image *)image;

	KASSERT(upc_free_taskq != NULL);
	(void)task_add(upc_free_taskq, &private->pi_task);
}

static void
uvm_pc_private_free_task(void *arg)
{
	struct upc_private_image *private = arg;

	KERNEL_LOCK();
	uvm_pc_image_free(&private->pi_image);
	free(private, M_TEMP, sizeof(*private));
	KERNEL_UNLOCK();
}

/*
 * The transfer buffers are reserved before a worker can take file pages busy.
 */
static int
uvm_pc_worker_image_alloc(int c, int class, int waitok)
{
	struct uvm_pc_image image;
	int error, size;

	size = class == UVM_PC_IO_PHYSICAL ?
	    ptoa(uvm_pc_worker_pages(uvmexp.npages)) :
	    PAGE_SIZE;
	error = uvm_pc_image_alloc(&image, size, waitok);
	if (error != 0 && size > PAGE_SIZE)
		error = uvm_pc_image_alloc(&image, PAGE_SIZE, waitok);
	if (error != 0)
		return error;
	upc_imageva[c] = image.ui_va;
	upc_imagenpages[c] = image.ui_npages;
	upc_imagemanaged[c] = image.ui_managed;
	memcpy(upc_imagepg[c], image.ui_pages, sizeof(image.ui_pages));
	return 0;
}

/*
 * Optional, bounded reservations. Every image stays private to its job.
 * A short reserve lowers the accepted page count so no selected live page
 * waits through an earlier request's I/O. Without a batch, write-behind on the
 * original two descriptors accepts one page in executor fallback storage.
 * Extra descriptors can be used only with a private image.
 */
static struct upc_batch *
uvm_pc_worker_batch_init(struct uvm_pc_job *job)
{
#ifdef __HAVE_PMAP_MPSAFE_IO_COPY
	struct upc_batch *batch;
	unsigned long limit;
	int i;

	if (!pmap_mpsafe_io_copy())
		return NULL;

	batch = malloc(sizeof(*batch), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (batch == NULL)
		return NULL;
	batch->ub_io = uvm_pc_io_batch_init(uvm_pc_job_notify, job,
	    &job->uj_urgent);
	if (batch->ub_io == NULL) {
		free(batch, M_DEVBUF, sizeof(*batch));
		return NULL;
	}

	limit = (unsigned long)uvmexp.npages / 128;
	if (upc_full_reserve)
		limit = MAX(limit, 2UL * atop(MAXBSIZE));
	for (i = 0; i < UPC_BATCH_REQUESTS; i++) {
		if (upc_batch_image_pages + atop(MIN(MAXBSIZE, MAXPHYS)) >
		    limit)
			break;
		if (uvm_pc_image_alloc(&batch->ub_images[i],
		    MIN(MAXBSIZE, MAXPHYS), 0) != 0)
			break;
		upc_batch_image_pages += batch->ub_images[i].ui_npages;
		batch->ub_capacity++;
	}

	if (batch->ub_capacity == 0) {
		uvm_pc_io_batch_discard(batch->ub_io);
		free(batch, M_DEVBUF, sizeof(*batch));
		return NULL;
	}
	return batch;
#else
	return NULL;
#endif
}

/*
 * Allocated job descriptors stay at fixed addresses for their callbacks until
 * shutdown. Device registration grows the pool outside writeback_jobs_mtx. Unbinding
 * removes demand immediately and frees existing slots for other devices. Slots
 * already allocated remain usable after a partial allocation.
 */
void
uvm_pc_writebehind_device(struct vnode *vp, unsigned int openings)
{
	struct uvm_pc_job *job;
	unsigned int n, old, initial;
	int retry;

	mtx_enter(&writeback_jobs_mtx);
	initial = upc_nwritebehind;
	old = READ_ONCE(vp->v_wbopenings);
	if (old != 0) {
		KASSERT(upc_wb_ndevices != 0);
		upc_wb_ndevices--;
		upc_wb_wanted -= upc_wb_device_slots(old);
	}
	WRITE_ONCE(vp->v_wbopenings, openings);
	if (openings != 0) {
		upc_wb_ndevices++;
		upc_wb_wanted += upc_wb_device_slots(openings);
	}

	if (!upc_wb_growing && openings != 0) {
		upc_wb_growing = 1;
		while (upc_nwritebehind < MIN(upc_wb_max, upc_wb_wanted)) {
			n = upc_nwritebehind;
			mtx_leave(&writeback_jobs_mtx);
			job = &upc_writebehind[n];
			job->uj_class = UVM_PC_IO_PHYSICAL;
			job->uj_lane = UPC_WB_LANE;
			job->uj_worker = -1;
			task_set(&job->uj_task, uvm_pc_worker, job);
			job->uj_batch = uvm_pc_worker_batch_init(job);
			mtx_enter(&writeback_jobs_mtx);
			if (job->uj_batch == NULL)
				break;
			SLIST_INSERT_HEAD(&upc_wb_free, job, uj_link);
			WRITE_ONCE(upc_nwritebehind, n + 1);
		}
		upc_wb_growing = 0;
	}

	/* A newly usable credit also satisfies a previously refused cleaner. */
	retry = (upc_nwritebehind != initial || openings != old) &&
	    (upc_clean_deferred & (1U << UPC_WB_LANE)) != 0;
	if (retry)
		upc_clean_deferred &= ~(1U << UPC_WB_LANE);
	mtx_leave(&writeback_jobs_mtx);

	if (retry)
		uvm_pc_cleaner_request();
}

/* Under writeback_jobs_mtx, check both the per-object and global job limits. */
static struct uvm_pc_job *
uvm_pc_job_available(unsigned int lane, struct uvm_object *uobj)
{
	struct uvm_pc_job *jobs;
	struct uvm_vnode *uvn;
	struct vnode *devvp;
	unsigned int i, n, openings;

	if (lane == UPC_WB_LANE) {
		if (uobj != NULL) {
			uvn = (struct uvm_vnode *)uobj;
			devvp = uvn->u_wb_devvp;
			KASSERT(devvp != NULL);
			openings = READ_ONCE(devvp->v_wbopenings);
			if (devvp->v_wbjobs >= upc_wb_device_limit(openings) ||
			    uvn->u_vnode->v_wbjobs >= upc_wb_file_slots(openings))
				return NULL;
		}
		return SLIST_FIRST(&upc_wb_free);
	}
	n = uvm_pc_lane_jobs(lane, &jobs);
	for (i = 0; i < n; i++)
		if (jobs[i].uj_state == UPC_JOB_FREE)
			return &jobs[i];
	return NULL;
}

static struct uvm_pc_job *
uvm_pc_job_get(struct uvm_object *uobj, int c, int flags)
{
	struct uvm_pc_job *job;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	unsigned int openings;
	struct uvm_pc_domain *domain;

	KASSERT(uobj != NULL);
	KASSERT(rw_write_held(uobj->vmobjlock));

	if (uvn->u_flush != NULL || uvn->u_fsync != 0)
		return NULL;

	domain = c == UVM_PC_IO_LOGICAL ?
	    uvm_pc_domain_lookup(uobj) : NULL;
	c = c * UPC_LANES +
	    ((flags & PGO_PDFREECLUST) ? UPC_RECLAIM : UPC_WRITEBEHIND);

	mtx_enter(&writeback_jobs_mtx);
	job = domain != NULL ? uvm_pc_domain_available(domain) :
	    uvm_pc_job_available(c, uobj);
	if (job != NULL) {
		if (c == UPC_WB_LANE) {
			KASSERT(job == SLIST_FIRST(&upc_wb_free));
			SLIST_REMOVE_HEAD(&upc_wb_free, uj_link);
			uvn->u_vnode->v_wbjobs++;
			uvn->u_wb_devvp->v_wbjobs++;
			openings = READ_ONCE(uvn->u_wb_devvp->v_wbopenings);
			job->uj_requests = openings == 0 || ISSET(openings,
			    BIO_WB_SHARED) ? UPC_BATCH_REQUESTS :
			    MIN(openings, UPC_BATCH_REQUESTS);
		}
		if (domain != NULL) {
			domain->ud_active++;
			job->uj_lane = c;
		}
		/*
		 * A job consumes one of the object's slots as soon as it is
		 * reserved.
		 */
		job->uj_uobj = uobj;
		KASSERT(job->uj_flush == NULL);
		job->uj_vp = ((struct uvm_vnode *)uobj)->u_vnode;
		WRITE_ONCE(*(u_int *)&job->uj_urgent, 0);
		job->uj_sync = job->uj_syncclosed = 0;
		job->uj_state = UPC_JOB_RESERVED;
	} else if (c % UPC_LANES == UPC_WRITEBEHIND)
		upc_clean_deferred |= 1U << c;
	mtx_leave(&writeback_jobs_mtx);
	return job;
}

/*
 * A full queue or per-object job limit makes it unnecessary to rotate the dirty
 * list or take pages busy. NULL tests only device capacity. The capacity check
 * and deferred registration use job_put's mutex, so a slot is either available
 * now or a later release wakes the waiter. Enqueue still performs the actual
 * reservation.
 */
int
uvm_pc_writeback_ready(struct uvm_object *uobj, unsigned int class)
{
	struct uvm_pc_domain *domain;
	unsigned int lane;
	int ready;

	if (class >= UPC_CLASSES)
		return 1;	/* enqueue rejects invalid backing classes */
	domain = class == UVM_PC_IO_LOGICAL ?
	    uvm_pc_domain_lookup(uobj) : NULL;
	lane = class * UPC_LANES + UPC_WRITEBEHIND;
	mtx_enter(&writeback_jobs_mtx);
	ready = domain != NULL ? uvm_pc_domain_available(domain) != NULL :
	    uvm_pc_job_available(lane, uobj) != NULL;
	if (!ready)
		upc_clean_deferred |= 1U << lane;
	mtx_leave(&writeback_jobs_mtx);
	return ready;
}

/* The slot becomes free before reclaim or deferred cleaning is notified. */
static int
uvm_pc_job_put(struct uvm_pc_job *job)
{
	unsigned int lanes;
	int i, retry;

	mtx_enter(&writeback_jobs_mtx);
	KASSERT(job->uj_state == UPC_JOB_CLAIMED);
	KASSERT(job->uj_flush == NULL);
	job->uj_state = UPC_JOB_FREE;
	if (job->uj_lane == UPC_WB_LANE)
		SLIST_INSERT_HEAD(&upc_wb_free, job, uj_link);
	if (job->uj_domain != NULL) {
		KASSERT(job->uj_domain->ud_active != 0);
		job->uj_domain->ud_active--;
		wakeup(job->uj_domain);
	}
	if (job->uj_class == UVM_PC_IO_PHYSICAL) {
		/*
		 * Completion has already cleaned successful pages or freed
		 * them.
		 */
		for (i = 0; i < job->uj_npages; i++) {
			if (job->uj_status[i] == 0 || job->uj_pages[i] == NULL) {
				upc_physical_generation++;
				break;
			}
		}
	}
	lanes = 1U << job->uj_lane;
	/* Both logical lanes and foreground output share these credits. */
	if (job->uj_domain != NULL)
		lanes = 3U << (UVM_PC_IO_LOGICAL * UPC_LANES);
	retry = upc_clean_deferred & lanes;
	upc_clean_deferred &= ~lanes;
	if (job->uj_class == UVM_PC_IO_PHYSICAL &&
	    job->uj_lane % UPC_LANES == UPC_RECLAIM) {
		upc_reclaim_generation++;
		wakeup(&upc_reclaim_generation);
	}

	mtx_leave(&writeback_jobs_mtx);
	return retry;
}

/*
 * Dirty page, object locked, before the scanner makes it BUSY. This is a
 * hint, not a reservation: enqueue still checks the limits under
 * writeback_jobs_mtx. A full reclaim lane is skipped for the rest of the bounded
 * scan pass. Clean pages and other providers must remain available to
 * reclaim.
 */
int
uvm_pc_reclaim_ready(struct vm_page *pg, unsigned int *full)
{
	struct uvm_pc_job *jobs;
	struct uvm_pc_domain *domain;
	unsigned int bit, c, i, n;
	int ready = 0;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));

	/* This object is paused, not the device's entire reclaim lane. */
	if (((struct uvm_vnode *)pg->uobject)->u_flush != NULL ||
	    ((struct uvm_vnode *)pg->uobject)->u_fsync != 0 ||
	    (pg->pg_flags & PG_WRITEIMAGE))
		return 0;

	/* The pager handles missing or invalid backing. */
	if (pg->pg_filemap == NULL ||
	    pg->pg_filemap->um_class >= UPC_CLASSES)
		return 1;

	c = pg->pg_filemap->um_class;
	domain = c == UVM_PC_IO_LOGICAL ?
	    uvm_pc_domain_lookup(pg->uobject) : NULL;
	if (domain != NULL) {
		mtx_enter(&writeback_jobs_mtx);
		ready = uvm_pc_domain_available(domain) != NULL;
		mtx_leave(&writeback_jobs_mtx);
		/* A full mount does not make every LOGICAL mount full. */
		return ready;
	}

	bit = 1U << c;
	if (*full & bit)
		return 0;

	c = c * UPC_LANES + UPC_RECLAIM;
	n = uvm_pc_lane_jobs(c, &jobs);
	mtx_enter(&writeback_jobs_mtx);
	for (i = 0; i < n; i++) {
		if (jobs[i].uj_state == UPC_JOB_FREE) {
			ready = 1;
			break;
		}
	}
	mtx_leave(&writeback_jobs_mtx);
	if (!ready)
		*full |= bit;
	return ready;
}

/* Physical cleaning can make a later scan productive without freeing now. */
void
uvm_pc_reclaim_status(unsigned int *generation, unsigned int *pending)
{
	struct uvm_pc_job *jobs;
	unsigned int lane, i, n;

	mtx_enter(&writeback_jobs_mtx);
	*generation = upc_physical_generation;
	*pending = 0;
	for (lane = 0; lane < UPC_LANES; lane++) {
		n = uvm_pc_lane_jobs(UVM_PC_IO_PHYSICAL * UPC_LANES + lane,
		    &jobs);
		for (i = 0; i < n; i++)
			if (jobs[i].uj_state != UPC_JOB_FREE)
				(*pending)++;
	}
	mtx_leave(&writeback_jobs_mtx);
}

/* Snapshot before observing a full lane, so its completion cannot be lost. */
unsigned int
uvm_pc_reclaim_gen(void)
{
	unsigned int generation;

	mtx_enter(&writeback_jobs_mtx);
	generation = upc_reclaim_generation;
	mtx_leave(&writeback_jobs_mtx);
	return generation;
}

/*
 * Before waiting the scanner has released all object and page queue locks and
 * has no unqueued busy pages. MP-safe callers enter without the kernel lock.
 * For other callers msleep drops and restores it. Sleep registration checks the
 * generation and pending physical jobs together. MFS and vnd jobs may
 * themselves need another scan and cannot promise to free a page. A device
 * needing reclaim cannot block the scanner indefinitely because the wait has a
 * timeout. Returning a physical slot wakes it sooner.
 */
void
uvm_pc_reclaim_wait(unsigned int generation, unsigned int full)
{
	struct uvm_pc_job *jobs;
	unsigned int i, n;
	int pending = 0;

	if (pmap_mpsafe_io_copy())
		KERNEL_ASSERT_UNLOCKED();
	else
		KERNEL_ASSERT_LOCKED();
	if (!(full & (1U << UVM_PC_IO_PHYSICAL)))
		return;
	n = uvm_pc_lane_jobs(UVM_PC_IO_PHYSICAL * UPC_LANES +
	    UPC_RECLAIM, &jobs);
	mtx_enter(&writeback_jobs_mtx);
	if (generation == upc_reclaim_generation) {
		for (i = 0; i < n; i++)
			if (jobs[i].uj_state != UPC_JOB_FREE)
				pending = 1;
		if (pending)
			(void)msleep_nsec(&upc_reclaim_generation, &writeback_jobs_mtx,
			    PVM, "upclane", MSEC_TO_NSEC(10));
	}
	mtx_leave(&writeback_jobs_mtx);
}

/*
 * Physical output uses retained block maps. MFS executes copyin/copyout in
 * its server process. Only direct vnd output enters a lower FFS allocator
 * here. Each supported layer can retain a target and a previous EOF block.
 */
static unsigned int
uvm_pc_worker_depth(unsigned int class)
{
	switch (class) {
	case UVM_PC_IO_VND:
		return 1;
	case UVM_PC_IO_VND2:
		return 2;
	default:
		return 0;
	}
}

static int
uvm_pc_worker_reserve(unsigned int worker, int waitok)
{
	unsigned int c, i;
	int error;

	KASSERT(worker < UPC_WORKERS + 2);
	c = worker * UPC_NEST_IMAGES;
	for (i = 0; i < UPC_NEST_IMAGES; i++) {
		error = uvm_pc_image_alloc(&upc_sync_images[c + i], PAGE_SIZE,
		    waitok);
		if (error != 0)
			return error;
	}
	if (!upc_full_reserve)
		return 0;
	upc_alloc_nimages[worker] = UPC_ALLOC_NEST_IMAGES;
	c = worker * UPC_ALLOC_NEST_IMAGES;
	for (i = 0; i < upc_alloc_nimages[worker]; i++) {
		error = uvm_pc_image_alloc(&upc_alloc_images[c + i], MAXBSIZE, 0);
		if (error != 0)
			return error;
	}
	return 0;
}

/* The first mount failed before any regular file could use these images. */
static void
uvm_pc_worker_unreserve(unsigned int worker)
{
	struct uvm_pc_image image;
	unsigned int c, i;

	if (upc_imageva[worker] != 0) {
		memset(&image, 0, sizeof(image));
		image.ui_va = upc_imageva[worker];
		image.ui_npages = upc_imagenpages[worker];
		image.ui_managed = upc_imagemanaged[worker];
		memcpy(image.ui_pages, upc_imagepg[worker],
		    sizeof(image.ui_pages));
		uvm_pc_image_free(&image);
		upc_imageva[worker] = 0;
		upc_imagenpages[worker] = upc_imagemanaged[worker] = 0;
		memset(upc_imagepg[worker], 0, sizeof(upc_imagepg[worker]));
	}

	c = worker * UPC_NEST_IMAGES;
	for (i = 0; i < UPC_NEST_IMAGES; i++) {
		if (upc_sync_images[c + i].ui_va != 0)
			uvm_pc_image_free(&upc_sync_images[c + i]);
		memset(&upc_sync_images[c + i], 0,
		    sizeof(upc_sync_images[c + i]));
	}

	if (!upc_full_reserve)
		return;
	c = worker * UPC_ALLOC_NEST_IMAGES;
	for (i = 0; i < upc_alloc_nimages[worker]; i++) {
		if (upc_alloc_images[c + i].ui_va != 0)
			uvm_pc_image_free(&upc_alloc_images[c + i]);
		memset(&upc_alloc_images[c + i], 0,
		    sizeof(upc_alloc_images[c + i]));
	}
	upc_alloc_nimages[worker] = 0;
}

/*
 * Keep separate reclaim and writebehind queues for every mounted block-device
 * class. A nested allocator must not wait behind the output that called it.
 * On small machines the first mount creates each pair of queues. Logical
 * filesystems submit work to their mount's domain.
 */
static int
uvm_pc_worker_class_init(unsigned int class, int waitok)
{
	static const char * const names[UPC_QUEUES] = {
		"upcphysp", "upcphysw", "upcmfsp", "upcmfsw",
		"upcvnd1p", "upcvnd1w", "upcvnd2p", "upcvnd2w",
		"upclogp", "upclogw"
	};
	struct taskq *queues[UPC_LANES] = { NULL };
	struct uvm_pc_job *jobs, *job;
	unsigned int c, i, n, nthreads;
	int error, worker;

	KASSERT(rw_write_held(&upc_worker_lock));
	KASSERT(class < UPC_CLASSES);

	if (class == UVM_PC_IO_PHYSICAL) {
		upc_physical_workers = UPC_PHYSICAL_WORKERS;
		if (!upc_full_reserve)
			upc_physical_workers = uvm_pc_worker_count(uvmexp.npages,
			    MIN(UPC_PHYSICAL_WORKERS, MAX(1, ncpusfound)));
		nthreads = upc_physical_workers;
	} else
		nthreads = 1;

	for (c = class * UPC_LANES; c < (class + 1) * UPC_LANES; c++) {
		for (i = 0; i < nthreads; i++) {
			worker = c < UPC_LANES ? c * UPC_PHYSICAL_WORKERS + i :
			    c + (UPC_PHYSICAL_WORKERS - 1) * UPC_LANES;
			error = uvm_pc_worker_image_alloc(worker, class,
			    waitok);
			if (error != 0)
				goto failed;
			error = uvm_pc_worker_reserve(worker, waitok);
			if (error != 0)
				goto failed;
		}
	}

	for (c = class * UPC_LANES; c < (class + 1) * UPC_LANES; c++) {
		queues[c % UPC_LANES] = taskq_create(names[c], nthreads, IPL_VM,
		    TASKQ_MPSAFE | TASKQ_REQUIRED);
		if (queues[c % UPC_LANES] == NULL) {
			error = ENOMEM;
			goto failed;
		}
	}

	for (c = class * UPC_LANES; c < (class + 1) * UPC_LANES; c++) {
		upc_taskqs[c] = queues[c % UPC_LANES];
		n = uvm_pc_lane_jobs(c, &jobs);
		if (c == UPC_WB_LANE)
			n = MIN(upc_wb_max, UPC_WB_FALLBACK);
		for (i = 0; i < n; i++) {
			job = &jobs[i];
			job->uj_class = class;
			job->uj_lane = c;
			worker = c < UPC_LANES ? c * UPC_PHYSICAL_WORKERS +
			    i % nthreads :
			    c + (UPC_PHYSICAL_WORKERS - 1) * UPC_LANES;
			job->uj_worker = worker;
			if (c == UPC_WB_LANE) {
				job->uj_worker = -1;
				job->uj_batch = uvm_pc_worker_batch_init(job);
				if (job->uj_batch == NULL && i >= UPC_JOBS)
					break;
				SLIST_INSERT_HEAD(&upc_wb_free, job, uj_link);
				upc_nwritebehind = MAX(UPC_JOBS, i + 1);
			}
			task_set(&job->uj_task, uvm_pc_worker, job);
		}
	}
	return 0;

failed:
	for (c = class * UPC_LANES; c < (class + 1) * UPC_LANES; c++) {
		if (queues[c % UPC_LANES] != NULL)
			taskq_destroy(queues[c % UPC_LANES]);
		for (i = 0; i < nthreads; i++) {
			worker = c < UPC_LANES ? c * UPC_PHYSICAL_WORKERS + i :
			    c + (UPC_PHYSICAL_WORKERS - 1) * UPC_LANES;
			uvm_pc_worker_unreserve(worker);
		}
	}
	return error;
}

/*
 * Prepare both images for each allocator that a mounted FFS can enter.
 * The syncer and pagedaemon can enter the outer FFS and its backing files.
 * A vnd worker can enter only the underlying filesystems. All of these
 * contexts can serve mounts with different block sizes.
 */
static int
uvm_pc_alloc_grow(unsigned int class, size_t size, int waitok)
{
	struct {
		struct uvm_pc_image image;
		unsigned int slot;
	} *changes;
	struct uvm_pc_image old;
	unsigned int counts[UPC_WORKERS + 2];
	unsigned int c, i, n, nchanges, depth, worker;
	int error = 0;

	KASSERT(rw_write_held(&upc_worker_lock));
	size = MAX(round_page(size), upc_alloc_size);
	if (size == upc_alloc_size && upc_taskqs[class * UPC_LANES] != NULL)
		return 0;

	memcpy(counts, upc_alloc_nimages, sizeof(counts));
	depth = uvm_pc_worker_depth(class);
	counts[UPC_WORKERS] = MAX(counts[UPC_WORKERS], 2 * (1 + depth));
	counts[UPC_WORKERS + 1] = counts[UPC_WORKERS];
	if (depth != 0) {
		worker = (class + UPC_PHYSICAL_WORKERS - 1) * UPC_LANES;
		for (i = 0; i < UPC_LANES; i++)
			counts[worker + i] = 2 * depth;
	}

	nchanges = 0;
	for (worker = 0; worker < nitems(counts); worker++) {
		nchanges += counts[worker];
		if (size == upc_alloc_size)
			nchanges -= upc_alloc_nimages[worker];
	}
	if (nchanges == 0)
		return uvm_pc_worker_class_init(class, waitok);
	changes = mallocarray(nchanges, sizeof(*changes), M_TEMP,
	    waitok ? M_WAITOK : M_NOWAIT);
	if (changes == NULL)
		return ENOMEM;
	n = 0;
	for (worker = 0; worker < nitems(counts); worker++) {
		i = size == upc_alloc_size ? upc_alloc_nimages[worker] : 0;
		for (; i < counts[worker]; i++) {
			changes[n].slot = worker * UPC_ALLOC_NEST_IMAGES + i;
			error = uvm_pc_image_alloc(&changes[n].image, size,
			    waitok);
			if (error != 0)
				goto out;
			n++;
		}
	}
	KASSERT(n == nchanges);
	if (upc_taskqs[class * UPC_LANES] == NULL) {
		error = uvm_pc_worker_class_init(class, waitok);
		if (error != 0)
			goto out;
	}

	/* A checked-out image has no VA in its slot until it is returned. */
	mtx_enter(&upc_images_mtx);
	for (i = 0; i < n; i++) {
		c = changes[i].slot;
		old = upc_alloc_images[c];
		upc_alloc_images[c] = changes[i].image;
		changes[i].image = old;
	}
	memcpy(upc_alloc_nimages, counts, sizeof(counts));
	mtx_leave(&upc_images_mtx);
	upc_alloc_size = size;
out:
	for (i = 0; i < n; i++) {
		if (changes[i].image.ui_va != 0)
			uvm_pc_image_free(&changes[i].image);
	}
	free(changes, M_TEMP, nchanges * sizeof(*changes));
	return error;
}

/* Mount reserves both lanes before any regular file can use them. */
int
uvm_pc_worker_prepare(struct vnode *vp, size_t size)
{
	unsigned int class;
	int error;

	KERNEL_ASSERT_LOCKED();
	class = uvm_pc_provider_class(vp);
	if (upc_full_reserve || class >= UVM_PC_IO_LOGICAL)
		return 0;
	KASSERT(size > 0 && size <= MAXBSIZE);
	rw_enter(&upc_worker_lock, RW_WRITE);
	error = uvm_pc_alloc_grow(class, size, curproc != &proc0);
	rw_exit(&upc_worker_lock);
	return error;
}

void
uvm_pc_worker_init(void)
{
	unsigned int c;
	struct uvm_pc_job *reserve;
	unsigned long slots;

	CTASSERT(UPC_PHYSICAL_WORKERS > 0 && UPC_PHYSICAL_WORKERS <= UPC_JOBS);
	CTASSERT(UPC_WB_MAX >= UPC_WB_FALLBACK && UPC_WB_FALLBACK >= UPC_JOBS);

	/*
	 * Available physical memory, kernel address space and the metadata pool
	 * limit the number of full transfer groups.
	 */
	slots = MIN((unsigned long)uvmexp.npages / 128 /
	    (UPC_BATCH_REQUESTS * atop(MIN(MAXBSIZE, MAXPHYS))),
	    (uint64_t)VM_KERNEL_SPACE_SIZE / 128 /
	    (UPC_BATCH_REQUESTS * MIN(MAXBSIZE, MAXPHYS)));
	slots = MAX(UPC_JOBS, MIN(UPC_WB_MAX, slots));
	if (slots > UPC_JOBS) {
		reserve = mallocarray(slots, sizeof(*reserve), M_DEVBUF,
		    M_NOWAIT | M_ZERO);
		if (reserve != NULL) {
			upc_writebehind = reserve;
			upc_wb_max = slots;
		}
	}

	/* Use the physical page count reported by hw.physmem. */
	upc_full_reserve = physmem >= atop(1024UL * 1024 * 1024);
	if (upc_full_reserve) {
		rw_enter(&upc_worker_lock, RW_WRITE);
		for (c = 0; c < UPC_CLASSES; c++) {
			if (uvm_pc_worker_class_init(c, 0) != 0)
				panic("upc: cannot reserve worker resources");
		}
		rw_exit(&upc_worker_lock);
	}
	upc_cached_limit = MIN(UPC_CACHED_IMAGES,
	    MAX(1UL, uvmexp.npages / atop(128 * 1024 * 1024)));

	/* These callers can enter any supported stack before a worker does. */
	if (uvm_pc_worker_reserve(UPC_WORKERS, 0) != 0 ||
	    uvm_pc_worker_reserve(UPC_WORKERS + 1, 0) != 0)
		panic("upc: cannot reserve synchronous transfer images");

	mtx_init(&upc_terminal_mtx, IPL_VM);
	for (c = 0; c < UPC_TERMINAL_CLASSES; c++)
		if (uvm_pc_image_alloc(&upc_terminal_images[c], PAGE_SIZE, 0) != 0)
			panic("upc: cannot reserve terminal transfer image");

	upc_free_taskq = taskq_create("upcfree", 1, IPL_VM,
	    TASKQ_MPSAFE | TASKQ_REQUIRED);
	if (upc_free_taskq == NULL)
		panic("upc: cannot create image free taskq");
	upc_clean_taskq = taskq_create("upcclean", 1, IPL_VM,
	    TASKQ_MPSAFE | TASKQ_REQUIRED);
	if (upc_clean_taskq == NULL)
		panic("upc: cannot create cleaner taskq");
	task_set(&upc_clean_task, uvm_pc_cleaner, NULL);

	/* MP-safe timeouts must run in process context. */
	timeout_set_flags(&upc_settle_timeout, uvm_pc_settle_tick, NULL,
	    KCLOCK_NONE, TIMEOUT_PROC | TIMEOUT_MPSAFE);
	timeout_set_flags(&upc_clean_timeout, uvm_pc_clean_tick, NULL,
	    KCLOCK_NONE, TIMEOUT_PROC | TIMEOUT_MPSAFE);
	timeout_add_sec(&upc_clean_timeout, 30);
}

/* Safe while holding an object lock or in fault/interrupt context. */
void
uvm_pc_cleaner_request(void)
{
	(void)task_add(upc_clean_taskq, &upc_clean_task);
}

/* Low-volume writes and PTE-only dirties must also reach stable storage. */
static void
uvm_pc_clean_tick(void *arg)
{
	uvm_pc_cleaner_request();
	timeout_add_sec(&upc_clean_timeout, 30);
}

static void
uvm_pc_cleaner(void *arg)
{

	unsigned int remaining;
	int initial = 1, more, sliced;

	KERNEL_ASSERT_UNLOCKED();

	/*
	 * Each object snapshots its unassigned charged count on the first pass.
	 * Continue bounded slices until that snapshot is visited. BUSY pages
	 * rotate but do not extend the pass. Queue pressure defers the
	 * object until completion or the next periodic request, never spins.
	 */
	do {
		more = 0;
		remaining = uvm_pc_clean_count();
		sliced = remaining != 0;
		if (sliced) {
			remaining = uvm_pc_clean(remaining, initial, &more);
		}

		if (sliced)
			sched_pause(yield);
		while (remaining != 0) {
			remaining = uvm_pc_clean(remaining, initial, &more);

			sched_pause(yield);
		}
		initial = 0;
	} while (more);
}

/* May be called under the physical-page allocator lock. */
int
uvm_pc_worker_index(struct proc *p)
{
	int c;

	if (p == NULL)
		return -1;
	for (c = 0; c < UPC_WORKERS; c++)
		if ((struct proc *)READ_ONCE(upc_workers[c]) == p)
			return c;
	return -1;
}

/* Write-behind makes no promise to release a physical page. */
int
uvm_pc_reclaim_worker_p(struct proc *p)
{

	return p != NULL && (READ_ONCE(p->p_pageio_worker) & UPC_WORKER_RECLAIM);
}

/*
 * All jobs count as outstanding paging. Write-behind promises no freed
 * page, and a nested provider can itself need more free memory to finish.
 * The pagedaemon subtracts these pages from its expected-free estimate.
 */
unsigned int
uvm_pc_nofree_pending(void)
{
	return READ_ONCE(upc_nofree);
}

/*
 * Reserve before making local pages busy. Other callers allocate private
 * images. Reclaim can enter through nested provider I/O with pages
 * already busy, so it uses a separate reserved image. Each worker
 * has UPC_NEST_IMAGES nested images in addition to its outer image.
 * The mount reserves these before starting file I/O. Syncer and pagedaemon
 * have separate boot reserves. Two direct vnd
 * layers are supported. The third image covers an outer inline flush.
 * Reject deeper vnd graphs and vnd chunks hidden behind softraid.
 *
 * Userspace and network providers need separate provisions for progress.
 * The nesting ranks cannot describe their dependencies. Exhaustion
 * returns without waiting for an image already in use. Final teardown
 * has a separate boot-reserved image for hardware I/O. Its busy
 * pages must not prevent the allocation needed to write them out.
 */
int
uvm_pc_image_get(struct uvm_pc_image *image, int waitok)
{
	return uvm_pc_image_get_size(image, PAGE_SIZE, waitok);
}

/*
 * Request capacity before acquiring local BUSY pages. Large images are
 * reusable scratch, never another cache of file data. A nested producer has
 * only its fixed one-page reserves: a larger request must fall back without
 * waiting for an image held by an ancestor operation.
 */
int
uvm_pc_image_get_size(struct uvm_pc_image *image, size_t size, int waitok)
{
	int c, end, error, held;

	memset(image, 0, sizeof(*image));
	if (size == 0 || size > MAXBSIZE)
		return EINVAL;

	c = uvm_pc_worker_index(curproc);
	if (c < 0 && curproc != NULL) {
		if (curproc == syncerproc)
			c = UPC_WORKERS;
		else if (curproc == uvm.pagedaemon_proc)
			c = UPC_WORKERS + 1;
	}

	if (c < 0) {
		if (size > PAGE_SIZE) {
			mtx_enter(&upc_images_mtx);
			if (upc_ncached_images != 0) {
				*image = upc_cached_images[--upc_ncached_images];
				memset(&upc_cached_images[upc_ncached_images], 0,
				    sizeof(*image));
				mtx_leave(&upc_images_mtx);
				return 0;
			}
			mtx_leave(&upc_images_mtx);
			size = MAXBSIZE;
		}
		/* Mapping changes retain the pmap's kernel-lock protection. */
		held = vfs_kernel_enter();
		error = uvm_pc_image_alloc(image, round_page(size), waitok);
		if (held)
			KERNEL_UNLOCK();
		return error;
	}

	if (size > PAGE_SIZE)
		return EAGAIN;
	c *= UPC_NEST_IMAGES;
	end = c + UPC_NEST_IMAGES;
	mtx_enter(&upc_images_mtx);
	for (; c < end; c++)
		if (!upc_sync_busy[c])
			break;
	if (c == end) {
		mtx_leave(&upc_images_mtx);
		return EAGAIN;
	}
	upc_sync_busy[c] = 1;
	*image = upc_sync_images[c];
	image->ui_reserve = c;
	mtx_leave(&upc_images_mtx);
	return 0;
}

/*
 * Block allocation retains two complete images while lower device I/O runs.
 * Keep these reserves separate from the three nested page-fill images. A
 * worker needs two block images per lower vnd layer. The syncer and
 * pagedaemon also need a pair for the outer allocator. A mount can grow
 * these images while an older block is still in use.
 */
int
uvm_pc_alloc_image_get(struct uvm_pc_image *image, size_t size, int waitok)
{
	int c, end;

	memset(image, 0, sizeof(*image));
	if (size == 0 || size > MAXBSIZE)
		return EINVAL;
	c = uvm_pc_worker_index(curproc);
	if (c < 0 && curproc != NULL) {
		if (curproc == syncerproc)
			c = UPC_WORKERS;
		else if (curproc == uvm.pagedaemon_proc)
			c = UPC_WORKERS + 1;
	}
	if (c < 0)
		return uvm_pc_image_get_size(image, size, waitok);
	mtx_enter(&upc_images_mtx);
	end = c * UPC_ALLOC_NEST_IMAGES + upc_alloc_nimages[c];
	c *= UPC_ALLOC_NEST_IMAGES;
	for (; c < end; c++)
		if (upc_alloc_images[c].ui_va != 0 &&
		    ptoa(upc_alloc_images[c].ui_npages) >= size)
			break;
	if (c == end) {
		mtx_leave(&upc_images_mtx);
		return EAGAIN;
	}
	*image = upc_alloc_images[c];
	upc_alloc_images[c].ui_va = 0;
	image->ui_reserve = UPC_ALLOC_IMAGE_BASE + c;
	mtx_leave(&upc_images_mtx);
	return 0;
}

void
uvm_pc_terminal_image_get(struct uvm_pc_image *image, unsigned int class)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(class < UPC_TERMINAL_CLASSES && curproc != NULL);

	mtx_enter(&upc_terminal_mtx);
	KASSERT(upc_terminal_proc[class] != curproc);
	while (upc_terminal_proc[class] != NULL) {
		upc_terminal_waiters[class]++;
		(void)msleep_nsec(&upc_terminal_proc[class],
		    &upc_terminal_mtx, PVM, "upcterm", INFSLP);
		upc_terminal_waiters[class]--;
	}

	upc_terminal_proc[class] = curproc;
	*image = upc_terminal_images[class];
	image->ui_reserve = UPC_TERMINAL_IMAGE_BASE + class;
	mtx_leave(&upc_terminal_mtx);
}

void
uvm_pc_image_put(struct uvm_pc_image *image)
{
	int c = image->ui_reserve;
	unsigned int class, i, limit;
	int held, cached;

	KASSERT(image->ui_va != 0);
	KASSERT(image->ui_npages > 0 &&
	    image->ui_npages <= UPC_IMAGE_PAGES);

	if (c >= UPC_TERMINAL_IMAGE_BASE) {
		class = c - UPC_TERMINAL_IMAGE_BASE;
		KASSERT(class < UPC_TERMINAL_CLASSES);
		mtx_enter(&upc_terminal_mtx);
		KASSERT(upc_terminal_proc[class] == curproc);
		KASSERT(image->ui_va == upc_terminal_images[class].ui_va);
		upc_terminal_proc[class] = NULL;
		if (upc_terminal_waiters[class])
			wakeup(&upc_terminal_proc[class]);
		mtx_leave(&upc_terminal_mtx);
	} else if (c >= UPC_ALLOC_IMAGE_BASE) {
		i = c - UPC_ALLOC_IMAGE_BASE;
		mtx_enter(&upc_images_mtx);
		KASSERT(i < UPC_ALLOC_IMAGES);
		if (image->ui_npages == upc_alloc_images[i].ui_npages) {
			KASSERT(upc_alloc_images[i].ui_va == 0);
			upc_alloc_images[i].ui_va = image->ui_va;
			mtx_leave(&upc_images_mtx);
		} else {
			/* A mount installed a larger image while this was in use. */
			mtx_leave(&upc_images_mtx);
			held = vfs_kernel_enter();
			uvm_pc_image_free(image);
			if (held)
				KERNEL_UNLOCK();
		}
	} else if (c < 0) {
		limit = MIN(upc_cached_limit, MAX(4, READ_ONCE(ncpusfound)));
		cached = 0;
		mtx_enter(&upc_images_mtx);
		if (image->ui_npages > 1 &&
		    image->ui_npages == UPC_IMAGE_PAGES &&
		    upc_ncached_images < limit) {
			upc_cached_images[upc_ncached_images++] = *image;
			cached = 1;
		}
		mtx_leave(&upc_images_mtx);
		if (!cached) {
			held = vfs_kernel_enter();
			uvm_pc_image_free(image);
			if (held)
				KERNEL_UNLOCK();
		}
	} else {
		mtx_enter(&upc_images_mtx);
		KASSERT(c < UPC_SYNC_IMAGES && upc_sync_busy[c]);
		KASSERT(image->ui_va == upc_sync_images[c].ui_va);
		upc_sync_busy[c] = 0;
		mtx_leave(&upc_images_mtx);
	}

	memset(image, 0, sizeof(*image));
}

/* A retained, independent physical provider can consume a private image. */
static int
uvm_pc_image_eligible(struct vnode *vp, struct vm_page *pg)
{
	return pg->wire_count == 0 && (pg->pg_flags & PG_DIRTYCHARGED) &&
	    pg->pg_filemap != NULL &&
	    pg->pg_filemap->um_kind == UVM_PC_BACKING_PHYSICAL &&
	    pg->pg_filemap->um_class == UVM_PC_IO_PHYSICAL &&
	    bio_provider_matches(vp->v_mount->mnt_io_provider,
	    pg->pg_filemap->um_devvp);
}

/*
 * Vnode flush enters and returns with the object locked. The page stays BUSY
 * unless the caller permits an immutable image to retain its identity. The
 * vnode lock keeps EOF stable. The caller holds u_nio, supplies any padding or
 * fallback buffer reserved before making pages busy and records the page
 * result. This thread submits the device request itself. Waiting for a shared
 * worker could block on a device whose backing I/O needs the same vnode lock.
 */
int
uvm_pc_writepage(struct uvm_object *uobj, struct vm_page *pg,
    vaddr_t imageva, struct vm_page *imagepg, int mpsafe, int snapshot)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct bio_provider *provider;
	enum uvm_pc_io_lock mode = UVM_PC_IO_LOCKED;
	vaddr_t kva;
	size_t valid;
	int error, unmapped, held = 0, attempt;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE));

	valid = uvm_pc_pageout_bytes(pg, uvn->u_size);
	if (pg->pg_filemap == NULL || valid == 0) {
		uvm_pc_writeback_error(uvn->u_vnode, pg->offset, EIO);
		return EIO;
	}

	if ((pg->pg_flags & PG_WRITEIMAGE) || (snapshot && imageva != 0 &&
	    imagepg != NULL && uvm_pc_image_eligible(uvn->u_vnode, pg))) {
		KASSERT(snapshot && imageva != 0 && imagepg != NULL);
		if (!(pg->pg_flags & PG_WRITEIMAGE)) {
			uvm_pc_image_copy(pg, imagepg, imageva);
			uvm_pc_image_release(pg);
		}
		rw_exit(uobj->vmobjlock);
		/* One bounded retry uses exactly these bytes, including at EOF. */
		for (attempt = 0; attempt < 2; attempt++) {
			error = uvm_pc_pageout(uvn->u_vnode, pg,
			    (caddr_t)imageva, valid, (caddr_t)imageva,
			    mpsafe ? UVM_PC_IO_MPSAFE : UVM_PC_IO_LOCKED);
			if (error != EAGAIN)
				break;
		}
		rw_enter(uobj->vmobjlock, RW_WRITE);
		return error;
	}

	rw_exit(uobj->vmobjlock);
	/* Logical completion callbacks run without the object lock. */
	if (pg->pg_filemap->um_kind == UVM_PC_BACKING_LOGICAL &&
	    !(mpsafe && vn_logical_mpsafe(uvn->u_vnode->v_op)))
		held = vfs_kernel_enter();
	else if (mpsafe)
		mode = UVM_PC_IO_MPSAFE;

	unmapped = 0;
	if (valid == PAGE_SIZE &&
	    pg->pg_filemap->um_class == UVM_PC_IO_PHYSICAL) {
		if (mode == UVM_PC_IO_MPSAFE) {
			provider = uvn->u_vnode->v_mount->mnt_io_provider;
			unmapped = bio_provider_matches(provider,
			    pg->pg_filemap->um_devvp) &&
			    bio_pageio_provider_unmapped(provider);
		} else
			unmapped = bio_pageio_unmapped(pg->pg_filemap->um_devvp);
	}
	if (unmapped) {
		error = uvm_pc_pageout(uvn->u_vnode, pg, NULL, valid,
		    NULL, mode);
		goto out;
	}

#if defined(__HAVE_PMAP_DIRECT)
	if (PMAP_PREFER_ALIGN() == 0 &&
	    pg->pg_filemap->um_kind != UVM_PC_BACKING_LOGICAL)
		kva = pmap_map_direct(pg);
	else
#endif
	{
		KASSERT(imageva != 0 && imagepg != NULL);
		uvm_pc_image_copy(pg, imagepg, imageva);
		kva = imageva;
	}

	error = uvm_pc_pageout(uvn->u_vnode, pg, (caddr_t)kva, valid,
	    (caddr_t)imageva, mode);
#if defined(__HAVE_PMAP_DIRECT)
	if (PMAP_PREFER_ALIGN() == 0 &&
	    pg->pg_filemap->um_kind != UVM_PC_BACKING_LOGICAL)
		pmap_unmap_direct(kva);
#endif

out:
	if (held)
		KERNEL_UNLOCK();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	return error;
}

/*
 * Before queueing the job, its busy pages and one u_nio reference keep all
 * extent maps and devices valid. job_freeze() revokes every writable PTE before
 * copying the first page. The cleaner does no per-page pmap work under the
 * kernel lock.
 */
static void
uvm_pc_job_prepare(struct uvm_pc_job *job, struct uvm_object *uobj,
    struct vm_page **pps, int npages, int flags)
{

	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vm_page *pg;
	int i;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(job->uj_state == UPC_JOB_RESERVED);
	KASSERT(uvn->u_flush == NULL && job->uj_flush == NULL);
	KASSERT(npages >= 0 && npages <= nitems(job->uj_pages));
	KASSERT(npages != 0 || (job->uj_domain != NULL &&
	    READ_ONCE(uvn->u_sync_pending)));
	job->uj_charged = 0;
	for (i = 0; i < npages; i++) {
		pg = pps[i];
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		KASSERT(pg->wire_count == 0);
		KASSERT(pg->pg_filemap->um_class == job->uj_class);
		job->uj_pages[i] = pg;
		job->uj_status[i] = EAGAIN;
		KASSERT((pg->pg_flags & PG_WRITEIMAGE) == 0);
		if (pg->pg_flags & PG_DIRTYCHARGED) {
			KASSERT(pg->pg_filemap->um_page == pg);
			KASSERT(pg->pg_filemap->um_queue == &uvn->u_dirtyq);
			uvm_pc_dirty_queue(pg, NULL);
			job->uj_charged++;
		}
	}
	uvn->u_nio++;
	uvn->u_wb_pages += job->uj_charged;
	KASSERT(uvn->u_wb_pages <= uvn->u_dirty_pages);
	atomic_add_int(&uvmexp.paging, npages);
	if (!(flags & PGO_PDFREECLUST) ||
	    job->uj_class != UVM_PC_IO_PHYSICAL)
		atomic_add_int(&upc_nofree, npages);
	job->uj_frozen = 0;
	job->uj_completed = 0;
	job->uj_cursor = job->uj_wave = 0;
	job->uj_error = job->uj_progress = 0;
	job->uj_wbserial = uvn->u_wb_serial;
	job->uj_npages = npages;
	job->uj_flags = flags;
	KASSERT(job->uj_uobj == uobj);
	job->uj_size = uvn->u_size;
	LIST_INSERT_HEAD(&uvn->u_wb_jobs, job, uj_object);
}

/* Object locked, pages BUSY. Success transfers only this fixed set. */
int
uvm_pc_enqueue(struct uvm_object *uobj, struct vm_page **pps, int npages,
    int flags)
{
	struct uvm_pc_job *job;
	int c, i, shortened = 0, maxpages __unused = UPC_GROUP_PAGES;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(npages > 0);

	c = pps[0]->pg_filemap->um_class;
	if (c < 0 || c >= UPC_CLASSES)
		return VM_PAGER_ERROR;
#ifdef __HAVE_PMAP_MPSAFE_IO_COPY
	if (pmap_mpsafe_io_copy() && c == UVM_PC_IO_PHYSICAL &&
	    !(flags & PGO_PDFREECLUST))
		maxpages = UVM_PC_WRITEBACK_PAGES;
#endif
	KASSERT(npages <= maxpages);
	for (i = 0; i < npages; i++)
		if (pps[i]->pg_filemap->um_class != c)
			return VM_PAGER_AGAIN;

	job = uvm_pc_job_get(uobj, c, flags);
	if (job == NULL)
		return VM_PAGER_AGAIN;
	if (job->uj_lane == UPC_WB_LANE &&
	    (flags & (PGO_FREE | PGO_PDFREECLUST)) == 0) {
		/*
		 * Every accepted page needs saved bytes before the first request.
		 * A short boot reserve accepts only this prefix. The remainder
		 * keeps its dirty queue membership and is released before a job
		 * can run or an fsync can capture its cutoff.
		 */
		maxpages = job->uj_batch != NULL ? job->uj_batch->ub_capacity *
		    job->uj_batch->ub_images[0].ui_npages : 1;
		if (npages > maxpages) {
			uvm_page_unbusy(&pps[maxpages], npages - maxpages);
			npages = maxpages;
			shortened = 1;
		}
	}

	uvm_pc_job_prepare(job, uobj, pps, npages, flags);

	mtx_enter(&writeback_jobs_mtx);
	if (shortened)
		upc_clean_deferred |= 1U << job->uj_lane;
	job->uj_state = UPC_JOB_CLAIMED;
	mtx_leave(&writeback_jobs_mtx);
	uvm_pc_job_queue(job);
	return VM_PAGER_PEND;
}

/*
 * A lazy flush selects the finite set of jobs already open. If there is no page
 * job, a zero-page job consumes the same fixed descriptor, domain slot and
 * u_nio reference. A full domain leaves the flush pending on the
 * writable-object list until a slot is returned.
 */
void
uvm_pc_sync_schedule(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_domain *domain;
	struct uvm_pc_job *job;
	const struct vnode_pageout_ops *ops;
	unsigned int i;
	int open = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));

	if (uvn->u_flush != NULL || uvn->u_fsync != 0 ||
	    !READ_ONCE(uvn->u_sync_pending) ||
	    uvn->u_io_class != UVM_PC_IO_LOGICAL ||
	    (uvn->u_flags & (UVM_VNODE_BLOCKED | UVM_VNODE_RESIZING)))
		return;

	ops = uvn->u_vnode->v_op->vop_pageout_ops;
	if (ops == NULL || ops->vu_sync == NULL) {
		WRITE_ONCE(uvn->u_sync_pending, 0);
		return;
	}

	domain = uvm_pc_domain_lookup(uobj);
	KASSERT(domain != NULL);
	if (domain == NULL)
		return;

	mtx_enter(&writeback_jobs_mtx);
	for (i = 0; i < domain->ud_njobs; i++) {
		job = &domain->ud_jobs[i];
		if (job->uj_state != UPC_JOB_FREE && job->uj_uobj == uobj &&
		    !job->uj_syncclosed) {
			job->uj_sync = 1;
			open = 1;
		}
	}
	if (open)
		WRITE_ONCE(uvn->u_sync_pending, 0);
	mtx_leave(&writeback_jobs_mtx);
	if (open)
		return;

	job = uvm_pc_job_get(uobj, UVM_PC_IO_LOGICAL, PGO_CLEANIT);
	if (job == NULL)
		return;
	uvm_pc_job_prepare(job, uobj, NULL, 0, PGO_CLEANIT);

	mtx_enter(&writeback_jobs_mtx);
	job->uj_sync = 1;
	WRITE_ONCE(uvn->u_sync_pending, 0);
	job->uj_state = UPC_JOB_CLAIMED;
	mtx_leave(&writeback_jobs_mtx);
	uvm_pc_job_queue(job);
}

/* A waiting flush drains page jobs and supplies one sync boundary. */
void
uvm_pc_sync_cancel(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_domain *domain = uvm_pc_domain_lookup(uobj);
	unsigned int i;

	KASSERT(rw_write_held(uobj->vmobjlock));
	WRITE_ONCE(uvn->u_sync_pending, 0);
	if (domain == NULL)
		return;
	mtx_enter(&writeback_jobs_mtx);
	for (i = 0; i < domain->ud_njobs; i++)
		if (domain->ud_jobs[i].uj_state != UPC_JOB_FREE &&
		    domain->ud_jobs[i].uj_uobj == uobj)
			domain->ud_jobs[i].uj_sync = 0;
	mtx_leave(&writeback_jobs_mtx);
}

/*
 * The object and filesystem cannot be reclaimed while a zero-page job is
 * pending.
 */
static void
uvm_pc_domain_drain(struct uvm_object *uobj, struct uvm_pc_domain *domain)
{
	unsigned int i;
	int pending;

	KASSERT(!rw_write_held(uobj->vmobjlock));
	mtx_enter(&writeback_jobs_mtx);
	for (;;) {
		pending = 0;
		for (i = 0; i < domain->ud_njobs; i++)
			if (domain->ud_jobs[i].uj_state != UPC_JOB_FREE &&
			    domain->ud_jobs[i].uj_uobj == uobj)
				pending = 1;
		if (!pending)
			break;
		(void)msleep_nsec(domain, &writeback_jobs_mtx, PVM, "upcsync", INFSLP);
	}
	mtx_leave(&writeback_jobs_mtx);
}

/*
 * Each domain worker reaches this after its selected writes. Close the
 * joining window before dropping either lock. A racing later sync request
 * then reserves another job or remains visible for the cleaner to retry.
 * Only the final marked job calls the filesystem. Later unmarked writes
 * cannot postpone an already selected boundary indefinitely.
 */
static void
uvm_pc_job_sync(struct uvm_pc_job *job)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)job->uj_uobj;
	struct uvm_pc_domain *domain = job->uj_domain;
	struct uvm_pc_job *other;
	unsigned int i;
	int pending = 0, error, later = 0;

	if (!vn_logical_mpsafe(job->uj_vp->v_op))
		KERNEL_ASSERT_LOCKED();
	KASSERT(domain != NULL && job->uj_class == UVM_PC_IO_LOGICAL);

	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	uvm_pc_sync_schedule(&uvn->u_obj);
	mtx_enter(&writeback_jobs_mtx);
	job->uj_syncclosed = 1;
	for (i = 0; i < domain->ud_njobs; i++) {
		other = &domain->ud_jobs[i];
		if (other != job && other->uj_state != UPC_JOB_FREE &&
		    other->uj_uobj == job->uj_uobj && other->uj_sync &&
		    !other->uj_syncclosed) {
			later = 1;
			break;
		}
	}
	if (!later)
		pending = job->uj_sync;
	job->uj_sync = 0;
	mtx_leave(&writeback_jobs_mtx);
	rw_exit(uvn->u_obj.vmobjlock);

	if (pending) {
		error = uvm_pc_logical_sync(job->uj_vp);
		if (job->uj_error == 0)
			job->uj_error = error;
		if (job->uj_npages == 0)
			job->uj_progress = error == 0;
	}
}

/* Stable sources may retry groups. Detached pages use their saved bytes. */
static int
uvm_pc_worker_io(struct vnode *vp, struct vm_page **pps, int *status,
    int npages, voff_t size, struct uvm_pc_image *image, enum uvm_pc_io_lock mode,
    int clustered, int *progress)
{
	struct vm_page *pg;
	vaddr_t kva;
	int i, n, j, error = 0;

	for (i = 0; i < npages; i++) {
		pg = pps[i];
		if (READ_ONCE(pg->pg_flags) & PG_WRITEIMAGE) {
			KASSERT(i < image->ui_npages);
			kva = image->ui_va + ptoa(i);
			goto write;
		}

		n = clustered ? uvm_pc_pageout_cluster(vp, &pps[i],
		    npages - i, size, image->ui_va, image->ui_pages,
		    image->ui_npages, &error, mode) : 0;
		if (n > 1 && error == 0) {
			for (j = 0; j < n; j++)
				status[i + j] = 0;
			i += n - 1;
			goto result;
		}

		/* An aggregate failure identifies no failed individual page. */
		if (n > 1)
			clustered = 0;
#if defined(__HAVE_PMAP_DIRECT)
		if (PMAP_PREFER_ALIGN() == 0 &&
		    pg->pg_filemap->um_kind != UVM_PC_BACKING_LOGICAL)
			kva = pmap_map_direct(pg);
		else
#endif
		{
			uvm_pc_image_copy(pg, image->ui_pages[0], image->ui_va);
			kva = image->ui_va;
		}

write:
		error = uvm_pc_pageout(vp, pg, (caddr_t)kva,
		    uvm_pc_pageout_bytes(pg, size),
		    (caddr_t)((pg->pg_flags & PG_WRITEIMAGE) ?
		    kva : image->ui_va), mode);
#if defined(__HAVE_PMAP_DIRECT)
		if (PMAP_PREFER_ALIGN() == 0 &&
		    !(pg->pg_flags & PG_WRITEIMAGE) &&
		    pg->pg_filemap->um_kind != UVM_PC_BACKING_LOGICAL)
			pmap_unmap_direct(kva);
#endif
		status[i] = error;

result:
		if (error != EAGAIN)
			*progress = 1;
		if (error != 0) {
			if (error != EAGAIN)
				vbioerror_set(vp, error);
			break;
		}
	}
	return error;
}

/*
 * Reservation already set PG_BUSY and incremented u_nio. All writable PTEs are
 * revoked before copying any page and clearing its modify bit. All eligible
 * pages are copied and released before the first request, even for fragmented
 * waves. Short reserves bounded the accepted input in enqueue. For supported
 * physical devices this can run without the kernel lock.
 */
static void
uvm_pc_job_freeze(struct uvm_pc_job *job)
{
	struct uvm_object *uobj = job->uj_uobj;
	struct uvm_pc_image image, *saved;
	struct vm_page *pg, *imagepg;
	vaddr_t imageva;
	int i, nimage, snapshot = job->uj_lane == UPC_WB_LANE &&
	    (job->uj_flags & (PGO_FREE | PGO_PDFREECLUST)) == 0;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < job->uj_npages; i++) {
		pg = job->uj_pages[i];
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		KASSERT(pg->wire_count == 0);
		pmap_page_protect(pg, PROT_NONE);
		uvm_pc_assert_charged(pg);
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
		pmap_clear_modify(pg);
		snapshot = snapshot && uvm_pc_image_eligible(job->uj_vp, pg);
	}

	if (snapshot) {
		if (job->uj_batch != NULL)
			nimage = job->uj_batch->ub_images[0].ui_npages;
		else {
			uvm_pc_job_image(job, &image);
			nimage = image.ui_npages;
			KASSERT(job->uj_npages <= nimage);
		}
		/* Keep all sources busy until every image has been copied. */
		rw_exit(uobj->vmobjlock);
		for (i = 0; i < job->uj_npages; i++) {
			if (job->uj_batch != NULL) {
				KASSERT(i / nimage < job->uj_batch->ub_capacity);
				saved = &job->uj_batch->ub_images[i / nimage];
				imagepg = saved->ui_pages[i % nimage];
				imageva = saved->ui_va + ptoa(i % nimage);
			} else {
				imagepg = image.ui_pages[i];
				imageva = image.ui_va + ptoa(i);
			}
			uvm_pc_image_copy(job->uj_pages[i], imagepg, imageva);
		}
		rw_enter(uobj->vmobjlock, RW_WRITE);
		for (i = 0; i < job->uj_npages; i++)
			uvm_pc_image_release(job->uj_pages[i]);
	}

	job->uj_frozen = 1;
	rw_exit(uobj->vmobjlock);
}

/* No new page lookup: a wave consumes only a prefix of the fixed input. */
static void
uvm_pc_job_wave(struct uvm_pc_job *job)
{
	struct upc_batch *batch = job->uj_batch;
	struct uvm_pc_image *image;
	struct vnode *vp = ((struct uvm_vnode *)job->uj_uobj)->u_vnode;
	int i, n, slot, capacity, off = job->uj_cursor;
	int snapshot = READ_ONCE(job->uj_pages[off]->pg_flags) & PG_WRITEIMAGE;

	if (batch == NULL)
		return;
	uvm_pc_io_batch_reset(batch->ub_io);
	capacity = MIN((unsigned int)(snapshot ? UPC_BATCH_REQUESTS :
	    batch->ub_capacity), job->uj_requests);
	for (i = 0; i < capacity && off < job->uj_npages; i++) {
		if (snapshot) {
			n = batch->ub_images[0].ui_npages;
			image = &batch->ub_images[off / n];
			slot = off % n;
		} else {
			image = &batch->ub_images[i];
			slot = 0;
		}
		n = uvm_pc_io_batch_prepare(batch->ub_io, vp,
		    &job->uj_pages[off], MIN(job->uj_npages - off, UPC_GROUP_PAGES),
		    job->uj_size, image->ui_va + ptoa(slot), &image->ui_pages[slot],
		    image->ui_npages - slot);
		if (n == 0)
			break;
		off += n;
		job->uj_wave++;
	}
}

/*
 * Collection finishes the whole batch. Successful requests stay complete.
 * Detached failures retain their exact statuses for completion. Stable
 * sources may retry failed ranges one page at a time.
 */
static void
uvm_pc_job_collect(struct uvm_pc_job *job, enum uvm_pc_io_lock mode)
{
	struct upc_batch *batch = job->uj_batch;
	struct vnode *vp = ((struct uvm_vnode *)job->uj_uobj)->u_vnode;
	int errors[UPC_BATCH_REQUESTS], attempted[UPC_BATCH_REQUESTS];
	int pages[UPC_BATCH_REQUESTS];
	int i, j, n, off, error;

	n = uvm_pc_io_batch_collect(batch->ub_io, errors, attempted, pages, mode);
	KASSERT(n == job->uj_wave);

	for (i = 0; i < n; i++) {
		off = job->uj_cursor;
		job->uj_cursor += pages[i];
		KASSERT(job->uj_cursor <= job->uj_npages);
		if (attempted[i] && errors[i] == 0) {
			for (j = 0; j < pages[i]; j++)
				job->uj_status[off + j] = 0;
			job->uj_progress = 1;
			continue;
		}

		/* This job keeps IMAGE until completion, even after an error. */
		if (READ_ONCE(job->uj_pages[off]->pg_flags) & PG_WRITEIMAGE) {
			for (j = 0; j < pages[i]; j++) {
				KASSERT(job->uj_pages[off + j]->pg_flags & PG_WRITEIMAGE);
				job->uj_status[off + j] = errors[i];
			}
			if (errors[i] != EAGAIN)
				job->uj_progress = 1;
			if (job->uj_error == 0)
				job->uj_error = errors[i];
			continue;
		}
		if (job->uj_error != 0) {
			continue;
		}

		if (job->uj_eligible && !attempted[i])
			error = EAGAIN;
		else {
			error = uvm_pc_worker_io(vp, &job->uj_pages[off],
			    &job->uj_status[off], pages[i], job->uj_size,
			    &batch->ub_images[i], mode,
			    !attempted[i], &job->uj_progress);
		}
		if (error != 0)
			job->uj_error = error;
	}
	job->uj_wave = 0;
}

enum upc_execution { UPC_EXEC_DONE, UPC_EXEC_PENDING, UPC_EXEC_BACKGROUND };

/*
 * A worker parks a pending batch so its executor can submit the next job.
 * DRAIN may wait for the device. A BUSY-page join may only collect a
 * completed wave and returns any unfinished suffix to the worker.
 */
/* Domain jobs never borrow a global fixed executor image. */
static void
uvm_pc_job_image(struct uvm_pc_job *job, struct uvm_pc_image *image)
{
	int off, n;

	if (job->uj_batch != NULL &&
	    (READ_ONCE(job->uj_pages[job->uj_cursor]->pg_flags) & PG_WRITEIMAGE)) {
		n = job->uj_batch->ub_images[0].ui_npages;
		off = job->uj_cursor % n;
		*image = job->uj_batch->ub_images[job->uj_cursor / n];
		image->ui_va += ptoa(off);
		image->ui_npages -= off;
		memmove(image->ui_pages, &image->ui_pages[off],
		    image->ui_npages * sizeof(image->ui_pages[0]));
	} else if (job->uj_domain != NULL)
		uvm_pc_domain_image(job, image);
	else {
		image->ui_va = upc_imageva[job->uj_worker];
		image->ui_npages = upc_imagenpages[job->uj_worker];
		memcpy(image->ui_pages, upc_imagepg[job->uj_worker],
		    sizeof(image->ui_pages));
	}
	image->ui_page = image->ui_pages[0];
}

/*
 * Teardown cancels only requests that have not been submitted. Collect every
 * submitted request and release its provider reference first. EAGAIN leaves
 * the page dirty for teardown. Quiescing alone does not report a write
 * failure. Report the final write or discard result after waiting for u_nio.
 */
static int
uvm_pc_job_cancel(struct uvm_pc_job *job)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)job->uj_uobj;
	int cancel;

	if (job->uj_error != 0 || job->uj_npages == 0)
		return 0;
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	cancel = (uvn->u_flags & (UVM_VNODE_DYING | UVM_VNODE_RELKILL)) != 0;
	rw_exit(uvn->u_obj.vmobjlock);
	if (cancel)
		job->uj_error = EAGAIN;
	return cancel;
}

static enum upc_execution
uvm_pc_job_run(struct uvm_pc_job *job, enum uvm_pc_io_lock mode,
    int foreground, int wait)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)job->uj_uobj;

	struct uvm_pc_io_batch *io = job->uj_batch != NULL ?
	    job->uj_batch->ub_io : NULL;

	struct uvm_pc_image image;
	int background, n;

	/*
	 * DRAIN promoted the submitted requests before this thread claimed the
	 * job.
	 */
	if (foreground && wait == UVM_PC_REAP_DRAIN) {
		WRITE_ONCE(*(u_int *)&job->uj_urgent, 1);
	}
	for (;;) {
		if (job->uj_wave != 0) {
			if (!uvm_pc_io_batch_ready(io)) {
				if (wait == UVM_PC_REAP_POLL ||
				    (foreground && wait == UVM_PC_REAP_SETTLE))
					return UPC_EXEC_PENDING;
				(void)uvm_pc_io_batch_wait(io, INFSLP);
			}
			if (foreground && uvm_pc_io_batch_failed(io))
				return UPC_EXEC_BACKGROUND;
			(void)uvm_pc_job_cancel(job);
			uvm_pc_job_collect(job, mode);
		}
		if (job->uj_error != 0 || job->uj_cursor == job->uj_npages ||
		    uvm_pc_job_cancel(job))
			return UPC_EXEC_DONE;
		if (foreground && wait == UVM_PC_REAP_SETTLE)
			return UPC_EXEC_BACKGROUND;
		if (!job->uj_frozen)
			uvm_pc_job_freeze(job);
		uvm_pc_job_wave(job);
		if (job->uj_wave != 0) {
			background = job->uj_lane == UPC_WB_LANE &&
			    !foreground && !READ_ONCE(job->uj_urgent) &&
			    !(job->uj_flags & (PGO_SYNCIO | PGO_FREE |
			    PGO_PDFREECLUST | PGO_SYNCFILE));
			job->uj_eligible = uvm_pc_io_batch_submit(io, mode,
			    foreground, background);
			/*
			 * A changed device is retried outside the writing
			 * thread.
			 */
			if (!job->uj_eligible && foreground)
				return UPC_EXEC_BACKGROUND;
			continue;
		}
		if (foreground)
			return UPC_EXEC_BACKGROUND;
		uvm_pc_job_image(job, &image);
		n = job->uj_batch != NULL ? 1 :
		    MIN(job->uj_npages - job->uj_cursor, UPC_GROUP_PAGES);

		job->uj_error = uvm_pc_worker_io(uvn->u_vnode,
		    &job->uj_pages[job->uj_cursor],
		    &job->uj_status[job->uj_cursor],
		    n, job->uj_size, &image, mode, 1,
		    &job->uj_progress);
		job->uj_cursor += n;
	}
}

/*
 * The running thread clears its claim before making the parked job available.
 */
static void
uvm_pc_job_worker_release(struct uvm_pc_job *job)
{

	WRITE_ONCE(curproc->p_pageio_worker, 0);
	if (job->uj_domain != NULL) {
		mtx_enter(&writeback_jobs_mtx);
		KASSERT(job->uj_proc == curproc);
		job->uj_proc = NULL;
		mtx_leave(&writeback_jobs_mtx);
		return;
	}
	KASSERT((struct proc *)READ_ONCE(upc_workers[job->uj_worker]) == curproc);
	WRITE_ONCE(upc_workers[job->uj_worker], 0);
}

/*
 * Dropping the last lock ends access to this vnode, object, pages and maps.
 */
static void
uvm_pc_job_finish(struct uvm_pc_job *job, int foreground)
{
	struct uvm_object *uobj = job->uj_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_image *private_image;
	struct uvm_pc_flush *flush;
	uint64_t completed = 0;
	int free_before, retry, i;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	free_before = READ_ONCE(uvmexp.free);
	uvm_vnp_writeback_done(uobj, job->uj_wbserial,
	    job->uj_error != 0 ? job->uj_error :
	    !job->uj_progress ? EAGAIN : 0);
	KASSERT(uvn->u_wb_pages >= job->uj_charged);
	uvn->u_wb_pages -= job->uj_charged;
	if (job->uj_lane == UPC_WB_LANE) {
		mtx_enter(&writeback_jobs_mtx);
		KASSERT(uvn->u_vnode->v_wbjobs != 0);
		KASSERT(uvn->u_wb_devvp->v_wbjobs != 0);
		uvn->u_vnode->v_wbjobs--;
		uvn->u_wb_devvp->v_wbjobs--;
		mtx_leave(&writeback_jobs_mtx);
	}

	/* Credit the fixed successful images before completion can free pages. */
	for (i = 0; i < job->uj_npages; i++) {
		if (job->uj_status[i] != 0)
			continue;
		KASSERT(job->uj_pages[i] != NULL &&
		    uvm_pc_pageout_bytes(job->uj_pages[i], job->uj_size) != 0);
		completed += uvm_pc_pageout_bytes(job->uj_pages[i],
		    job->uj_size);
	}
	uvm_pc_dirty_completed(uobj, completed);
	uvm_pc_complete(uobj, job->uj_pages, job->uj_status,
	    job->uj_npages, job->uj_flags, job->uj_flush);

	/*
	 * Finish page transfers before removing this job from the object list.
	 * No later occupant of the permanent slot may retain the stack context.
	 */
	LIST_REMOVE(job, uj_object);
	flush = job->uj_flush;
	if (flush != NULL) {
		KASSERT(uvn->u_flush == flush && flush->uf_jobs != 0);
		if (flush->uf_error == 0 && job->uj_error != EAGAIN)
			flush->uf_error = job->uj_error;
		job->uj_flush = NULL;
		if (--flush->uf_jobs == 0)
			wakeup(flush);
	}

	atomic_sub_int(&uvmexp.paging, job->uj_npages);
	if (!(job->uj_flags & PGO_PDFREECLUST) || job->uj_class != UVM_PC_IO_PHYSICAL)
		atomic_sub_int(&upc_nofree, job->uj_npages);
	private_image = uvm_pc_reserve_reclaim(uvn);
	rw_exit(uobj->vmobjlock);

	uvm_pc_reserve_free(private_image);
	uvm_lock_fpageq();
	wakeup(free_before <= uvmexp.reserve_kernel ? &uvm.pagedaemon :
	    &uvmexp.free);
	uvm_unlock_fpageq();
	if (!foreground)
		uvm_pc_job_worker_release(job);
	retry = uvm_pc_job_put(job);
	if (retry)
		uvm_pc_cleaner_request();
}

static void
uvm_pc_job_queue(struct uvm_pc_job *job)
{

	KASSERT(job->uj_state == UPC_JOB_CLAIMED);

	if (!task_add(job->uj_domain != NULL ? job->uj_domain->ud_taskq :
	    upc_taskqs[job->uj_lane], &job->uj_task))
		panic("upc: job already queued");
}

/* jobs_lock serializes the earliest scan. Later notices never postpone it. */
static void
uvm_pc_settle_arm(uint64_t deadline, uint64_t now)
{

	if (!upc_settle_armed || deadline < upc_settle_deadline) {
		upc_settle_armed = 1;
		upc_settle_deadline = deadline;
		timeout_add_nsec(&upc_settle_timeout,
		    deadline > now ? deadline - now : 0);
	}
}

/*
 * The final callback has set the completion state and dropped ib_mtx. The
 * permanent job slot may already have been reused, so only a currently parked,
 * ready job can be claimed. writeback_jobs_mtx precedes ib_mtx as in the foreground
 * path. The callback claims the job before queuing the task. Collection and
 * page release run in the worker. Waking it here lets a writer waiting on a
 * busy page proceed without waiting for a timer.
 */
#ifdef __HAVE_PMAP_MPSAFE_IO_COPY
static void
uvm_pc_job_notify(void *arg)
{
	struct uvm_pc_job *job = arg;
	int queue = 0;

	mtx_enter(&writeback_jobs_mtx);
	if (job->uj_state == UPC_JOB_FOREGROUND && !job->uj_completed &&
	    uvm_pc_io_batch_ready(job->uj_batch->ub_io)) {
		job->uj_completed = 1;
		job->uj_state = UPC_JOB_CLAIMED;

		queue = 1;
	}
	mtx_leave(&writeback_jobs_mtx);
	if (queue)
		uvm_pc_job_queue(job);
	/* The task may have finished and reused this record already. */
}
#endif

/*
 * The slot can be reused after the submitting thread finishes its inline
 * completion and statistics update.
 */
static void
uvm_pc_job_defer(struct uvm_pc_job *job)
{
	uint64_t now;
	int queue;

	mtx_enter(&writeback_jobs_mtx);
	KASSERT(job->uj_state == UPC_JOB_CLAIMED);
	/* Completion may have raced the caller's last poll before this park. */
	queue = job->uj_completed =
	    uvm_pc_io_batch_ready(job->uj_batch->ub_io);
	if (queue) {
		/*
		 * The execution claim prevents reuse until the task has been
		 * queued.
		 */
	} else {
		now = getnsecuptime();
		job->uj_deadline = now + MSEC_TO_NSEC(UPC_SETTLE_MSEC);
		job->uj_state = UPC_JOB_FOREGROUND;
		uvm_pc_settle_arm(job->uj_deadline, now);
	}
	mtx_leave(&writeback_jobs_mtx);
	if (queue)
		uvm_pc_job_queue(job);
	/*
	 * The current thread cannot use the job after exposing it to the writer
	 * or task queue.
	 */
}

/*
 * A writer may stop, close, or fault on its own BUSY target pages. The
 * global deadline never relies on a next pass or active-writer flag. Claims
 * precede queuing the task, so no foreground reaper can reuse a queued
 * descriptor. This callback touches static jobs only. All VM work remains in
 * a thread.
 */
static void
uvm_pc_settle_tick(void *arg)
{
	SLIST_HEAD(, uvm_pc_job) ready = SLIST_HEAD_INITIALIZER(ready);
	struct uvm_pc_job *job;
	uint64_t now, next = 0;
	unsigned int i;

	mtx_enter(&writeback_jobs_mtx);
	now = getnsecuptime();
	for (i = 0; i < upc_nwritebehind; i++) {
		job = &upc_writebehind[i];
		if (job->uj_state != UPC_JOB_FOREGROUND)
			continue;
		/*
		 * The executor is available to other jobs while I/O is in
		 * progress.
		 */
		if (job->uj_deadline <= now &&
		    !uvm_pc_io_batch_ready(job->uj_batch->ub_io))
			job->uj_deadline = now + MSEC_TO_NSEC(UPC_SETTLE_MSEC);
		if (job->uj_deadline > now) {
			if (next == 0 || job->uj_deadline < next)
				next = job->uj_deadline;
			continue;
		}
		job->uj_state = UPC_JOB_CLAIMED;

		SLIST_INSERT_HEAD(&ready, job, uj_link);
	}
	upc_settle_armed = 0;
	if (next != 0)
		uvm_pc_settle_arm(next, now);
	mtx_leave(&writeback_jobs_mtx);
	while ((job = SLIST_FIRST(&ready)) != NULL) {
		SLIST_REMOVE_HEAD(&ready, uj_link);
		uvm_pc_job_queue(job);
	}
}

static int
uvm_pc_job_foreground(struct uvm_pc_job *job, int wait,
    int mpsafe)
{
	enum upc_execution result;
	enum uvm_pc_io_lock mode = UVM_PC_IO_LOCKED;
	int held = 0;

	if (pmap_mpsafe_io_copy()) {
		if (mpsafe)
			mode = UVM_PC_IO_MPSAFE;
	} else
		held = vfs_kernel_enter();
	result = uvm_pc_job_run(job, mode, 1, wait);

	if (result == UPC_EXEC_DONE) {
		uvm_pc_job_finish(job, 1);
		if (held)
			KERNEL_UNLOCK();
		return 1;
	}
	if (result == UPC_EXEC_BACKGROUND)
		uvm_pc_job_queue(job);
	else
		uvm_pc_job_defer(job);
	if (held)
		KERNEL_UNLOCK();
	return 0;
}

/*
 * This physical writeback pool serves every eligible background job. Reclaim
 * and fallback can still submit normal I/O. writeback_jobs_mtx keeps even a queued
 * or running CLAIMED job in its slot. ib_mtx protects its submitted requests.
 * The atomic urgent bit covers requests still being prepared and subsequent
 * submissions. Matching uses only the saved vnode address because the VM object
 * may already be detached. A job may finish before the device wakeup runs.
 *
 * With the object locked, a sync request prevents another job starting for the
 * busy page. If a queue needs a wakeup, the caller must drop the object lock
 * first and look the page up again afterward. It must not sleep on the previous
 * pointer. The stack holds at most eight queue wakeup records, one batch.
 */
static int
uvm_pc_job_promote_common(struct uvm_object *uobj, struct vnode *vp,
    int object_locked)
{
	struct bufq_kick kicks[UVM_PC_IO_BATCH_REQUESTS];
	struct uvm_pc_job *job;
	u_int i, j, n;

	for (i = 0; i < READ_ONCE(upc_nwritebehind); i++) {
		n = 0;
		mtx_enter(&writeback_jobs_mtx);
		job = &upc_writebehind[i];
		if (job->uj_state != UPC_JOB_FREE &&
		    ((uobj != NULL && job->uj_uobj == uobj) ||
		    (vp != NULL && job->uj_vp == vp))) {
			WRITE_ONCE(*(u_int *)&job->uj_urgent, 1);
			if (job->uj_batch != NULL)
				n = uvm_pc_io_batch_promote(
				    job->uj_batch->ub_io, kicks);
		}
		mtx_leave(&writeback_jobs_mtx);
		if (n == 0)
			continue;
		if (object_locked)
			rw_exit(uobj->vmobjlock);
		for (j = 0; j < n; j++)
			bufq_kick_run(&kicks[j]);
		if (object_locked) {
			rw_enter(uobj->vmobjlock, RW_WRITE);
			return (1);
		}
	}
	return (0);
}

/* Caller retains the object, with no object/pageq lock or local BUSY work. */
void
uvm_pc_job_promote(struct uvm_object *uobj)
{
	KASSERT(!rw_write_held(uobj->vmobjlock));
	(void)uvm_pc_job_promote_common(uobj, NULL, 0);
}

/* Waiting for vnode output requires no reference to v_uvm. */
void
uvm_pc_job_promote_vnode(struct vnode *vp)
{
	(void)uvm_pc_job_promote_common(NULL, vp, 0);
}

/*
 * A return of one means the queue wakeup dropped and reacquired the object
 * lock. The page must be looked up again.
 */
int
uvm_pc_job_promote_locked(struct uvm_object *uobj)
{
	KASSERT(rw_write_held(uobj->vmobjlock));
	return (uvm_pc_job_promote_common(uobj, NULL, 1));
}

/* Prepare and finish use the same object lock as this membership change. */
void
uvm_pc_job_capture(struct uvm_object *uobj, struct uvm_pc_flush *flush)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_job *job;
	int i;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(uvn->u_flush == flush && flush->uf_jobs == 0);
	LIST_FOREACH(job, &uvn->u_wb_jobs, uj_object) {
		KASSERT(job->uj_flush == NULL && job->uj_uobj == uobj);
		if (uvn->u_io_class != UVM_PC_IO_LOGICAL) {
			for (i = 0; i < job->uj_npages; i++) {
				if (job->uj_pages[i]->offset >= flush->uf_start &&
				    job->uj_pages[i]->offset < flush->uf_stop)
					break;
			}
			if (i == job->uj_npages)
				continue;
		}
		job->uj_flush = flush;
		flush->uf_jobs++;
	}
}

/*
 * Only captured jobs decrement this count. Neither later read I/O
 * nor a completed job slot reused for another vnode can satisfy the wait.
 * Help parked physical jobs using object-lock/jobs-lock order. The state
 * transition keeps the selected slot valid after those locks are dropped.
 */
void
uvm_pc_job_wait(struct uvm_object *uobj, struct uvm_pc_flush *flush,
    int mpsafe)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_job *job;

	KASSERT(!rw_write_held(uobj->vmobjlock));
	uvm_pc_job_promote(uobj);
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flush == flush);
	while (flush->uf_jobs != 0) {
		mtx_enter(&writeback_jobs_mtx);
		LIST_FOREACH(job, &uvn->u_wb_jobs, uj_object) {
			if (job->uj_flush == flush &&
			    job->uj_state == UPC_JOB_FOREGROUND) {
				job->uj_state = UPC_JOB_CLAIMED;
				break;
			}
		}
		mtx_leave(&writeback_jobs_mtx);
		if (job != NULL) {
			rw_exit(uobj->vmobjlock);
			(void)uvm_pc_job_foreground(job, UVM_PC_REAP_DRAIN,
			    mpsafe);
			rw_enter(uobj->vmobjlock, RW_WRITE);
		} else
			rwsleep_nsec(flush, uobj->vmobjlock, PVM, "upcfsync",
			    INFSLP);
	}
	rw_exit(uobj->vmobjlock);
}

/* Only an explicit drain may claim pending work. */
int
uvm_pc_job_reap(struct uvm_object *uobj, int mode, int mpsafe)
{
	struct uvm_pc_job *job, *oldest, *ready;
	struct uvm_pc_domain *domain;
	unsigned int i;
	int finished = 0;

	KASSERT(!rw_write_held(uobj->vmobjlock));
	KASSERT(mode == UVM_PC_REAP_DRAIN || mode == UVM_PC_REAP_SETTLE);

	if (mode == UVM_PC_REAP_DRAIN) {
		domain = uvm_pc_domain_lookup(uobj);
		if (domain != NULL) {
			uvm_pc_domain_drain(uobj, domain);
			return 0;
		}
		uvm_pc_job_promote(uobj);
	}

	for (;;) {
		oldest = ready = NULL;
		mtx_enter(&writeback_jobs_mtx);
		for (i = 0; i < upc_nwritebehind; i++) {
			job = &upc_writebehind[i];
			if (job->uj_state != UPC_JOB_FOREGROUND ||
			    job->uj_uobj != uobj)
				continue;
			if (uvm_pc_io_batch_ready(job->uj_batch->ub_io))
				ready = job;
			if (oldest == NULL ||
			    job->uj_deadline < oldest->uj_deadline)
				oldest = job;
		}
		job = ready != NULL ? ready :
		    mode == UVM_PC_REAP_DRAIN ? oldest : NULL;
		if (job != NULL)
			job->uj_state = UPC_JOB_CLAIMED;
		mtx_leave(&writeback_jobs_mtx);
		if (job == NULL)
			break;
		finished += uvm_pc_job_foreground(job, mode, mpsafe);
	}
	return finished;
}

static void
uvm_pc_worker(void *arg)
{
	struct uvm_pc_job *job = arg;
	enum uvm_pc_io_lock mode = UVM_PC_IO_LOCKED;
	enum upc_execution result;
	int i;

	KASSERT(job->uj_state == UPC_JOB_CLAIMED);
	KASSERT(READ_ONCE(curproc->p_pageio_worker) == 0);

	WRITE_ONCE(curproc->p_pageio_worker, UPC_WORKER_ACTIVE |
	    (job->uj_lane % UPC_LANES == UPC_RECLAIM ? UPC_WORKER_RECLAIM : 0));
	mtx_enter(&writeback_jobs_mtx);
	if (job->uj_domain != NULL) {
		KASSERT(job->uj_proc == NULL);
		job->uj_proc = curproc;
	} else {
		if (job->uj_class == UVM_PC_IO_PHYSICAL &&
		    job->uj_lane % UPC_LANES == UPC_WRITEBEHIND) {
			for (i = UPC_PHYSICAL_WORKERS;
			    i < UPC_PHYSICAL_WORKERS + upc_physical_workers; i++)
				if (READ_ONCE(upc_workers[i]) == 0)
					break;
			KASSERT(i < UPC_PHYSICAL_WORKERS + upc_physical_workers);
			job->uj_worker = i;
		}
		KASSERT(READ_ONCE(upc_workers[job->uj_worker]) == 0);
		WRITE_ONCE(upc_workers[job->uj_worker], (unsigned long)curproc);
	}
	mtx_leave(&writeback_jobs_mtx);

	if (pmap_mpsafe_io_copy() &&
	    (job->uj_class == UVM_PC_IO_PHYSICAL ||
	    (job->uj_domain != NULL && vn_logical_mpsafe(job->uj_vp->v_op))))
		mode = UVM_PC_IO_MPSAFE;
	if (mode == UVM_PC_IO_LOCKED) {
		KERNEL_LOCK();
	} else
		KERNEL_ASSERT_UNLOCKED();

	result = uvm_pc_job_run(job, mode, 0,
	    job->uj_batch != NULL ? UVM_PC_REAP_POLL : UVM_PC_REAP_DRAIN);
	if (result == UPC_EXEC_DONE && job->uj_domain != NULL)
		uvm_pc_job_sync(job);
	if (mode == UVM_PC_IO_LOCKED)
		KERNEL_UNLOCK();

	if (result == UPC_EXEC_PENDING) {
		KASSERT(job->uj_batch != NULL &&
		    job->uj_class == UVM_PC_IO_PHYSICAL &&
		    job->uj_lane % UPC_LANES == UPC_WRITEBEHIND);
		/*
		 * A parked job retains its private buffers, busy pages and
		 * u_nio without using the worker's stack or buffer. Clearing
		 * the executing thread precedes marking it parked because the
		 * last callback can immediately schedule this task again.
		 */
		uvm_pc_job_worker_release(job);
		uvm_pc_job_defer(job);
		return;	/* another thread may have claimed this job */
	}

	KASSERT(result == UPC_EXEC_DONE);
	uvm_pc_job_finish(job, 0);
}
