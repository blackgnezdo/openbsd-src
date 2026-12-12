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
 * The VM and filesystem share the cached pages of a regular file. Filesystem
 * I/O locks the vnode before marking pages busy. A fault drops the map and
 * object locks, prepares the page in that same order, then restarts before
 * installing a PTE. The page I/O callbacks bypass the filesystem's cached read
 * and write paths.
 */
#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/ucred.h>
#include <sys/sched.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/specdev.h>
#include <sys/mutex.h>
#include <sys/mman.h>
#include <sys/smr.h>
#include <sys/uio.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif

#include <uvm/uvm.h>
#include <uvm/uvm_page_smr.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#include <uvm/uvm_pc_trace.h>

#define UPC_SKIPBUSY 0x10000
/* Private acquisition hint, supplied only by getrange_new(). */
#define UPC_NEWRANGE 0x20000
#define UPC_SCAN_BATCH 64

/*
 * A shortage of map descriptors needs a pool retry. Only a shortage of VM pages
 * calls for reclamation.
 */
#define UPC_RESOURCE_VM 1
#define UPC_RESOURCE_MAP 2
#define UPC_RESOURCE_IMAGE 3

static void uvm_pc_unbusy(struct vm_page *, int);
static void uvm_pc_free(struct vm_page *);
static void uvm_pc_iodone(struct uvm_vnode *);
static int uvm_pc_reserve(struct uvm_vnode *, int);
static int uvm_pc_getrange_internal(struct vnode *, off_t, size_t, int,
    struct uvm_pc_window *, int *, const struct uio *, int *, struct ucred *,
    int *);
static int uvm_pc_flush_locked(struct vnode *, voff_t, voff_t, int,
    enum uvm_pc_io_lock);
static int uvm_pc_writeback_pages(struct uvm_vnode *);
static int uvm_pc_clean_pages(struct uvm_vnode *, unsigned int *);

int
uvm_pc_enabled(struct vnode *vp)
{
	return vn_pageio_mode(vp) != VNODE_PAGEIO_NONE;
}

int
uvm_pc_write_begin(struct vnode *vp, off_t first, off_t end,
    struct uvm_object **token)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page key, *pg;
	voff_t start, stop;
	int error = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	*token = NULL;
	if (first < 0 || end < first)
		return EINVAL;

	uobj = uvn_attach(vp, PROT_READ);
	if (uobj == NULL)
		return EIO;
	uvn = (struct uvm_vnode *)uobj;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_PC);
	KASSERT((uvn->u_flags & UVM_VNODE_WRITING) == 0);

	/* Registered faults keep their turn until preparation or withdrawal. */
	if (uvn->u_wiring != 0 || uvn->u_faultwait != 0) {
		error = EAGAIN;
		goto out;
	}

	start = stop = (voff_t)first;
	if (first != end) {
		start = trunc_page((voff_t)first);
		stop = round_page((voff_t)end);
	}
	/* A mapping keeps its object reference until its pages are unwired. */
	if (start != stop && uobj->uo_refs > 1) {
		key.offset = start;
		for (pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
		    pg != NULL && pg->offset < stop;
		    pg = RBT_NEXT(uvm_objtree, pg)) {
			if (pg->wire_count != 0) {
				error = EBUSY;
				goto out;
			}
		}
	}

	uvn->u_write_first = start;
	uvn->u_write_end = stop;
	uvn->u_flags |= UVM_VNODE_WRITING;
	uvm_vnp_wire_activity(1);
	*token = uobj;

out:
	rw_exit(uobj->vmobjlock);
	if (error != 0)
		uobj->pgops->pgo_detach(uobj);
	return error;
}

/*
 * The object reference spans forced vnode reclaim. The object lock protects the
 * flag update and the wakeup for waiting faults.
 */
void
uvm_pc_write_end(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;

	if (uobj == NULL)
		return;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_WRITING);
	uvn->u_flags &= ~UVM_VNODE_WRITING;
	uvn->u_write_first = uvn->u_write_end = 0;
	uvn->u_write_serial++;
	if (uvn->u_faultwait != 0)
		wakeup(&uvn->u_faultwait);
	uvm_vnp_wire_activity(0);
	rw_exit(uobj->vmobjlock);
	uobj->pgops->pgo_detach(uobj);
}

/*
 * An existing VM attachment makes registration fail with EBUSY. This includes
 * read-only and private mappings and attachments in progress. A shared mapping
 * that permits writing checks for a registered provider again after
 * uvn_attach(). These checks prevent a mapping and a registration from missing
 * each other.
 */
int
uvm_pc_provider_check(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	int error = 0;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (uvn == NULL)
		return 0;
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	if (uvn->u_obj.uo_refs != 0)
		error = EBUSY;
	rw_exit(uvn->u_obj.vmobjlock);
	return error;
}

/*
 * The last preparation reference and I/O user can release the object's private
 * write buffer. A writer between reserve and charging still holds an object
 * reference. A cached object with no references must be attached and prepared
 * again before receiving a writable PTE. The object lock protects removal of
 * the buffer pointer. Its mapping is freed after unlocking.
 */
struct uvm_pc_image *
uvm_pc_reserve_reclaim(struct uvm_vnode *uvn)
{
	struct uvm_pc_image *image;

	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));

	if (uvn->u_obj.uo_refs != 0 || uvn->u_nio != 0 ||
	    uvn->u_dirty_pages != 0 || (uvn->u_flags & (UVM_VNODE_BLOCKED|UVM_VNODE_RESIZING)) ||
	    (uvn->u_write_prepared & UVM_PC_PRIVATE_BORROWED))
		return NULL;

	uvn->u_write_prepared = 0;
	image = uvn->u_private_image;
	uvn->u_private_image = NULL;
	return image;
}

void
uvm_pc_reserve_free(struct uvm_pc_image *image)
{
	if (image != NULL) {
		/*
		 * Removing managed mappings requires process context with the
		 * kernel lock held. Only the detached write buffer goes on the
		 * queue. Its former vnode may already be gone when the worker
		 * runs.
		 */
		uvm_pc_private_free(image);
	}
}

/*
 * File I/O to a verified hardware device can use the buffers reserved at boot
 * for its device class. Other devices need a private buffer per object. In
 * particular, a userspace-backed disk can depend on I/O to another file to
 * release its buffer. A finite shared pool could deadlock even if divided by
 * mount or device.
 *
 * Reservation precedes the first file change or writable PTE. The caller holds
 * the exclusive vnode lock and an object reference, with no busy page of its
 * own. The second of two windows uses NOWAIT. BMAP asks only for the device
 * vnode and performs neither allocation nor I/O.
 */

static int
uvm_pc_reserve(struct uvm_vnode *uvn, int nowait)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct uvm_pc_image *image = NULL;
	struct vnode *devvp = NULL;
	int error, held, logical, shared;

	KASSERT(VOP_ISLOCKED(uvn->u_vnode) == LK_EXCLUSIVE);

	if (rw_enter(uobj->vmobjlock,
	    RW_WRITE | (nowait ? RW_NOSLEEP : 0)) != 0)
		return EAGAIN;
	if (uvn->u_write_prepared != 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	rw_exit(uobj->vmobjlock);

	logical = vn_pageio_mode(uvn->u_vnode) == VNODE_PAGEIO_LOGICAL;
	if (!logical) {
		error = VOP_BMAP(uvn->u_vnode, 0, &devvp, NULL, NULL);
		if (error != 0)
			return error;
	}

	/*
	 * Testing the device switch and allocating a private buffer require the
	 * kernel lock.
	 */
	held = logical ? 0 : vfs_kernel_enter();
	shared = logical || bio_pageio_pool_eligible(devvp);
	if (held)
		KERNEL_UNLOCK();
	if (!shared) {
		held = vfs_kernel_enter();
		image = uvm_pc_private_alloc(nowait);
		if (held)
			KERNEL_UNLOCK();
		if (image == NULL)
			return nowait ? EAGAIN : ENOMEM;
	}

	if (rw_enter(uobj->vmobjlock,
	    RW_WRITE | (nowait ? RW_NOSLEEP : 0)) != 0) {
		uvm_pc_reserve_free(image);
		return EAGAIN;
	}
	KASSERT(uvn->u_private_image == NULL);
	uvn->u_write_prepared = 1;
	uvn->u_private_image = image;

	rw_exit(uobj->vmobjlock);
	return 0;
}

/*
 * A shared writable mmap may reserve write resources before its first fault.
 * Failure leaves the fault to try again, so this optimization neither waits nor
 * fails the mapping. Verified hardware devices share preallocated buffers.
 * Other devices need a private buffer. The caller keeps an attachment reference
 * and the vnode or kernel lock, with no map lock, object lock or busy page. The
 * vnode lock comes first and prevents reclaim during preparation.
 */
void
uvm_pc_mmap_reserve(struct uvm_object *uobj, int locked)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vnode *vp = uvn->u_vnode;
	int ready;

	if (locked)
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	else
		KERNEL_ASSERT_LOCKED();
	KASSERT(UVM_OBJ_IS_VNODE(uobj));
	/*
	 * The nonblocking check below also rejects a vnode under reclaim.
	 */
	if (!uvm_pc_enabled(vp) || vnode_uvm(vp) != uvn)
		return;
	if (!locked &&
	    vn_lock(vp, LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL) != 0)
		return;
	if (rw_enter(uobj->vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		goto out;
	ready = vnode_uvm(vp) == uvn && uvm_pc_enabled(vp) &&
	    uobj->uo_refs != 0 &&
	    (uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_PC|
	    UVM_VNODE_BLOCKED|UVM_VNODE_RESIZING)) ==
	    (UVM_VNODE_VALID|UVM_VNODE_PC) && !vn_is_backing_file(vp);
	rw_exit(uobj->vmobjlock);
	if (ready)
		(void)uvm_pc_reserve(uvn, 1);
out:
	if (!locked)
		VOP_UNLOCK(vp);
}

static void
uvm_pc_unbusy(struct vm_page *pg, int keepmap)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(pg->pg_flags & PG_BUSY);

	/*
	 * A page that has had a writable PTE keeps its backing map. A
	 * successfully prepared fault block may also keep a clean map until its
	 * first store or unbusy. Keeping a clean map neither charges a dirty
	 * page nor sets WMAP. Deferred allocation separately accounts for its
	 * required zero-filled pages. WMAP records a previous writable PTE even
	 * after unmap or relocation. Freeing or reusing the page clears it.
	 * Retaining a map neither wires the page nor dispenses with write
	 * preparation.
	 */
	if (pg->pg_filemap != NULL &&
	    (pg->pg_flags & (PG_CLEAN|PG_DIRTYCHARGED|PG_WRITEGRANTED)) == PG_CLEAN &&
	    pg->wire_count == 0 && !pmap_is_modified(pg)) {
		if ((!keepmap && (pg->pg_flags & PG_WAS_WRITEMAPPED) == 0) ||
		    uvn->u_write_prepared == 0)
			uvm_pc_map_replace(pg, NULL);
	}

	if (pg->pg_flags & PG_WANTED)
		wakeup(pg);
	uvm_page_busy_leave(pg, PG_BUSY|PG_WANTED);
	UVM_PAGE_OWN(pg, NULL);
}

/*
 * The caller has revoked writable PTEs and copied all saved bytes. IMAGE is
 * retained until old output completes. Other output and identity changes
 * wait for it, while a resident write grant may queue a new live generation.
 * Clear IMAGE after every request using the saved bytes has completed.
 */
void
uvm_pc_image_release(struct vm_page *pg)
{
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(pg->wire_count == 0);
	KASSERT((pg->pg_flags & (PG_BUSY | PG_DIRTYCHARGED | PG_WRITEIMAGE |
	    PG_WRITEGRANTED | PG_RELEASED)) == (PG_BUSY | PG_DIRTYCHARGED));
	KASSERT(!pmap_is_modified(pg));

	uvm_pc_dirty_queue(pg, NULL);
	atomic_setbits_int(&pg->pg_flags, PG_WRITEIMAGE | PG_CLEAN);
	uvm_pc_unbusy(pg, 0);
}

static void
uvm_pc_free(struct vm_page *pg)
{
	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT((pg->pg_flags & PG_WRITEIMAGE) == 0);

	/*
	 * Disposing of an idle page excludes concurrent changes to the page
	 * just as marking a window busy would.
	 */
	if ((pg->pg_flags & PG_BUSY) == 0) {
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_free");
	}

	pmap_page_protect(pg, PROT_NONE);
	if (pg->pg_flags & PG_WANTED)
		wakeup(pg);
	/* uvm_pageclean() leaves PG_WANTED, as in uvm_page_unbusy(). */
	atomic_clearbits_int(&pg->pg_flags, PG_WANTED);
	uvm_pagefree(pg);
}

static void
uvm_pc_iodone(struct uvm_vnode *uvn)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	KASSERT(uvn->u_nio > 0);

	if (--uvn->u_nio == 0) {
		if (uvn->u_flags & UVM_VNODE_IOSYNC) {
			uvn->u_flags &= ~UVM_VNODE_IOSYNC;
			wakeup(&uvn->u_nio);
		}

		if (READ_ONCE(uvn->u_sync_pending))
			uvm_pc_cleaner_request();

		if (uvn->u_dirty_pages == 0) {
			WRITE_ONCE(uvn->u_wb_pending, 0);
			if (!READ_ONCE(uvn->u_vnode->v_syncer_retained))
			uvm_vnp_writeback_done(&uvn->u_obj, uvn->u_wb_serial, 0);
		} else if (READ_ONCE(uvn->u_wb_pending) &&
		    uvm_vnp_writeback_ready(&uvn->u_obj) &&
		    uvm_pc_writeback_ready(&uvn->u_obj, uvn->u_io_class))
			uvm_pc_cleaner_request();
	}
}

/* Page references and buffers stay valid through each nonfaulting copy. */
static int
uvm_pc_copy_uio(struct vm_page **pages, int npages, size_t off,
    struct uio *uio, size_t len)
{
	struct iovec *iov;
	size_t n, copied;
	u_int first, count;
	int error, flags = 0;

	KASSERT(npages > 0 && off < ptoa(npages));
	KASSERT(len <= ptoa(npages) - off && len <= uio->uio_resid);

	if (uio->uio_segflg == UIO_USERSPACE) {
		KASSERT(uio->uio_procp == curproc);
		flags |= PMAP_COPY_USER;
	} else
		KASSERT(uio->uio_segflg == UIO_SYSSPACE);
	if (uio->uio_rw == UIO_WRITE)
		flags |= PMAP_COPY_TO_PAGE;

	while (len != 0) {
		while (uio->uio_iovcnt > 0 && uio->uio_iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
		}
		if (uio->uio_iovcnt <= 0)
			return EINVAL;
		iov = uio->uio_iov;
		first = atop(off);
		count = MIN(npages - first, PMAP_COPY_MAXPAGES);
		n = MIN(len, ptoa(count) - (off & PAGE_MASK));
		n = MIN(n, iov->iov_len);
		error = pmap_copy_pages(pages + first, count, off & PAGE_MASK,
		    iov->iov_base, n, flags, &copied);
		KASSERT(copied <= n && (error != 0 || copied == n));
		iov->iov_base = (char *)iov->iov_base + copied;
		iov->iov_len -= copied;
		uio->uio_resid -= copied;
		uio->uio_offset += copied;
		off += copied;
		len -= copied;
		if (error != 0)
			return error;
	}
	return 0;
}

/*
 * Allocation can zero or expose bytes in a mapping of the destination file.
 * Detect that source before changing backing or EOF. Private overlays are
 * conservatively included. The map lock protects only this identity check.
 * No map, object or source-page reference spans the subsequent snapshot.
 */
int
uvm_pc_source_alias(struct vnode *vp, const struct uio *uio, size_t len)
{
	struct vm_map *map = &curproc->p_vmspace->vm_map;
	struct vm_map_entry *entry;
	struct uvm_object *uobj;
	vaddr_t va;
	size_t left = len, n, part;
	int i, alias = 0, held = 0;

	KASSERT(uio->uio_segflg == UIO_USERSPACE && uio->uio_procp == curproc);
	KASSERT(len <= uio->uio_resid);

	if (!uvm_pc_write_mpsafe())
		held = vfs_kernel_enter();

	vm_map_lock_read(map);
	for (i = 0; i < uio->uio_iovcnt && left != 0; i++) {
		va = (vaddr_t)uio->uio_iov[i].iov_base;
		n = MIN(left, uio->uio_iov[i].iov_len);
		left -= n;
		while (n != 0) {
			if (!uvm_map_lookup_entry(map, va, &entry) ||
			    UVM_ET_ISHOLE(entry))
				goto out;
			if (UVM_ET_ISSUBMAP(entry)) {
				alias = 1;
				goto out;
			}
			uobj = entry->object.uvm_obj;
			if (UVM_ET_ISOBJ(entry) && uobj != NULL &&
			    UVM_OBJ_IS_VNODE(uobj) &&
			    ((struct uvm_vnode *)uobj)->u_vnode == vp) {
				alias = 1;
				goto out;
			}
			part = MIN(n, entry->end - va);
			KASSERT(part != 0);
			n -= part;
			if (va > ULONG_MAX - part)
				goto out;
			va += part;
		}
	}

out:
	vm_map_unlock_read(map);
	if (held)
		KERNEL_UNLOCK();
	return alias;
}

/* No vnode lock, busy page, held frame or temporary mapping remains. */
int
uvm_pc_user_fault(struct uio *uio)
{
	vaddr_t va;
	int error, held = 0;

	KASSERT(uio->uio_segflg == UIO_USERSPACE && uio->uio_procp == curproc);
	while (uio->uio_iovcnt > 0 && uio->uio_iov->iov_len == 0) {
		uio->uio_iov++;
		uio->uio_iovcnt--;
	}
	if (uio->uio_iovcnt <= 0)
		return EFAULT;
	va = trunc_page((vaddr_t)uio->uio_iov->iov_base);
	if (!uvm_pc_write_mpsafe())
		held = vfs_kernel_enter();
	error = uvm_fault(&curproc->p_vmspace->vm_map, va, 0,
	    uio->uio_rw == UIO_READ ? PROT_WRITE : PROT_READ);
	if (error == 0)
		uvm_grow(curproc, va);
	if (held)
		KERNEL_UNLOCK();
	return error == 0 ? 0 : EFAULT;
}

/* No busy page, held frame, vnode or VM lock crosses a copy retry. */
int
uvm_pc_copy_wait(int sleepflags)
{
	int error, held = vfs_kernel_enter();

	KASSERT((sleepflags & ~PCATCH) == 0);

	error = tsleep_nsec(&nowake, PVM | sleepflags, "upccopy",
	    MSEC_TO_NSEC(1));
	if (held)
		KERNEL_UNLOCK();
	return error == EWOULDBLOCK ? 0 : error;
}

#ifdef DIAGNOSTIC
/* Backing-provider I/O uses the documented inode/kernel-lock bypass. */
static void
uvm_pc_assert_logical_write(struct vnode *vp)
{

	KASSERT(vp != NULL);
	if (vn_is_backing_file(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		return;
	}

	VN_IO_ASSERT_EXCLUSIVE(vp);
}
#else
#define uvm_pc_assert_logical_write(vp) do { } while (0)
#endif

/*
 * The kernel buffer and the busy page stay resident for the copy. Logical
 * callers check the I/O lock or provider I/O context. Fault initialization
 * also uses this helper.
 */
static void
uvm_pc_window_kva(struct uvm_pc_window *w, int i, size_t off,
    void *buffer, size_t len, int write)
{
	size_t copied;
	int error;

	KASSERT(i >= 0 && i < w->uw_npages);
	KASSERT(w->uw_pages[i]->pg_flags & PG_BUSY);
	KASSERT(off < PAGE_SIZE && len <= PAGE_SIZE - off);
	error = pmap_copy_pages(&w->uw_pages[i], 1, off, buffer, len,
	    write ? PMAP_COPY_TO_PAGE : 0, &copied);
	if (error != 0 || copied != len)
		panic("upc window copy: %d", error);
}

static void
uvm_pc_window_clear(struct uvm_pc_window *w, int i, size_t off,
    size_t len)
{
	uvm_pc_window_kva(w, i, off, NULL, len, 1);
}

/*
 * Managed mappings require the kernel lock unless the pmap supports
 * MP-safe I/O copies. A nonzero return transfers one newly acquired
 * kernel-lock level, which the caller releases after the mapping change.
 */
int
uvm_pc_kva_enter(void)
{
#ifdef __HAVE_PMAP_MPSAFE_MANAGED_KVA

	return 0;
#else
	return vfs_kernel_enter();
#endif
}

static void
uvm_pc_window_bounds(struct uvm_pc_window *w, voff_t off, size_t len)
{
	KASSERT(w->uw_uobj != NULL);
	KASSERT(off >= w->uw_start);
	KASSERT(off - w->uw_start <= w->uw_len);
	KASSERT(len <= w->uw_len - (off - w->uw_start));
}

/* Record the pages accessed by this transfer. */
void
uvm_pc_window_access(struct uvm_pc_window *w, voff_t off, size_t len)
{
	int first, last, i;

	uvm_pc_window_bounds(w, off, len);
	if (len == 0)
		return;
	first = atop(off - w->uw_start);
	last = atop(off - w->uw_start + len - 1);
	for (i = first; i <= last; i++)
		w->uw_accessed[i] = 1;
}

void
uvm_pc_window_copy(struct uvm_pc_window *w, voff_t off, void *buffer,
    size_t len, int rw)
{
	caddr_t data = buffer;
	size_t pageoff, n;
	int i;

	uvm_pc_window_bounds(w, off, len);
	KASSERT(rw == UIO_READ || rw == UIO_WRITE);
	KASSERT(rw != UIO_WRITE || (w->uw_flags & UVM_PC_WRITE));
#ifdef DIAGNOSTIC
	if (rw == UIO_WRITE && len != 0)
		uvm_pc_assert_logical_write(w->uw_vp);
#endif
	while (len != 0) {
		i = atop(off - w->uw_start);
		pageoff = off & PAGE_MASK;
		n = MIN(len, PAGE_SIZE - pageoff);
		uvm_pc_window_kva(w, i, pageoff, data, n, rw == UIO_WRITE);
		data += n;
		off += n;
		len -= n;
	}
}

/*
 * The object is locked on entry and return, and the source stays valid
 * throughout.
 */
static int
uvm_pc_window_overwrite(struct uvm_pc_window *w, const struct uio *uio)
{
	const struct iovec *iov = uio->uio_iov;
	struct vm_page *pg;
	size_t pageoff, iovoff = 0, n, prefix, payload;
	int i, niov = uio->uio_iovcnt;

	KASSERT((w->uw_flags & (UVM_PC_WRITE | UVM_PC_OVERWRITE)) ==
	    (UVM_PC_WRITE | UVM_PC_OVERWRITE));
	KASSERT((w->uw_start & PAGE_MASK) == 0 &&
	    (w->uw_len & PAGE_MASK) == 0);
	KASSERT(uio->uio_segflg == UIO_SYSSPACE &&
	    uio->uio_rw == UIO_WRITE && uio->uio_offset >= w->uw_start &&
	    uio->uio_offset - w->uw_start <= w->uw_len &&
	    uio->uio_resid <= w->uw_len - (uio->uio_offset - w->uw_start));
	KASSERT(rw_write_held(w->uw_uobj->vmobjlock));

	/*
	 * A mismatch rejects the entire window before any byte of the cached
	 * hole changes.
	 */
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		if (!(pg->pg_flags & (PG_FAKE | PG_CLEAN)) ||
		    (pg->pg_flags & PG_DIRTYCHARGED) || pg->pg_filemap != NULL)
			return 0;
	}
	rw_exit(w->uw_uobj->vmobjlock);

	/* Zero-payload fault preparation preserves the logical hole. */
#ifdef DIAGNOSTIC
	if (uio->uio_resid != 0)
		uvm_pc_assert_logical_write(w->uw_vp);
#endif

	/*
	 * The source vectors refer to resident kernel memory. The caller
	 * advances the uio and accounts for the copy only after installing the
	 * allocation.
	 */
	prefix = uio->uio_offset - w->uw_start;
	payload = uio->uio_resid;
	for (i = 0; i < w->uw_npages; i++) {
		/*
		 * The caller checked with BMAP that this whole block is a hole.
		 */
		if (uio->uio_resid == 0 &&
		    !(w->uw_pages[i]->pg_flags & PG_FAKE))
			continue;
		pageoff = MIN(prefix, PAGE_SIZE);
		if (pageoff != 0) {
			uvm_pc_window_clear(w, i, 0, pageoff);
			prefix -= pageoff;
		}
		while (pageoff < PAGE_SIZE && payload != 0) {
			while (niov != 0 && iovoff == iov->iov_len) {
				iov++;
				niov--;
				iovoff = 0;
			}
			KASSERT(niov != 0);
			n = MIN(payload, MIN(PAGE_SIZE - pageoff,
			    iov->iov_len - iovoff));
			uvm_pc_window_kva(w, i, pageoff,
			    (char *)iov->iov_base + iovoff, n, 1);
			iovoff += n;
			pageoff += n;
			payload -= n;
		}
		if (pageoff < PAGE_SIZE)
			uvm_pc_window_clear(w, i, pageoff,
			    PAGE_SIZE - pageoff);
	}

	KASSERT(prefix == 0 && payload == 0);
	rw_enter(w->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->pg_filemap == NULL &&
		    (pg->pg_flags & PG_DIRTYCHARGED) == 0);
		KASSERT(pg->pg_flags & (PG_FAKE | PG_CLEAN));
		if (pg->pg_flags & PG_FAKE) {
			atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
		}
	}
	return 1;
}

