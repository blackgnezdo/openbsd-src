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
 * Busy file pages keep their saved disk extents stable during writeback. This
 * path needs no vnode lock, BMAP, page lookup or metadata allocation. A device
 * strategy routine may sleep, so page daemon requests run in worker threads.
 */
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/ucred.h>
#include <sys/vnode.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/pool.h>
#include <sys/percpu.h>
#include <sys/limits.h>
#include <sys/specdev.h>
#include <sys/mount.h>
#include <machine/atomic.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>

#include "vnd.h"
#if NVND > 0
void vndstrategy(struct buf *);
unsigned int vnd_backing_class(dev_t);
#endif

/*
 * The waiter provides the buffer and completion mutex. Under
 * pi_mtx the callback sets pi_error and pi_done after its final buffer access.
 * The waiter then drops the outstanding output count under the PAGEIO
 * accounting lock.
 */
/*
 * Locks used to protect struct members:
 *
 * [m] pi_mtx.
 */
struct upc_pageio {
	struct buf pi_buf;	/* [] first for the callback's upc_pageio cast */
	struct mutex pi_mtx;	/* [] */

	int pi_error;		/* [m] */
	int pi_done;		/* [m] */
};

/*
 * Identity is captured by the existing GETATTR at object activation. Error
 * reporting neither enters a filesystem nor runs in an interrupt callback.
 * Retry/representation refusals are not failed writeback requests.
 */
void
uvm_pc_writeback_error(struct vnode *vp, voff_t off, int error)
{
	static const struct timeval interval = { 5, 0 };
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct vnode *devvp = uvn->u_wb_devvp;
	const char *source;

	if (error == 0 || error == EAGAIN || error == EOPNOTSUPP)
		return;
	counters_inc(uvmexp_counters, file_wberrors);
	if (!ratecheck(&uvn->u_wb_lasterror, &interval))
		return;
	source = vp->v_mount != NULL ?
	    vp->v_mount->mnt_stat.f_mntfromname : "unknown";
	printf("upc: %s dev %d,%d inode %llu offset %llu: "
	    "writeback error %d\n", source,
	    devvp != NULL ? major(devvp->v_rdev) : -1,
	    devvp != NULL ? minor(devvp->v_rdev) : -1,
	    (unsigned long long)uvn->u_fileid,
	    (unsigned long long)off, error);
}

static struct pool upc_request_pool;

static struct pool upc_map_pool;
static struct mutex upc_map_wait_mtx;
static volatile unsigned int upc_map_waiters;
#if defined(MPSTORAGE) && defined(__HAVE_PMAP_MPSAFE_IO_COPY)
#define UPC_FLUSH_BATCHES 32
static void uvm_pc_flush_batches_init(void);
#endif

void
uvm_pc_map_init(void)
{

	mtx_init(&upc_map_wait_mtx, IPL_VM);
	pool_init(&upc_request_pool, sizeof(struct upc_pageio), 0, IPL_BIO,
	    0, "upcreq", NULL);
	/* The single-page pool backend does not consume the malloc arena. */
	pool_init(&upc_map_pool, sizeof(struct uvm_pc_map), 0, IPL_VM,
	    0, "upcmap", NULL);
#ifdef UPC_FLUSH_BATCHES
	uvm_pc_flush_batches_init();
#endif
}

struct uvm_pc_map *
uvm_pc_map_alloc(void)
{
	struct uvm_pc_map *map;

	map = pool_get(&upc_map_pool, PR_NOWAIT | PR_ZERO);
	if (map != NULL)
		map->um_kind = UVM_PC_BACKING_PHYSICAL;
	return map;
}

void
uvm_pc_map_free(struct uvm_pc_map *map)
{
	struct vnode_pageprep token;

	if (map == NULL)
		return;
	KASSERT(map->um_page == NULL && map->um_queue == NULL);
	if (map->um_kind == UVM_PC_BACKING_LOGICAL) {
		token.vpp_ops = map->um_logical_ops;
		token.vpp_cookie = map->um_cookie;
		map->um_logical_ops = NULL;
		map->um_cookie = NULL;
		vn_pageprep_release(&token);
		if (map->um_cred != NULL) {
			crfree(map->um_cred);
			map->um_cred = NULL;
		}
	}
	pool_put(&upc_map_pool, map);

	/*
	 * Returning pages and maps normally needs no notification mutex.
	 */
	if (READ_ONCE(*(const u_int *)&upc_map_waiters) == 0)
		return;
	mtx_enter(&upc_map_wait_mtx);
	if (upc_map_waiters != 0)
		wakeup(&upc_map_waiters);
	mtx_leave(&upc_map_wait_mtx);
}

/*
 * A missing map descriptor does not require reclaiming physical pages. A caller
 * holding the vnode or a second busy window can pause only once before its
 * final allocation attempt. The write(2) path can instead release the locks and
 * pages and retry with the same input and the sleep policy chosen by its
 * caller. msleep registers before releasing the mutex. A release just before
 * registration can miss the waiter, but the timeout permits retry in that case.
 * An early wakeup simply retries allocation.
 */
static int
uvm_pc_map_wait_common(int sleepflags)
{
	int error;

	KASSERT((sleepflags & ~PCATCH) == 0);

	mtx_enter(&upc_map_wait_mtx);
	atomic_inc_int(&upc_map_waiters);
	error = msleep_nsec(&upc_map_waiters, &upc_map_wait_mtx,
	    PVM | sleepflags, "upc_map", MSEC_TO_NSEC(10));
	atomic_dec_int(&upc_map_waiters);
	mtx_leave(&upc_map_wait_mtx);
	return error == EWOULDBLOCK ? 0 : error;
}

void
uvm_pc_map_wait(void)
{

	(void)uvm_pc_map_wait_common(0);
}

/* The staged writer has dropped the locks needed to release maps. */
int
uvm_pc_map_wait_write(int sleepflags)
{

	uvm_pc_cleaner_request();
	return uvm_pc_map_wait_common(sleepflags);
}

/*
 * Each page gets a spare map descriptor before any page is marked busy.
 * UVM_PC_MIN_RUN bounds the number of extents so the descriptor also fits a
 * relocated block. PAGEMAP exchanges the installed map with the spare. The
 * filesystem can take an old map out while retaining the page busy, leaving
 * room to install its replacement without allocating after relocation.
 */
int
uvm_pc_map_reserve(struct uvm_pc_window *win)
{
	int i;

	KASSERT(win->uw_npages > 0 &&
	    win->uw_npages <= nitems(win->uw_maps));

	for (i = 0; i < win->uw_npages; i++) {
		KASSERT(win->uw_pages[i] == NULL && win->uw_maps[i] == NULL);
		win->uw_maps[i] = uvm_pc_map_alloc();
		if (win->uw_maps[i] == NULL) {
			uvm_pc_map_release(win);
			return EAGAIN;
		}
	}
	return 0;
}

void
uvm_pc_map_release(struct uvm_pc_window *win)
{
	int i;

	for (i = 0; i < win->uw_npages; i++) {
		uvm_pc_map_free(win->uw_maps[i]);
		win->uw_maps[i] = NULL;
	}
}

