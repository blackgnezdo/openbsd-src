/*	$OpenBSD: buf.h,v 1.124 2026/10/09 16:35:28 miod Exp $	*/
/*	$NetBSD: buf.h,v 1.25 1997/04/09 21:12:17 mycroft Exp $	*/

/*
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
 *	@(#)buf.h	8.7 (Berkeley) 1/21/94
 */

#ifndef _SYS_BUF_H_
#define	_SYS_BUF_H_
#include <sys/mpstorage.h>
#include <sys/queue.h>
#include <sys/tree.h>
#include <sys/mutex.h>
#include <uvm/uvm_extern.h>

#define NOLIST ((struct buf *)0x87654321)

struct buf;
struct vnode;
struct statfs;
struct mount;

/* Both header lists and stack cursors use real, separately typed links. */
struct buf_link {
	LIST_ENTRY(buf_link) bl_entry;
	struct buf *bl_buf;		/* Header, or NULL for a cursor. */
};
LIST_HEAD(bufhead, buf_link);

/*
 * Buffer queues
 */
#define BUFQ_NSCAN_N	128
#define BUFQ_FIFO	0
#define BUFQ_NSCAN	1
#define BUFQ_DEFAULT	BUFQ_NSCAN
#define BUFQ_LANE	2
#define BUFQ_HOWMANY	3

/*
 * Write limits for bufq - defines high and low water marks for how
 * many kva slots are allowed to be consumed to parallelize writes from
 * the buffer cache from any individual bufq.
 */
#define BUFQ_HI		128
#define BUFQ_LOW	64

struct bufq_impl;

#define BUFQ_WB_READ		0
#define BUFQ_WB_NORMAL		1
#define BUFQ_WB_BACKGROUND	2
/*
 * The lane mutex protects its queues. Take ba_mtx before the lane mutex
 * when charging or returning a background request.
 */
/*
 * Locks used to protect struct members in struct bufq_admission:
 *	K	kernel lock
 *	d	ba_mtx
 *	a	atomic reads
 */
struct bufq_admission {
	SLIST_HEAD(, bufq) ba_lanes;	/* [K] */
	struct mutex ba_mtx;
	int ba_registered;		/* [K] */
	u_int ba_closed;		/* [d,a] */
	u_int ba_inflight;		/* [d] */
	uint64_t ba_bytes;		/* [d] */
};

/* The saved callback remains valid after the request lock is released. */
struct bufq_kick {
	void (*bk_run)(void *);
	void *bk_cookie;
};

#define BUFQ_PROMOTE_NONE	0
#define BUFQ_PROMOTE_QUEUED	1
#define BUFQ_PROMOTE_SELECTED	2
#define BUFQ_PROMOTE_SUBMITTED	3
#define BUFQ_PROMOTE_ACTIVE	4

/*
 * The queue and device mutexes protect b_qstate. The buffer stays valid
 * from submission through completion.
 */
#define BUFQ_Q_QUEUED		0x01
#define BUFQ_Q_ADMITTED		0x02
#define BUFQ_Q_PERMIT		0x04
#define BUFQ_Q_PROMOTED		0x10

/*
 * Locks used to protect struct members in struct bufq:
 *	I	immutable after attachment
 *	q	bufq_mtx
 *	d	device ba_mtx (before bufq_mtx)
 *	K	kernel lock
 *	a	atomic operations
 */
struct bufq {
	SLIST_ENTRY(bufq)	 bufq_entries;
	struct mutex	 	 bufq_mtx;
	void			*bufq_data;
	u_int			 bufq_outstanding;
	u_int			 bufq_hi;
	u_int			 bufq_low;
	int			 bufq_waiting;
	int			 bufq_stop;
	/* [q] queue closed to new requests */
	int			 bufq_closed;
	/* [q] enqueuers waiting for the queue to restart */
	int			 bufq_qwaiters;
	/* [q] */
	u_int			 bufq_pageio_hi, bufq_pageio_low;
	/* [q] independent of buffer-cache KVA */
	u_int			 bufq_pageio_waiting;
	u_int			 bufq_pageio_outstanding;	/* [q] */
	/* [I] immutable shared KVA budget */
	struct bufq		*bufq_legacy;
	/* [a] atomic, non-PAGEIO only */
	u_int			 bufq_legacy_count;
	/* [q] enqueue sequence */
	uint64_t		 bufq_queued;
	/* immutable after attachment */
	struct bufq_admission	*bufq_admission;		/* [I] */
	SLIST_ENTRY(bufq)	 bufq_admission_entry;		/* [K] */
	int			 (*bufq_kick_hold)(void *);	/* [I] */
	void			 (*bufq_kick_run)(void *);	/* [I] */
	void			 *bufq_kick_cookie;		/* [I] */
	int			 bufq_type;
	const struct bufq_impl	*bufq_impl;
};