void
uvm_pc_window_zero(struct uvm_pc_window *w, voff_t off, size_t len)
{
	size_t pageoff, n;
	int i;

	uvm_pc_window_bounds(w, off, len);
	KASSERT(w->uw_flags & UVM_PC_WRITE);
#ifdef DIAGNOSTIC
	/* Only write rollback and EOF growth call this operation. */
	if (len != 0)
		uvm_pc_assert_logical_write(w->uw_vp);
#endif
	while (len != 0) {
		i = atop(off - w->uw_start);
		pageoff = off & PAGE_MASK;
		n = MIN(len, PAGE_SIZE - pageoff);
		uvm_pc_window_clear(w, i, pageoff, n);
		off += n;
		len -= n;
	}
}

/*
 * A new page contains no old file data. Keep the caller's cursor unchanged
 * until every byte has been copied. putrange discards an incomplete page.
 */
static int
uvm_pc_window_replace(struct uvm_pc_window *w, int i, struct uio *uio)
{
	struct uio source = *uio;
	struct iovec piece, *iov = uio->uio_iov;
	struct vm_page *pg = w->uw_pages[i];
	size_t left, n;
	int niov = uio->uio_iovcnt, error;

	KASSERT((w->uw_flags & UVM_PC_FULLWRITE) &&
	    (pg->pg_flags & (PG_BUSY | PG_FAKE)) == (PG_BUSY | PG_FAKE));
	KASSERT(uio->uio_rw == UIO_WRITE &&
	    (uio->uio_offset & PAGE_MASK) == 0 && uio->uio_resid >= PAGE_SIZE);

	for (left = PAGE_SIZE; left != 0; left -= n) {
		while (niov != 0 && iov->iov_len == 0) {
			iov++;
			niov--;
		}
		if (niov == 0)
			return EINVAL;
		piece = *iov;
		source.uio_iov = &piece;
		source.uio_iovcnt = 1;
		n = MIN(left, piece.iov_len);
		error = uvm_pc_copy_uio(&pg, 1, PAGE_SIZE - left,
		    &source, n);
		if (error != 0)
			return error;
		iov++;
		niov--;
	}

	rw_enter(w->uw_uobj->vmobjlock, RW_WRITE);
	atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
	rw_exit(w->uw_uobj->vmobjlock);

	left = PAGE_SIZE;
	while (left != 0) {
		iov = uio->uio_iov;
		if (iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
			continue;
		}
		n = MIN(left, iov->iov_len);
		iov->iov_base = (char *)iov->iov_base + n;
		iov->iov_len -= n;
		uio->uio_offset += n;
		uio->uio_resid -= n;
		left -= n;
	}
	return 0;
}

static int
uvm_pc_window_move_full(struct uvm_pc_window *w, struct uio *uio,
    size_t len)
{
	size_t n;
	int i, j, error;

	KASSERT(uio->uio_rw == UIO_WRITE &&
	    (uio->uio_offset & PAGE_MASK) == 0 && (len & PAGE_MASK) == 0);
	while (len != 0) {
		i = atop(uio->uio_offset - w->uw_start);
		if (w->uw_pages[i]->pg_flags & PG_FAKE) {
			n = PAGE_SIZE;
			error = uvm_pc_window_replace(w, i, uio);
			if (error == EFAULT && uio->uio_segflg == UIO_USERSPACE)
				return UVM_PC_RETRYFULL;
		} else {
			for (j = i + 1; j < w->uw_npages; j++)
				if (w->uw_pages[j]->pg_flags & PG_FAKE)
					break;
			n = MIN(len, ptoa(j - i));
			error = uvm_pc_copy_uio(&w->uw_pages[i], j - i,
			    0, uio, n);
		}
		if (error != 0)
			return error;
		len -= n;
	}
	return 0;
}

/*
 * The copy cannot fault while file pages are busy. A user fault may have
 * changed a valid page without completing its piece. Record that page as
 * dirty before putrange releases it, even when the uio did not advance.
 * A new page stays fake until its complete replacement has been copied.
 */
int
uvm_pc_window_move(struct uvm_pc_window *w, struct uio *uio, size_t len)
{
	voff_t start = uio->uio_offset;
	size_t before = uio->uio_resid, copied;
	int i, last, error;

	KASSERT(len <= uio->uio_resid);
	KASSERT(uio->uio_rw != UIO_WRITE || (w->uw_flags & UVM_PC_WRITE));

	uvm_pc_window_bounds(w, start, len);
	if (len == 0)
		return 0;

#ifdef DIAGNOSTIC
	if (uio->uio_rw == UIO_WRITE)
		uvm_pc_assert_logical_write(w->uw_vp);
#endif

	if (w->uw_flags & UVM_PC_FULLWRITE)
		error = uvm_pc_window_move_full(w, uio, len);
	else
		error = uvm_pc_copy_uio(w->uw_pages, w->uw_npages,
		    start - w->uw_start, uio, len);

	copied = before - uio->uio_resid;
	uvm_pc_window_access(w, start, copied);
	if (uio->uio_rw == UIO_WRITE && (copied != 0 || error == EFAULT)) {
		last = atop(start - w->uw_start + copied - (error != EFAULT));
		for (i = atop(start - w->uw_start); i <= last; i++)
			if (!(w->uw_pages[i]->pg_flags & PG_FAKE))
				w->uw_modified[i] = 1;
	}

	if (uio->uio_segflg == UIO_USERSPACE && uio->uio_rw == UIO_WRITE) {
		if (error == EFAULT)
			return UVM_PC_RETRYUSER;
		if (error == EBUSY)
			return UVM_PC_RETRYCOPY;
	}
	return error;
}

/*
 * Initialize an allocated part of a busy hole. A failed copy piece can have
 * changed bytes without crediting them, so clear from the completed prefix
 * through the end of this range. Other pages in the window stay unchanged.
 * No source fault is resolved here.
 * NULL input initializes an allocation installed before an allocator error.
 * This operation changes only bytes and the window's access record. The caller
 * must publish the initialized flags, backing and dirty charges before release,
 * including when a copy error leaves an initialized zero suffix.
 */
int
uvm_pc_window_initialize_data(struct uvm_pc_window *w, off_t first,
    size_t size, struct uio *uio, size_t len)
{
	voff_t start = first;
	size_t before, copied = 0;
	int error = 0;

	KASSERT((w->uw_flags & (UVM_PC_WRITE | UVM_PC_OVERWRITE)) ==
	    (UVM_PC_WRITE | UVM_PC_OVERWRITE));
	KASSERT(first >= 0 && (first & PAGE_MASK) == 0 &&
	    size != 0 && (size & PAGE_MASK) == 0);
	uvm_pc_window_bounds(w, first, size);

	if (uio != NULL) {
		KASSERT(uio->uio_rw == UIO_WRITE && len <= uio->uio_resid);
		KASSERT(uio->uio_offset >= first &&
		    (voff_t)(uio->uio_offset - first) <= size &&
		    len <= size - (uio->uio_offset - first));

		start = uio->uio_offset;
		before = uio->uio_resid;
		uvm_pc_assert_logical_write(w->uw_vp);
		if (len != 0)
			error = uvm_pc_copy_uio(w->uw_pages, w->uw_npages,
			    start - w->uw_start, uio, len);
		copied = before - uio->uio_resid;
	} else
		KASSERT(len == 0);

	uvm_pc_window_zero(w, first, start - first);
	uvm_pc_window_zero(w, start + copied,
	    size - (start - first) - copied);
	uvm_pc_window_access(w, start, copied);

	if (uio != NULL && uio->uio_segflg == UIO_USERSPACE) {
		if (error == EFAULT)
			return UVM_PC_RETRYUSER;
		if (error == EBUSY)
			return UVM_PC_RETRYCOPY;
	}
	return error;
}

/* The bytes are complete, including the zero suffix of a failed copy. */
static void
uvm_pc_window_initialized(struct uvm_pc_window *w, off_t first, size_t size)
{
	struct vm_page *pg;
	int i, firstpg, endpg;

	KASSERT(rw_write_held(w->uw_uobj->vmobjlock));
	KASSERT(first >= 0 && (first & PAGE_MASK) == 0 &&
	    size != 0 && (size & PAGE_MASK) == 0);
	uvm_pc_window_bounds(w, first, size);
	firstpg = atop((voff_t)first - w->uw_start);
	endpg = firstpg + atop(size);

	for (i = firstpg; i < endpg; i++) {
		pg = w->uw_pages[i];
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->pg_filemap == NULL &&
		    (pg->pg_flags & PG_DIRTYCHARGED) == 0);
		KASSERT(pg->pg_flags & (PG_FAKE | PG_CLEAN));

		atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
		atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
	}
}

int
uvm_pc_window_initialize(struct uvm_pc_window *w, off_t first, size_t size,
    struct uio *uio, size_t len)
{
	int error;

	error = uvm_pc_window_initialize_data(w, first, size, uio, len);
	rw_enter(w->uw_uobj->vmobjlock, RW_WRITE);
	uvm_pc_window_initialized(w, first, size);
	rw_exit(w->uw_uobj->vmobjlock);
	return error;
}

/*
 * A strict EOF allocation has complete bytes and an inode covering newsize.
 * Keep the object locked through the caller's map installation and dirty
 * charge. The existing window retains its reference, u_nio and busy pages.
 */
void
uvm_pc_window_initialize_grow(struct uvm_pc_window *w, off_t first,
    size_t size, off_t newsize)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)w->uw_uobj;
	struct vnode *vp __unused = w->uw_vp;

	KASSERT(rw_write_held(w->uw_uobj->vmobjlock));
	KASSERT(uvn == vnode_uvm(vp) && uvn->u_vnode == vp);
	KASSERT((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC)) ==
	    (UVM_VNODE_VALID | UVM_VNODE_PC));
	KASSERT(vn_pageio_mode(vp) == VNODE_PAGEIO_PHYSICAL);
	KASSERT(w->uw_uobj->uo_refs != 0 && uvn->u_nio != 0);
	KASSERT(uvn->u_size == first && newsize > first &&
	    (voff_t)(newsize - first) <= size);
#ifdef DIAGNOSTIC
	if (!vn_is_backing_file(vp))
		VN_IO_ASSERT_EXCLUSIVE(vp);
#endif

	uvm_pc_window_initialized(w, first, size);
	uvn->u_size = newsize;
}

/*
 * The caller has filled the old EOF prefix of a missing first page. Every
 * other byte belongs to the append or its final page's padding. Clear any
 * uncredited stores before releasing the pages after a failed copy.
 */
int
uvm_pc_window_append(struct uvm_pc_window *w, struct uio *uio, size_t len)
{
	struct vm_page *pg;
	voff_t start = uio->uio_offset;
	size_t before = uio->uio_resid, copied;
	int i, error;

	KASSERT((w->uw_flags & (UVM_PC_WRITE | UVM_PC_OVERWRITE)) ==
	    (UVM_PC_WRITE | UVM_PC_OVERWRITE));
	KASSERT(uio->uio_rw == UIO_WRITE && len != 0 && len <= before);
	KASSERT(trunc_page(start) == w->uw_start &&
	    round_page(start + len) == w->uw_start + w->uw_len);
	uvm_pc_window_bounds(w, start, len);
	uvm_pc_assert_logical_write(w->uw_vp);

	error = uvm_pc_copy_uio(w->uw_pages, w->uw_npages,
	    start - w->uw_start, uio, len);
	copied = before - uio->uio_resid;
	uvm_pc_window_zero(w, start + copied,
	    w->uw_len - (start - w->uw_start) - copied);
	uvm_pc_window_access(w, start, copied);

	rw_enter(w->uw_uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) == PG_BUSY);
		KASSERT(pg->pg_filemap != NULL);

		atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
		atomic_setbits_int(&pg->pg_flags, PG_INITINMEM);
		w->uw_modified[i] = 1;
	}
	rw_exit(w->uw_uobj->vmobjlock);

	if (uio->uio_segflg == UIO_USERSPACE) {
		if (error == EFAULT)
			return UVM_PC_RETRYUSER;
		if (error == EBUSY)
			return UVM_PC_RETRYCOPY;
	}
	return error;
}

/*
 * One object-tree lookup followed by successors holds a bounded resident
 * prefix. The object lock protects identity while acquiring frame references.
 * It is released before copying, and every reference leaves before a fault.
 */
static int
uvm_pc_read_hold_range(struct uvm_object *uobj, voff_t start,
    struct vm_page **pages, int npages)
{
	struct vm_page *pg;
	int i;

	KASSERT(rw_lock_held(uobj->vmobjlock));
	KASSERT(npages > 0 && npages <= PMAP_COPY_MAXPAGES);
	pg = uvm_pagelookup(uobj, start);
	for (i = 0; i < npages; i++, start += PAGE_SIZE) {
		if (pg == NULL || pg->offset != start ||
		    (pg->pg_flags & (PG_TABLED | PG_FILECACHE | PG_BUSY |
		    PG_FAKE | PG_RELEASED)) != (PG_TABLED | PG_FILECACHE) ||
		    !uvm_pageclaim(pg))
			break;
		pages[i] = pg;
		pg = RBT_NEXT(uvm_objtree, pg);
	}
	return i;
}

/*
 * SMR protects only the Patricia branches. Claim the physical lifetime before
 * trusting a permanent page record, then validate its object, offset and state.
 * Removal may proceed after validation, but cannot reuse the held
 * frame. A failed claim and every rejected prefix are released outside SMR.
 * The caller's checked EOF and I/O sequence cover concurrent file changes.
 */
static int
uvm_pc_read_hold_smr(struct uvm_vnode *uvn, voff_t start,
    struct vm_page **pages, int npages)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct vm_page *pg, *failed = NULL;
	u_int flags, required = UVM_VNODE_VALID | UVM_VNODE_PC;
	u_int blocked = UVM_VNODE_BLOCKED | UVM_VNODE_RESIZING |
	    UVM_VNODE_WRITING;
	int i = 0, retained;

	CTASSERT(PMAP_COPY_MAXPAGES <= UVM_PAGE_SMR_MAXPAGES);
	KASSERT(uvm_pc_read_mpsafe());
	KASSERT(npages > 0 && npages <= PMAP_COPY_MAXPAGES);

	if (!READ_ONCE(uvn->u_memt_smr.enabled))
		return 0;

	smr_read_enter();
	if ((READ_ONCE(uvn->u_flags) & (required | blocked)) != required)
		goto out;
	if (npages == 1)
		pages[0] = uvm_page_smr_lookup(uobj, start);
	else
		uvm_page_smr_lookup_range(uobj, start, npages, pages);

	for (i = 0; i < npages; i++, start += PAGE_SIZE) {
		pg = pages[i];
		if (pg == NULL)
			break;
		if (!uvm_pageclaim(pg))
			break;
		flags = atomic_load_int(&pg->pg_flags);
		membar_consumer();
		if (READ_ONCE(pg->uobject) != uobj ||
		    READ_ONCE(pg->offset) != start ||
		    (flags & (PG_TABLED | PG_FILECACHE | PG_BUSY |
		    PG_FAKE | PG_RELEASED)) != (PG_TABLED | PG_FILECACHE)) {
			failed = pg;
			break;
		}
	}

out:
	retained = i;
	membar_consumer();
	if ((READ_ONCE(uvn->u_flags) & (required | blocked)) != required)
		retained = 0;
	smr_read_leave();

	if (failed != NULL)
		uvm_pageunclaim(failed, 0);
	while (i > retained)
		uvm_pageunclaim(pages[--i], 0);
	return retained;
}

/*
 * The caller retains the vnode and supplies a checked EOF. Without the
 * shared I/O lock, it must validate the copy against v_ioseq and the pmap
 * must support MP-safe frame claims. This path needs no object-tree
 * lookup or rwlock operation. Other ports retain the shared I/O lock and
 * kernel lock while acquiring the cached pages from the object tree.
 */
int
uvm_pc_read_resident(struct vnode *vp, struct uio *uio, size_t len,
    off_t size)
{
	struct uvm_vnode *uvn;
	struct uvm_object *uobj;
	struct vm_page *pages[PMAP_COPY_MAXPAGES];
	voff_t start;
	size_t n, pageoff, copied, before, initial = uio->uio_resid;
	u_int required = UVM_VNODE_VALID | UVM_VNODE_PC;
	int i, npages, retained, missing, error = 0, held = 0;
	int fast = uvm_pc_read_mpsafe();

	if (uio->uio_rw != UIO_READ || uio->uio_offset < 0 || len == 0 ||
	    len > uio->uio_resid ||
	    (u_int64_t)len > LLONG_MAX - (u_int64_t)uio->uio_offset)
		return EINVAL;
	if (size < 0 || len > (u_int64_t)size ||
	    uio->uio_offset > size - (off_t)len)
		return EAGAIN;

	if (!fast) {
		held = vfs_kernel_enter();
		KASSERT(rw_lock_held(&vp->v_iolock));
	}

	uvn = vnode_uvm(vp);
	if (uvn == NULL) {
		error = EAGAIN;
		goto out;
	}

	uobj = &uvn->u_obj;
	while (len != 0) {
		start = trunc_page((voff_t)uio->uio_offset);
		pageoff = uio->uio_offset & PAGE_MASK;
		n = MIN(len, ptoa(PMAP_COPY_MAXPAGES) - pageoff);
		npages = atop(round_page(n + pageoff));
		if (fast)
			retained = uvm_pc_read_hold_smr(uvn, start,
			    pages, npages);
		else {
			if (rw_enter(uobj->vmobjlock, RW_READ | RW_NOSLEEP) != 0)
				goto miss;
			retained = 0;
			if ((uvn->u_flags & (required | UVM_VNODE_BLOCKED |
			    UVM_VNODE_RESIZING | UVM_VNODE_WRITING)) == required &&
			    start + pageoff + n <= uvn->u_size)
				retained = uvm_pc_read_hold_range(uobj, start,
				    pages, npages);
			rw_exit(uobj->vmobjlock);
		}
		if (retained == 0)
			goto miss;
		missing = retained < npages;
		npages = retained;
		n = MIN(n, ptoa(npages) - pageoff);
		before = uio->uio_resid;
		error = uvm_pc_copy_uio(pages, npages, pageoff, uio, n);
		copied = before - uio->uio_resid;
		for (i = 0; i < npages; i++)
			uvm_pageunclaim(pages[i], copied != 0 &&
			    ptoa(i) < pageoff + copied);
		if (error == EFAULT || error == EBUSY)
			goto miss;
		if (error != 0)
			goto out;
		if (missing)
			goto out;
		len -= copied;
	}
	goto out;

miss:
	error = uio->uio_resid == initial ? EAGAIN : 0;

out:
	if (held)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Check cached logical attributes under shared v_iolock. Refresh stale
 * attributes with the lock held exclusively before downgrading. Cache
 * fills retain the caller's credential. Only frame references cross the
 * vnode unlock. None survives a destination fault, including a write
 * fault on a mapping of this file. Repeated user faults copy through a
 * private buffer so the destination can fault without retaining source pages.
 */
int
uvm_pc_read_move(struct vnode *vp, struct uio *uio, size_t len,
    struct ucred *cred)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct uvm_pc_window w;
	struct vm_page *pages[PMAP_COPY_MAXPAGES];
	void *buffer = NULL;
	voff_t start;
	off_t faultoff = -1;
	size_t n, pageoff, remaining = len, before, copied;
	u_int required = UVM_VNODE_VALID | UVM_VNODE_PC;
	int i, npages, retained, error = 0, puterror, held, single = 0;
	int kernel = 0;

	KASSERT(rw_lock_held(&vp->v_iolock));
	KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);

	if (uio->uio_rw != UIO_READ || uio->uio_offset < 0 || len == 0 ||
	    len > uio->uio_resid || len > MAXBSIZE ||
	    (u_int64_t)uio->uio_offset > LLONG_MAX - PAGE_MASK - len ||
	    round_page((voff_t)uio->uio_offset + len) -
	    trunc_page((voff_t)uio->uio_offset) > MAXBSIZE ||
	    !uvm_pc_enabled(vp) || cred == NULL)
		return EINVAL;
	if (!uvm_pc_read_mpsafe())
		kernel = vfs_kernel_enter();

	uobj = uvn_attach(vp, PROT_READ);
	if (uobj == NULL) {
		error = EIO;
		goto out;
	}
	uvn = (struct uvm_vnode *)uobj;

	while (remaining != 0) {
		start = trunc_page((voff_t)uio->uio_offset);
		pageoff = uio->uio_offset & PAGE_MASK;
		n = MIN(remaining, (single ? PAGE_SIZE :
		    ptoa(PMAP_COPY_MAXPAGES)) - pageoff);
		if (buffer != NULL) {
			while (uio->uio_iovcnt > 0 &&
			    uio->uio_iov->iov_len == 0) {
				uio->uio_iov++;
				uio->uio_iovcnt--;
			}
			if (uio->uio_iovcnt <= 0) {
				error = EINVAL;
				break;
			}
			n = MIN(n, uio->uio_iov->iov_len);
			n = MIN(n, PAGE_SIZE -
			    ((vaddr_t)uio->uio_iov->iov_base & PAGE_MASK));
		}
		npages = atop(round_page(n + pageoff));
		rw_enter(uobj->vmobjlock, RW_READ);
		if ((uvn->u_flags & (required | UVM_VNODE_BLOCKED |
		    UVM_VNODE_RESIZING | UVM_VNODE_WRITING)) != required ||
		    start + pageoff + n > uvn->u_size) {
			rw_exit(uobj->vmobjlock);
			error = EIO;
			break;
		}
		retained = uvm_pc_read_hold_range(uobj, start, pages, npages);
		rw_exit(uobj->vmobjlock);
		if (retained == 0) {
			held = vn_logical_mpsafe(vp->v_op) ? 0 :
			    vfs_kernel_enter();
			vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
			error = uvm_pc_getrange_cred(vp, uio->uio_offset, n,
			    UVM_PC_READONLY, cred, &w);
			if (error == 0) {
				rw_enter(uobj->vmobjlock, RW_READ);
				for (i = 0; i < w.uw_npages; i++) {
					KASSERT(w.uw_uobj == uobj &&
					    (w.uw_pages[i]->pg_flags & PG_BUSY));
					if (!uvm_pageclaim(w.uw_pages[i]))
						break;
					pages[i] = w.uw_pages[i];
				}
				retained = i;
				rw_exit(uobj->vmobjlock);
				puterror = uvm_pc_putrange(&w, 0);
				if (retained != npages || puterror != 0)
					error = puterror != 0 ? puterror : EIO;
			}
			VOP_UNLOCK(vp);
			if (held)
				KERNEL_UNLOCK();
			if (error != 0) {
				for (i = 0; i < retained; i++)
					uvm_pageunclaim(pages[i], 0);
				if (retained == 0 && !single &&
				    n > PAGE_SIZE - pageoff) {
					single = 1;
					continue;
				}
				break;
			}
		}
		npages = retained;
		n = MIN(n, ptoa(npages) - pageoff);
		before = uio->uio_resid;
		if (buffer != NULL) {
			error = pmap_copy_pages(pages, npages, pageoff,
			    buffer, n, 0, &copied);
			KASSERT(copied <= n && (error != 0 || copied == n));
		} else {
			error = uvm_pc_copy_uio(pages, npages, pageoff, uio, n);
			copied = before - uio->uio_resid;
		}
		for (i = 0; i < npages; i++)
			uvm_pageunclaim(pages[i], copied != 0 &&
			    ptoa(i) < pageoff + copied);
		if (buffer != NULL) {
			if (error == 0)
				error = uiomove(buffer, copied, uio);
			copied = before - uio->uio_resid;
		}
		remaining -= copied;
		if (error == EFAULT && buffer == NULL &&
		    uio->uio_segflg == UIO_USERSPACE) {
			if (faultoff != uio->uio_offset) {
				faultoff = uio->uio_offset;
				error = uvm_pc_user_fault(uio);
			} else {
				held = vfs_kernel_enter();
				buffer = malloc(PAGE_SIZE, M_TEMP, M_WAITOK);
				if (held)
					KERNEL_UNLOCK();
				single = 1;
				error = 0;
			}
		} else if (error == EBUSY)
			error = uvm_pc_copy_wait(0);
		if (error != 0)
			break;
	}

	uobj->pgops->pgo_detach(uobj);
out:
	if (buffer != NULL) {
		held = vfs_kernel_enter();
		free(buffer, M_TEMP, PAGE_SIZE);
		if (held)
			KERNEL_UNLOCK();
	}
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Kernel source vectors must be valid before allocation or a dirty-page charge.
 */
