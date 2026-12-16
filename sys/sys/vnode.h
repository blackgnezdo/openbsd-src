/*	$OpenBSD: vnode.h,v 1.182 2026/11/14 22:28:44 kirill Exp $	*/
/*	$NetBSD: vnode.h,v 1.38 1996/02/29 20:59:05 cgd Exp $	*/

/*
 * Copyright (c) 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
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
 *	@(#)vnode.h	8.11 (Berkeley) 11/21/94
 */

#ifndef _SYS_VNODE_H_
#define _SYS_VNODE_H_

#include <sys/buf.h>
#include <sys/types.h>
#include <sys/event.h>
#include <sys/mutex.h>
#include <sys/namecache_smr.h>
#include <sys/queue.h>
#include <sys/tree.h>
#ifdef UPC
#include <sys/percpu.h>
#include <sys/rwlock.h>
#endif

/*
 * The vnode is the focus of all file activity in UNIX.  There is a
 * unique vnode allocated for each active file, each current directory,
 * each mounted-on file, text file, and the root.
 */

/*
 * Vnode types.  VNON means no type.
 */
enum vtype	{ VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO, VBAD };

#define	VTYPE_NAMES \
    "VNON", "VREG", "VDIR", "VBLK", "VCHR", "VLNK", "VSOCK", "VFIFO", "VBAD"

/*
 * Vnode tag types.
 * These are for the benefit of external programs only (e.g., pstat)
 * and should NEVER be inspected by the kernel.
 *
 * Note that v_tag is actually used to tell MFS from FFS, and EXT2FS from
 * the rest, so don't believe the above comment!
 */
enum vtagtype	{
	VT_NON, VT_UFS, VT_NFS, VT_MFS, VT_MSDOSFS,
	VT_PORTAL, VT_PROCFS, VT_AFS, VT_ISOFS, VT_ADOSFS,
	VT_EXT2FS, VT_VFS, VT_NTFS, VT_UDF, VT_FUSEFS, VT_TMPFS,
	VT_HAMMER2,
};

#define	VTAG_NAMES \
    "NON", "UFS", "NFS", "MFS", "MSDOSFS",			\
    "unused", "unused", "unused", "ISOFS", "unused",		\
    "EXT2FS", "VFS", "NTFS", "UDF", "FUSEFS", "TMPFS",		\
    "HAMMER2"

/*
 * Each underlying filesystem allocates its own private area and hangs
 * it from v_data.  If non-null, this area is freed in getnewvnode().
 */
LIST_HEAD(buflists, buf_link);

RBT_HEAD(buf_rb_bufs, buf);

struct namecache;
RBT_HEAD(namecache_rb_cache, namecache);

/*
 * Locks used to protect struct members in struct vnode:
 *	a	atomic
 *	F	vnode home free-list mutex
 *	V	vnode_mtx
 *	S	syncer wheel mutex
 *	I	v_interlock
 *	L	v_buf_mtx
 *	O	v_output_mtx
 *
 *	K	kernel lock
 *	N	parent namecache shard mutex (SMR readers may bypass it)
 *	T	v_cache_dst_mtx
 *	D	dirty_pages_mtx (SMR readers may bypass it)
 *	J	writeback_jobs_mtx
 *	W	v_iolock writer. v_ioproc may be sampled.
 *
 * Take the free-list or wheel mutex before v_interlock. Dirty state
 * changes take v_buf_mtx before the wheel mutex. Event attach and detach
 * take ve_mtx under v_interlock, without calling filters. Drop v_interlock
 * before locking another list or vnode, calling a filesystem, allocating
 * or doing I/O. The interlock protects zero-reference transitions and
 * entry to inactive. Waiters release it atomically when sleeping. Keep
 * the mutex at IPL_BIO across reuse so an earlier waiter can wake. A
 * diagnostic snapshot does not pin the vnode.
 */
struct uvm_vnode;
struct vnode {
	/* [V] Deferred last-reference release. */
	SIMPLEQ_ENTRY(vnode) v_defer_entry;
	struct uvm_vnode *v_uvm;	/* uvm data */
	const struct vops *v_op;	/* vnode operations vector */
	enum	vtype v_type;		/* vnode type */
	enum	vtagtype v_tag;		/* type of underlying data */
	u_int	v_flag;			/* vnode flags (see below) */
	/* [a] pending UFS attributes and read policy */
	u_int v_attrflags;
	/* protects vnode lifetime and lock flags */
	struct mutex v_interlock;
	u_int	v_lflag;		/* [I] entire lock-flag word */
	/* atomic RMW (zero transitions use [I]) */
	u_int v_usecount;
	u_int   v_uvcount;		/* unveil references */
	/* [K] configured quota-file references */
	u_int v_quota_refs;
	volatile u_int v_writecount;	/* atomic RMW even for locked callers */
	/* [K] pending executable-image references */
	u_int v_exec_refs;
	/* [I] source rename excludes mounting */
	u_int v_rename;
	u_int	v_lockcount;		/* [I] pending locks and retained ops */
	u_int v_getcount;		/* [I] provisional lock-request gets */
	/* [I] state to restore on failed vget */
	u_int v_getstate;
	/* [I] inactive callback and storage tails */
	u_int v_inactcount;
#ifdef UPC
	u_int v_ioreaders;
#endif
	struct proc *v_reclaimproc;	/* [I] thread reclaiming vnode data */

	/* [a] bits (free list [F], syncer wheel [S]) */
	u_int v_bioflag;
	/* [a] writeback error and sequence number */
	u_int v_wb_err;
	u_int   v_holdcnt;		/* [a] references (list moves [F,I]) */
	u_int   v_id;			/* atomic capability identifier */
	struct	mount *v_mount;			/* ptr to vfs we are in */
	TAILQ_ENTRY(vnode) v_freelist;	/* [F] vnode freelist */
	TAILQ_ENTRY(vnode) v_mntvnodes;		/* vnodes for mount point */
	struct	buf_rb_bufs v_bufs_tree;/* [bufcache_mtx] lookup of all bufs */
	struct	buflists v_cleanblkhd;	/* [L] clean blocklist head */
	struct	buflists v_dirtyblkhd;	/* [L] dirty blocklist head */
	struct mutex v_buf_mtx;		/* per-vnode buffer membership */
	u_int v_numclean, v_numdirty;	/* [L] buffers excluding cursors */
	u_int v_numscans;		/* [L] active stack cursors */
#ifdef UPC
	u_int v_writeflags;
#endif
	struct mutex v_output_mtx;	/* protects v_numoutput and v_iowait */
	u_int   v_numoutput;		/* [O] writes awaiting completion */
	u_int   v_iowait;		/* [O] threads waiting for output */
	LIST_ENTRY(vnode) v_synclist;	/* [S] syncer wheel membership */
	union {
		struct mount	*vu_mountedhere;/* [I] mounted vfs (VDIR) */
		struct socket	*vu_socket;	/* unix ipc (VSOCK) */
		struct specinfo	*vu_specinfo;	/* device (VCHR, VBLK) */
		struct fifoinfo	*vu_fifoinfo;	/* fifo (VFIFO) */
	} v_un;