int		 bufq_init(struct bufq *, int);
void		 bufq_destroy(struct bufq *);

void		 bufq_queue(struct bufq *, struct buf *);
int		 bufq_queue_checked(struct bufq *, struct buf *);
int		 bufq_queue_admitted(struct bufq *, struct buf *);
void		 bufq_close(struct bufq *);
void		 bufq_shutdown(struct bufq *);
void		 bufq_legacy_share(struct bufq *, struct bufq *);
void		 bufq_pageio_depth(struct bufq *, u_int);
void		 bufq_pageio_wait(struct bufq *);
struct buf	*bufq_dequeue(struct bufq *);
struct buf	*bufq_dequeue_ready(struct bufq *);
int		 bufq_runnable(struct bufq *);
int		 bufq_peek(struct bufq *);
int		 bufq_iopending(struct bufq *);
void		 bufq_drain(struct bufq *);
int		 bufq_promote(struct bufq *, struct buf *);
int		 bufq_kick_prepare(struct bufq *, struct bufq_kick *);
void		 bufq_kick_run(struct bufq_kick *);
int		 bio_promote_prepare(struct buf *, struct bufq_kick *);
void		 buf_promote_vnode(struct vnode *);
void		 bufq_admission_init(struct bufq_admission *);
void		 bufq_admission_close(struct bufq_admission *);
void		 bufq_admission_destroy(struct bufq_admission *);
void		 bufq_admission_attach(struct bufq *, struct bufq_admission *,
		    int (*)(void *), void (*)(void *), void *);
void		 bufq_wb_submit(struct bufq *, struct buf *);

void		 bufq_wait(struct bufq *);
void		 bufq_done(struct bufq *, struct buf *);
void		 bufq_quiesce(void);
void		 bufq_restart(void);
/*
 * The drain callback runs in process context after all queues drain. Thaw
 * completes before any queue reopens. Registration and callback arguments
 * stay valid between drain and thaw. A hook must be zeroed before
 * registration. Callbacks may sleep. They cannot change the hook list or
 * destroy a queue.
 */
/*
 * Locks used to protect struct members in struct bufq_drainhook:
 *	r	bufqs_mtx
 */
struct bufq_drainhook {
	SLIST_ENTRY(bufq_drainhook) bdh_entry;	/* [r] */
	void	(*bdh_drain)(void *);
	void	(*bdh_thaw)(void *);
	void	 *bdh_cookie;
	u_int	 bdh_registered;		/* [r] */
};
void	bufq_drainhook_register(struct bufq_drainhook *,
	    void (*)(void *), void (*)(void *), void *);
void	bufq_drainhook_unregister(struct bufq_drainhook *);

/* fifo */
TAILQ_HEAD(bufq_lane_head, buf);
SIMPLEQ_HEAD(bufq_fifo_head, buf);
struct bufq_fifo {
	SIMPLEQ_ENTRY(buf)	bqf_entries;
};

/* nscan */
SIMPLEQ_HEAD(bufq_nscan_head, buf);
struct bufq_nscan {
	SIMPLEQ_ENTRY(buf)	bqf_entries;
};

/* bufq link in struct buf */
union bufq_data {
	TAILQ_ENTRY(buf)	bufq_data_lane;
	struct bufq_fifo	bufq_data_fifo;
	struct bufq_nscan	bufq_data_nscan;
};

/*
 * The buffer header describes an I/O operation in the kernel.
 * bufcache_mtx protects b_freelist membership even while the buffer is busy.
 * A claimed, dequeued header may lend the links to an active I/O queue.
 */
/*
 * Locks used to protect struct members in struct buf:
 *	a	atomic access
 *	B	thread holding the busy buffer, then its I/O completion
 *	I	fixed from submission through completion
 *	c	bufcache_mtx
 *	v	b_vp->v_buf_mtx
 *	p	b_pgmtx
 *	q	bufq_mtx
 */
