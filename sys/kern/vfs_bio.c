/*	$OpenBSD: vfs_bio.c,v 1.221 2026/11/08 08:42:55 miod Exp $	*/
/*	$NetBSD: vfs_bio.c,v 1.44 1996/06/11 11:15:36 pk Exp $	*/

/*
 * Copyright (c) 1994 Christopher G. Demetriou
 * Copyright (c) 1982, 1986, 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
 * (c) UNIX System Laboratories, Inc.
 * All or some portions of this file are derived from material licensed
 * to the University of California by American Telephone and Telegraph
 * Co. or Unix System Laboratories, Inc. and are reproduced herein with
 * the permission of UNIX System Laboratories, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 *	@(#)vfs_bio.c	8.6 (Berkeley) 1/11/94
 */

/*
 * Some references:
 *	Bach: The Design of the UNIX Operating System (Prentice Hall, 1986)
 *	Leffler, et al.: The Design and Implementation of the 4.3BSD
 *		UNIX Operating System (Addison Welley, 1989)
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/malloc.h>
#include <sys/limits.h>
#include <sys/pool.h>
#include <sys/specdev.h>
#include <sys/tracepoint.h>
#include <sys/task.h>
#include <uvm/uvm_extern.h>
#include <uvm/uvm.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#include <uvm/uvm_pc_backing.h>
#endif

#include <sys/conf.h>
#include <sys/disk.h>

/*
 * LP64 updates the 64-bit buffer and mount counters atomically. Other ports
 * use bio_account_mtx and update the pending and total counts together. A
 * snapshot may see counts from different operations. Drop the mutex before
 * cache operations, callbacks or copyout.
 */
#ifdef __LP64__
#define BIO_COUNT(field, delta) \
	atomic_add_long((volatile unsigned long *)&bcstats.field, \
	    (unsigned long)(delta))
#define BIO_MOUNT_COUNT(mp, field) \
	atomic_inc_long((volatile unsigned long *)&(mp)->mnt_stat.field)
static u_int64_t
bio_load64(const void *p)
{
	CTASSERT(sizeof(unsigned long) == sizeof(u_int64_t));
	return READ_ONCE(*(const unsigned long *)p);
}
#else
static struct mutex bio_account_mtx = MUTEX_INITIALIZER(IPL_BIO);
#define BIO_COUNT(field, delta) do { \
	mtx_enter(&bio_account_mtx); \
	bcstats.field += (delta); \
	mtx_leave(&bio_account_mtx); \
} while (0)
#define BIO_MOUNT_COUNT(mp, field) do { \
	mtx_enter(&bio_account_mtx); \
	(mp)->mnt_stat.field++; \
	mtx_leave(&bio_account_mtx); \
} while (0)
#endif

static void
bio_start(int64_t *pending, int64_t *total)
{
#ifdef __LP64__
	CTASSERT(sizeof(unsigned long) == sizeof(*pending));
	atomic_inc_long((volatile unsigned long *)pending);
	atomic_inc_long((volatile unsigned long *)total);
#else
	mtx_enter(&bio_account_mtx);
	(*pending)++;
	(*total)++;
	mtx_leave(&bio_account_mtx);
#endif
}

void
bio_read_start(void)
{
	bio_start(&bcstats.pendingreads, &bcstats.numreads);
}

void
bio_write_start(void)
{
	bio_start(&bcstats.pendingwrites, &bcstats.numwrites);
}

/* One NFS COMMIT RPC can complete writes for several buffers. */
void
bio_pending_write(int delta)
{
	BIO_COUNT(pendingwrites, delta);
}

static void
bio_iostats(struct bcachestats *dst)
{
#ifdef __LP64__
	dst->pendingwrites = bio_load64(&bcstats.pendingwrites);
	dst->pendingreads = bio_load64(&bcstats.pendingreads);
	dst->numwrites = bio_load64(&bcstats.numwrites);
	dst->numreads = bio_load64(&bcstats.numreads);
#else
	mtx_enter(&bio_account_mtx);
	dst->pendingwrites = bcstats.pendingwrites;
	dst->pendingreads = bcstats.pendingreads;
	dst->numwrites = bcstats.numwrites;
	dst->numreads = bcstats.numreads;
	mtx_leave(&bio_account_mtx);
#endif
}

/*
 * The caller keeps the mount alive and protects fields other than the
 * counters.
 */
void
bio_statfs(struct statfs *dst, const struct statfs *src)
{
	if (dst == src)
		return;
#ifdef __LP64__
	CTASSERT(offsetof(struct statfs, f_asyncreads) + 8 ==
	    offsetof(struct statfs, f_fsid));
	memcpy(dst, src, offsetof(struct statfs, f_syncwrites));
	bio_mountstats(dst, src);
	memcpy(&dst->f_fsid, &src->f_fsid,
	    sizeof(*dst) - offsetof(struct statfs, f_fsid));
#else
	mtx_enter(&bio_account_mtx);
	*dst = *src;
	mtx_leave(&bio_account_mtx);
#endif
}

void
bio_mountstats(struct statfs *dst, const struct statfs *src)
{
	if (dst == src)
		return;
#ifdef __LP64__
	dst->f_syncwrites = bio_load64(&src->f_syncwrites);
	dst->f_asyncwrites = bio_load64(&src->f_asyncwrites);
	dst->f_syncreads = bio_load64(&src->f_syncreads);
	dst->f_asyncreads = bio_load64(&src->f_asyncreads);
#else
	mtx_enter(&bio_account_mtx);
	dst->f_syncwrites = src->f_syncwrites;
	dst->f_asyncwrites = src->f_asyncwrites;
	dst->f_syncreads = src->f_syncreads;
	dst->f_asyncreads = src->f_asyncreads;
	mtx_leave(&bio_account_mtx);
#endif
}

/*
 * bufcache_mtx protects buffer lookups, claims, cache queues and page
 * counts. v_buf_mtx protects vnode buffer lists. Each attached buffer holds
 * its vnode. Take the KVA lock after bufcache_mtx. Drop both before pool
 * allocation, VM operations, tracing or taking the kernel lock. A detached
 * busy buffer keeps its VM object until its pages are freed.
 */
struct mutex bufcache_mtx = MUTEX_INITIALIZER(IPL_BIO);

/*
 * The cache and KVA snapshots use their respective locks. I/O counters are
 * read separately, and copyout runs with all locks released.
 */
void
bufcache_stats(struct bcachestats *dst)
{

	KASSERT(dst != &bcstats);
	mtx_enter(&bufcache_mtx);
	dst->numbufs = bcstats.numbufs;

	dst->numbufpages = bcstats.numbufpages;
	dst->numdirtypages = bcstats.numdirtypages;
	dst->numcleanpages = bcstats.numcleanpages;
	dst->cachehits = bcstats.cachehits;
	dst->delwribufs = bcstats.delwribufs;
	buf_kva_stats(dst);
	mtx_leave(&bufcache_mtx);
	bio_iostats(dst);
}

struct uvm_constraint_range high_constraint;

static int nobuffers;		/* bufcache_mtx */
static int needbuffer;		/* bufcache_mtx */
static int64_t buf_reservedpages;	/* granted, not yet allocated (cache) */

/* private bufcache functions */
void bufcache_init(void);
void bufcache_adjust(void);
enum bufcache_event { BUF_CACHE_TAKE, BUF_CACHE_RELEASE };
static void bufcache_trace(enum bufcache_event, unsigned long, int64_t);
static void bufcache_reclaim(void);
static int chillbufs(struct bufcache *, struct bufqueue *, int64_t *);
static void bufcache_settarget(long);
static void bufcache_request(void);
static void bufcache_cleaner_wait(uint64_t, int);
static void bufcache_cleaner_progress(void);
static int bufcache_cleaner_next(int64_t *, int, struct buf **, unsigned long *);
static int bufcache_cleaner_finish(uint64_t);
static uint64_t buf_cleaner_pass(void);
static void buf_cleaner_trace(unsigned long, int);
static int bufcache_reserve(int64_t);
static void bufcache_unreserve(int64_t);
static int buf_attach(struct buf *, struct vnode *, daddr_t);

/*
 * Buffer pool for I/O buffers.
 */
struct pool bufpool;
static struct bufhead bufhead = LIST_HEAD_INITIALIZER(bufhead);
void buf_put(struct buf *);

struct buf *bio_doread(struct vnode *, daddr_t, int, int);
struct buf *buf_get(struct vnode *, daddr_t, size_t);
void bread_cluster_callback(struct buf *);
static int64_t bufcache_recover_pages(int64_t);
static struct buf *incore_locked(struct vnode *vp, daddr_t blkno);
static void buf_unhash(struct buf *);
static struct buf *bufcache_first(struct bufqueue *);
#ifdef HIBERNATE
static struct buf *bufcache_get(int, unsigned long *);
#endif
static struct buf *bufcache_get_locked(int, unsigned long *);
static unsigned long bufcache_take_locked(struct buf *);
static unsigned long bufcache_release(struct buf *, unsigned long);

static void bio_sync_notify(struct buf *);
static int bio_sync_wait(struct buf *);
static int bio_result(struct buf *);
static void bio_settle(struct buf *);
static void bio_child_finish(struct bio_child *);
static void bio_done_notify(struct buf *);
static void bio_provider_write(struct buf *);
static void bio_async_prepare(struct buf *, volatile int *);
static void bio_async_done(struct buf *);
static struct bufq *bio_async_disarm(struct buf *);
#ifdef BIO_PROVIDER_ENABLED
struct bio_provider_request;
static void bio_provider_init(void);
static struct mount *bio_provider_mount_enter(struct buf *, u_int *);
static struct mount *bio_write_mount(struct buf *, u_int *);
static int bio_provider_prepare_mount(struct buf *, struct mount *, u_int);
static struct bio_provider_request *bio_provider_detach(struct buf *);
static void bio_provider_result(struct buf *, struct bio_provider_request *);
static void bio_provider_release(struct bio_provider_request *);
#endif

struct bcachestats bcstats;  /* counters */
long lodirtypages;      /* dirty page count low water mark */
long hidirtypages;      /* dirty page count high water mark */
long targetpages;   	/* target number of pages for cache size */
long buflowpages;	/* smallest size cache allowed */
static long bufhighpages;	/* largest size cache allowed */
long bufbackpages; 	/* minimum number of pages we shrink when asked to */

vsize_t bufkvm;

struct proc *cleanerproc;
/* [c] bufcache_mtx */
static int bd_req;		/* [c] pending cleaner request */
static int bd_retry;		/* [c] cleaner waiting for space */
static uint64_t bd_generation;	/* [c] clean buffer released or page freed */

struct bufcache cleancache;
struct bufqueue dirtyqueue = TAILQ_HEAD_INITIALIZER(dirtyqueue);

int64_t
bufcache_numbufs(void)
{
	int64_t n;

	mtx_enter(&bufcache_mtx);
	n = bcstats.numbufs;
	mtx_leave(&bufcache_mtx);
	return (n);
}

/*
 * A grant becomes allocated pages. The count falls when physical pages are
 * freed.
 */
void
bufcache_countpages(int64_t delta)
{

	mtx_enter(&bufcache_mtx);
	if (delta > 0) {
		KASSERT(buf_reservedpages >= delta);
		buf_reservedpages -= delta;
	}
	bcstats.numbufpages += delta;
	KASSERT(bcstats.numbufpages >= 0);
#ifdef UPC
	/* This helper only updates an atomic counter (no callback or sleep). */

#endif
	if (delta < 0) {
		bufcache_cleaner_progress();
		bufcache_kva_wakeup(buf_kva_avail());
	}
	mtx_leave(&bufcache_mtx);
}

/*
 * Caller holds bufcache_mtx. The KVA count was sampled under the KVA lock.
 */
void
bufcache_kva_wakeup(int64_t available)
{
	int64_t charged;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	charged = bcstats.numbufpages + buf_reservedpages;
	/* Clean supply permits a sized reclaim retry, not a page grant. */
	if (needbuffer && (charged < targetpages || bcstats.numcleanpages != 0) &&
	    available > RESERVE_SLOTS) {
		needbuffer = 0;
		wakeup(&needbuffer);
	}
	if (nobuffers && charged < bufpages) {
		nobuffers = 0;
		wakeup(&nobuffers);
	}
}

/* A predicate alone does not reserve a header. */
int
buf_busy(struct buf *bp)
{
	int busy;

	KERNEL_ASSERT_LOCKED();
	mtx_enter(&bufcache_mtx);
	busy = (bp->b_cflags & BUF_CLAIMED) != 0;
	mtx_leave(&bufcache_mtx);
	return (busy);
}

/*
 * The marker records a position in bufhead without holding its successor.
 * bufcache_mtx protects relinking when a buffer is removed. New headers enter
 * ahead of the marker and cannot extend the scan. Each hold of bufcache_mtx
 * examines at most 64 entries, including other markers.
 *
 * The scan skips other markers without exchanging them, which could otherwise
 * loop at the tail. A batch with only markers and more entries reports busy
 * work and returns. After any progress the scan can release and reacquire the
 * mutex for another batch. An unlocked sample of B_READ and B_INVAL on a
 * claimed buffer is approximate. Only a dirty buffer claimed and dequeued
 * under the mutex can be returned.
 */
struct buf *
buf_syncscan(int *nbusyp)
{
	struct buf_link marker = { .bl_buf = NULL }, *link;
	struct buf *bp, *selected = NULL;
	unsigned long flags, traceflags = 0;
	int nbusy = 0, count, progress;

	mtx_enter(&bufcache_mtx);
	LIST_INSERT_HEAD(&bufhead, &marker, bl_entry);
	for (;;) {
		progress = 0;
		link = LIST_NEXT(&marker, bl_entry);
		for (count = 0; link != NULL && count < 64; count++) {
			bp = link->bl_buf;
			if (bp == NULL) {
				link = LIST_NEXT(link, bl_entry);
				continue;
			}
			LIST_REMOVE(&marker, bl_entry);
			LIST_INSERT_AFTER(link, &marker, bl_entry);
			progress = 1;

			flags = READ_ONCE(bp->b_flags);
			if (bp->b_cflags & BUF_CLAIMED) {
				if ((flags & (B_INVAL | B_READ)) == 0)
					nbusy++;
			} else if (flags & B_DELWRI) {
				bp->b_cflags |= BUF_CLAIMED;
				traceflags = bufcache_take_locked(bp);
				selected = bp;
				goto done;
			}
			link = LIST_NEXT(&marker, bl_entry);
		}

		if (link == NULL)
			break;
		if (!progress) {
			nbusy++;
			break;
		}

		mtx_leave(&bufcache_mtx);
		mtx_enter(&bufcache_mtx);
	}

done:
	LIST_REMOVE(&marker, bl_entry);
	mtx_leave(&bufcache_mtx);

	*nbusyp = nbusy;
	if (selected != NULL)
		bufcache_trace(BUF_CACHE_TAKE, traceflags,
		    atop(selected->b_bufsize));
	return (selected);
}

/*
 * NFS sync runs in independent mount workers during normal shutdown. Leave
 * its delayed writes to those workers so this drain cannot enter a hard RPC.
 * Unwritten NFS headers still count as busy in the final result. The normal
 * scan above keeps its original selection path.
 */
struct buf *
buf_shutdownscan(int *nbusyp)
{
	struct buf_link marker = { .bl_buf = NULL }, *link;
	struct buf *bp, *selected = NULL;
	unsigned long flags, traceflags = 0;
	int nbusy = 0, count, progress;

	mtx_enter(&bufcache_mtx);
	LIST_INSERT_HEAD(&bufhead, &marker, bl_entry);
	for (;;) {
		progress = 0;
		link = LIST_NEXT(&marker, bl_entry);
		for (count = 0; link != NULL && count < 64; count++) {
			bp = link->bl_buf;
			if (bp == NULL) {
				link = LIST_NEXT(link, bl_entry);
				continue;
			}
			LIST_REMOVE(&marker, bl_entry);
			LIST_INSERT_AFTER(link, &marker, bl_entry);
			progress = 1;

			flags = READ_ONCE(bp->b_flags);
			if (bp->b_cflags & BUF_CLAIMED) {
				if ((flags & (B_INVAL | B_READ)) == 0)
					nbusy++;
			} else if (flags & B_DELWRI) {
				if (bp->b_vp != NULL &&
				    bp->b_vp->v_tag == VT_NFS) {
					nbusy++;
				} else {
					bp->b_cflags |= BUF_CLAIMED;
					traceflags = bufcache_take_locked(bp);
					selected = bp;
					goto done;
				}
			}
			link = LIST_NEXT(&marker, bl_entry);
		}

		if (link == NULL)
			break;
		if (!progress) {
			nbusy++;
			break;
		}

		mtx_leave(&bufcache_mtx);
		mtx_enter(&bufcache_mtx);
	}

done:
	LIST_REMOVE(&marker, bl_entry);
	mtx_leave(&bufcache_mtx);

	*nbusyp = nbusy;
	if (selected != NULL)
		bufcache_trace(BUF_CACHE_TAKE, traceflags,
		    atop(selected->b_bufsize));
	return (selected);
}

/* The caller holds bufcache_mtx until any KVA updates are complete. */
int
buf_unclaim_locked(struct buf *bp)
{
	unsigned long flags;
	int wanted, clean;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	wanted = bp->b_cflags & BUF_WANTED;
	flags = READ_ONCE(bp->b_flags);
	clean = bp->b_bufsize > 0 &&
	    (flags & (B_BC | B_BUSY | B_DELWRI | B_INVAL | B_RELEASED)) == B_BC;
	bp->b_cflags &= ~(BUF_CLAIMED | BUF_WANTED);
	WRITE_ONCE(bp->b_io_urgent, 0);
	if (clean)
		bufcache_cleaner_progress();
	if (wanted)
		wakeup(bp);
	return (clean);
}

void
buf_unclaim(struct buf *bp)
{
	int clean, kvawake;

	mtx_enter(&bufcache_mtx);
	kvawake = bp->b_data != NULL && !ISSET(bp->b_flags, B_BUSY);
	clean = buf_unclaim_locked(bp);
	if (kvawake)
		buf_kva_wakeup();
	else if (clean && needbuffer)
		bufcache_kva_wakeup(buf_kva_avail());
	mtx_leave(&bufcache_mtx);
}