	/* VFS namecache */
	struct namecache_rb_cache v_nc_tree;	/* [N] parent cache shard */
	struct namecache_smr_tree v_nc_smr;	/* [N] */
	/*
	 * One sequence number validates the cached permissions, name and
	 * mount.
	 */
	u_long v_fpl_seq;		/* [I] */
	/*
	 * v_interlock protects updates to these fields.  Readers check
	 * v_fpl_seq.
	 */
	u_int v_fpl_writers;		/* [I] */
	u_int v_fpl_valid;		/* [I] */
	/* A directory snapshot records permissions or a mounted root. */
	union {
		struct {
			mode_t fd_mode;
			uid_t fd_uid;
			gid_t fd_gid;
		} fd_directory;
		struct {
			struct vnode *fd_root;
			u_int fd_rootid;
		} fd_mount;
	} v_fpl_data;			/* [I] */
	struct mutex v_cache_dst_mtx;	/* after parent cache shards */
	TAILQ_HEAD(, namecache) v_cache_dst;	/* [T] */

	void	*v_data;			/* private data for fs */
	struct	klist v_klist;			/* identity of poller(s) */
#ifdef UPC
	/* The interlock protects access to optional event state. */
	struct vnode_event *v_event;
	/* The I/O lock is needed before page-cache eligibility is known. */
	struct rwlock v_iolock;
	struct proc *v_ioproc;
	u_int v_backing_file;
	/* Reclaim advances this generation without resetting it on reuse. */
	u_int v_iogen;
	/* Writers advance this sequence without resetting it on reuse. */
	u_long v_ioseq;
	/* Attribute refreshes advance this sequence without resetting on reuse. */
	u_long v_attrseq;
	time_t v_attrexpire;
	/* [a] queue credits and BIO_WB_SHARED */
	u_int v_wbopenings;
	/* [J] File or provider count under writeback_jobs_mtx. */
	u_int v_wbjobs;
	/* [D] SMR pointer to mounted-device accounting. */
	struct uvm_pc_budget *v_dirty_budget;
	u_long v_dirty_waits;		/* [D] cumulative sleeps */
	u_int v_writeback_pages;	/* [a] pages in submitted writeback */
#endif
};
#define	v_mountedhere	v_un.vu_mountedhere
#define	v_socket	v_un.vu_socket
#define	v_specinfo	v_un.vu_specinfo
#define	v_fifoinfo	v_un.vu_fifoinfo
#define v_fpl_mode	v_fpl_data.fd_directory.fd_mode
#define v_fpl_uid	v_fpl_data.fd_directory.fd_uid
#define v_fpl_gid	v_fpl_data.fd_directory.fd_gid
#define v_fpl_root	v_fpl_data.fd_mount.fd_root
#define v_fpl_rootid	v_fpl_data.fd_mount.fd_rootid

#ifdef UPC
#define v_syncer_dirty	v_uvm->u_syncer_dirty
#define v_syncer_retained	v_uvm->u_syncer_retained
#endif

/*
 * Vnode flags.
 */
#define	VROOT		0x0001	/* root of its file system */
#define	VTEXT		0x0002	/* vnode is a pure text prototype */
#define	VSYSTEM		0x0004	/* vnode being used by kernel */
#define	VISTTY		0x0008	/* vnode represents a tty */
#define	VXLOCK		0x0100	/* vnode is locked to change underlying type */
#define	VXWANT		0x0200	/* process is waiting for vnode */
#define	VCLONED		0x0400	/* vnode was cloned */
#define	VALIASED	0x0800	/* vnode has an alias */
#define	VLARVAL		0x1000	/* vnode data not yet set up by higher level */
/* [I] vnode off the free list and reserved for reuse */
#define VRECYCLE	0x0080
/* [I] one unreferenced mount or reclaim walker */
#define VCURSORREF	0x10000U
#define VRECLAIM	0x2000	/* reclaim blocks private-data lookups */
#define	VLOCKSWORK	0x4000	/* FS supports locking discipline */
#define	VCLONE		0x8000	/* vnode is a clone */

/*
 * (v_bioflag) Flags that may be manipulated by interrupt handlers
 */
#define VBIOONSYNCLIST	0x0002	/* Vnode is on syncer worklist */
#define VBIOONFREELIST  0x0004  /* Vnode is on a free list */
#define VBIOERROR	0x0008  /* A write failed */

/*
 * One word holds the UFS flags and cached read policy.  Timestamp consumers
 * claim the pending bits before updating the inode.  There is no second
 * pending flag word in the inode.
 */
#define VATTR_ACCESS	0x00000001U
#define VATTR_CHANGE	0x00000002U
#define VATTR_UPDATE	0x00000004U
/* vnode supports these read attributes */
#define VATTR_READ	0x40000000U
#define VATTR_NOATIME	0x80000000U	/* saved mount policy */

/*
 * Vnode attributes.  A field value of VNOVAL represents a field whose value
 * is unavailable (getattr) or which is not to be changed (setattr).  For
 * the timespec fields, only the tv_nsec member needs to be set to VNOVAL:
 * if tv_nsec != VNOVAL then both tv_sec and tv_nsec are valid.
 */
struct vattr {
	enum vtype	va_type;	/* vnode type (for create) */
	mode_t		va_mode;	/* files access mode and type */
	nlink_t		va_nlink;	/* number of references to file */
	uid_t		va_uid;		/* owner user id */
	gid_t		va_gid;		/* owner group id */
	long		va_fsid;	/* file system id (dev for now) */
	u_quad_t	va_fileid;	/* file id */
	u_quad_t	va_size;	/* file size in bytes */
	long		va_blocksize;	/* blocksize preferred for i/o */
	struct timespec	va_atime;	/* time of last access */
	struct timespec	va_mtime;	/* time of last modification */
	struct timespec	va_ctime;	/* time file changed */
	u_long		va_gen;		/* generation number of file */
	u_long		va_flags;	/* flags defined for file */
	dev_t		va_rdev;	/* device the special file represents */
	u_quad_t	va_bytes;	/* bytes of disk space held by file */
	u_quad_t	va_filerev;	/* file modification number */
	u_int		va_vaflags;	/* operations flags, see below */
	long		va_spare;	/* remain quad aligned */
};

/*
 * Flags for va_vaflags.
 */
#define	VA_UTIMES_NULL		0x01	/* utimes argument was NULL */
#define	VA_EXCLUSIVE		0x02	/* exclusive create request */
#define	VA_UTIMES_CHANGE	0x04	/* ctime should be updated */
/*
 * Flags for ioflag.
 */
#define	IO_UNIT		0x01		/* do I/O as atomic unit */
#define	IO_APPEND	0x02		/* append write to end */
#define	IO_SYNC		0x04		/* do I/O synchronously */
#define	IO_NODELOCKED	0x08		/* underlying node already locked */
#define	IO_NDELAY	0x10		/* FNDELAY flag set in file table */
#define	IO_NOLIMIT	0x20		/* don't enforce limits on i/o */
#define	IO_NOCACHE	0x40		/* don't cache result of this i/o */
#define IO_PAGER_READ	0x2000		/* retained kernel pager destination */
/* kernel directory-header read for checkpath */
#define IO_DIRREAD	0x8000
#define IO_PAGER_WRITE	0x4000		/* retained kernel pager source */
/* completed output prefix, not residual */
#define IO_WBPROGRESS	0x10000
#define IO_VMIO	0x1000			/* vnode pager transfers a VM image */
#define IO_WBERROR	0x800		/* initialized pager error output */