struct buf {
	RBT_ENTRY(buf) b_rbbufs;	/* vnode "hash" tree */
	/* [c] link on the list of buffer headers */
	struct buf_link b_list;
	struct buf_link b_vnbufs;	/* [v] link on the vnode buffer list */
	TAILQ_ENTRY(buf) b_freelist;	/* cache or active I/O queue link */
	struct  proc *b_proc;		/* Associated proc; NULL if kernel. */
	/* Buffer claimant or I/O completion, as described below. */
	volatile unsigned long	b_flags;
	/* [c] buffer claim and cache temperature */
	u_int	b_cflags;
	/* [v] membership on the vnode buffer list */
	int	b_vlist;
	long	b_bufsize;		/* Allocated buffer size. */
	long	b_bcount;		/* Valid bytes in buffer. */
	size_t	b_resid;		/* Remaining I/O. */
	int	b_error;		/* Errno value. */
	/* Transfer failed. Set by the claimant or completion. */
	u_int	b_wb_error;		/* [B] */
	dev_t	b_dev;			/* Device associated with buffer. */
	caddr_t	b_data;			/* associated data */
	void	*b_saveaddr;		/* Original b_data for physio. */

	union	bufq_data b_bufq;
	struct	bufq	  *b_bq;	/* What bufq this buf is on */
	/* [a] Atomic. Set when the request becomes urgent. */
	u_int	b_io_urgent;
	/* Atomic. The transport has received the request. */
	u_int	b_io_submit;		/* [a] */
	/* [a] Atomic. Request has reached the hardware. */
	u_int	b_io_hw;
	u_int	b_qstate, b_qclass;	/* [q] Queue state and write class. */
	/* Enqueue sequence and length, fixed after insertion. */
	uint64_t b_qseq, b_qbytes;	/* [I] */

	/*
	 * Cache pages are built privately. The buffer claim protects the
	 * completed object. Cluster children share the claimed master until
	 * its callback splits the objects and completes the children.
	 */
	struct uvm_object *b_pobj;
	/*
	 * Cache buffers contain their own VM object and mapping-list links.
	 * B_PAGEIO buffers use an external object and never join that list.
	 * The flag stays fixed until completion and selects the union member.
	 */
	union {
		struct {
			struct uvm_object bc_uobj;
			TAILQ_ENTRY(buf) bc_valist;
		} b_cache;
#ifdef UPC
		struct {
			struct vnode *bp_devvp;
			struct bio_provider *bp_provider;
			struct bufq *bp_queue;
			struct vm_page *const *bp_pages;
			size_t bp_offset;
			int bp_npages;
			u_int bp_mpsafe;
		} b_pageio;
#endif
	} b_un;
	off_t	b_poffs;		/* Offset within object */

	daddr_t	b_lblkno;		/* Logical block number. */
	daddr_t	b_blkno;		/* Underlying physical block number. */
					/* Function to call upon completion.
					 * Will be called at splbio(). */
	void	(*b_iodone)(struct buf *);
	struct	vnode *b_vp;		/* Device vnode. */
	/*
	 * Set when the cache allocates the buffer or before private PAGEIO
	 * submission.
	 */
	struct mutex b_pgmtx;
	u_int	b_pgstate;		/* [p] BIO_PG_* state. */
	/* Original header for prepared waits and async submission. */
	struct buf *b_ioorigin;		/* [B] */
	/* Sync error argument or async submitter's completion record. */
	void	*b_iocookie;		/* [B] */
	/* [p] With B_SYNCARMED, biowait calls this function on error. */
	void	(*b_syncerror)(void *);
	/*
	 * Only the original cache header refers to this request. A copy of
	 * b_ioorigin must never be dereferenced here.
	 */
	struct bio_provider_request *b_ioreq;	/* [B] */
	struct bio_child *b_iochild;	/* [B] original private child only */
	int	b_dirtyoff;		/* Offset in buffer of dirty region. */
	int	b_dirtyend;		/* Offset of end of dirty region. */
	int	b_validoff;		/* Offset in buffer of valid region. */
	int	b_validend;		/* Offset of end of valid region. */
	/*
	 * sd records the translated block, sector count and CDB length
	 * before queuing an MP request. They remain fixed through
	 * completion.
	 */
	/* [I] physical block number in device sectors */
	u_int64_t b_rawblkno;
	/* [I] Transfer length in device sectors. */
	u_int32_t b_rawnblks;
	u_int	b_rawcmdlen;		/* [I] Selected read/write CDB size. */
};

