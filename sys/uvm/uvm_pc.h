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

/* UVM page cache interfaces. */
#ifndef _UVM_UVM_PC_H_
#define _UVM_UVM_PC_H_

#include <sys/uio.h>

struct proc;
struct uio;
struct uvm_vnode;
struct uvm_reclaim_state;
struct uvm_pc_map;
struct uvm_pc_flush;
struct uvm_pc_dirtyq;

struct uvm_pc_job;
struct uvm_pc_domain;

/* Device windows start on page boundaries and are at most MAXBSIZE. */
#define UVM_PC_IO_MAXPAGES	(MAXBSIZE / PAGE_SIZE)
/* An unaligned resident write can touch one more file page. */
#define UVM_PC_RESIDENT_MAXPAGES	howmany(MAXBSIZE + PAGE_MASK, PAGE_SIZE)

/* caller will modify cached file bytes */
#define UVM_PC_WRITE		0x01
/*
 * In uvm_pc_flush(), the bounded CLEANIT/FREE scan can return EAGAIN
 * without saving a continuation. Repeating the same large range need not
 * progress. Use bounded subranges or a synchronous flush with NOWAIT clear.
 */
#define UVM_PC_NOWAIT		0x02	/* refuse local allocation/page waits */
#define UVM_PC_SYNC		0x04	/* wait for range writeback */
#define UVM_PC_DISCARD		0x08	/* discard without writing */
/* require backing before data mutation */
#define UVM_PC_NEEDMAP		0x10
/* content only (do not prepare backing) */
#define UVM_PC_READONLY		0x20
/* page access, direct only if alias-safe */
#define UVM_PC_DIRECT		0x40
/* The pmap copies retained pages without resolving user faults. */
static inline int
uvm_pc_read_mpsafe(void)
{
#ifdef __HAVE_PMAP_MPSAFE_FRAME_CLAIM
	return pmap_mpsafe_frame_claim();
#else
	return 0;
#endif
}

/* Mutation also needs page-protection and dirty-state synchronization. */
static inline int
uvm_pc_write_mpsafe(void)
{
#if defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && \
    defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	return pmap_mpsafe_frame_claim() && pmap_mpsafe_io_copy();
#else
	return 0;
#endif
}

/*
 * Acquire physical pages without filling them or replacing their maps. The
 * caller preserves old bytes and initializes each new page before clearing
 * PG_FAKE. New backing also requires rejecting mapped, dirty or charged pages
 * before copying. Input is resident or copied without resolving faults.
 */
#define UVM_PC_OVERWRITE	0x80
/*
 * Successful fault preparation can release this hint without a dirty charge or
 * a record of writable PTEs.
 */
#define UVM_PC_KEEPMAP		0x100
/* Flush only: MP-safe mount and callback checks have succeeded. */
#define UVM_PC_ADMITTED		0x200
/* Complete explicit physical writes only. Mapped faults need old bytes. */
#define UVM_PC_FULLWRITE		0x400
/* Allocation retains cached data and installs its saved physical block map. */
#define UVM_PC_ALLOCPAGES	0x800
/* Raw append pages keep existing maps while an older image is written. */
#define UVM_PC_APPEND		0x1000
/* A page fault: return UVM_PC_RETRYMEM instead of waiting for free pages. */
#define UVM_PC_FAULTMEM		0x2000

/* Results used only by the user write retry path. */
#define UVM_PC_RETRYMAP		(-3)
/* A logical quota refusal precedes bytes or writable PTE authority. */
#define UVM_PC_RETRYDIRTY	(-4)
/* Busy pages are released before resolving the source address. */
#define UVM_PC_RETRYUSER	(-5)
/* A nofault copy interlock refused without changing its failing piece. */
#define UVM_PC_RETRYCOPY	(-6)
/* A discarded new page needs a complete source image before retry. */
#define UVM_PC_RETRYFULL	(-7)
/* No free page for a fault; it waits in uvm_reclaim_wait() and retries. */
#define UVM_PC_RETRYMEM		(-8)
/* Fixed lane credits also bound one cleaner object's burst. */
#define UVM_PC_WRITEBACK_JOBS	2