/* Internal UPC call origins.  Never imply that the vnode is locked. */
#define IO_BACKING_FILE	0x80		/* registered backing-file I/O */
#define IO_WRITE_CHUNK	0x100		/* one chunk of a staged write */
#define IO_READ_CONTEXT 0x200		/* initialized private read context */
#define IO_WRITE_CONTEXT 0x400		/* initialized write context */
#ifdef UPC
/* per-file sequential-read hint supplied */
#define IO_READ_HINT	0x20000
#define IO_SEQUENTIAL 0x40000		/* continues the file's previous read */
#endif

/*
 *  Modes.  Some values same as Ixxx entries from inode.h for now.
 */
#define	VSUID	04000		/* set user id on execution */
#define	VSGID	02000		/* set group id on execution */
#define	VSVTX	01000		/* save swapped text even after use */
#define	VREAD	00400		/* read, write, execute permissions */
#define	VWRITE	00200
#define	VEXEC	00100

/*
 * Token indicating no attribute value yet assigned.
 */
#define	VNOVAL	(-1)

#ifdef _KERNEL

#include <sys/atomic.h>
#include <sys/systm.h>

/*
 * v_uvm is set once by CAS and survives vnode reuse. The caller keeps
 * vnode storage valid. The acquire load makes the object and its initialized
 * lock visible without taking an object reference.
 */
static inline struct uvm_vnode *
vnode_uvm(struct vnode *vp)
{
	struct uvm_vnode *uvn = READ_ONCE(vp->v_uvm);

	membar_consumer();
	return uvn;
}

#ifdef UPC
/*
 * The vnode interlock protects the pointer and temporary references. The
 * event mutex protects the list, size and revoke flag. An attached knote
 * keeps this object allocated until its detach callback removes it.
 */
struct vnode_event {
	struct mutex ve_mtx;
	struct klist ve_klist;
	off_t ve_size;
	u_int ve_revoked;
	u_int ve_refs;
};

struct vnode_event *vn_event_alloc(void);
void vn_event_free(struct vnode_event *);
struct vnode_event *vn_event_enter(struct vnode *);
void vn_event_leave(struct vnode *, struct vnode_event *);
struct vnode_event *vn_event_attach(struct vnode *, struct vnode_event *,
    struct knote *, off_t);
void vn_event_detach(struct vnode *, struct knote *);
#endif

/*
 * Updates to the reference count are atomic, including under the kernel
 * lock. An existing reference can be incremented directly. Transitions to
 * or from zero and entry to inactive require v_interlock. Take the
 * free-list mutex before v_interlock when reviving a vnode.
 */
static inline void
vusecount_inc(struct vnode *vp)
{
	u_int refs, actual;

	/* This includes every permitted zero-to-one resurrection. */
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
	refs = READ_ONCE(vp->v_usecount);
	for (;;) {
		if (refs == (u_int)-1)
			panic("vusecount_inc: reference overflow");
		actual = atomic_cas_uint(&vp->v_usecount, refs, refs + 1);
		if (actual == refs)
			return;
		refs = actual;
	}
}

static inline u_int
vusecount_dec(struct vnode *vp)
{
	u_int refs;

	/*
	 * The zero count becomes visible only after the vnode is marked
	 * inactive or closed.
	 */
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
	KASSERT(READ_ONCE(vp->v_usecount) != 0);
	membar_exit_before_atomic();
	refs = atomic_dec_int_nv(&vp->v_usecount);
	if (refs == 0)
		membar_enter_after_atomic();
	return (refs);
}

static inline void
vwritecount_inc(struct vnode *vp)
{
	atomic_inc_int(&vp->v_writecount);
}

static inline void
vwritecount_dec(struct vnode *vp)
{
	KASSERT(READ_ONCE(vp->v_writecount) != 0);
	atomic_dec_int(&vp->v_writecount);
}

/* Called only when setting up or removing the syncer vnode. */
static inline void
vwritecount_set(struct vnode *vp, u_int refs)
{
	WRITE_ONCE(*(u_int *)&vp->v_writecount, refs);
}
RBT_PROTOTYPE(buf_rb_bufs, buf, b_rbbufs, rb_buf_compare);
/*
 * Convert between vnode types and inode formats (since POSIX.1
 * defines mode word of stat structure in terms of inode formats).
 */
extern enum vtype	iftovt_tab[];
extern int		vttoif_tab[];
#define IFTOVT(mode)	(iftovt_tab[((mode) & S_IFMT) >> 12])
#define VTTOIF(indx)	(vttoif_tab[(int)(indx)])
#define MAKEIMODE(indx, mode)	(int)(VTTOIF(indx) | (mode))

/*
 * Flags to various vnode functions.
 */
#define	SKIPSYSTEM	0x0001		/* vflush: skip vnodes marked VSYSTEM */
#define	FORCECLOSE	0x0002		/* vflush: force file closure */
#define	WRITECLOSE	0x0004		/* vflush: only close writeable files */
#define	DOCLOSE		0x0008		/* vclean: close active files */
#define	IGNORECLEAN	0x0010		/* vflush: ignore clean vnodes */
#define	V_SAVE		0x0001		/* vinvalbuf: sync file first */
#define	V_SAVEMETA	0x0002		/* vinvalbuf: leave indirect blocks */

#define REVOKEALL	0x0001		/* vop_revoke: revoke all aliases */


#define VN_KNOTE(vp, b)	vn_knote((vp), (b))
void vn_knote(struct vnode *, long);
#ifdef UPC
void vn_event_notify(struct vnode *, long, off_t);
void vn_event_write(struct vnode *, off_t);
#endif

/*
 * Global vnode data.
 */
extern	struct vnode *rootvnode;	/* root (i.e. "/") vnode */
struct vnode *vfs_rootref(void);
extern	int initialvnodes;		/* XXX number of vnodes to start */
extern	int maxvnodes;			/* XXX number of vnodes to allocate */
extern	int syncdelay;			/* seconds to delay syncing vnodes */
extern	int rushjob;			/* # of slots syncer should run ASAP */
/* The diagnostic read needs no counter lock while v_interlock is held. */
#define vnode_interlock_enter(vp) mtx_enter(&(vp)->v_interlock)
void vrele_defer(struct vnode *);
extern	struct mutex vnode_mtx;
extern void    vhold(struct vnode *);
extern void    vdrop(struct vnode *);
u_int	vbioflag(struct vnode *);
int	vbioerror(struct vnode *);
void	vbioerror_set(struct vnode *, int);
void	vbioerror_clear(struct vnode *);
void	vwb_error_record(struct vnode *, int);
u_int	vwb_error_sample(struct vnode *);
int	vwb_error_check(struct vnode *, u_int);
int	vwb_error_advance(struct vnode *, u_int *);
void	vn_syncer_add_if_absent(struct vnode *, int);
void	vn_syncer_remove_if_clean(struct vnode *);
int	vn_syncer_has_dirty_locked(struct vnode *);
int	vn_syncer_has_dirty(struct vnode *);
#ifdef UPC
void	vn_syncer_dirty_pages(struct vnode *, int);
void	vn_syncer_retained_output(struct vnode *, int);
#endif

/* vnode operations */