#define b_uobj		b_un.b_cache.bc_uobj
#define b_valist	b_un.b_cache.bc_valist
#ifdef UPC
#define b_devvp		b_un.b_pageio.bp_devvp
#define b_pgprovider	b_un.b_pageio.bp_provider
#define b_pgqueue	b_un.b_pageio.bp_queue
#define b_pgpages	b_un.b_pageio.bp_pages
#define b_pgoffset	b_un.b_pageio.bp_offset
#define b_pgnpages	b_un.b_pageio.bp_npages
#define b_pg_mpsafe	b_un.b_pageio.bp_mpsafe
#endif

TAILQ_HEAD(bufqueue, buf);

struct bufcache {
	int64_t hotbufpages;
	int64_t warmbufpages;
	int64_t cachepages;
	struct bufqueue hotqueue;
	struct bufqueue coldqueue;
	struct bufqueue warmqueue;
};

/*
 * The caller may change b_flags until strategy takes the buffer. During I/O
 * the caller keeps its claim, but only the I/O path changes the flags.
 * Callbacks that require the kernel lock still take it. Cache-queue flags
 * change only while the buffer is off the cache queue. bufcache_mtx
 * synchronizes the next claim. Reads before the claim are hints. b_cflags
 * records the claim and cache temperature. B_SCANNED, B_WARM and B_COLD
 * describe old traces.
 */
#define	B_WRITE		0x00000000	/* Write buffer (pseudo flag). */
#define	B_AGE		0x00000001	/* Move to age queue when I/O done. */
#define	B_NEEDCOMMIT	0x00000002	/* Needs committing to stable storage */
#define	B_ASYNC		0x00000004	/* Start I/O, do not wait. */
#define	B_BAD		0x00000008	/* Bad block revectoring in progress. */
#define	B_BUSY		0x00000010	/* I/O in progress. */
#define	B_CACHE		0x00000020	/* Bread found us in the cache. */
#define	B_CALL		0x00000040	/* Call b_iodone from biodone. */
#define	B_DELWRI	0x00000080	/* Delay I/O until buffer reused. */
#define	B_DONE		0x00000100	/* I/O completed. */
#define	B_EINTR		0x00000200	/* I/O was interrupted */
#define	B_ERROR		0x00000400	/* I/O error occurred. */
#define	B_INVAL		0x00000800	/* Does not contain valid info. */
#define	B_NOCACHE	0x00001000	/* Do not cache block after use. */
#define	B_PHYS		0x00002000	/* I/O to user memory. */
#define	B_RAW		0x00004000	/* Set by physio for raw transfers. */
#define	B_READ		0x00008000	/* Read buffer. */
#define	B_SUBMIT	0x00010000	/* async completion record attached */
#define	B_WRITEINPROG	0x00020000	/* Write in progress. */
#define	B_XXX		0x00040000	/* Debugging flag. */
#define	B_DEFERRED	0x00080000	/* Skipped over for cleaning */
/* Historical trace bit (no longer emitted). */
#define	B_SCANNED	0x00100000
#define	B_PDAEMON	0x00200000	/* I/O started by pagedaemon */
#define	B_RELEASED	0x00400000	/* free this buffer after its kvm */
/* Reserved historical trace encodings (cache heat lives in b_cflags). */
#define	B_WARM		0x00800000
#define	B_COLD		0x01000000
#define	B_BC		0x02000000	/* buffer is managed by the cache */
/* caller releases the borrowed object pages */
#define	B_PAGEIO	0x04000000
#define	B_PGREADY	0x08000000	/* page I/O prepared for submission */
#define	B_SYNCWAIT	0x10000000	/* caller enters biowait immediately */
#define	B_SYNCARMED	0x20000000	/* provider may report completion */
#define	B_BACKGROUND	0x80000000UL	/* Explicit voluntary writeback. */

/*
 * B_BACKGROUND selects the background class on BUFQ_LANE queues. B_ASYNC
 * alone does not select it. The bit stays set through completion and is
 * cleared on header reuse. Normal writes, fsync children and reclaim leave
 * it clear.
 */

/*
 * These bits are separate from b_flags. B_PAGEIO gives the driver exclusive
 * access to the flags. B_SYNCWAIT uses private completion state. Its mutex
 * returns the header to the waiting claimant. The completing thread cannot
 * access it afterward. B_SYNCARMED lets a supported provider signal that
 * completion.
 */
#define BIO_PG_SUBMIT	0x01	/* submitter still borrows header */
#define BIO_PG_DONE	0x02	/* physical result available */
#define BIO_PG_NOTIFIED	0x04	/* synchronous notifier has no more accesses */
/* private result, waiter finishes cache processing */
#define BIO_SYNC_SUCCESS	0x08
/* kernel-locked completion finished cache processing */
#define BIO_SYNC_SETTLED	0x10
/* original waiter registered under b_pgmtx */
#define BIO_SYNC_WAITING	0x20