struct uvm_pc_map *
uvm_pc_map_swap(struct vm_page *pg, struct uvm_pc_map *map)
{
	struct uvm_pc_map *old;
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;
	struct uvm_pc_dirtyq *queue = &uvn->u_dirtyq;

	KASSERT(pg->uobject != NULL);
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(pg->pg_flags & PG_BUSY);
	KASSERT((pg->pg_flags & PG_WRITEIMAGE) == 0);

	old = pg->pg_filemap;
	KASSERT(map == NULL || map != old);

	/*
	 * Revoke writable mappings before releasing the logical preparation
	 * cookie.
	 */
	if (old != NULL && old->um_kind == UVM_PC_BACKING_LOGICAL) {
		KASSERT(pg->wire_count == 0);
		pmap_page_protect(pg, PROT_NONE);
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
	}

	/*
	 * A charged relocation may withdraw its map without ending its epoch.
	 */
	if (map != NULL) {
		/* A logical epoch never acquires a physical provider later. */
		KASSERT(uvn->u_io_class != UVM_PC_IO_LOGICAL ||
		    map->um_kind == UVM_PC_BACKING_LOGICAL);
		KASSERT((map->um_kind == UVM_PC_BACKING_LOGICAL) ==
		    (map->um_class == UVM_PC_IO_LOGICAL));
		KASSERT(map->um_kind == UVM_PC_BACKING_PHYSICAL ||
		    map->um_kind == UVM_PC_BACKING_LOGICAL);
		if (map->um_kind == UVM_PC_BACKING_LOGICAL) {
			KASSERT(map->um_devvp == NULL && map->um_nsegs == 0);
			KASSERT(map->um_cookie != NULL && map->um_logical_ops != NULL);
			KASSERT(map->um_cred != NULL);
			KASSERT((voff_t)map->um_offset == pg->offset);
		} else
			KASSERT(map->um_devvp != NULL);
		if (uvn->u_wb_devvp == NULL) {
			uvn->u_wb_devvp = map->um_devvp;
			uvn->u_io_class = map->um_class;
		}
		KASSERT(uvn->u_wb_devvp == map->um_devvp);
		KASSERT(uvn->u_io_class == map->um_class);
	}

	/* Relocation may temporarily withdraw a charged page's extent map. */
	if (old != NULL && old->um_page != NULL) {
		KASSERT(old->um_page == pg && (pg->pg_flags & PG_DIRTYCHARGED));
		queue = old->um_queue;
		KASSERT(queue != NULL);
		/* Vnode-exclusive relocation cannot overlap a flush. */
		KASSERT(map != NULL || queue == &uvn->u_dirtyq);
		uvm_pc_dirty_queue(pg, NULL);
	}

	pg->pg_filemap = map;
	if (map != NULL && (pg->pg_flags & PG_DIRTYCHARGED)) {
		KASSERT(map->um_page == NULL);
		uvm_pc_dirty_queue(pg, queue);
	}

	return old;
}

void
uvm_pc_map_replace(struct vm_page *pg, struct uvm_pc_map *map)
{
	uvm_pc_map_free(uvm_pc_map_swap(pg, map));
}

void
uvm_pc_map_fail(struct vnode *vp, struct vm_page *pg, int error)
{

	KASSERT(pg->wire_count == 0);

	pmap_page_protect(pg, PROT_NONE);
	uvm_pc_map_replace(pg, NULL);
	atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
	atomic_setbits_int(&pg->pg_flags, PG_RELEASED);
	vbioerror_set(vp, error);
	uvm_pc_writeback_error(vp, pg->offset, error);
}

unsigned int
uvm_pc_provider_class(struct vnode *devvp)
{
#if NVND > 0
	struct bdevsw *bsw;
#endif

	KERNEL_ASSERT_LOCKED();
	if (devvp == NULL)
		return UVM_PC_IO_CLASSES;
	if (devvp->v_tag == VT_MFS && devvp->v_type == VBLK)
		return UVM_PC_IO_MFS;
	if (devvp->v_type != VBLK || devvp->v_specinfo == NULL ||
	    (u_int)major(devvp->v_rdev) >= nblkdev)
		return UVM_PC_IO_CLASSES;
#if NVND > 0
	bsw = bdevsw_lookup(devvp->v_rdev);
	if (bsw != NULL && bsw->d_strategy == vndstrategy)
		return vnd_backing_class(devvp->v_rdev);
#endif
	return UVM_PC_IO_PHYSICAL;
}

/*
 * A device classified PHYSICAL may still issue I/O through userspace or another
 * filesystem. A wait is safe only after checking the actual device
 * dependencies.
 */
int
uvm_pc_throttle_eligible(struct vnode *devvp)
{
	KERNEL_ASSERT_LOCKED();
	if (uvm_pc_provider_class(devvp) != UVM_PC_IO_PHYSICAL)
		return 0;
	return bio_throttle_eligible(devvp);
}

static void
uvm_pc_extent_done(struct buf *bp)
{
	struct upc_pageio *io = (struct upc_pageio *)bp;
	int error;

	splassert(IPL_BIO);
	error = bio_pageio_result(bp);

	/*
	 * The waiting thread retains the buffer, pages, extent maps and vnode
	 * references.
	 */
	mtx_enter(&io->pi_mtx);
	io->pi_error = error;
	io->pi_done = 1;
	wakeup(&io->pi_done);
	mtx_leave(&io->pi_mtx);
	/*
	 * The waiter may now return: no more buffer or completion-record
	 * access.
	 */
}

/*
 * Busy pages and u_nio keep the mount and physical extents valid. The mount
 * retains the device context until those references drain. A separate device
 * reference synchronizes with label changes, close and detach. A cached vnode
 * or strategy pointer alone could outlive those changes.
 */
static struct bio_provider *
uvm_pc_extent_provider(struct vnode *vp, struct uvm_pc_map *map)
{
	struct bio_provider *provider;

	if (map->um_kind != UVM_PC_BACKING_PHYSICAL ||
	    map->um_class != UVM_PC_IO_PHYSICAL)
		return NULL;
	provider = vp->v_mount->mnt_io_provider;
	if (!bio_provider_matches(provider, map->um_devvp))
		return NULL;
	return provider;
}

/*
 * Device completion and the outstanding-output decrement can run without the
 * kernel lock.
 */
static int
uvm_pc_extent_write_mp(struct upc_pageio *io, struct vnode *vp,
    struct vm_page *pg,
    struct bio_provider *provider, daddr_t block, size_t offset,
    caddr_t data, size_t len,
    struct vm_page *const *pages, int npages)
{
	struct buf *bp = &io->pi_buf;
	int error;

	memset(io, 0, sizeof(*io));

	mtx_init(&io->pi_mtx, IPL_BIO);
	if (pages != NULL)
		error = bio_pageio_prepare_provider_pages(bp, vp, provider,
		    pg->uobject, pg->offset + offset, block, pages, npages,
		    offset, len);
	else
		error = bio_pageio_prepare_provider(bp, vp, provider, pg->uobject,
		    pg->offset + offset, block, data, len);
	if (error != 0)
		goto out;

	/* This request counts as an asynchronous mount write. */
	error = bio_pageio_submit_mp(bp, UIO_WRITE, uvm_pc_extent_done);
	if (error != 0) {
		(void)bio_pageio_cancel(bp);
		goto out;
	}
	mtx_enter(&io->pi_mtx);
	while (!io->pi_done)
		msleep_nsec(&io->pi_done, &io->pi_mtx, PRIBIO + 1,
		    "upcio", INFSLP);
	error = io->pi_error;
	mtx_leave(&io->pi_mtx);
	/*
	 * The job handles retries and records the final page status and
	 * error.
	 */
	bio_pageio_complete(bp, 0);

out:

	return error;
}

/* The caller holds the device and object stable through completion. */
static int
uvm_pc_extent_legacy(struct upc_pageio *io, struct vnode *vp,
    struct vnode *devvp, struct uvm_object *uobj, voff_t off,
    daddr_t block, size_t offset,
    caddr_t data, size_t len, enum uvm_pc_io_lock mode,
    struct vm_page *const *pages, int npages)
{
	struct buf *bp = &io->pi_buf;
	int error, waiterror, callback, held = 0;

	memset(io, 0, sizeof(*io));
	mtx_init(&io->pi_mtx, IPL_BIO);
	if (mode == UVM_PC_IO_MPSAFE) {
		held = vfs_kernel_enter();
	} else {
		KASSERT(mode == UVM_PC_IO_LOCKED);
		KERNEL_ASSERT_LOCKED();
	}
	if (pages != NULL)
		error = bio_pageio_prepare_pages(bp, vp, devvp,
		    uobj, off, block, pages, npages,
		    offset, len);
	else
		error = bio_pageio_prepare(bp, vp, devvp, uobj,
		    off, block, data, len);
	if (error != 0)
		goto out;

	callback = mode == UVM_PC_IO_MPSAFE &&
	    bio_pageio_callback(devvp);
	/*
	 * Callback-completed background requests count as mount async writes.
	 */
	if (callback)
		error = bio_pageio_submit_mp(bp, UIO_WRITE, uvm_pc_extent_done);
	else
		error = bio_pageio_submit_mp(bp, UIO_WRITE, NULL);
	if (error != 0) {
		(void)bio_pageio_cancel(bp);
		goto out;
	}
	if (callback) {
		/*
		 * The BIO handshake defers inline completion until submit ends.
		 */
		if (held)
			KERNEL_UNLOCK();
		mtx_enter(&io->pi_mtx);
		while (!io->pi_done)
			msleep_nsec(&io->pi_done, &io->pi_mtx, PRIBIO + 1,
			    "upcio", INFSLP);
		error = io->pi_error;
		mtx_leave(&io->pi_mtx);

		/*
		 * The output count is dropped while the request buffer is still
		 * valid.
		 */
		bio_pageio_complete(bp, 0);

		return error;
	}
	waiterror = bio_pageio_wait(bp);
	error = bio_pageio_result(bp);
	if (error == 0)
		error = waiterror;
	if (error != 0) {
		bp->b_flags |= B_ERROR;
		bp->b_error = error;
	}

	/* The caller applies this completion to the submitted range. */
	bio_pageio_complete(bp, 0);
out:
	if (held)
		KERNEL_UNLOCK();

	return error;
}

/* A synchronous leaf request needs only its caller's stack storage. */
static int
uvm_pc_extent_write(struct vnode *vp, struct vm_page *pg,
    struct uvm_pc_map *map, daddr_t block, size_t offset,
    caddr_t data, size_t len,
    enum uvm_pc_io_lock mode, struct vm_page *const *pages, int npages)
{
	struct bio_provider *provider;
	struct upc_pageio io;
	unsigned int count = atop(round_page(offset + len)) - atop(offset);
	voff_t off = pg->offset + offset;
	int error;

	uvm_pc_writeback_enter(vp, off, count);
	if ((mode == UVM_PC_IO_MPSAFE || (pg->pg_flags & PG_WRITEIMAGE)) &&
	    (provider = uvm_pc_extent_provider(vp, map)) != NULL)
		error = uvm_pc_extent_write_mp(&io, vp, pg, provider, block,
		    offset, data, len, pages, npages);
	else if (pg->pg_flags & PG_WRITEIMAGE)
		/* A detached image must not acquire a new legacy dependency. */
		error = EAGAIN;
	else
		error = uvm_pc_extent_legacy(&io, vp, map->um_devvp,
		    pg->uobject, off, block, offset, data, len, mode,
		    pages, npages);
	uvm_pc_writeback_leave(vp, off, count, error);
	uvm_pc_writeback_error(vp, off, error);
	return error;
}

static int
uvm_pc_extent_unmapped(struct vnode *vp, struct uvm_pc_map *map,
    enum uvm_pc_io_lock mode)
{
	struct bio_provider *provider;

	if (map->um_kind != UVM_PC_BACKING_PHYSICAL ||
	    map->um_class != UVM_PC_IO_PHYSICAL)
		return 0;
	if (mode == UVM_PC_IO_MPSAFE) {
		provider = uvm_pc_extent_provider(vp, map);
		return bio_pageio_provider_unmapped(provider);
	}
	KERNEL_ASSERT_LOCKED();
	return bio_pageio_unmapped(map->um_devvp);
}

/*
 * This caller supplies a private snapshot under the exclusive vnode lock.
 * Its object barrier prevents writable faults, relocation and pageout of the
 * range. The lower driver receives no busy upper pages or borrowed mappings.
 */
int
uvm_pc_cluster_image(struct vnode *vp, struct vnode *devvp, voff_t off,
    daddr_t block, size_t len, vaddr_t imageva, enum uvm_pc_io_lock mode)
{
	struct upc_pageio *io;
	int error;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	/*
	 * A lower strategy can synchronously enter another filesystem.
	 * Keep the request off that stack until completion. Decline the
	 * cluster before submission if no header is available.
	 */
	io = pool_get(&upc_request_pool, PR_NOWAIT);
	if (io == NULL)
		return EAGAIN;
	uvm_pc_writeback_enter(vp, off, atop(round_page(len)));
	error = uvm_pc_extent_legacy(io, vp, devvp, &vnode_uvm(vp)->u_obj,
	    off, block, 0, (caddr_t)imageva, len, mode, NULL, 0);
	uvm_pc_writeback_leave(vp, off, atop(round_page(len)), error);
	uvm_pc_writeback_error(vp, off, error);
	pool_put(&upc_request_pool, io);
	return error;
}

/*
 * Keep the partial EOF page's logical length so pageout still zeroes its I/O
 * padding instead of sending stores past EOF. Whole pages beyond EOF can
 * contain the only initialized copy of an allocated fragment. Their saved
 * physical map must cover the complete page.
 */
size_t
uvm_pc_pageout_bytes(struct vm_page *pg, voff_t size)
{
	struct uvm_pc_map *map = pg->pg_filemap;

	if (pg->offset < size)
		return MIN((voff_t)PAGE_SIZE, size - pg->offset);
	if ((pg->pg_flags & PG_INITINMEM) && map != NULL &&
	    map->um_kind == UVM_PC_BACKING_PHYSICAL &&
	    map->um_nsegs == 1 && map->um_segs[0].us_offset == 0 &&
	    map->um_segs[0].us_len == PAGE_SIZE)
		return PAGE_SIZE;
	return 0;
}

/* The object lock, PG_BUSY or PG_WRITEIMAGE keeps the map geometry stable. */
static int
uvm_pc_fullpage_map(struct vm_page *pg, voff_t size)
{
	struct uvm_pc_map *map = pg->pg_filemap;

	return uvm_pc_pageout_bytes(pg, size) == PAGE_SIZE &&
	    map != NULL && map->um_kind == UVM_PC_BACKING_PHYSICAL &&
	    map->um_devvp != NULL &&
	    map->um_class < UVM_PC_IO_LOGICAL && map->um_nsegs == 1 &&
	    map->um_iosize >= DEV_BSIZE && map->um_iosize <= PAGE_SIZE &&
	    (map->um_iosize & (map->um_iosize - 1)) == 0 &&
	    map->um_segs[0].us_block >= 0 &&
	    map->um_segs[0].us_block <= LLONG_MAX - btodb(PAGE_SIZE) &&
	    map->um_segs[0].us_offset == 0 &&
	    map->um_segs[0].us_len == PAGE_SIZE;
}