/* The filesystem must select a UPC mode and supply its required callbacks. */
#define VNODE_PAGEIO_NONE 0
#define VNODE_PAGEIO_PHYSICAL 1
#define VNODE_PAGEIO_LOGICAL 2
unsigned int vn_pageio_mode(struct vnode *);


/*
 * LOGICAL version 3. PAGEPREPARE may sleep with the vnode locked exclusively,
 * without vmobjlock or a local BUSY page. The cookie identifies the file and a
 * whole logical page until release, across resize and remapping. It needs no
 * extra vnode reference. Preparation changes neither EOF nor cached data.
 * Failure grants no write access but may leave allocated storage.
 *
 * vu_write receives a read-only buffer for the in-file bytes of one page and
 * retains no pointer to it after return. Zero means all supplied bytes were
 * accepted. EAGAIN leaves the write without side effects. Any other error
 * completes a failed transfer. Deferred output must copy the data, retain
 * credentials and be available to vu_sync before success. Durability still
 * requires fsync.
 *
 * Local providers that pass vn_logical_mpsafe() can run vu_write
 * without the kernel lock. All providers run with vmobjlock released
 * and the pages BUSY. The callback may sleep but must avoid vnode,
 * object and teardown locks, locks held by a BUSY-page waiter and
 * waits for work using the same output pool.
 *
 * Filesystems that retain writes provide both vu_sync and vu_discard. Saved
 * data stays readable and retryable until synced or discarded. vu_sync flushes
 * the vnode. vu_discard drops the invalidated range (zero length means through
 * EOF). Both run with the kernel lock, without vmobjlock or a local BUSY
 * dependency. Neither may reenter UPC, take vnode or teardown locks, or wait
 * on the same pool. A worker can sync without the vnode lock.
 *
 * Every LOGICAL mount bounds its caller and worker slots and buffers. Dirty
 * space is reserved before changing data, replacing write access or installing
 * a writable PTE. Wired pages stay charged until write access ends.
 *
 * vu_release runs after failed installation or after all grants, wires and I/O
 * using the cookie end. The caller may hold vmobjlock with the kernel lock
 * released. It cannot sleep, allocate, call a VOP, reenter UPC or take a lock
 * held by a BUSY-page waiter. The operations vector remains fixed and valid
 * until the last cookie is released.
 *
 * resize_begin and resize_commit bracket every size change, including
 * extension. Abort keeps changes already made. The filesystem allocates
 * storage, ensures zeroes for holes and at EOF, and makes metadata durable.
 * The VM zeros the cached tail. Logical vop_pageio is read-only. On success it
 * fills all requested bytes within EOF, including holes. The VM zeros any part
 * of a new page beyond EOF. The callback retains no buffer and cannot wait for
 * the caller's vnode or BUSY pages.
 */
/*
 * Optional writev accepts contiguous pages using the same credential and
 * write authorization. Keep the data and cookies until return. On error the
 * caller retries each page separately. The write lifetime rules above also
 * apply to writev.
 */
#define VNODE_PAGEOUT_OPS_VERSION 3
/*
 * Member access for vnode operation vectors and per-call state below:
 *	I	immutable after initialization
 *	t	private to the calling thread
 */
struct vnode_pageout_ops {
	unsigned int vu_version;	/* [I] */
	int (*vu_write)(void *, const void *, off_t, size_t);	/* [I] */
	/* [I] */
	int (*vu_writev)(void *const *, const void *, off_t, size_t, int);
	void (*vu_release)(void *);	/* [I] */
	int (*vu_sync)(struct vnode *);	/* [I] */
	void (*vu_discard)(struct vnode *, off_t, u_quad_t);	/* [I] */
};

struct vnode_pageprep {
	const struct vnode_pageout_ops *vpp_ops;	/* [t] */
	void *vpp_cookie;		/* [t] */
};
void vn_pageprep_release(struct vnode_pageprep *);
int VOP_PAGEPREPARE_RETAIN(struct vnode *, off_t, size_t, struct ucred *,
    struct vnode_pageprep *);

struct vops {
	int	(*vop_lock)(void *);
	int	(*vop_unlock)(void *);
	int	(*vop_islocked)(void *);
	int	(*vop_abortop)(void *);
	int	(*vop_access)(void *);
	int	(*vop_advlock)(void *);
	int	(*vop_bmap)(void *);
	int	(*vop_bwrite)(void *);
	int	(*vop_close)(void *);
	int	(*vop_create)(void *);
	int	(*vop_fsync)(void *);
	int	(*vop_getattr)(void *);
	int	(*vop_inactive)(void *);
	int	(*vop_ioctl)(void *);
	int	(*vop_link)(void *);
	int	(*vop_lookup)(void *);
	int	(*vop_mknod)(void *);
	int	(*vop_open)(void *);
	int	(*vop_pathconf)(void *);
	int	(*vop_pageio)(void *);		/* [I] */
	int	(*vop_pagemap)(void *);		/* [I] */
	int	(*vop_pageprepare)(void *);	/* [I] */
	unsigned int vop_pageio_mode;		/* [I] */
	const struct vnode_pageout_ops *vop_pageout_ops;	/* [I] */
	int	(*vop_print)(void *);
	int	(*vop_read)(void *);
#ifdef UPC
	int	(*vop_readahead)(void *);	/* [I] */
#endif
	int	(*vop_readdir)(void *);
	int	(*vop_readlink)(void *);
	int	(*vop_reclaim)(void *);
	int	(*vop_remove)(void *);
	int	(*vop_rename)(void *);
	int	(*vop_revoke)(void *);
	int	(*vop_mkdir)(void *);
	int	(*vop_rmdir)(void *);
	int	(*vop_setattr)(void *);
	int	(*vop_strategy)(void *);
	int	(*vop_symlink)(void *);
	int	(*vop_write)(void *);
	u_int	vop_flags;			/* [I] */
#ifdef UPC
	void	(*vop_knote)(struct vnode *, long);	/* [I] */
	int	(*vop_write_begin)(void *);	/* [I] */
	int	(*vop_write_end)(void *);	/* [I] */
#endif
	int	(*vop_kqfilter)(void *);
	/* Commit the mounted file system after dropping the vnode lock. */
	int	(*vop_fsync_commit)(struct mount *);
};

#ifdef UPC
/* getattr accepts VGETATTR_ADMITTED without the kernel lock. */
#define VOP_GETATTR_MPSAFE	0x0001
/* read accepts the retained buffer described below. */
#define VOP_READ_MPSAFE	0x0002
/* write accepts retained chunks and nonfaulting source copies. */
#define VOP_WRITE_MPSAFE	0x0004
/* BEGIN/END accept uw_mpsafe or return EOPNOTSUPP for a locked retry. */
#define VOP_WRITE_STAGE_MPSAFE	0x00080000
/* Page preparation, mapping and I/O use filesystem locking. */
#define VOP_PAGE_MPSAFE		0x4000
/* LOGICAL provider records freshness for MI resident reads. */
#define VOP_READ_CACHED	0x00040000
/* A local logical file has no remote attribute cache to revalidate. */
#define VOP_PAGE_LOCAL		0x00100000

