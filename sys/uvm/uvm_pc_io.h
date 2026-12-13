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

/* Filesystem backing for cached file pages. */
#ifndef _UVM_UVM_PC_IO_H_
#define _UVM_UVM_PC_IO_H_


struct vnode;
struct vm_page;
struct proc;
struct uvm_pc_window;
struct uvm_pc_map;
struct bio_provider;
struct vnode_pageout_ops;
/*
 * Physical devices, nested devices and logical filesystems have separate
 * executors. A logical filesystem callback must not wait for work queued behind
 * it on the same executor.
 */
#define UVM_PC_IO_PHYSICAL	0
#define UVM_PC_IO_MFS		1
#define UVM_PC_IO_VND		2
#define UVM_PC_IO_VND2 3
#define UVM_PC_IO_LOGICAL 4
#define UVM_PC_IO_CLASSES 5
#define UVM_PC_IO_LANES 2
/*
 * Reclaim and writebehind have separate queues, even on UP. These are upper
 * bounds. Below 1 GiB memory and CPU counts limit physical workers.
 * Logical filesystems use their mount's workers.
 */
#ifdef MULTIPROCESSOR
#define UVM_PC_IO_PHYSICAL_WORKERS 2
#else
#define UVM_PC_IO_PHYSICAL_WORKERS 1
#endif
#define UVM_PC_IO_WORKERS ((UVM_PC_IO_CLASSES + \
    UVM_PC_IO_PHYSICAL_WORKERS - 1) * UVM_PC_IO_LANES)

/* Optional buffer allocation is disabled. Device strategy can still wait. */
#define UVM_PC_PAGEIO_NOWAIT	0x01

/* [b] Object lock. An installed segment is stable while its page is busy. */
struct uvm_pc_segment {
	daddr_t us_block;	/* [b] physical DEV_BSIZE sectors */
	uint32_t us_offset;	/* [b] offset within the file page */
	uint32_t us_len;	/* [b] length in bytes */
};

/*
 * FFS supplies the physical extents. Each segment describes a filesystem
 * block, including its contiguous EOF fragments. The superblock format
 * permits power-of-two blocks as small as 2 KiB. FFS checks this at mount.
 * Keep support for those filesystems even though newfs no longer creates
 * them. Reserve enough segments before making pages busy or allocating
 * disk blocks.
 */
#define UVM_PC_MIN_RUN 2048
#define UVM_PC_MAP_SEGS MAX(1, PAGE_SIZE / UVM_PC_MIN_RUN)

/* Byte geometry is page-bounded. Physical sector addresses remain daddr_t. */
CTASSERT(PAGE_SIZE <= UINT32_MAX);
CTASSERT(PAGE_SIZE < UVM_PC_MIN_RUN || PAGE_SIZE % UVM_PC_MIN_RUN == 0);
CTASSERT(UVM_PC_MAP_SEGS <= UINT16_MAX);
CTASSERT(UVM_PC_IO_CLASSES <= UINT16_MAX);

/* Caller-local submit attempts, including failed requests and retries. */

/*
 * LOCKED requires the kernel lock. MPSAFE selects the checked provider
 * path and permits an inherited kernel lock. Fallback acquires only a
 * missing lock. Waits preserve the caller's nesting through sleep.
 * Callers pass the checked mode. Physical backing alone is insufficient.
 */
enum uvm_pc_io_lock {
	UVM_PC_IO_LOCKED,
	UVM_PC_IO_MPSAFE
};

/* Fixed writebehind quantum. Each constituent request still obeys MAXPHYS. */
#define UVM_PC_IO_SUBMITTED 2	/* collect: received device completion */
#define UVM_PC_IO_BATCH_REQUESTS 8
#define UVM_PC_WRITEBACK_PAGES (UVM_PC_IO_BATCH_REQUESTS * \
    UVM_PC_IO_MAXPAGES)
struct uvm_pc_io_batch;
struct bufq_kick;

/*
 * Each physical writeback slot has a fixed request record reserved at boot. A
 * writer or worker can run the job. Inline flushes can try for a separate
 * record and use their private buffer. Preparation covers a contiguous run of
 * one or more full pages. Each request keeps its direct maps and private image
 * through collection. The submitter controls the request except when the
 * callback records completion.
 *
 * Submission checks the device and lock requirements for each request. Legacy
 * foreground I/O requires a device with no userspace or filesystem dependency.
 * An MP-only record refuses a device that needs legacy strategy. The submitted
 * count describes the exact prefix. A bounded wait checks for completion again
 * after at most one sleep. INFSLP waits for all callbacks. Collection requires
 * all callbacks to have completed. The notification hook runs outside ib_mtx
 * and might run after the slot has been reused. It may examine only the job
 * descriptor's current state.
 */
struct uvm_pc_io_batch *uvm_pc_io_batch_init(
    void (*)(void *), void *, volatile u_int *);
/*
 * writeback_jobs_mtx keeps the selected job valid. Device queue wakeups must run
 * after releasing the locks.
 */
u_int uvm_pc_io_batch_promote(struct uvm_pc_io_batch *, struct bufq_kick *);
/* Optional synchronous-flush records: no worker, image or waiting credit. */
struct uvm_pc_io_batch *uvm_pc_io_batch_tryget(struct vnode *,
    struct vm_page **, int);