/* Both I/O paths use this count of full pages with consecutive disk extents. */
int
uvm_pc_cluster_pages(struct vm_page **pps, int npages, voff_t size)
{
	struct uvm_pc_map *first, *map;
	struct vm_page *pg;
	daddr_t block;
	int n;

	KASSERT(npages > 0 && npages <= UVM_PC_IO_MAXPAGES);
	first = pps[0]->pg_filemap;
	if (first == NULL || first->um_kind != UVM_PC_BACKING_PHYSICAL ||
	    first->um_nsegs != 1 ||
	    first->um_class >= UVM_PC_IO_LOGICAL)
		return 0;
	block = first->um_segs[0].us_block;
	for (n = 0; n < npages && n < MAXPHYS / PAGE_SIZE; n++) {
		pg = pps[n];
		map = pg->pg_filemap;
		KASSERT((pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) ||
		    rw_write_held(pg->uobject->vmobjlock));
		if (!uvm_pc_fullpage_map(pg, size) ||
		    map->um_devvp != first->um_devvp ||
		    map->um_class != first->um_class ||
		    pg->uobject != pps[0]->uobject ||
		    pg->offset != pps[0]->offset + (voff_t)n * PAGE_SIZE ||
		    map->um_segs[0].us_block != block)
			break;
		block += btodb(PAGE_SIZE);
	}
	return n;
}

/*
 * All request and completion records are reserved before pages become busy.
 */
/*
 * Locks used to protect struct members:
 *
 * [j] private to the submitter of this request.
 * [b] set by the submitter and stable until completion.
 * [m] ib_mtx of the containing batch after submission.
 */
struct upc_batch_request {
	/* [] first: the callback receives this */
	struct buf br_buf;
	struct uvm_pc_io_batch *br_batch;	/* [b] */
	struct vnode *br_vp;		/* [b] */
	struct vm_page *br_page;	/* [b] */
	struct vm_page *br_pages[UVM_PC_IO_MAXPAGES];	/* [b] */
	/* [b] nonzero: immutable unmapped request vector */
	int br_npages;
	struct uvm_pc_map *br_map;	/* [b] */
	caddr_t br_data;		/* [b] */
	size_t br_len;			/* [b] */
#if defined(__HAVE_PMAP_DIRECT)
	vaddr_t br_direct[UVM_PC_IO_MAXPAGES];	/* [j] */
	int br_ndirect;			/* [j] */
#endif
	/* [j] set by the submitter before reporting completion */
	int br_attempted;
	/* [b] set before submission can complete inline */
	int br_accounted;
	/* [j] submit succeeded (unused by callback) */
	int br_submitted;
	/* [m] completion status after submission */
	int br_error;
	/* [m] header and provider reference may be promoted */
	int br_promotable;
};

/*
 * Locks used to protect struct members:
 *
 * [I] fixed at initialization.
 * [j] private to the thread preparing the claimed batch.
 * [m] ib_mtx.
 */
struct uvm_pc_io_batch {
	/* [] */
	struct upc_batch_request ib_requests[UVM_PC_IO_BATCH_REQUESTS];
	struct mutex ib_mtx;		/* [] */
	/* [m] outstanding requests including unsubmitted requests */
	unsigned int ib_pending;
	unsigned int ib_prepared;	/* [j] number of requests prepared */
	unsigned int ib_waiters;	/* [m] foreground or worker waiters */
	/* [I] callback on the stable job descriptor */
	void (*ib_notify)(void *);
	void *ib_arg;			/* [I] argument to ib_notify */
	/* fixed job latch (NULL for private flush) */
	volatile u_int *ib_urgent;	/* [I] */
	/* [I] immutable: no legacy submission */
	int ib_mp_only;
};

#ifdef UPC_FLUSH_BATCHES
/*
 * Foreground flushes may borrow one of 32 preallocated request records and use
 * their own I/O buffers. A miss uses the existing inline path without waiting
 * for a record or worker that might need the locked vnode. The records stay
 * allocated through the last callback's mutex unlock. The pool supports the
 * same number of simultaneous flushes as the bounded NVMe queue set and
 * reserves no transfer buffers or worker threads.
 */
/* [a] Atomic reservation of a preallocated record. */
struct upc_flush_batch {
#ifdef MULTIPROCESSOR
	struct uvm_pc_io_batch fb_io __aligned(CACHELINESIZE);	/* [] */
#else
	struct uvm_pc_io_batch fb_io;	/* [] */
#endif
	volatile unsigned int fb_busy;	/* [a] */
};
static struct upc_flush_batch upc_flush_batches[UPC_FLUSH_BATCHES];

static void
uvm_pc_flush_batches_init(void)
{
	unsigned int i;

	for (i = 0; i < nitems(upc_flush_batches); i++) {
		mtx_init(&upc_flush_batches[i].fb_io.ib_mtx, IPL_BIO);
		upc_flush_batches[i].fb_io.ib_mp_only = 1;
	}
}

#endif /* UPC_FLUSH_BATCHES */

/* Hold the object and vnode locks while selecting pages to make busy. */
struct uvm_pc_io_batch *
uvm_pc_io_batch_tryget(struct vnode *vp, struct vm_page **pages, int npages)
{
#ifdef UPC_FLUSH_BATCHES
	struct bio_provider *provider;
	struct upc_flush_batch *slot;
	unsigned int i, first;

	if (!pmap_mpsafe_io_copy())
		return NULL;
	KASSERT(npages > 0 && npages <= UVM_PC_IO_MAXPAGES);
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(rw_write_held(pages[0]->uobject->vmobjlock));
	for (i = 0; i < npages; i++) {
		if (!uvm_pc_fullpage_map(pages[i], vnode_uvm(vp)->u_size))
			return NULL;
	}
	provider = uvm_pc_extent_provider(vp, pages[0]->pg_filemap);
	if (provider == NULL)
		return NULL;
	for (i = 1; i < npages; i++) {
		if (uvm_pc_extent_provider(vp, pages[i]->pg_filemap) != provider)
			return NULL;
	}

	first = cpu_number() % nitems(upc_flush_batches);
	for (i = 0; i < nitems(upc_flush_batches); i++) {
		slot = &upc_flush_batches[(first + i) % nitems(upc_flush_batches)];
		if (READ_ONCE(*(const u_int *)&slot->fb_busy) != 0 ||
		    atomic_cas_uint(&slot->fb_busy, 0, 1) != 0)
			continue;
		membar_enter_after_atomic();
		uvm_pc_io_batch_reset(&slot->fb_io);
		return &slot->fb_io;
	}
#endif
	return NULL;
}

void
uvm_pc_io_batch_put(struct uvm_pc_io_batch *batch)
{
#ifdef UPC_FLUSH_BATCHES
	struct upc_flush_batch *slot = (struct upc_flush_batch *)batch;

	KASSERT(batch->ib_mp_only);
	KASSERT(batch->ib_pending == 0 && batch->ib_prepared == 0);
	KASSERT(batch->ib_waiters == 0 && slot->fb_busy == 1);
	membar_exit();
	WRITE_ONCE(*(u_int *)&slot->fb_busy, 0);
	/* No thread may access the slot after making it available for reuse. */
#else
	/* This configuration never returns a record for unlocked submission. */
	KASSERT(batch == NULL);
#endif
}