static void
buf_unhash(struct buf *bp)
{

	mtx_enter(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	RBT_REMOVE(buf_rb_bufs, &bp->b_vp->v_bufs_tree, bp);
	mtx_leave(&bufcache_mtx);
}

void
buf_put(struct buf *bp)
{
	int deferred;

	KASSERT(!ISSET(bp->b_flags, B_PAGEIO));
	splassert(IPL_BIO);

#ifdef DIAGNOSTIC
	if (bp->b_pobj != NULL)
		KASSERT(bp->b_bufsize > 0);
	if (ISSET(bp->b_flags, B_DELWRI))
		panic("buf_put: releasing dirty buffer");
	if (bp->b_freelist.tqe_next != NOLIST &&
	    bp->b_freelist.tqe_next != (void *)-1)
		panic("buf_put: still on the free list");
	if (bp->b_vnbufs.bl_entry.le_next != (void *)NOLIST &&
	    bp->b_vnbufs.bl_entry.le_next != (void *)-1)
		panic("buf_put: still on the vnode list");
#endif

	mtx_enter(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	KASSERT(bp->b_list.bl_buf == bp);
	LIST_REMOVE(&bp->b_list, bl_entry);
	bcstats.numbufs--;
	mtx_leave(&bufcache_mtx);

	deferred = buf_dealloc_mem(bp);
	buf_unclaim(bp);
	if (deferred)
		return;
	pool_put(&bufpool, bp);
}

/*
 * Initialize buffers and hash links for buffers.
 */
void
bufinit(void)
{
	u_int64_t pages;

	/* Initialization completes before other threads can use the cache. */
	pages = uvm_pagecount(&no_constraint);
	/* take away a guess at how much of this the kernel will consume */
	pages -= (atop(physmem) - atop(uvmexp.free));

	/*
	 * If MD code doesn't say otherwise, use up to 10% of DMA'able
	 * memory for buffers.
	 */
	if (bufcachepercent == 0)
		bufcachepercent = 10;

	/*
	 * XXX these values and their same use in kern_sysctl
	 * need to move into buf.h
	 */
	KASSERT(bufcachepercent <= 90);
	KASSERT(bufcachepercent >= 5);
	if (bufpages == 0)
		bufpages = pages * bufcachepercent / 100;
	if (bufpages < BCACHE_MIN)
		bufpages = BCACHE_MIN;
	KASSERT(bufpages < pages);

	bufhighpages = bufpages;

	/*
	 * Set the base backoff level for the buffer cache.  We will
	 * not allow uvm to steal back more than this number of pages.
	 */
	buflowpages = pages * 5 / 100;
	if (buflowpages < BCACHE_MIN)
		buflowpages = BCACHE_MIN;

	/*
	 * set bufbackpages to 100 pages, or 10 percent of the low water mark
	 * if we don't have that many pages.
	 */

	bufbackpages = buflowpages * 10 / 100;
	if (bufbackpages > 100)
		bufbackpages = 100;

	/*
	 * If the MD code does not say otherwise, reserve 10% of kva
	 * space for mapping buffers.
	 */
	if (bufkvm == 0)
		bufkvm = VM_KERNEL_SPACE_SIZE / 10;

	/*
	 * Don't use more than twice the amount of bufpages for mappings.
	 * It's twice since we map things sparsely.
	 */
	if (bufkvm > bufpages * PAGE_SIZE)
		bufkvm = bufpages * PAGE_SIZE;
	/*
	 * Round bufkvm to MAXPHYS because we allocate chunks of va space
	 * in MAXPHYS chunks.
	 */
	bufkvm &= ~(MAXPHYS - 1);

	pool_init(&bufpool, sizeof(struct buf), 0, IPL_BIO, 0, "bufpl", NULL);
#ifdef BIO_PROVIDER_ENABLED
	bio_provider_init();
#endif

	bufcache_init();

	/*
	 * hmm - bufkvm is an argument because it's static, while
	 * bufpages is global because it can change while running.
 	 */
	buf_mem_init(bufkvm);

	/*
	 * Set the dirty page high water mark to be less than the low
	 * water mark for pages in the buffer cache. This ensures we
	 * can always back off by throwing away clean pages, and give
	 * ourselves a chance to write out the dirty pages eventually.
	 */
	hidirtypages = (buflowpages / 4) * 3;
	lodirtypages = buflowpages / 2;

	/*
	 * We are allowed to use up to the reserve.
	 */
	targetpages = bufpages - RESERVE_PAGES;
}

/* Commit target and its UPC mirror in the same policy order. */
static void
bufcache_settarget(long pages)
{
	long oldtarget;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	oldtarget = targetpages;
	bufpages = MAX(pages, buflowpages);
	targetpages = bufpages - RESERVE_PAGES;
#ifdef UPC
	/* Atomic store only: an older setter must not overwrite this later. */

#endif
	if (targetpages > oldtarget)
		bufcache_kva_wakeup(buf_kva_avail());
}

/* Requests persist while the cleaner is running or sleeping elsewhere. */
static void
bufcache_request(void)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	bd_req = 1;
	wakeup(&bd_req);
}

static void
bufcache_cleaner_wait(uint64_t generation, int retry)
{
	uint64_t deadline, now;

	mtx_enter(&bufcache_mtx);
	if (retry) {
		/*
		 * Requests persist, but alone cannot
		 * bypass this retry interval.
		 */
		deadline = getnsecuptime() + SEC_TO_NSEC(1) / hz;
		bd_retry = 1;
		while (bd_generation == generation &&
		    (now = getnsecuptime()) < deadline) {
			(void)msleep_nsec(&bd_req, &bufcache_mtx, PRIBIO - 7,
			    "cleanretry", deadline - now);
		}
		bd_retry = 0;
	}
	/* Pulse retries once per round, after any required progress backoff. */
	if (needbuffer) {
		needbuffer = 0;
		wakeup(&needbuffer);
	}
	while (!bd_req)
		(void)msleep_nsec(&bd_req, &bufcache_mtx, PRIBIO - 7,
		    "cleaner", INFSLP);
	bd_req = 0;
	mtx_leave(&bufcache_mtx);
}

/* Availability, not submission or a request pulse, permits an early retry. */
static void
bufcache_cleaner_progress(void)
{

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	bd_generation++;
	if (bd_retry)
		wakeup(&bd_req);
}

/*
 * Visit at most the initial dirty queue length. Limit each pass under
 * bufcache_mtx to 64 entries. Move busy buffers to the tail so they cannot
 * hide eligible buffers. Dequeue and claim a selected buffer before
 * dropping the mutex. Return 1 for a partial batch, including a batch with
 * no selection.
 */
static int
bufcache_cleaner_next(int64_t *left, int pushed, struct buf **bpp, unsigned long *flagsp)
{
	struct buf *bp;
	int visited = 0, result = 0;

	*bpp = NULL;
	mtx_enter(&bufcache_mtx);
	if (pushed >= 16 &&
	    bcstats.numbufpages - bcstats.numcleanpages < lodirtypages &&
	    buf_kva_avail() > 2 * RESERVE_SLOTS) {
		*left = 0;
		goto out;
	}
	while (*left > 0 && visited < 64) {
		bp = TAILQ_FIRST(&dirtyqueue);
		if (bp == NULL) {
			*left = 0;
			break;
		}
		(*left)--;
		visited++;
		if (bp->b_cflags & BUF_CLAIMED) {
			TAILQ_REMOVE(&dirtyqueue, bp, b_freelist);
			TAILQ_INSERT_TAIL(&dirtyqueue, bp, b_freelist);
			continue;
		}
		bp->b_cflags |= BUF_CLAIMED;
		*flagsp = bufcache_take_locked(bp);
		*bpp = bp;
		break;
	}
	result = *bpp != NULL || *left != 0;
out:
	mtx_leave(&bufcache_mtx);
	return (result);
}

/*
 * The current drain keeps its low-water target even when only KVA is scarce.
 */
static int
bufcache_cleaner_finish(uint64_t generation)
{
	int retry;

	mtx_enter(&bufcache_mtx);
	/* Outstanding clean writes alone are not selectable dirty work. */
	if (bcstats.delwribufs != 0 &&
	    (bcstats.numbufpages - bcstats.numcleanpages >= lodirtypages ||
	    buf_kva_avail() <= 2 * RESERVE_SLOTS || needbuffer))
		bufcache_request();
	retry = bd_req && bd_generation == generation;
	mtx_leave(&bufcache_mtx);
	return (retry);
}

/* The sysctl changes both the current target and its regrowth limit. */
void
bufadjustlimit(int newbufpages)
{

	mtx_enter(&bufcache_mtx);
	bufcache_settarget(newbufpages);
	bufhighpages = bufpages;
	if (bcstats.numbufpages - bcstats.numcleanpages >= hidirtypages ||
	    buf_kva_avail() <= 2 * RESERVE_SLOTS)
		bufcache_request();
	mtx_leave(&bufcache_mtx);
	bufcache_reclaim();
	bufcache_adjust();
}

/*
 * Back off "size" buffer cache pages. Called by the page
 * daemon to consume buffer cache pages rather than scanning.
 *
 * It returns the reduction in the target, not the number actually freed.
 */
unsigned long
bufbackoff(struct uvm_constraint_range *range, long size)
{
	long pdelta;

	/* Low/backoff watermarks are fixed after initialization. */
	pdelta = MAX(size, bufbackpages);
	mtx_enter(&bufcache_mtx);
	pdelta = MIN(pdelta, bufpages - buflowpages);
	if (pdelta > 0) {
		bufcache_settarget(bufpages - pdelta);
		if (bcstats.numbufpages - bcstats.numcleanpages >= hidirtypages ||
		    buf_kva_avail() <= 2 * RESERVE_SLOTS)
			bufcache_request();
	}
	mtx_leave(&bufcache_mtx);
	if (pdelta > 0) {
		bufcache_reclaim();
		bufcache_adjust();
	}
	/* The atomic policy reduction, not an estimate of pages freed. */
	return (pdelta);
}

/*
 * The busy buffer's flags remain stable before I/O submission. bufcache_mtx
 * protects the scan state. Once I/O starts, the completion path must check the
 * request.
 */
int
buf_readready(struct buf *bp)
{
	unsigned long flags = READ_ONCE(bp->b_flags);

	KASSERT(READ_ONCE(bp->b_cflags) & BUF_CLAIMED);
	KASSERT(bp->b_vp != NULL);
	KASSERT(ISSET(flags, B_BUSY));
	KASSERT(!ISSET(flags, B_INVAL | B_ASYNC | B_SYNCWAIT | B_SUBMIT));
	return (ISSET(flags, B_DONE | B_DELWRI));
}

/*
 * The newly claimed buffer keeps its vnode and logical cache key. b_blkno is
 * either unresolved or the physical address supplied by the caller in
 * DEV_BSIZE units. If the provider cannot handle the request, VOP_STRATEGY
 * needs the kernel lock. Any entry lock is preserved.
 *
 * B_SYNCWAIT requires an immediate biowait before allocating or waiting on
 * unrelated I/O. Read-ahead allocates other buffers first, so cannot use
 * B_SYNCWAIT. The mount and provider references last through completion.
 */
void
bio_read_submit(struct buf *bp, daddr_t blkno, int flags)
{
	int ownkernel = 0;

	KASSERT((flags & ~(B_ASYNC | B_SYNCWAIT)) == 0);
	KASSERT((flags & (B_ASYNC | B_SYNCWAIT)) != (B_ASYNC | B_SYNCWAIT));
	KASSERT(!buf_readready(bp));
#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
	bp->b_blkno = blkno;
	SET(bp->b_flags, B_READ | (flags & B_ASYNC));
	bio_read_start();
	if (ISSET(flags, B_SYNCWAIT))
		(void)bio_sync_prepare(bp);
	/* Per-thread accounting: no other thread writes this member. */
	curproc->p_ru.ru_inblock++;
	if (bio_provider_prepare(bp)) {
		bio_provider_submit(bp);
		return;
	}
	if (ownkernel)
		KERNEL_LOCK();
	VOP_STRATEGY(bp->b_vp, bp);
	/* An asynchronous completion may already have released bp. */
	if (ownkernel)
		KERNEL_UNLOCK();
}

/*
 * Account for cache hits as well as reads submitted to the device. Do this
 * while the buffer still holds its vnode. Submission or release may free
 * the header. Use a mount reference for the count, or take the kernel lock
 * if the mount cannot be referenced. Drop cache and registry mutexes before
 * taking the kernel lock. Release the mount reference before I/O.
 */
static void
bio_read_account(struct buf *bp, int async)
{
	struct vnode *vp = bp->b_vp;
	struct mount *mp = NULL;
	int ownkernel = 0, leased = 0;
#ifdef BIO_PROVIDER_ENABLED
	u_int mntflags;
#endif

	KASSERT(READ_ONCE(bp->b_cflags) & BUF_CLAIMED);
	KASSERT(ISSET(bp->b_flags, B_BUSY));
#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
#ifdef BIO_PROVIDER_ENABLED
	if (ownkernel && !cold && panicstr == NULL &&
	    (vp->v_type == VREG || vp->v_type == VBLK)) {
		mp = bio_provider_mount_enter(bp, &mntflags);
		leased = mp != NULL;
	}
#endif
	if (!leased) {
		if (ownkernel)
			KERNEL_LOCK();
		mp = vp->v_type == VBLK ? vp->v_specmountpoint : vp->v_mount;
	}

	/*
	 * Collect statistics on synchronous and asynchronous reads.
	 * Reads from block devices are charged to their associated
	 * filesystem (if any).
	 */
	if (mp != NULL) {
		if (async == 0)
			BIO_MOUNT_COUNT(mp, f_syncreads);
		else
			BIO_MOUNT_COUNT(mp, f_asyncreads);
	}
#ifdef BIO_PROVIDER_ENABLED
	if (leased)
		vfs_mount_read_leave(mp);
	else
#endif
	if (ownkernel)
		KERNEL_UNLOCK();
}

struct buf *
bio_doread(struct vnode *vp, daddr_t blkno, int size, int flags)
{
	struct buf *bp;
	int async = flags & B_ASYNC;

	bp = getblk(vp, blkno, size, 0, INFSLP);
	bio_read_account(bp, async);

	/*
	 * If buffer does not have valid data, start a read.
	 * Note that if buffer is B_INVAL, getblk() won't return it.
	 * Therefore, it's valid if its I/O has completed or been delayed.
	 */
	if (!buf_readready(bp)) {
		bio_read_submit(bp, bp->b_blkno, flags);
	} else if (async) {
		brelse(bp);
	}

	/* An asynchronous caller must not dereference the returned address. */
	return (bp);
}

/*
 * Read a disk block.
 * This algorithm described in Bach (p.54).
 */
int
bread(struct vnode *vp, daddr_t blkno, int size, struct buf **bpp)
{
	struct buf *bp;

	/* Get buffer for block. */
	/*
	 * This caller reaches biowait without another allocation or I/O wait.
	 */
	bp = *bpp = bio_doread(vp, blkno, size, B_SYNCWAIT);

	/* Wait for the read to complete, and return result. */
	return (biowait(bp));
}

/*
 * Read-ahead multiple disk blocks. The first is sync, the rest async.
 * Trivial modification to the breada algorithm presented in Bach (p.55).
 */
int
breadn(struct vnode *vp, daddr_t blkno, int size, daddr_t rablks[],
    int rasizes[], int nrablks, struct buf **bpp)
{
	struct buf *bp;
	int i;

	bp = *bpp = bio_doread(vp, blkno, size, 0);

	/*
	 * For each of the read-ahead blocks, start a read, if necessary.
	 */
	for (i = 0; i < nrablks; i++) {
		/* If it's in the cache, just go on to next one. */
		if (buf_incore(vp, rablks[i]))
			continue;

		/* Get a buffer for the read-ahead block */
		(void) bio_doread(vp, rablks[i], rasizes[i], B_ASYNC);
	}

	/* Otherwise, we had to start a read for it; wait until it's valid. */
	return (biowait(bp));
}

/*
 * Called from interrupt context.
 */
void
bread_cluster_callback(struct buf *bp)
{
	struct buf **xbpp = bp->b_saveaddr;
	int i;

	if (xbpp[1] != NULL) {
		size_t newsize = xbpp[1]->b_bufsize;

		/*
		 * Shrink this buffer's mapping to only cover its part of
		 * the total I/O.
		 */
		buf_fix_mapping(bp, newsize);
		bp->b_bcount = newsize;
	}

	/* Invalidate read-ahead buffers if read short */
	if (bp->b_resid > 0) {
		for (i = 1; xbpp[i] != NULL; i++)
			continue;
		for (i = i - 1; i != 0; i--) {
			if (xbpp[i]->b_bufsize <= bp->b_resid) {
				bp->b_resid -= xbpp[i]->b_bufsize;
				SET(xbpp[i]->b_flags, B_INVAL);
			} else if (bp->b_resid > 0) {
				bp->b_resid = 0;
				SET(xbpp[i]->b_flags, B_INVAL);
			} else
				break;
		}
	}

	for (i = 1; xbpp[i] != NULL; i++) {
		if (ISSET(bp->b_flags, B_ERROR))
			SET(xbpp[i]->b_flags, B_INVAL | B_ERROR);
		/*
		 * Move the pages from the master buffer's uvm object
		 * into the individual buffer's uvm objects.
		 */
		struct uvm_object *newobj = &xbpp[i]->b_uobj;
		struct uvm_object *oldobj = &bp->b_uobj;
		int page;

		uvm_obj_init(newobj, &bufcache_pager, 1);
		for (page = 0; page < atop(xbpp[i]->b_bufsize); page++) {
			struct vm_page *pg = uvm_pagelookup(oldobj,
			    xbpp[i]->b_poffs + ptoa(page));
			KASSERT(pg != NULL);
			KASSERT(pg->wire_count == 1);
			uvm_pagerealloc(pg, newobj, xbpp[i]->b_poffs + ptoa(page));
		}
		xbpp[i]->b_pobj = newobj;

		biodone(xbpp[i]);
	}

	free(xbpp, M_TEMP, (i + 1) * sizeof(*xbpp));

	if (ISSET(bp->b_flags, B_ASYNC)) {
		brelse(bp);
	} else {
		wakeup(bp);
	}
}

/*
 * Read-ahead multiple disk blocks, but make sure only one (big) I/O
 * request is sent to the disk.
 * XXX This should probably be dropped and breadn should instead be optimized
 * XXX to do fewer I/O requests.
 */
int
bread_cluster(struct vnode *vp, daddr_t blkno, int size, struct buf **rbpp)
{
	struct buf *bp, **xbpp;
	int howmany, maxra, i, inc;
	daddr_t sblkno;

	*rbpp = bio_doread(vp, blkno, size, 0);

	/*
	 * If the buffer is in the cache skip any I/O operation.
	 */
	if (ISSET((*rbpp)->b_flags, B_CACHE))
		goto out;

	if (size != round_page(size))
		goto out;

	if (VOP_BMAP(vp, blkno + 1, NULL, &sblkno, &maxra))
		goto out;

	maxra++;
	if (sblkno == -1 || maxra < 2)
		goto out;

	howmany = MAXPHYS / size;
	if (howmany > maxra)
		howmany = maxra;

	xbpp = mallocarray(howmany + 1, sizeof(*xbpp), M_TEMP, M_NOWAIT);
	if (xbpp == NULL)
		goto out;

	for (i = howmany - 1; i >= 0; i--) {
		size_t sz;

		/*
		 * First buffer allocates big enough size to cover what
		 * all the other buffers need.
		 */
		sz = i == 0 ? howmany * size : 0;

		xbpp[i] = buf_get(vp, blkno + i + 1, sz);
		if (xbpp[i] == NULL) {
			for (++i; i < howmany; i++) {
				SET(xbpp[i]->b_flags, B_INVAL);
				brelse(xbpp[i]);
			}
			free(xbpp, M_TEMP, (howmany + 1) * sizeof(*xbpp));
			goto out;
		}
	}

	bp = xbpp[0];

	xbpp[howmany] = NULL;

	inc = btodb(size);

	for (i = 1; i < howmany; i++) {
		bio_read_start();
		SET(xbpp[i]->b_flags, B_READ | B_ASYNC);
		xbpp[i]->b_blkno = sblkno + (i * inc);
		xbpp[i]->b_bufsize = xbpp[i]->b_bcount = size;
		xbpp[i]->b_data = NULL;
		xbpp[i]->b_pobj = bp->b_pobj;
		xbpp[i]->b_poffs = bp->b_poffs + (i * size);
	}

	KASSERT(bp->b_lblkno == blkno + 1);
	KASSERT(bp->b_vp == vp);

	bp->b_blkno = sblkno;
	SET(bp->b_flags, B_READ | B_ASYNC | B_CALL);

	bp->b_saveaddr = (void *)xbpp;
	bp->b_iodone = bread_cluster_callback;

	bio_read_start();
	VOP_STRATEGY(bp->b_vp, bp);
	curproc->p_ru.ru_inblock++;

out:
	return (biowait(*rbpp));
}

/*
 * The caller holds the buffer before submission and keeps the mount policy
 * stable. Account for cached buffers and PAGEIO images here. Delayed writes
 * were charged when the buffers first became dirty.
 */
static void
bio_write_prepare(struct buf *bp, struct mount *mp, int wasdelayed)
{
	int s;

	KASSERT(!ISSET(bp->b_flags, B_READ | B_DONE | B_DELWRI));
	/* This is a new logical write, not a driver retry. */
	bp->b_error = 0;
	bp->b_wb_error = 0;
	if (mp != NULL) {
		if (ISSET(bp->b_flags, B_ASYNC))
			BIO_MOUNT_COUNT(mp, f_asyncwrites);
		else
			BIO_MOUNT_COUNT(mp, f_syncwrites);
	}
	bio_write_start();
	s = splbio();
	if (wasdelayed)
		reassignbuf(bp);
	else
		curproc->p_ru.ru_oublock++;
	if (vstartio_waited(bp->b_vp))
		(void)bufq_promote(NULL, bp);
	SET(bp->b_flags, B_WRITEINPROG);
	splx(s);
}

/* VOP_STRATEGY and its stack completion record require the kernel lock. */
static void
bio_write_legacy(struct buf *bp, int async)
{
	struct bufq *bq;
	volatile int submitdone = 0;
	int s;

	KERNEL_ASSERT_LOCKED();
	if (async)
		bio_async_prepare(bp, &submitdone);
	VOP_STRATEGY(bp->b_vp, bp);
	if (!async)
		return;
	/* An inline callback may already have released the header. */
	s = splbio();
	if (submitdone) {
		splx(s);
		return;
	}
	bq = bio_async_disarm(bp);
	splx(s);
	/* No header access after disarming. */
	if (bq != NULL)
		bufq_wait(bq);
}

/*
 * Block write.  Described in Bach (p.56)
 */
int
bwrite(struct buf *bp)
{
	return bwrite_report(bp, NULL);
}

int
bwrite_report(struct buf *bp, int *recorded)
{
	struct vnode *vp = bp->b_vp;
	struct mount *mp = NULL;
	u_int mntflags = 0;
	int rv, async, wasdelayed, provider = 0, leased = 0;
	int ownkernel = 0, tookkernel = 0;

	/* Only the synchronous waiter may inspect the completed result. */
	if (recorded != NULL) {
		KASSERT(!ISSET(bp->b_flags, B_ASYNC));
		*recorded = 0;
	}

#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
#ifdef BIO_PROVIDER_ENABLED
	if (ownkernel) {
		mp = bio_write_mount(bp, &mntflags);
		leased = mp != NULL;
	}
#endif
	if (!leased) {
		if (ownkernel) {
			KERNEL_LOCK();
			tookkernel = 1;
		}
		if (vp != NULL)
			mp = vp->v_type == VBLK ?
			    vp->v_specmountpoint : vp->v_mount;
		if (mp != NULL)
			mntflags = mp->mnt_flag;
	}

	async = ISSET(bp->b_flags, B_ASYNC);
	if (!async)
		CLR(bp->b_flags, B_BACKGROUND);

	/*
	 * Convert a synchronous write on an asynchronous mount to a
	 * delayed write unless B_NOCACHE is set. VND already delays
	 * writes in the upper layer and must not delay them again here.
	 */
	if (!async && ISSET(mntflags, MNT_ASYNC) &&
	    !ISSET(bp->b_flags, B_NOCACHE)) {
		bdwrite(bp);
		if (leased)
			vfs_mount_read_leave(mp);
		if (tookkernel)
			KERNEL_UNLOCK();
		return (0);
	}

	wasdelayed = ISSET(bp->b_flags, B_DELWRI);
	CLR(bp->b_flags, B_READ | B_DONE | B_ERROR | B_DELWRI);
	bio_write_prepare(bp, mp, wasdelayed);
	if (!async)
		(void)bio_sync_prepare(bp);

#ifdef BIO_PROVIDER_ENABLED
	if (leased) {
		provider = bio_provider_prepare_mount(bp, mp, mntflags);
		if (!provider) {
			/*
			 * The mount policy reference remains valid until the
			 * kernel lock is held.
			 */
			KERNEL_LOCK();
			tookkernel = 1;
			vfs_mount_read_leave(mp);
		}
	} else
#endif
		provider = bio_provider_prepare(bp);

	if (provider) {
		if (async)
			bio_provider_write(bp);
		else
			bio_provider_submit(bp);
	} else {
		bio_write_legacy(bp, async);
	}

	if (async)
		rv = 0;
	else {
		/*
		 * The waiter collects the result before waiting on unrelated
		 * queue pressure or allocation.
		 */
		rv = biowait(bp);
		if (recorded != NULL)
			*recorded = rv != 0 && bp->b_wb_error &&
			    rv == (bp->b_error != 0 ? bp->b_error : EIO);
		brelse(bp);
	}

	if (tookkernel)
		KERNEL_UNLOCK();
	return (rv);
}

/*
 * Delayed write.
 *
 * The buffer is marked dirty, but is not queued for I/O.
 * This routine should be used when the buffer is expected
 * to be modified again soon, typically a small write that
 * partially fills a buffer.
 *
 * NB: magnetic tapes cannot be delayed; they must be
 * written in the order that the writes are requested.
 *
 * Described in Leffler, et al. (pp. 208-213).
 */
void
bdwrite(struct buf *bp)
{
	CLR(bp->b_flags, B_BACKGROUND);
	/*
	 * If the block hasn't been seen before:
	 *	(1) Mark it as having been seen,
	 *	(2) Charge for the write.
	 *	(3) Make sure it's on its vnode's correct block list,
	 *	(4) If a buffer is rewritten, move it to end of dirty list
	 */
	if (!ISSET(bp->b_flags, B_DELWRI)) {
		SET(bp->b_flags, B_DELWRI);
		reassignbuf(bp);
		curproc->p_ru.ru_oublock++;		/* XXX */
	}

	/* The "write" is done, so mark and release the buffer. */
	CLR(bp->b_flags, B_NEEDCOMMIT);
	CLR(bp->b_flags, B_NOCACHE); /* Must cache delayed writes */
	SET(bp->b_flags, B_DONE);
	brelse(bp);
}

/*
 * Asynchronous block write; just an asynchronous bwrite().
 */
static void
bawrite_common(struct buf *bp, int background)
{
	int ownkernel = 0;

	CLR(bp->b_flags, B_BACKGROUND);
	if (background)
		SET(bp->b_flags, B_BACKGROUND);
	SET(bp->b_flags, B_ASYNC);
#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
	/*
	 * The busy buffer holds the vnode. Test vop_bwrite under
	 * v_interlock.
	 */
	if (ownkernel && vn_bwrite_generic(bp->b_vp)) {
		(void)bwrite(bp);
		return;
	}
	if (ownkernel)
		KERNEL_LOCK();
	VOP_BWRITE(bp);
	/* The callback may have released bp, including inline completion. */
	if (ownkernel)
		KERNEL_UNLOCK();
}

void
bawrite(struct buf *bp)
{
	bawrite_common(bp, 0);
}

void
bawrite_background(struct buf *bp)
{
	bawrite_common(bp, 1);
}

/*
 * Must be called at splbio()
 */
void
buf_dirty(struct buf *bp)
{
	splassert(IPL_BIO);

#ifdef DIAGNOSTIC
	if (!ISSET(bp->b_flags, B_BUSY))
		panic("Trying to dirty buffer on freelist!");
#endif

	if (ISSET(bp->b_flags, B_DELWRI) == 0) {
		SET(bp->b_flags, B_DELWRI);
		reassignbuf(bp);
	}
}

/*
 * Must be called at splbio()
 */
void
buf_undirty(struct buf *bp)
{
	splassert(IPL_BIO);

#ifdef DIAGNOSTIC
	if (!ISSET(bp->b_flags, B_BUSY))
		panic("Trying to undirty buffer on freelist!");
#endif
	if (ISSET(bp->b_flags, B_DELWRI)) {
		CLR(bp->b_flags, B_DELWRI);
		reassignbuf(bp);
	}
}

/*
 * A buffer write error is recorded at most once and before vwakeup. Buffer
 * release checks for errors before submission as well. A cached NFS buffer may
 * already have B_DONE set when uiomove fails. The error marker is reset for a
 * new write or vnode association.
 */
static void
bio_write_error(struct buf *bp, int error)
{
	if (bp->b_vp == NULL || bp->b_vp->v_type != VREG || bp->b_wb_error)
		return;
	bp->b_wb_error = 1;
	vbioerror_set(bp->b_vp, error);
}

/*
 * Release a buffer on to the free lists.
 * Described in Bach (p. 46).
 */
void
brelse(struct buf *bp)
{
	unsigned long flags, traceflags;
	int64_t pages;
	int s, reclaim, adjust;

	/* The caller can now change the completed buffer's flags. */
	flags = READ_ONCE(bp->b_flags);
	KASSERT(!ISSET(flags, B_PAGEIO));
	KASSERT(!ISSET(flags, B_SYNCWAIT | B_SYNCARMED | B_SUBMIT));
	if (bp->b_data != NULL)
		KASSERT(bp->b_bufsize > 0);

	if (ISSET(flags, B_NOCACHE | B_ERROR | B_INVAL)) {
		/*
		 * The buffer stays busy until its cache entry and pages are
		 * gone.
		 */
		s = splbio();
		SET(bp->b_flags, B_INVAL);
		if (ISSET(flags, B_ERROR) && !ISSET(flags, B_READ))
			bio_write_error(bp, bp->b_error != 0 ? bp->b_error : EIO);
		CLR(bp->b_flags, B_DELWRI);
		if (bp->b_vp) {
			buf_unhash(bp);
			brelvp(bp);
		}
		bp->b_vp = NULL;
		/*
		 * buf_put unlinks the header from the global buffer list and
		 * frees or defers freeing its backing before dropping the
		 * claim.
		 */
		buf_put(bp);
		splx(s);
	} else {
		mtx_enter(&bufcache_mtx);
		pages = atop(bp->b_bufsize);
		traceflags = bufcache_release(bp, flags);
		buf_release(bp);
		/* The header can be reused after this mutex is released. */
		reclaim = bcstats.numbufpages + buf_reservedpages > targetpages;
		adjust = 0;
		if (!reclaim)
			adjust = chillbufs(&cleancache, &cleancache.warmqueue,
			    &cleancache.warmbufpages) ||
			    chillbufs(&cleancache, &cleancache.hotqueue,
			    &cleancache.hotbufpages);
		if (needbuffer && bcstats.numdirtypages != 0)
			bufcache_request();
		if (nobuffers) {
			nobuffers = 0;
			wakeup(&nobuffers);
		}
		mtx_leave(&bufcache_mtx);
		bufcache_trace(BUF_CACHE_RELEASE, traceflags, pages);
		if (reclaim)
			(void)bufcache_recover_pages(0);
		if (reclaim || adjust)
			bufcache_adjust();
		return;
	}

	mtx_enter(&bufcache_mtx);
	if (needbuffer && bcstats.numdirtypages != 0)
		bufcache_request();
	if (nobuffers) {
		nobuffers = 0;
		wakeup(&nobuffers);
	}
	mtx_leave(&bufcache_mtx);
}

/*
 * Inspect B_INVAL while the lookup lock keeps the header alive. This is
 * only a cache hint. getblk must search for the key even in an invalid busy
 * NFS buffer.
 */
static struct buf *
incore_locked(struct vnode *vp, daddr_t blkno)
{
	struct buf *bp;
	struct buf b;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	b.b_lblkno = blkno;
	bp = RBT_FIND(buf_rb_bufs, &vp->v_bufs_tree, &b);
	if (bp != NULL && ISSET(READ_ONCE(bp->b_flags), B_INVAL))
		bp = NULL;

	return (bp);
}

/*
 * Only the lookup result escapes the tree interlock. No buffer pointer remains
 * valid here after unlock.
 */
int
buf_incore(struct vnode *vp, daddr_t blkno)
{
	int cached;

	mtx_enter(&bufcache_mtx);
	cached = incore_locked(vp, blkno) != NULL;
	mtx_leave(&bufcache_mtx);

	return (cached);
}

/*
 * bufcache_mtx protects lookup, the test for a complete clean idle buffer and
 * the claim. The caller keeps the vnode referenced. No allocation or wait for
 * a buffer or KVA is needed. Failure makes no change. Success returns a busy
 * buffer for the caller to release with brelse. Tracing runs after the cache
 * locks are released and may take the kernel lock.
 */
struct buf *
buf_getclean(struct vnode *vp, daddr_t blkno, int size)
{
	struct buf *bp, b;
	unsigned long flags, traceflags;

	if (size <= 0 || size > MAXPHYS)
		return (NULL);
	mtx_enter(&bufcache_mtx);
	b.b_lblkno = blkno;
	bp = RBT_FIND(buf_rb_bufs, &vp->v_bufs_tree, &b);
	/*
	 * A claimant may still change flags, data and size outside this mutex.
	 */
	if (bp == NULL || (bp->b_cflags & BUF_CLAIMED))
		goto miss;
	flags = bp->b_flags;
	if ((flags & (B_BC | B_DONE)) != (B_BC | B_DONE) ||
	    (flags & (B_BUSY | B_DELWRI | B_WRITEINPROG | B_ERROR | B_INVAL |
	    B_RELEASED | B_PAGEIO)) != 0 ||
	    bp->b_data == NULL || bp->b_bcount != size ||
	    bp->b_bufsize < size || bp->b_resid != 0)
		goto miss;
	bp->b_cflags |= BUF_CLAIMED;
	traceflags = bufcache_take_locked(bp);
	buf_acquire_nomap_locked(bp);
	mtx_leave(&bufcache_mtx);
	bufcache_trace(BUF_CACHE_TAKE, traceflags, atop(bp->b_bufsize));
	return (bp);
miss:
	mtx_leave(&bufcache_mtx);
	return (NULL);
}

/*
 * Get a block of requested size that is associated with
 * a given vnode and block offset. If it is found in the
 * block cache, mark it as having been found, make it busy
 * and return it. Otherwise, return an empty block of the
 * correct size. It is up to the caller to ensure that the
 * cached blocks be of the correct size.
 */
struct buf *
getblk(struct vnode *vp, daddr_t blkno, int size, int slpflag,
    uint64_t slptimeo)
{
	struct bufq_kick kick;
	struct buf *bp;
	struct buf b;
	unsigned long traceflags = 0;
	int s, error, mapped, maplocked, ownkernel = 0;

#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif

	/* NFS can keep an invalid buffer claimed until its write finishes. */
start:
	mapped = 0;
	mtx_enter(&bufcache_mtx);
	b.b_lblkno = blkno;
	bp = RBT_FIND(buf_rb_bufs, &vp->v_bufs_tree, &b);
	if (bp != NULL) {
		if (bp->b_cflags & BUF_CLAIMED) {
			bp->b_cflags |= BUF_WANTED;
			if (bio_promote_prepare(bp, &kick)) {
				mtx_leave(&bufcache_mtx);
				bufq_kick_run(&kick);
				goto start;
			}
			error = msleep_nsec(bp, &bufcache_mtx,
			    slpflag | (PRIBIO + 1), "getblk", slptimeo);
			mtx_leave(&bufcache_mtx);
			if (error)
				return (NULL);
			goto start;
		}
		bp->b_cflags |= BUF_CLAIMED;
		traceflags = bufcache_take_locked(bp);
		if (!ISSET(traceflags, B_INVAL)) {
			bcstats.cachehits++;
			if (bp->b_data != NULL) {
				SET(bp->b_flags, B_CACHE);
				buf_acquire_nomap_locked(bp);
				mapped = 1;
			}
		}
	}
	mtx_leave(&bufcache_mtx);

	if (bp != NULL && !ISSET(bp->b_flags, B_INVAL)) {
		if (mapped) {
			bufcache_trace(BUF_CACHE_TAKE, traceflags,
			    atop(bp->b_bufsize));
			return (bp);
		}
		/*
		 * Only the caller can change the busy buffer's flags before
		 * submission.
		 */
		KASSERT(!ISSET(bp->b_flags, B_BUSY));
		SET(bp->b_flags, B_CACHE | B_BUSY);
		bufcache_trace(BUF_CACHE_TAKE, traceflags, atop(bp->b_bufsize));
		maplocked = !buf_map_mpsafe(bp);
		if (maplocked && ownkernel)
			KERNEL_LOCK();
		buf_map(bp);
		if (maplocked && ownkernel)
			KERNEL_UNLOCK();
		return (bp);
	}

	/* The invalid buffer remains busy until it is freed. */
	if (bp != NULL) {
		s = splbio();
		bufcache_trace(BUF_CACHE_TAKE, traceflags, atop(bp->b_bufsize));
		buf_acquire_nomap(bp);
		brelse(bp);
		splx(s);
		bp = NULL;
	} else
		bp = buf_get(vp, blkno, size);
	if (bp == NULL)
		goto start;

	return (bp);
}

/*
 * Get an empty, disassociated buffer of given size.
 */
struct buf *
geteblk(size_t size)
{
	struct buf *bp;

	while ((bp = buf_get(NULL, 0, size)) == NULL)
		continue;

	return (bp);
}

/*
 * The reservation precedes pool and VM work. After a wait for memory or
 * cleaning, the size is checked again. Reserved pages remain charged until
 * allocated or the reservation is cancelled.
 */
static int
bufcache_reserve(int64_t npages)
{
	int reclaim;
	int64_t charged, slots;

	mtx_enter(&bufcache_mtx);
	if (bufpages < bufhighpages)
		bufcache_settarget(bufhighpages);
	slots = buf_kva_avail();
	if (bcstats.numbufpages - bcstats.numcleanpages >= hidirtypages ||
	    slots <= 2 * RESERVE_SLOTS)
		bufcache_request();
	charged = bcstats.numbufpages + buf_reservedpages;
	reclaim = charged + npages > targetpages;
	mtx_leave(&bufcache_mtx);
	if (reclaim) {
		(void)bufcache_recover_pages(npages);
		bufcache_adjust();
	}

	mtx_enter(&bufcache_mtx);
	charged = bcstats.numbufpages + buf_reservedpages;
	slots = buf_kva_avail();
	if ((charged + npages > targetpages || slots <= RESERVE_SLOTS) &&
	    curproc != syncerproc && curproc != cleanerproc) {
		bufcache_request();
		needbuffer = 1;
		(void)msleep_nsec(&needbuffer, &bufcache_mtx, PRIBIO,
		    "needbuffer", INFSLP);
		mtx_leave(&bufcache_mtx);
		return (0);
	}
	if (charged + npages > bufpages) {
		nobuffers = 1;
		(void)msleep_nsec(&nobuffers, &bufcache_mtx, PRIBIO,
		    "nobuffers", INFSLP);
		mtx_leave(&bufcache_mtx);
		return (0);
	}
	buf_reservedpages += npages;
	mtx_leave(&bufcache_mtx);
	return (1);
}

static void
bufcache_unreserve(int64_t npages)
{

	mtx_enter(&bufcache_mtx);
	KASSERT(buf_reservedpages >= npages);
	buf_reservedpages -= npages;
	bufcache_kva_wakeup(buf_kva_avail());
	mtx_leave(&bufcache_mtx);
}

/*
 * Take v_buf_mtx before bufcache_mtx or the syncer wheel lock. Drop it
 * before mapping, sleeping or calling the filesystem. b_vlist records list
 * membership separately from b_flags.
 */
static void
buf_vlist_insert(struct vnode *vp, struct buf *bp, int list)
{
	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);
	KASSERT(bp->b_vlist == BUF_VLIST_NONE);
	KASSERT(bp->b_vnbufs.bl_buf == bp);

	switch (list) {
	case BUF_VLIST_CLEAN:
		LIST_INSERT_HEAD(&vp->v_cleanblkhd, &bp->b_vnbufs, bl_entry);
		KASSERT(vp->v_numclean != UINT_MAX);
		vp->v_numclean++;
		break;
	case BUF_VLIST_DIRTY:
		LIST_INSERT_HEAD(&vp->v_dirtyblkhd, &bp->b_vnbufs, bl_entry);
		KASSERT(vp->v_numdirty != UINT_MAX);
		vp->v_numdirty++;
		break;
	default:
		panic("buf_vlist_insert: list %d", list);
	}
	bp->b_vlist = list;
}