static inline int
vn_logical_mpsafe(const struct vops *ops)
{
	return ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
	    (ops->vop_flags & (VOP_PAGE_LOCAL | VOP_PAGE_MPSAFE)) ==
	    (VOP_PAGE_LOCAL | VOP_PAGE_MPSAFE) &&
	    ops->vop_pageout_ops != NULL &&
	    ops->vop_pageout_ops->vu_sync == NULL;
}
#endif

/* Reclaim callbacks protect the inode and vnode lifetime. */
#define VOP_CLOSE_MPSAFE		0x0008
#define VOP_INACTIVE_MPSAFE	0x1000
#define VOP_RECLAIM_MPSAFE	0x2000

/* The MNT_LAZY callback handles VFSYNC_ADMITTED without the kernel lock. */
#define VOP_FSYNC_LAZY_MPSAFE	0x0010
/* fsync can run without the kernel lock. */
#define VOP_FSYNC_MPSAFE		0x00010000
#define VFSYNC_ADMITTED		0x0001
#define VFSYNC_OBSERVE		0x0002	/* caller reports its own cursor */

/* ioctl dispatch for VREG and VDIR. Does not imply MP safety. */
#define VOP_IOCTL_REGULAR	0x0020

/* Namespace callbacks protect the mount and inode throughout. */
#define VOP_LOOKUP_MPSAFE	0x0080
#define VOP_LOCK_MPSAFE		0x0400
#define VOP_NAMESPACE_MPSAFE	0x0800
/*
 * Locked FFS open, access, attribute and directory operations use filesystem
 * locking.
 */
#define VOP_METADATA_MPSAFE	0x00020000
/* This vector supplies and invalidates directory permission snapshots. */
#define VOP_FPL_LOOKUP		0x8000

/*
 * Acquire the kernel lock for callbacks that require it. Preserve the
 * caller's lock depth.
 */
int vnode_reclaiming(struct vnode *);
int vnode_rename_enter(struct vnode *);
void vnode_rename_leave(struct vnode *);
int vnode_rename_active(struct vnode *);

extern const struct vops dead_vops;
extern const struct vops spec_vops;

struct vop_generic_args {
	void		*a_garbage;
	/* Other data probably follows; */
};

struct vop_islocked_args {
	struct vnode *a_vp;
};
int VOP_ISLOCKED(struct vnode *);

struct vop_lookup_args {
	struct vnode *a_dvp;
	struct vnode **a_vpp;
	struct componentname *a_cnp;
};
int VOP_LOOKUP(struct vnode *, struct vnode **, struct componentname *);

struct vop_create_args {
	struct vnode *a_dvp;
	struct vnode **a_vpp;
	struct componentname *a_cnp;
	struct vattr *a_vap;
};
void vfs_create_wait(struct vnode *);
int VOP_CREATE(struct vnode *, struct vnode **, struct componentname *,
    struct vattr *);

struct vop_mknod_args {
	struct vnode *a_dvp;
	struct vnode **a_vpp;
	struct componentname *a_cnp;
	struct vattr *a_vap;
};
int VOP_MKNOD(struct vnode *, struct vnode **, struct componentname *,
    struct vattr *);

struct vop_open_args {
	struct vnode *a_vp;
	int a_mode;
	struct ucred *a_cred;
	struct proc *a_p;
};
int VOP_OPEN(struct vnode *, int, struct ucred *, struct proc *);

struct vop_close_args {
	struct vnode *a_vp;
	int a_fflag;
	struct ucred *a_cred;
	struct proc *a_p;
};
int VOP_CLOSE(struct vnode *, int, struct ucred *, struct proc *);

struct vop_access_args {
	struct vnode *a_vp;
	int a_mode;
	struct ucred *a_cred;
	struct proc *a_p;
};
int VOP_ACCESS(struct vnode *, int, struct ucred *, struct proc *);

struct vn_lock_guard;
struct vop_getattr_args {
	struct vnode *a_vp;
	struct vattr *a_vap;
	struct ucred *a_cred;
	struct proc *a_p;
#ifdef UPC
	int a_flags;
	const struct vn_lock_guard *a_guard;
#endif
};
int VOP_GETATTR(struct vnode *, struct vattr *, struct ucred *, struct proc *);
/* The optional vtype result records the vnode type before unlock. */
int vn_getattr(struct vnode *, struct vattr *, struct ucred *, struct proc *,
    enum vtype *);
#ifdef UPC
/*
 * Only vn_getattr sets this flag, after pinning the vnode and obtaining I/O
 * access. It reuses an existing reader or writer, or enters as a reader.
 * The callback cannot sleep. EAGAIN requests a locked retry and is valid
 * only before timestamps or output change. The caller receives all other
 * errors.
 */
#define VGETATTR_ADMITTED	0x0001
#endif

struct vop_setattr_args {
	struct vnode *a_vp;
	struct vattr *a_vap;
	struct ucred *a_cred;
	struct proc *a_p;
};
int VOP_SETATTR(struct vnode *, struct vattr *, struct ucred *, struct proc *);

/*
 * Lock the vnode exclusively and keep the cache pages BUSY while filling
 * them. Only UIO_READ is supported. A vector request has no linear a_data.
 * The filesystem sets a_accepted before mapping, zeroing or submitting any
 * part of a vector. Only an unaccepted request may use the scalar fallback.
 * Later errors, including EOPNOTSUPP, are failed fills.
 */
struct vop_pageio_args {
	struct vnode *a_vp;		/* [t] */
	caddr_t a_data;			/* [t] */
	off_t a_offset;			/* [t] */
	size_t a_len;			/* [t] */
	int a_rw;			/* [t] */
	int a_flags;			/* [t] */
	/* [t] explicit synchronous read authority */
	struct ucred *a_cred;
	/* [t] borrowed busy page vector, or NULL */
	struct vm_page **a_pages;
	int a_npages;			/* [t] exact page count */
	/* [t] vector accepted before the first side effect */
	int a_accepted;
};
int VOP_PAGEIO_CRED(struct vnode *, caddr_t, off_t, size_t, int, int,
    struct ucred *);
int VOP_PAGEIO_PAGES_CRED(struct vnode *, struct vm_page **, int, off_t,
    size_t, int, struct ucred *, int *);

/* Snapshot BUSY pages using the window's preallocated descriptor storage. */
struct uvm_pc_window;
struct vop_pagemap_args {
	struct vnode *a_vp;		/* [t] */
	struct uvm_pc_window *a_window;	/* [t] */
};
int VOP_PAGEMAP(struct vnode *, struct uvm_pc_window *);

/*
 * A page made writable must have backing storage for every in-file byte of
 * that page.
 */
struct vop_pageprepare_args {
	struct vnode *a_vp;	/* [t] */
	off_t a_offset;		/* [t] */
	size_t a_len;		/* [t] */
	struct ucred *a_cred;	/* [t] */
	void **a_cookie;	/* [t] NULL for physical preparation */
};
int VOP_PAGEPREPARE(struct vnode *, off_t, size_t, struct ucred *);

/* The read destination is the pager's retained kernel buffer. */
#define VOP_READ_PAGER_MPSAFE	0x0040
/* Exclusive directory, private kernel header, per-call mount reader. */
#define VOP_READ_DIR_MPSAFE	0x0200
#define VOP_WRITE_PAGER_MPSAFE	0x0100