struct uvm_pc_io_batch *
uvm_pc_io_batch_init(void (*notify)(void *), void *arg,
    volatile u_int *urgent)
{
	struct uvm_pc_io_batch *batch;

	batch = malloc(sizeof(*batch), M_DEVBUF, M_NOWAIT | M_ZERO);
	if (batch == NULL)
		return NULL;
	mtx_init(&batch->ib_mtx, IPL_BIO);
	batch->ib_notify = notify;
	batch->ib_arg = arg;
	batch->ib_urgent = urgent;
	return batch;
}

/* This path frees only an unused reserve with no attached I/O buffers. */
void
uvm_pc_io_batch_discard(struct uvm_pc_io_batch *batch)
{
	free(batch, M_DEVBUF, sizeof(*batch));
}

void
uvm_pc_io_batch_reset(struct uvm_pc_io_batch *batch)
{

	mtx_enter(&batch->ib_mtx);
	KASSERT(batch->ib_pending == 0 && batch->ib_prepared == 0);
	KASSERT(batch->ib_waiters == 0);
	memset(batch->ib_requests, 0, sizeof(batch->ib_requests));
	mtx_leave(&batch->ib_mtx);
}

/*
 * writeback_jobs_mtx keeps the batch assigned to this job. Its atomic urgent flag
 * also covers requests whose headers have yet to be set up. ib_mtx protects
 * headers and device references marked for promotion. Collection removes them
 * before reuse. Completion releases b_pgmtx before its callback takes ib_mtx.
 * The lock order is writeback_jobs_mtx, ib_mtx, b_pgmtx, then queue locks. Only
 * references to device queues survive unlocking. The caller kicks those queues
 * after dropping the jobs, object and page locks. No buffer pointer survives.
 */
u_int
uvm_pc_io_batch_promote(struct uvm_pc_io_batch *batch,
    struct bufq_kick *kicks)
{
	u_int i, n = 0;

	mtx_enter(&batch->ib_mtx);
	for (i = 0; i < nitems(batch->ib_requests); i++) {
		if (!batch->ib_requests[i].br_promotable)
			continue;
		if (bio_promote_prepare(&batch->ib_requests[i].br_buf,
		    &kicks[n]))
			n++;
	}
	mtx_leave(&batch->ib_mtx);
	return (n);
}

/*
 * Split at the first full-page extent break. A fragmented 64 KiB group
 * therefore becomes independent requests in bounded waves, not synchronous
 * page-at-a-time I/O. Partial EOF and within-page extents keep the leaf path.
 * The full image is reserved even when this request can use direct mappings.
 */
int
uvm_pc_io_batch_prepare(struct uvm_pc_io_batch *batch, struct vnode *vp,
    struct vm_page **pps, int npages, voff_t size, vaddr_t imageva,
    struct vm_page **imagepg, int nimage)
{
	struct upc_batch_request *request;
	int i, snapshot = READ_ONCE(pps[0]->pg_flags) & PG_WRITEIMAGE;

	KASSERT(batch->ib_pending == 0);
	KASSERT(batch->ib_prepared < nitems(batch->ib_requests));

	if (nimage == 0 || pps[0]->pg_filemap == NULL ||
	    pps[0]->pg_filemap->um_class != UVM_PC_IO_PHYSICAL)
		return 0;
	npages = uvm_pc_cluster_pages(pps, MIN(npages, nimage), size);
	if (npages == 0)
		return 0;

	request = &batch->ib_requests[batch->ib_prepared];
	request->br_batch = batch;
	request->br_vp = vp;
	request->br_page = pps[0];
	request->br_map = pps[0]->pg_filemap;
	request->br_len = (size_t)npages * PAGE_SIZE;
	if (snapshot) {
		if (uvm_pc_extent_provider(vp, request->br_map) == NULL)
			return 0;
		KASSERT(imageva != 0 && imagepg != NULL);
		for (i = 0; i < npages; i++) {
			KASSERT(imagepg[i] != NULL && imagepg[i] != pps[i]);
			/* The whole selection was copied before its first I/O. */
			KASSERT(pps[i]->pg_flags & PG_WRITEIMAGE);
		}
		/* BIO page vectors require live object pages, not private images. */
		request->br_data = (caddr_t)imageva;
		batch->ib_prepared++;
		return npages;
	}

	/*
	 * While unlocked, use only the saved provider reference.
	 * Kernel-locked submissions use the leaf helper.
	 */
	if (bio_pageio_provider_unmapped(uvm_pc_extent_provider(vp,
	    request->br_map))) {
		memcpy(request->br_pages, pps, npages * sizeof(pps[0]));
		request->br_npages = npages;
		batch->ib_prepared++;
		return npages;
	}

#if defined(__HAVE_PMAP_DIRECT)
	if (PMAP_PREFER_ALIGN() == 0) {
		for (i = 0; i < npages; i++) {
			request->br_direct[i] = pmap_map_direct(pps[i]);
			request->br_ndirect++;
			if (request->br_direct[i] != request->br_direct[0] +
			    (vaddr_t)i * PAGE_SIZE)
				break;
		}
		if (i == npages) {
			request->br_data = (caddr_t)request->br_direct[0];
			batch->ib_prepared++;
			return npages;
		}
		for (i = 0; i < request->br_ndirect; i++)
			pmap_unmap_direct(request->br_direct[i]);
		request->br_ndirect = 0;
	}
#endif

	KASSERT(imageva != 0 && imagepg != NULL);
	for (i = 0; i < npages; i++) {
		KASSERT(imagepg[i] != NULL && imagepg[i] != pps[i]);
		uvm_pc_image_copy(pps[i], imagepg[i], imageva + ptoa(i));
	}
	request->br_data = (caddr_t)imageva;
	batch->ib_prepared++;
	return npages;
}

/*
 * Completion is signaled after the callback's final buffer access. The
 * collector drops the output count.
 */
static void
uvm_pc_io_batch_result(struct upc_batch_request *request, int error)
{
	struct uvm_pc_io_batch *batch = request->br_batch;
	void (*notify)(void *) = batch->ib_notify;
	void *arg = batch->ib_arg;
	int ready;

	if (request->br_accounted)
		uvm_pc_writeback_leave(request->br_vp,
		    request->br_page->offset, atop(request->br_len), error);
	mtx_enter(&batch->ib_mtx);
	KASSERT(batch->ib_pending != 0);
	request->br_error = error;
	ready = --batch->ib_pending == 0;
	if (ready && batch->ib_waiters != 0)
		wakeup(&batch->ib_pending);
	mtx_leave(&batch->ib_mtx);
	/* No request/batch access after readiness permits their reuse. */
	if (ready && notify != NULL)
		notify(arg);
}

static void
uvm_pc_io_batch_done(struct buf *bp)
{
	struct upc_batch_request *request = (struct upc_batch_request *)bp;
	int error;

	splassert(IPL_BIO);
	error = bio_pageio_result(bp);
	/*
	 * PG_BUSY or PG_WRITEIMAGE and u_nio keep the pages and extents valid
	 * until the thread finishes.
	 */
	uvm_pc_io_batch_result(request, error);
}