static void
buf_vlist_remove(struct vnode *vp, struct buf *bp)
{
	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);

	switch (bp->b_vlist) {
	case BUF_VLIST_NONE:
		return;
	case BUF_VLIST_CLEAN:
		KASSERT(vp->v_numclean != 0);
		vp->v_numclean--;
		break;
	case BUF_VLIST_DIRTY:
		KASSERT(vp->v_numdirty != 0);
		vp->v_numdirty--;
		break;
	default:
		panic("buf_vlist_remove: list %d", bp->b_vlist);
	}
	LIST_REMOVE(&bp->b_vnbufs, bl_entry);

	LIST_NEXT(&bp->b_vnbufs, bl_entry) = (void *)NOLIST;
	bp->b_vlist = BUF_VLIST_NONE;
}

/* Counts exclude cursors. A marker never makes a clean vnode look dirty. */
int
buf_vlist_empty(struct vnode *vp, int list)
{
	int empty;

	mtx_enter(&vp->v_buf_mtx);
	switch (list) {
	case BUF_VLIST_CLEAN:
		empty = vp->v_numclean == 0;
		break;
	case BUF_VLIST_DIRTY:
		empty = vp->v_numdirty == 0;
		break;
	case BUF_VLIST_ALL:
		empty = vp->v_numclean == 0 && vp->v_numdirty == 0;
		break;
	default:
		panic("buf_vlist_empty: list %d", list);
	}
	mtx_leave(&vp->v_buf_mtx);
	return (empty);
}

#define BUF_WALK_BATCH	64

/*
 * New and reassigned buffers enter ahead of the cursors. The cursor advances
 * before the mutex is dropped, so dirtying a buffer again cannot extend the
 * walk. The vnode reference lasts through buf_walk_done.
 */
void
buf_walk_init(struct buf_walk *walk, struct vnode *vp, int list)
{
	struct buf_link *marker = &walk->bw_marker;

	walk->bw_vp = vp;
	walk->bw_left = BUF_WALK_BATCH;
	marker->bl_buf = NULL;
	mtx_enter(&vp->v_buf_mtx);
	KASSERT(vp->v_numscans != UINT_MAX);
	vp->v_numscans++;
	if (list == BUF_VLIST_CLEAN)
		LIST_INSERT_HEAD(&vp->v_cleanblkhd, marker, bl_entry);
	else if (list == BUF_VLIST_DIRTY)
		LIST_INSERT_HEAD(&vp->v_dirtyblkhd, marker, bl_entry);
	else
		panic("buf_walk_init: list %d", list);
	mtx_leave(&vp->v_buf_mtx);
}

static struct buf *
buf_walk_advance(struct buf_walk *walk)
{
	struct buf_link *link, *marker = &walk->bw_marker;

	MUTEX_ASSERT_LOCKED(&walk->bw_vp->v_buf_mtx);

	link = LIST_NEXT(marker, bl_entry);
	while (link != NULL && link->bl_buf == NULL)
		link = LIST_NEXT(link, bl_entry);
	if (link != NULL) {
		/*
		 * Exchanging two markers without passing any buffers would
		 * stall both scans.
		 */
		LIST_REMOVE(marker, bl_entry);
		LIST_INSERT_AFTER(link, marker, bl_entry);
	}
	return (link == NULL ? NULL : link->bl_buf);
}