/*
 * The vnode or object reference spans the saved unlock callback. Current I/O
 * protection supplies lifetime. Other callers retain an explicit pin. Entry
 * waits for neither VXLOCK nor an inode lock. Pager I/O requires an
 * exclusive vnode lock and resident kernel buffers. GETATTR asks for a
 * shared lock and accepts an exclusive lock the caller holds. Other
 * operations require exclusive access.
 */
struct uio;
struct vn_io_guard;
struct vn_lock_guard {
	struct vnode *vg_vp;		/* [t] */
	const struct vops *vg_ops;	/* [t] */
	int vg_acquired;		/* [t] */
	int vg_pinned;			/* [t] */
};
enum vn_lock_operation {
	VN_LOCK_WRITE, VN_LOCK_FAULT,
	VN_LOCK_GETATTR, VN_LOCK_PAGER_READ, VN_LOCK_PAGER_WRITE
};
int vn_lock_vop(struct vnode *, int, int, struct vn_lock_guard *);
void vn_unlock_vop(struct vn_lock_guard *);
int VOP_READ_PAGER(struct vnode *, struct uio *, struct ucred *,
    const struct vn_lock_guard *);
int VOP_WRITE_PAGER(struct vnode *, struct uio *, int, struct ucred *,
    const struct vn_lock_guard *);

struct vop_read_args {
	struct vnode *a_vp;
	struct uio *a_uio;
	int a_ioflag;
	struct ucred *a_cred;
#ifdef UPC
	struct vn_read_context *a_context;	/* [t] */
#endif
};
int VOP_READ(struct vnode *, struct uio *, int, struct ucred *);
int VOP_READ_DIR(struct vnode *, struct uio *, int, struct ucred *);

#ifdef UPC
/* The caller holds its I/O lock throughout the faultable read callback. */
struct vn_read_context {
	const struct vn_io_guard *rc_guard;	/* [t] */
	/* [t] optional per-open read-ahead state */
	struct file *rc_file;
	u_long rc_ra_generation;	/* [t] */
	int rc_ra_owned;		/* [t] */
};
int vn_read_dispatch(struct vnode *, struct uio *, int, struct ucred *,
    struct vn_read_context *);
/* Optional physical read-ahead (caller holds kernel, I/O and vnode locks). */
struct vop_readahead_args {
	struct vnode *a_vp;	/* [t] */
	off_t a_offset;		/* [t] */
	size_t a_length;	/* [t] */
	size_t a_queued;	/* [t] */
	size_t a_limit;		/* [t] */
};
void vn_readahead(struct vnode *, struct vn_read_context *, off_t,
    off_t, off_t, int);
size_t vn_readahead_limit(struct vn_read_context *, off_t, size_t);
#endif

struct vop_write_args {
	struct vnode *a_vp;
	struct uio *a_uio;
	int a_ioflag;
	struct ucred *a_cred;
#ifdef UPC
	struct vn_write_context *a_context;	/* [t] */
#endif
};
int VOP_WRITE(struct vnode *, struct uio *, int, struct ucred *);

#ifdef UPC
/*
 * The writer holds v_iolock. WRITE_BEGIN/WRITE_END retain per-chunk state.
 * A resident request needs no BEGIN/END state and can cover up to 64 KB
 * in one iovec, at any file offset or user-buffer alignment. A source fault
 * releases every busy page before UVM_PC_RETRYUSER. The caller retains
 * v_iolock while recovering and copying the suffix. wc_retry declines
 * without changing bytes or the uio. wc_last leaves final output selection
 * to WRITE_END. wc_append permits an IO_UNIT attempt at verified EOF with
 * disjoint input. Failure restores the input and size after zeroing the
 * attempted append. Only the dispatcher sets a_context and its flag.
 */
struct vn_write_context {
	struct uvm_object *wc_object;	/* [t] */
	struct vnode *wc_device;		/* [t] */
	int wc_resident;			/* [t] */
	int wc_append;			/* [t] */
	int wc_last;			/* [t] */
	int wc_retry;			/* [t] */
};
int vn_write_dispatch(struct vnode *, struct uio *, int, struct ucred *,
    struct vn_write_context *);

#ifdef MULTIPROCESSOR
int vn_mmap_tryenter(struct vnode *, struct vn_lock_guard *,
    struct vn_io_guard *);
int vn_getattr_enter(struct vnode *, struct vn_lock_guard *,
    struct vn_io_guard *);
void vn_getattr_leave(struct vn_lock_guard *, struct vn_io_guard *);
#endif
/*
 * A fault uses either a retained vnode operation or the kernel-locked path.
 */
struct vn_fault_guard {
	struct vnode *vf_vp;		/* [t] */
	struct mount *vf_mount;		/* [t] */
	struct vn_lock_guard vf_lock;	/* [t] */
	int vf_kernel;			/* [t] */
};
int vn_fault_enter(struct vnode *, int, struct vn_fault_guard *);
void vn_fault_leave(struct vn_fault_guard *);

#define VN_IO_WRITE_ACTIVE	0x01	/* whole-call write context */
/* staged write/end may unwind map pressure */
#define VN_IO_MAPRETRY	0x02
/* bounded memory operations during this system call */
#define VN_IO_RECYCLE	0x04

/* vn_io_enter() entry conditions. */
#define VN_IO_ENTER_NODELOCKED	0x01
#define VN_IO_ENTER_BACKING	0x02

/* Only reclaim closes registration. Writers never wait for these readers. */
#define VN_READERS_CLOSED	0x80000000U

/* Hold a vnode reference throughout this operation, which may sleep. */
struct vn_io_guard {
	struct vnode *ug_vp;		/* [t] */
	const struct vops *ug_ops;	/* [t] */
	struct proc *ug_proc;		/* [t] */
	/* [t] current thread's I/O and readers */
	LIST_ENTRY(vn_io_guard) ug_proc_link;
	/* [t] identity sampled before taking v_iolock */
	u_int ug_generation;
	int ug_acquired;		/* [t] */
	int ug_shared;			/* [t] */
	/* [t] read, including exclusive LOGICAL preparation */
	int ug_read;
	/* [t] retains identity, but supplies no I/O lock */
	int ug_registered;
	/* [t] inode-locked backing I/O may satisfy a read fault */
	int ug_provider;
};

/*
 * FFS handles file size, limits and append offsets. The caller stages the
 * input. With VOP_WRITE_STAGE_MPSAFE, uw_mpsafe requests a kernel-free
 * stage. EOPNOTSUPP leaves the input, file and write registration unchanged.
 * END also preserves this state. The caller clears uw_mpsafe before the
 * locked retry.
 */
struct vn_write_state {
	struct uvm_object *uw_object;	/* [t] */
	off_t uw_size;			/* [t] */
	off_t uw_start;			/* [t] */
	size_t uw_resid;		/* [t] */
	size_t uw_blocksize;		/* [t] align asynchronous copy chunks */
	ssize_t uw_overrun;		/* [t] */
	int uw_flags;			/* [t] */
	/* [t] request qualified BEGIN/END without the kernel lock */
	int uw_mpsafe;
	/* [t] retained prefix completed its IO_SYNC flush */
	int uw_synced;
	/* [t] completion done (IO_UNIT rollback may retry) */
	int uw_ending;
	/* completion error saved for retry */
	int uw_enderror;		/* [t] */
};