int
uvm_pc_kernel_input(const struct uio *uio, size_t len)
{
	size_t left = len, n;
	int i;

	if (uio == NULL || uio->uio_rw != UIO_WRITE ||
	    uio->uio_segflg != UIO_SYSSPACE || len > uio->uio_resid ||
	    uio->uio_iovcnt <= 0 || uio->uio_iovcnt > IOV_MAX)
		return 0;
	for (i = 0; i < uio->uio_iovcnt && left != 0; i++) {
		n = MIN(left, uio->uio_iov[i].iov_len);
		if (n != 0 && uio->uio_iov[i].iov_base == NULL)
			return 0;
		left -= n;
	}
	return left == 0;
}

/*
 * An active write must match the VM object returned by write_begin(), this
 * thread and the reserved write range.
 */
static int
uvm_pc_write_valid_locked(struct vnode *vp, struct uvm_vnode *uvn,
    struct uvm_object *token, off_t end)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));

	if (!(uvn->u_flags & UVM_VNODE_WRITING))
		return token == NULL;
	return token == &uvn->u_obj && uvn->u_obj.uo_refs > 0 &&
	    uvn->u_vnode == vp && vp->v_ioproc == curproc &&
	    (vp->v_writeflags & VN_IO_WRITE_ACTIVE) &&
	    rw_write_held(&vp->v_iolock) &&
	    (voff_t)end <= uvn->u_write_end;
}

/* Dirty initialized pages stay busy until both size values are published. */
static void
uvm_pc_append_release(struct uvm_pc_append *a, int accepted)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)a->ua_uobj;
	u_char accessed[UVM_PC_IO_MAXPAGES];
	int i;

	KASSERT(rw_write_held(a->ua_uobj->vmobjlock));
	KASSERT(uvn->u_flags & UVM_VNODE_WRITING);
	KASSERT(uvn->u_write_first == trunc_page(a->ua_oldsize));
	KASSERT(uvn->u_write_end == round_page(a->ua_newsize));
	KASSERT(uvn->u_size == (accepted ? a->ua_newsize : a->ua_oldsize));
	KASSERT(uvn->u_dirty_pages >= (u_int)a->ua_npages);
	for (i = 0; i < a->ua_npages; i++) {
		KASSERT((a->ua_pages[i]->pg_flags & (PG_BUSY | PG_FAKE |
		    PG_RELEASED | PG_DIRTYCHARGED | PG_INITINMEM)) ==
		    (PG_BUSY | PG_DIRTYCHARGED | PG_INITINMEM));
		accessed[i] = accepted;
	}
	uvm_pagecache_batch(a->ua_pages, accessed, a->ua_npages);
	for (i = 0; i < a->ua_npages; i++)
		uvm_pc_unbusy(a->ua_pages[i], 0);
	uvn->u_flags &= ~UVM_VNODE_WRITING;
	uvn->u_write_first = uvn->u_write_end = 0;
	uvn->u_write_serial++;
	if (uvn->u_faultwait != 0)
		wakeup(&uvn->u_faultwait);
	uvm_vnp_wire_activity(0);
}

/*
 * A whole strict append only changes existing resident backing. Its caller
 * rejects source aliases before taking the vnode lock. A nofault copy error
 * rolls back every attempted byte and restores the original single vector.
 * The exclusive vnode and I/O locks keep this persistent object associated.
 */
int
uvm_pc_append_resident(struct vnode *vp, struct uio *uio, size_t len,
    off_t allocated_end, struct uvm_pc_append *a, int *errorp)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page *pages[UVM_PC_IO_MAXPAGES], *pg;
	struct uvm_pc_map *map;
	struct uio saved;
	struct iovec iov;
	voff_t start, end, pos, zero;
	size_t span, cleared;
	int i, npages, error, clearerror;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);
	CTASSERT(UVM_PC_IO_MAXPAGES <= PMAP_COPY_MAXPAGES);

	memset(a, 0, sizeof(*a));
	if (!uvm_pc_write_mpsafe() || !uvm_pc_enabled(vp) ||
	    uio->uio_rw != UIO_WRITE || uio->uio_segflg != UIO_USERSPACE ||
	    uio->uio_procp != curproc || uio->uio_iovcnt != 1 ||
	    uio->uio_offset < 0 || len == 0 || len > MAXBSIZE ||
	    len != uio->uio_resid || uio->uio_iov->iov_len < len ||
	    (u_int64_t)uio->uio_offset > LLONG_MAX - PAGE_MASK - len)
		return 0;
	start = trunc_page((voff_t)uio->uio_offset);
	end = uio->uio_offset + len;
	span = round_page(end) - start;
	if (allocated_end < 0 || end > (voff_t)allocated_end ||
	    span > MAXBSIZE)
		return 0;
	npages = atop(span);
	uvn = vnode_uvm(vp);
	if (uvn == NULL)
		return 0;
	uobj = &uvn->u_obj;
	if (rw_enter(uobj->vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		return 0;
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_CANPERSIST | UVM_VNODE_WRITING | UVM_VNODE_BLOCKED |
	    UVM_VNODE_RESIZING | UVM_VNODE_WRITEIMAGE)) !=
	    (UVM_VNODE_VALID | UVM_VNODE_PC | UVM_VNODE_CANPERSIST) ||
	    uvn->u_io_class != UVM_PC_IO_PHYSICAL ||
	    uvn->u_wb_devvp == NULL || uvn->u_vnode != vp ||
	    (voff_t)uio->uio_offset != uvn->u_size ||
	    uvn->u_wiring != 0 || uvn->u_faultwait != 0 ||
	    vp->v_ioproc != curproc ||
	    !(vp->v_writeflags & VN_IO_WRITE_ACTIVE))
		goto miss;
	if (uvn->u_write_prepared == 0 &&
	    !bio_provider_matches(vp->v_mount->mnt_io_provider,
	    uvn->u_wb_devvp))
		goto miss;

	pg = uvm_pagelookup(uobj, start);
	for (i = 0, pos = start; i < npages; i++, pos += PAGE_SIZE) {
		if (pg == NULL || pg->offset != pos || pg->wire_count != 0 ||
		    (pg->pg_flags & (PG_BUSY | PG_FAKE | PG_RELEASED |
		    PG_WRITEIMAGE | PG_FILECACHE)) != PG_FILECACHE)
			goto miss;
		map = pg->pg_filemap;
		if (map == NULL || map->um_kind != UVM_PC_BACKING_PHYSICAL ||
		    map->um_devvp != uvn->u_wb_devvp ||
		    map->um_class != UVM_PC_IO_PHYSICAL ||
		    map->um_nsegs != 1 || map->um_segs[0].us_block < 0 ||
		    map->um_segs[0].us_offset != 0 ||
		    map->um_segs[0].us_len !=
		    MIN(PAGE_SIZE, (voff_t)allocated_end - pos))
			goto miss;
		pages[i] = pg;
		pg = RBT_NEXT(uvm_objtree, pg);
	}

	a->ua_vp = vp;
	a->ua_uobj = uobj;
	a->ua_oldsize = uio->uio_offset;
	a->ua_newsize = end;
	a->ua_npages = npages;
	uvn->u_write_first = start;
	uvn->u_write_end = round_page(end);
	uvn->u_flags |= UVM_VNODE_WRITING;
	uvm_vnp_wire_activity(1);
	for (i = 0; i < npages; i++) {
		pg = a->ua_pages[i] = pages[i];
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_wholeappend");
		if (uvm_pc_page_unmap(pg) != 0)
			panic("upc whole append: wired after validation");
	}
	if (uvn->u_write_prepared == 0)
		uvn->u_write_prepared = 1;
	uvm_pc_writeable(uvn);
	saved = *uio;
	iov = *uio->uio_iov;
	error = uvm_pc_copy_uio(pages, npages, saved.uio_offset - start,
	    uio, len);
	zero = error == 0 ? end : a->ua_oldsize;
	if (zero != round_page(end)) {
		i = atop(zero - start);
		clearerror = pmap_copy_pages(pages + i, npages - i,
		    zero & PAGE_MASK, NULL, round_page(end) - zero,
		    PMAP_COPY_TO_PAGE, &cleared);
		if (clearerror != 0 || cleared != round_page(end) - zero)
			panic("upc append zero: %d", clearerror);
	}
	if (error != 0) {
		*uio = saved;
		*uio->uio_iov = iov;
	}
	for (i = 0; i < npages; i++) {
		atomic_setbits_int(&pages[i]->pg_flags, PG_INITINMEM);
		atomic_clearbits_int(&pages[i]->pg_flags, PG_CLEAN);
	}
	/*
	 * The dirty charge protects prepared state and write-list membership
	 * while the inode size changes. The cleaner skips these busy pages.
	 */
	uvm_pc_dirty_enter_batch(uobj, pages, npages);
	if (error != 0)
		uvm_pc_append_release(a, 0);
	rw_exit(uobj->vmobjlock);
	if (error != 0)
		memset(a, 0, sizeof(*a));
	if (error == EFAULT)
		error = UVM_PC_RETRYUSER;
	else if (error == EBUSY)
		error = UVM_PC_RETRYCOPY;
	*errorp = error;
	return 1;

miss:
	rw_exit(uobj->vmobjlock);
	return 0;
}

/* The inode has grown while the vnode, I/O lock and busy pages stayed held. */
void
uvm_pc_append_finish(struct uvm_pc_append *a)
{
	struct uvm_object *uobj = a->ua_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;

	KASSERT(VOP_ISLOCKED(a->ua_vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(a->ua_vp);
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_vnode == a->ua_vp && uvn->u_size == a->ua_oldsize);
	KASSERT(a->ua_newsize > a->ua_oldsize);
	uvn->u_size = a->ua_newsize;
	uvm_pc_append_release(a, 1);
	rw_exit(uobj->vmobjlock);
	memset(a, 0, sizeof(*a));
}

/*
 * A strict EOF append can reuse initialized resident padding and its maps.
 * The filesystem bounds the append by the existing allocation. Validate the
 * complete range and the saved WRITE_BEGIN object before making any page
 * busy. A miss changes no page or reference and needs no putrange().
 */
int
uvm_pc_getrange_append_resident(struct vnode *vp, struct uio *uio,
    size_t len, off_t allocated_end, struct uvm_object *token,
    struct uvm_pc_window *w)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page *pages[UVM_PC_IO_MAXPAGES], *pg;
	struct uvm_pc_map *map;
	voff_t start, end, pos;
	size_t span;
	int i, npages;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);

	memset(w, 0, sizeof(*w));
	if (token == NULL || !uvm_pc_write_mpsafe() || !uvm_pc_enabled(vp) ||
	    uio->uio_rw != UIO_WRITE || uio->uio_offset < 0 || len == 0 ||
	    len > MAXBSIZE || len > uio->uio_resid ||
	    (u_int64_t)uio->uio_offset > LLONG_MAX - PAGE_MASK - len ||
	    (uio->uio_segflg != UIO_USERSPACE &&
	    uio->uio_segflg != UIO_SYSSPACE))
		return 0;
	if (uio->uio_segflg == UIO_SYSSPACE &&
	    !uvm_pc_kernel_input(uio, len))
		return 0;

	start = trunc_page((voff_t)uio->uio_offset);
	end = uio->uio_offset + len;
	span = round_page(end) - start;
	if (allocated_end < 0 || end > (voff_t)allocated_end ||
	    span > MAXBSIZE)
		return 0;
	npages = atop(span);
	uvn = vnode_uvm(vp);
	if (uvn == NULL || token != &uvn->u_obj)
		return 0;

	uobj = &uvn->u_obj;
	if (rw_enter(uobj->vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		return 0;
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_CANPERSIST | UVM_VNODE_WRITING | UVM_VNODE_BLOCKED |
	    UVM_VNODE_RESIZING | UVM_VNODE_WRITEIMAGE)) !=
	    (UVM_VNODE_VALID | UVM_VNODE_PC | UVM_VNODE_CANPERSIST |
	    UVM_VNODE_WRITING) ||
	    uvn->u_io_class != UVM_PC_IO_PHYSICAL ||
	    uvn->u_wb_devvp == NULL || (voff_t)uio->uio_offset != uvn->u_size ||
	    start < uvn->u_write_first ||
	    uvn->u_wiring != 0 || uvn->u_faultwait != 0 ||
	    !uvm_pc_write_valid_locked(vp, uvn, token, end))
		goto miss;
	if (uvn->u_write_prepared == 0 &&
	    !bio_provider_matches(vp->v_mount->mnt_io_provider,
	    uvn->u_wb_devvp))
		goto miss;

	pg = uvm_pagelookup(uobj, start);
	for (i = 0, pos = start; i < npages; i++, pos += PAGE_SIZE) {
		if (pg == NULL || pg->offset != pos || pg->wire_count != 0 ||
		    (pg->pg_flags & (PG_BUSY | PG_FAKE | PG_RELEASED |
		    PG_WRITEIMAGE | PG_FILECACHE)) != PG_FILECACHE)
			goto miss;
		map = pg->pg_filemap;
		if (map == NULL || map->um_kind != UVM_PC_BACKING_PHYSICAL ||
		    map->um_devvp != uvn->u_wb_devvp ||
		    map->um_class != UVM_PC_IO_PHYSICAL ||
		    map->um_nsegs != 1 ||
		    map->um_segs[0].us_block < 0 ||
		    map->um_segs[0].us_offset != 0 ||
		    map->um_segs[0].us_len !=
		    MIN(PAGE_SIZE, (voff_t)allocated_end - pos))
			goto miss;
		pages[i] = pg;
		pg = RBT_NEXT(uvm_objtree, pg);
	}

	/*
	 * WRITE_BEGIN already holds the reference which keeps the vnode live.
	 */
	atomic_inc_int(&uobj->uo_refs);
	uvn->u_nio++;
	w->uw_vp = vp;
	w->uw_uobj = uobj;
	w->uw_start = start;
	w->uw_len = span;
	w->uw_npages = npages;
	w->uw_flags = UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_OVERWRITE |
	    UVM_PC_APPEND;
	for (i = 0; i < npages; i++) {
		pg = w->uw_pages[i] = pages[i];
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_resappend");
		if (uvm_pc_page_unmap(pg) != 0)
			panic("upc resident append: wired after validation");
	}
	if (uvn->u_write_prepared == 0)
		uvn->u_write_prepared = 1;
	uvm_pc_writeable(uvn);
	rw_exit(uobj->vmobjlock);
	return 1;

miss:
	rw_exit(uobj->vmobjlock);
	return 0;
}

/*
 * Check the entire resident destination before making any page busy. The
 * object lock keeps maps and page identities stable. Each bounded copy can
 * report a user fault after changing its failing page, so charge attempted
 * pages before clearing PG_BUSY and return with all pages and locks released.
 */
static int
uvm_pc_write_resident_locked(struct vnode *vp, struct uio *uio, size_t len,
    int flush, int sequential, struct uvm_object *token, int *errorp)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page *pages[UVM_PC_RESIDENT_MAXPAGES], *pg;
	struct uvm_pc_map *map;
	voff_t start, end, pos;
	size_t pageoff, copied, before;
	unsigned int left;
	int i, npages, attempted, more = 0, error;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);
	CTASSERT(UVM_PC_RESIDENT_MAXPAGES <= PMAP_COPY_MAXPAGES);
	CTASSERT(UVM_PC_IO_MAXPAGES <= UVM_PC_RESIDENT_MAXPAGES);

	if (uio->uio_rw != UIO_WRITE || len > uio->uio_resid ||
	    !uvm_pc_enabled(vp) || uio->uio_offset < 0 || len == 0 ||
	    len > MAXBSIZE ||
	    (u_int64_t)uio->uio_offset > LLONG_MAX - PAGE_MASK - len)
		return 0;
	if (uio->uio_segflg == UIO_SYSSPACE &&
	    !uvm_pc_kernel_input(uio, len))
		return 0;

	start = trunc_page((voff_t)uio->uio_offset);
	pageoff = uio->uio_offset & PAGE_MASK;
	end = uio->uio_offset + len;
	npages = atop(round_page(pageoff + len));
	KASSERT(npages <= UVM_PC_RESIDENT_MAXPAGES);
	uvn = vnode_uvm(vp);
	if (uvn == NULL)
		return 0;

	uobj = &uvn->u_obj;
	if (rw_enter(uobj->vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		return 0;
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_CANPERSIST | UVM_VNODE_BLOCKED | UVM_VNODE_RESIZING |
	    UVM_VNODE_WRITEIMAGE)) !=
	    (UVM_VNODE_VALID | UVM_VNODE_PC | UVM_VNODE_CANPERSIST) ||
	    uvn->u_io_class != UVM_PC_IO_PHYSICAL ||
	    uvn->u_wb_devvp == NULL || end > uvn->u_size ||
	    uvn->u_wiring != 0 || uvn->u_faultwait != 0 ||
	    !uvm_pc_write_valid_locked(vp, uvn, token, end))
		goto miss;
	if (uvn->u_write_prepared == 0 &&
	    !bio_provider_matches(vp->v_mount->mnt_io_provider,
	    uvn->u_wb_devvp))
		goto miss;

	pg = uvm_pagelookup(uobj, start);
	for (i = 0, pos = start; i < npages; i++, pos += PAGE_SIZE) {
		if (pg == NULL || pg->offset != pos || pg->wire_count != 0 ||
		    (pg->pg_flags & (PG_BUSY | PG_FAKE | PG_RELEASED |
		    PG_FILECACHE)) != PG_FILECACHE)
			goto miss;
		map = pg->pg_filemap;
		if (map == NULL || map->um_devvp != uvn->u_wb_devvp ||
		    map->um_class != UVM_PC_IO_PHYSICAL || map->um_nsegs == 0)
			goto miss;
		pages[i] = pg;
		pg = RBT_NEXT(uvm_objtree, pg);
	}

	for (i = 0; i < npages; i++) {
		pg = pages[i];
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_reswrite");
		if (uvm_pc_page_unmap(pg) != 0)
			panic("upc resident write: wired after validation");
	}
	if (uvn->u_write_prepared == 0)
		uvn->u_write_prepared = 1;

	uvm_pc_writeable(uvn);
	before = uio->uio_resid;
	error = uvm_pc_copy_uio(pages, npages, pageoff, uio, len);
	copied = before - uio->uio_resid;
	attempted = copied == 0 ? 0 : atop(round_page(pageoff + copied));
	if (error == EFAULT)
		attempted = atop(pageoff + copied) + 1;
	if (attempted != 0) {
		for (i = 0; i < attempted; i++)
			atomic_clearbits_int(&pages[i]->pg_flags, PG_CLEAN);
		uvm_pc_dirty_enter_batch(uobj, pages, attempted);
	}

	for (i = 0; i < npages; i++) {
		uvm_pagecache(pages[i], i < attempted);
		uvm_pc_unbusy(pages[i], 1);
	}

	if (sequential && (flush || uvn->u_queued_maps >=
	    (u_int)uvm_pc_writeback_pages(uvn))) {
		WRITE_ONCE(uvn->u_wb_pending, 1);
		left = uvn->u_queued_maps;
		more = uvm_pc_clean_pages(uvn, &left);
	}

	more = more && READ_ONCE(uvn->u_wb_pending);
	rw_exit(uobj->vmobjlock);
	if (more)
		uvm_pc_cleaner_request();
	if (uio->uio_segflg == UIO_USERSPACE) {
		if (error == EFAULT)
			error = UVM_PC_RETRYUSER;
		else if (error == EBUSY)
			error = UVM_PC_RETRYCOPY;
	}
	*errorp = error;
	return 1;

miss:
	rw_exit(uobj->vmobjlock);
	return 0;
}

int
uvm_pc_write_resident(struct vnode *vp, struct uio *uio, size_t len,
    int flush, int sequential, struct uvm_object *token, int *errorp)
{
	int result, held = 0;

	if (!uvm_pc_write_mpsafe())
		held = vfs_kernel_enter();
	result = uvm_pc_write_resident_locked(vp, uio, len, flush, sequential,
	    token, errorp);
	if (held)
		KERNEL_UNLOCK();
	return result;
}

static int
uvm_pc_direct_fill(struct uvm_pc_window *w)
{
#ifdef __HAVE_PMAP_DIRECT
	return w->uw_npages == 1 && PMAP_PREFER_ALIGN() == 0 &&
	    vn_pageio_mode(w->uw_vp) == VNODE_PAGEIO_PHYSICAL;
#else
	return 0;
#endif
}

/*
 * Read into the busy page vector when the filesystem and provider accept it.
 * A declined vector uses the direct map or the image reserved before BUSY.
 * Once accepted, even an EOPNOTSUPP result is an I/O failure, not a reason to
 * repeat a partly completed fill through another representation.
 */
static int
uvm_pc_fill_run(struct uvm_pc_window *w, int first, int npages,
    size_t io_len, struct uvm_pc_image *image)
{
	struct vm_page *pg = w->uw_pages[first];
	vaddr_t va = image->ui_va;
	size_t len = ptoa(npages), copied;
	int error, accepted, direct = uvm_pc_direct_fill(w);
	int flags = (w->uw_flags & UVM_PC_NOWAIT) ?
	    UVM_PC_PAGEIO_NOWAIT : 0;

	if (io_len != 0) {
		error = VOP_PAGEIO_PAGES_CRED(w->uw_vp, &w->uw_pages[first],
		    npages, pg->offset, io_len, flags, w->uw_cred, &accepted);
		if (accepted || error != EOPNOTSUPP)
			return error;
	}

	KASSERT(direct || (va != 0 && npages <= image->ui_npages));
#ifdef __HAVE_PMAP_DIRECT
	if (direct)
		va = pmap_map_direct(pg);
#endif
	error = io_len == 0 ? 0 : VOP_PAGEIO_CRED(w->uw_vp, (caddr_t)va,
	    pg->offset, io_len, UIO_READ, flags, w->uw_cred);
#ifdef __HAVE_PMAP_DIRECT
	if (direct)
		pmap_unmap_direct(va);
#endif
	if (error != 0 || direct)
		return error;

	if (io_len < len)
		memset((void *)(va + io_len), 0, len - io_len);
	error = pmap_copy_pages(&w->uw_pages[first], npages, 0, (void *)va,
	    len, PMAP_COPY_TO_PAGE, &copied);
	if (error != 0 || copied != len)
		panic("upc fill copy: %d", error);
	return 0;
}

/*
 * Only new fake pages form a disk-read run. The transfer image was reserved
 * before any local page became busy. Return it before backing preparation can
 * acquire another window. A failed fill leaves its new pages disposable.
 */
static int
uvm_pc_fill(struct uvm_pc_window *w, struct uvm_pc_image *image)
{
	struct uvm_object *uobj = w->uw_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vm_page *pg;
	size_t len, io_len;
	int i, j, k, error, direct = uvm_pc_direct_fill(w);
	int logical = vn_pageio_mode(w->uw_vp) == VNODE_PAGEIO_LOGICAL;

	if (w->uw_flags & UVM_PC_FULLWRITE)
		return 0;

	for (i = 0; i < w->uw_npages; i = j) {
		j = i + 1;
		pg = w->uw_pages[i];
		if ((pg->pg_flags & PG_FAKE) == 0)
			continue;
		KASSERT(direct || (image->ui_va != 0 && image->ui_npages > 0));
		while (!direct && j < w->uw_npages && j - i < image->ui_npages &&
		    (w->uw_pages[j]->pg_flags & PG_FAKE))
			j++;
		len = ptoa(j - i);
		io_len = logical ? (pg->offset < uvn->u_size ?
		    MIN((voff_t)len, uvn->u_size - pg->offset) : 0) : len;
		error = uvm_pc_fill_run(w, i, j - i, io_len, image);
		if (error != 0)
			return error;
		rw_enter(uobj->vmobjlock, RW_WRITE);
		for (k = i; k < j; k++) {
			pg = w->uw_pages[k];
			atomic_clearbits_int(&pg->pg_flags, PG_FAKE);
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
			pmap_clear_modify(pg);
			if (ptoa(k - i) < io_len && !(pg->pg_flags & PG_RELEASED))
				uvm_reclaim_refault(pg);
		}
		rw_exit(uobj->vmobjlock);
	}
	return 0;
}

static int
uvm_pc_map_retry_active(struct vnode *vp)
{

	return vp->v_ioproc == curproc &&
	    (vp->v_writeflags & VN_IO_MAPRETRY);
}

static int
uvm_pc_getrange_error(struct vnode *vp, int error, int resource_shortage)
{

	/*
	 * Only a nonblocking allocation can run out of image buffers here.
	 * uvm_pc_getrange_pair() releases both windows and retries. A NOWAIT
	 * caller receives EAGAIN without waiting for an unrelated map descriptor.
	 */
	if (error == EAGAIN && resource_shortage == UPC_RESOURCE_MAP &&
	    uvm_pc_map_retry_active(vp))
		return UVM_PC_RETRYMAP;
	return error;
}

/*
 * Under memory pressure a writer can reuse a cold clean page of the same object
 * before the physical allocator wakes the pagedaemon. Reassigning its offset
 * neither frees nor allocates a physical page and uses no reserve. Victims must
 * precede the entire requested range, including pages yet to be acquired.
 *
 * The object lock keeps the tree successor valid. Only an offset survives
 * unlocking. A per-window search limit bounds the cost of skipping wired or
 * recently used pages. The next window resumes at the saved offset. There is no
 * portable test for an unmapped page. This scan skips referenced pages, revokes
 * remaining aliases and checks the modify bit again. It excludes busy,
 * dirty-charged and previously writable pages and releases clean backing maps
 * before reuse.
 */