/*
 * A batch counts at most 64 real buffers, including claims returned by earlier
 * calls and busy buffers skipped between them. The cursor skips other markers
 * without charging them to this budget. They cannot move while v_buf_mtx is
 * held. A batch can return 1 with no buffer. Zero means the walk has reached
 * the end. Sleepable callers can pause after releasing a claim. Other callers
 * get a fresh budget here when it reaches zero, without a scheduling point.
 */
int
buf_walk_next(struct buf_walk *walk, struct buf **bpp)
{
	struct vnode *vp = walk->bw_vp;
	struct buf *bp;

	if (walk->bw_left == 0)
		walk->bw_left = BUF_WALK_BATCH;
	*bpp = NULL;
	mtx_enter(&vp->v_buf_mtx);
	while (walk->bw_left != 0) {
		bp = buf_walk_advance(walk);
		if (bp == NULL) {
			mtx_leave(&vp->v_buf_mtx);
			return (0);
		}
		walk->bw_left--;
		mtx_enter(&bufcache_mtx);
		if ((bp->b_cflags & BUF_CLAIMED) == 0) {
			bp->b_cflags |= BUF_CLAIMED;
			*bpp = bp;
		}
		mtx_leave(&bufcache_mtx);
		if (*bpp != NULL)
			break;
	}
	mtx_leave(&vp->v_buf_mtx);
	return (1);
}

/*
 * Sleepable callers can pause after releasing or submitting a buffer, even
 * before the budget is exhausted. The vnode reference and linked cursor span
 * the pause. No claim or list lock may be held. An exhausted budget is
 * renewed. sched_pause may yield on any call. The caller must recheck its
 * predicate after finishing the walk. Non-sleeping and filtered predicate
 * walks do not call this helper.
 */
void
buf_walk_pause(struct buf_walk *walk)
{
	if (cold || panicstr)
		return;

	MUTEX_ASSERT_UNLOCKED(&walk->bw_vp->v_buf_mtx);
	MUTEX_ASSERT_UNLOCKED(&bufcache_mtx);

	if (walk->bw_left == 0)
		walk->bw_left = BUF_WALK_BATCH;
	sched_pause(yield);
}

static void
buf_walk_remove(struct buf_walk *walk)
{
	struct vnode *vp = walk->bw_vp;

	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);
	KASSERT(walk->bw_marker.bl_buf == NULL);
	KASSERT(vp->v_numscans != 0);

	LIST_REMOVE(&walk->bw_marker, bl_entry);
	vp->v_numscans--;
	walk->bw_vp = NULL;
}

void
buf_walk_done(struct buf_walk *walk)
{
	struct vnode *vp = walk->bw_vp;

	mtx_enter(&vp->v_buf_mtx);
	buf_walk_remove(walk);
	mtx_leave(&vp->v_buf_mtx);
}

/*
 * A vnode output waiter needs queued writes on both dirty and clean lists.
 * v_iowait is already set for this vnode. vstartio_waited handles writes
 * started later. Keep the cursor while dropping the list lock. Take a
 * separate backend reference for a queue kick and perform it after
 * unlocking.
 */
void
buf_promote_vnode(struct vnode *vp)
{
#ifdef BIO_PROVIDER_ENABLED
	const int lists[] = { BUF_VLIST_CLEAN, BUF_VLIST_DIRTY };
	struct buf_walk walk;
	struct bufq_kick kick;
	struct buf *bp;
	u_int i;
	int end, run;

	for (i = 0; i < nitems(lists); i++) {
		buf_walk_init(&walk, vp, lists[i]);
		end = 0;
		while (!end) {
			run = 0;
			/*
			 * pause does not schedule or renew during cold/panic.
			 */
			if (walk.bw_left == 0)
				walk.bw_left = BUF_WALK_BATCH;

			mtx_enter(&vp->v_buf_mtx);
			while (walk.bw_left != 0) {
				walk.bw_left--;
				bp = buf_walk_advance(&walk);
				if (bp == NULL) {
					end = 1;
					break;
				}
				mtx_enter(&bufcache_mtx);
				if (bp->b_cflags & BUF_CLAIMED)
					run = bio_promote_prepare(bp, &kick);
				mtx_leave(&bufcache_mtx);
				if (run)
					break;
			}
			mtx_leave(&vp->v_buf_mtx);

			if (run)
				bufq_kick_run(&kick);
			if (!end)
				buf_walk_pause(&walk);
		}
		buf_walk_done(&walk);
	}
#endif
}

/*
 * bufcache_mtx protects the final list check and the wait. The lookup restarts
 * after a sleep because the buffer may be gone. present distinguishes an empty
 * list from a retry.
 */
int
buf_vlist_wait(struct vnode *vp, int list, int flags, int slpflag,
    uint64_t slptimeo, int *present)
{
	struct buf_walk walk;
	struct bufq_kick kick;
	struct buf *bp;
	int count, s, waiting, promote, error = 0;

	*present = 0;
	buf_walk_init(&walk, vp, list);

	/*
	 * Both mutexes run at IPL_BIO, including the transition to msleep.
	 */
	s = splbio();
	mtx_enter(&vp->v_buf_mtx);
	for (;;) {
		for (count = 0; count < 64; count++) {
			bp = buf_walk_advance(&walk);
			if (bp == NULL)
				goto done;
			if ((flags & BUF_VWAIT_SKIPMETA) && bp->b_lblkno < 0)
				continue;

			mtx_enter(&bufcache_mtx);
			if ((flags & BUF_VWAIT_BUSY) &&
			    (bp->b_cflags & BUF_CLAIMED) == 0) {
				mtx_leave(&bufcache_mtx);
				continue;
			}
			/*
			 * Unclaimed flags cannot change until
			 * this cache hold ends.
			 */
			if ((flags & BUF_VWAIT_NOCOMMIT) &&
			    (bp->b_cflags & BUF_CLAIMED) == 0 &&
			    (bp->b_flags & B_NEEDCOMMIT)) {
				mtx_leave(&bufcache_mtx);
				continue;
			}

			*present = 1;
			waiting = bp->b_cflags & BUF_CLAIMED;
			promote = 0;
			if (waiting) {
				bp->b_cflags |= BUF_WANTED;
				promote = bio_promote_prepare(bp, &kick);
			}

			buf_walk_remove(&walk);
			mtx_leave(&vp->v_buf_mtx);
			if (promote) {
				mtx_leave(&bufcache_mtx);
				splx(s);
				bufq_kick_run(&kick);
				/* Restart the protected predicate walk. */
				return (0);
			}

			if (waiting) {
				error = msleep_nsec(bp, &bufcache_mtx,
				    slpflag | (PRIBIO + 1), "bufwait", slptimeo);
			}
			mtx_leave(&bufcache_mtx);
			splx(s);
			return (error);
		}

		mtx_leave(&vp->v_buf_mtx);
		/* The linked cursor keeps our place across an interrupt. */
		splx(s);
		s = splbio();
		mtx_enter(&vp->v_buf_mtx);
	}

done:
	buf_walk_remove(&walk);
	mtx_leave(&vp->v_buf_mtx);
	splx(s);
	return (0);
}

/*
 * The caller holds a vnode reference and has exclusive use of this buffer.
 */
static void
buf_vnode_attach(struct vnode *vp, struct buf *bp)
{
	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);

	if (bp->b_vp != NULL)
		panic("bgetvp: not free");

	bp->b_vp = vp;
	/* Private pooled/raw headers need not have been zeroed. */
	bp->b_wb_error = 0;
	if (vp->v_type == VBLK || vp->v_type == VCHR)
		bp->b_dev = vp->v_rdev;
	else
		bp->b_dev = NODEV;

	/*
	 * Physical/swap headers do not come through cache claim initialization.
	 */
	if ((bp->b_flags & B_BC) == 0)
		bp->b_cflags = BUF_CLAIMED;
	bp->b_vlist = BUF_VLIST_NONE;
	bp->b_vnbufs.bl_buf = bp;
	buf_vlist_insert(vp, bp, BUF_VLIST_CLEAN);
}

void
bgetvp(struct vnode *vp, struct buf *bp)
{
	vhold(vp);
	mtx_enter(&vp->v_buf_mtx);
	buf_vnode_attach(vp, bp);
	mtx_leave(&vp->v_buf_mtx);
}

void
brelvp(struct buf *bp)
{
	struct vnode *vp = bp->b_vp;
	int private;

	if (vp == NULL)
		panic("brelvp: NULL");
	private = (bp->b_flags & B_BC) == 0;
	mtx_enter(&vp->v_buf_mtx);
	buf_vlist_remove(vp, bp);
	vn_syncer_remove_if_clean(vp);
	bp->b_vp = NULL;
	mtx_leave(&vp->v_buf_mtx);
	vdrop(vp);
	if (private)
		buf_unclaim(bp);
}

/*
 * Replace the vnode associated with this buffer. Transfer any pending
 * output to the new vnode before waking waiters on the old one. Drop
 * the old vnode's buffer mutex before locking the new vnode.
 */
void
buf_replacevnode(struct buf *bp, struct vnode *newvp)
{
	struct vnode *oldvp = bp->b_vp;

	KERNEL_ASSERT_LOCKED();

	if (oldvp != NULL) {
		/*
		 * Removing the vnode association leaves the buffer allocated.
		 */
		vhold(oldvp);
		brelvp(bp);
	}
	if ((bp->b_flags & (B_READ | B_DONE)) == 0) {

		vstartio(newvp);
		vwakeup(oldvp);
	}
	if (oldvp != NULL)
		vdrop(oldvp);
	bgetvp(newvp, bp);
	mtx_enter(&newvp->v_buf_mtx);
	buf_vlist_remove(newvp, bp);
	mtx_leave(&newvp->v_buf_mtx);
}

/*
 * Put the buffer on the appropriate clean or dirty list on its vnode.
 * Schedule newly dirty vnodes for the filesystem syncer.
 */
void
reassignbuf(struct buf *bp)
{
	struct vnode *vp = bp->b_vp;
	int delay, dirty = (bp->b_flags & B_DELWRI) != 0;

	mtx_enter(&vp->v_buf_mtx);
	buf_vlist_remove(vp, bp);
	buf_vlist_insert(vp, bp,
	    dirty ? BUF_VLIST_DIRTY : BUF_VLIST_CLEAN);
	if (!dirty)
		vn_syncer_remove_if_clean(vp);
	else {
		switch (vp->v_type) {
		case VDIR:
			delay = syncdelay / 2;
			break;
		case VBLK:
			if (READ_ONCE(vp->v_specmountpoint) != NULL) {
				delay = syncdelay / 3;
				break;
			}
			/* FALLTHROUGH */
		default:
			delay = syncdelay;
		}
		vn_syncer_add_if_absent(vp, delay);
	}
	mtx_leave(&vp->v_buf_mtx);
}

/*
 * The cache key, vnode association and global list entry become visible
 * together.
 */