/* Claim, wait and heat use bufcache_mtx, separately from b_flags. */
#define BUF_CLAIMED	0x01
#define BUF_WANTED	0x02
#define BUF_WARM	0x04	/* on, or previously on, the warm queue */
#define BUF_COLD	0x08	/* on the cold queue */

#define	B_BITS	"\20\001AGE\002NEEDCOMMIT\003ASYNC\004BAD\005BUSY" \
    "\006CACHE\007CALL\010DELWRI\011DONE\012EINTR\013ERROR" \
    "\014INVAL\015NOCACHE\016PHYS\017RAW\020READ" \
    "\021SUBMIT\022WRITEINPROG\023XXX(FORMAT)\024DEFERRED" \
    "\025SCANNED\026DAEMON\027RELEASED\030WARM\031COLD\032BC\033PAGEIO" \
    "\034PGREADY\035SYNCWAIT\036SYNCARMED\040BACKGROUND"

/*
 * Zero out the buffer's data area.
 */
#define	clrbuf(bp) {							\
	bzero((bp)->b_data, (bp)->b_bcount);				\
	(bp)->b_resid = 0;						\
}

/* Flags to low-level allocation routines. */
#define B_CLRBUF	0x01	/* Request allocated buffer be cleared. */
#define B_SYNC		0x02	/* Do all allocations synchronously. */

struct cluster_info {
	daddr_t	ci_lastr;	/* last read (read-ahead) */
	daddr_t	ci_lastw;	/* last write (write cluster) */
	daddr_t	ci_cstart;	/* start block of cluster */
	daddr_t	ci_lasta;	/* last allocation */
	int	ci_clen; 	/* length of current cluster */
	int	ci_ralen;	/* Read-ahead length */
	daddr_t	ci_maxra;	/* last readahead block */
};

#ifdef _KERNEL
__BEGIN_DECLS
/* Kva slots (of size MAXPHYS) reserved for syncer and cleaner. */
#define RESERVE_SLOTS 4
/* Buffer cache pages reserved for syncer and cleaner. */
#define RESERVE_PAGES (RESERVE_SLOTS * MAXPHYS / PAGE_SIZE)
/* Minimum size of the buffer cache, in pages. */
#define BCACHE_MIN (RESERVE_PAGES * 2)

extern struct proc *cleanerproc;
extern long bufpages;		/* Max number of pages for buffers' data */
extern struct pool bufpool;
extern struct mutex bufcache_mtx;	/* outer mutex for KVA selection */

/* Per-vnode membership is independent of flags changed by a claimant. */
#define BUF_VLIST_NONE	0
#define BUF_VLIST_CLEAN	1
#define BUF_VLIST_DIRTY	2
#define BUF_VLIST_ALL	4
#define BUF_VWAIT_SKIPMETA	0x01
#define BUF_VWAIT_BUSY		0x02
#define BUF_VWAIT_NOCOMMIT	0x04
struct buf_walk {
	struct buf_link bw_marker;
	struct vnode *bw_vp;
	u_int bw_left;		/* private real-header batch budget */
};
int	buf_vlist_empty(struct vnode *, int);
void	buf_walk_init(struct buf_walk *, struct vnode *, int);
int	buf_walk_next(struct buf_walk *, struct buf **);
void	buf_walk_pause(struct buf_walk *);
void	buf_walk_done(struct buf_walk *);
int	buf_vlist_wait(struct vnode *, int, int, int, uint64_t, int *);

/*
 * The claim keeps the header associated with its vnode through cached write
 * submission. bwrite and bdwrite accept callers without the kernel lock.
 * Generic bawrite uses the vnode lock. Custom callbacks use the kernel
 * lock. Locks held on entry stay held. Strategy and queue pressure may
 * sleep. A registered provider keeps the device and mount policy valid
 * through completion.
 */
void	bawrite(struct buf *);
/* Voluntary writeback only (pressure and synchronous drains use bawrite). */
void	bawrite_background(struct buf *);
void	bdwrite(struct buf *);
void	biodone(struct buf *);
int	biowait(struct buf *);
void	bio_read_submit(struct buf *, daddr_t, int);
int bread(struct vnode *, daddr_t, int, struct buf **);
int breadn(struct vnode *, daddr_t, int, daddr_t *, int *, int,
    struct buf **);