static struct vm_page *
uvm_pc_recycle(struct uvm_vnode *uvn, voff_t off, voff_t stop,
    unsigned int *budget, struct vm_page **nextp, int *started)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct vnode *vp = uvn->u_vnode;

	struct vm_page key, *pg;
	unsigned int required = PG_TABLED|PG_CLEAN|PG_FILECACHE|PQ_INACTIVE;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(off >= stop && (off & PAGE_MASK) == 0);
	if (vp->v_ioproc != curproc ||
	    (vp->v_writeflags & (VN_IO_WRITE_ACTIVE|VN_IO_RECYCLE)) !=
	    (VN_IO_WRITE_ACTIVE|VN_IO_RECYCLE) ||
	    (uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_PC|
	    UVM_VNODE_WRITING|UVM_VNODE_BLOCKED)) !=
	    (UVM_VNODE_VALID|UVM_VNODE_PC|UVM_VNODE_WRITING)) {
		*budget = 0;
		return NULL;
	}
	if (READ_ONCE(uvmexp.free) >
	    READ_ONCE(uvmexp.freetarg))
		return NULL;
	KASSERT(rw_write_held(&vp->v_iolock));

	if (*started && uvn->u_reclaim_next >= stop) {
		/*
		 * The search wraps to the start of the tree while the object is
		 * locked.
		 */
		uvn->u_reclaim_next = 0;
		*nextp = RBT_MIN(uvm_objtree, &uobj->memt);
	}
	if (!*started) {
		if (uvn->u_reclaim_next >= stop)
			uvn->u_reclaim_next = 0;
		key.offset = uvn->u_reclaim_next;
		*nextp = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
		*started = 1;
	}
	for (pg = *nextp;
	    pg != NULL && pg->offset < stop && *budget != 0;
	    pg = *nextp) {
		/*
		 * Removing and reassigning this page invalidates its tree link.
		 */
		*nextp = RBT_NEXT(uvm_objtree, pg);
		(*budget)--;
		uvn->u_reclaim_next = pg->offset + PAGE_SIZE;

		if ((pg->pg_flags & required) != required ||
		    (pg->pg_flags & (PG_BUSY|PG_WANTED|PG_FAKE|PG_RELEASED|
		    PG_DEV|PG_DIRTYCHARGED|PG_WRITEGRANTED|PQ_SWAPBACKED|
		    PQ_ACTIVE|PQ_ITER)) || pg->wire_count != 0 ||
		    pg->offset >= uvn->u_size ||
		    uvm_pc_page_blocked(uvn, pg->offset))
			continue;
		if (uvm_page_referenced(pg, 1)) {
			uvm_pageactivate(pg);
			continue;
		}
		if (pmap_is_referenced(pg)) {
			continue;
		}
		if (pmap_is_modified(pg)) {
			continue;
		}
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_recycle");
		pmap_page_protect(pg, PROT_NONE);
		if (pmap_is_modified(pg)) {
			/*
			 * The modify bit can record a store after the earlier
			 * clean check.
			 */
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
			uvm_pc_unbusy(pg, 0);

			continue;
		}
		if (!uvm_page_reuse_try(pg)) {
			uvm_pc_unbusy(pg, 0);
			continue;
		}
		/*
		 * uvm_pageclean cancels pending queue work and removes the
		 * page.
		 */
		uvm_pc_reclaimed(pg);
		uvm_pageclean(pg);
		uvm_pagealloc_pg(pg, uobj, off, NULL);
		atomic_setbits_int(&pg->pg_flags, PG_CLEAN);

		return pg;
	}
	if (pg == NULL || pg->offset >= stop)
		uvn->u_reclaim_next = 0;
	*budget = 0;

	return NULL;
}

/*
 * A thread about to wait for a busy page can first finish parked foreground
 * writeback. Its partial window has been released and it holds the vnode
 * exclusively and the object locked. UVM_PC_REAP_SETTLE takes no pages busy
 * and submits no I/O, so a disjoint window may remain busy. As with
 * uvm_pagewait(), the object is unlocked on return. Completion may have freed
 * the old page, requiring another lookup by offset.
 */
static void
uvm_pc_wait_busy(struct uvm_object *uobj, voff_t offset,
    const char *wmesg, int image)
{
	struct vnode *vp = ((struct uvm_vnode *)uobj)->u_vnode;
	struct vm_page *pg;
	int held;

	KASSERT(rw_write_held(uobj->vmobjlock));
	rw_exit(uobj->vmobjlock);
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	held = vfs_kernel_enter();
	(void)uvm_pc_job_reap(uobj, UVM_PC_REAP_SETTLE, 0);
	if (held)
		KERNEL_UNLOCK();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	pg = uvm_pagelookup(uobj, offset);
	if (image && pg != NULL && (pg->pg_flags & PG_WRITEIMAGE)) {
		atomic_setbits_int(&pg->pg_flags, PG_WRITEIMAGEWAIT);
		rwsleep_nsec(pg, uobj->vmobjlock, PVM | PNORELOCK, wmesg,
		    INFSLP);
	} else if (pg != NULL && (pg->pg_flags & PG_BUSY))
		uvm_pagewait(pg, uobj->vmobjlock, wmesg);
	else
		rw_exit(uobj->vmobjlock);
}

/*
 * The caller holds the exclusive vnode lock. A successful window keeps its
 * pages busy, an object reference and a count in u_nio until putrange(). A
 * physical window allocates no backing because the caller may still hold a
 * second nonoverlapping window. A logical window prepares its filesystem
 * cookies with the supplied credential before marking pages busy.
 * resource_shortage identifies a retryable window allocation failure. A
 * filesystem error with the same errno must be returned.
 */

/*
 * Before marking any page busy, the filesystem prepares a cookie for each page
 * with the supplied credential (possibly delegated). A cached map can make a
 * cookie unnecessary. It is then released with the unused descriptors. This
 * keeps sleeping filesystem callbacks out from under the object lock and other
 * busy windows.
 */
static int
uvm_pc_logical_prepare(struct uvm_pc_window *w, struct ucred *cred)
{
	struct vnode_pageprep token;
	struct uvm_pc_map *map;
	int i, error;

	KASSERT(cred != NULL);
	KASSERT(VOP_ISLOCKED(w->uw_vp) == LK_EXCLUSIVE);
	for (i = 0; i < w->uw_npages; i++) {
		map = w->uw_maps[i];
		KASSERT(map != NULL && map->um_cookie == NULL);
		error = VOP_PAGEPREPARE_RETAIN(w->uw_vp,
		    w->uw_start + ptoa(i), PAGE_SIZE, cred, &token);
		if (error != 0)
			return error;
		map->um_kind = UVM_PC_BACKING_LOGICAL;
		map->um_class = UVM_PC_IO_LOGICAL;
		map->um_offset = w->uw_start + ptoa(i);
		map->um_logical_ops = token.vpp_ops;
		map->um_cookie = token.vpp_cookie;
		map->um_cred = cred;
		crhold(cred);
	}
	return 0;
}

/* All pages are busy. Installing the maps cannot sleep or fail midway. */
/*
 * The object lock and busy page keep the map and its preparation cookie
 * valid.
 */
static int
uvm_pc_logical_map_valid(struct uvm_pc_map *map, voff_t off,
    struct ucred *cred)
{
	const struct vnode_pageout_ops *ops;

	if (map == NULL || cred == NULL ||
	    map->um_kind != UVM_PC_BACKING_LOGICAL ||
	    map->um_class != UVM_PC_IO_LOGICAL || map->um_cred != cred ||
	    map->um_cookie == NULL || map->um_devvp != NULL ||
	    map->um_nsegs != 0 || (voff_t)map->um_offset != off)
		return 0;
	ops = map->um_logical_ops;
	return ops != NULL && ops->vu_version == VNODE_PAGEOUT_OPS_VERSION &&
	    ops->vu_write != NULL && ops->vu_release != NULL;
}

/*
 * All replacement cookies are checked before changing any busy page. Even an
 * existing map receives the new writer's credential. As with buffered writes,
 * the most recent credential applies to the entire coalesced page.
 */
static int
uvm_pc_logical_publish(struct uvm_pc_window *w)
{
	struct uvm_object *uobj = w->uw_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_map *map, *old;
	struct vm_page *pg;
	int i, error = 0, charged = 0;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	/*
	 * A declared logical consumer cannot overwrite a physical provider
	 * epoch.
	 */
	if (uvn->u_wb_devvp != NULL ||
	    (uvn->u_io_class != UVM_PC_IO_PHYSICAL &&
	    uvn->u_io_class != UVM_PC_IO_LOGICAL)) {
		rw_exit(uobj->vmobjlock);
		return EIO;
	}

	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		KASSERT(pg->pg_flags & PG_BUSY);
		old = pg->pg_filemap;
		map = w->uw_maps[i];
		if (!uvm_pc_logical_map_valid(map, pg->offset, w->uw_cred) ||
		    (old != NULL && !uvm_pc_logical_map_valid(old,
		    pg->offset, old->um_cred))) {
			error = EIO;
			break;
		}
		if ((old == NULL || old->um_cred != w->uw_cred) &&
		    pg->wire_count != 0) {
			error = EBUSY;
			break;
		}
		if (!(pg->pg_flags & PG_DIRTYCHARGED))
			charged++;
	}

	/* Refusal must not replace the previous writer's retained authority. */
	if (error == 0 && !uvm_pc_domain_charge(uobj, charged))
		error = UVM_PC_RETRYDIRTY;
	if (error == 0) {
		for (i = 0; i < w->uw_npages; i++) {
			pg = w->uw_pages[i];
			old = pg->pg_filemap;
			/*
			 * Matching cookies and their existing PTEs can be
			 * reused.
			 */
			if (old != NULL && old->um_cred == w->uw_cred)
				continue;
			map = w->uw_maps[i];
			w->uw_maps[i] = NULL;
			/*
			 * Swap revokes old PTEs before the old authority is
			 * released.
			 */
			uvm_pc_map_replace(pg, map);
		}
		/*
		 * Replacing a cookie revokes the old PTEs before releasing the
		 * old cookie.
		 */
		uvm_pc_dirty_publish_logical(uobj, w->uw_pages, w->uw_npages,
		    charged);
	}
	rw_exit(uobj->vmobjlock);
	return error;
}

/*
 * Assign new read pages in physical address order. Existing pages keep their
 * file offsets. The object lock covers allocation, sorting and insertion.
 */
void
uvm_pc_read_attach(struct uvm_object *uobj, voff_t off,
    struct vm_page **pages, int npages)
{
	struct vm_page *pg;
	int i, j, first;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(npages > 0 && npages <= UVM_PC_IO_MAXPAGES);
	KASSERT((off & PAGE_MASK) == 0);

	for (i = 0; i < npages; i++) {
		if (pages[i]->uobject != NULL) {
			KASSERT(pages[i]->uobject == uobj);
			KASSERT(pages[i]->offset == off + ptoa(i));
			continue;
		}
		first = i;
		for (j = i + 1; j < npages; j++) {
			if (pages[j]->uobject == NULL &&
			    VM_PAGE_TO_PHYS(pages[j]) <
			    VM_PAGE_TO_PHYS(pages[first]))
				first = j;
		}
		pg = pages[first];
		pages[first] = pages[i];
		pages[i] = pg;
	}

	for (i = 0; i < npages; i++) {
		pg = pages[i];
		if (pg->uobject != NULL)
			continue;
		KASSERT((pg->pg_flags & (PG_BUSY | PG_FAKE | PG_CLEAN)) ==
		    (PG_BUSY | PG_FAKE | PG_CLEAN));
		KASSERT(pg->uanon == NULL && pg->wire_count == 0);
		uvm_pagerealloc(pg, uobj, off + ptoa(i));
	}
}