static int
buf_attach(struct buf *bp, struct vnode *vp, daddr_t blkno)
{
	struct buf key;

	if (vp != NULL) {
		vhold(vp);
		mtx_enter(&vp->v_buf_mtx);
	}
	mtx_enter(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	if (vp != NULL) {
		key.b_lblkno = blkno;
		if (RBT_FIND(buf_rb_bufs, &vp->v_bufs_tree, &key)) {
			mtx_leave(&bufcache_mtx);
			mtx_leave(&vp->v_buf_mtx);
			vdrop(vp);
			return (0);
		}
		bp->b_blkno = bp->b_lblkno = blkno;
		buf_vnode_attach(vp, bp);
		if (RBT_INSERT(buf_rb_bufs, &vp->v_bufs_tree, bp))
			panic("buf_attach: dup lblk vp %p bp %p", vp, bp);
	} else
		SET(bp->b_flags, B_INVAL);
	bp->b_list.bl_buf = bp;
	LIST_INSERT_HEAD(&bufhead, &bp->b_list, bl_entry);
	bcstats.numbufs++;
	mtx_leave(&bufcache_mtx);
	if (vp != NULL)
		mtx_leave(&vp->v_buf_mtx);
	return (1);
}

/*
 * A new buffer is initialized and claimed before insertion. If another thread
 * wins the race for the same key, the unused unmapped object is freed and
 * lookup starts again. An entry kernel lock is preserved. Mapping takes the
 * kernel lock only where required.
 */
struct buf *
buf_get(struct vnode *vp, daddr_t blkno, size_t size)
{
	struct buf *bp;
	int poolwait = size == 0 ? PR_NOWAIT : PR_WAITOK;
	int s, attached, maplocked = 0, ownkernel = 0;
	int64_t npages = atop(round_page(size));

	if (size && !bufcache_reserve(npages))
		return (NULL);

	bp = pool_get(&bufpool, poolwait | PR_ZERO);
	if (bp == NULL) {
		if (size)
			bufcache_unreserve(npages);
		return (NULL);
	}

	/*
	 * Cache waiters retain this interlock across repeated I/O on a claim.
	 */
	mtx_init(&bp->b_pgmtx, IPL_BIO);
	bp->b_freelist.tqe_next = NOLIST;
	bp->b_vnbufs.bl_entry.le_next = (void *)NOLIST;
	bp->b_dev = NODEV;
	bp->b_bcount = size;
	bp->b_cflags = BUF_CLAIMED;
	bp->b_flags = B_BUSY | B_BC;
	if (size) {
		buf_alloc_pages(bp, round_page(size));
		maplocked = !buf_map_mpsafe(bp);
	}

#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
	if (ownkernel && maplocked)
		KERNEL_LOCK();
	s = splbio();
	attached = buf_attach(bp, vp, blkno);
	if (attached && size && maplocked)
		buf_map(bp);
	splx(s);
	if (ownkernel && maplocked)
		KERNEL_UNLOCK();

	if (!attached) {
		if (size)
			buf_free_pages(bp);
		pool_put(&bufpool, bp);
		return (NULL);
	}
	if (size && !maplocked)
		buf_map(bp);
	return (bp);
}

/* DT may capture user stacks, so enabled probes need the kernel lock. */
static void
buf_cleaner_trace(unsigned long flags, int pushed)
{
#if NDT > 0
	extern struct dt_probe _DT_STATIC_P(vfs, cleaner);
	struct dt_probe *dtp = &_DT_STATIC_P(vfs, cleaner);
	int s;

	if (!READ_ONCE(dt_tracing) || !READ_ONCE(dtp->dtp_recording))
		return;
	KERNEL_LOCK();
	s = splbio();
	TRACEPOINT(vfs, cleaner, flags, pushed, lodirtypages, hidirtypages);
	splx(s);
	KERNEL_UNLOCK();
#endif
}

/* Scan once. Waiting for KVA or outstanding I/O may still sleep. */
static uint64_t
buf_cleaner_pass(void)
{
	struct buf *bp;
	uint64_t generation;
	int64_t left;
	unsigned long flags;
	int pushed = 0, s;

	KERNEL_ASSERT_UNLOCKED();

	mtx_enter(&bufcache_mtx);
	left = bcstats.delwribufs;
	generation = bd_generation;
	mtx_leave(&bufcache_mtx);

	while (bufcache_cleaner_next(&left, pushed, &bp, &flags)) {
		if (bp == NULL) {
			sched_pause(yield);
			continue;
		}
		buf_cleaner_trace(flags, pushed);
		bufcache_trace(BUF_CACHE_TAKE, flags, atop(bp->b_bufsize));
		if (ISSET(bp->b_flags, B_INVAL)) {
			/*
			 * The claimed invalid header needs no new KVA mapping.
			 */
			s = splbio();
			buf_acquire_nomap(bp);
			brelse(bp);
			splx(s);
			sched_pause(yield);
			continue;
		}

		KASSERT(ISSET(bp->b_flags, B_DELWRI));
		buf_acquire(bp);
		bawrite(bp);
		/*
		 * Either callback may have completed
		 * and freed the header inline.
		 */
		pushed++;
		sched_pause(yield);
	}
	return (generation);
}

/*
 * The buffer cleaner runs without an outer kernel lock. Operations that
 * require it take it locally.
 */
void
buf_daemon(void *arg)
{
	uint64_t generation = 0;
	int retry = 0;

	KERNEL_ASSERT_LOCKED();
	KERNEL_UNLOCK();
	for (;;) {
		bufcache_cleaner_wait(generation, retry);
		generation = buf_cleaner_pass();
		retry = bufcache_cleaner_finish(generation);
		sched_pause(yield);
	}
}

/*
 * The caller holding the busy buffer gets the result. A prepared waiter
 * collects it under b_pgmtx.
 */
static int
bio_result(struct buf *bp)
{

	KASSERT(ISSET(bp->b_flags, B_DONE));

	if (ISSET(bp->b_flags, B_EINTR)) {
		CLR(bp->b_flags, B_EINTR);
		return (EINTR);
	}
	if (ISSET(bp->b_flags, B_ERROR))
		return (bp->b_error ? bp->b_error : EIO);
	return (0);
}

int
biowait(struct buf *bp)
{
	struct bufq_kick kick;
	int error, s, ownkernel = 0;

	KASSERT(!ISSET(READ_ONCE(bp->b_flags), B_ASYNC));
	/* The buffer reference lasts through either completion path. */
	if (bio_promote_prepare(bp, &kick))
		bufq_kick_run(&kick);
	/*
	 * The waiter retains the prepared request and original buffer until it
	 * collects the result.
	 */
	if (ISSET(READ_ONCE(bp->b_flags), B_SYNCWAIT) && bp->b_ioorigin == bp)
		return (bio_sync_wait(bp));

#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
	if (ownkernel)
		KERNEL_LOCK();
	s = splbio();
	while (!ISSET(bp->b_flags, B_DONE))
		tsleep_nsec(bp, PRIBIO + 1, "biowait", INFSLP);
	error = bio_result(bp);
	splx(s);
	if (ownkernel)
		KERNEL_UNLOCK();
	return (error);
}

/*
 * Strategy can queue, copy or complete the header as soon as it is called.
 * B_SYNCWAIT and the original buffer pointer are set first and stay fixed
 * until the waiter collects the result. The caller must enter biowait before
 * allocating or waiting for unrelated I/O. Read-ahead cannot do that for its
 * first request. Holding a failed request while allocating more buffers could
 * block the cleaner needed by those allocations.
 *
 * The kernel-locked completion path updates flags and accounting before
 * notifying the waiter. An eligible sd request can instead supply the result
 * or leave the waiter to finish an error. b_pgmtx protects the transfer of the
 * header back to its claimant. After releasing it, the completing thread must
 * never dereference the header.
 */
int
bio_sync_prepare(struct buf *bp)
{
	if (cold || panicstr != NULL ||
	    (bp->b_flags & (B_BUSY | B_BC)) != (B_BUSY | B_BC) ||
	    ISSET(bp->b_flags, B_ASYNC | B_CALL | B_RAW | B_PHYS | B_PAGEIO |
	    B_DONE | B_SYNCWAIT | B_SYNCARMED | B_SUBMIT) ||
	    bp->b_ioorigin != NULL ||
	    !ISSET(READ_ONCE(bp->b_cflags), BUF_CLAIMED))
		return (0);

	/* A request rejected here need not hold a cache buffer claim. */
	mtx_enter(&bp->b_pgmtx);
	bp->b_pgstate = 0;
	bp->b_ioorigin = bp;
	bp->b_iocookie = NULL;
	bp->b_syncerror = NULL;
	SET(bp->b_flags, B_SYNCWAIT);
	mtx_leave(&bp->b_pgmtx);
	return (1);
}

static void
bio_sync_notify(struct buf *bp)
{
	MUTEX_ASSERT_LOCKED(&bp->b_pgmtx);
	KASSERT(!ISSET(bp->b_pgstate, BIO_PG_DONE));

	SET(bp->b_pgstate, BIO_PG_DONE);
	if (ISSET(bp->b_pgstate, BIO_SYNC_WAITING))
		wakeup(bp);
}

int
bio_sync_arm(struct buf *bp)
{
	if (cold || panicstr != NULL ||
	    !ISSET(bp->b_flags, B_SYNCWAIT) || bp->b_ioorigin != bp ||
	    (bp->b_flags & (B_BUSY | B_BC)) != (B_BUSY | B_BC) ||
	    ISSET(bp->b_flags, B_ASYNC | B_CALL | B_RAW | B_PHYS | B_PAGEIO |
	    B_DONE | B_SYNCARMED | B_SUBMIT) ||
	    !ISSET(READ_ONCE(bp->b_cflags), BUF_CLAIMED))
		return (0);

	SET(bp->b_flags, B_SYNCARMED);
	return (1);
}

int
bio_sync_mpsafe(struct buf *bp)
{
	/*
	 * A single flag read suffices. The mode, original header and B_READ
	 * stay fixed until device completion. MP completion does not change
	 * b_flags or the threads waiting for a lookup.
	 */
	return (ISSET(READ_ONCE(bp->b_flags), B_SYNCARMED) &&
	    bp->b_ioorigin == bp);
}

void
bio_sync_done(struct buf *bp, size_t resid)
{
	splassert(IPL_BIO);
	KASSERT(bio_sync_mpsafe(bp));
	KASSERT(!ISSET(READ_ONCE(bp->b_flags),
	    B_ASYNC | B_CALL | B_RAW | B_PHYS | B_PAGEIO));

	mtx_enter(&bp->b_pgmtx);
	KASSERT(!ISSET(bp->b_pgstate, BIO_PG_DONE));
	bp->b_error = 0;
	bp->b_resid = resid;

	/*
	 * Physical completion releases queue pressure
	 * before any collector wait.
	 */
	if (bp->b_bq != NULL)
		bufq_done(bp->b_bq, bp);
	SET(bp->b_pgstate, BIO_SYNC_SUCCESS);
	bio_sync_notify(bp);
	mtx_leave(&bp->b_pgmtx);
	/*
	 * The waiter can release bp before the successful SCSI transfer is
	 * freed.
	 */
}

void
bio_sync_error(struct buf *bp, void (*error)(void *), void *cookie)
{
	splassert(IPL_BIO);
	KASSERT(bio_sync_mpsafe(bp));
	KASSERT(!ISSET(READ_ONCE(bp->b_flags),
	    B_ASYNC | B_CALL | B_RAW | B_PHYS | B_PAGEIO));
	KASSERT(error != NULL);

	mtx_enter(&bp->b_pgmtx);
	KASSERT(!ISSET(bp->b_pgstate, BIO_PG_DONE));
	bp->b_syncerror = error;
	bp->b_iocookie = cookie;
	bio_sync_notify(bp);
	mtx_leave(&bp->b_pgmtx);
	/* Original transfer and sense data now belong to the waiter. */
}

static int
bio_sync_wait(struct buf *bp)
{
#ifdef BIO_PROVIDER_ENABLED
	struct bio_provider_request *req = NULL;
#endif
	void (*error)(void *);
	void *cookie;
	u_int state;
	int rv, s, ownkernel = 0;

#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif

	s = splbio();
	for (;;) {
		mtx_enter(&bp->b_pgmtx);
		while (!ISSET(bp->b_pgstate, BIO_PG_DONE)) {
			SET(bp->b_pgstate, BIO_SYNC_WAITING);
			msleep_nsec(bp, &bp->b_pgmtx, PRIBIO + 1,
			    "biosync", INFSLP);
			CLR(bp->b_pgstate, BIO_SYNC_WAITING);
		}

		state = bp->b_pgstate;
		error = bp->b_syncerror;
		cookie = bp->b_iocookie;
		bp->b_syncerror = NULL;
		bp->b_iocookie = NULL;
		if (error != NULL)
			CLR(bp->b_pgstate, BIO_PG_DONE);
#ifdef BIO_PROVIDER_ENABLED
		else if (bio_provider_mpsafe(bp)) {
			KASSERT(ISSET(state, BIO_SYNC_SUCCESS));
			req = bio_provider_detach(bp);
		}
#endif
		mtx_leave(&bp->b_pgmtx);
		if (error == NULL)
			break;

		if (ownkernel)
			KERNEL_LOCK();
		/*
		 * Interpret sense data, apply the retry limit, then finish
		 * the transfer.
		 */
		error(cookie);
		if (ownkernel)
			KERNEL_UNLOCK();
		/*
		 * A retry may have completed inline.
		 * Inspect private state again.
		 */
	}

	KASSERT(bp->b_ioorigin == bp);
	KASSERT(READ_ONCE(bp->b_cflags) & BUF_CLAIMED);
	KASSERT((bp->b_flags & (B_BUSY | B_BC)) == (B_BUSY | B_BC));
	KASSERT(!ISSET(bp->b_flags, B_ASYNC | B_CALL | B_RAW | B_PHYS |
	    B_PAGEIO | B_SUBMIT));
	KASSERT((state & (BIO_SYNC_SUCCESS | BIO_SYNC_SETTLED)) ==
	    BIO_SYNC_SUCCESS ||
	    (state & (BIO_SYNC_SUCCESS | BIO_SYNC_SETTLED)) == BIO_SYNC_SETTLED);

#ifdef BIO_PROVIDER_ENABLED
	if (req != NULL)
		bio_provider_result(bp, req);
#endif
	if (ISSET(state, BIO_SYNC_SUCCESS)) {
		KASSERT(!ISSET(bp->b_flags, B_DONE));
		/* Physical completion returned the credit before waking us. */
		KASSERT(bp->b_bq == NULL);
#ifdef BIO_PROVIDER_ENABLED
		if (req == NULL)
#endif
			CLR(bp->b_flags, B_ERROR);
	} else
		KASSERT(ISSET(bp->b_flags, B_DONE));

	/*
	 * The waiter now has the flags and result. Finish I/O accounting
	 * for successes and errors alike. Error callbacks above still use
	 * the kernel lock.
	 */
	CLR(bp->b_flags, B_SYNCWAIT | B_SYNCARMED);
	bp->b_ioorigin = NULL;
	if (ISSET(state, BIO_SYNC_SUCCESS))
		bio_settle(bp);

	/* Only the prepared waiter needs notification. */
	rv = bio_result(bp);
#ifdef BIO_PROVIDER_ENABLED
	if (req != NULL)
		bio_provider_release(req);
#endif
	splx(s);
	return (rv);
}

/*
 * Device completion records its result here while the cache buffer remains
 * busy. Keep the mount and backend references until buffer completion.
 */
#ifdef BIO_PROVIDER_ENABLED
/*
 * Locks used to protect struct members in struct bio_provider_request:
 *	I	immutable after preparation
 *	p	br_bp->b_pgmtx while the request is active
 */
struct bio_provider_request {
	struct buf *br_bp;		/* [I] */
	struct mount *br_mount;		/* [I] */
	const struct bio_provider_ops *br_ops;	/* [I] */
	void *br_cookie;		/* [I] */
	struct bufq *br_queue;		/* [p] set once by strategy */
	/* completion task on the provider queue */
	struct task br_task;
	size_t br_length;		/* [I] */
	size_t br_resid;		/* [p] final physical result */
	int br_error;			/* [p] */
	int br_done;			/* [p] */
	int br_async;			/* [I] asynchronous request */
	/* [I] completion requires the kernel lock */
	int br_legacy;
};

static struct pool bio_provider_pool;
static struct taskq *bio_provider_taskq;
static struct taskq *bio_provider_mp_taskq;
static struct task bio_provider_start_task;
static struct task bio_provider_mp_start_task;
#define BIO_PROVIDER_LEGACY_READY	0x01
#define BIO_PROVIDER_MP_READY		0x02
#define BIO_PROVIDER_ALL_READY		0x03
static u_int bio_provider_running;	/* atomic (both workers have run) */
/* kernel lock, set before taskq allocation */
static int bio_provider_starting;

/* The bucket mutex protects its list, which can contain several mounts. */
#define BIO_PROVIDER_BUCKETS	64
/*
 * Locks used to protect struct members in struct bio_provider_bucket:
 *	m	bb_mtx
 */
struct bio_provider_bucket {
	struct mutex bb_mtx;
	LIST_HEAD(, mount) bb_mounts;	/* [m] */
};
static struct bio_provider_bucket bio_provider_buckets[BIO_PROVIDER_BUCKETS];

static void bio_provider_task(void *);
static void bio_provider_mp_task(void *);

static void
bio_provider_start(void *arg)
{
	u_int ready = (uintptr_t)arg;

	if (ready == BIO_PROVIDER_LEGACY_READY)
		KERNEL_ASSERT_LOCKED();
	else {
		KASSERT(ready == BIO_PROVIDER_MP_READY);
		KERNEL_ASSERT_UNLOCKED();
	}
	membar_producer();
	atomic_setbits_int(&bio_provider_running, ready);
}

static void
bio_provider_init(void)
{
	u_int i;

	pool_init(&bio_provider_pool, sizeof(struct bio_provider_request), 0,
	    IPL_BIO, 0, "bioreq", NULL);
	for (i = 0; i < BIO_PROVIDER_BUCKETS; i++) {
		mtx_init(&bio_provider_buckets[i].bb_mtx, IPL_NONE);
		LIST_INIT(&bio_provider_buckets[i].bb_mounts);
	}
}

/* A dormant configuration needs no threads. First registration starts both. */
static void
bio_provider_worker(void)
{
	struct taskq *legacy, *mp;

	KERNEL_ASSERT_LOCKED();

	if (bio_provider_starting)
		return;

	/*
	 * taskq_create can sleep and drop the kernel lock. The flag prevents a
	 * second thread from binding concurrently.
	 */
	bio_provider_starting = 1;
	legacy = taskq_create("bioreq", 1, IPL_BIO, 0);
	if (legacy == NULL) {
		bio_provider_starting = 0;
		return;
	}

	mp = taskq_create("bioreqmp", 1, IPL_BIO, TASKQ_MPSAFE);
	if (mp == NULL) {
		taskq_destroy(legacy);
		bio_provider_starting = 0;
		return;
	}

	bio_provider_taskq = legacy;
	bio_provider_mp_taskq = mp;

	/* Both worker threads must be ready before accepting requests. */
	task_set(&bio_provider_start_task, bio_provider_start,
	    (void *)(uintptr_t)BIO_PROVIDER_LEGACY_READY);
	task_set(&bio_provider_mp_start_task, bio_provider_start,
	    (void *)(uintptr_t)BIO_PROVIDER_MP_READY);
	(void)task_add(bio_provider_taskq, &bio_provider_start_task);
	(void)task_add(bio_provider_mp_taskq, &bio_provider_mp_start_task);
}

static struct bio_provider_bucket *
bio_provider_bucket(struct vnode *vp)
{
	uintptr_t key = (uintptr_t)vp;

	return (&bio_provider_buckets[((key >> 6) ^ (key >> 14)) &
	    (BIO_PROVIDER_BUCKETS - 1)]);
}

/* Only the caller may change the busy buffer's flags before submission. */
static int
bio_provider_eligible(struct buf *bp)
{
	unsigned long flags = bp->b_flags;

	if (bp->b_vp == NULL || bp->b_blkno < 0 || bp->b_data == NULL ||
	    bp->b_bcount <= 0 || bp->b_bcount != bp->b_bufsize ||
	    bp->b_bcount > MAXPHYS || bp->b_bcount % DEV_BSIZE != 0 ||
	    (flags & (B_BUSY | B_BC)) != (B_BUSY | B_BC) ||
	    ISSET(flags, B_CALL | B_RAW | B_PHYS | B_PAGEIO |
	    B_DONE | B_DELWRI | B_ERROR | B_EINTR | B_PGREADY | B_SYNCARMED) ||
	    bp->b_ioreq != NULL ||
	    !ISSET(READ_ONCE(bp->b_cflags), BUF_CLAIMED))
		return (0);

	if (bp->b_vp->v_type == VREG) {
		if (bp->b_lblkno >= 0)
			return (0);
	} else if (bp->b_vp->v_type != VBLK || bp->b_lblkno < 0 ||
	    bp->b_blkno != bp->b_lblkno)
		return (0);

	if (ISSET(flags, B_ASYNC)) {
		if (ISSET(flags, B_SYNCWAIT) ||
		    (bp->b_ioorigin != NULL && bp->b_ioorigin != bp) ||
		    (ISSET(flags, B_SUBMIT) &&
		    (bp->b_ioorigin != bp || bp->b_iocookie == NULL)))
			return (0);
	} else if (!ISSET(flags, B_SYNCWAIT) || bp->b_ioorigin != bp ||
	    ISSET(flags, B_SUBMIT))
		return (0);
	return (1);
}

/*
 * A regular vnode stays referenced. vclean(DOCLOSE) waits for the busy buffer
 * before insmntque can change its mount. For special-device aliases, the
 * thread takes a mount reference while the bucket mutex still protects the
 * lookup. Take the bucket mutex before the mount policy lock. Drop both before
 * allocation or sleep.
 */
static struct mount *
bio_provider_mount_enter(struct buf *bp, u_int *flags)
{
	struct bio_provider_bucket *bucket;
	struct mount *mp;
	struct vnode *vp = bp->b_vp;

	if (vp->v_type == VREG) {
		mp = vp->v_mount;
		if (mp == NULL || !vfs_mount_read_enter(mp, flags))
			return (NULL);
		return (mp);
	}
	bucket = bio_provider_bucket(vp);
	mtx_enter(&bucket->bb_mtx);
	LIST_FOREACH(mp, &bucket->bb_mounts, mnt_io_entry) {
		if (mp->mnt_io_devvp == vp) {
			if (!vfs_mount_read_enter(mp, flags))
				mp = NULL;
			break;
		}
	}
	mtx_leave(&bucket->bb_mtx);
	return (mp);
}

/*
 * The mount keeps the vnode, operations vector and cookie valid until
 * unbind.
 */
static void bio_provider_context_drop(struct bio_provider *);

static int
bio_provider_register(struct mount *mp, struct vnode *devvp, dev_t dev,
    const struct bio_provider_ops *ops, void *cookie)
{
	struct bio_provider_bucket *bucket;
	struct mount *other;

	KERNEL_ASSERT_LOCKED();
	if (mp->mnt_io_devvp != NULL || mp->mnt_io_ops != NULL)
		return (EBUSY);
	if (devvp == NULL || devvp->v_type != VBLK || ops == NULL ||
	    cookie == NULL || ops->bpo_enter == NULL || ops->bpo_leave == NULL ||
	    ops->bpo_submit == NULL)
		return (EINVAL);
	vfs_assert_mount_blocked(mp);
	bucket = bio_provider_bucket(devvp);
	mtx_enter(&bucket->bb_mtx);
	LIST_FOREACH(other, &bucket->bb_mounts, mnt_io_entry) {
		if (other->mnt_io_devvp == devvp) {
			mtx_leave(&bucket->bb_mtx);
			return (EBUSY);
		}
	}
	mp->mnt_io_ops = ops;
	mp->mnt_io_cookie = cookie;
	mp->mnt_io_dev = dev;
	mp->mnt_io_devvp = devvp;
	LIST_INSERT_HEAD(&bucket->bb_mounts, mp, mnt_io_entry);
	mtx_leave(&bucket->bb_mtx);
	return (0);
}

/*
 * Policy closure/drain precedes withdrawal, backend destruction and mount free.
 */
void
bio_provider_unbind(struct mount *mp)
{
	struct bio_provider *provider = mp->mnt_io_provider;
	struct bio_provider_bucket *bucket;

	KERNEL_ASSERT_LOCKED();
	if (mp->mnt_io_devvp == NULL) {
		KASSERT(mp->mnt_io_ops == NULL);
		return;
	}
	bucket = bio_provider_bucket(mp->mnt_io_devvp);
	mtx_enter(&bucket->bb_mtx);
	vfs_assert_mount_blocked(mp);
	LIST_REMOVE(mp, mnt_io_entry);
	mp->mnt_io_devvp = NULL;
	mp->mnt_io_ops = NULL;
	mp->mnt_io_cookie = NULL;
	mp->mnt_io_dev = NODEV;
	mtx_leave(&bucket->bb_mtx);
	mp->mnt_io_provider = NULL;
	bio_provider_context_drop(provider);
}

/*
 * The request remains private until the backend accepts it. Failure restores
 * the device and flags and takes no backend reference. After successful entry
 * the remaining steps cannot fail. The caller accounts for this I/O.
 */
/*
 * The mount policy reference is taken before changing the cached write. The
 * busy buffer keeps its vnode association, and a block-device lookup uses its
 * registry bucket. Unsupported buffers use the kernel-locked mount lookup and
 * strategy path.
 */
static struct mount *
bio_write_mount(struct buf *bp, u_int *flags)
{
	if (cold || panicstr != NULL ||
	    READ_ONCE(bio_provider_running) != BIO_PROVIDER_ALL_READY ||
	    bp->b_vp == NULL ||
	    (bp->b_flags & (B_BUSY | B_BC)) != (B_BUSY | B_BC) ||
	    ISSET(bp->b_flags, B_CALL | B_RAW | B_PHYS | B_PAGEIO |
	    B_SYNCWAIT | B_SYNCARMED | B_SUBMIT) ||
	    !ISSET(READ_ONCE(bp->b_cflags), BUF_CLAIMED) ||
	    (bp->b_vp->v_type != VREG && bp->b_vp->v_type != VBLK))
		return (NULL);

	membar_consumer();
	return (bio_provider_mount_enter(bp, flags));
}

/*
 * On success the request keeps the mount reference. On failure the caller
 * must release it.
 */
static int
bio_provider_prepare_mount(struct buf *bp, struct mount *mp, u_int flags)
{
	struct bio_provider_request *req;
	const struct bio_provider_ops *ops;
	void *cookie;
	dev_t olddev;
	int armed = 0;

	if (!bio_provider_eligible(bp) || cold || panicstr != NULL ||
	    READ_ONCE(bio_provider_running) != BIO_PROVIDER_ALL_READY)
		goto refused;

	membar_consumer();
	ops = mp->mnt_io_ops;
	cookie = mp->mnt_io_cookie;
	if (ops == NULL ||
	    (!ISSET(bp->b_flags, B_READ) && ISSET(flags, MNT_RDONLY)))
		goto refused;
	if (bp->b_vp->v_type == VBLK &&
	    (mp->mnt_io_devvp != bp->b_vp || mp->mnt_io_dev != bp->b_dev))
		goto refused;

	req = pool_get(&bio_provider_pool, PR_NOWAIT | PR_ZERO);
	if (req == NULL)
		goto refused;
	if (!ISSET(bp->b_flags, B_ASYNC)) {
		if (!bio_sync_arm(bp))
			goto request;
		armed = 1;
	}

	olddev = bp->b_dev;
	bp->b_dev = mp->mnt_io_dev;
	if (ops->bpo_enter(cookie, bp) != 0) {
		bp->b_dev = olddev;
		if (armed)
			CLR(bp->b_flags, B_SYNCARMED);
		goto request;
	}

	req->br_bp = bp;
	req->br_mount = mp;
	req->br_ops = ops;
	req->br_cookie = cookie;
	req->br_length = bp->b_bcount;
	req->br_async = ISSET(bp->b_flags, B_ASYNC) != 0;
	/*
	 * B_SUBMIT can be cleared later under the kernel lock. This is the
	 * last point at which it classifies the request.
	 */
	req->br_legacy = ISSET(bp->b_flags, B_SUBMIT) != 0;

	mtx_enter(&bp->b_pgmtx);
	if (req->br_async)
		bp->b_pgstate = 0;
	bp->b_ioorigin = bp;
	membar_producer();
	bp->b_ioreq = req;
	mtx_leave(&bp->b_pgmtx);
	return (1);

request:
	pool_put(&bio_provider_pool, req);
refused:
	return (0);
}

int
bio_provider_prepare(struct buf *bp)
{
	struct mount *mp;
	u_int flags;

	if (bp == NULL || !bio_provider_eligible(bp))
		return (0);
	if (cold || panicstr != NULL ||
	    READ_ONCE(bio_provider_running) != BIO_PROVIDER_ALL_READY)
		goto refused;
	membar_consumer();
	mp = bio_provider_mount_enter(bp, &flags);
	if (mp == NULL)
		goto refused;
	if (bio_provider_prepare_mount(bp, mp, flags))
		return (1);
	vfs_mount_read_leave(mp);
	return (0);
refused:
	return (0);
}

/*
 * A copied buffer can contain this private pointer. Only the original buffer
 * may follow it.
 */
int
bio_provider_mpsafe(struct buf *bp)
{
	return (bio_child_mpsafe(bp) ||
	    (READ_ONCE(bp->b_ioorigin) == bp &&
	    READ_ONCE(bp->b_ioreq) != NULL));
}

void *
bio_provider_cookie(struct buf *bp)
{
	if (bio_child_mpsafe(bp))
		return (bp->b_iochild->bc_cookie);
	if (!bio_provider_mpsafe(bp))
		return (NULL);
	return (bp->b_ioreq->br_cookie);
}

/*
 * Strategy can complete inline and free the request and asynchronous
 * buffer.
 */
void
bio_provider_submit(struct buf *bp)
{
	if (bio_child_mpsafe(bp)) {
		bio_child_submit(bp->b_iochild);
		return;
	}
	if (bio_provider_mpsafe(bp)) {
		const struct bio_provider_ops *ops = bp->b_ioreq->br_ops;

		ops->bpo_submit(bp);
		return;
	}
#ifdef UPC
	KASSERT(bp->b_pgprovider != NULL && bio_pageio_mpsafe(bp));
	bp->b_pgprovider->bp_ops->bpo_submit(bp);
#else
	panic("bio_provider_submit: no provider");
#endif
}

/* Queue the completion task once under b_pgmtx. */
static void
bio_provider_dispatch(struct bio_provider_request *req)
{
	struct taskq *tq;
	void (*done)(void *);
	int queued;

	MUTEX_ASSERT_LOCKED(&req->br_bp->b_pgmtx);
	KASSERT(req->br_async && req->br_done);
	KASSERT(!ISSET(req->br_bp->b_pgstate, BIO_PG_SUBMIT));
	if (req->br_legacy) {
		tq = bio_provider_taskq;
		done = bio_provider_task;
	} else {
		tq = bio_provider_mp_taskq;
		done = bio_provider_mp_task;
	}
	task_set(&req->br_task, done, req);
	queued = task_add(tq, &req->br_task);
	KASSERT(queued);
	(void)queued;
}

/*
 * An asynchronous writer waits on the queue selected by strategy. Keep the
 * buffer, mount and backend referenced until bufq_wait returns. Device
 * completion returns the queue credit before scheduling the task.
 */
static void
bio_provider_write(struct buf *bp)
{
	struct bio_provider_request *req = bp->b_ioreq;
	struct bufq *bq;

	KASSERT(bio_provider_mpsafe(bp) && req->br_async);
	KASSERT(!ISSET(bp->b_flags, B_SUBMIT));
	/* The request is still private to the submitter. */
	bp->b_pgstate = BIO_PG_SUBMIT;
	bio_provider_submit(bp);
	mtx_enter(&bp->b_pgmtx);
	bq = req->br_queue;
	mtx_leave(&bp->b_pgmtx);
	if (bq != NULL)
		bufq_wait(bq);
	mtx_enter(&bp->b_pgmtx);
	KASSERT(ISSET(bp->b_pgstate, BIO_PG_SUBMIT));
	CLR(bp->b_pgstate, BIO_PG_SUBMIT);
	if (ISSET(bp->b_pgstate, BIO_PG_DONE))
		bio_provider_dispatch(req);
	mtx_leave(&bp->b_pgmtx);
	/* Completion may now free bp and req. */
}

/* The selected queue is recorded before the device can see the request. */
void
bio_provider_queue(struct buf *bp, struct bufq *bq)
{
	struct bio_provider_request *req;

	if (bio_child_mpsafe(bp)) {
		mtx_enter(&bp->b_pgmtx);
		KASSERT(bp->b_iochild->bc_queue == NULL && bp->b_bq == NULL);
		bp->b_iochild->bc_queue = bq;
		mtx_leave(&bp->b_pgmtx);
		return;
	}

#ifdef UPC
	if (bio_pageio_mpsafe(bp) && bp->b_pgprovider != NULL) {
		mtx_enter(&bp->b_pgmtx);
		KASSERT(bp->b_pgqueue == NULL && bp->b_bq == NULL);
		bp->b_pgqueue = bq;
		mtx_leave(&bp->b_pgmtx);
		return;
	}
#endif
	if (!bio_provider_mpsafe(bp))
		return;
	mtx_enter(&bp->b_pgmtx);
	req = bp->b_ioreq;
	KASSERT(req->br_bp == bp && req->br_queue == NULL && !req->br_done);
	KASSERT(bp->b_bq == NULL);
	req->br_queue = bq;
	mtx_leave(&bp->b_pgmtx);
}

/* The device result is recorded separately from the cached buffer flags. */
void
bio_provider_done(struct buf *bp, int error, size_t resid)
{
	struct bio_provider_request *req;
	int shortio;

	splassert(IPL_BIO);

	if (bio_child_mpsafe(bp)) {
		bio_child_done(bp, error, resid);
		return;
	}

	KASSERT(bio_provider_mpsafe(bp));
	mtx_enter(&bp->b_pgmtx);
	req = bp->b_ioreq;
	KASSERT(req->br_bp == bp && !req->br_done);
	shortio = error == 0 && (resid != 0 ||
	    bp->b_bcount != req->br_length || bp->b_bufsize != req->br_length);
	if (shortio)
		error = EIO;
	req->br_error = error;
	req->br_resid = resid;
	req->br_done = 1;

	/* A rejected queue was selected but never acquired a queue credit. */
	if (bp->b_bq != NULL) {
		KASSERT(bp->b_bq == req->br_queue);
		bufq_done(bp->b_bq, bp);
	}

	if (req->br_async) {
		SET(bp->b_pgstate, BIO_PG_DONE);
		if (!ISSET(bp->b_pgstate, BIO_PG_SUBMIT))
			bio_provider_dispatch(req);
	} else {
		SET(bp->b_pgstate, BIO_SYNC_SUCCESS);
		bio_sync_notify(bp);
	}
	mtx_leave(&bp->b_pgmtx);
	/*
	 * The waiter or completion task may now free both the buffer and
	 * request.
	 */
}

/* b_pgmtx protects b_ioreq until the request is detached. */
static struct bio_provider_request *
bio_provider_detach(struct buf *bp)
{
	struct bio_provider_request *req;

	KASSERT(bio_provider_mpsafe(bp));
	KASSERT(READ_ONCE(bp->b_cflags) & BUF_CLAIMED);
	MUTEX_ASSERT_LOCKED(&bp->b_pgmtx);

	req = bp->b_ioreq;
	KASSERT(req->br_bp == bp && req->br_done);
	KASSERT(ISSET(bp->b_pgstate, BIO_PG_DONE));
	KASSERT(!ISSET(bp->b_pgstate, BIO_PG_SUBMIT));
	KASSERT(!ISSET(bp->b_flags, B_DONE));

	bp->b_ioreq = NULL;
	return (req);
}

static void
bio_provider_result(struct buf *bp, struct bio_provider_request *req)
{
	/* The waiter can now reuse the buffer and result. */
	MUTEX_ASSERT_UNLOCKED(&bp->b_pgmtx);
	KASSERT(req->br_bp == bp && req->br_done);

	bp->b_error = req->br_error;
	bp->b_resid = req->br_resid;
	CLR(bp->b_flags, B_ERROR | B_EINTR);
	if (req->br_error != 0)
		SET(bp->b_flags, B_ERROR);
}

/* biodone may already have freed the buffer. */
static void
bio_provider_release(struct bio_provider_request *req)
{
	/*
	 * Releasing the mount and backend references needs no further access
	 * to bp.
	 */
	req->br_ops->bpo_leave(req->br_cookie);
	vfs_mount_read_leave(req->br_mount);
	pool_put(&bio_provider_pool, req);
}

static void
bio_provider_task(void *arg)
{
	struct bio_provider_request *req = arg;
	struct buf *bp = req->br_bp;
	int s;

	KERNEL_ASSERT_LOCKED();
	s = splbio();
	KASSERT(req->br_async);
	KASSERT(bp->b_ioreq == req);
	mtx_enter(&bp->b_pgmtx);
	req = bio_provider_detach(bp);
	mtx_leave(&bp->b_pgmtx);
	bio_provider_result(bp, req);
	/*
	 * The bwrite stack record remains valid until bio_async_done signals
	 * completion.
	 */
	if (!ISSET(bp->b_flags, B_SUBMIT))
		bp->b_ioorigin = NULL;
	biodone(bp);
	/* The async cache release may have destroyed bp. */
	bio_provider_release(req);
	splx(s);
}

/*
 * Only supported callbacks reach this path. Collect the result under
 * b_pgmtx before updating counts, recording errors and releasing the
 * buffer. Stack completion, active tracing and machine-dependent operations
 * that require it still take the kernel lock.
 */
static void
bio_provider_mp_task(void *arg)
{
	struct bio_provider_request *req = arg;
	struct buf *bp = req->br_bp;
	int s;

	KERNEL_ASSERT_UNLOCKED();
	KASSERT(req->br_async && !req->br_legacy);
	s = splbio();
	mtx_enter(&bp->b_pgmtx);
	req = bio_provider_detach(bp);
	mtx_leave(&bp->b_pgmtx);
	bio_provider_result(bp, req);
	KASSERT((bp->b_flags & (B_BUSY | B_BC | B_ASYNC)) ==
	    (B_BUSY | B_BC | B_ASYNC));
	KASSERT(!ISSET(bp->b_flags, B_CALL | B_SUBMIT | B_SYNCWAIT |
	    B_SYNCARMED));
	bp->b_ioorigin = NULL;
	bio_settle(bp);
	splx(s);
	brelse(bp);
	/*
	 * Releasing the busy buffer may free bp. The request still holds
	 * the mount and backend references.
	 */
	bio_provider_release(req);
}
#else
/* With the provider disabled, output uses VOP_STRATEGY. */
static void
bio_provider_write(struct buf *bp)
{
	panic("bio_provider_write: disabled");
}

int
bio_provider_prepare(struct buf *bp)
{
	return (0);
}

int
bio_provider_mpsafe(struct buf *bp)
{
	return (bio_child_mpsafe(bp));
}

void *
bio_provider_cookie(struct buf *bp)
{
	return (bio_child_mpsafe(bp) ? bp->b_iochild->bc_cookie : NULL);
}

void
bio_provider_queue(struct buf *bp, struct bufq *bq)
{
	if (bio_child_mpsafe(bp)) {
		mtx_enter(&bp->b_pgmtx);
		KASSERT(bp->b_iochild->bc_queue == NULL && bp->b_bq == NULL);
		bp->b_iochild->bc_queue = bq;
		mtx_leave(&bp->b_pgmtx);
	}
}

void
bio_provider_submit(struct buf *bp)
{
	if (bio_child_mpsafe(bp)) {
		bio_child_submit(bp->b_iochild);
		return;
	}
	panic("bio_provider_submit: disabled");
}

void
bio_provider_done(struct buf *bp, int error, size_t resid)
{
	if (bio_child_mpsafe(bp)) {
		bio_child_done(bp, error, resid);
		return;
	}
	panic("bio_provider_done: disabled");
}

void
bio_provider_unbind(struct mount *mp)
{
}
#endif

/*
 * The claim, bufcache_mtx or the PAGEIO batch keeps the original buffer alive.
 * Its b_pgmtx was initialized before cache insertion. Completion may already
 * have detached the request, so b_ioreq is checked again under b_pgmtx. The
 * backend reference keeps the queue valid even after b_bq is cleared. If the
 * request is still being prepared, enqueue will see the pending flag. Neither
 * b_flags nor an existing queue permit changes here. The backend kick uses a
 * separate reference with all locks released.
 */
int
bio_promote_prepare(struct buf *bp, struct bufq_kick *kick)
{
#if defined(BIO_PROVIDER_ENABLED) || defined(UPC)
	struct bufq *bq = NULL;
	int cached = 0, pageio = 0, run = 0;

	/* Pair with the store/load barrier after enqueue. */
	atomic_setbits_int(&bp->b_io_urgent, 1);
	membar_sync();

#ifdef BIO_PROVIDER_ENABLED
	if (ISSET(READ_ONCE(bp->b_flags), B_BC) &&
	    READ_ONCE(bp->b_ioreq) != NULL) {
		membar_consumer();
		cached = READ_ONCE(bp->b_ioorigin) == bp;
	}
#endif
#ifdef UPC
	pageio = ISSET(READ_ONCE(bp->b_flags), B_PAGEIO) &&
	    bp->b_pgprovider != NULL;
#endif
	if (!cached && !pageio)
		return (0);

	mtx_enter(&bp->b_pgmtx);
#ifdef BIO_PROVIDER_ENABLED
	if (cached && bp->b_ioreq != NULL && bp->b_ioorigin == bp)
		bq = bp->b_ioreq->br_queue;
#endif
#ifdef UPC
	if (pageio)
		bq = bp->b_pgqueue;
#endif
	if (bufq_promote(bq, bp) == BUFQ_PROMOTE_QUEUED)
		run = bufq_kick_prepare(bq, kick);
	mtx_leave(&bp->b_pgmtx);
	return (run);
#else
	return (0);
#endif
}

#ifdef UPC
/*
 * A pinned group uses the device vnode for output accounting. File I/O
 * uses the file vnode and requires a stable extent before dirtying pages.
 * The data pointer maps the object range or a private copy for EOF padding
 * or device alignment. The caller keeps the pages, mapping
 * and vnodes valid and excludes relocation or freeing of the extent. A vnode
 * pointer by itself cannot do that. On failure the request header is
 * untouched. A live or previously used header cannot be reused here.
 */
static int
bio_pageio_prepare_common(struct buf *bp, struct vnode *owner,
    struct vnode *devvp, dev_t dev, struct uvm_object *uobj, voff_t off,
    daddr_t blkno, void *data, size_t nbytes, struct vm_page *const *pages,
    int npages, size_t pageoff)
{
	int i;

	if (bp == NULL)
		return (EINVAL);
	if (bp->b_flags != 0)
		return (EBUSY);
	if (owner == NULL || devvp == NULL || uobj == NULL ||
	    (owner != devvp && owner->v_type != VREG) ||
	    off < 0 || blkno < 0 || (data == NULL && pages == NULL) ||
	    (data != NULL && pages != NULL) || nbytes == 0 ||
	    nbytes > MIN(MAXBSIZE, MAXPHYS) || nbytes % DEV_BSIZE != 0 ||
	    off % DEV_BSIZE != 0 || off > LLONG_MAX - nbytes ||
	    blkno > LLONG_MAX - btodb(nbytes))
		return (EINVAL);
	if (owner == devvp && (!UVM_OBJ_IS_PC_BACKING(uobj) ||
	    data == NULL || off > MAXBSIZE - nbytes))
		return (EINVAL);

	if (pages != NULL) {
		if (npages < 1 || npages > MAXPHYS / PAGE_SIZE + 1 ||
		    pageoff >= PAGE_SIZE || off % PAGE_SIZE != pageoff ||
		    howmany(pageoff + nbytes, PAGE_SIZE) != npages)
			return EINVAL;
		for (i = 0; i < npages; i++) {
			/*
			 * A private padding image must use
			 * the linear-image API.
			 */
			if (pages[i] == NULL || (pages[i]->pg_flags & PG_BUSY) == 0 ||
			    pages[i]->uobject != uobj || pages[i]->offset !=
			    off - pageoff + (voff_t)i * PAGE_SIZE)
				return EINVAL;
		}
	}

	memset(bp, 0, sizeof(*bp));
	mtx_init(&bp->b_pgmtx, IPL_BIO);
	bp->b_flags = B_PAGEIO | B_PGREADY;
	bp->b_vp = owner;
	bp->b_devvp = devvp;
	bp->b_dev = dev;

	/* Linear b_data is kernel VA. A page vector has no fictitious KVA. */
	bp->b_proc = NULL;
	bp->b_pobj = uobj;
	bp->b_poffs = off;
	bp->b_data = data;
#ifdef UPC
	bp->b_pgpages = pages;
	bp->b_pgnpages = npages;
	bp->b_pgoffset = pageoff;
#endif
	bp->b_bufsize = bp->b_bcount = nbytes;
	bp->b_lblkno = bp->b_blkno = blkno;
	bp->b_freelist.tqe_next = NOLIST;
	bp->b_vnbufs.bl_entry.le_next = (void *)NOLIST;
	return (0);
}

int
bio_pageio_prepare(struct buf *bp, struct vnode *owner, struct vnode *devvp,
    struct uvm_object *uobj, voff_t off, daddr_t blkno, void *data,
    size_t nbytes)
{
	KERNEL_ASSERT_LOCKED();

	if (devvp == NULL || devvp->v_type != VBLK || devvp->v_op == NULL ||
	    devvp->v_op->vop_strategy == NULL)
		return EINVAL;

	return bio_pageio_prepare_common(bp, owner, devvp, devvp->v_rdev,
	    uobj, off, blkno, data, nbytes, NULL, 0, 0);
}
#endif

/*
 * Observe device queues without invoking filesystem operations. A driver
 * callback includes software queues that the disk busy counter cannot see.
 */
int
bio_device_iopending(struct vnode *vp)
{
	const struct bio_device_ops *dops;
	struct bdevsw *bsw;

	KERNEL_ASSERT_LOCKED();

	if (vp == NULL || vp->v_type != VBLK || vp->v_specinfo == NULL ||
	    vp->v_op == NULL || vp->v_op->vop_strategy != spec_strategy ||
	    (u_int)major(vp->v_rdev) >= nblkdev)
		return 0;
	bsw = bdevsw_lookup(vp->v_rdev);
	if (bsw == NULL || bsw->d_type != D_DISK)
		return 0;
	dops = bsw->d_bio;
	if (dops != NULL && dops->bdo_iopending != NULL)
		return dops->bdo_iopending(vp);
	return disk_iopending(vp->v_rdev);
}

/*
 * The kernel lock and vnode reference keep the selected device and its switch
 * entry valid.
 */
#ifdef BIO_PROVIDER_ENABLED
static const struct bio_device_ops *
bio_device_ops(struct vnode *vp)
{
	struct bdevsw *bsw;

	KERNEL_ASSERT_LOCKED();

	if (vp == NULL || vp->v_type != VBLK || vp->v_specinfo == NULL ||
	    vp->v_op == NULL || vp->v_op->vop_strategy != spec_strategy ||
	    (u_int)major(vp->v_rdev) >= nblkdev)
		return (NULL);

	bsw = bdevsw_lookup(vp->v_rdev);
	return (bsw == NULL ? NULL : bsw->d_bio);
}

static void
bio_provider_context_drop(struct bio_provider *provider)
{
	KERNEL_ASSERT_LOCKED();
	if (provider != NULL)
		provider->bp_ops->bpo_release(provider->bp_cookie);
}

int
bio_provider_ready(struct bio_provider *provider)
{
	return (provider != NULL &&
	    provider->bp_ops->bpo_ready(provider->bp_cookie));
}

int
bio_provider_matches(struct bio_provider *provider, struct vnode *vp)
{
	/*
	 * PAGEIO requires a matching device vnode and support for the page-I/O
	 * protocol.
	 */
	return (provider != NULL && provider->bp_devvp == vp &&
	    bio_provider_pageio(provider));
}

int
bio_provider_pageio(struct bio_provider *provider)
{
	return (provider != NULL &&
	    (provider->bp_caps & BIO_CAP_NOVFS) != 0 &&
	    (provider->bp_caps & BIO_CAP_PAGEIO) != 0 &&
	    bio_provider_ready(provider));
}

int
bio_provider_sync(struct bio_provider *provider)
{
	KERNEL_ASSERT_LOCKED();
	if (provider == NULL || provider->bp_ops->bpo_sync == NULL)
		return (EOPNOTSUPP);
	return (provider->bp_ops->bpo_sync(provider->bp_cookie));
}

/*
 * A driver without a getter has no provider to look up. A vnode reference
 * spans discovery and worker startup, which can sleep. Registration rechecks
 * the vnode. Drop the bucket lock before releasing the reference.
 */
int
bio_provider_bind(struct mount *mp, struct vnode *devvp)
{
	const struct bio_device_ops *dops;
	const struct bio_provider_ops *ops;
	struct bio_provider *provider;
	struct specinfo *spec;
	dev_t dev;
	u_int id;
	int error;

	KERNEL_ASSERT_LOCKED();

	if (mp->mnt_io_provider != NULL)
		return (EBUSY);
	dops = bio_device_ops(devvp);
	if (dops == NULL || dops->bdo_get == NULL)
		return (EOPNOTSUPP);

	dev = devvp->v_rdev;
	id = devvp->v_id;
	spec = devvp->v_specinfo;
	provider = dops->bdo_get(devvp);
	if (provider == NULL)
		return (EOPNOTSUPP);

	/*
	 * A registered driver must return a reference the caller can
	 * release.
	 */
	ops = provider->bp_ops;
	KASSERT(ops != NULL && ops->bpo_release != NULL);
	error = EINVAL;
	if (ops->bpo_enter == NULL || ops->bpo_leave == NULL ||
	    ops->bpo_submit == NULL || ops->bpo_ready == NULL ||
	    (ISSET(provider->bp_caps, BIO_CAP_PAGEIO) &&
	    ops->bpo_sync == NULL) ||
	    provider->bp_cookie == NULL || provider->bp_devvp != devvp ||
	    provider->bp_dev != dev || provider->bp_id != id)
		goto out;

	/*
	 * After a sleep, v_type and specinfo must still match before accessing
	 * v_rdev through the union.
	 */
	error = ENXIO;
	if (devvp->v_type != VBLK || devvp->v_id != id ||
	    devvp->v_specinfo != spec || devvp->v_rdev != dev ||
	    bio_device_ops(devvp) != dops || !bio_provider_ready(provider))
		goto out;

	bio_provider_worker();
	if (devvp->v_type != VBLK || devvp->v_id != id ||
	    devvp->v_specinfo != spec || devvp->v_rdev != dev ||
	    bio_device_ops(devvp) != dops || !bio_provider_ready(provider))
		goto out;

	error = EBUSY;
	if (mp->mnt_io_provider != NULL)
		goto out;
	error = bio_provider_register(mp, devvp, dev, ops,
	    provider->bp_cookie);
	if (error != 0)
		goto out;
	mp->mnt_io_provider = provider;
	return (0);

out:
	bio_provider_context_drop(provider);
	return (error);
}
#else
int
bio_provider_bind(struct mount *mp, struct vnode *devvp)
{
	return (EOPNOTSUPP);
}

int
bio_provider_ready(struct bio_provider *provider)
{
	return (0);
}

int
bio_provider_matches(struct bio_provider *provider, struct vnode *vp)
{
	return (0);
}

int
bio_provider_pageio(struct bio_provider *provider)
{
	return (0);
}

int
bio_provider_sync(struct bio_provider *provider)
{
	return (EOPNOTSUPP);
}
#endif

#ifdef UPC
/*
 * The PAGEIO protocol check holds the kernel lock and a device vnode
 * reference. Separately, the driver checks whether it can submit this request
 * without the kernel lock.
 */
int
bio_pageio_callback(struct vnode *vp)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);

	return (ops != NULL && ISSET(ops->bdo_flags, BIO_DEVICE_PAGEIO));
}