struct vop_write_begin_args {
	struct vnode *a_vp;		/* [t] */
	struct uio *a_uio;		/* [t] */
	int a_ioflag;			/* [t] */
	struct ucred *a_cred;		/* [t] */
	struct vn_write_state *a_state;	/* [t] */
};
struct vop_write_end_args {
	struct vnode *a_vp;		/* [t] */
	struct uio *a_uio;		/* [t] */
	struct ucred *a_cred;		/* [t] */
	struct vn_write_state *a_state;	/* [t] */
	int a_error;			/* [t] */
};
int VOP_WRITE_BEGIN(struct vnode *, struct uio *, int, struct ucred *,
    struct vn_write_state *);
int VOP_WRITE_END(struct vnode *, struct uio *, struct ucred *,
    struct vn_write_state *, int);
int vn_io_held(struct vnode *);
/* Mutation-site checks do not participate in optimistic-read validation. */
#ifdef DIAGNOSTIC
#define VN_IO_ASSERT_EXCLUSIVE(vp) do { \
	KASSERT(rw_write_held(&(vp)->v_iolock)); \
	KASSERT(READ_ONCE((vp)->v_ioproc) == curproc); \
} while (0)
#else
#define VN_IO_ASSERT_EXCLUSIVE(vp) do { } while (0)
#endif
int vn_identity_held(struct vnode *);
int vn_io_ref_held(struct vnode *);
int vn_io_tryenter(struct vnode *, struct vn_io_guard *);
int vn_io_enter(struct vnode *, int, struct vn_io_guard *);
void vn_io_leave(struct vn_io_guard *);
int vn_cached_size(struct vnode *, off_t *);
void vn_mark_access(struct vnode *, u_int);
void vn_attr_invalidate(struct vnode *);
void vn_attr_setdeadline(struct vnode *, time_t);
int vn_attr_fresh(struct vnode *, u_long *);
int vn_attr_valid(struct vnode *, u_long);
static inline u_int
vn_read_attrflags(struct vnode *vp)
{
	return READ_ONCE(vp->v_attrflags) & (VATTR_READ | VATTR_NOATIME);
}
int vn_io_read_enter(struct vnode *, int, struct ucred *, int,
    struct vn_io_guard *);
int vn_io_reclaim_enter(struct vnode *, struct vn_io_guard *);
int	vn_write_kernel(struct vnode *, struct uio *, int, struct ucred *);
#ifdef NFSSERVER
int vn_read_nfs(struct vnode *, struct uio *, struct ucred *,
    struct vn_io_guard *);
int vn_write_nfs(struct vnode *, struct uio *, int, struct ucred *,
    struct vn_io_guard *);
#endif
int vn_is_backing_file(struct vnode *);
int vn_backing_claim(struct vnode *);
void vn_backing_release(struct vnode *);
#endif

struct vop_ioctl_args {
	struct vnode *a_vp;
	u_long a_command;
	void *a_data;
	int a_fflag;
	struct ucred *a_cred;
	struct proc *a_p;
};
int VOP_IOCTL(struct vnode *, u_long, void *, int, struct ucred *,
    struct proc *);

struct vop_kqfilter_args {
	struct vnode *a_vp;
	int a_fflag;
	struct knote *a_kn;
};
int VOP_KQFILTER(struct vnode *, int, struct knote *);

struct vop_revoke_args {
	struct vnode *a_vp;
	int a_flags;
};
int VOP_REVOKE(struct vnode *, int);

struct vop_fsync_args {
	struct vnode *a_vp;
	struct ucred *a_cred;
	int a_waitfor;
	struct proc *a_p;
	int a_flags;		/* VFSYNC_* hints supplied by the dispatcher */
};
int VOP_FSYNC(struct vnode *, struct ucred *, int, struct proc *);
struct vget_state;
int VOP_FSYNC_PREPARED(struct vnode *, struct ucred *, struct proc *,
    const struct vget_state *);
struct file;
int VOP_FSYNC_OBSERVE(struct vnode *, struct ucred *, int, struct proc *);
int vn_fsync_file(struct file *, struct proc *);
int vn_fsync_observe(struct vnode *, struct ucred *, struct proc *, int *);

struct vop_remove_args {
	struct vnode *a_dvp;
	struct vnode *a_vp;
	struct componentname *a_cnp;
};
int VOP_REMOVE(struct vnode *, struct vnode *, struct componentname *);

struct vop_link_args {
	struct vnode *a_dvp;
	struct vnode *a_vp;
	struct componentname *a_cnp;
};
int VOP_LINK(struct vnode *, struct vnode *, struct componentname *);

struct vop_rename_args {
	struct vnode *a_fdvp;
	struct vnode *a_fvp;
	struct componentname *a_fcnp;
	struct vnode *a_tdvp;
	struct vnode *a_tvp;
	struct componentname *a_tcnp;
	struct mount *a_ns_mount;	/* Borrowed namespace mount lifetime. */
	int a_purge;		/* Callback may have changed a directory. */
};
int VOP_RENAME(struct vnode *, struct vnode *, struct componentname *,
    struct vnode *, struct vnode *, struct componentname *);

struct vop_mkdir_args {
	struct vnode *a_dvp;
	struct vnode **a_vpp;
	struct componentname *a_cnp;
	struct vattr *a_vap;
};
int VOP_MKDIR(struct vnode *, struct vnode **, struct componentname *,
    struct vattr *);

struct vop_rmdir_args {
	struct vnode *a_dvp;
	struct vnode *a_vp;
	struct componentname *a_cnp;
};
int VOP_RMDIR(struct vnode *, struct vnode *, struct componentname *);

struct vop_symlink_args {
	struct vnode *a_dvp;
	struct vnode **a_vpp;
	struct componentname *a_cnp;
	struct vattr *a_vap;
	char *a_target;
};
int VOP_SYMLINK(struct vnode *, struct vnode **, struct componentname *,
    struct vattr *, char *);

struct vop_readdir_args {
	struct vnode *a_vp;
	struct uio *a_uio;
	struct ucred *a_cred;
	int *a_eofflag;
};
int VOP_READDIR(struct vnode *, struct uio *, struct ucred *, int *);

struct vop_readlink_args {
	struct vnode *a_vp;
	struct uio *a_uio;
	struct ucred *a_cred;
};
int VOP_READLINK(struct vnode *, struct uio *, struct ucred *);

struct vop_abortop_args {
	struct vnode *a_dvp;
	struct componentname *a_cnp;
};
int VOP_ABORTOP(struct vnode *, struct componentname *);

struct vop_inactive_args {
	struct vnode *a_vp;
	struct proc *a_p;
};
int VOP_INACTIVE(struct vnode *, struct proc *);

struct vop_reclaim_args {
	struct vnode *a_vp;
	struct proc *a_p;
};
int VOP_RECLAIM(struct vnode *, struct proc *);

struct vop_lock_args {
	struct vnode *a_vp;
	int a_flags;
};
int VOP_LOCK(struct vnode *, int);

struct vop_unlock_args {
	struct vnode *a_vp;
};
int VOP_UNLOCK(struct vnode *);

struct vop_bmap_args {
	struct vnode *a_vp;
	daddr_t a_bn;
	struct vnode **a_vpp;
	daddr_t *a_bnp;
	int *a_runp;
};
int VOP_BMAP(struct vnode *, daddr_t, struct vnode **, daddr_t *, int *);