static int
uvm_pc_getrange_internal(struct vnode *vp, off_t off, size_t len, int flags,
    struct uvm_pc_window *w, int *resource_shortage,
    const struct uio *overwrite, int *overwritten, struct ucred *cred,
    int *new_usable)
{
	struct uvm_pc_domain *preparing = NULL;
	struct uvm_pc_image image = { 0 };
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page key, *pg, *next, *waitpg, *tail;
	voff_t end;
	int i, j, error, retry_resources, nowait = flags & UVM_PC_NOWAIT;
	int map_retries = 0, logical, needimage, kernel = 0;
	int read_alloc, recycled, newrange = flags & UPC_NEWRANGE;
	struct vm_page *recycle_next = NULL;
	unsigned int recycle_budget = UPC_SCAN_BATCH;
	int recycle_started = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	flags &= ~UPC_NEWRANGE;
	KASSERT((newrange != 0) == (new_usable != NULL));
	KASSERT(!newrange || (flags ==
	    (UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_OVERWRITE) &&
	    overwrite == NULL));
	KASSERT(overwrite == NULL ||
	    ((flags & UVM_PC_OVERWRITE) && overwritten != NULL));
	KASSERT((flags & UVM_PC_NEEDMAP) == 0 || (flags & UVM_PC_WRITE));
	KASSERT((flags & UVM_PC_READONLY) == 0 ||
	    (flags & (UVM_PC_WRITE|UVM_PC_NEEDMAP)) == 0);
	KASSERT((flags & UVM_PC_OVERWRITE) == 0 ||
	    ((flags & (UVM_PC_WRITE|UVM_PC_READONLY|UVM_PC_NEEDMAP)) ==
	    UVM_PC_WRITE && (off & PAGE_MASK) == 0 &&
	    (len & PAGE_MASK) == 0));
	KASSERT((flags & UVM_PC_FULLWRITE) == 0 ||
	    ((flags & (UVM_PC_WRITE | UVM_PC_NEEDMAP |
	    UVM_PC_READONLY | UVM_PC_OVERWRITE)) ==
	    (UVM_PC_WRITE | UVM_PC_NEEDMAP) &&
	    (off & PAGE_MASK) == 0 && (len & PAGE_MASK) == 0));
	KASSERT((flags & UVM_PC_ALLOCPAGES) == 0 ||
	    (flags & (UVM_PC_WRITE | UVM_PC_READONLY | UVM_PC_NEEDMAP |
	    UVM_PC_OVERWRITE | UVM_PC_FULLWRITE)) == UVM_PC_WRITE);
	KASSERT((flags & UVM_PC_APPEND) == 0 ||
	    ((flags & (UVM_PC_WRITE | UVM_PC_OVERWRITE | UVM_PC_NEEDMAP |
	    UVM_PC_READONLY | UVM_PC_FULLWRITE | UVM_PC_ALLOCPAGES)) ==
	    (UVM_PC_WRITE | UVM_PC_OVERWRITE) && overwrite == NULL));

	memset(w, 0, sizeof(*w));
	*resource_shortage = 0;
	if (!uvm_pc_enabled(vp) || off < 0 || len == 0 ||
	    len > MAXBSIZE || (u_int64_t)off > LLONG_MAX - PAGE_MASK - len)
		return EINVAL;
	if ((flags & UVM_PC_OVERWRITE) &&
	    ((flags & (UVM_PC_WRITE|UVM_PC_READONLY|UVM_PC_NEEDMAP)) !=
	    UVM_PC_WRITE || (off & PAGE_MASK) || (len & PAGE_MASK)))
		return EINVAL;
	if ((flags & UVM_PC_FULLWRITE) &&
	    ((flags & (UVM_PC_WRITE | UVM_PC_NEEDMAP |
	    UVM_PC_READONLY | UVM_PC_OVERWRITE)) !=
	    (UVM_PC_WRITE | UVM_PC_NEEDMAP) ||
	    (off & PAGE_MASK) || (len & PAGE_MASK)))
		return EINVAL;
	if ((flags & UVM_PC_ALLOCPAGES) &&
	    (flags & (UVM_PC_WRITE | UVM_PC_READONLY | UVM_PC_NEEDMAP |
	    UVM_PC_OVERWRITE | UVM_PC_FULLWRITE)) != UVM_PC_WRITE)
		return EINVAL;
	if ((flags & UVM_PC_APPEND) &&
	    ((flags & (UVM_PC_WRITE | UVM_PC_OVERWRITE | UVM_PC_NEEDMAP |
	    UVM_PC_READONLY | UVM_PC_FULLWRITE | UVM_PC_ALLOCPAGES)) !=
	    (UVM_PC_WRITE | UVM_PC_OVERWRITE) || overwrite != NULL))
		return EINVAL;

	logical = vn_pageio_mode(vp) == VNODE_PAGEIO_LOGICAL;
	if (logical && ((flags & (UVM_PC_OVERWRITE | UVM_PC_FULLWRITE |
	    UVM_PC_ALLOCPAGES)) ||
	    cred == NULL))
		return EOPNOTSUPP;
	if (!uvm_pc_write_mpsafe()) {
		/* Each paired window retains its own level until putrange. */
		KERNEL_LOCK();
		kernel = 1;
	}
	if (logical && !(flags & UVM_PC_READONLY)) {
		error = uvm_pc_domain_prepare(vp, &preparing);
		if (error != 0)
			goto failprepare;
	}

restart:
	error = retry_resources = 0;
	*resource_shortage = 0;
	end = round_page((voff_t)off + len);
	w->uw_start = trunc_page((voff_t)off);
	w->uw_len = end - w->uw_start;
	if (w->uw_len > MAXBSIZE) {
		error = EINVAL;
		goto failprepare;
	}

	/*
	 * uvn_attach handles activation and the first reference to a cached
	 * object.
	 */
	uobj = uvn_attach(vp, PROT_READ |
	    ((flags & UVM_PC_WRITE) ? PROT_WRITE : 0));
	if (uobj == NULL) {
		error = EIO;
		goto failprepare;
	}
	uvn = (struct uvm_vnode *)uobj;
	w->uw_vp = vp;
	w->uw_cred = cred;
	w->uw_uobj = uobj;
	w->uw_flags = flags;
	w->uw_npages = atop(w->uw_len);

	if ((flags & UVM_PC_WRITE) ||
	    (logical && (flags & UVM_PC_READONLY) == 0)) {
		error = uvm_pc_reserve(uvn, nowait);
		if (error != 0) {
			if (error == EAGAIN || error == ENOMEM)
				*resource_shortage = UPC_RESOURCE_VM;
			goto failref;
		}
	}

	/* Only map-preparing callers need replacement storage before BUSY. */
	if ((flags & UVM_PC_READONLY) == 0) {
		error = uvm_pc_map_reserve(w);
		if (error != 0) {
			if (error == EAGAIN) {
				*resource_shortage = UPC_RESOURCE_MAP;
				if (!nowait && !uvm_pc_map_retry_active(vp))
					retry_resources = UPC_RESOURCE_MAP;
			}
			goto failva;
		}
	}

	if (logical && (flags & UVM_PC_READONLY) == 0) {
		error = uvm_pc_logical_prepare(w, cred);
		if (error != 0)
			goto failva;
	}

	/*
	 * The object is attached and buffers are reserved. The object lock
	 * protects the page tree, busy bits and contents. Retain any inherited
	 * kernel lock. A page or allocation sleep releases it in mi_switch.
	 */
retry:
	waitpg = NULL;
	needimage = 0;
	read_alloc = 0;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	/*
	 * Waiting or unwinding may remove the saved successor. Look it up
	 * again.
	 */
	recycle_next = NULL;
	recycle_started = 0;
	tail = NULL;
	/*
	 * Discard the cursor whenever the object lock is dropped, including
	 * on partial failure.
	 */
	key.offset = w->uw_start;
	next = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
	for (i = 0; i < w->uw_npages; i++) {
		key.offset = w->uw_start + ptoa(i);
		pg = NULL;
		recycled = 0;
		if (next != NULL) {
			KASSERT(next->offset >= key.offset);
			if (next->offset == key.offset) {
				pg = next;
				next = RBT_NEXT(uvm_objtree, pg);
			}
		}
		if (pg != NULL && ((pg->pg_flags & PG_BUSY) ||
		    ((pg->pg_flags & PG_WRITEIMAGE) &&
		    !(flags & UVM_PC_APPEND)))) {
			waitpg = pg;
			break;
		}
		if ((pg == NULL || (pg->pg_flags & PG_FAKE)) &&
		    !(flags & (UVM_PC_OVERWRITE | UVM_PC_FULLWRITE)) &&
		    image.ui_va == 0 &&
		    !uvm_pc_direct_fill(w)) {
			needimage = 1;
			break;
		}
		if (pg == NULL) {
			if ((flags & UVM_PC_WRITE) &&
			    recycle_budget != 0) {
				pg = uvm_pc_recycle(uvn, key.offset,
				    w->uw_start, &recycle_budget, &recycle_next,
				    &recycle_started);
				recycled = pg != NULL;
				/*
				 * Victim precedes the window, so next survives.
				 */
			}
			if ((flags & UVM_PC_READONLY) && w->uw_npages > 1) {
				pg = uvm_pagealloc(NULL, 0, NULL,
				    UVM_PGA_USERESERVE);
				read_alloc = 1;
			} else if (pg == NULL) {
				/*
				 * No successor leaves this busy page
				 * at the end of the tree.
				 */
				if (newrange && tail != NULL && next == NULL) {
					KASSERT(tail->uobject == uobj);
					KASSERT((tail->pg_flags &
					    (PG_TABLED | PG_BUSY |
					    PG_RELEASED)) ==
					    (PG_TABLED | PG_BUSY));
					pg = uvm_pagealloc_after(uobj,
					    key.offset, tail,
					    UVM_PGA_USERESERVE);
				} else
					pg = uvm_pagealloc(uobj, key.offset,
					    NULL, UVM_PGA_USERESERVE);
			}
			if (pg == NULL)
				break;
		} else {
			uvm_page_busy_enter(pg);
			UVM_PAGE_OWN(pg, "upc_window");
		}
		w->uw_pages[i] = pg;
		tail = newrange && !recycled &&
		    !(pg->pg_flags & PG_RELEASED) ? pg : NULL;
	}
	/* Neither a failure unwind nor the next unlocked operation keeps it. */
	tail = NULL;

	if (i != w->uw_npages) {
		for (j = 0; j < i; j++) {
			pg = w->uw_pages[j];
			if (pg->uobject == NULL)
				uvm_pagefree(pg);
			else if (pg->pg_flags & (PG_FAKE|PG_RELEASED))
				uvm_pc_free(pg);
			else
				uvm_pc_unbusy(pg, 0);
			w->uw_pages[j] = NULL;
		}
		if (needimage) {
			rw_exit(uobj->vmobjlock);
			error = uvm_pc_image_get_size(&image, w->uw_len,
			    !nowait);
			if (error != 0 && w->uw_len > PAGE_SIZE)
				error = uvm_pc_image_get(&image, !nowait);
			if (error != 0) {
				*resource_shortage = UPC_RESOURCE_IMAGE;
				goto failva;
			}
			goto retry;
		}
		if (nowait) {
			rw_exit(uobj->vmobjlock);
			error = EAGAIN;
			*resource_shortage = UPC_RESOURCE_VM;
			goto failva;
		}
		if (waitpg != NULL)
			uvm_pc_wait_busy(uobj, waitpg->offset, "upc_busy",
			    !(flags & UVM_PC_APPEND));
		else {
			rw_exit(uobj->vmobjlock);
			uvm_pc_cleaner_request();
			uvm_wait("upc_page");
		}
		goto retry;
	}

	if (read_alloc)
		uvm_pc_read_attach(uobj, w->uw_start, w->uw_pages,
		    w->uw_npages);
	uvn->u_nio++;

	if (flags & UVM_PC_WRITE) {
		for (i = 0; i < w->uw_npages; i++) {
			pg = w->uw_pages[i];
			/*
			 * With no payload, a valid page in the hole reported
			 * by BMAP already contains the required zeroes.
			 * Preserve its contents and mappings, including a
			 * faulting read's wire. A missing backing map alone
			 * does not identify a hole.
			 */
			if (overwrite != NULL && overwrite->uio_resid == 0 &&
			    (pg->pg_flags & (PG_FAKE | PG_CLEAN |
			    PG_DIRTYCHARGED)) == PG_CLEAN && pg->pg_filemap == NULL)
				continue;
			error = uvm_pc_page_unmap(pg);
			if (error != 0)
				break;
			atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
		}
	}
	if (error == 0 && overwrite != NULL)
		*overwritten = uvm_pc_window_overwrite(w, overwrite);
	if (error == 0 && (flags & UVM_PC_APPEND)) {
		/* Keep the live charge when the old image completes. */
		for (i = 0; i < w->uw_npages; i++) {
			pg = w->uw_pages[i];
			if (!(pg->pg_flags & PG_WRITEIMAGE))
				continue;
			KASSERT(pg->pg_filemap != NULL &&
			    (pg->pg_flags & (PG_DIRTYCHARGED | PG_FAKE |
			    PG_RELEASED)) == PG_DIRTYCHARGED);
			uvm_pc_dirty_enter_batch(uobj, &pg, 1);
		}
	}
	if (error == 0 && new_usable != NULL) {
		for (i = 0; i < w->uw_npages; i++) {
			pg = w->uw_pages[i];
			KASSERT((pg->pg_flags & (PG_BUSY | PG_RELEASED)) ==
			    PG_BUSY);
			if (!(pg->pg_flags & (PG_FAKE | PG_CLEAN)) ||
			    (pg->pg_flags & PG_DIRTYCHARGED) ||
			    pg->pg_filemap != NULL)
				break;
		}
		*new_usable = i == w->uw_npages;
	}
	rw_exit(uobj->vmobjlock);
	if (error != 0)
		goto failpages;

	/*
	 * A new block is initialized by the allocation caller. Retained input
	 * has already supplied its bytes. Otherwise its pages stay FAKE and
	 * BUSY until allocation succeeds and the caller finishes the contents.
	 */
	if ((flags & UVM_PC_OVERWRITE) == 0) {
		error = uvm_pc_fill(w, &image);
		if (error != 0)
			goto failmap;
	}

	if (image.ui_va != 0) {
		uvm_pc_image_put(&image);
		memset(&image, 0, sizeof(image));
	}

	/*
	 * Allocation callers save the block address under the vnode lock and
	 * install its map after the allocator finishes. Busy pages keep any old
	 * data and maps stable until then. A new block also rejects old maps
	 * and dirty charges before changing bytes. These callers need no
	 * repeated block lookup here.
	 */
	if ((flags & (UVM_PC_READONLY | UVM_PC_OVERWRITE |
	    UVM_PC_ALLOCPAGES)) == 0) {
		error = logical ? uvm_pc_logical_publish(w) :
		    VOP_PAGEMAP(vp, w);
		if (error != 0)
			goto failmap;
	}

	/*
	 * Data writes must reject a missing map before copying any bytes.
	 * Allocation/EOF initialization windows permit holes.
	 * PG_BUSY keeps the validated maps stable through putrange().
	 */
	if (flags & UVM_PC_NEEDMAP) {
		rw_enter(uobj->vmobjlock, RW_WRITE);
		for (i = 0; i < w->uw_npages; i++) {
			pg = w->uw_pages[i];
			KASSERT(pg->pg_filemap != NULL);
			if (pg->pg_filemap == NULL) {
				uvm_pc_map_fail(vp, pg, EIO);
				error = EIO;
			}
		}
		rw_exit(uobj->vmobjlock);
		if (error != 0)
			goto failmap;
	}

	uvm_pc_domain_prepared(preparing);
	w->uw_kernel = kernel;
	return 0;

failmap:
failpages:
	rw_enter(uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		if (pg->pg_flags & (PG_FAKE|PG_RELEASED))
			uvm_pc_free(pg);
		else {
			uvm_pagecache(pg, 0);
			uvm_pc_unbusy(pg, 0);
		}
	}
	uvm_pc_iodone(uvn);
	rw_exit(uobj->vmobjlock);

failva:
	uvm_pc_map_release(w);
	if (image.ui_va != 0) {
		uvm_pc_image_put(&image);
		memset(&image, 0, sizeof(image));
	}

failref:
	uobj->pgops->pgo_detach(uobj);
	memset(w, 0, sizeof(*w));
	if (retry_resources) {
		/*
		 * All mappings, busy pages, spare extent descriptors and u_nio
		 * references have been released.
		 */
		if (retry_resources == UPC_RESOURCE_MAP && map_retries++ != 0)
			goto failprepare;
		uvm_pc_cleaner_request();
		if (retry_resources == UPC_RESOURCE_MAP) {
			/*
			 * The caller may still hold the vnode lock and an outer
			 * allocation window. Waiting for those descriptors
			 * could deadlock. Returning this window's own spares
			 * does not mean another caller made progress.
			 */
			uvm_pc_map_wait();
		} else
			uvm_wait("upc_pmap");
		goto restart;
	}

failprepare:
	uvm_pc_domain_prepared(preparing);
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

int
uvm_pc_getrange(struct vnode *vp, off_t off, size_t len, int flags,
    struct uvm_pc_window *w)
{
	return uvm_pc_getrange_cred(vp, off, len, flags, NULL, w);
}

int
uvm_pc_getrange_cred(struct vnode *vp, off_t off, size_t len, int flags,
    struct ucred *cred,
    struct uvm_pc_window *w)
{
	int error, resource_shortage;

	error = uvm_pc_getrange_internal(vp, off, len, flags, w,
	    &resource_shortage, NULL, NULL, cred, NULL);
	return uvm_pc_getrange_error(vp, error, resource_shortage);
}

/*
 * The caller checked under the vnode lock that the complete range has new
 * backing. Validate every page before building zero prefix/payload/zero
 * suffix. NULL source constructs only zeroes. No user mapping or future
 * store is assumed.
 */
int
uvm_pc_getrange_initialize(struct vnode *vp, off_t off, size_t len,
    const struct uio *uio, size_t copied, struct uvm_pc_window *w,
    int *initialized)
{
	struct uio source = { 0 };
	int error, resource_shortage;

	*initialized = 0;
	if (uio != NULL) {
		KASSERT(copied <= uio->uio_resid);
		source = *uio;
	} else {
		KASSERT(copied == 0);
		source.uio_offset = off;
		source.uio_segflg = UIO_SYSSPACE;
		source.uio_rw = UIO_WRITE;
	}
	source.uio_resid = copied;
	error = uvm_pc_getrange_internal(vp, off, len,
	    UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_OVERWRITE, w,
	    &resource_shortage, &source, initialized, NULL, NULL);
	return uvm_pc_getrange_error(vp, error, resource_shortage);
}

/*
 * The vnode-locked caller found no backing for this range. Reserve every
 * page and map before allocation, without filling or changing cached bytes.
 * A dirty or already backed page rejects initialization before bytes change.
 */
int
uvm_pc_getrange_new(struct vnode *vp, off_t off, size_t len,
    struct uvm_pc_window *w, int *usable)
{
	int error, resource_shortage;

	*usable = 0;
	error = uvm_pc_getrange_internal(vp, off, len,
	    UVM_PC_WRITE | UVM_PC_DIRECT | UVM_PC_OVERWRITE | UPC_NEWRANGE,
	    w, &resource_shortage, NULL, NULL, NULL, usable);
	if (error != 0)
		return uvm_pc_getrange_error(vp, error, resource_shortage);
	return 0;
}

/*
 * Both windows must be released before retrying a local allocation. NOWAIT
 * applies to acquiring the windows. Filesystem metadata and device I/O may
 * still wait.
 */
int
uvm_pc_getrange_pair(struct vnode *vp, off_t off1, size_t len1,
    off_t off2, size_t len2, int flags, struct uvm_pc_window *w1,
    struct uvm_pc_window *w2)
{
	int error, resource_shortage;
	int map_retries = 0;

	memset(w1, 0, sizeof(*w1));
	memset(w2, 0, sizeof(*w2));

	/* Logical preparation may not run behind a local BUSY window. */
	if (vn_pageio_mode(vp) == VNODE_PAGEIO_LOGICAL)
		return EOPNOTSUPP;

	for (;;) {
		error = uvm_pc_getrange_internal(vp, off1, len1,
		    flags | UVM_PC_NOWAIT, w1, &resource_shortage, NULL, NULL,
		    NULL, NULL);
		if (error == 0) {
			error = uvm_pc_getrange_internal(vp, off2, len2,
			    flags | UVM_PC_NOWAIT, w2, &resource_shortage,
			    NULL, NULL, NULL, NULL);
			if (error == 0)
				return 0;
			uvm_pc_putrange(w1, 0);
		}
		/* The writer retries after releasing both windows. */
		if (resource_shortage == UPC_RESOURCE_MAP &&
		    uvm_pc_map_retry_active(vp))
			return uvm_pc_getrange_error(vp, error, resource_shortage);
		if (!resource_shortage || (flags & UVM_PC_NOWAIT))
			return error;
		if (resource_shortage == UPC_RESOURCE_MAP && map_retries++ != 0)
			return error;
		uvm_pc_cleaner_request();
		/* Back off without either window. The vnode remains locked. */
		if (resource_shortage == UPC_RESOURCE_MAP)
			uvm_pc_map_wait();
		else
			tsleep_nsec(&nowake, PVM, "upc_pair", MSEC_TO_NSEC(1));
	}
}

int
uvm_pc_putrange(struct uvm_pc_window *w, int dirty)
{
	struct uvm_object *uobj = w->uw_uobj;
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vm_page *pg, *modified[UVM_PC_IO_MAXPAGES];
	int i, changed, nmodified = 0, error = 0;
	int kernel = w->uw_kernel;

	KASSERT(VOP_ISLOCKED(w->uw_vp) == LK_EXCLUSIVE);
	KASSERT(!dirty || (w->uw_flags & UVM_PC_READONLY) == 0);
	KASSERT((w->uw_flags & UVM_PC_KEEPMAP) == 0 ||
	    (w->uw_flags & UVM_PC_READONLY) == 0);

	rw_enter(uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		changed = dirty || w->uw_modified[i];
		if (pg->pg_flags & PG_FAKE) {
			/*
			 * An incomplete replacement must not expose old RAM.
			 */
			KASSERT((w->uw_flags &
			    (UVM_PC_OVERWRITE | UVM_PC_FULLWRITE)) && !changed);
			uvm_pc_free(pg);
			w->uw_pages[i] = NULL;
			if (!(w->uw_flags &
			    (UVM_PC_OVERWRITE | UVM_PC_FULLWRITE)) || changed)
				error = EIO;
			continue;
		}
		if (pg->pg_flags & PG_RELEASED) {
			uvm_pc_free(pg);
			w->uw_pages[i] = NULL;
			if (changed)
				error = EIO;
			continue;
		}
		if (changed) {
			/*
			 * A data mutation cannot be accepted without backing.
			 */
			KASSERT(pg->pg_filemap != NULL);
			if (pg->pg_filemap == NULL) {
				uvm_pc_map_fail(w->uw_vp, pg, EIO);
				uvm_pc_free(pg);
				w->uw_pages[i] = NULL;
				error = EIO;
				continue;
			}
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
			modified[nmodified++] = pg;
		}
	}

	if (nmodified != 0)
		uvm_pc_dirty_enter_batch(uobj, modified, nmodified);

	/*
	 * Only the queue links change here. Drop the queue lock before pmap
	 * calls and releasing pages or descriptors.
	 */
	uvm_pagecache_batch(w->uw_pages, w->uw_accessed, w->uw_npages);
	for (i = 0; i < w->uw_npages; i++) {
		pg = w->uw_pages[i];
		if (pg != NULL)
			uvm_pc_unbusy(pg, w->uw_flags & UVM_PC_KEEPMAP);
	}
	uvm_pc_iodone(uvn);
	rw_exit(uobj->vmobjlock);

	uvm_pc_map_release(w);
	uobj->pgops->pgo_detach(uobj);
	memset(w, 0, sizeof(*w));
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

/*
 * The caller keeps its original object reference and its place among waiting
 * faults. It holds no map, page or vnode lock and no mount-policy or reclaim
 * reference while waiting. Reclaim changes the serial even when it later
 * restores the flags.
 */
static int
uvm_pc_fault_writewait(struct uvm_vnode *uvn, uint64_t serial)
{
	struct uvm_object *uobj = &uvn->u_obj;
	int error = 0;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_faultwait != 0 && uobj->uo_refs != 0);
	while (uvn->u_write_serial == serial &&
	    (uvn->u_flags & (UVM_VNODE_WRITING | UVM_VNODE_DYING |
	    UVM_VNODE_RELKILL)) == UVM_VNODE_WRITING) {
		error = rwsleep_nsec(&uvn->u_faultwait, uobj->vmobjlock,
		    PVM, "upcwrite", INFSLP);
		if (error != 0)
			break;
	}
	rw_exit(uobj->vmobjlock);
	return error;
}

int
uvm_pc_fault_cred(struct uvm_object *uobj, voff_t off, vm_prot_t prot,
    struct ucred *cred, int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vnode *vp = uvn->u_vnode;
	struct vnode *devvp = NULL;
	struct uvm_pc_window w;
	struct vn_fault_guard guard;
	struct uvm_pc_domain *domain = NULL;
	struct vattr va;
	struct vm_page *pg;
	u_int required;
	uint64_t serial = 0;
	size_t len;
	int error, puterror, retry, epoch, waiting = 0;
	int write = (prot & PROT_WRITE) != 0;
	int budget, newdirty = 0, pressure;

	if (cred == NULL)
		return EACCES;
	if ((off & PAGE_MASK) != 0 || off > LLONG_MAX - PAGE_MASK - PAGE_SIZE)
		return EIO;

again:
	retry = epoch = 0;
	pressure = 0;
	KASSERT(devvp == NULL);
	error = vn_fault_enter(vp, write, &guard);
	if (error != 0) {
		/*
		 * The fault remains registered while waiting for the vnode
		 * lock.
		 */
		if (waiting && error == ERESTART)
			goto again;
		goto result;
	}

	if (!uvm_pc_enabled(vp)) {
		error = EIO;
		goto unlock;
	}
	budget = write && (flags & (UVM_PC_FAULT_USER | UVM_PC_FAULT_WIRE)) ==
	    UVM_PC_FAULT_USER && vn_pageio_mode(vp) == VNODE_PAGEIO_PHYSICAL;

	/* Revalidate logical attributes before local BUSY or a new PTE. */
	if (vn_pageio_mode(vp) == VNODE_PAGEIO_LOGICAL &&
	    !(vp->v_op->vop_flags & VOP_PAGE_LOCAL)) {
		error = VOP_GETATTR(vp, &va, cred, curproc);
		if (error != 0)
			goto unlock;
	}

	/*
	 * The locked inode keeps the vnode association and EOF stable during
	 * preparation. The object reference came from the original mapping. A
	 * replacement object after forced reclaim or an active writer's
	 * reservation cannot be used.
	 */
	rw_enter(uobj->vmobjlock, RW_WRITE);
	required = UVM_VNODE_VALID | UVM_VNODE_PC |
	    (write ? UVM_VNODE_WRITEABLE : 0);
	if (vnode_uvm(vp) != uvn || uvn->u_vnode != vp || uobj->uo_refs == 0 ||
	    (uvn->u_flags & (required | UVM_VNODE_DYING |
	    UVM_VNODE_RELKILL)) != required ||
	    off >= uvn->u_size)
		error = EIO;
	else if (write && (uvn->u_flags & UVM_VNODE_WRITING)) {
		/*
		 * Wiring must unwind map-busy and its earlier pages before
		 * waiting.
		 */
		if (flags & UVM_PC_FAULT_WIRE)
			error = EBUSY;
		else {
			if (!waiting) {
				KASSERT(uvn->u_faultwait < UINT_MAX);
				uvn->u_faultwait++;
				uvm_vnp_fault_activity(1);
				waiting = 1;
			}
			serial = uvn->u_write_serial;
			epoch = 1;
			error = ERESTART;
		}
	} else if (uvn->u_flags & UVM_VNODE_RESIZING) {
		error = ERESTART;
		retry = 1;
	} else if (write && vn_is_backing_file(vp))
		error = EACCES;
	else {
		len = MIN((voff_t)PAGE_SIZE, uvn->u_size - off);
		if (budget) {
			pg = uvm_pagelookup(uobj, off);
			newdirty = pg == NULL ||
			    (!(pg->pg_flags & PG_DIRTYCHARGED) &&
			    pg->wire_count == 0);
			pg = NULL;
		}
	}
	rw_exit(uobj->vmobjlock);
	if (error != 0)
		goto unlock;

	if (budget) {
		/*
		 * A first fault has no cached provider yet. This pointer-only
		 * BMAP does no allocation or I/O. Keep the device alive through
		 * cleanup and a possible wait, independently of the file guard.
		 */
		error = VOP_BMAP(vp, 0, &devvp, NULL, NULL);
		if (error != 0) {
			devvp = NULL;
			goto unlock;
		}
		if (devvp == NULL) {
			error = EIO;
			goto unlock;
		}
		vref(devvp);
		/* No VM lock or local BUSY page spans the dependency check. */
		if (newdirty)
			pressure = uvm_pc_dirty_throttled(devvp);
		if (pressure > 0) {
			error = UVM_PC_RETRYDIRTY;
			goto unlock;
		}
	}

	if (write) {
		error = uvm_pc_reserve(uvn, 0);
		if (error != 0)
			goto unlock;
		/*
		 * Covers every in-file byte that the writable PTE exposes.
		 * After the pressure check, sparse-block initialization may
		 * finish its bounded charge. The next new fault checks pressure
		 * again above.
		 */

		error = vn_pageio_mode(vp) == VNODE_PAGEIO_PHYSICAL ?
		    VOP_PAGEPREPARE(vp, off, len, cred) : 0;
		if (error != 0) {
			goto unlock;
		}
	}

	error = uvm_pc_getrange_cred(vp, off, PAGE_SIZE, UVM_PC_DIRECT |
	    (write ? 0 : UVM_PC_READONLY), cred, &w);
	if (error != 0)
		goto unlock;
	KASSERT(w.uw_uobj == uobj);
	if (w.uw_uobj != uobj) {
		error = EIO;
		goto put;
	}

	rw_enter(uobj->vmobjlock, RW_WRITE);
	pg = w.uw_pages[0];
	if (write) {
		if (pg->pg_filemap == NULL ||
		    (pg->pg_flags & (PG_FAKE | PG_RELEASED)))
			error = EIO;
		if (error == 0 && devvp != NULL &&
		    uvn->u_io_class == UVM_PC_IO_PHYSICAL &&
		    uvn->u_wb_devvp != devvp)
			error = EIO;
		if (error == 0) {
			/* The dependency exemption lasts only for this attempt. */
			if (budget && uvn->u_io_class == UVM_PC_IO_PHYSICAL &&
			    pg->wire_count == 0 &&
			    pressure != UVM_PC_DIRTY_BYPASS) {
				if (!uvm_pc_dirty_tryenter_user(uobj, &pg, 1))
					error = UVM_PC_RETRYDIRTY;
			} else
				uvm_pc_dirty_enter_batch(uobj, &pg, 1);
		}
		if (error == 0) {
			atomic_setbits_int(&pg->pg_flags, PG_WRITEGRANTED);
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		}
	}
	rw_exit(uobj->vmobjlock);

put:
	puterror = uvm_pc_putrange(&w, 0);
	if (error == 0 || (error == UVM_PC_RETRYDIRTY && puterror != 0))
		error = puterror;

unlock:
	if (error == UVM_PC_RETRYDIRTY && devvp == NULL) {
		/*
		 * Wiring must unwind a partial range instead of waiting on
		 * itself.
		 */
		if (flags & UVM_PC_FAULT_WIRE)
			error = ENOMEM;
		else
			domain = uvm_pc_domain_hold(vp);
	}
	vn_fault_leave(&guard);

	if (devvp != NULL) {
		if (error == UVM_PC_RETRYDIRTY) {
			/*
			 * The window, BUSY pages, VM locks, vnode lock, mount
			 * policy and fault guard are gone. Even a no-sleep recheck
			 * returns to a full map/protection lookup. A newly dependent
			 * device then gets one revalidated exempt attempt.
			 */
			error = uvm_pc_dirty_wait(devvp, 0);
			if (error == 0)
				error = ERESTART;
		}
		vrele(devvp);
		devvp = NULL;
	}

	if (epoch) {
		error = uvm_pc_fault_writewait(uvn, serial);
		if (error == 0)
			goto again;
		goto result;
	}

	if (error == UVM_PC_RETRYDIRTY) {
		error = uvm_pc_domain_wait(domain, 0);
		uvm_pc_domain_rele(domain);
		domain = NULL;
		if (error == 0 && waiting)
			goto again;
		if (error == 0)
			error = ERESTART;
	}

	if (retry) {
		/*
		 * The next attempt checks the vnode, EOF and VM locking again.
		 */
		(void)tsleep_nsec(vp, PVM, "upcfault", MSEC_TO_NSEC(1));
		if (waiting)
			goto again;
	}

result:
	if (waiting) {
		/*
		 * This fault keeps its place until preparation completes or it
		 * withdraws.
		 */
		rw_enter(uobj->vmobjlock, RW_WRITE);
		KASSERT(uvn->u_faultwait != 0);
		uvn->u_faultwait--;
		uvm_vnp_fault_activity(0);
		rw_exit(uobj->vmobjlock);
	}

	/*
	 * The machine fault handlers translate an object I/O error to SIGBUS.
	 */
	if (error == ENOSPC || error == EDQUOT)
		error = EIO;

	return error == 0 ? ERESTART : error;
}

/*
 * The caller retains its vnode, page identities, u_nio and private I/O buffer.
 * A request was reserved without waiting before any page became busy.
 * The explicit MP-only reservation keeps the existing provider route:
 * a closing device refuses submission rather than using legacy strategy.
 * Completion accounts for output and mappings independently of this thread.
 *
 * Retain any inherited kernel lock while preparing and submitting the
 * bounded batch. The completion wait sleeps and mi_switch releases and
 * restores the inherited nesting. Each group has at most eight requests.
 */
static void __attribute__((__noinline__))
uvm_pc_flush_batch(struct vnode *vp, struct vm_page **pages, int npages,
    voff_t size, struct uvm_pc_image *image, struct uvm_pc_io_batch *batch,
    int *status)
{
	int errors[UVM_PC_IO_BATCH_REQUESTS];
	int attempted[UVM_PC_IO_BATCH_REQUESTS];
	int lengths[UVM_PC_IO_BATCH_REQUESTS];
	int cursor = 0, start, n, i, j, requests, failed;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(npages > 0 && npages <= image->ui_npages);
	while (cursor < npages) {
		uvm_pc_io_batch_reset(batch);
		start = cursor;
		for (requests = 0; cursor < npages &&
		    requests < UVM_PC_IO_BATCH_REQUESTS; requests++) {
			n = uvm_pc_io_batch_prepare(batch, vp, &pages[cursor],
			    npages - cursor, size, image->ui_va + ptoa(cursor),
			    &image->ui_pages[cursor], image->ui_npages - cursor);
			if (n == 0)
				break;
			cursor += n;
		}
		if (requests == 0)
			break;
		(void)uvm_pc_io_batch_submit(batch,
		    UVM_PC_IO_MPSAFE, 1, 0);
		(void)uvm_pc_io_batch_wait(batch, INFSLP);

		n = uvm_pc_io_batch_collect(batch, errors, attempted,
		    lengths, UVM_PC_IO_MPSAFE);
		KASSERT(n == requests);
		failed = 0;
		for (i = 0, j = start; i < n; i++) {
			KASSERT(lengths[i] > 0 && lengths[i] <= cursor - j);
			if (errors[i] != 0)
				failed = 1;
			/*
			 * No member of a failed device request is known to be
			 * durable. Keep all of them dirty and return the error
			 * that this write observed. Unsubmitted aggregates
			 * may fall back to smaller requests.
			 */
			if (errors[i] == 0 ||
			    attempted[i] == UVM_PC_IO_SUBMITTED ||
			    (attempted[i] && lengths[i] == 1)) {
				while (lengths[i]-- != 0)
					status[j++] = errors[i];
			} else
				j += lengths[i];
		}
		KASSERT(j == cursor);
		if (failed) {
			break;
		}
	}
	/* Completion returned every device slot before this batch is reused. */
	uvm_pc_io_batch_put(batch);

}

/*
 * A failed write keeps its backing map and dirty charge, even when overwriting
 * initialized storage. The retry deadline delays background writes until a
 * cleaner request or timer runs. fsync can retry sooner. A failed preparation
 * without a backing map has nothing to retry.
 */
static int
uvm_pc_keep_failed(struct vm_page *pg)
{
	return pg->pg_filemap != NULL && (pg->pg_flags & PG_DIRTYCHARGED);
}

/*
 * Discard failed output only on terminal FREE without KEEPDIRTY or when the
 * caller explicitly releases the page. A worker that finds DYING or RELKILL
 * returns its dirty image to the thread draining the object after I/O.
 */
static int
uvm_pc_writeback_settle(struct vm_page *pg, int error, int discard)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT(pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE));

	if (error == 0) {
		/* Newer queued padding still needs initialization output. */
		if (!(pg->pg_flags & PG_WRITEIMAGE) || pg->pg_filemap == NULL ||
		    pg->pg_filemap->um_queue == NULL)
			atomic_clearbits_int(&pg->pg_flags, PG_INITINMEM);
		return 0;
	}
	if (error == EAGAIN || (pg->pg_flags & PG_RELEASED) || discard ||
	    !uvm_pc_keep_failed(pg))
		return 0;

	atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
	uvm_vnp_writeback_done(&uvn->u_obj, uvn->u_wb_serial, EAGAIN);
	uvn->u_cleanleft = 0;
	WRITE_ONCE(uvn->u_wb_pending, 1);
	return 1;
}