/* A live dependency classification is repeated before every dirty wait. */
int
bio_throttle_eligible(struct vnode *vp)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);

	return (ops != NULL && ops->bdo_throttle != NULL &&
	    ops->bdo_throttle(vp));
}

/*
 * Unit numbers in the snapshot identify devices within one exporter.
 * Multiple device-switch entries may name the same exporter. Refuse a
 * second exporter because its unit numbers can overlap. The switch hooks
 * are immutable. The callback takes the driver locks needed to keep the
 * devices attached and fills in the snapshot, including the sample times.
 */

int
bio_pageio_prepare_provider(struct buf *bp, struct vnode *owner,
    struct bio_provider *provider, struct uvm_object *uobj,
    voff_t off, daddr_t blkno, void *data, size_t nbytes)
{
	int error;

	if (!bio_provider_pageio(provider))
		return EAGAIN;

	error = bio_pageio_prepare_common(bp, owner,
	    provider->bp_devvp, provider->bp_dev,
	    uobj, off, blkno, data, nbytes, NULL, 0, 0);
	if (error == 0)
		bp->b_pgprovider = provider;
	return error;
}

/*
 * A shared transfer pool can be used only if I/O never re-enters the
 * filesystem. The caller holds the kernel lock and keeps the device vnode
 * referenced while using the pool. DMA capability, MP safety or the absence of
 * a userspace device alone cannot rule out recursion. Other devices retain
 * private mappings and reserves.
 *
 * Detach must revoke every device-vnode alias before the unit number can be
 * reused. A retained vnode then refers to a dead device rather than to the new
 * adapter. PAGEIO uses that vnode, or a referenced provider that refuses
 * requests once closed.
 */