void	brelse(struct buf *);
void	bufinit(void);
void	buf_dirty(struct buf *);
void    buf_undirty(struct buf *);
void	buf_adjcnt(struct buf *, long);
int	bwrite(struct buf *);
int	bwrite_report(struct buf *, int *);
struct buf *getblk(struct vnode *, daddr_t, int, int, uint64_t);
struct buf *geteblk(size_t);
int	buf_incore(struct vnode *, daddr_t);
/*
 * A clean, mapped buffer requires no wait for a buffer or KVA. Tracing may
 * take the kernel lock.
 */
/*
 * The caller holds a vnode reference. A miss returns NULL. On a hit the
 * caller releases the busy, claimed buffer with brelse.
 */
struct buf *buf_getclean(struct vnode *, daddr_t, int);
int	buf_busy(struct buf *);
/* Return a claimed/dequeued dirty header. The busy count is only a hint. */
struct buf *buf_syncscan(int *);
struct buf *buf_shutdownscan(int *);
int	buf_readready(struct buf *);
void	buf_unclaim(struct buf *);
int	buf_unclaim_locked(struct buf *);

/*
 * Updating the I/O counters requires no kernel lock. The caller keeps the
 * objects referenced.
 */
void	bio_read_start(void);
void	bio_write_start(void);
void	bio_pending_write(int);
/*
 * The caller keeps the mount alive and protects the fields other than the
 * I/O counters.
 */
void	bio_statfs(struct statfs *, const struct statfs *);
void	bio_mountstats(struct statfs *, const struct statfs *);

/*
 * bufcache functions
 */
struct bcachestats;
void	bufcache_stats(struct bcachestats *);
int64_t	bufcache_numbufs(void);
void	bufcache_countpages(int64_t);
void	bufcache_kva_wakeup(int64_t);
/*
 * The original buffer stays claimed. Entry requires neither the kernel lock
 * nor a raised IPL.
 */
void	bufcache_take(struct buf *);

/*
 * Claim a header before mapping it. buf_acquire sets B_BUSY and takes the
 * kernel lock for mappings that require it. buf_acquire_nomap needs the
 * kernel lock and IPL_BIO. buf_map can reuse an idle mapping or reserve and
 * map a new slot, and may sleep. buf_map_mpsafe checks the particular
 * mapping. A new unlocked mapping needs MD support and a private page object.
 * Keep any kernel lock held on entry. buf_release requires bufcache_mtx and
 * releases both the mapping and the buffer. buf_unclaim releases a buffer
 * whose B_BUSY flag is already clear. The inner KVA mutex is private.
 */
void	buf_mem_init(vsize_t);
/*
 * The original buffer is claimed and off the free queue. At IPL_NONE,
 * buf_acquire takes the kernel lock if the mapping requires it.
 */
void	buf_acquire(struct buf *);
void	buf_acquire_nomap(struct buf *);
/* Internal no-map acquisition (original claim and bufcache_mtx held). */
void	buf_acquire_nomap_locked(struct buf *);
void	buf_map(struct buf *);
int	buf_map_mpsafe(struct buf *);
void	buf_release(struct buf *);
void	buf_kva_wakeup(void);
int64_t	buf_kva_avail(void);
void	buf_kva_stats(struct bcachestats *);
int	buf_dealloc_mem(struct buf *);
void	buf_fix_mapping(struct buf *, vsize_t);
void	buf_alloc_pages(struct buf *, vsize_t);
void	buf_free_pages(struct buf *);

void	minphys(struct buf *bp);
int	physio(void (*strategy)(struct buf *), dev_t dev, int flags,
	    void (*minphys)(struct buf *), struct uio *uio);
void  brelvp(struct buf *);
void  reassignbuf(struct buf *);
void  bgetvp(struct vnode *, struct buf *);

void  buf_replacevnode(struct buf *, struct vnode *);
void  buf_daemon(void *);
void  buf_replacevnode(struct buf *, struct vnode *);
int bread_cluster(struct vnode *, daddr_t, int, struct buf **);

/*
 * Regular-file I/O uses the caller's mapping of object pages. Prepare the
 * buffer before marking data dirty. Prepare a zeroed header once, then submit
 * it or cancel it. After submission the caller keeps the pages, mapping,
 * storage exclusion and vnode references through completion. Submission
 * allocates nothing and may complete inline. Preparing a request does not pin
 * storage or grant write access to the mapped page.
 */