/* Release only the old image. Keep later PTEs, bytes, queues and BUSY. */
static void
uvm_pc_image_done(struct vm_page *pg, int error,
    struct uvm_pc_flush *flush)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)pg->uobject;
	struct uvm_pc_dirtyq *queue = &uvn->u_dirtyq;

	KASSERT(rw_write_held(pg->uobject->vmobjlock));
	KASSERT((pg->pg_flags & (PG_WRITEIMAGE | PG_DIRTYCHARGED |
	    PG_RELEASED)) == (PG_WRITEIMAGE | PG_DIRTYCHARGED));
	(void)uvm_pc_writeback_settle(pg, error, 0);
	if (error == 0 && pg->pg_filemap->um_queue == NULL &&
	    pg->wire_count == 0) {
		KASSERT((pg->pg_flags & PG_WRITEGRANTED) == 0);
		KASSERT(!pmap_is_modified(pg));
		uvm_pc_dirty_leave(pg);
	} else if (error != 0 || pg->pg_filemap->um_queue == NULL) {
		atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		if (error == EAGAIN && flush != NULL &&
		    pg->offset >= flush->uf_start && pg->offset < flush->uf_stop)
			queue = &flush->uf_dirtyq;
		/* Keep a newer captured generation in its current queue. */
		if (pg->pg_filemap->um_queue == NULL ||
		    queue != &uvn->u_dirtyq)
			uvm_pc_dirty_queue(pg, queue);
		WRITE_ONCE(uvn->u_wb_pending, 1);
	}
	atomic_clearbits_int(&pg->pg_flags, PG_WRITEIMAGE);
	if (pg->pg_flags & PG_WRITEIMAGEWAIT) {
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEIMAGEWAIT);
		wakeup(pg);
	}
}

/* The object lock keeps these pages and their dirty queues stable. */
static int
uvm_pc_flush_page(struct uvm_vnode *uvn, struct vm_page *pg,
    struct uvm_pc_flush *flush)
{

	return pg != NULL &&
	    (pg->pg_flags & (PG_BUSY | PG_FAKE | PG_RELEASED | PG_WRITEIMAGE |
	    PG_CLEAN)) == 0 && pg->wire_count == 0 &&
	    uvm_pc_pageout_bytes(pg, uvn->u_size) != 0 &&
	    pg->pg_filemap != NULL &&
	    pg->pg_filemap->um_class == uvn->u_io_class &&
	    (uvn->u_io_class == UVM_PC_IO_LOGICAL ||
	    uvm_pc_pageout_bytes(pg, uvn->u_size) == PAGE_SIZE) &&
	    (flush == NULL || pg->pg_filemap->um_queue == &flush->uf_dirtyq);
}

/*
 * Mapped stores enqueue pages in fault order. Select file neighbours from
 * the object tree, but only from this flush's queue. A bounded backward
 * walk starts at the first eligible page in the same transfer window, so
 * random store order does not break a contiguous file into short writes.
 * New dirt outside the captured queue is left for the next flush.
 */
static int
uvm_pc_flush_select(struct uvm_vnode *uvn, struct vm_page *first,
    voff_t stop, int maxpages, struct vm_page **pages,
    struct uvm_pc_flush *flush)
{
	struct vm_page *pg;
	voff_t off, start;
	int n;

	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	KASSERT(maxpages > 0 && maxpages <= UVM_PC_IO_MAXPAGES);
	if (!uvm_pc_flush_page(uvn, first, flush))
		return 0;
	if (flush != NULL) {
		start = first->offset - first->offset % ptoa(maxpages);
		start = MAX(start, flush->uf_start);
		while (first->offset > start) {
			pg = RBT_PREV(uvm_objtree, first);
			if (!uvm_pc_flush_page(uvn, pg, flush) ||
			    pg->offset != first->offset - PAGE_SIZE)
				break;
			first = pg;
		}
	}
	for (n = 0, pg = first, off = first->offset;
	    n < maxpages && off < stop; n++, off += PAGE_SIZE) {
		if (!uvm_pc_flush_page(uvn, pg, flush) || pg->offset != off)
			break;
		pages[n] = pg;
		pg = RBT_NEXT(uvm_objtree, pg);
	}
	return n;
}

/*
 * Synchronous flush holds a vnode lock that a worker may need for backing I/O.
 * It reserves a private buffer before marking pages busy and submits the run
 * itself. Wired pages, a partial last page, a final drain or an unavailable
 * buffer still use single-page I/O. Eligible physical output releases the live
 * pages after copying an immutable image. Other physical strategies retain
 * their range barrier and run with no upper file pages busy. A failed submitted
 * aggregate retains every dirty page. The object is locked on entry and return.
 */
/*
 * A separate stack frame limits the lifetime of the batch scratch space.
 * Set *unlocked on any object lock drop, even when returning zero. A negative
 * count ends this finite scan after an immutable-image retry was refused.
 */
static int __attribute__((__noinline__))
uvm_pc_flush_run(struct vnode *vp, struct vm_page *first, voff_t stop,
    int maxpages, int flags, struct uvm_pc_image *image, voff_t *next,
    int *firsterror, enum uvm_pc_io_lock mode, int *unlocked,
    struct uvm_pc_flush *flush)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj = &uvn->u_obj;
	struct vm_page key, *pages[UVM_PC_IO_MAXPAGES], *pg;
	struct uvm_pc_map *map;
	struct uvm_pc_io_batch *batch;
	int status[UVM_PC_IO_MAXPAGES];
	uint64_t completed = 0;
	int n, i, count, error, cluster = 1, retain, held, snapshot, detach;
	int refused = 0;
	voff_t start;
	daddr_t block;
	struct vnode *devvp;

	KASSERT(rw_write_held(uobj->vmobjlock));

	*unlocked = 0;
	if (image->ui_npages < 2 || (uvn->u_flags & UVM_VNODE_DYING) ||
	    (flags & PGO_NOWAIT) || (flags & PGO_CLEANIT) == 0)
		return 0;
	KASSERT(maxpages <= image->ui_npages);

	/* A one-page flush needs neither a tree walk nor a batch record. */
	if (flush != NULL && TAILQ_NEXT(first->pg_filemap, um_dirtyq) == NULL)
		return 0;
	n = uvm_pc_flush_select(uvn, first, stop, maxpages, pages, flush);
	if (n < 2)
		return 0;
	first = pages[0];

	/*
	 * A lower strategy may enter another filesystem or a user daemon.
	 * Give it only the independent image. Exclude new page faults, wire
	 * grants and pageout in this run until completion. The vnode lock
	 * serializes snapshots with resize and file writes.
	 */
	snapshot = first->pg_filemap->um_kind == UVM_PC_BACKING_PHYSICAL &&
	    !bio_provider_matches(vp->v_mount->mnt_io_provider,
	    first->pg_filemap->um_devvp);
	detach = !snapshot && uvn->u_io_class == UVM_PC_IO_PHYSICAL &&
	    (flags & (PGO_FREE | PGO_PDFREECLUST)) == 0;
	if (snapshot) {
		if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC |
		    UVM_VNODE_CANPERSIST | UVM_VNODE_BLOCKED |
		    UVM_VNODE_RESIZING | UVM_VNODE_WRITEIMAGE)) !=
		    (UVM_VNODE_VALID | UVM_VNODE_PC | UVM_VNODE_CANPERSIST) ||
		    uvn->u_wiring != 0 || uvn->u_nio != 0)
			return 0;
		n = uvm_pc_cluster_pages(pages, n, uvn->u_size);
		if (n < 2)
			return 0;
		start = first->offset;
		block = first->pg_filemap->um_segs[0].us_block;
		devvp = first->pg_filemap->um_devvp;
		uvn->u_wb_first = start;
		uvn->u_wb_end = start + ptoa(n);
		uvn->u_flags |= UVM_VNODE_WRITEIMAGE;
		uvm_vnp_wire_activity(1);
	}
	*next = first->offset + ptoa(n);

	/*
	 * This optional reservation cannot wait for work that may need the
	 * locked vnode.
	 */
	batch = !snapshot && uvn->u_io_class == UVM_PC_IO_PHYSICAL ?
	    uvm_pc_io_batch_tryget(vp, pages, n) : NULL;
	for (i = 0; i < n; i++) {
		pg = pages[i];
		if (flush != NULL)
			uvm_pc_dirty_queue(pg, &uvn->u_dirtyq);
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_flushrun");
		pmap_page_protect(pg, PROT_NONE);
		uvm_pc_assert_charged(pg);
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
		pmap_clear_modify(pg);
		status[i] = EAGAIN;
		if (snapshot || detach) {
			uvm_pc_image_copy(pg, image->ui_pages[i],
			    image->ui_va + ptoa(i));
			if (snapshot)
				uvm_pc_unbusy(pg, 0);
			else
				uvm_pc_image_release(pg);
		}
	}

	uvn->u_nio++;
	*unlocked = 1;
	rw_exit(uobj->vmobjlock);
	if (snapshot) {
		error = uvm_pc_cluster_image(vp, devvp, start, block, ptoa(n),
		    image->ui_va, mode);
		rw_enter(uobj->vmobjlock, RW_WRITE);
		if (error == EAGAIN) {
			/*
			 * No output was submitted. The range barrier still
			 * excludes new stores, so restore the same captured
			 * entries for the caller's single-page fallback.
			 */
			if (flush != NULL) {
				for (i = n - 1; i >= 0; i--) {
					map = pages[i]->pg_filemap;
					KASSERT(map->um_queue == &uvn->u_dirtyq);
					TAILQ_REMOVE(map->um_queue, map, um_dirtyq);
					map->um_queue = &flush->uf_dirtyq;
					TAILQ_INSERT_HEAD(map->um_queue, map, um_dirtyq);
				}
			}
			uvn->u_flags &= ~UVM_VNODE_WRITEIMAGE;
			if (uvn->u_flags & UVM_VNODE_WRITEIMAGEWAIT) {
				uvn->u_flags &= ~UVM_VNODE_WRITEIMAGEWAIT;
				wakeup(&uvn->u_wb_first);
			}
			uvm_vnp_wire_activity(0);
			*next = start + PAGE_SIZE;
			uvm_pc_iodone(uvn);
			return 0;
		}
		/*
		 * An unsuccessful page-daemon selection may briefly mark a
		 * page busy before noticing the barrier. Wait without holding
		 * any pages busy. A fresh lookup starts every pass.
		 * The vnode lock excludes truncate/invalidate, the dirty
		 * charge prevents clean reclaim, and u_nio keeps the
		 * object attached.
		 */
retry_snapshot:
		key.offset = start;
		pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
		for (i = 0; i < n; i++, pg = RBT_NEXT(uvm_objtree, pg)) {
			KASSERT(pg != NULL && pg->offset == start + ptoa(i) &&
			    pg->pg_filemap != NULL &&
			    !(pg->pg_flags & (PG_CLEAN | PG_RELEASED)));
			if (pg->pg_flags & PG_BUSY) {
				uvm_pagewait(pg, uobj->vmobjlock, "upc_img");
				rw_enter(uobj->vmobjlock, RW_WRITE);
				goto retry_snapshot;
			}
			pages[i] = pg;
		}
		uvn->u_flags &= ~UVM_VNODE_WRITEIMAGE;
		if (uvn->u_flags & UVM_VNODE_WRITEIMAGEWAIT) {
			uvn->u_flags &= ~UVM_VNODE_WRITEIMAGEWAIT;
			wakeup(&uvn->u_wb_first);
		}
		uvm_vnp_wire_activity(0);
		for (i = 0; i < n; i++) {
			pg = pages[i];
			uvm_page_busy_enter(pg);
			UVM_PAGE_OWN(pg, "upc_flushrun");
			status[i] = error;
		}
		rw_exit(uobj->vmobjlock);
		cluster = 0;
	}

	if (batch != NULL) {
		uvm_pc_flush_batch(vp, pages, n, uvn->u_size, image,
		    batch, status);
		/*
		 * Only resource refusals and unsubmitted pages need page retry.
		 */
		cluster = 0;
	}

	/*
	 * All detached pages already have saved bytes.
	 * Never recopy live pages.
	 */
	if (detach)
		cluster = 0;
	for (i = 0; i < n; ) {
		if (status[i] != EAGAIN) {
			i++;
			continue;
		}
		count = 0;
		if (cluster) {
			held = uvn->u_io_class == UVM_PC_IO_LOGICAL &&
			    !vn_logical_mpsafe(vp->v_op) ?
			    vfs_kernel_enter() : 0;
			count = uvm_pc_pageout_cluster(vp, &pages[i],
			    n - i, uvn->u_size, image->ui_va, image->ui_pages,
			    image->ui_npages, &error,
			    uvn->u_io_class == UVM_PC_IO_LOGICAL &&
			    !vn_logical_mpsafe(vp->v_op) ?
			    UVM_PC_IO_LOCKED : mode);
			if (held)
				KERNEL_UNLOCK();
		}
		if (count != 0 && (error == 0 ||
		    (uvn->u_io_class != UVM_PC_IO_LOGICAL &&
		    error != EAGAIN))) {
			while (count-- != 0)
				status[i++] = error;
			continue;
		}
		if (count != 0)
			cluster = 0;
		/* writepage drops and reacquires the object lock around I/O. */
		rw_enter(uobj->vmobjlock, RW_WRITE);
		status[i] = uvm_pc_writepage(uobj, pages[i],
		    image->ui_va + ptoa(i), image->ui_pages[i],
		    mode == UVM_PC_IO_MPSAFE, detach);
		rw_exit(uobj->vmobjlock);
		i++;
	}

	rw_enter(uobj->vmobjlock, RW_WRITE);
	for (i = 0; i < n; i++) {
		pg = pages[i];
		error = status[i];
		if (error == 0)
			completed += uvm_pc_pageout_bytes(pg, uvn->u_size);
		if (error != 0) {
			if (*firsterror == 0)
				*firsterror = error;
			if (error != EAGAIN)
				vbioerror_set(vp, error);
		}
		if (pg->pg_flags & PG_WRITEIMAGE) {
			refused |= error == EAGAIN;
			uvm_pc_image_done(pg, error, flush);
			if (flags & PGO_DEACTIVATE)
				uvm_pagedeactivate(pg);
			continue;
		}
		KASSERT(pg->wire_count == 0);
		retain = uvm_pc_writeback_settle(pg, error, 0);
		/*
		 * Before taking the image we revoked writable PTEs and
		 * cleared the hardware modify bit. A subsequent store
		 * belongs to the next writeback, even if this one succeeded.
		 */
		if (error == 0 && !pmap_is_modified(pg)) {
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
			uvm_pc_dirty_leave(pg);
		} else
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		if (error != 0 && error != EAGAIN && !retain) {
			uvm_pc_free(pg);
		} else if ((flags & PGO_FREE) && (pg->pg_flags & PG_CLEAN))
			uvm_pc_free(pg);
		else {
			uvm_pc_unbusy(pg, 0);
			if (flags & PGO_DEACTIVATE)
				uvm_pagedeactivate(pg);
		}
	}

	uvm_pc_dirty_completed(uobj, completed);
	uvm_pc_iodone(uvn);

	return refused ? -n : n;
}

/*
 * The caller keeps its vnode lock (or exclusive access while the pager is
 * being drained), and has released every local BUSY page and I/O reference.
 * Only byte offsets may survive this boundary: reclaim can remove any unbusy
 * tree successor. Only yield when the scheduler requests service. An
 * unconditional yield every 64 pages makes short scans release and reacquire
 * the kernel lock even when the thread has not exhausted its time slice.
 * Return nonzero exactly when the object lock was dropped and reacquired.
 */
static int
uvm_pc_scan_yield(struct uvm_object *uobj)
{
	KASSERT(rw_write_held(uobj->vmobjlock));

	/* The object lock need only be dropped if sched_pause() would yield. */
	if ((curcpu()->ci_schedstate.spc_schedflags & SPCF_SHOULDYIELD) == 0)
		return 0;

	rw_exit(uobj->vmobjlock);
	yield();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	return 1;
}

/*
 * The vnode is locked but the cleaner may still inspect its object. Pin a
 * private provider image under the object lock since its last dirty page may
 * be written during the flush. A hardware reserve holds no object pointer.
 */
static int
uvm_pc_flush_reserve(struct uvm_vnode *uvn, struct uvm_pc_image *image)
{
	struct uvm_object *uobj = &uvn->u_obj;

	int held;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	if (uvn->u_write_prepared == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	if (uvn->u_private_image != NULL) {
		KASSERT(!(uvn->u_write_prepared & UVM_PC_PRIVATE_BORROWED));
		uvn->u_write_prepared |= UVM_PC_PRIVATE_BORROWED;
		*image = *uvn->u_private_image;
		rw_exit(uobj->vmobjlock);
		return 1;
	}
	KASSERT(uvn->u_io_class == UVM_PC_IO_PHYSICAL);
	rw_exit(uobj->vmobjlock);
	held = vfs_kernel_enter();
	uvm_pc_terminal_image_get(image, UVM_PC_IO_PHYSICAL);
	if (held)
		KERNEL_UNLOCK();
	return 0;
}

/*
 * Wired pages retain late stores and their charge until mappings are revoked.
 */
static int
uvm_pc_flush_scan(struct vnode *vp, voff_t start, voff_t stop, int flags,
    const struct uvm_pc_image *domain_image, enum uvm_pc_io_lock mode,
    struct uvm_pc_flush *flush)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj = &uvn->u_obj;
	struct vm_page key, *pg = NULL, *nextpg;
	struct uvm_pc_map *map;
	struct uvm_pc_image image = { 0 };
	voff_t next, resume, singleoff = stop;
	size_t valid;
	unsigned int scanned = 0, runpages, maxpages = MAXPHYS / PAGE_SIZE;
	struct vnode *devvp = NULL;
	int error, firsterror = 0, terminal, discard, needwrite, needimage = 0;
	int retain, terminal_discard, borrowed = 0, held, mdheld = 0;
	int logical = uvn->u_io_class == UVM_PC_IO_LOGICAL;
	int lookup = 1, unlocked, nrun, detach;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE || vp->v_op == &dead_vops);

	terminal = (uvn->u_flags & UVM_VNODE_DYING) != 0;
	terminal_discard = terminal &&
	    (flags & (PGO_FREE|PGO_KEEPDIRTY)) == PGO_FREE;
	detach = !terminal && uvn->u_io_class == UVM_PC_IO_PHYSICAL &&
	    (flags & (PGO_FREE | PGO_PDFREECLUST)) == 0;

	/*
	 * No local page is busy and the object is unlocked while the caller
	 * drains outstanding jobs.
	 */
	if (flush == NULL && (flags & PGO_NOWAIT) == 0)
		(void)uvm_pc_job_reap(uobj, UVM_PC_REAP_DRAIN,
		    mode == UVM_PC_IO_MPSAFE);

	/* The vnode lock keeps EOF stable through image reservation and I/O. */
	if ((flags & PGO_CLEANIT) && (flags & PGO_NOWAIT) == 0) {
#if defined(__HAVE_PMAP_DIRECT)
		needimage = PMAP_PREFER_ALIGN() != 0;
#else
		needimage = 1;
#endif
		if (logical || detach)
			needimage = 1;
		if ((uvn->u_size & PAGE_MASK) && start < uvn->u_size &&
		    stop > trunc_page(uvn->u_size))
			needimage = 1;
	}

	if (needimage && logical) {
		KASSERT(domain_image != NULL);
		image = *domain_image;
	} else if (needimage && terminal) {
		borrowed = uvm_pc_flush_reserve(uvn, &image);
	} else if (!terminal && (flags & PGO_CLEANIT) &&
	    (flags & PGO_NOWAIT) == 0) {
		/* Reserve a full transfer image before taking file pages busy. */
		error = uvm_pc_image_get_size(&image, MAXBSIZE, 0);
		/*
		 * The hardware-only shared reserve cannot recurse through a
		 * filesystem. Opaque providers borrow their independent
		 * image. Older jobs were drained before reservation.
		 * Remaining threads holding busy pages have independent
		 * worker/fill images. This terminal image may remain held
		 * during a BUSY wait.
		 */
		if (error != 0 && needimage)
			borrowed = uvm_pc_flush_reserve(uvn, &image);
	}

	/*
	 * The first installed backing map fixes the object's device through
	 * reclaim. The vnode lock and mount keep its device reference live.
	 * Resolve the adapter's byte limit before taking any page busy.
	 */
	if (image.ui_npages > 1 && !logical && !terminal) {
		rw_enter(uobj->vmobjlock, RW_READ);
		devvp = uvn->u_wb_devvp;
		rw_exit(uobj->vmobjlock);
		if (devvp == NULL)
			maxpages = 1;
		else {
			held = vfs_kernel_enter();
			maxpages = atop(bio_pageio_maxsize(devvp,
			    vp->v_mount->mnt_stat.f_iosize));
			if (held)
				KERNEL_UNLOCK();
		}
	}

	rw_enter(uobj->vmobjlock, RW_WRITE);
	/*
	 * A saved successor has no BUSY claim and needs the object lock.
	 * Save offsets across unlocks. After I/O a retained BUSY page
	 * can anchor a fresh successor walk.
	 */
	for (next = start; flush != NULL || next < stop; ) {
#ifdef MULTIPROCESSOR
retry:
#endif
		if (flush != NULL) {
			map = TAILQ_FIRST(&flush->uf_dirtyq);
			if (map == NULL)
				break;
			pg = map->um_page;
			KASSERT(pg != NULL && pg->pg_filemap == map);
			KASSERT(map->um_queue == &flush->uf_dirtyq);
			KASSERT(pg->offset >= start && pg->offset < stop);
		} else if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL || pg->offset >= stop)
			break;
		nextpg = flush != NULL ? NULL : RBT_NEXT(uvm_objtree, pg);
#ifdef MULTIPROCESSOR
		/*
		 * Take the kernel lock for machine-dependent work on this
		 * wired page.
		 */
		if (pg->wire_count != 0 && !_kernel_lock_held()) {
			if (flags & PGO_NOWAIT) {
				if (firsterror == 0)
					firsterror = EAGAIN;
				next = pg->offset + PAGE_SIZE;
				goto nextpage;
			}
			pg = nextpg = NULL;
			lookup = 1;
			rw_exit(uobj->vmobjlock);
			mdheld = vfs_kernel_enter();
			rw_enter(uobj->vmobjlock, RW_WRITE);
			goto retry;
		}
#endif

		if (scanned == UPC_SCAN_BATCH) {
			if (flags & PGO_NOWAIT) {
				if (firsterror == 0)
					firsterror = EAGAIN;
				break;
			}
			/* The current page has not been visited yet. */
			nextpg = pg;
			if (uvm_pc_scan_yield(uobj)) {
				pg = nextpg = NULL;
				lookup = 1;
			}
			scanned = 0;
			goto nextpage;
		}

		resume = next;
		scanned++;
		next = pg->offset;
		if (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			if (flags & (PGO_NOWAIT|UPC_SKIPBUSY)) {
				if (firsterror == 0)
					firsterror = EAGAIN;
				next += PAGE_SIZE;
				goto nextpage;
			}
			if (uvm_pc_job_promote_locked(uobj)) {
				next = resume;
				pg = nextpg = NULL;
				lookup = 1;
				goto nextpage;
			}
			next = resume;
			nextpg = NULL;
			lookup = 1;
			if (pg->pg_flags & PG_WRITEIMAGE) {
				atomic_setbits_int(&pg->pg_flags,
				    PG_WRITEIMAGEWAIT);
				rwsleep_nsec(pg, uobj->vmobjlock,
				    PVM | PNORELOCK, "upc_flush", INFSLP);
			} else
				uvm_pagewait(pg, uobj->vmobjlock, "upc_flush");
			pg = NULL;
			rw_enter(uobj->vmobjlock, RW_WRITE);
			goto nextpage;
		}

		next += PAGE_SIZE;
		discard = (flags & PGO_FREE) && !(flags & PGO_CLEANIT);
		if (pg->offset >= round_page(uvn->u_size) &&
		    (pg->pg_flags & PG_INITINMEM) == 0)
			discard = 1;
		if (discard) {
			if (flush != NULL)
				uvm_pc_dirty_queue(pg, &uvn->u_dirtyq);
			if (pg->wire_count != 0 && !terminal) {
				if (firsterror == 0)
					firsterror = EBUSY;
				goto nextpage;
			}
			uvm_pc_free(pg);
			goto nextpage;
		}

		/*
		 * Clean executable/read-only mappings need no protection churn.
		 */
		if ((flags & PGO_FREE) == 0 &&
		    (pg->pg_flags & (PG_CLEAN|PG_WRITEGRANTED)) == PG_CLEAN &&
		    !pmap_is_modified(pg)) {
			if (flush != NULL)
				uvm_pc_dirty_queue(pg, &uvn->u_dirtyq);
			if (flags & PGO_DEACTIVATE)
				uvm_pagedeactivate(pg);
			goto nextpage;
		}

		if (!terminal && (flags & PGO_CLEANIT) &&
		    (flags & PGO_NOWAIT) == 0 && pg->offset != singleoff) {
			/*
			 * Rejected pages also consume the scan budget for this
			 * lock acquisition.
			 */
			runpages = MIN((unsigned int)image.ui_npages, maxpages);
			runpages = MIN(runpages, UPC_SCAN_BATCH - scanned);
			if (runpages >= 2) {
				scanned += runpages;
				nrun = uvm_pc_flush_run(vp, pg, stop, runpages,
				    flags, &image, &next, &firsterror, mdheld ?
				    UVM_PC_IO_LOCKED : mode, &unlocked, flush);
				if (nrun < 0)
					break;
				if (unlocked) {
					/* A refused snapshot also dropped the lock. */
					if (nrun == 0) {
						singleoff = next - PAGE_SIZE;
						next = resume;
					}
					pg = nextpg = NULL;
					lookup = 1;
					goto nextpage;
				}
				KASSERT(nrun == 0);
			}
		}

		error = retain = 0;
		/*
		 * Consume this entry once, including wired pages that must
		 * retain their charge. Later dirt stays on the normal queue.
		 */
		if (flush != NULL)
			uvm_pc_dirty_queue(pg, &uvn->u_dirtyq);
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_flush");
		if (pg->wire_count == 0 || terminal) {
			pmap_page_protect(pg, PROT_NONE);
			atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
		}

		/*
		 * Removal can harvest a last store from a formerly wired PTE.
		 */
		uvm_pc_assert_charged(pg);
		if (pmap_is_modified(pg))
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		needwrite = (flags & PGO_CLEANIT) &&
		    (pg->pg_flags & PG_CLEAN) == 0;
		if (needwrite && (flags & PGO_NOWAIT)) {
			/*
			 * Daemon submission uses put(). This entry never
			 * queues.
			 */
			if (firsterror == 0)
				firsterror = EAGAIN;
			uvm_pc_unbusy(pg, 0);
			goto nextpage;
		}

		if (needwrite) {
			KASSERT(!needimage || image.ui_va != 0);
			valid = uvm_pc_pageout_bytes(pg, uvn->u_size);
			pmap_clear_modify(pg);
			uvn->u_nio++;
			/* This BUSY page or its IMAGE token survives the unlock. */
			nextpg = NULL;
			error = uvm_pc_writepage(uobj, pg, image.ui_va,
			    image.ui_page, mode == UVM_PC_IO_MPSAFE &&
			    mdheld == 0 && pg->wire_count == 0, detach);
			nextpg = flush != NULL ? NULL : RBT_NEXT(uvm_objtree, pg);
			/*
			 * Terminal disposal cannot silently lose a refused
			 * write.
			 */
			if (terminal_discard && error == EAGAIN)
				error = EIO;
			if (error != 0 && firsterror == 0)
				firsterror = error;
			if (pg->pg_flags & PG_WRITEIMAGE) {
				if (error == 0)
					uvm_pc_dirty_completed(uobj, valid);
				else if (error != EAGAIN)
					vbioerror_set(vp, error);
				uvm_pc_image_done(pg, error, flush);
				uvm_pc_iodone(uvn);
				if (flags & PGO_DEACTIVATE)
					uvm_pagedeactivate(pg);
				/* A refused offset stays captured until flush ends. */
				if (error == EAGAIN)
					break;
				goto nextpage;
			}
			retain = uvm_pc_writeback_settle(pg, error,
			    terminal_discard);

			/*
			 * I/O waiters must see the write error before the last
			 * u_nio reference is dropped.
			 */
			if (error != 0 && error != EAGAIN)
				vbioerror_set(vp, error);
			uvm_pc_iodone(uvn);
			/*
			 * Last munlock may run while this BUSY page is in I/O.
			 */
			if (pg->wire_count == 0) {
				pmap_page_protect(pg, PROT_NONE);
				atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
			}
			if (error == 0 && !pmap_is_modified(pg)) {
				atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
				uvm_pc_dirty_completed(uobj, valid);
			} else
				atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		}

		if ((pg->pg_flags & PG_CLEAN) && pg->wire_count == 0)
			uvm_pc_dirty_leave(pg);
		if (error != 0 && error != EAGAIN && pg->wire_count == 0 &&
		    !retain) {
			uvm_pc_free(pg);
			goto nextpage;
		}
		if ((flags & PGO_FREE) &&
		    (pg->wire_count == 0 || terminal) &&
		    ((pg->pg_flags & PG_CLEAN) || terminal_discard)) {
			uvm_pc_free(pg);
		} else {
			uvm_pc_unbusy(pg, 0);
			if (flags & PGO_DEACTIVATE)
				uvm_pagedeactivate(pg);
		}