int
bio_pageio_pool_eligible(struct vnode *vp)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);

	return (ops != NULL && ops->bdo_caps != NULL &&
	    ISSET(ops->bdo_caps(vp), BIO_CAP_NOVFS));
}

/* The device may impose a smaller limit than the block I/O interfaces. */
size_t
bio_pageio_maxsize(struct vnode *vp, size_t fsblock)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);
	struct buf bp = { 0 };
	size_t limit = MIN(MAXBSIZE, MAXPHYS);

	if (ops == NULL || ops->bdo_minphys == NULL)
		/* Bound fallback transfers by the filesystem block size. */
		return MIN(limit, fsblock);
	bp.b_dev = vp->v_rdev;
	bp.b_bcount = limit;
	ops->bdo_minphys(&bp);
	return bp.b_bcount < 0 ? 0 : MIN(limit, (size_t)bp.b_bcount);
}

/* Reading queue capacity does not take a reference for I/O. */
u_int
bio_writebehind_openings(struct vnode *vp)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);

	if (ops == NULL || ops->bdo_openings == NULL)
		return 0;
	return ops->bdo_openings(vp);
}

/*
 * A null b_data requires a driver that has verified every DMA map. Other
 * devices use a mapped buffer. The pages must stay busy, the page vector valid
 * and the extent stable through bio_pageio_complete, including retries and
 * errors.
 */
int
bio_pageio_unmapped(struct vnode *vp)
{
	const struct bio_device_ops *ops = bio_device_ops(vp);

	return (ops != NULL && ops->bdo_caps != NULL &&
	    ISSET(ops->bdo_caps(vp), BIO_CAP_UNMAPPED));
}

int
bio_pageio_provider_unmapped(struct bio_provider *provider)
{
	return (bio_provider_pageio(provider) &&
	    ISSET(provider->bp_caps, BIO_CAP_UNMAPPED));
}

int
bio_pageio_prepare_pages(struct buf *bp, struct vnode *owner,
    struct vnode *devvp, struct uvm_object *uobj, voff_t off, daddr_t blkno,
    struct vm_page *const *pages, int npages, size_t pageoff, size_t nbytes)
{
	KERNEL_ASSERT_LOCKED();

	if (!bio_pageio_unmapped(devvp))
		return EOPNOTSUPP;

	return bio_pageio_prepare_common(bp, owner, devvp, devvp->v_rdev,
	    uobj, off, blkno, NULL, nbytes, pages, npages, pageoff);
}

int
bio_pageio_prepare_provider_pages(struct buf *bp, struct vnode *owner,
    struct bio_provider *provider, struct uvm_object *uobj, voff_t off,
    daddr_t blkno, struct vm_page *const *pages, int npages, size_t pageoff,
    size_t nbytes)
{
	int error;

	if (!bio_pageio_provider_unmapped(provider))
		return EOPNOTSUPP;
	error = bio_pageio_prepare_common(bp, owner,
	    provider->bp_devvp, provider->bp_dev,
	    uobj, off, blkno, NULL, nbytes, pages, npages, pageoff);
	if (error == 0)
		bp->b_pgprovider = provider;
	return error;
}
#endif

#ifdef UPC
/*
 * An unsubmitted request can be cancelled without changing the I/O or output
 * counters.
 */
int
bio_pageio_cancel(struct buf *bp)
{
	if (bp == NULL || bp->b_flags != (B_PAGEIO | B_PGREADY))
		return (EINVAL);

	CLR(bp->b_flags, B_PGREADY);
	SET(bp->b_flags, B_DONE | B_ERROR);
	bp->b_error = ECANCELED;
	bp->b_resid = bp->b_bufsize;
	return (0);
}

/* The callback may now free bp. */
static void
bio_pageio_notify(struct buf *bp)
{
	splassert(IPL_BIO);
	if (!bp->b_pg_mpsafe)
		KERNEL_ASSERT_LOCKED();

	if (ISSET(bp->b_flags, B_CALL)) {
		CLR(bp->b_flags, B_CALL);
		(*bp->b_iodone)(bp);
	} else {
		/* The waiter can free bp after b_pgmtx is released. */
		mtx_enter(&bp->b_pgmtx);
		bp->b_pgstate |= BIO_PG_NOTIFIED;
		wakeup(bp);
		mtx_leave(&bp->b_pgmtx);
	}
}

/*
 * Submit the prepared header without allocation, block mapping or vnode
 * locking. On success the callback or synchronous waiter completes it. A
 * retained-provider callback uses caller-bounded headers and pages. Queue
 * pressure must not occupy the shared executor that submits other devices'
 * work. Synchronous and legacy requests retain the queue watermark wait.
 * Strategy can still sleep during suspend. An inline completion cannot free
 * the buffer until the submitter clears BIO_PG_SUBMIT. The callback runs at
 * IPL_BIO and must defer VM work that can sleep. Do not resubmit a used
 * request. Keep the provider reference through collection, or use the
 * kernel-locked strategy path.
 */
static int
bio_pageio_submit_common(struct buf *bp, int rw, void (*done)(struct buf *),
    int background)
{
	struct vnode *owner, *devvp;
	struct mount *mp;
	struct bufq *bq;
	int s, completed;

#ifdef UPC
	if (bp == NULL || bp->b_pgprovider == NULL)
#endif
		KERNEL_ASSERT_LOCKED();
	if (bp == NULL || bp->b_flags != (B_PAGEIO | B_PGREADY) ||
	    (rw != UIO_READ && rw != UIO_WRITE) ||
	    (background && (rw != UIO_WRITE || done == NULL)))
		return (EINVAL);
	owner = bp->b_vp;

#ifdef UPC
	if (bp->b_pgprovider != NULL) {
		int error;

		error = bp->b_pgprovider->bp_ops->bpo_enter(
		    bp->b_pgprovider->bp_cookie, bp);
		if (error != 0)
			return error;
	}
#endif
	devvp = bp->b_devvp;
	bp->b_flags = B_BUSY | B_PAGEIO;
	if (background)
		SET(bp->b_flags, B_BACKGROUND);
	bp->b_pgstate = BIO_PG_SUBMIT;
	bp->b_pg_mpsafe = 1;
	if (rw == UIO_READ)
		SET(bp->b_flags, B_READ);
	if (done != NULL)
		SET(bp->b_flags, B_ASYNC | B_CALL);
	bp->b_iodone = done;

	/* A device block may serve several mounts or none at all. */
	mp = owner == devvp ? NULL : owner->v_mount;
	s = splbio();
	if (rw == UIO_WRITE) {
		bio_write_prepare(bp, mp, 0);
	} else {
		bio_read_start();
		curproc->p_ru.ru_inblock++;
		if (mp != NULL) {
			if (done != NULL)
				BIO_MOUNT_COUNT(mp, f_asyncreads);
			else
				BIO_MOUNT_COUNT(mp, f_syncreads);
		}
	}
	splx(s);

#ifdef UPC
	if (bp->b_pgprovider != NULL)
		bio_provider_submit(bp);
	else
#endif
		VOP_STRATEGY(devvp, bp);

	/*
	 * After submission the driver can change b_flags and the result.
	 * b_pgmtx protects the submitter against device completion. Keep
	 * the queue valid through bufq_wait with the provider reference or
	 * the kernel lock.
	 */
	mtx_enter(&bp->b_pgmtx);
	bq = rw == UIO_WRITE ? bp->b_bq : NULL;
	mtx_leave(&bp->b_pgmtx);
#ifdef UPC
	if (bp->b_pgprovider != NULL && done != NULL)
		bq = NULL;
#endif
	if (bq != NULL) {
#ifdef UPC
		if (bp->b_pgprovider != NULL || bq->bufq_legacy != NULL)
			bufq_pageio_wait(bq);
		else
#endif
			bufq_wait(bq);
	}

	mtx_enter(&bp->b_pgmtx);
	bp->b_pgstate &= ~BIO_PG_SUBMIT;
	completed = bp->b_pgstate & BIO_PG_DONE;
	mtx_leave(&bp->b_pgmtx);
	if (!completed)
		return (0);

	s = splbio();
	bio_pageio_notify(bp);
	/* The callback may have released bp. */
	splx(s);
	return (0);
}

/*
 * A callback records results without changing vnode output counts. With no
 * callback use bio_pageio_wait.
 */
int
bio_pageio_submit_mp(struct buf *bp, int rw, void (*done)(struct buf *))
{
	return bio_pageio_submit_common(bp, rw, done, 0);
}

int
bio_pageio_submit_background(struct buf *bp, void (*done)(struct buf *))
{
	return bio_pageio_submit_common(bp, UIO_WRITE, done, 1);
}

/*
 * Wait under b_pgmtx. The driver can still change b_flags, and the notifier
 * can still access bp after setting DONE. msleep restores the caller's
 * kernel lock state.
 */
int
bio_pageio_wait(struct buf *bp)
{
	struct bufq_kick kick;

	if (!bp->b_pg_mpsafe)
		KERNEL_ASSERT_LOCKED();
	KASSERT(bp->b_iodone == NULL);
	if (bio_promote_prepare(bp, &kick))
		bufq_kick_run(&kick);
	mtx_enter(&bp->b_pgmtx);
	KASSERT((bp->b_pgstate & BIO_PG_SUBMIT) == 0);
	while ((bp->b_pgstate & BIO_PG_NOTIFIED) == 0)
		msleep_nsec(bp, &bp->b_pgmtx, PRIBIO + 1, "pageio", INFSLP);
	mtx_leave(&bp->b_pgmtx);
	return bio_pageio_result(bp);
}
#endif

/* Call before making the command visible to the device. */
int
bio_pageio_mpsafe(struct buf *bp)
{
#ifdef UPC
	return ISSET(bp->b_flags, B_PAGEIO) && bp->b_pg_mpsafe;
#else
	return 0;
#endif
}

#ifdef UPC
/* A short or resized transfer is not successful whole-range completion. */
int
bio_pageio_result(struct buf *bp)
{
	KASSERT(ISSET(bp->b_flags, B_PAGEIO));
	KASSERT(ISSET(bp->b_flags, B_DONE));

	if (ISSET(bp->b_flags, B_EINTR))
		return (EINTR);
	if (ISSET(bp->b_flags, B_ERROR))
		return (bp->b_error != 0 ? bp->b_error : EIO);
	if (bp->b_resid != 0 || bp->b_bcount != bp->b_bufsize)
		return (EIO);
	return (0);
}

/*
 * Finish asynchronous page-state updates before releasing vnode output. A
 * synchronous caller can keep its vnode locked and u_nio and the pages busy
 * across this call. Record the final error before decrementing output. Pass
 * zero if retry or per-page completion will report the final error. This
 * routine neither locks the filesystem vnode nor allocates or looks up
 * pages.
 */
void
bio_pageio_complete(struct buf *bp, int error)
{
	int s;

#ifndef UPC
	KERNEL_ASSERT_LOCKED();
#endif
	KASSERT(ISSET(bp->b_flags, B_BUSY));
	KASSERT((bp->b_pgstate & BIO_PG_SUBMIT) == 0);
	KASSERT(ISSET(bp->b_flags, B_PAGEIO | B_DONE) ==
	    (B_PAGEIO | B_DONE));
	s = splbio();
	if (!ISSET(bp->b_flags, B_READ)) {
		KASSERT(ISSET(bp->b_flags, B_WRITEINPROG));
		if (error != 0)
			bio_write_error(bp, error);
		vwakeup(bp->b_vp);
		CLR(bp->b_flags, B_WRITEINPROG);
		BIO_COUNT(pendingwrites, -1);
	} else
		BIO_COUNT(pendingreads, -1);
	CLR(bp->b_flags, B_BUSY);
	splx(s);
#ifdef UPC
	if (bp->b_pgprovider != NULL) {
		bp->b_pgprovider->bp_ops->bpo_leave(
		    bp->b_pgprovider->bp_cookie);
		bp->b_pgprovider = NULL;
	}
#endif
}

/*
 * The driver finishes updating flags and results here. Return the queue
 * credit before scheduling the waiter. Cached buffer, vnode and VM
 * completion happen later.
 */
void
bio_pageio_done(struct buf *bp)
{
	int error, submitter;

	splassert(IPL_BIO);
	KASSERT(ISSET(bp->b_flags, B_PAGEIO));
	if (!bp->b_pg_mpsafe)
		KERNEL_ASSERT_LOCKED();
	mtx_enter(&bp->b_pgmtx);
	if (ISSET(bp->b_flags, B_DONE))
		panic("bio_pageio_done already");
	SET(bp->b_flags, B_DONE);
	if (bp->b_bq != NULL)
		bufq_done(bp->b_bq, bp);
	error = bio_pageio_result(bp);
	if (error != 0) {
		bp->b_error = error;
		SET(bp->b_flags, B_ERROR);
	}
	bp->b_pgstate |= BIO_PG_DONE;
	submitter = bp->b_pgstate & BIO_PG_SUBMIT;
	mtx_leave(&bp->b_pgmtx);
	if (submitter) {
		return;
	}

	bio_pageio_notify(bp);
	/* The callback may free bp. */
}
#else
void
bio_pageio_done(struct buf *bp)
{
	panic("bio_pageio_done: UPC disabled");
}
#endif

/* Private mapped child I/O, independent of a mounted filesystem. */
struct bio_provider *
bio_child_get(struct vnode *vp)
{
	const struct bio_device_ops *dops;
	const struct bio_provider_ops *ops;
	struct bio_provider *provider;
	struct bdevsw *bsw;
	struct specinfo *spec;
	dev_t dev;
	u_int id;

	KERNEL_ASSERT_LOCKED();

	if (vp == NULL || vp->v_type != VBLK || vp->v_specinfo == NULL ||
	    vp->v_op == NULL || vp->v_op->vop_strategy != spec_strategy)
		return (NULL);

	dev = vp->v_rdev;
	id = vp->v_id;
	spec = vp->v_specinfo;
	bsw = bdevsw_lookup(dev);
	if (bsw == NULL || (dops = bsw->d_bio) == NULL ||
	    dops->bdo_get == NULL)
		return (NULL);

	provider = dops->bdo_get(vp);
	if (provider == NULL)
		return (NULL);

	ops = provider->bp_ops;
	KASSERT(ops != NULL && ops->bpo_release != NULL);
	if (ops->bpo_enter == NULL || ops->bpo_leave == NULL ||
	    ops->bpo_submit == NULL || ops->bpo_ready == NULL ||
	    provider->bp_cookie == NULL || provider->bp_devvp != vp ||
	    provider->bp_dev != dev || provider->bp_id != id ||
	    (provider->bp_caps & BIO_CAP_NOVFS) == 0 ||
	    vp->v_type != VBLK || vp->v_id != id || vp->v_specinfo != spec ||
	    vp->v_rdev != dev || !ops->bpo_ready(provider->bp_cookie)) {
		ops->bpo_release(provider->bp_cookie);
		return (NULL);
	}
	return (provider);
}

void
bio_child_put(struct bio_provider *provider)
{
	KERNEL_ASSERT_LOCKED();
	if (provider != NULL)
		provider->bp_ops->bpo_release(provider->bp_cookie);
}

int
bio_child_mpsafe(struct buf *bp)
{
	/* A copied header cannot follow the original child's pointer. */
	return (READ_ONCE(bp->b_ioorigin) == bp &&
	    READ_ONCE(bp->b_iochild) != NULL);
}

int
bio_child_prepare(struct bio_child *child, struct bio_provider *provider,
    struct buf *bp)
{
	const struct bio_provider_ops *ops;

	KASSERT(child->bc_active == 0);
	KASSERT((bp->b_flags & (B_PHYS | B_CALL)) == (B_PHYS | B_CALL));
	KASSERT(!ISSET(bp->b_flags, B_BC | B_DONE | B_ASYNC | B_PAGEIO));
	KASSERT(bp->b_iochild == NULL && bp->b_ioreq == NULL);

	if (provider == NULL || provider->bp_devvp != bp->b_vp ||
	    provider->bp_dev != bp->b_dev ||
	    (provider->bp_caps & BIO_CAP_NOVFS) == 0)
		return (0);

	ops = provider->bp_ops;
	if (!ops->bpo_ready(provider->bp_cookie) ||
	    ops->bpo_enter(provider->bp_cookie, bp) != 0)
		return (0);

	child->bc_bp = bp;
	child->bc_ops = ops;
	child->bc_cookie = provider->bp_cookie;
	child->bc_callback = bp->b_iodone;
	child->bc_length = bp->b_bcount;
	child->bc_queue = NULL;
	child->bc_submitting = child->bc_done = 0;
	child->bc_active = 1;
	bp->b_ioorigin = bp;
	bp->b_iochild = child;
	return (1);
}

void
bio_child_cancel(struct bio_child *child)
{
	struct buf *bp;
	const struct bio_provider_ops *ops;
	void *cookie;

	if (child->bc_active == 0)
		return;
	KASSERT(!child->bc_submitting && !child->bc_done);
	bp = child->bc_bp;
	ops = child->bc_ops;
	cookie = child->bc_cookie;
	KASSERT(bp->b_iochild == child && bp->b_ioorigin == bp);
	bp->b_iochild = NULL;
	bp->b_ioorigin = NULL;
	child->bc_active = 0;
	ops->bpo_leave(cookie);
}

static void
bio_child_finish(struct bio_child *child)
{
	struct buf *bp = child->bc_bp;
	const struct bio_provider_ops *ops = child->bc_ops;
	void *cookie = child->bc_cookie;
	void (*callback)(struct buf *) = child->bc_callback;
	int s;

	KASSERT(child->bc_active && child->bc_done && !child->bc_submitting);
	KASSERT(bp->b_iochild == child && bp->b_ioorigin == bp);
	bp->b_error = child->bc_error;
	bp->b_resid = child->bc_resid;
	CLR(bp->b_flags, B_ERROR | B_EINTR | B_CALL);
	if (bp->b_error != 0)
		SET(bp->b_flags, B_ERROR);
	bp->b_iochild = NULL;
	bp->b_ioorigin = NULL;
	child->bc_active = 0;
	s = splbio();
	KASSERT(!ISSET(bp->b_flags, B_DONE) && bp->b_bq == NULL);
	SET(bp->b_flags, B_DONE);
	if (!ISSET(bp->b_flags, B_READ))
		vwakeup(bp->b_vp);
	/* Drop the request reference before a callback can release its context. */
	ops->bpo_leave(cookie);
	callback(bp);
	/* The callback may have freed both bp and child. */
	splx(s);
}

void
bio_child_submit(struct bio_child *child)
{
	struct buf *bp = child->bc_bp;
	struct bufq *bq;
	int done;

	KASSERT(child->bc_active && !child->bc_submitting && !child->bc_done);
	child->bc_submitting = 1;
	child->bc_ops->bpo_submit(bp);
	mtx_enter(&bp->b_pgmtx);
	bq = child->bc_queue;
	mtx_leave(&bp->b_pgmtx);
	if (bq != NULL)
		bufq_wait(bq);
	mtx_enter(&bp->b_pgmtx);
	child->bc_submitting = 0;
	done = child->bc_done;
	mtx_leave(&bp->b_pgmtx);
	if (done)
		bio_child_finish(child);
}