/*
 * Submission holds the job until the group has been submitted. Even immediate
 * completion of the last request cannot allow another thread to reuse the job
 * before submit returns. MP-capable submission accepts an inherited kernel
 * lock and requires a retained device that matches every request. Legacy
 * fallback takes the kernel lock only if absent. MP-only foreground
 * flushes decline a missing device rather than entering legacy strategy. Each
 * device is rechecked before accessing its queue.
 */
int
uvm_pc_io_batch_submit(struct uvm_pc_io_batch *batch, enum uvm_pc_io_lock mode,
    int foreground, int background)
{
	struct upc_batch_request *request;
	struct buf *bp;
	struct bio_provider *provider = NULL, *candidate;
	unsigned int i, n = batch->ib_prepared;
	int error, locked = 0, eligible = 1, mp_only;

	KASSERT(n > 0 && n <= nitems(batch->ib_requests));
	KASSERT(batch->ib_pending == 0 && batch->ib_waiters == 0);
	KASSERT(!batch->ib_mp_only || mode == UVM_PC_IO_MPSAFE);

	mp_only = batch->ib_mp_only ||
	    (batch->ib_requests[0].br_page->pg_flags & PG_WRITEIMAGE);

	if (mode == UVM_PC_IO_MPSAFE || mp_only) {
		provider = uvm_pc_extent_provider(batch->ib_requests[0].br_vp,
		    batch->ib_requests[0].br_map);
		for (i = 1; provider != NULL && i < n; i++) {
			request = &batch->ib_requests[i];
			candidate = uvm_pc_extent_provider(request->br_vp,
			    request->br_map);
			if (candidate != provider)
				provider = NULL;
		}
		if (provider == NULL && !mp_only)
			locked = vfs_kernel_enter();
	} else {
		KASSERT(mode == UVM_PC_IO_LOCKED);
		KERNEL_ASSERT_LOCKED();
	}

	/*
	 * Account for the unsubmitted suffix before inline completion is
	 * possible.
	 */
	batch->ib_pending = n;

	/*
	 * Closure after the preflight must not enter a legacy dependency graph.
	 */
	if (provider == NULL && mp_only) {
		eligible = 0;

		for (i = 0; i < n; i++)
			uvm_pc_io_batch_result(&batch->ib_requests[i], EAGAIN);
		goto out;
	}

	for (i = 0; i < n; i++) {
		request = &batch->ib_requests[i];
		/*
		 * A previous strategy or queue wait may have dropped the kernel
		 * lock, allowing the backing device to change.
		 */
		if (provider == NULL &&
		    (!bio_pageio_callback(request->br_map->um_devvp) ||
		    uvm_pc_provider_class(request->br_map->um_devvp) !=
		    UVM_PC_IO_PHYSICAL || (foreground &&
		    !uvm_pc_throttle_eligible(request->br_map->um_devvp)))) {
			eligible = 0;

			for (; i < n; i++)
				uvm_pc_io_batch_result(&batch->ib_requests[i], EAGAIN);
			break;
		}
		bp = &request->br_buf;
		request->br_attempted = 1;
		if (request->br_npages != 0) {
			if (provider != NULL)
				error = bio_pageio_prepare_provider_pages(bp,
				    request->br_vp, provider,
				    request->br_page->uobject,
				    request->br_page->offset,
				    request->br_map->um_segs[0].us_block,
				    request->br_pages, request->br_npages, 0,
				    request->br_len);
			else
				error = bio_pageio_prepare_pages(bp, request->br_vp,
				    request->br_map->um_devvp,
				    request->br_page->uobject,
				    request->br_page->offset,
				    request->br_map->um_segs[0].us_block,
				    request->br_pages, request->br_npages, 0,
				    request->br_len);
		} else if (provider != NULL)
			error = bio_pageio_prepare_provider(bp, request->br_vp,
			    provider, request->br_page->uobject,
			    request->br_page->offset,
			    request->br_map->um_segs[0].us_block,
			    request->br_data, request->br_len);
		else
			error = bio_pageio_prepare(bp, request->br_vp,
			    request->br_map->um_devvp, request->br_page->uobject,
			    request->br_page->offset,
			    request->br_map->um_segs[0].us_block,
			    request->br_data, request->br_len);
		if (error == 0) {
			/*
			 * The header becomes available for promotion after
			 * prepare initializes its mutex. A waiter either finds
			 * the header or sets the job's urgent bit first. That
			 * keeps the request urgent between submission and queue
			 * insertion.
			 */
			mtx_enter(&batch->ib_mtx);
			request->br_promotable = 1;
			if (batch->ib_urgent != NULL &&
			    READ_ONCE(*(const u_int *)batch->ib_urgent) != 0)
				(void)bufq_promote(NULL, bp);
			mtx_leave(&batch->ib_mtx);

			request->br_accounted = 1;
			uvm_pc_writeback_enter(request->br_vp,
			    request->br_page->offset, atop(request->br_len));
			if (background)
				error = bio_pageio_submit_background(bp,
				    uvm_pc_io_batch_done);
			else
				error = bio_pageio_submit_mp(bp, UIO_WRITE,
				    uvm_pc_io_batch_done);
			if (error != 0) {
				(void)bio_pageio_cancel(bp);
			}
			else {
				request->br_submitted = 1;
			}
		}
		if (error != 0) {
			uvm_pc_io_batch_result(request, error);
			for (++i; i < n; i++)
				uvm_pc_io_batch_result(&batch->ib_requests[i], EAGAIN);
			break;
		}
	}

out:
	if (locked)
		KERNEL_UNLOCK();
	return eligible;
}

int
uvm_pc_io_batch_ready(struct uvm_pc_io_batch *batch)
{
	int ready;

	mtx_enter(&batch->ib_mtx);
	ready = batch->ib_pending == 0;
	mtx_leave(&batch->ib_mtx);
	return ready;
}

/* A worker retries outside the writer's vnode lock. */
int
uvm_pc_io_batch_failed(struct uvm_pc_io_batch *batch)
{
	unsigned int i;
	int failed = 0;

	mtx_enter(&batch->ib_mtx);
	KASSERT(batch->ib_pending == 0);
	for (i = 0; i < batch->ib_prepared; i++)
		if (batch->ib_requests[i].br_error != 0)
			failed = 1;
	mtx_leave(&batch->ib_mtx);
	return failed;
}

int
uvm_pc_io_batch_wait(struct uvm_pc_io_batch *batch, uint64_t timeout)
{
	int ready;

	mtx_enter(&batch->ib_mtx);
	batch->ib_waiters++;
	while (batch->ib_pending != 0) {
		(void)msleep_nsec(&batch->ib_pending, &batch->ib_mtx, PRIBIO + 1,
		    "upcbatch", timeout);
		/*
		 * Capacity waits never restart their bound after a spurious
		 * wake.
		 */
		if (timeout != INFSLP)
			break;
	}
	ready = batch->ib_pending == 0;
	batch->ib_waiters--;
	mtx_leave(&batch->ib_mtx);

	return ready;
}

/* All callbacks have finished using the mappings. */
int
uvm_pc_io_batch_collect(struct uvm_pc_io_batch *batch, int *errors,
    int *attempted, int *npages,
    enum uvm_pc_io_lock mode)
{
	struct upc_batch_request *request;
	unsigned int i, n = batch->ib_prepared;
	unsigned int submitted = 0;
#if defined(__HAVE_PMAP_DIRECT)
	int j;
#endif