int	bio_pageio_prepare(struct buf *, struct vnode *, struct vnode *,
	    struct uvm_object *, voff_t, daddr_t, void *, size_t);
int	bio_pageio_cancel(struct buf *);
int	bio_pageio_submit_mp(struct buf *, int, void (*)(struct buf *));
/* Optional MP write callback. Other submissions clear this flag. */
int	bio_pageio_submit_background(struct buf *, void (*)(struct buf *));
int	bio_pageio_wait(struct buf *);
int	bio_pageio_mpsafe(struct buf *);
void	bio_pageio_done(struct buf *);
int	bio_pageio_result(struct buf *);
void	bio_pageio_complete(struct buf *, int);
/*
 * The caller prepares the original claimed cache header before strategy and
 * calls biowait immediately afterward, before allocating or waiting for
 * unrelated I/O. Preparation and arming require no kernel lock. Unsupported
 * requests can be rejected before the claim is checked. The private
 * completion state wakes the waiter. Error handling takes the kernel lock.
 * Counters use separate synchronization. Copied headers cannot participate.
 * Only a supported provider can arm a request before submitting it to
 * hardware.
 */
int	bio_sync_prepare(struct buf *);
int	bio_sync_arm(struct buf *);
int	bio_sync_mpsafe(struct buf *);
void	bio_sync_done(struct buf *, size_t);
void	bio_sync_error(struct buf *, void (*)(void *), void *);
/*
 * The mount retains the backend methods, cookie and device vnode until new
 * I/O is blocked, current users finish and the provider unbinds. enter can
 * change backend fields only after taking a device reference. On failure it
 * leaves the fields unchanged and drops the reference. enter cannot submit
 * or complete I/O. The core cannot fail once enter succeeds. enter and
 * leave cannot sleep. leave can run at IPL_BIO. submit may complete inline.
 * After completion the core calls leave on the backend that supplied the
 * cookie, without accessing the old header.
 */

/*
 * Submission requires the original, claimed, fully mapped metadata buffer.
 * The caller pins a VREG vnode. For a mounted VBLK, it takes a counted
 * mount reference while the registration is protected. Failure restores
 * tentative fields and drops references. On success the device and mount
 * references span completion. Bind and unbind run under the kernel lock
 * after new I/O is blocked and active users drain. The caller serializes
 * registration and keeps I/O blocked while bind sleeps starting the worker.
 * The backend must support its own concurrent operations.
 */
int	bio_provider_prepare(struct buf *);
void	bio_provider_submit(struct buf *);
int	bio_provider_mpsafe(struct buf *);
void	*bio_provider_cookie(struct buf *);
void	bio_provider_queue(struct buf *, struct bufq *);
void	bio_provider_done(struct buf *, int, size_t);

/*
 * The mount keeps the device vnode referenced until unbind. The provider
 * descriptor and cookie are kernel-private and fixed until bpo_release.
 * enter and leave cannot sleep. A successful reference lasts through
 * completion. release, sync and bdo_get require the kernel lock and may
 * sleep. bdo_caps requires the kernel lock and a stable vnode and cannot
 * sleep. ready is a hint. submit may complete inline and cannot access the
 * request afterward.
 */
/* immutable leaf (no nested VFS/user I/O) */
#define BIO_CAP_DIRECT		0x01
/* bounded hardware dependency with a provider reference */
#define BIO_CAP_ACYCLIC	0x08
#define BIO_CAP_NOVFS	(BIO_CAP_DIRECT | BIO_CAP_ACYCLIC)
/* every actual data map accepts pages */
#define BIO_CAP_UNMAPPED		0x02
#define BIO_CAP_PAGEIO		0x04	/* PAGEIO submission and completion */
/*
 * Member access for provider descriptors and callback vectors:
 *	I	immutable while the provider is referenced
 */
struct bio_provider_ops {
	int	(*bpo_enter)(void *, struct buf *);	/* [I] */
	void	(*bpo_leave)(void *);			/* [I] */
	void	(*bpo_submit)(struct buf *);		/* [I] */
	void	(*bpo_release)(void *);			/* [I] */
	int	(*bpo_ready)(void *);			/* [I] */
	/* [I] required for PAGEIO */
	int	(*bpo_sync)(void *);
};
struct bio_provider {
	const struct bio_provider_ops *bp_ops;	/* [I] */
	void	*bp_cookie;			/* [I] */
	struct vnode *bp_devvp;			/* [I] */
	dev_t	bp_dev;				/* [I] */
	u_int	bp_id;				/* [I] */
	u_int	bp_caps;			/* [I] */
};
#ifdef UPC
/* Vnode PAGEIO callbacks may be used independently of MP provider support. */
#define BIO_DEVICE_PAGEIO	0x01
#endif
/*
 * Shutdown samples existing device work while holding the kernel lock and a
 * vnode reference. The query cannot sleep or retain a device pointer.
 */