/*
 * Locks used to protect struct members in the write and source records:
 * [p] private to the caller performing the operation.
 */
/* Nonzero transfers one kernel-lock level. The caller must release it. */
int uvm_pc_kva_enter(void);

/* Private or reserved transfer buffer, separate from cached file data. */
struct uvm_pc_image {
	vaddr_t ui_va;		/* [p] mapped image */
	struct vm_page *ui_page;	/* [p] contiguous allocation */
	struct vm_page *ui_pages[UVM_PC_IO_MAXPAGES];	/* [p] private pages */
	int ui_npages;		/* [p] number of private pages */
	int ui_reserve;		/* [p] reserved image index */
	int ui_managed;		/* [p] PV-tracked kernel mappings */
};

struct uvm_pc_window {
	struct vnode *uw_vp;	/* [p] referenced vnode */
	struct ucred *uw_cred;	/* [p] borrowed until putrange or unwind */
	/* [p] object kept valid while pages are busy */
	struct uvm_object *uw_uobj;
	/* [p] page slots for the range */
	struct vm_page *uw_pages[UVM_PC_IO_MAXPAGES];
	/* Replacement storage acquired before any page becomes BUSY. */
	/* [p] spare backing descriptors */
	struct uvm_pc_map *uw_maps[UVM_PC_IO_MAXPAGES];
	/* [p] payload touched in each page */
	u_char uw_accessed[UVM_PC_IO_MAXPAGES];
	/* [p] pages changed by completed or faulting user pieces */
	u_char uw_modified[UVM_PC_IO_MAXPAGES];
	int uw_npages;		/* [p] number of page slots */
	voff_t uw_start;	/* [p] starting offset */
	size_t uw_len;		/* [p] length of window */
	int uw_flags;		/* [p] operation flags */
	/* [p] kernel-lock level retained by this window */
	int uw_kernel;
};

/*
 * Faultable cache-page copy. The caller holds shared v_iolock across the whole
 * read and supplies an EOF-clamped range whose aligned span is at most
 * MAXBSIZE.
 * No inode, object or mount-policy lock may be held on entry.
 */
int uvm_pc_read_move(struct vnode *, struct uio *, size_t, struct ucred *);
/*
 * The caller retains the vnode and supplies a protected or counter-validated
 * EOF. EAGAIN means no first page. Zero may copy only a resident prefix.
 */
int uvm_pc_read_resident(struct vnode *, struct uio *, size_t, off_t);
/* No vnode lock, busy page or retained frame may span the user fault. */
int uvm_pc_user_fault(struct uio *);
int uvm_pc_copy_wait(int);
int uvm_pc_source_alias(struct vnode *, const struct uio *, size_t);
int uvm_pc_kernel_input(const struct uio *, size_t);
int uvm_pc_write_resident(struct vnode *, struct uio *, size_t, int,
    int, struct uvm_object *, int *);
/* Private state between a whole append copy and updating the inode size. */
struct uvm_pc_append {
	struct vnode *ua_vp;
	struct uvm_object *ua_uobj;
	struct vm_page *ua_pages[UVM_PC_IO_MAXPAGES];
	voff_t ua_oldsize;
	voff_t ua_newsize;
	int ua_npages;
};
/*
 * The caller excludes source aliases and retains the exclusive vnode and I/O
 * locks. A successful copy needs append_finish() after publishing inode size.
 * A miss or copy error retains nothing and leaves the complete uio unchanged.
 */
int uvm_pc_append_resident(struct vnode *, struct uio *, size_t, off_t,
    struct uvm_pc_append *, int *);