	mtx_enter(&batch->ib_mtx);
	KASSERT(batch->ib_pending == 0);
	KASSERT(batch->ib_waiters == 0);

	for (i = 0; i < n; i++)
		batch->ib_requests[i].br_promotable = 0;
	mtx_leave(&batch->ib_mtx);

	/*
	 * Physical completion returns device and queue slots independently of
	 * collection. The remaining requests can therefore run even if a group
	 * was only partly submitted. Logical output stays counted until all
	 * requests have been collected. The PAGEIO accounting lock covers
	 * legacy submission as well. Collection takes neither a vnode nor an
	 * object lock because fsync or truncate may hold it while waiting.
	 */
	for (i = 0; i < n; i++)
		submitted += batch->ib_requests[i].br_submitted;
	if (submitted != 0) {
		if (mode == UVM_PC_IO_LOCKED)
			KERNEL_ASSERT_LOCKED();
		else
			KASSERT(mode == UVM_PC_IO_MPSAFE);
		for (i = 0; i < n; i++) {
			request = &batch->ib_requests[i];
			if (request->br_submitted)
				bio_pageio_complete(&request->br_buf, 0);
		}
	}

	for (i = 0; i < n; i++) {
		request = &batch->ib_requests[i];
		errors[i] = request->br_error;
		if (request->br_attempted)
			uvm_pc_writeback_error(request->br_vp,
			    request->br_page->offset, request->br_error);
		attempted[i] = request->br_submitted ? UVM_PC_IO_SUBMITTED :
		    request->br_attempted;
		npages[i] = atop(request->br_len);
#if defined(__HAVE_PMAP_DIRECT)
		for (j = 0; j < request->br_ndirect; j++)
			pmap_unmap_direct(request->br_direct[j]);
		request->br_ndirect = 0;
#endif
	}

	batch->ib_prepared = 0;
	return n;
}

/* An alias-safe contiguous direct mapping avoids a copy. */
static int
uvm_pc_cluster_direct(struct vnode *vp, struct vm_page **pps, int npages,
    int *errorp, enum uvm_pc_io_lock mode)
{
#if defined(__HAVE_PMAP_DIRECT)
	struct uvm_pc_map *map = pps[0]->pg_filemap;
	vaddr_t kva[UVM_PC_IO_MAXPAGES];
	int i, mapped = 0, contiguous = 1;

	if (PMAP_PREFER_ALIGN() != 0)
		return 0;
	for (i = 0; i < npages; i++) {
		kva[i] = pmap_map_direct(pps[i]);
		mapped++;
		if (kva[i] != kva[0] + (vaddr_t)i * PAGE_SIZE) {
			contiguous = 0;
			break;
		}
	}
	if (contiguous)
		*errorp = uvm_pc_extent_write(vp, pps[0], map,
		    map->um_segs[0].us_block, 0, (caddr_t)kva[0],
		    (size_t)npages * PAGE_SIZE, mode, NULL, 0);
	for (i = 0; i < mapped; i++)
		pmap_unmap_direct(kva[i]);
	return contiguous;
#else
	return 0;
#endif
}

/*
 * Logical vectors must use the same filesystem preparation and describe
 * adjacent file offsets.
 */
static int
uvm_pc_logical_cluster(struct vnode *vp, struct vm_page **pps, int npages,
    voff_t size,
    vaddr_t imageva, struct vm_page **imagepg, int nimage, int *errorp, enum uvm_pc_io_lock mode)
{
	struct uvm_pc_map *first = pps[0]->pg_filemap, *map;
	const struct vnode_pageout_ops *ops = first->um_logical_ops;
	void *cookies[UVM_PC_IO_MAXPAGES];
	size_t valid;
	int i, n;

	if ((mode != UVM_PC_IO_LOCKED && !vn_logical_mpsafe(vp->v_op)) ||
	    first->um_cookie == NULL ||
	    first->um_cred == NULL || first->um_devvp != NULL ||
	    first->um_nsegs != 0 || first->um_class != UVM_PC_IO_LOGICAL ||
	    first->um_offset < 0 || (voff_t)first->um_offset != pps[0]->offset ||
	    (first->um_offset & PAGE_MASK) || size <= pps[0]->offset ||
	    ops == NULL || ops->vu_version != VNODE_PAGEOUT_OPS_VERSION ||
	    ops->vu_writev == NULL || ops->vu_release == NULL)
		return 0;

	if (mode == UVM_PC_IO_LOCKED)
		KERNEL_ASSERT_LOCKED();
	for (n = 0; n < MIN(npages, nimage); n++) {
		map = pps[n]->pg_filemap;
		if (map == NULL || map->um_kind != UVM_PC_BACKING_LOGICAL ||
		    map->um_class != UVM_PC_IO_LOGICAL || map->um_devvp != NULL ||
		    map->um_nsegs != 0 || map->um_cookie == NULL ||
		    map->um_cred != first->um_cred || map->um_logical_ops != ops ||
		    pps[n]->uobject != pps[0]->uobject ||
		    pps[n]->offset != pps[0]->offset + ptoa(n) ||
		    (voff_t)map->um_offset != pps[n]->offset ||
		    pps[n]->offset >= size)
			break;
		KASSERT(pps[n]->pg_flags & PG_BUSY);
		cookies[n] = map->um_cookie;
	}
	if (n < 2)
		return 0;

	KASSERT(imageva != 0 && imagepg != NULL);
	valid = MIN((voff_t)ptoa(n), size - pps[0]->offset);
	for (i = 0; i < n; i++) {
		KASSERT(imagepg[i] != NULL && imagepg[i] != pps[i]);
		uvm_pc_image_copy(pps[i], imagepg[i], imageva + ptoa(i));
	}

	uvm_pc_writeback_enter(vp, first->um_offset, n);
	*errorp = ops->vu_writev(cookies, (const void *)imageva,
	    first->um_offset, valid, n);
	if (*errorp == EINPROGRESS)
		*errorp = EIO;
	uvm_pc_writeback_leave(vp, first->um_offset, n, *errorp);
	uvm_pc_writeback_error(vp, first->um_offset, *errorp);
	return n;
}

/*
 * Full pages with consecutive disk extents can form one request. For scattered
 * pages or possible cache aliases the caller supplies a private or
 * boot-reserved buffer with contiguous kernel addresses. While file pages are
 * busy this path allocates no KVA, physical pages or PTE/PV records.
 * Consecutive direct-map addresses need no copy. If the larger buffer was
 * unavailable at boot, scattered pages use single-page I/O. Nested devices also
 * use one-page requests to bound the backing they require. The return value
 * counts submitted pages. Zero selects single-page I/O. A successful combined
 * request covers the whole range. An error on a combined request does not
 * identify which pages failed. The background worker retries individual
 * pages. A synchronous flush can report the error for the whole range.
 */