void uvm_pc_io_batch_put(struct uvm_pc_io_batch *);
void uvm_pc_io_batch_discard(struct uvm_pc_io_batch *);
void uvm_pc_io_batch_reset(struct uvm_pc_io_batch *);
int uvm_pc_io_batch_prepare(struct uvm_pc_io_batch *, struct vnode *,
    struct vm_page **, int, voff_t, vaddr_t, struct vm_page **, int);
int uvm_pc_io_batch_submit(struct uvm_pc_io_batch *, enum uvm_pc_io_lock, int, int);
int uvm_pc_io_batch_ready(struct uvm_pc_io_batch *);
int uvm_pc_io_batch_failed(struct uvm_pc_io_batch *);
int uvm_pc_io_batch_wait(struct uvm_pc_io_batch *, uint64_t);
int uvm_pc_io_batch_collect(struct uvm_pc_io_batch *, int *, int *, int *, enum uvm_pc_io_lock);

/*
 * FFS installs physical maps under the object lock with the page busy. Every
 * file byte that a writable PTE would expose must already have backing. PG_BUSY
 * or PG_WRITEIMAGE keeps the extents stable until output completes. Relocation
 * and free must acquire or drain the affected pages first. The mount keeps um_devvp
 * valid until reclaim drains output and u_nio. A logical map instead retains a
 * filesystem cookie. Its release method cannot sleep or reenter the filesystem
 * and runs without vnode or kernel lock. An unused cookie is cancelled when its
 * spare descriptor is dropped. Uninstalled maps are private to the preparer.
 */
/* A logical record has no provider and no physical segments. */
#define UVM_PC_BACKING_PHYSICAL 1
#define UVM_PC_BACKING_LOGICAL 2
/*
 * Locks used to protect struct members:
 *
 * [v] VM object lock for fields of an installed map.
 * [b] installed under the object lock and stable while the page is busy.
 */
struct uvm_pc_map {
	/* [v] not queued for writeback */
	TAILQ_ENTRY(uvm_pc_map) um_dirtyq;
	struct vm_page *um_page;	/* [v] page on the dirty queue */
	/* [v] normal or flush work queue */
	struct uvm_pc_dirtyq *um_queue;
	uint16_t um_kind;		/* [b] physical or logical backing */
	/* The logical preparation remains valid while the file page is busy. */
	/* [b] callbacks for logical backing */
	const struct vnode_pageout_ops *um_logical_ops;
	void *um_cookie;		/* [b] saved filesystem preparation */
	/* [v] credential reference for logical I/O */
	struct ucred *um_cred;
	off_t um_offset;		/* [b] logical file offset */
	/* [b] device vnode borrowed from mount */
	struct vnode *um_devvp;
	uint16_t um_nsegs;		/* [b] valid physical segments */
	uint16_t um_class;		/* [b] execution class */
	uint32_t um_iosize;		/* [b] mapped length in bytes */
	/* [b] disk extents */
	struct uvm_pc_segment um_segs[UVM_PC_MAP_SEGS];
};

/* Fixed pool initialized before UPC users. Allocation never waits. */
void uvm_pc_map_init(void);
struct uvm_pc_map *uvm_pc_map_alloc(void);
void uvm_pc_map_free(struct uvm_pc_map *);
/* One bounded pause after acquisition unwind. Callers bound retry counts. */
void uvm_pc_map_wait(void);
int uvm_pc_map_reserve(struct uvm_pc_window *);
void uvm_pc_map_release(struct uvm_pc_window *);
struct uvm_pc_map *uvm_pc_map_swap(struct vm_page *, struct uvm_pc_map *);
void uvm_pc_map_replace(struct vm_page *, struct uvm_pc_map *);
void uvm_pc_map_fail(struct vnode *, struct vm_page *, int);
unsigned int uvm_pc_provider_class(struct vnode *);
/*
 * Keep the pages or private I/O image valid through completion.
 * A retained provider can submit without the kernel lock. The legacy
 * strategy path takes the kernel lock before submission.
 */
int uvm_pc_cluster_pages(struct vm_page **, int, voff_t);
/* Object lock or BUSY/WRITEIMAGE keeps initialized padding and maps stable. */
size_t uvm_pc_pageout_bytes(struct vm_page *, voff_t);
int uvm_pc_cluster_image(struct vnode *, struct vnode *, voff_t, daddr_t,
    size_t, vaddr_t, enum uvm_pc_io_lock);
int uvm_pc_pageout_cluster(struct vnode *, struct vm_page **, int,
    voff_t, vaddr_t, struct vm_page **, int, int *,
    enum uvm_pc_io_lock);
/* Optional PAGE_SIZE padding belongs to the caller, never to file data. */
int uvm_pc_pageout(struct vnode *, struct vm_page *, caddr_t, size_t, caddr_t, enum uvm_pc_io_lock);

/* Current producer and its eligibility for the physical reclaim reserve. */
int uvm_pc_worker_index(struct proc *);
int uvm_pc_reclaim_worker_p(struct proc *);

#endif