void uvm_pc_append_finish(struct uvm_pc_append *);
/*
 * A hit needs putrange(). A miss retains nothing and leaves the uio unchanged.
 */
int uvm_pc_getrange_append_resident(struct vnode *, struct uio *, size_t,
    off_t, struct uvm_object *, struct uvm_pc_window *);
/*
 * Logical writes prepare one window at a time before making pages busy, using
 * the supplied VOP_WRITE credential even when it differs from the current
 * process's. READONLY needs no filesystem preparation. Paired windows and
 * physical OVERWRITE, FULLWRITE or ALLOCPAGES do not support this path.
 */
int uvm_pc_getrange_cred(struct vnode *, off_t, size_t, int,
    struct ucred *, struct uvm_pc_window *);
int uvm_pc_getrange(struct vnode *, off_t, size_t, int,
    struct uvm_pc_window *);
int uvm_pc_getrange_pair(struct vnode *, off_t, size_t, off_t, size_t, int,
    struct uvm_pc_window *, struct uvm_pc_window *);
int uvm_pc_putrange(struct uvm_pc_window *, int);
/*
 * The caller supplies absolute file offsets and kernel buffers and keeps the
 * pages busy.
 */
void uvm_pc_window_copy(struct uvm_pc_window *, voff_t, void *, size_t, int);
/* A new whole-page range: zeroes around an optional retained payload. */
int uvm_pc_getrange_initialize(struct vnode *, off_t, size_t,
    const struct uio *, size_t, struct uvm_pc_window *, int *);
/* Reserve an uninitialized hole. A declined window still needs putrange. */
int uvm_pc_getrange_new(struct vnode *, off_t, size_t,
    struct uvm_pc_window *, int *);
/* Initialize one allocated range, leaving other window pages unchanged. */
int uvm_pc_window_initialize(struct uvm_pc_window *, off_t, size_t,
    struct uio *, size_t);
/*
 * Initialize bytes without publishing page flags. Even an error requires
 * initialize_grow() after inode growth, then maps and dirty charges under
 * that same object lock. The original window stays busy until putrange().
 */
int uvm_pc_window_initialize_data(struct uvm_pc_window *, off_t, size_t,
    struct uio *, size_t);
void uvm_pc_window_initialize_grow(struct uvm_pc_window *, off_t, size_t,
    off_t);
/* Preserve the old EOF prefix, then initialize only the appended pages. */
int uvm_pc_window_append(struct uvm_pc_window *, struct uio *, size_t);
void uvm_pc_window_zero(struct uvm_pc_window *, voff_t, size_t);
void uvm_pc_window_access(struct uvm_pc_window *, voff_t, size_t);
int uvm_pc_window_move(struct uvm_pc_window *, struct uio *, size_t);
/* Initialized allocation pages beyond EOF still need output. */
int uvm_pc_pending_padding(struct vnode *, off_t);
int uvm_pc_flush(struct vnode *, off_t, size_t, int);
/* Bounded asynchronous submission. No allocation, page or lane wait. */
int uvm_pc_flush_lazy(struct vnode *);
int uvm_pc_logical_sync(struct vnode *);
void uvm_pc_sync_schedule(struct uvm_object *);
void uvm_pc_sync_cancel(struct uvm_object *);
/* Accumulate a bounded run of writes. WRITE_END flushes the tail. */
void uvm_pc_writebehind(struct vnode *);
/* Stack transaction (begin initializes it and commit/abort consumes it). */
struct uvm_pc_revalidate {
	/* [p] referenced object being revalidated */
	struct uvm_object *ur_object;
	int ur_flags;	/* [p] flags saved for commit or abort */
};
int uvm_pc_revalidate_begin(struct vnode *, int,
    struct uvm_pc_revalidate *);
void uvm_pc_revalidate_commit(struct vnode *,
    struct uvm_pc_revalidate *, off_t);