int	bio_device_iopending(struct vnode *);
struct bio_device_ops {
	int	(*bdo_iopending)(struct vnode *);	/* (Immutable.) */
	struct bio_provider *(*bdo_get)(struct vnode *);	/* [I] */
	u_int	(*bdo_caps)(struct vnode *);			/* [I] */
#ifdef UPC
	u_int	(*bdo_openings)(struct vnode *);		/* [I] */
	u_int	bdo_flags;					/* [I] */
	/*
	 * The caller holds the kernel lock while walking the device chain.
	 * The walk cannot sleep or retain a device pointer.
	 */
	int	(*bdo_throttle)(struct vnode *);		/* [I] */
	void	(*bdo_minphys)(struct buf *);			/* [I] */
#endif
};
/*
 * A private physical child retains its device context until completion.
 * The caller keeps the vnode and this storage until the callback returns.
 * prepare cannot sleep (submit may wait for device queue space). No caller
 * may access the child after submit returns or after its callback runs.
 * A prepared child that has not been submitted must be cancelled.
 */
/*
 * Locks used to protect struct members in struct bio_child:
 *	I	fixed from prepare through completion
 *	p	bc_bp->b_pgmtx while submitted
 *	B	preparing thread, then the single finishing callback
 */
struct bio_child {
	struct buf *bc_bp;			/* [I] */
	const struct bio_provider_ops *bc_ops;	/* [I] */
	void *bc_cookie;			/* [I] */
	struct bufq *bc_queue;			/* [p] */
	void (*bc_callback)(struct buf *);	/* [I] */
	size_t bc_length;			/* [I] */
	size_t bc_resid;			/* [p] */
	int bc_error;				/* [p] */
	u_int bc_active;			/* [B] */
	u_int bc_submitting;			/* [p] */
	u_int bc_done;				/* [p] */
};
struct bio_provider *bio_child_get(struct vnode *);
void	bio_child_put(struct bio_provider *);
int	bio_child_prepare(struct bio_child *, struct bio_provider *,
	    struct buf *);
void	bio_child_cancel(struct bio_child *);
void	bio_child_submit(struct bio_child *);
int	bio_child_mpsafe(struct buf *);
void	bio_child_done(struct buf *, int, size_t);

struct mount;
int	bio_provider_bind(struct mount *, struct vnode *);
void	bio_provider_unbind(struct mount *);
int	bio_provider_ready(struct bio_provider *);
int	bio_provider_sync(struct bio_provider *);
int	bio_provider_matches(struct bio_provider *, struct vnode *);
int	bio_provider_pageio(struct bio_provider *);
#ifdef UPC
int	bio_pageio_callback(struct vnode *);
int	bio_throttle_eligible(struct vnode *);
int	bio_pageio_prepare_provider(struct buf *, struct vnode *,
    struct bio_provider *, struct uvm_object *, voff_t, daddr_t,
    void *, size_t);
/*
 * The kernel lock protects the check for a hardware device with no backing
 * vnode. DMA and MP capabilities are checked separately.
 */
int	bio_pageio_pool_eligible(struct vnode *);
size_t	bio_pageio_maxsize(struct vnode *, size_t);
/*
 * Shared SCSI queues hold software requests until hardware slots become
 * available.
 */
#define BIO_WB_SHARED		(1U << 31)
#define BIO_WB_OPENINGS(q)	((q) & ~BIO_WB_SHARED)
u_int	bio_writebehind_openings(struct vnode *);
int	bio_pageio_unmapped(struct vnode *);
int	bio_pageio_provider_unmapped(struct bio_provider *);
int	bio_pageio_prepare_pages(struct buf *, struct vnode *, struct vnode *,
	    struct uvm_object *, voff_t, daddr_t, struct vm_page *const *,
	    int, size_t, size_t);
int	bio_pageio_prepare_provider_pages(struct buf *, struct vnode *,
	    struct bio_provider *, struct uvm_object *, voff_t, daddr_t,
	    struct vm_page *const *, int, size_t, size_t);
#endif

__END_DECLS
#endif /* _KERNEL */
#endif /* !_SYS_BUF_H_ */