int
uvm_pc_pageout_cluster(struct vnode *vp, struct vm_page **pps, int npages,
    voff_t size, vaddr_t imageva, struct vm_page **imagepg, int nimage,
    int *errorp, enum uvm_pc_io_lock mode)
{
	struct uvm_pc_map *first;
	int n, i;

	if (mode == UVM_PC_IO_LOCKED)
		KERNEL_ASSERT_LOCKED();
	else
		KASSERT(mode == UVM_PC_IO_MPSAFE);
	KASSERT(npages > 0 && npages <= UVM_PC_IO_MAXPAGES);
	KASSERT(nimage > 0 && nimage <= UVM_PC_IO_MAXPAGES);

	first = pps[0]->pg_filemap;
	if (first != NULL && first->um_kind == UVM_PC_BACKING_LOGICAL)
		return uvm_pc_logical_cluster(vp, pps, npages, size, imageva,
		    imagepg, nimage, errorp, mode);
	if (first == NULL || first->um_class != UVM_PC_IO_PHYSICAL)
		return 0;

	n = uvm_pc_cluster_pages(pps, npages, size);
	if (n < 2)
		return 0;

	if (uvm_pc_extent_unmapped(vp, first, mode)) {
		*errorp = uvm_pc_extent_write(vp, pps[0], first,
		    first->um_segs[0].us_block, 0, NULL,
		    (size_t)n * PAGE_SIZE, mode, pps, n);
		return n;
	}
	if (uvm_pc_cluster_direct(vp, pps, n, errorp, mode))
		return n;

	/* A smaller image can still gather a useful prefix of this extent. */
	n = MIN(n, nimage);
	if (n < 2)
		return 0;
	KASSERT(imageva != 0 && imagepg != NULL);
	for (i = 0; i < n; i++) {
		KASSERT(imagepg[i] != NULL && imagepg[i] != pps[i]);
		uvm_pc_image_copy(pps[i], imagepg[i], imageva + ptoa(i));
	}

	*errorp = uvm_pc_extent_write(vp, pps[0], first,
	    first->um_segs[0].us_block, 0, (caddr_t)imageva,
	    (size_t)n * PAGE_SIZE, mode, NULL, 0);
	return n;
}

/*
 * kva names the cached page or an unchanged copy. Independently modified bytes
 * cannot be written under this page's backing map. A device that accepts the
 * page directly needs no copy unless the end needs padding. The caller reserves
 * a PAGE_SIZE padding buffer before marking pages busy and keeps it valid
 * through return. It must not alias the cached file page. It may equal kva only
 * if kva already points to the private buffer. This routine allocates no buffer
 * or mapping.
 */

/*
 * A worker or synchronous flush holds the pages busy, keeps u_nio elevated and
 * supplies the saved bytes. The filesystem cookie identifies the destination
 * for synchronous logical I/O without taking the vnode lock. The callback
 * cannot depend on a thread draining those busy pages or on another job in the
 * same worker or buffer pool. The caller updates page state and dirty charges
 * and records persistent errors.
 */
static int
uvm_pc_logical_output(struct vnode *vp, struct uvm_pc_map *map,
    struct vm_page *pg,
    const void *image, size_t valid,
    enum uvm_pc_io_lock mode)
{
	const struct vnode_pageout_ops *ops = map->um_logical_ops;
	int error;

	KASSERT(pg->pg_flags & PG_BUSY);
	if (mode == UVM_PC_IO_LOCKED)
		KERNEL_ASSERT_LOCKED();
	else if (!vn_logical_mpsafe(vp->v_op))
		return EOPNOTSUPP;
	if (image == NULL || valid == 0 || valid > PAGE_SIZE ||
	    map->um_kind != UVM_PC_BACKING_LOGICAL ||
	    map->um_class != UVM_PC_IO_LOGICAL || map->um_devvp != NULL ||
	    map->um_nsegs != 0 || map->um_cookie == NULL ||
	    map->um_cred == NULL ||
	    map->um_offset < 0 || (voff_t)map->um_offset != pg->offset ||
	    (map->um_offset & PAGE_MASK) != 0 ||
	    (uint64_t)map->um_offset > LLONG_MAX - valid ||
	    ops == NULL || ops->vu_version != VNODE_PAGEOUT_OPS_VERSION ||
	    ops->vu_write == NULL || ops->vu_release == NULL) {
		uvm_pc_writeback_error(vp, pg->offset, EIO);
		return EIO;
	}

	uvm_pc_writeback_enter(vp, pg->offset, 1);
	error = ops->vu_write(map->um_cookie, image, map->um_offset, valid);
	if (error == EINPROGRESS)
		error = EIO;
	uvm_pc_writeback_leave(vp, pg->offset, 1, error);
	uvm_pc_writeback_error(vp, pg->offset, error);
	/*
	 * The caller keeps the image until the synchronous operation
	 * returns.
	 */
	return error;
}

int
uvm_pc_pageout(struct vnode *vp, struct vm_page *pg, caddr_t kva,
    size_t valid, caddr_t padding,
    enum uvm_pc_io_lock mode)
{
	struct uvm_pc_map *map = pg->pg_filemap;
	struct uvm_pc_segment *seg;
	caddr_t data = kva;
	size_t end, total = 0, n;
	unsigned int i;
	int error = 0, unmapped;

	if (mode == UVM_PC_IO_LOCKED)
		KERNEL_ASSERT_LOCKED();
	else
		KASSERT(mode == UVM_PC_IO_MPSAFE);
	KASSERT(pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE));

	if (map != NULL && map->um_kind == UVM_PC_BACKING_LOGICAL)
		return uvm_pc_logical_output(vp, map, pg, kva, valid, mode);
	if (map == NULL || map->um_kind != UVM_PC_BACKING_PHYSICAL ||
	    map->um_devvp == NULL || valid == 0 || valid > PAGE_SIZE ||
	    map->um_iosize < DEV_BSIZE || map->um_iosize > PAGE_SIZE ||
	    (map->um_iosize & (map->um_iosize - 1)) != 0 ||
	    map->um_nsegs == 0 || map->um_nsegs > nitems(map->um_segs))
		goto badmap;

	end = roundup(valid, map->um_iosize);
	/*
	 * All extents in the map must be valid before the first request is
	 * issued.
	 */
	for (i = 0; i < map->um_nsegs; i++) {
		seg = &map->um_segs[i];
		if (seg->us_offset != total || seg->us_block < 0 ||
		    seg->us_len == 0 || seg->us_len > PAGE_SIZE - total ||
		    seg->us_len % DEV_BSIZE != 0 ||
		    seg->us_block > LLONG_MAX - btodb(seg->us_len))
			goto badmap;
		total += seg->us_len;
	}
	if (total < end)
		goto badmap;

	/* A supplied immutable image must never become live-page DMA. */
	unmapped = !(pg->pg_flags & PG_WRITEIMAGE) && valid == end &&
	    uvm_pc_extent_unmapped(vp, map, mode);
	if (!unmapped && kva == NULL)
		return EOPNOTSUPP;

	/*
	 * Zero padding affects only the I/O buffer. Stores through a wired
	 * mapping, including bytes beyond EOF, remain in the live page. Full
	 * pages and an aligned EOF need no copy.
	 */
	if (valid != end) {
		if (padding == NULL)
			return EAGAIN;
		/* The buffer can already contain a fallback copy. */
		if (padding != kva)
			memcpy(padding, kva, valid);
		memset(padding + valid, 0, end - valid);
		data = padding;
	}

	for (i = 0; i < map->um_nsegs; i++) {
		seg = &map->um_segs[i];
		if (seg->us_offset >= end)
			break;
		n = MIN(seg->us_len, end - seg->us_offset);
		error = uvm_pc_extent_write(vp, pg, map, seg->us_block,
		    seg->us_offset, unmapped ? NULL : data + seg->us_offset,
		    n, mode, unmapped ? &pg : NULL, unmapped ? 1 : 0);
		if (error != 0)
			break;
	}
	return error;

badmap:
	uvm_pc_writeback_error(vp, pg->offset, EIO);
	return EIO;
}