void uvm_pc_revalidate_abort(struct vnode *, struct uvm_pc_revalidate *);
int uvm_pc_resize_begin(struct vnode *, off_t, off_t);
void uvm_pc_resize_commit(struct vnode *, off_t);
/* Keep initialized physical padding through the known allocated end. */
void uvm_pc_resize_commit_alloc(struct vnode *, off_t, off_t);
void uvm_pc_resize_abort(struct vnode *);

/*
 * Physical read-ahead never waits for local resources. A caller running without
 * the kernel lock holds the referenced vnode exclusively, v_iolock and a
 * mount-policy reference. It can use only the retained device that accepts
 * unmapped I/O. upc_read_mtx protects slot assignment. PG_BUSY and u_nio keep
 * the pages valid.
 */
void uvm_pc_read_init(void);
/* Cache hint: referenced vnode, I/O or inode lock, no kernel lock. */
int uvm_pc_read_missing(struct vnode *, off_t);
int uvm_pc_readahead_ready(struct vnode *, off_t);
void uvm_pc_read_attach(struct uvm_object *, voff_t, struct vm_page **, int);
size_t uvm_pc_read_ahead(struct vnode *, struct vnode *, off_t, daddr_t,
    size_t);

/*
 * No vnode lock or busy page may span user copy. The caller saves wiregen
 * before write_begin(). On EAGAIN, begin obtained no object reference. The
 * caller drops the vnode lock, waits for the generation to change and rechecks
 * the vnode before retrying. Pending wiring and a waiting fault can both
 * require that retry. A successful begin holds the object through any rollback.
 * write_end() also accepts NULL. The map must no longer be busy before
 * wirewait().
 */
int uvm_pc_write_begin(struct vnode *, off_t, off_t, struct uvm_object **);
void uvm_pc_write_end(struct uvm_object *);
int uvm_pc_provider_check(struct vnode *);

/* Pager/fault calls. Lock requirements are stated at the definitions. */
#define UVM_PC_FAULT_WIRE	0x01
#define UVM_PC_FAULT_USER	0x02
int uvm_pc_fault_cred(struct uvm_object *, voff_t, vm_prot_t,
    struct ucred *, int);
boolean_t uvm_pc_flush_object(struct uvm_object *, voff_t, voff_t, int);
int uvm_pc_put(struct uvm_object *, struct vm_page **, int, int);
void uvm_pc_worker_init(void);
int uvm_pc_worker_prepare(struct vnode *, size_t);
void uvm_pc_writebehind_device(struct vnode *, unsigned int);
int uvm_pc_worker_index(struct proc *);
int uvm_pc_reclaim_worker_p(struct proc *);
unsigned int uvm_pc_nofree_pending(void);
/*
 * Dirty page, object locked. Bounded-pass full-class hint, not a
 * reservation.
 */
int uvm_pc_reclaim_ready(struct vm_page *, unsigned int *);
/*
 * Object locked. A full write-behind lane atomically registers deferred
 * work.
 */
int uvm_pc_writeback_ready(struct uvm_object *, unsigned int);
unsigned int uvm_pc_reclaim_gen(void);
void uvm_pc_reclaim_status(unsigned int *, unsigned int *);
/*
 * Drop the kernel, page-queue and object locks and release busy pages before
 * waiting for physical jobs.
 */
void uvm_pc_reclaim_wait(unsigned int, unsigned int);
/*
 * Reservation precedes marking pages busy. Final flushes have a separate
 * reserve. Cache and reserve lookup needs no kernel lock. Allocation and
 * freeing acquire it internally after dropping the image mutex.
 */
int uvm_pc_image_get(struct uvm_pc_image *, int);
int uvm_pc_image_get_size(struct uvm_pc_image *, size_t, int);
void uvm_pc_image_put(struct uvm_pc_image *);
void uvm_pc_image_copy(struct vm_page *, struct vm_page *, vaddr_t);
/*
 * u_write_prepared is nonzero after preparation. The object lock protects the
 * borrower bit.
 */