nextpage:
		if (mdheld) {
			pg = nextpg = NULL;
			lookup = 1;
			rw_exit(uobj->vmobjlock);
			if (mdheld)
				KERNEL_UNLOCK();
			mdheld = 0;
			rw_enter(uobj->vmobjlock, RW_WRITE);
		}
		if (!lookup)
			pg = nextpg;
	}
	rw_exit(uobj->vmobjlock);
	if (mdheld)
		KERNEL_UNLOCK();

	if (borrowed) {
		struct uvm_pc_image *private;

		rw_enter(uobj->vmobjlock, RW_WRITE);
		KASSERT(uvn->u_write_prepared & UVM_PC_PRIVATE_BORROWED);
		KASSERT(uvn->u_private_image->ui_va == image.ui_va);
		uvn->u_write_prepared &= ~UVM_PC_PRIVATE_BORROWED;
		private = uvm_pc_reserve_reclaim(uvn);
		rw_exit(uobj->vmobjlock);
		uvm_pc_reserve_free(private);
	} else if (image.ui_va != 0 && domain_image == NULL) {
		uvm_pc_image_put(&image);
	}
	return firsterror;
}

/*
 * Take the kernel lock before locking the object on machines that require
 * it.
 */
static int
uvm_pc_flush_pages_locked(struct vnode *vp, voff_t start, voff_t stop, int flags,
    const struct uvm_pc_image *domain_image, enum uvm_pc_io_lock mode,
    struct uvm_pc_flush *flush)
{
	int error, held = 0;

	if (!pmap_mpsafe_io_copy()) {
		held = vfs_kernel_enter();
		mode = UVM_PC_IO_LOCKED;
	}
	error = uvm_pc_flush_scan(vp, start, stop, flags, domain_image, mode,
	    flush);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Saved filesystem output is separate from the live cached pages and their
 * dirty charges.
 */
int
uvm_pc_logical_sync(struct vnode *vp)
{
	const struct vnode_pageout_ops *ops = vp->v_op->vop_pageout_ops;
	int error, held;

	if (ops == NULL || ops->vu_sync == NULL)
		return 0;
	held = vfs_kernel_enter();
	error = ops->vu_sync(vp);
	if (held)
		KERNEL_UNLOCK();
	if (error == EAGAIN || error == EINPROGRESS)
		error = EIO;
	if (error != 0) {
		vbioerror_set(vp, error);
		uvm_pc_writeback_error(vp, 0, error);
	}
	return error;
}

/* Discard retained output only on explicit discard or final teardown. */
static void
uvm_pc_logical_discard(struct vnode *vp, off_t start, u_quad_t len)
{
	const struct vnode_pageout_ops *ops = vp->v_op->vop_pageout_ops;

	int held;

	if (ops != NULL && ops->vu_discard != NULL) {
		held = vfs_kernel_enter();
		ops->vu_discard(vp, start, len);
		if (held)
			KERNEL_UNLOCK();
	}
	if (start == 0 && len == 0)
		KASSERT(READ_ONCE(vp->v_syncer_retained) == 0);
}

/*
 * FFS has metadata and drive-cache work after its data snapshot. Keep new
 * cleaner output closed through that boundary, without excluding mapped stores.
 * The exclusive vnode lock serializes callers and keeps the object attached.
 */
struct uvm_vnode *
uvm_pc_fsync_enter(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);

	if (uvn == NULL || !uvm_pc_enabled(vp))
		return NULL;
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	uvn->u_fsync++;
	rw_exit(uvn->u_obj.vmobjlock);
	return uvn;
}

void
uvm_pc_fsync_leave(struct uvm_vnode *uvn)
{
	int pending;

	if (uvn == NULL)
		return;
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	KASSERT(uvn->u_fsync != 0);
	uvn->u_fsync--;
	pending = READ_ONCE(uvn->u_wb_pending) || READ_ONCE(uvn->u_sync_pending);
	uvm_pc_clean_idle(uvn);
	rw_exit(uvn->u_obj.vmobjlock);
	if (pending)
		uvm_pc_cleaner_request();
}

static int
uvm_pc_flush_begin(struct uvm_vnode *uvn, struct uvm_pc_flush *flush,
    voff_t start, voff_t stop, enum uvm_pc_io_lock mode)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct uvm_pc_map *map, *next;
	int pages;

	memset(flush, 0, sizeof(*flush));
	TAILQ_INIT(&flush->uf_dirtyq);
	flush->uf_start = start;
	flush->uf_stop = stop;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flush == NULL);
	/*
	 * This lock acquisition is the cutoff. Granting new writable PTEs
	 * remains possible, but background selection cannot take either
	 * these entries or new ones while this flush is active.
	 */
	uvn->u_flush = flush;
	TAILQ_FOREACH_SAFE(map, &uvn->u_dirtyq, um_dirtyq, next) {
		KASSERT(map->um_page != NULL);
		if (map->um_page->offset >= start && map->um_page->offset < stop)
			uvm_pc_dirty_queue(map->um_page, &flush->uf_dirtyq);
	}
	uvm_pc_job_capture(uobj, flush);
	if (uvn->u_io_class == UVM_PC_IO_LOGICAL)
		uvm_pc_sync_cancel(uobj);
	rw_exit(uobj->vmobjlock);

	/*
	 * An older image must finish before output of newer captured contents
	 * at the same offset. Completion can return a refused captured page
	 * to this work queue before removing the job from this flush.
	 */
	uvm_pc_job_wait(uobj, flush, mode == UVM_PC_IO_MPSAFE);
	rw_enter(uobj->vmobjlock, RW_WRITE);
	pages = !TAILQ_EMPTY(&flush->uf_dirtyq);
	rw_exit(uobj->vmobjlock);
	return pages;
}

static void
uvm_pc_flush_end(struct uvm_vnode *uvn, struct uvm_pc_flush *flush)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct uvm_pc_map *map;
	int pending;

	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flush == flush && flush->uf_jobs == 0);
	/* Reservation failure leaves the captured pages for a later call. */
	while ((map = TAILQ_FIRST(&flush->uf_dirtyq)) != NULL) {
		uvm_pc_dirty_queue(map->um_page, &uvn->u_dirtyq);
		WRITE_ONCE(uvn->u_wb_pending, 1);
	}
	uvn->u_flush = NULL;
	uvn->u_cleanleft = 0;
	pending = READ_ONCE(uvn->u_wb_pending) || READ_ONCE(uvn->u_sync_pending);
	uvm_pc_clean_idle(uvn);
	rw_exit(uobj->vmobjlock);
	if (pending)
		uvm_pc_cleaner_request();
}

static int
uvm_pc_flush_impl(struct vnode *vp, voff_t start, voff_t stop, int flags,
    enum uvm_pc_io_lock mode)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_pc_job *domain = NULL;
	struct uvm_pc_image image;
	struct uvm_pc_flush captured, *flush = NULL;
	int error = 0, finish, terminal, terminal_discard, logical, pages = 1;

	/*
	 * Capture work before any wait, then reserve images before making
	 * local pages busy. FREE/DEACTIVATE and teardown still visit resident
	 * pages, including clean ones that do not appear on the dirty queue.
	 */
	terminal = (uvn->u_flags & UVM_VNODE_DYING) != 0;
	terminal_discard = terminal &&
	    (flags & (PGO_FREE|PGO_KEEPDIRTY)) == PGO_FREE;
	logical = uvn->u_io_class == UVM_PC_IO_LOGICAL;
	if (!terminal && (flags & (PGO_CLEANIT | PGO_FREE | PGO_DEACTIVATE |
	    PGO_NOWAIT | UPC_SKIPBUSY)) == PGO_CLEANIT) {
		flush = &captured;
		pages = uvm_pc_flush_begin(uvn, flush, start, stop, mode);
	} else if (logical && !(flags & PGO_NOWAIT)) {
		/* This thread completes the drained batch. */
		rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
		uvm_pc_sync_cancel(&uvn->u_obj);
		rw_exit(uvn->u_obj.vmobjlock);
	}

	if (logical && pages &&
	    (flags & PGO_CLEANIT) && !(flags & PGO_NOWAIT)) {
		error = uvm_pc_domain_enter(vp,
		    (terminal ? UVM_PC_DOMAIN_TERMINAL : 0) |
		    (flush != NULL ? UVM_PC_DOMAIN_DRAINED : 0), &domain);
		if (error != 0) {
			/*
			 * During teardown, submit the I/O or keep the pages
			 * busy.
			 */
			if (terminal_discard) {
				vbioerror_set(vp, error);
				(void)uvm_pc_flush_pages_locked(vp, start, stop,
				    (flags & ~PGO_CLEANIT) | PGO_FREE,
				    NULL, mode, NULL);
				uvm_pc_logical_discard(vp, 0, 0);
			}
			goto out;
		}
	}

	if (domain != NULL)
		uvm_pc_domain_image(domain, &image);
	if (pages)
		error = uvm_pc_flush_pages_locked(vp, start, stop, flags,
		    domain != NULL ? &image : NULL, mode, flush);

	if (logical && !(flags & PGO_NOWAIT)) {
		if ((flags & PGO_CLEANIT) &&
		    (terminal || !(flags & PGO_SYNCFILE))) {
			finish = uvm_pc_logical_sync(vp);
			if (error == 0)
				error = finish;
		}
		if (terminal_discard)
			uvm_pc_logical_discard(vp, 0, 0);
		else if (error == 0 && (flags & PGO_FREE) &&
		    !(flags & PGO_CLEANIT))
			uvm_pc_logical_discard(vp, start,
			    stop == LLONG_MAX ? 0 : stop - start);
	}
	uvm_pc_domain_leave(domain);

out:
	if (flush != NULL) {
		/* Keep new submissions closed through the provider boundary. */
		if (flush->uf_error != 0)
			error = flush->uf_error;
		uvm_pc_flush_end(uvn, flush);
	}
	return error;
}

static int
uvm_pc_flush_locked(struct vnode *vp, voff_t start, voff_t stop, int flags,
    enum uvm_pc_io_lock mode)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct vnode *devvp;
	int error;

	error = uvm_pc_flush_impl(vp, start, stop, flags, mode);
	if ((flags & PGO_SYNCIO) && uvn != NULL) {
		devvp = uvn->u_wb_devvp;
		uvm_pc_trace(UVM_PC_TRACE_SYNC,
		    devvp != NULL ? devvp->v_rdev : NODEV,
		    uvn->u_fileid, start, stop - start, error);
	}
	return error;
}

int
uvm_pc_pending_padding(struct vnode *vp, off_t allocated_end)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct vm_page key, *pg;
	int pending = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(allocated_end >= 0);

	if (uvn == NULL)
		return 0;
	rw_enter(uvn->u_obj.vmobjlock, RW_READ);
	key.offset = round_page(uvn->u_size);
	for (pg = RBT_NFIND(uvm_objtree, &uvn->u_obj.memt, &key);
	    pg != NULL && pg->offset < (voff_t)allocated_end;
	    pg = RBT_NEXT(uvm_objtree, pg)) {
		if (PAGE_SIZE <= (voff_t)allocated_end - pg->offset &&
		    uvm_pc_pageout_bytes(pg, uvn->u_size) == PAGE_SIZE) {
			pending = 1;
			break;
		}
	}
	rw_exit(uvn->u_obj.vmobjlock);
	return pending;
}

int
uvm_pc_flush(struct vnode *vp, off_t off, size_t len, int flags)

{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	voff_t start, stop;
	enum uvm_pc_io_lock mode = UVM_PC_IO_LOCKED;
	int clean, pflags;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (uvn == NULL)
		return 0;
	if (off < 0 || (len != 0 && (u_int64_t)off > LLONG_MAX - PAGE_MASK - len))
		return EINVAL;

	/*
	 * Writable grants are charged before installing the PTE and stay
	 * charged until revocation and successful cleaning. With no charged
	 * pages or I/O, a metadata-only fsync need not visit resident pages.
	 * Discard must still remove clean pages. Active I/O must still drain.
	 */
	if ((flags & UVM_PC_DISCARD) == 0) {
		rw_enter(uvn->u_obj.vmobjlock, RW_READ);
		clean = uvn->u_dirty_pages == 0 && uvn->u_nio == 0 &&
		    !READ_ONCE(vp->v_syncer_retained) &&
		    !READ_ONCE(uvn->u_sync_pending);
		rw_exit(uvn->u_obj.vmobjlock);
		if (clean)
			return 0;
	}

	start = trunc_page((voff_t)off);
	stop = len ? round_page((voff_t)off + len) : (voff_t)LLONG_MAX;
	pflags = flags & UVM_PC_DISCARD ? PGO_FREE : PGO_CLEANIT;
	if (flags & UVM_PC_NOWAIT)
		pflags |= PGO_NOWAIT;
	else
		pflags |= PGO_SYNCIO;
#ifdef MULTIPROCESSOR
	/* The flag records the selected I/O path, not the kernel-lock state. */
	if ((flags & UVM_PC_ADMITTED) || !_kernel_lock_held())
		mode = UVM_PC_IO_MPSAFE;
#endif
	return uvm_pc_flush_locked(vp, start, stop, pflags, mode);
}

/*
 * The object is write locked on entry and return. The caller has no busy pages.
 */
boolean_t
uvm_pc_flush_object(struct uvm_object *uobj, voff_t start, voff_t stop,
    int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vnode *vp = uvn->u_vnode;
	struct mount *mp = NULL;
	enum uvm_pc_io_lock mode = UVM_PC_IO_LOCKED;
	int locked, error, admitted = 0, held = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));

	if (flags & PGO_ALLPAGES) {
		start = 0;
		stop = (voff_t)LLONG_MAX;
	} else {
		start = trunc_page(start);
		stop = round_page(stop);
	}

	rw_exit(uobj->vmobjlock);
	locked = VOP_ISLOCKED(vp) == LK_EXCLUSIVE;
	if (locked)
		error = 0;
	else if (flags & PGO_NOWAIT)
		error = vn_lock(vp, LK_EXCLUSIVE | LK_NOWAIT);
	else
		error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);

	if (error == 0) {
		/* The vnode lock stabilizes the mount pointer. */
		if (!cold && panicstr == NULL &&
		    (vp->v_op->vop_flags & VOP_FSYNC_LAZY_MPSAFE) &&
		    (vn_pageio_mode(vp) == VNODE_PAGEIO_PHYSICAL ||
		    vn_logical_mpsafe(vp->v_op))) {
			mp = vp->v_mount;
			if (mp != NULL)
				admitted = vfs_mount_read_enter(mp, NULL);
		}
		if (!admitted)
			held = vfs_kernel_enter();
#ifdef MULTIPROCESSOR
		if (admitted || !_kernel_lock_held())
			mode = UVM_PC_IO_MPSAFE;
#endif
		if (!uvm_pc_enabled(vp) && (flags & PGO_CLEANIT))
			error = EIO;
		else
			error = uvm_pc_flush_locked(vp, start, stop, flags,
			    mode);
		if (admitted)
			vfs_mount_read_leave(mp);
		if (!locked)
			VOP_UNLOCK(vp);
		if (held)
			KERNEL_UNLOCK();
	}

	rw_enter(uobj->vmobjlock, RW_WRITE);
	return error == 0;
}

/*
 * The filesystem holds the kernel lock, a vnode reference and the exclusive
 * vnode lock from begin through commit or abort. It starts with no local busy
 * page, window or write preparation. It can fetch remote attributes during this
 * interval. An RPC completion cannot begin revalidation with one of this
 * vnode's pages busy. An absent or invalid object has no cached data to
 * invalidate and needs neither attach nor GETATTR. A temporary reference keeps
 * an existing object valid even if its reference count had reached zero.
 * Inside VOP_INACTIVE that reference is borrowed: see below.
 *
 * A whole-object resize prevents new faults, wires, windows and pageout
 * selections. Outstanding wiring requests or wired pages cause refusal before
 * changing mappings or dirty pages. Saving revokes mappings, drains busy pages
 * and writes the old cached data before the filesystem refreshes attributes.
 * Only truncate or delete may request DISCARD. Even then begin preserves the
 * bytes until commit. Abort or a failed save preserves data, write credentials
 * and the old EOF.
 */
/*
 * Drop the reference begin took. A borrowed reference was the only one
 * (nothing attaches during inactive) and returns the object to its
 * persisting state without a vnode reference to release.
 */
static void
uvm_pc_revalidate_release(struct uvm_object *uobj, int borrowed)
{
	if (!borrowed) {
		uobj->pgops->pgo_detach(uobj);
		return;
	}
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uobj->uo_refs == 1);
	atomic_dec_int(&uobj->uo_refs);
	rw_exit(uobj->vmobjlock);
}

int
uvm_pc_revalidate_begin(struct vnode *vp, int flags,
    struct uvm_pc_revalidate *token)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj;
	struct vm_page key, *pg;
	voff_t next, waitoff;
	unsigned int scanned;
	int error = 0, lookup;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	memset(token, 0, sizeof(*token));
	if ((flags & ~UVM_PC_DISCARD) != 0)
		return EINVAL;
	if (vn_pageio_mode(vp) != VNODE_PAGEIO_LOGICAL)
		return EOPNOTSUPP;
	if (uvn == NULL)
		return 0;

	uobj = &uvn->u_obj;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	if ((uvn->u_flags & UVM_VNODE_VALID) == 0) {
		rw_exit(uobj->vmobjlock);
		return 0;
	}
	if ((uvn->u_flags & (UVM_VNODE_PC | UVM_VNODE_BLOCKED |
	    UVM_VNODE_RESIZING | UVM_VNODE_WRITING)) != UVM_VNODE_PC ||
	    uvn->u_wiring != 0) {
		rw_exit(uobj->vmobjlock);
		return EBUSY;
	}

	if (atomic_inc_int_nv(&uobj->uo_refs) == 1) {
		/*
		 * VOP_INACTIVE (nfs_inactive of a sillyrenamed file) runs
		 * with no vnode reference, and vref() cannot take one. The
		 * object persists, and the exclusive vnode lock keeps it:
		 * vget() waits for inactive, so nothing else attaches until
		 * the release. Borrow the object reference. A vnode reference
		 * would be dropped by uvn_detach() back into VOP_INACTIVE.
		 */
		if (READ_ONCE(vp->v_usecount) == 0) {
			KASSERT(uvn->u_flags & UVM_VNODE_CANPERSIST);
			token->ur_borrowed = 1;
		} else
			vref(vp);
	}
	token->ur_object = uobj;
	token->ur_flags = flags;
	uvn->u_flags |= UVM_VNODE_RESIZING;
	uvn->u_resize_first = 0;

	/*
	 * An outstanding wire causes refusal before any PTE is revoked or local
	 * data written.
	 */
	/* Walk successors until an actual unlock requires a new lookup. */
	scanned = 0;
	pg = NULL;
	lookup = 1;
	for (next = 0; ; ) {
		if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL)
			break;
		if (scanned == UPC_SCAN_BATCH) {
			if (uvm_pc_scan_yield(uobj)) {
				pg = NULL;
				lookup = 1;
			}
			scanned = 0;
			continue;
		}
		scanned++;
		if (pg->wire_count != 0) {
			error = EBUSY;
			break;
		}
		next = pg->offset + PAGE_SIZE;
		pg = RBT_NEXT(uvm_objtree, pg);
	}
	rw_exit(uobj->vmobjlock);
	if (error != 0)
		goto failed;

	/*
	 * The thread holding the vnode lock may need to finish an older
	 * parked job.
	 */
	(void)uvm_pc_job_reap(uobj, UVM_PC_REAP_DRAIN, 0);
	rw_enter(uobj->vmobjlock, RW_WRITE);

	/* Walk successors until an actual unlock requires a new lookup. */
	scanned = 0;
	pg = NULL;
	lookup = 1;
	for (next = 0; ; ) {
		if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL)
			break;
		if (scanned == UPC_SCAN_BATCH) {
			if (uvm_pc_scan_yield(uobj)) {
				pg = NULL;
				lookup = 1;
			}
			scanned = 0;
			continue;
		}
		scanned++;
		if (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			waitoff = pg->offset;
			pg = NULL;
			lookup = 1;
			uvm_pc_wait_busy(uobj, waitoff, "upc_reval", 1);
			rw_enter(uobj->vmobjlock, RW_WRITE);
			continue;
		}
		KASSERT(pg->wire_count == 0);
		pmap_page_protect(pg, PROT_NONE);
		atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
		if (pmap_is_modified(pg))
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		next = pg->offset + PAGE_SIZE;
		pg = RBT_NEXT(uvm_objtree, pg);
	}
	rw_exit(uobj->vmobjlock);

	if ((flags & UVM_PC_DISCARD) == 0) {
		error = uvm_pc_flush_locked(vp, 0, (voff_t)LLONG_MAX,
		    PGO_CLEANIT | PGO_SYNCIO, UVM_PC_IO_LOCKED);
		if (error != 0)
			goto failed;
	}
	return 0;

failed:
	uvm_pc_revalidate_abort(vp, token);
	return error;
}

/*
 * The caller has refreshed the attributes while holding the same vnode locked.
 */
void
uvm_pc_revalidate_commit(struct vnode *vp,
    struct uvm_pc_revalidate *token, off_t newsize)
{
	struct uvm_object *uobj = token->ur_object;
	struct uvm_vnode *uvn;
	struct vm_page key, *pg, *nextpg;
	voff_t next;
	unsigned int scanned = 0;
	int lookup, borrowed;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(newsize >= 0);

	if (uobj == NULL)
		return;
	uvn = (struct uvm_vnode *)uobj;
	KASSERT(vnode_uvm(vp) == uvn && uvn->u_vnode == vp);