struct vop_print_args {
	struct vnode *a_vp;
};
int VOP_PRINT(struct vnode *);

struct vop_pathconf_args {
	struct vnode *a_vp;
	int a_name;
	register_t *a_retval;
};
int VOP_PATHCONF(struct vnode *, int, register_t *);

struct vop_advlock_args {
	struct vnode *a_vp;
	void *a_id;
	int a_op;
	struct flock *a_fl;
	int a_flags;
};
int VOP_ADVLOCK(struct vnode *, void *, int, struct flock *, int);

struct vop_strategy_args {
	struct vnode *a_vp;
	struct buf *a_bp;
};
int VOP_STRATEGY(struct vnode *, struct buf *);

/* Special cases: */
struct vop_bwrite_args {
	struct buf *a_bp;
};
int VOP_BWRITE(struct buf *);
/* End of special cases. */


/* Public vnode manipulation functions. */
struct file;
struct mount;
struct nameidata;
struct proc;
struct stat;
struct statfs;
struct ucred;
struct uio;
struct vattr;
struct vnode;

/* vfs_subr */
#ifdef MULTIPROCESSOR
int	vfs_kernel_enter(void);
#else
#define	vfs_kernel_enter()	0
#endif
int	bdevvp(dev_t, struct vnode **);
int	cdevvp(dev_t, struct vnode **);
void checkalias(struct vnode *, dev_t);
int	getnewvnode(enum vtagtype, struct mount *, const struct vops *,
	    struct vnode **);
int	vaccess(enum vtype, mode_t, uid_t, gid_t, mode_t, struct ucred *);
int	vnoperm(struct vnode *);
void	vattr_null(struct vattr *);
void	vdevgone(int, int, int, enum vtype);
int	vcount(struct vnode *);
int	vfinddev(dev_t, enum vtype, struct vnode **);
void	vflushbuf(struct vnode *, int);
int	vflush(struct mount *, struct vnode *, int);
int	vn_bwrite_generic(struct vnode *);
int	vn_lock_finish(struct vnode *, int);
/*
 * The kernel lock protects vnode selection. The operation pin adds no
 * reference and cannot sleep.
 */
int	vn_lock_pin(struct vnode *);
void	vn_lock_unpin(struct vnode *);
/*
 * Prepare under the vnode interlock and, when selecting from the syncer, its
 * wheel mutex. Without the kernel lock require an established reference and a
 * regular-file callback that supports this path. Otherwise return EAGAIN
 * without changing the vnode. Reselect under the kernel lock before using it
 * again. Drop the mutexes before finishing. Keep the saved vector, reference,
 * pin and filesystem lock through unlock on success. On failure keep the
 * reference and pin until requeue and abort. The kernel-locked fallback drops
 * its attempt pin before the callback. Drop pins before waiting on VXLOCK,
 * inactive or recycling.
 */
struct vget_state {
	const struct vops *vg_ops;	/* [t] */
	int vg_flags;			/* [t] */
	int vg_onfreelist;		/* [t] */
	int vg_ref;			/* [t] */
	int vg_pin;			/* [t] */
	int vg_locked;			/* [t] */
	int vg_retained;		/* [t] */
	int vg_pending;			/* [t] */
};
/*
 * The selected vnode stays valid through preparation and its matching
 * completion. Either may run with or without the kernel lock.
 */
int	vget_prepare_identity(struct vnode *, struct vget_state *);
int vref_fplookup(struct vnode *, u_int, u_long);
int vref_fplookup_leaf(struct vnode *, u_int, enum vtype);
int	vget_prepare(struct vnode *, int, struct vget_state *);
int	vget_finish(struct vnode *, struct vget_state *);
int	vget_prepare_retained(struct vnode *, int, struct vget_state *);
int	vget_finish_retained(struct vnode *, struct vget_state *);
void	vget_abort(struct vnode *, struct vget_state *);
void	vput_retained(struct vnode *, struct vget_state *);
int	vget(struct vnode *, int);
void	vgone(struct vnode *);
void	vgonel(struct vnode *, struct proc *);
int	vinvalbuf(struct vnode *, int, struct ucred *, struct proc *,
	    int, uint64_t);
void	vntblinit(void);
void	vstartio(struct vnode *);
int	vstartio_waited(struct vnode *);
u_int	vnumoutput(struct vnode *);
int	vwaitforio(struct vnode *, int, char *, uint64_t);
#ifdef UPC
#endif
void	vwakeup(struct vnode *);
void	vput(struct vnode *);
int	vrecycle(struct vnode *, struct proc *);
int	vrele(struct vnode *);
int	vrele_nonlast(struct vnode *);
/* Without the kernel lock the caller must already hold a vnode reference. */
void	vref(struct vnode *);
void	vprint(char *, struct vnode *);
void	copy_statfs_info(struct statfs *, struct mount *);

/* vfs_getcwd.c */
#define GETCWD_CHECK_ACCESS 0x0001
int vfs_getcwd_scandir(struct vnode **, struct vnode **, char **, char *,
    struct proc *, int);
int vfs_getcwd_common(struct vnode *, struct vnode *, char **, char *, int,
    int, struct proc *);
int vfs_getcwd_getcache(struct vnode **, struct vnode **, char **, char *);

/* vfs_default.c */
int	vop_generic_abortop(void *);
int	vop_generic_badop(void *);
int	vop_generic_bmap(void *);
int	vop_generic_bwrite(void *);
int	vop_generic_revoke(void *);
int	vop_generic_lookup(void *);

/* vfs_vnops.c */
int	vn_isunder(struct vnode *, struct vnode *, struct proc *);
int	vn_close(struct vnode *, int, struct ucred *, struct proc *);
int	vn_open(struct nameidata *, int, int);
int	vn_rdwr(enum uio_rw, struct vnode *, caddr_t, int, off_t,
	    enum uio_seg, int, struct ucred *, size_t *, struct proc *);
int	vn_stat(struct vnode *, struct stat *, struct proc *);
int	vn_statfile(struct file *, struct stat *, struct proc *);
int	vn_lock(struct vnode *, int);
int	vn_writechk(struct vnode *);
int	vn_fsizechk(struct vnode *, struct uio *, int, ssize_t *);
int	vn_ioctl(struct file *, u_long, caddr_t, struct proc *);
int	vn_exec_hold(struct vnode *);
void	vn_exec_ref(struct vnode *);
void	vn_exec_mapped(struct vnode *);
void	vn_exec_rele(struct vnode *);

/* vfs_sync.c */
void	syncer_thread(void *);
struct syncer_wheel;
void	vn_initialize_syncerd(void);
void	vn_syncer_wheel_init(struct syncer_wheel *);
void	vn_syncer_setmount(struct vnode *, struct mount *);
void	vn_syncer_mount_fini(struct mount *);
void	vn_syncer_add_to_worklist(struct vnode *, int);

/* misc */
int 	getvnode(struct proc *, int, struct file **);

/* uvm */
void	uvm_vnp_setsize(struct vnode *, off_t);
void	uvm_vnp_sync(struct mount *);
void	uvm_vnp_sync_mount(struct mount *);
#ifdef UPC
void	uvm_vnp_sync_start(void);
#endif
int	uvm_vnp_uncache(struct vnode *);


#endif /* _KERNEL */
#endif /* _SYS_VNODE_H_ */