#define UVM_PC_PRIVATE_BORROWED 0x2
struct uvm_pc_image *uvm_pc_reserve_reclaim(struct uvm_vnode *);
void uvm_pc_reserve_free(struct uvm_pc_image *);
struct uvm_pc_image *uvm_pc_private_alloc(int);
void uvm_pc_private_free(struct uvm_pc_image *);
/* Bounded, preallocated transfer resources. */
int uvm_pc_alloc_image_get(struct uvm_pc_image *, size_t, int);
/* Terminal teardown retains the kernel lock while waiting. */
void uvm_pc_terminal_image_get(struct uvm_pc_image *, unsigned int);
/* Optional preparation with the kernel lock or the physical inode lock. */
void uvm_pc_mmap_reserve(struct uvm_object *, int);
int uvm_pc_writepage(struct uvm_object *, struct vm_page *, vaddr_t,
    struct vm_page *, int, int);
int uvm_pc_enqueue(struct uvm_object *, struct vm_page **, int, int);
/* No object/pageq lock. Caller retains the vnode/object. */
#define UVM_PC_REAP_POLL		0
#define UVM_PC_REAP_DRAIN		2
/* No new I/O: safe with an unrelated BUSY window. Other modes require none. */
#define UVM_PC_REAP_SETTLE	3
#define UVM_PC_DOMAIN_NOWAIT	0x01
#define UVM_PC_DOMAIN_TERMINAL	0x02
/* The caller has finished its captured jobs and defers new submissions. */
#define UVM_PC_DOMAIN_DRAINED	0x04
struct uvm_vnode *uvm_pc_fsync_enter(struct vnode *);
void uvm_pc_fsync_leave(struct uvm_vnode *);
struct uvm_pc_domain *uvm_pc_domain_create(unsigned int);
void uvm_pc_domain_destroy(struct uvm_pc_domain *);
int uvm_pc_domain_enter(struct vnode *, int, struct uvm_pc_job **);
void uvm_pc_domain_leave(struct uvm_pc_job *);
void uvm_pc_domain_image(struct uvm_pc_job *, struct uvm_pc_image *);
/*
 * A logical write window needs a preparation slot before allocating resources.
 */
int uvm_pc_domain_prepare(struct vnode *, struct uvm_pc_domain **);
void uvm_pc_domain_prepared(struct uvm_pc_domain *);
/*
 * The vnode reference protects acquisition. The caller retains no VM lock while
 * waiting.
 */
struct uvm_pc_domain *uvm_pc_domain_hold(struct vnode *);
void uvm_pc_domain_rele(struct uvm_pc_domain *);
int uvm_pc_domain_wait(struct uvm_pc_domain *, int);
/*
 * With the object locked, charging precedes changing bytes or granting a
 * writable PTE. Charging cannot wait.
 */
int uvm_pc_domain_charge(struct uvm_object *, unsigned int);
void uvm_pc_domain_uncharge(struct uvm_object *, unsigned int);
int uvm_pc_job_reap(struct uvm_object *, int, int);
/* Capture under the object lock. Wait with no lock or local BUSY page. */
void uvm_pc_job_capture(struct uvm_object *, struct uvm_pc_flush *);
void uvm_pc_job_wait(struct uvm_object *, struct uvm_pc_flush *, int);
void uvm_pc_job_promote(struct uvm_object *);
void uvm_pc_job_promote_vnode(struct vnode *);
/*
 * Called with the object locked. A return of one means the lock was dropped.
 * Repeat the page lookup.
 */
int uvm_pc_job_promote_locked(struct uvm_object *);
void uvm_pc_complete(struct uvm_object *, struct vm_page **, int *, int, int,
    struct uvm_pc_flush *);
/* NULL dequeues. Otherwise move this generation to the supplied queue. */
void uvm_pc_dirty_queue(struct vm_page *, struct uvm_pc_dirtyq *);
/* The object is locked and the revoked BUSY page has been copied. */
void uvm_pc_image_release(struct vm_page *);