void
bio_child_done(struct buf *bp, int error, size_t resid)
{
	struct bio_child *child;
	int submitting;

	splassert(IPL_BIO);
	KASSERT(bio_child_mpsafe(bp));
	mtx_enter(&bp->b_pgmtx);
	child = bp->b_iochild;
	KASSERT(child->bc_active && !child->bc_done);
	if (error == 0 && (resid != 0 ||
	    bp->b_bcount != child->bc_length || bp->b_bufsize != child->bc_length))
		error = EIO;
	child->bc_error = error;
	child->bc_resid = resid;
	child->bc_done = 1;
	if (bp->b_bq != NULL) {
		KASSERT(bp->b_bq == child->bc_queue);
		bufq_done(bp->b_bq, bp);
	}
	submitting = child->bc_submitting;
	mtx_leave(&bp->b_pgmtx);
	if (!submitting)
		bio_child_finish(child);
}


/*
 * Finish the I/O counters, queue credit and vnode output once. The
 * kernel-locked completion path or the thread that collected the result
 * under b_pgmtx has the busy buffer. Callbacks, buffer release and waiter
 * notification happen later.
 */
static void
bio_settle(struct buf *bp)
{

	splassert(IPL_BIO);
	if (ISSET(bp->b_flags, B_DONE))
		panic("biodone already");
	SET(bp->b_flags, B_DONE);

	if (bp->b_bq)
		bufq_done(bp->b_bq, bp);

	if (!ISSET(bp->b_flags, B_READ)) {
		/*
		 * The error is recorded once before output waiters wake or
		 * callbacks run.
		 */
		if (ISSET(bp->b_flags, B_ERROR))
			bio_write_error(bp, bp->b_error != 0 ? bp->b_error : EIO);
		CLR(bp->b_flags, B_WRITEINPROG);
		vwakeup(bp->b_vp);
	}
	if (bufcache_numbufs() &&
	    (!(ISSET(bp->b_flags, B_RAW) || ISSET(bp->b_flags, B_PHYS)))) {
		if (!ISSET(bp->b_flags, B_READ)) {
			BIO_COUNT(pendingwrites, -1);
		} else
			BIO_COUNT(pendingreads, -1);
	}
}

/*
 * Mark I/O complete on a buffer.
 *
 * If a callback has been requested, e.g. the pageout
 * daemon, do so. Otherwise, awaken waiting processes.
 *
 * [ Leffler, et al., says on p.247:
 *	"This routine wakes up the blocked process, frees the buffer
 *	for an asynchronous write, or, for a request by the pagedaemon
 *	process, invokes a procedure specified in the buffer structure" ]
 *
 * In real life, the pagedaemon (or other system processes) wants
 * to do async stuff to, and doesn't want the buffer brelse()'d.
 * (for swap pager, that puts swap buffers on the free lists (!!!),
 * for the vn device, that puts malloc'd buffers on the free lists!)
 *
 * Must be called at splbio().
 */
void
biodone(struct buf *bp)
{
	splassert(IPL_BIO);
	if (ISSET(bp->b_flags, B_PAGEIO)) {
		bio_pageio_done(bp);
		return;
	}
	KERNEL_ASSERT_LOCKED();
	if (bio_provider_mpsafe(bp)) {
		int error;

		error = ISSET(bp->b_flags, B_EINTR) ? EINTR :
		    (ISSET(bp->b_flags, B_ERROR) ?
		    (bp->b_error != 0 ? bp->b_error : EIO) : 0);
		bio_provider_done(bp, error, bp->b_resid);
		return;
	}

	bio_settle(bp);
	if (ISSET(bp->b_flags, B_SYNCWAIT) && bp->b_ioorigin == bp) {
		KASSERT(!ISSET(bp->b_flags,
		    B_ASYNC | B_CALL | B_RAW | B_PHYS | B_PAGEIO));
		mtx_enter(&bp->b_pgmtx);
		SET(bp->b_pgstate, BIO_SYNC_SETTLED);
		bio_sync_notify(bp);
		mtx_leave(&bp->b_pgmtx);
		return;
	}
	/* A copied or stacked header cannot notify the original waiter. */
	if (ISSET(bp->b_flags, B_SYNCWAIT | B_SYNCARMED)) {
		CLR(bp->b_flags, B_SYNCWAIT | B_SYNCARMED);
		bp->b_ioorigin = NULL;
		bp->b_iocookie = NULL;
	}
	bio_async_done(bp);
	bio_done_notify(bp);
	/* The callback or asynchronous release may have freed bp. */
}

static void
bio_done_notify(struct buf *bp)
{

	KERNEL_ASSERT_LOCKED();
	splassert(IPL_BIO);

	if (ISSET(bp->b_flags, B_CALL)) {
		CLR(bp->b_flags, B_CALL);
		(*bp->b_iodone)(bp);
	} else if (ISSET(bp->b_flags, B_ASYNC))
		brelse(bp);
	else
		wakeup(bp);
}

/* The stack record survives an inline callback which releases the header. */
static void
bio_async_prepare(struct buf *bp, volatile int *done)
{

	KERNEL_ASSERT_LOCKED();
	KASSERT(ISSET(bp->b_flags, B_ASYNC));
	KASSERT(!ISSET(bp->b_flags, B_PAGEIO | B_DONE |
	    B_SYNCWAIT | B_SYNCARMED | B_SUBMIT));

	*done = 0;
	bp->b_iocookie = (void *)done;
	bp->b_ioorigin = bp;
	SET(bp->b_flags, B_SUBMIT);
}

/* Completion is recorded under the kernel lock before the final callback. */
static void
bio_async_done(struct buf *bp)
{
	volatile int *done = NULL;

	KERNEL_ASSERT_LOCKED();
	splassert(IPL_BIO);

	if (!ISSET(bp->b_flags, B_SUBMIT))
		return;

	if (bp->b_ioorigin == bp) {
		KASSERT((bp->b_flags & (B_ASYNC | B_DONE)) == (B_ASYNC | B_DONE));
		done = bp->b_iocookie;
		KASSERT(done != NULL);
	}

	/* Only the original header may signal its stack record. */
	bp->b_iocookie = NULL;
	bp->b_ioorigin = NULL;
	CLR(bp->b_flags, B_SUBMIT);
	if (done != NULL)
		*done = 1;
}

/* The kernel lock and IPL_BIO exclude concurrent completion here. */
static struct bufq *
bio_async_disarm(struct buf *bp)
{
	struct bufq *bq;

	KERNEL_ASSERT_LOCKED();
	splassert(IPL_BIO);
	KASSERT(ISSET(bp->b_flags, B_SUBMIT));
	KASSERT(bp->b_ioorigin == bp && bp->b_iocookie != NULL);
	KASSERT(!ISSET(bp->b_flags, B_DONE));

	bp->b_iocookie = NULL;
	CLR(bp->b_flags, B_SUBMIT);
#ifdef BIO_PROVIDER_ENABLED
	if (bio_provider_mpsafe(bp)) {
		/*
		 * An MP bufq_done can clear b_bq even with the kernel lock
		 * held here.
		 */
		mtx_enter(&bp->b_pgmtx);
		bq = bp->b_ioreq->br_queue;
		mtx_leave(&bp->b_pgmtx);
		/*
		 * The original header pointer stays valid until the
		 * kernel-locked completion task runs.
		 */
		return (bq);
	}
#endif
	bp->b_ioorigin = NULL;
	bq = bp->b_bq;
	return (bq);
}

#ifdef DDB
void	bcstats_print(int (*)(const char *, ...)
    __attribute__((__format__(__kprintf__,1,2))));
/*
 * bcstats_print: ddb hook to print interesting buffer cache counters
 */
void
bcstats_print(
    int (*pr)(const char *, ...) __attribute__((__format__(__kprintf__,1,2))))
{
	/*
	 * A stopped CPU may hold the mutex, so waiting for it here could
	 * deadlock.
	 */
	(*pr)("Current Buffer Cache status:\n");
	(*pr)("numbufs %lld busymapped %lld, delwri %lld\n",
	    bcstats.numbufs, bcstats.busymapped, bcstats.delwribufs);
	(*pr)("kvaslots %lld avail kva slots %lld\n",
	    bcstats.kvaslots, bcstats.kvaslots_avail);
    	(*pr)("bufpages %lld, dirtypages %lld\n",
	    bcstats.numbufpages, bcstats.numdirtypages);
	(*pr)("pendingreads %lld, pendingwrites %lld\n",
	    bcstats.pendingreads, bcstats.pendingwrites);
}
#endif

void
buf_adjcnt(struct buf *bp, long ncount)
{
	KASSERT(ncount <= bp->b_bufsize);
	bp->b_bcount = ncount;
}

/* bufcache freelist code below */
/*
 * Copyright (c) 2014 Ted Unangst <tedu@openbsd.org>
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
 * This variant of the 2Q buffer cache algorithm by Johnson and Shasha
 * maintains three LRU queues. hotqueue holds the current working set,
 * coldqueue holds older buffers eligible for recycling, and warmqueue holds
 * buffers accessed again after reaching coldqueue. A scan can turn over
 * hotqueue without immediately recycling the long-term working set on
 * warmqueue.
 *
 * The hot target is 5% of clean pages, capped at 4096 pages. The warm target
 * is half the clean pages. Above the target and a 96-page floor, the oldest
 * unclaimed buffers move to coldqueue. The cold queue has no size limit, and
 * its buffers remain cached. Moving a link takes constant time. Selecting an
 * unclaimed buffer may require a scan, and an all-claimed queue makes no
 * progress.
 *
 * New buffers have neither BUF_WARM nor BUF_COLD set and enter the tail of
 * hotqueue on release. Cooling a buffer sets BUF_COLD. Releasing a cold buffer
 * sets BUF_WARM and moves it to the tail of warmqueue. Other warm buffers
 * return to the same tail. BUF_WARM survives cooling and a claim/release
 * cycle. bufcache_mtx protects the flags and queue links.
 *
 * hotqueue and coldqueue correspond to A1in and A1out in the paper. Both cache
 * pages, including the buffers remembered on coldqueue. warmqueue corresponds
 * to Am.
 */

void
bufcache_init(void)
{
	TAILQ_INIT(&cleancache.hotqueue);
	TAILQ_INIT(&cleancache.coldqueue);
	TAILQ_INIT(&cleancache.warmqueue);
}

/* bufcache_mtx is dropped between moves after a large target reduction. */
void
bufcache_adjust(void)
{
	int moved;

	do {
		mtx_enter(&bufcache_mtx);
		moved = chillbufs(&cleancache, &cleancache.warmqueue,
		    &cleancache.warmbufpages) ||
		    chillbufs(&cleancache, &cleancache.hotqueue,
		    &cleancache.hotbufpages);
		mtx_leave(&bufcache_mtx);
	} while (moved);
}

/*
 * Stack tracing may enter pmap. Drop the cache and KVA locks before taking
 * the kernel lock for the probe. A probe enabled after the sample can miss
 * this event.
 */
static void
bufcache_trace(enum bufcache_event event, unsigned long flags, int64_t pages)
{
#if NDT > 0
	extern struct dt_probe _DT_STATIC_P(vfs, bufcache_take);
	extern struct dt_probe _DT_STATIC_P(vfs, bufcache_rel);
	struct dt_probe *dtp;
	int s, ownkernel = 0;

	if (!READ_ONCE(dt_tracing))
		return;
	dtp = event == BUF_CACHE_TAKE ? &_DT_STATIC_P(vfs, bufcache_take) :
	    &_DT_STATIC_P(vfs, bufcache_rel);
	if (!READ_ONCE(dtp->dtp_recording))
		return;
#ifdef MULTIPROCESSOR
	ownkernel = !_kernel_lock_held();
#endif
	if (ownkernel)
		KERNEL_LOCK();
	s = splbio();
	if (event == BUF_CACHE_TAKE)
		TRACEPOINT(vfs, bufcache_take, (uintptr_t)flags, (uintptr_t)pages);
	else
		TRACEPOINT(vfs, bufcache_rel, (uintptr_t)flags, (uintptr_t)pages);
	splx(s);
	if (ownkernel)
		KERNEL_UNLOCK();
#endif
}

static void
bufcache_reclaim(void)
{
	int reclaim;

	mtx_enter(&bufcache_mtx);
	reclaim = bcstats.numbufpages + buf_reservedpages > targetpages;
	mtx_leave(&bufcache_mtx);
	if (reclaim)
		(void)bufcache_recover_pages(0);
}

/*
 * The trace encoding stays compatible without modifying the shared b_flags
 * word.
 */
static unsigned long
bufcache_traceflags(struct buf *bp, unsigned long flags)
{
	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	flags &= ~(B_WARM | B_COLD | B_SCANNED);
	if (bp->b_cflags & BUF_WARM)
		flags |= B_WARM;
	if (bp->b_cflags & BUF_COLD)
		flags |= B_COLD;
	return (flags);
}

/*
 * Busy buffers are ineligible, including those brelse has queued while it
 * still holds their claim.
 */
static struct buf *
bufcache_first(struct bufqueue *queue)
{
	struct buf *bp;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	TAILQ_FOREACH(bp, queue, b_freelist) {
		if ((bp->b_cflags & BUF_CLAIMED) == 0)
			return (bp);
	}
	return (NULL);
}

#ifdef HIBERNATE
/* bufcache_mtx protects selecting, claiming and dequeuing the buffer. */
static struct buf *
bufcache_get(int dirty, unsigned long *flagsp)
{
	struct buf *bp;

	mtx_enter(&bufcache_mtx);
	bp = bufcache_get_locked(dirty, flagsp);
	mtx_leave(&bufcache_mtx);
	return (bp);
}
#endif

/* The caller keeps the header alive and holds bufcache_mtx. */
static struct buf *
bufcache_get_locked(int dirty, unsigned long *flagsp)
{
	struct buf *bp;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);

	if (dirty)
		bp = bufcache_first(&dirtyqueue);
	else if ((bp = bufcache_first(&cleancache.coldqueue)) == NULL &&
	    (bp = bufcache_first(&cleancache.warmqueue)) == NULL)
		bp = bufcache_first(&cleancache.hotqueue);
	if (bp != NULL) {
		bp->b_cflags |= BUF_CLAIMED;
		*flagsp = bufcache_take_locked(bp);
	}
	return (bp);
}

/* The buffer remains busy until its cache entry and pages are removed. */
static void
discard_buffer(struct buf *bp)
{
	splassert(IPL_BIO);
	buf_acquire_nomap(bp);
	if (bp->b_vp) {
		buf_unhash(bp);
		brelvp(bp);
	}
	buf_put(bp);
}

static int64_t
bufcache_recover_pages(int64_t npages)
{
	struct buf *bp;
	int64_t charged, pages, remaining, recovered = 0;
	unsigned long flags;
	int s;

	KASSERT(npages >= 0);
	/* Claim the selected buffer before dropping either lookup lock. */
	s = splbio();
	/* One caller cannot chase newly granted work without a bound. */
	remaining = bufcache_numbufs();
	while (remaining-- > 0) {
		/*
		 * Make room for this request AND any existing target debt.
		 * Recheck with selection: grants may cancel or commit and the
		 * target may change while a previous buffer is being freed.
		 */
		mtx_enter(&bufcache_mtx);
		charged = bcstats.numbufpages + buf_reservedpages;
		bp = NULL;
		if (charged + npages > targetpages) {
			bp = bufcache_get_locked(0, &flags);
		}
		mtx_leave(&bufcache_mtx);
		if (bp == NULL)
			break;
		pages = atop(bp->b_bufsize);
		bufcache_trace(BUF_CACHE_TAKE, flags, pages);
		discard_buffer(bp);
		recovered += pages;
	}
	splx(s);
	return (recovered);
}

static unsigned long
bufcache_take_locked(struct buf *bp)
{
	struct bufcache *cache = &cleancache;
	struct bufqueue *queue;
	int64_t pages;
	unsigned long flags;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	flags = READ_ONCE(bp->b_flags);
	KASSERT(ISSET(flags, B_BC));
	flags = bufcache_traceflags(bp, flags);
	pages = atop(bp->b_bufsize);
	if (!ISSET(flags, B_DELWRI)) {
		if (bp->b_cflags & BUF_COLD) {
			queue = &cache->coldqueue;
		} else if (bp->b_cflags & BUF_WARM) {
			queue = &cache->warmqueue;
			cache->warmbufpages -= pages;
		} else {
			queue = &cache->hotqueue;
			cache->hotbufpages -= pages;
		}
		bcstats.numcleanpages -= pages;
		cache->cachepages -= pages;
	} else {
		queue = &dirtyqueue;
		bcstats.numdirtypages -= pages;
		bcstats.delwribufs--;
	}
	TAILQ_REMOVE(queue, bp, b_freelist);
	return (flags);
}

/*
 * Keep the original buffer busy to stabilize its vnode and size. Update
 * queue accounting under its mutex, then drop that mutex before tracing.
 * The caller need not hold the kernel lock or raise IPL. The buffer remains
 * busy on return.
 */
void
bufcache_take(struct buf *bp)
{
	unsigned long flags;

	mtx_enter(&bufcache_mtx);
	flags = bufcache_take_locked(bp);
	mtx_leave(&bufcache_mtx);
	bufcache_trace(BUF_CACHE_TAKE, flags, atop(bp->b_bufsize));
}

/*
 * Each call moves at most one unclaimed buffer. A queue of claimed buffers
 * makes no progress.
 */
static int
chillbufs(struct bufcache *cache, struct bufqueue *queue, int64_t *queuepages)
{
	struct buf *bp;
	int64_t limit, pages;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	/* Queue targets retain the 2Q policy and its 96-page hysteresis. */
	if (queue == &cache->hotqueue)
		limit = min(cache->cachepages / 20, 4096);
	else if (queue == &cache->warmqueue)
		limit = cache->cachepages / 2;
	else
		panic("chillbufs: invalid queue");
	if (*queuepages <= 96 || *queuepages <= limit)
		return (0);
	bp = bufcache_first(queue);
	if (bp == NULL)
		return (0);
	pages = atop(bp->b_bufsize);
	*queuepages -= pages;
	TAILQ_REMOVE(queue, bp, b_freelist);
	/*
	 * Cooling keeps BUF_WARM set so the next release can return the buffer
	 * to warmqueue.
	 */
	bp->b_cflags |= BUF_COLD;
	TAILQ_INSERT_TAIL(&cache->coldqueue, bp, b_freelist);
	return (1);
}

/* Queue the busy buffer without changing b_flags or its KVA mapping. */
static unsigned long
bufcache_release(struct buf *bp, unsigned long flags)
{
	struct bufcache *cache = &cleancache;
	struct bufqueue *queue;
	int64_t pages, *queuepages;
	unsigned long traceflags;

	MUTEX_ASSERT_LOCKED(&bufcache_mtx);
	KASSERT(bp->b_cflags & BUF_CLAIMED);
	KASSERT(ISSET(flags, B_BC));
	KASSERT(!ISSET(flags, B_INVAL));
	traceflags = bufcache_traceflags(bp, flags);
	pages = atop(bp->b_bufsize);
	if (!ISSET(flags, B_DELWRI)) {
		if (bp->b_cflags & (BUF_WARM | BUF_COLD)) {
			bp->b_cflags |= BUF_WARM;
			bp->b_cflags &= ~BUF_COLD;
			queue = &cache->warmqueue;
			queuepages = &cache->warmbufpages;
		} else {
			queue = &cache->hotqueue;
			queuepages = &cache->hotbufpages;
		}
		*queuepages += pages;
		bcstats.numcleanpages += pages;
		cache->cachepages += pages;
		/*
		 * Chill before adding the new tail, as in the existing policy.
		 */
		chillbufs(cache, queue, queuepages);
	} else {
		queue = &dirtyqueue;
		bcstats.numdirtypages += pages;
		bcstats.delwribufs++;
	}
	TAILQ_INSERT_TAIL(queue, bp, b_freelist);
	return (traceflags);
}

#ifdef HIBERNATE
/*
 * Nuke the buffer cache from orbit when hibernating. We do not want to save
 * any clean cache pages to swap and read them back. the original disk files
 * are just as good.
 */
void
hibernate_suspend_bufcache(void)
{
	struct buf *bp;
	unsigned long flags;
	int s;

	s = splbio();
	/* Chuck away all the cache pages.. discard bufs, do not promote */
	while ((bp = bufcache_get(0, &flags)) != NULL) {
		bufcache_trace(BUF_CACHE_TAKE, flags, atop(bp->b_bufsize));
		discard_buffer(bp);
	}
	splx(s);
}

void
hibernate_resume_bufcache(void)
{
	/* XXX Nothing needed here for now */
}
#endif /* HIBERNATE */