	/*
	 * Abort preserves both the cached pages and any output saved by the
	 * filesystem.
	 */
	if (token->ur_flags & UVM_PC_DISCARD)
		uvm_pc_logical_discard(vp, 0, 0);

	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_RESIZING);
	KASSERT(uvn->u_resize_first == 0);
	KASSERT(uvn->u_nio == 0 && uvn->u_wiring == 0);

	uvm_vnp_reclaim_invalidate(uvn);
	/* Walk successors until an actual unlock requires a new lookup. */
	pg = NULL;
	lookup = 1;
	for (next = 0; ; ) {
		if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL)
			break;
		if (scanned == UPC_SCAN_BATCH) {
			if (uvm_pc_scan_yield(uobj)) {
				pg = NULL;
				lookup = 1;
			}
			scanned = 0;
			continue;
		}
		scanned++;
		KASSERT((pg->pg_flags &
		    (PG_BUSY | PG_WRITEGRANTED | PG_WRITEIMAGE)) == 0);
		KASSERT(pg->wire_count == 0);
		KASSERT((token->ur_flags & UVM_PC_DISCARD) ||
		    ((pg->pg_flags & PG_CLEAN) && !pmap_is_modified(pg)));
		next = pg->offset + PAGE_SIZE;
		nextpg = RBT_NEXT(uvm_objtree, pg);
		uvm_pc_free(pg);
		pg = nextpg;
		nextpg = NULL;
	}

#ifdef DIAGNOSTIC
	if (uvn->u_size != newsize)
		uvm_pc_assert_logical_write(vp);
#endif
	uvn->u_size = newsize;
	uvn->u_flags &= ~UVM_VNODE_RESIZING;
	if (READ_ONCE(uvn->u_sync_pending))
		uvm_pc_cleaner_request();
	wakeup(uvn);
	rw_exit(uobj->vmobjlock);

	borrowed = token->ur_borrowed;
	memset(token, 0, sizeof(*token));
	uvm_pc_revalidate_release(uobj, borrowed);
}

/* Refusal leaves saved bytes saved, but never discards or changes old EOF. */
void
uvm_pc_revalidate_abort(struct vnode *vp,
    struct uvm_pc_revalidate *token)
{
	struct uvm_object *uobj = token->ur_object;
	struct uvm_vnode *uvn;
	int borrowed;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (uobj == NULL)
		return;
	uvn = (struct uvm_vnode *)uobj;
	KASSERT(vnode_uvm(vp) == uvn && uvn->u_vnode == vp);
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_RESIZING);
	KASSERT(uvn->u_resize_first == 0);
	uvn->u_flags &= ~UVM_VNODE_RESIZING;
	if (READ_ONCE(uvn->u_sync_pending))
		uvm_pc_cleaner_request();
	wakeup(uvn);
	rw_exit(uobj->vmobjlock);
	borrowed = token->ur_borrowed;
	memset(token, 0, sizeof(*token));
	uvm_pc_revalidate_release(uobj, borrowed);
}

/*
 * New PTEs and wires are blocked before the affected pages are checked. The
 * vnode lock excludes another preparer. Pageout cannot wait for the vnode while
 * its pages are busy.
 */

/*
 * Resize drained the affected range and excludes new mappings and wires.
 * Clear only the part beyond EOF, preserving the page's dirty state and
 * logical backing. The partial-page copy needs no temporary mapping.
 */
static void
uvm_pc_logical_tail(struct uvm_vnode *uvn, voff_t end)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct vm_page *pg;
	size_t off = end & PAGE_MASK, copied;
	int dirty, error;

	if (!pmap_mpsafe_io_copy())
		KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(uvn->u_flags & UVM_VNODE_RESIZING);

	if (off == 0)
		return;
	pg = uvm_pagelookup(uobj, trunc_page(end));
	if (pg == NULL)
		return;

	KASSERT((pg->pg_flags & (PG_BUSY | PG_FAKE | PG_RELEASED)) == 0);
	KASSERT(pg->wire_count == 0 && pg->offset >= uvn->u_resize_first);
	pmap_page_protect(pg, PROT_NONE);
	uvm_pc_assert_charged(pg);
	dirty = !(pg->pg_flags & PG_CLEAN) || pmap_is_modified(pg);
	uvm_page_busy_enter(pg);
	atomic_clearbits_int(&pg->pg_flags, PG_WRITEGRANTED);
	UVM_PAGE_OWN(pg, "upc_logical_tail");

	uvm_pc_assert_logical_write(uvn->u_vnode);
	error = pmap_copy_pages(&pg, 1, off, NULL, PAGE_SIZE - off,
	    PMAP_COPY_TO_PAGE, &copied);
	if (error != 0 || copied != PAGE_SIZE - off)
		panic("upc logical tail: %d", error);

	pmap_clear_modify(pg);
	if (dirty)
		atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
	uvm_pc_unbusy(pg, 1);
}

/* Some pmaps require the kernel lock for the tail copy. */
static void
uvm_pc_resize_tail(struct uvm_vnode *uvn, voff_t end)
{
	struct uvm_object *uobj = &uvn->u_obj;
	int held;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (pmap_mpsafe_io_copy() && vn_logical_mpsafe(uvn->u_vnode->v_op)) {
		uvm_pc_logical_tail(uvn, end);
		return;
	}
	rw_exit(uobj->vmobjlock);
	held = vfs_kernel_enter();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	uvm_pc_logical_tail(uvn, end);
	rw_exit(uobj->vmobjlock);
	if (held)
		KERNEL_UNLOCK();
	rw_enter(uobj->vmobjlock, RW_WRITE);
}

/*
 * Take the kernel lock before the object lock for machine-dependent pmap
 * calls that require it. A nonzero return transfers one newly acquired
 * kernel-lock level to the caller, which must release it after dropping
 * the object lock.
 */
static int
uvm_pc_resize_md_enter(void)
{
	if (pmap_mpsafe_io_copy())
		return 0;
	return vfs_kernel_enter();
}

int
uvm_pc_resize_begin(struct vnode *vp, off_t newsize, off_t first)
{
	struct uvm_object *uobj;
	struct uvm_vnode *uvn;
	struct vm_page key, *pg;
	voff_t next, waitoff;
	unsigned int scanned = 0;
	int lookup = 1;
	int error = 0, logical, mdheld;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (newsize < 0 || first < 0)
		return EINVAL;

	uobj = uvn_attach(vp, PROT_READ|PROT_WRITE);
	if (uobj == NULL)
		return EIO;
	uvn = (struct uvm_vnode *)uobj;

	logical = vn_pageio_mode(vp) == VNODE_PAGEIO_LOGICAL;
	if (logical) {
		error = uvm_pc_reserve(uvn, 0);
		if (error != 0) {
			uobj->pgops->pgo_detach(uobj);
			return error;
		}
		/*
		 * Account for both partial EOF blocks before updating the
		 * size.
		 */
		first = MIN((voff_t)first, MIN((voff_t)newsize, uvn->u_size));
	}

	mdheld = uvm_pc_resize_md_enter();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT((uvn->u_flags &
	    (UVM_VNODE_RESIZING | UVM_VNODE_WRITEIMAGE)) == 0);
	uvn->u_flags |= UVM_VNODE_RESIZING;

	/*
	 * Growing a file marks every page of a block busy before allocating or
	 * relocating that block. Pages already updated can be paged out while
	 * allocation of the next block waits for memory. Shrinking frees blocks
	 * without taking each page busy and must exclude the entire range. Both
	 * operations exclude new PTEs and wires until commit.
	 */
	uvn->u_resize_first = !logical && (voff_t)newsize > uvn->u_size ?
	    LLONG_MAX :
	    trunc_page((voff_t)first);
	next = trunc_page((voff_t)first);

	/* An exhausted cursor differs from one invalidated by an unlock. */
	pg = NULL;
	for (;;) {
		if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL)
			break;
		if (scanned == UPC_SCAN_BATCH) {
			if (uvm_pc_scan_yield(uobj)) {
				pg = NULL;
				lookup = 1;
			}
			scanned = 0;
			continue;
		}
		scanned++;
		if (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			waitoff = pg->offset;
			pg = NULL;
			lookup = 1;
			uvm_pc_wait_busy(uobj, waitoff, "upc_resize", 1);
			rw_enter(uobj->vmobjlock, RW_WRITE);
			continue;
		}
		if (pg->wire_count) {
			error = EBUSY;
			break;
		}
		/*
		 * The object remains locked through the state update and
		 * wakeup.
		 */
		uvm_page_busy_enter(pg);
		UVM_PAGE_OWN(pg, "upc_resize");
		pmap_page_protect(pg, PROT_NONE);
		uvm_page_busy_leave(pg, PG_WRITEGRANTED | PG_BUSY);
		UVM_PAGE_OWN(pg, NULL);
		next = pg->offset + PAGE_SIZE;
		pg = RBT_NEXT(uvm_objtree, pg);
	}

	/* Growth clears only bytes invisible under the old EOF. */
	if (error == 0 && logical && (voff_t)newsize > uvn->u_size)
		uvm_pc_resize_tail(uvn, uvn->u_size);

	if (error != 0) {
		uvn->u_flags &= ~UVM_VNODE_RESIZING;
		if (READ_ONCE(uvn->u_sync_pending))
			uvm_pc_cleaner_request();
		wakeup(uvn);
	}

	rw_exit(uobj->vmobjlock);
	if (mdheld)
		KERNEL_UNLOCK();
	uobj->pgops->pgo_detach(uobj);
	return error;
}

static void
uvm_pc_resize_commit_internal(struct vnode *vp, off_t newsize,
    off_t allocated_end)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj = &uvn->u_obj;
	struct uvm_pc_image *private_image;
	struct vm_page key, *pg, *nextpg;
	voff_t next, waitoff;
	unsigned int scanned = 0;
	int lookup = 1;
	int mdheld;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(newsize >= 0 && allocated_end >= newsize);

	mdheld = uvm_pc_resize_md_enter();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_RESIZING);
	if (newsize < uvn->u_size)
		uvm_vnp_reclaim_invalidate(uvn);
	if (vn_pageio_mode(vp) == VNODE_PAGEIO_LOGICAL)
		uvm_pc_resize_tail(uvn, newsize);

	next = round_page((voff_t)newsize);
	/* An exhausted cursor differs from one invalidated by an unlock. */
	pg = NULL;
	for (;;) {
		if (lookup) {
			key.offset = next;
			pg = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		}
		if (pg == NULL)
			break;
		if (scanned == UPC_SCAN_BATCH) {
			if (uvm_pc_scan_yield(uobj)) {
				pg = NULL;
				lookup = 1;
			}
			scanned = 0;
			continue;
		}
		scanned++;
		if (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			waitoff = pg->offset;
			pg = NULL;
			lookup = 1;
			uvm_pc_wait_busy(uobj, waitoff, "upc_commit", 1);
			rw_enter(uobj->vmobjlock, RW_WRITE);
			continue;
		}
		KASSERT(pg->wire_count == 0);
		next = pg->offset + PAGE_SIZE;
		nextpg = RBT_NEXT(uvm_objtree, pg);
		/*
		 * The inode names this allocation but its initialized padding
		 * has not reached disk. Keep its pages and maps for output.
		 * Only pages inside the surviving allocation may remain.
		 */
		if (!((pg->pg_flags & PG_INITINMEM) &&
		    pg->offset < (voff_t)allocated_end &&
		    PAGE_SIZE <= (voff_t)allocated_end - pg->offset &&
		    uvm_pc_pageout_bytes(pg, newsize) == PAGE_SIZE))
			uvm_pc_free(pg);
		pg = nextpg;
		nextpg = NULL;
	}

#ifdef DIAGNOSTIC
	if (uvn->u_size != newsize)
		uvm_pc_assert_logical_write(vp);
#endif
	uvn->u_size = newsize;

	uvn->u_flags &= ~UVM_VNODE_RESIZING;
	if (READ_ONCE(uvn->u_sync_pending))
		uvm_pc_cleaner_request();
	wakeup(uvn);
	private_image = uvm_pc_reserve_reclaim(uvn);
	rw_exit(uobj->vmobjlock);
	if (mdheld)
		KERNEL_UNLOCK();
	uvm_pc_reserve_free(private_image);
}

void
uvm_pc_resize_commit(struct vnode *vp, off_t newsize)
{

	uvm_pc_resize_commit_internal(vp, newsize, newsize);
}

void
uvm_pc_resize_commit_alloc(struct vnode *vp, off_t newsize,
    off_t allocated_end)
{

	uvm_pc_resize_commit_internal(vp, newsize, allocated_end);
}

void
uvm_pc_resize_abort(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_pc_image *private_image;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	KASSERT(uvn->u_flags & UVM_VNODE_RESIZING);
	/*
	 * balloc may already have advanced EOF. Aborting must preserve that
	 * size.
	 */

	uvn->u_flags &= ~UVM_VNODE_RESIZING;
	if (READ_ONCE(uvn->u_sync_pending))
		uvm_pc_cleaner_request();
	wakeup(uvn);
	private_image = uvm_pc_reserve_reclaim(uvn);
	rw_exit(uvn->u_obj.vmobjlock);
	uvm_pc_reserve_free(private_image);
}

/*
 * The caller holds the object lock and supplies the remaining search budget.
 * This routine neither allocates nor waits. It returns busy pages for a
 * reserved job, or the caller releases those pages if it cannot reserve a job.
 * Its local budget does not reset the background cleaner's saved position or
 * page count.
 */
static int
uvm_pc_clean_select(struct uvm_vnode *uvn, unsigned int *left,
    struct vm_page **pps, int maxpages)
{
	struct uvm_object *uobj __unused = &uvn->u_obj;
	struct uvm_pc_map *map;
	struct vm_page *pg;
	int c = -1, n = 0, scanned = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(maxpages > 0 && maxpages <= UVM_PC_WRITEBACK_PAGES);
	if (uvn->u_flush != NULL || uvn->u_fsync != 0) {
		*left = 0;
		return 0;
	}
	if (uvn->u_dirty_pages == 0) {
		*left = 0;
		if (!READ_ONCE(uvn->u_vnode->v_syncer_retained))
			uvm_vnp_writeback_done(&uvn->u_obj, uvn->u_wb_serial, 0);
		WRITE_ONCE(uvn->u_wb_pending, 0);
		return 0;
	}
	if (uvn->u_flags & UVM_VNODE_BLOCKED) {
		*left = 0;
		return 0;
	}
	if (!uvm_vnp_writeback_ready(&uvn->u_obj)) {
		*left = 0;
		return 0;
	}
	while (*left != 0 && scanned < MAX(64, maxpages)) {
		map = TAILQ_FIRST(&uvn->u_dirtyq);
		if (map == NULL) {
			*left = 0;
			break;
		}
		TAILQ_REMOVE(&uvn->u_dirtyq, map, um_dirtyq);
		TAILQ_INSERT_TAIL(&uvn->u_dirtyq, map, um_dirtyq);
		pg = map->um_page;
		KASSERT(pg != NULL && pg->pg_filemap == map);
		KASSERT(pg->pg_flags & PG_DIRTYCHARGED);
		(*left)--;
		scanned++;

		/*
		 * First-match attribution preserves the original skip
		 * precedence.
		 */
		if (pg->pg_flags & (PG_BUSY | PG_WRITEIMAGE)) {
			continue;
		}
		if (pg->pg_flags & (PG_FAKE|PG_RELEASED)) {
			continue;
		}
		if (pg->wire_count != 0) {
			continue;
		}
		if (pg->offset >= uvn->u_size &&
		    (pg->pg_flags & PG_INITINMEM) == 0) {
			continue;
		}
		if (uvm_pc_page_blocked(uvn, pg->offset)) {
			continue;
		}
		if (n != 0 && map->um_class != c) {
			continue;
		}
		c = map->um_class;
		uvm_page_busy_enter(pg);
		atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);
		UVM_PAGE_OWN(pg, "upc_clean");
		pps[n++] = pg;

		if (n == maxpages)
			break;
	}

	return n;
}

/* The physical burst uses existing private images. Nested lanes stay small. */
static int
uvm_pc_writeback_pages(struct uvm_vnode *uvn)
{
	if (pmap_mpsafe_io_copy() &&
	    uvn->u_io_class == UVM_PC_IO_PHYSICAL)
		return UVM_PC_WRITEBACK_PAGES;
	return UVM_PC_IO_MAXPAGES;
}

/* A full-lane hint avoids FIFO and BUSY work. Enqueue remains authoritative. */
static int
uvm_pc_clean_pages(struct uvm_vnode *uvn, unsigned int *left)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct uvm_pc_map *map;

	struct vm_page *pps[UVM_PC_WRITEBACK_PAGES];
	int i, n, result;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(uvn->u_dirty_pages >= uvn->u_wb_pages);
	KASSERT(uvn->u_io_class < UVM_PC_IO_CLASSES);
	if (uvn->u_flush != NULL || uvn->u_fsync != 0) {
		*left = 0;
		return 0;
	}
	/* Queue membership is independent of any older in-flight image. */
	if (uvn->u_queued_maps == 0) {
		WRITE_ONCE(uvn->u_wb_pending, 0);
		*left = 0;
		return 0;
	}
	if (*left != 0 && uvn->u_dirty_pages != 0 &&
	    !(uvn->u_flags & UVM_VNODE_BLOCKED) &&
	    uvm_vnp_writeback_ready(&uvn->u_obj) &&
	    !uvm_pc_writeback_ready(&uvn->u_obj, uvn->u_io_class)) {
		*left = 0;
		return 0;
	}

	n = uvm_pc_clean_select(uvn, left, pps,
	    uvm_pc_writeback_pages(uvn));
	result = n == 0 ? VM_PAGER_PEND :
	    uvm_pc_enqueue(uobj, pps, n, PGO_CLEANIT);

	if (result != VM_PAGER_PEND) {
		/* Refused pages stay at the front for the next wakeup. */
		for (i = n - 1; i >= 0; i--) {
			map = pps[i]->pg_filemap;
			TAILQ_REMOVE(&uvn->u_dirtyq, map, um_dirtyq);
			TAILQ_INSERT_HEAD(&uvn->u_dirtyq, map, um_dirtyq);
			uvm_pc_unbusy(pps[i], 0);
		}
		*left = 0;
	}
	if (uvn->u_queued_maps == 0) {
		WRITE_ONCE(uvn->u_wb_pending, 0);
		*left = 0;
	}
	return *left != 0;
}

/* Submit a complete burst without making its writer join the device queue. */
void
uvm_pc_writebehind(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	unsigned int left;
	int more = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (uvn == NULL ||
	    rw_enter(uvn->u_obj.vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		return;
	KASSERT(uvn->u_dirty_pages >= uvn->u_wb_pages);
	if (uvn->u_queued_maps >=
	    uvm_pc_writeback_pages(uvn)) {
		WRITE_ONCE(uvn->u_wb_pending, 1);
		left = uvn->u_queued_maps;
		more = uvm_pc_clean_pages(uvn, &left);
	}
	rw_exit(uvn->u_obj.vmobjlock);
	if (more && READ_ONCE(uvn->u_wb_pending))
		uvm_pc_cleaner_request();
}

/*
 * A lazy flush hands selected pages to workers. A refused job leaves the
 * demand pending for credit release or the periodic cleaner.
 */
int
uvm_pc_flush_lazy(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	unsigned int left;
	int more = 1;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (uvn == NULL)
		return (0);

	/*
	 * The reference keeps the vnode allocated. The object lock prevents its
	 * vnode association from changing.
	 */
	membar_consumer();
	WRITE_ONCE(uvn->u_wb_pending, 1);
	if (uvn->u_io_class == UVM_PC_IO_LOGICAL)
		WRITE_ONCE(uvn->u_sync_pending, 1);

	if (rw_enter(uvn->u_obj.vmobjlock, RW_WRITE | RW_NOSLEEP) != 0)
		goto out;
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_PC |
	    UVM_VNODE_BLOCKED)) != (UVM_VNODE_VALID | UVM_VNODE_PC)) {
		rw_exit(uvn->u_obj.vmobjlock);
		goto out;
	}

	KASSERT(uvn->u_vnode == vp);
	KASSERT(uvn->u_dirty_pages >= uvn->u_wb_pages);
	left = uvn->u_queued_maps;
	more = uvm_pc_clean_pages(uvn, &left);
	uvm_pc_sync_schedule(&uvn->u_obj);
	rw_exit(uvn->u_obj.vmobjlock);

out:
	if (more && READ_ONCE(uvn->u_wb_pending))
		uvm_pc_cleaner_request();
	return (0);
}

/*
 * The queue contains charged pages awaiting selection, including pages still
 * mapped writable. It excludes clean cached pages and pages already selected by
 * jobs. Rotating skipped pages prevents wired or busy entries at the front from
 * hiding later pages. The initial count bounds this pass even if entries are
 * skipped repeatedly. The list scan returns with the object lock held. Its
 * vnode association stays valid until this function unlocks it. No object
 * reference is dropped.
 */
int
uvm_pc_clean_object(struct uvm_object *uobj, int initial)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_image *private_image = NULL;
	unsigned int n;
	int more = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));

	if (uvn->u_flush != NULL || uvn->u_fsync != 0 ||
	    (uvn->u_flags & UVM_VNODE_BLOCKED))
		goto out;

	private_image = uvm_pc_reserve_reclaim(uvn);
	if (initial)
		uvn->u_cleanleft = uvn->u_queued_maps;

	/*
	 * Remaining slots can be filled without another scan of the global list
	 * under the kernel lock.
	 */
	for (n = 0; n < UVM_PC_WRITEBACK_JOBS; n++) {
		more = uvm_pc_clean_pages(uvn, &uvn->u_cleanleft);
		if (!more)
			break;
	}

	if (more && !uvm_pc_writeback_ready(&uvn->u_obj, uvn->u_io_class)) {
		uvn->u_cleanleft = 0;
		more = 0;
	}
	uvm_pc_sync_schedule(uobj);
	uvm_pc_clean_idle(uvn);

out:
	rw_exit(uobj->vmobjlock);
	uvm_pc_reserve_free(private_image);
	return more;
}

/*
 * Reclaim already has busy pages and can submit I/O only with existing backing
 * maps.
 */
int
uvm_pc_put(struct uvm_object *uobj, struct vm_page **pps, int npages,
    int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct vm_page *pg;
	int i;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (uvn->u_flush != NULL || uvn->u_fsync != 0 ||
	    (uvn->u_flags & UVM_VNODE_BLOCKED))
		return VM_PAGER_AGAIN;
	for (i = 0; i < npages; i++) {
		pg = pps[i];
		KASSERT(pg->pg_flags & PG_BUSY);
		if ((pg->pg_flags & PG_WRITEIMAGE) ||
		    pg->wire_count || (pg->offset >= uvn->u_size &&
		    (pg->pg_flags & PG_INITINMEM) == 0) ||
		    uvm_pc_page_blocked(uvn, pg->offset) ||
		    (uvm_pc_keep_failed(pg) &&
		    !uvm_vnp_writeback_ready(&uvn->u_obj)) ||
		    pg->pg_filemap == NULL)
			return VM_PAGER_AGAIN;
	}
	return uvm_pc_enqueue(uobj, pps, npages, flags);
}

/* Thread-context completion: all kernel mappings have already been removed. */
void
uvm_pc_complete(struct uvm_object *uobj, struct vm_page **pps,
    int *status, int npages, int flags, struct uvm_pc_flush *flush)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	struct uvm_pc_dirtyq *queue;
	struct vm_page *pg;
	int i, retain;

	KASSERT(rw_write_held(uobj->vmobjlock));

	for (i = 0; i < npages; i++) {
		pg = pps[i];
		if (pg->pg_flags & PG_WRITEIMAGE) {
			KASSERT((flags & (PGO_FREE | PGO_PDFREECLUST)) == 0);
			uvm_pc_image_done(pg, status[i], flush);
			continue;
		}
		KASSERT(pg->pg_flags & PG_BUSY);
		KASSERT(pg->wire_count == 0);
		retain = uvm_pc_writeback_settle(pg, status[i], 0);

		if (status[i] == 0) {
			KASSERT(!pmap_is_modified(pg));
			if (flags & PGO_PDFREECLUST) {
				(void)uvm_page_referenced(pg, 1);
				pmap_clear_reference(pg);
			}
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN);
			uvm_pc_dirty_leave(pg);
		}
		if ((status[i] != 0 && status[i] != EAGAIN && !retain) ||
		    (pg->pg_flags & PG_RELEASED) ||
		    ((flags & PGO_FREE) && status[i] == 0)) {
			uvm_pc_free(pg);
			pps[i] = NULL;
		} else {
			/* Requeue the selected pages exactly once on retry. */
			if (pg->pg_flags & PG_DIRTYCHARGED) {
				KASSERT(status[i] == EAGAIN || retain);
				KASSERT(pg->pg_filemap != NULL &&
				    pg->pg_filemap->um_page == NULL &&
				    pg->pg_filemap->um_queue == NULL);
				queue = &uvn->u_dirtyq;
				/* Return this captured job's refused work, once. */
				if (status[i] == EAGAIN && flush != NULL &&
				    pg->offset >= flush->uf_start &&
				    pg->offset < flush->uf_stop)
					queue = &flush->uf_dirtyq;
				uvm_pc_dirty_queue(pg, queue);
				WRITE_ONCE(uvn->u_wb_pending, 1);
			}
			uvm_pc_unbusy(pg, 0);
		}
	}
	uvm_pc_iodone(uvn);
}