/* Non-sleeping accounting. Watermark requests never wait for a credit. */
void uvm_pc_dirty_enter_batch(struct uvm_object *, struct vm_page **, int);
int uvm_pc_dirty_tryenter_user(struct uvm_object *, struct vm_page **, int);
int uvm_pc_dirty_tryenter_logical(struct uvm_object *, struct vm_page **, int);
void uvm_pc_dirty_publish_logical(struct uvm_object *, struct vm_page **,
    int, int);
void uvm_pc_dirty_leave(struct vm_page *);
void uvm_pc_dirty_drop(struct vm_page *);
void uvm_pc_dirty_wire(struct vm_page *);
void uvm_pc_dirty_unwire(struct vm_page *);
/* Check established file pages before clearing modify state or identity. */
#ifdef DIAGNOSTIC
void uvm_pc_assert_charged(struct vm_page *);
#else
#define uvm_pc_assert_charged(pg) do { } while (0)
#endif
/* No live provider charges or waiters when a vnode is initialized/reused. */
void uvm_pc_dirty_vnode_init(struct vnode *);
/* Gauges bracket each request. Error reporting runs in thread context. */
void uvm_pc_writeback_enter(struct vnode *, voff_t, unsigned int);
void uvm_pc_writeback_leave(struct vnode *, voff_t, unsigned int, int);
/* Count successful bytes once per page image under the object lock. */
void uvm_pc_dirty_completed(struct uvm_object *, uint64_t);
void uvm_pc_writeback_error(struct vnode *, voff_t, int);
void uvm_pc_reclaimed(struct vm_page *);
void uvm_pc_domain_writeback(struct uvm_object *, int);

/* Pinned physical provider. No waiting, including completion at IPL_BIO. */
/* Counts allocation and removal of cached file pages even without DEBUG. */
/* Visibility only. Accounting never limits resident cache or buffer growth. */
/* Live provider graph. Every dependency must have independent completion. */
int uvm_pc_throttle_eligible(struct vnode *);
/*
 * The writer retains the device and checks its dependencies before each
 * interruptible sleep and retry.
 */
#define UVM_PC_DIRTY_BYPASS	(-1)
/* Held physical device's current aged share in pages (no reservation). */
unsigned long uvm_pc_dirty_limit(struct vnode *);
int uvm_pc_dirty_low(struct vnode *, unsigned long);
void uvm_pc_dirty_device_register(struct vnode *);
void uvm_pc_dirty_device_unregister(struct vnode *);
/* No VM locks/pages: 1 pressure, 0 room, -1 dependent provider. */
int uvm_pc_dirty_throttled(struct vnode *);
/* One sleep, no vnode lock/fault guard (caller restarts and revalidates). */
int uvm_pc_dirty_wait(struct vnode *, int);
void uvm_pc_cleaner_request(void);
unsigned int uvm_pc_clean_count(void);
unsigned int uvm_pc_clean(unsigned int, int, int *);
/* Consumes a write-locked object. Caller must not use it after return. */
int uvm_pc_clean_object(struct uvm_object *, int);
void uvm_pc_clean_idle(struct uvm_vnode *);
void uvm_pc_writeable(struct uvm_vnode *);
int uvm_pc_page_unmap(struct vm_page *);
/*
 * Only the initial reservation in a read or write system call permits PCATCH.
 */
int uvm_pc_write_enter(size_t, int);
/* Try reserving recovery storage while retaining the I/O lock. */
int uvm_pc_write_tryenter(size_t);
void uvm_pc_write_leave(size_t);
int uvm_reclaim_wait_alloc(struct uvm_reclaim_state *, const char *,
    int, int);
/* No vnode/object lock or local BUSY pages. Caller selects PCATCH or zero. */
int uvm_pc_map_wait_write(int);

#endif
