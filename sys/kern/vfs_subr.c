/*	$OpenBSD: vfs_subr.c,v 1.342 2026/11/14 22:28:44 kirill Exp $	*/
/*	$NetBSD: vfs_subr.c,v 1.53 1996/04/22 01:39:13 christos Exp $	*/

/*
 * Copyright (c) 1989, 1993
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
 *	@(#)vfs_subr.c	8.13 (Berkeley) 4/18/94
 */

/*
 * External virtual filesystem routines
 */

#include <sys/param.h>
#include <sys/task.h>
#include <sys/kthread.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/resourcevar.h>
#include <sys/sched.h>
#include <sys/sysctl.h>
#include <sys/mount.h>
#include <sys/fcntl.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/lockf.h>
#include <sys/stat.h>
#include <sys/acct.h>
#include <sys/namei.h>
#include <sys/ucred.h>
#include <sys/buf.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/syscallargs.h>
#include <sys/pool.h>
#include <sys/tree.h>
#include <sys/specdev.h>
#include <sys/atomic.h>
#include <sys/smr.h>
#include <sys/percpu.h>
#include <sys/witness.h>

#include <netinet/in.h>

#include <uvm/uvm_vnode.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#endif

#include "softraid.h"

/*
 * Locks used to protect data:
 *	a	atomic
 */

void sr_quiesce(void);

enum vtype iftovt_tab[16] = {
	VNON, VFIFO, VCHR, VNON, VDIR, VNON, VBLK, VNON,
	VREG, VNON, VLNK, VNON, VSOCK, VNON, VNON, VBAD,
};

int	vttoif_tab[9] = {
	0, S_IFREG, S_IFDIR, S_IFBLK, S_IFCHR, S_IFLNK,
	S_IFSOCK, S_IFIFO, S_IFMT,
};

int prtactive = 0;	/* 1 => print out reclaim of active vnodes */

#define VNODE_FREE_SHARDS	8
CTASSERT(2 * VNODE_FREE_SHARDS <= sizeof(u_int) * NBBY);
CTASSERT(powerof2(VNODE_FREE_SHARDS));

TAILQ_HEAD(freelst, vnode);
/*
 * Locks used to protect struct members in struct vnode_free_shard:
 *	f	vfs_mtx
 */
struct vnode_free_shard {
#ifdef MULTIPROCESSOR
	struct mutex vfs_mtx __aligned(CACHELINESIZE);
#else
	struct mutex vfs_mtx;
#endif
	struct freelst vfs_list[2];	/* [f] */
	u_int vfs_queries[2];		/* [f] */
};
static struct vnode_free_shard vnode_free_shards[VNODE_FREE_SHARDS];

/* A queue bit covers listed vnodes and detached filesystem lock queries. */
static volatile u_int vnode_listmap;

static inline struct vnode_free_shard *
vnode_home(const struct vnode *vp)
{
	uintptr_t addr = (uintptr_t)vp;

	return &vnode_free_shards[((addr >> 6) ^ (addr >> PAGE_SHIFT)) &
	    (VNODE_FREE_SHARDS - 1)];
}

static inline u_int
vnode_listbit(struct vnode_free_shard *home, int held)
{
	return 1U << (home - vnode_free_shards + held * VNODE_FREE_SHARDS);
}

static void
vnode_list_insert(struct vnode_free_shard *home, struct vnode *vp, int held,
    int head)
{
	struct freelst *list = &home->vfs_list[held];
	int empty;

	MUTEX_ASSERT_LOCKED(&home->vfs_mtx);
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
	empty = TAILQ_EMPTY(list) && home->vfs_queries[held] == 0;
	if (head)
		TAILQ_INSERT_HEAD(list, vp, v_freelist);
	else
		TAILQ_INSERT_TAIL(list, vp, v_freelist);
	if (empty)
		atomic_setbits_int(&vnode_listmap, vnode_listbit(home, held));
}

static void
vnode_list_remove(struct vnode_free_shard *home, struct vnode *vp, int held)
{
	struct freelst *list = &home->vfs_list[held];

	MUTEX_ASSERT_LOCKED(&home->vfs_mtx);
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	TAILQ_REMOVE(list, vp, v_freelist);
	if (TAILQ_EMPTY(list) && home->vfs_queries[held] == 0)
		atomic_clearbits_int(&vnode_listmap, vnode_listbit(home, held));
}

struct mntlist mountlist =		/* mounted filesystem list */
    TAILQ_HEAD_INITIALIZER(mountlist);
static struct mutex mountlist_mtx = MUTEX_INITIALIZER(IPL_NONE);
static uint64_t mountlist_seq;

/*
 * The cursor links directly into the mount's walk. It needs neither a dummy
 * vnode nor filesystem-private data.
 */
/*
 * Locks used to protect struct members in struct vfs_vnode_marker:
 *	v	mnt_vnodelock
 */
struct vfs_vnode_marker {
	LIST_ENTRY(vfs_vnode_marker) vm_entry;	/* [v] */
	struct vnode *vm_next;			/* [v] */
};

void	vclean(struct vnode *, int, struct proc *);
#define VGONE_IDLE	1
#define VGONE_RESERVED	2
/* Private to the thread cleaning the vnode. */
struct vclean_state {
	int vs_active;			/* [p] */
#ifdef UPC
	struct vn_io_guard vs_io;	/* [p] */
	int vs_readclosed;		/* [p] */
#endif
};
static int vgonel_mode(struct vnode *, struct proc *, int);
static int vclean_start(struct vnode *, int, struct proc *, int,
	    struct vclean_state *);
static void vclean_finish(struct vnode *, struct vclean_state *);

int getdevvp(dev_t, struct vnode **, enum vtype);
static struct vnode *getdevalias(dev_t, enum vtype);

int vfs_hang_addrlist(struct mount *, struct netexport *,
				  struct export_args *);
int vfs_free_netcred(struct radix_node *, void *, u_int);
void vfs_free_addrlist(struct netexport *);
void vputonfreelist(struct vnode *);
static void vputonfreelist_locked(struct vnode *);

int vflush_vnode(struct vnode *, void *);
int maxvnodes;

struct mutex vnode_mtx = MUTEX_INITIALIZER(IPL_BIO);

static void vnode_deferred_rele(void *);
static SIMPLEQ_HEAD(, vnode) vnode_rele_queue =
    SIMPLEQ_HEAD_INITIALIZER(vnode_rele_queue);
static struct task vnode_rele_task = {
	.t_func = vnode_deferred_rele
};

/* The worker releases each reference placed on the queue. */
static void
vnode_deferred_rele(void *unused)
{
	struct vnode *vp;

	for (;;) {
		mtx_enter(&vnode_mtx);
		vp = SIMPLEQ_FIRST(&vnode_rele_queue);
		if (vp != NULL)
			SIMPLEQ_REMOVE_HEAD(&vnode_rele_queue, v_defer_entry);
		mtx_leave(&vnode_mtx);
		if (vp == NULL)
			return;
		vrele(vp);
	}
}

/*
 * A compare-and-swap releases any lookup reference except the last. Queue the
 * last reference on the system task queue before waiting for an ancestor. Only
 * the queue may release that reference or reuse its link.
 */
void
vrele_defer(struct vnode *vp)
{
	if (vrele_nonlast(vp))
		return;
	if (cold || panicstr != NULL) {
		vrele(vp);
		return;
	}

	mtx_enter(&vnode_mtx);
	SIMPLEQ_INSERT_TAIL(&vnode_rele_queue, vp, v_defer_entry);
	mtx_leave(&vnode_mtx);
	task_add(systq, &vnode_rele_task);
}


int vfs_unmountall(void);

#ifdef DEBUG
void printlockedvnodes(void);
#endif

struct pool vnode_pool;
#ifdef UPC
static struct pool vnode_event_pool;
#endif

static inline int rb_buf_compare(const struct buf *b1, const struct buf *b2);
RBT_GENERATE(buf_rb_bufs, buf, b_rbbufs, rb_buf_compare);

static inline int
rb_buf_compare(const struct buf *b1, const struct buf *b2)
{
	if (b1->b_lblkno < b2->b_lblkno)
		return(-1);
	if (b1->b_lblkno > b2->b_lblkno)
		return(1);
	return(0);
}

#ifdef MULTIPROCESSOR
/*
 * Return 1 only after acquiring one kernel-lock level. The caller must
 * release that level after its protected work. Return 0 leaves inherited
 * nesting unchanged.
 */
int
vfs_kernel_enter(void)
{
	if (_kernel_lock_held())
		return 0;
	KERNEL_LOCK();
	return 1;
}
#endif

/*
 * Initialize the vnode management data structures.
 */
void
vntblinit(void)
{
	u_int i;

	for (i = 0; i < VNODE_FREE_SHARDS; i++) {
		mtx_init(&vnode_free_shards[i].vfs_mtx, IPL_BIO);
		TAILQ_INIT(&vnode_free_shards[i].vfs_list[0]);
		TAILQ_INIT(&vnode_free_shards[i].vfs_list[1]);
	}
	/* buffer cache may need a vnode for each buffer */
	maxvnodes = 2 * initialvnodes;
	pool_init(&vnode_pool, sizeof(struct vnode),
	    MAX(ALIGN(1), __alignof__(struct vnode)), IPL_NONE,
	    PR_WAITOK, "vnodes", NULL);
#ifdef UPC
	pool_init(&vnode_event_pool, sizeof(struct vnode_event), 0,
	    IPL_NONE, PR_WAITOK, "vnevent", NULL);
#endif
	/*
	 * Initialize the filesystem syncer.
	 */
	vn_initialize_syncerd();

#ifdef NFSSERVER
	rn_init(sizeof(struct sockaddr_in));
#endif /* NFSSERVER */
}

#ifdef UPC
static void
vnode_read_policy(struct vnode *vp, u_int flags)
{
	if (flags & MNT_NOATIME)
		atomic_setbits_int(&vp->v_attrflags, VATTR_NOATIME);
	else
		atomic_clearbits_int(&vp->v_attrflags, VATTR_NOATIME);
}
#endif

/*
 * Each CPU counts mount readers. A reader may sleep and decrement the count on
 * another CPU, so only the sum modulo 2^64 counts active readers. A writer
 * sets mbc_closed on every CPU before summing. Take mnt_lock, then mb_mtx,
 * then CPU mutexes in ascending CPU order. Readers release the CPU mutex
 * before taking mb_mtx. When mbc_closed is set, the final reader retains its
 * reference through the wakeup under mb_mtx.
 */
/*
 * Locks used to protect struct members in struct vfs_busy_cpu:
 *	I	immutable after initialization
 *	m	mbc_mtx
 */
struct vfs_busy_cpu {
	struct mutex mbc_mtx;
	uint64_t mbc_refs;		/* [m] */
	uint64_t mbc_updtrefs;		/* [m] */
	struct vfs_busy_cpu *mbc_prev;	/* [I] */
	int mbc_closed;			/* [m] */
	int mbc_updtclosed;		/* [m] */
};

/*
 * Locks used to protect struct members in struct vfs_busy_state:
 *	I	immutable after initialization
 *	c	kernel lock or mnt_lock held for writing
 *	w	creating thread holding mnt_lock for writing
 */
struct vfs_busy_state {
	struct cpumem *mb_cpus;		/* [I] */
	struct proc *mb_creator;	/* [c] creating thread */
	/* [w] nested reads during mount rollback */
	u_int mb_borrows;
	u_int mb_shutdown;		/* (Use mb_updtmtx.) */
	int mb_shutdown_error;		/* (Use mb_updtmtx.) */
	union {
		struct proc *proc;
		uint64_t runtime;
	} mb_shutdown_worker;		/* (Use the kernel lock.) */
	struct mutex mb_mtx;
	struct mutex mb_updtmtx;
	u_int mb_blockers;		/* [mb_updtmtx] nested policy changes */
	/* [mb_updtmtx] readers waiting for policy changes */
	u_int mb_readwaiters;
};

#define VFS_SHUTDOWN_CLOSED	0x01
#define VFS_SHUTDOWN_IDLE		0x02
#define VFS_SHUTDOWN_RUNNING	0x04
#define VFS_SHUTDOWN_DONE	0x08
#define VFS_SHUTDOWN_STALLED	0x10
#define VFS_SHUTDOWN_UNMOUNT	0x20
#define VFS_SHUTDOWN_FINAL	0x40
#define VFS_SHUTDOWN_INLINE	0x80
#define VFS_UNMOUNT_REPORTED	0x100

static int vfs_shutdown_sync_starting;	/* (Use the kernel lock.) */

static void
vfs_busy_init(struct mount *mp)
{
	struct vfs_busy_state *mb;
	struct vfs_busy_cpu *bc, *prev = NULL;
	struct cpumem_iter cmi;

	mb = malloc(sizeof(*mb), M_MOUNT, M_WAITOK | M_ZERO);
	mtx_init(&mb->mb_mtx, IPL_NONE);
	mtx_init(&mb->mb_updtmtx, IPL_NONE);
	mb->mb_blockers = 1;
	mb->mb_cpus = cpumem_malloc(sizeof(*bc), M_MOUNT);
	CPUMEM_FOREACH(bc, &cmi, mb->mb_cpus) {
		mtx_init_flags(&bc->mbc_mtx, IPL_HIGH, "vfsbusy", MTX_DUPOK);
		bc->mbc_updtclosed = 1;
		bc->mbc_prev = prev;
		prev = bc;
	}
	mp->mnt_busy = mb;
}

/* Wake readers only when the closed state changes. */
static void
vfs_mount_read_wake(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;

	mtx_enter(&mb->mb_updtmtx);
	if (mb->mb_readwaiters != 0)
		wakeup(&mb->mb_updtmtx);
	mtx_leave(&mb->mb_updtmtx);
}

static void
vfs_busy_gate(struct mount *mp, int closed)
{
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;

	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		bc->mbc_closed = closed || READ_ONCE(mp->mnt_busy->mb_shutdown);
		mtx_leave(&bc->mbc_mtx);
	}
	if (!closed || (READ_ONCE(mp->mnt_flag) & MNT_UNMOUNT))
		vfs_mount_read_wake(mp);
}

/*
 * All CPUs refuse new readers. mb_mtx excludes the last decrement and wakeup.
 */
static uint64_t
vfs_busy_count(struct mount *mp)
{
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;
	uint64_t refs = 0;

	MUTEX_ASSERT_LOCKED(&mp->mnt_busy->mb_mtx);
	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		KASSERT(bc->mbc_closed);
		refs += bc->mbc_refs;
		mtx_leave(&bc->mbc_mtx);
	}
	return refs;
}

static int
vfs_busy_read_try(struct mount *mp)
{
	struct vfs_busy_cpu *bc;
	int entered;

	/* The bucket mutex permits updates from another CPU. */
	bc = cpumem_enter(mp->mnt_busy->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	entered = !bc->mbc_closed;
	if (entered)
		bc->mbc_refs++;
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mp->mnt_busy->mb_cpus, bc);
	return entered;
}

/*
 * Allocate a mount point.
 *
 * The returned mount point is marked as busy.
 */
struct mount *
vfs_mount_alloc(struct vnode *vp, struct vfsconf *vfsp)
{
	struct mount *mp;

	mp = malloc(sizeof(*mp), M_MOUNT, M_WAITOK|M_ZERO);
	refcnt_init(&mp->mnt_refs);
	vn_syncer_wheel_init(&mp->mnt_wheel);
	rw_init_flags(&mp->mnt_lock, "vfslock", RWL_IS_VNODE);
	rw_init(&mp->mnt_updtlock, "vfsupdate");
	mtx_init(&mp->mnt_mtx, IPL_NONE);
	mtx_init(&mp->mnt_vnodelock, IPL_BIO);
	LIST_INIT(&mp->mnt_vnode_markers);
	vfs_busy_init(mp);
	if (vp == NULL)
		(void)vfs_busy(mp, VB_READ | VB_NOWAIT);
	else {
		/*
		 * Read callbacks may enter while other mount writers are
		 * excluded.
		 */
		mp->mnt_busy->mb_creator = curproc;
		(void)rw_enter(&mp->mnt_lock, RW_READ | RW_NOSLEEP);
	}

	TAILQ_INIT(&mp->mnt_vnodelist);
	mp->mnt_vnodecovered = vp;

	atomic_inc_int(&vfsp->vfc_refcount);
	mp->mnt_vfc = vfsp;
	mp->mnt_op = vfsp->vfc_vfsops;
	mp->mnt_flag = vfsp->vfc_flags;
	strncpy(mp->mnt_stat.f_fstypename, vfsp->vfc_name, MFSNAMELEN);

	return (mp);
}

/*
 * Writers hold the kernel lock for existing list readers and update the list
 * under its mutex.
 */
void
vfs_mount_insert(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&mountlist_mtx);
	KASSERT(!mp->mnt_listed);
	if (mountlist_seq == UINT64_MAX)
		panic("vfs_mount_insert: sequence exhausted");
	mp->mnt_seq = ++mountlist_seq;
	TAILQ_INSERT_TAIL(&mountlist, mp, mnt_list);
	mp->mnt_listed = 1;
	mtx_leave(&mountlist_mtx);
}

void
vfs_mount_remove(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&mountlist_mtx);
	KASSERT(mp->mnt_listed);
	TAILQ_REMOVE(&mountlist, mp, mnt_list);
	mp->mnt_listed = 0;
	mtx_leave(&mountlist_mtx);
}

/* A removed current entry retains its position in the insertion order. */
struct mount *
vfs_mount_next(struct mount *mp, int reverse)
{
	struct mount *next;

	mtx_enter(&mountlist_mtx);
	if (mp == NULL)
		next = reverse ? TAILQ_LAST(&mountlist, mntlist) :
		    TAILQ_FIRST(&mountlist);
	else if (mp->mnt_listed)
		next = reverse ? TAILQ_PREV(mp, mntlist, mnt_list) :
		    TAILQ_NEXT(mp, mnt_list);
	else if (reverse) {
		TAILQ_FOREACH_REVERSE(next, &mountlist, mntlist, mnt_list) {
			if (next->mnt_seq < mp->mnt_seq)
				break;
		}
	} else {
		TAILQ_FOREACH(next, &mountlist, mnt_list) {
			if (next->mnt_seq > mp->mnt_seq)
				break;
		}
	}
	if (next != NULL)
		vfs_mount_take(next);
	mtx_leave(&mountlist_mtx);
	return next;
}

/* The vnode interlock transfers mount selection to an explicit reference. */
struct mount *
vfs_vnode_mount_ref(struct vnode *vp)
{
	struct mount *mp;

	vnode_interlock_enter(vp);
	mp = vp->v_mount;
	if (mp != NULL)
		vfs_mount_take(mp);
	mtx_leave(&vp->v_interlock);
	return mp;
}

void
vfs_statfs_snapshot(struct mount *mp, struct statfs *sbp)
{
	mtx_enter(&mp->mnt_mtx);
	bio_statfs(sbp, &mp->mnt_stat);
	sbp->f_flags = READ_ONCE(mp->mnt_flag) & MNT_VISFLAGMASK;
	mtx_leave(&mp->mnt_mtx);
}


/* The old root remains referenced until all SMR readers have left. */
struct vnode *
vfs_rootref(void)
{
	struct vnode *vp;

	smr_read_enter();
	vp = SMR_PTR_GET(&rootvnode);
	vref(vp);
	smr_read_leave();
	return vp;
}

int
VFS_ROOT(struct mount *mp, struct vnode **vpp)
{
	struct mount *previous;
	int error, held, policy = 0;

	/*
	 * The caller keeps the mount valid while selecting the root callback.
	 */
	if (!cold && panicstr == NULL &&
	    (mp->mnt_op->vfs_flags & VFS_ROOT_MPSAFE))
		policy = vfs_mount_read_enter(mp, NULL);
	if (!policy) {
		held = vfs_kernel_enter();
		error = mp->mnt_op->vfs_root(mp, vpp);
		if (held)
			KERNEL_UNLOCK();
		return error;
	}
	/* The mount read reference lasts through the root callback. */
	previous = curproc->p_vfs_admitted;
	curproc->p_vfs_admitted = mp;
	error = mp->mnt_op->vfs_root(mp, vpp);
	curproc->p_vfs_admitted = previous;
	vfs_mount_read_leave(mp);
	return error;
}

/*
 * Only dynamic statistics are copied from the callback's private result. I/O
 * counts and mount metadata may have changed meanwhile. The caller keeps the
 * mount alive, and unlocked callbacks protect their geometry.
 */
int
VFS_STATFS(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	int error, held = 0, policy = 0, locked = 1;

#ifdef MULTIPROCESSOR
	locked = _kernel_lock_held();
#endif

	KASSERT(sbp != NULL && sbp != &mp->mnt_stat);

	if (!locked && !cold && panicstr == NULL &&
	    (mp->mnt_op->vfs_flags & VFS_STATFS_MPSAFE))
		policy = vfs_mount_read_enter(mp, NULL);
	if (!policy)
		held = vfs_kernel_enter();

	vfs_statfs_snapshot(mp, sbp);
	error = mp->mnt_op->vfs_statfs(mp, sbp, p);
	if (error == 0) {
		mtx_enter(&mp->mnt_mtx);
		sbp->f_flags = READ_ONCE(mp->mnt_flag) & MNT_VISFLAGMASK;
		WRITE_ONCE(mp->mnt_stat.f_flags, sbp->f_flags);
		/* Only mount setup or update can change the geometry. */
		if (mp->mnt_stat.f_bsize != sbp->f_bsize)
			WRITE_ONCE(mp->mnt_stat.f_bsize, sbp->f_bsize);
		if (mp->mnt_stat.f_iosize != sbp->f_iosize)
			WRITE_ONCE(mp->mnt_stat.f_iosize, sbp->f_iosize);
		memcpy(&mp->mnt_stat.f_blocks, &sbp->f_blocks,
		    offsetof(struct statfs, f_syncwrites) -
		    offsetof(struct statfs, f_blocks));
		mtx_leave(&mp->mnt_mtx);
	}

	if (policy)
		vfs_mount_read_leave(mp);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

int
vfs_statfs_refresh(struct mount *mp, struct proc *p)
{
	struct statfs stat;

	return VFS_STATFS(mp, &stat, p);
}

/* Stalled mounts and mount updates use the existing callback. */
int
VFS_SYNC(struct mount *mp, int waitfor, int stall, struct ucred *cred,
    struct proc *p)
{
	int error, held = 0, policy = 0;

	if (!cold && panicstr == NULL && !stall &&
	    (mp->mnt_op->vfs_flags & VFS_SYNC_MPSAFE))
		policy = vfs_mount_read_enter(mp, NULL);
	if (!policy)
		held = vfs_kernel_enter();
	error = mp->mnt_op->vfs_sync(mp, waitfor, stall, cred, p);
	if (policy)
		vfs_mount_read_leave(mp);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

/* Sample pending I/O without taking a new mount reference. */
int
VFS_IOPENDING(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	KASSERT(ISSET(READ_ONCE(mp->mnt_busy->mb_shutdown),
	    VFS_SHUTDOWN_CLOSED));
	if (ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT) ||
	    mp->mnt_data == NULL || mp->mnt_op->vfs_iopending == NULL)
		return 0;
	return mp->mnt_op->vfs_iopending(mp);
}

/* True if the current thread is reclaiming the vnode. */
int
vnode_reclaiming(struct vnode *vp)
{
	int owned;

	vnode_interlock_enter(vp);
	owned = vp->v_reclaimproc != NULL &&
	    vp->v_reclaimproc == curproc &&
	    (vp->v_lflag & (VXLOCK | VRECLAIM)) == (VXLOCK | VRECLAIM);
	mtx_leave(&vp->v_interlock);
	return owned;
}

/* The source inode lock serializes this change with mounting. */
int
vnode_rename_enter(struct vnode *vp)
{
	int error = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	vnode_interlock_enter(vp);
	if (vp->v_rename != 0 || (vp->v_lflag & VXLOCK))
		error = EBUSY;
	else
		vp->v_rename = 1;
	mtx_leave(&vp->v_interlock);
	return error;
}

void
vnode_rename_leave(struct vnode *vp)
{
	vnode_interlock_enter(vp);
	KASSERT(vp->v_rename == 1);
	vp->v_rename = 0;
	mtx_leave(&vp->v_interlock);
}

int
vnode_rename_active(struct vnode *vp)
{
	int active;

	vnode_interlock_enter(vp);
	active = vp->v_rename != 0;
	mtx_leave(&vp->v_interlock);
	return active;
}

/*
 * One per-CPU reference keeps the mount alive and its policy and geometry
 * stable. Entry never waits. Readers may sleep, migrate, or transfer the
 * reference to an I/O completion. Only the sum modulo 2^64 counts readers.
 * A busy writer and every policy changer prevent new readers before
 * draining these references. Generic busy references remain separate:
 * an updater holds one while waiting for policy readers.
 */
int
vfs_mount_read_enter(struct mount *mp, u_int *flags)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_busy_cpu *bc;
	int entered;

	bc = cpumem_enter(mb->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	entered = !bc->mbc_closed && !bc->mbc_updtclosed;
	if (entered) {
		bc->mbc_updtrefs++;
		if (flags != NULL)
			*flags = READ_ONCE(mp->mnt_io_flags);
	}
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mb->mb_cpus, bc);
	return entered;
}

/*
 * The caller keeps a storage reference and holds no inode, I/O or generic
 * busy reference across this wait. An unmount must be able to drain those
 * while new readers are blocked. Success joins the same reader count as
 * the nonblocking entry. A shutdown gate keeps the caller asleep until the
 * mount is unmounted. An unmounted mount returns EBUSY.
 */
int
vfs_mount_read_wait(struct mount *mp, u_int *flags)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	int error = 0;

	if (vfs_mount_read_enter(mp, flags))
		return 0;
	mtx_enter(&mb->mb_updtmtx);
	for (;;) {
		if (READ_ONCE(mp->mnt_flag) & MNT_UNMOUNT) {
			error = EBUSY;
			break;
		}
		if (vfs_mount_read_enter(mp, flags))
			break;
		KASSERT(mb->mb_readwaiters != UINT_MAX);
		mb->mb_readwaiters++;
		msleep(&mb->mb_updtmtx, &mb->mb_updtmtx, PWAIT,
		    "vfspolicy", 0);
		mb->mb_readwaiters--;
	}
	mtx_leave(&mb->mb_updtmtx);
	return error;
}

void
vfs_mount_read_leave(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_busy_cpu *bc;

	bc = cpumem_enter(mb->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	if (!bc->mbc_closed && !bc->mbc_updtclosed) {
		bc->mbc_updtrefs--;
		mtx_leave(&bc->mbc_mtx);
		/* cpumem_leave is a no-op. This may release the mount. */
		return;
	}
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mb->mb_cpus, bc);

	/* The reader stays counted until the drain mutex covers its wakeup. */
	mtx_enter(&mb->mb_updtmtx);
	bc = cpumem_enter(mb->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	bc->mbc_updtrefs--;
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mb->mb_cpus, bc);
	wakeup(&mb->mb_updtmtx);
	mtx_leave(&mb->mb_updtmtx);
	/* No mount or bucket access follows the last release. */
}

static void
vfs_mount_read_gate(struct mount *mp, int closed)
{
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;

	MUTEX_ASSERT_LOCKED(&mp->mnt_busy->mb_updtmtx);
	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		bc->mbc_updtclosed = closed || mp->mnt_busy->mb_shutdown;
		mtx_leave(&bc->mbc_mtx);
	}
}

static uint64_t
vfs_mount_read_count(struct mount *mp)
{
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;
	uint64_t refs = 0;

	MUTEX_ASSERT_LOCKED(&mp->mnt_busy->mb_updtmtx);
	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		KASSERT(bc->mbc_closed || bc->mbc_updtclosed);
		refs += bc->mbc_updtrefs;
		mtx_leave(&bc->mbc_mtx);
	}
	return refs;
}

/* Both closers use this wait and last-release handshake. */
static int
vfs_mount_read_drain(struct mount *mp, int wait)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;

	MUTEX_ASSERT_LOCKED(&mb->mb_updtmtx);
	while (vfs_mount_read_count(mp) != 0) {
		if (!wait)
			return EBUSY;
		msleep(&mb->mb_updtmtx, &mb->mb_updtmtx, PWAIT,
		    "vfsread", 0);
	}
	/* Every reader has completed its decrement and wakeup. */
	CPUMEM_FOREACH(bc, &cmi, mb->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		bc->mbc_updtrefs = 0;
		mtx_leave(&bc->mbc_mtx);
	}
	return 0;
}

/* Callers drop inode locks and policy references before closing readers. */
void
vfs_mount_read_block(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;

	mtx_enter(&mb->mb_updtmtx);
	KASSERT(mb->mb_blockers != UINT_MAX);
	if (mb->mb_blockers++ == 0)
		vfs_mount_read_gate(mp, 1);
	(void)vfs_mount_read_drain(mp, 1);
	mtx_leave(&mb->mb_updtmtx);
}

/* Store the policy after installation or rollback, before reopening any CPU. */
void
vfs_mount_read_publish(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
#ifdef UPC
	struct vnode *vp;
#endif
	u_int flags;

	mtx_enter(&mb->mb_updtmtx);
	KASSERT(mb->mb_blockers != 0);
	if (--mb->mb_blockers == 0) {
		KASSERT(vfs_mount_read_count(mp) == 0);
		flags = READ_ONCE(mp->mnt_flag) &
		    (MNT_RDONLY | MNT_NOATIME | MNT_SYNCHRONOUS | MNT_ASYNC);
#ifdef UPC
		/* Insertion samples this state under the list mutex. */
		mtx_enter(&mp->mnt_vnodelock);
		TAILQ_FOREACH(vp, &mp->mnt_vnodelist, v_mntvnodes)
			vnode_read_policy(vp, flags);
#endif
		membar_producer();
		WRITE_ONCE(mp->mnt_io_flags, flags);
#ifdef UPC
		mtx_leave(&mp->mnt_vnodelock);
#endif
		vfs_mount_read_gate(mp, 0);
		if (mb->mb_readwaiters != 0)
			wakeup(&mb->mb_updtmtx);
	}
	mtx_leave(&mb->mb_updtmtx);
}

#ifdef DIAGNOSTIC
void
vfs_assert_mount_blocked(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;

	mtx_enter(&mb->mb_updtmtx);
	KASSERT(mb->mb_blockers != 0);
	KASSERT(vfs_mount_read_count(mp) == 0);
	mtx_leave(&mb->mb_updtmtx);
}
#endif

/* Unlock the root inode before waiting for readers to leave. */
void
vfs_mount_update_enter(struct mount *mp)
{
	rw_enter_write(&mp->mnt_updtlock);
	vfs_mount_read_block(mp);
}

void
vfs_mount_update_leave(struct mount *mp)
{
	rw_assert_wrlock(&mp->mnt_updtlock);
	vfs_mount_read_publish(mp);
	rw_exit_write(&mp->mnt_updtlock);
}

/*
 * sys_mount blocks readers before reacquiring the root inode and keeps them
 * blocked until the new policy is installed or the old policy restored.
 * Readers may therefore wait for an inode without blocking an updater that
 * already holds it. A fresh mount has no namespace readers yet.
 */
int
VFS_MOUNT(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT((mp->mnt_flag & MNT_UPDATE) == 0 ||
	    rw_write_held(&mp->mnt_updtlock));
	return (*mp->mnt_op->vfs_mount)(mp, path, data, ndp, p);
}


/*
 * Kernel-locked callers read the effective policy in mnt_flag. Apply or roll
 * back an update using the configured policy so an overlapping synchronous
 * operation cannot restore an obsolete ASYNC flag. The updater keeps I/O
 * blocked and the mount referenced.
 */
int
vfs_mount_flags(struct mount *mp)
{
	int flags;

	mtx_enter(&mp->mnt_mtx);
	flags = READ_ONCE(mp->mnt_flag);
	if (mp->mnt_syncers != 0)
		flags = (flags & ~MNT_ASYNC) | mp->mnt_sync_async;
	mtx_leave(&mp->mnt_mtx);
	return flags;
}

void
vfs_mount_set_flags(struct mount *mp, int flags)
{
	KERNEL_ASSERT_LOCKED();

	mtx_enter(&mp->mnt_mtx);
	if (mp->mnt_syncers != 0) {
		mp->mnt_sync_async = flags & MNT_ASYNC;
		flags &= ~MNT_ASYNC;
	}
	WRITE_ONCE(mp->mnt_flag, flags);
	mtx_leave(&mp->mnt_mtx);
}

/*
 * A shared mount busy reference allows sync to overlap another sync or mount
 * update. mnt_mtx protects the count of active syncs. If MNT_ASYNC is still
 * set, sync waits for older I/O before calling VFS_SYNC. Once it clears, that
 * I/O has already drained. No extra mutex is held across VFS_SYNC. A
 * synchronous mount needs no wait for policy readers here.
 */
void
vfs_sync_enter(struct mount *mp)
{
	int blocked;

	mtx_enter(&mp->mnt_mtx);
	KASSERT(mp->mnt_syncers != UINT_MAX);
	if (mp->mnt_syncers++ == 0)
		mp->mnt_sync_async = READ_ONCE(mp->mnt_flag) & MNT_ASYNC;
	blocked = (READ_ONCE(mp->mnt_flag) & MNT_ASYNC) != 0;
	mtx_leave(&mp->mnt_mtx);
	if (blocked) {
		vfs_mount_read_block(mp);
		mtx_enter(&mp->mnt_mtx);
		atomic_clearbits_int(&mp->mnt_flag, MNT_ASYNC);
		mtx_leave(&mp->mnt_mtx);
		vfs_mount_read_publish(mp);
	}
}

void
vfs_sync_leave(struct mount *mp)
{
	int blocked;

	mtx_enter(&mp->mnt_mtx);
	KASSERT(mp->mnt_syncers != 0);
	blocked = mp->mnt_syncers == 1 && mp->mnt_sync_async != 0;
	if (blocked) {
		mtx_leave(&mp->mnt_mtx);
		vfs_mount_read_block(mp);
		mtx_enter(&mp->mnt_mtx);
	}
	/*
	 * Another sync or remount can change mnt_syncers and mnt_sync_async
	 * during the wait.
	 */
	if (--mp->mnt_syncers == 0) {
		if (mp->mnt_sync_async != 0)
			atomic_setbits_int(&mp->mnt_flag, MNT_ASYNC);
		else
			atomic_clearbits_int(&mp->mnt_flag, MNT_ASYNC);
		mp->mnt_sync_async = 0;
	}
	mtx_leave(&mp->mnt_mtx);
	if (blocked)
		vfs_mount_read_publish(mp);
}

/* The covered vnode interlock transfers selection to a mount reference. */
struct mount *
vfs_mountedhere_ref(struct vnode *vp)
{
	struct mount *mp;

	vnode_interlock_enter(vp);
	mp = vp->v_mountedhere;
	if (mp != NULL)
		vfs_mount_take(mp);
	mtx_leave(&vp->v_interlock);
	return mp;
}

struct mount *
vfs_mount_take(struct mount *mp)
{
	refcnt_take(&mp->mnt_refs);
	return (mp);
}

void
vfs_mount_rele(struct mount *mp)
{
	if (refcnt_rele(&mp->mnt_refs)) {
		vn_syncer_mount_fini(mp);
		cpumem_free(mp->mnt_busy->mb_cpus, M_MOUNT,
		    sizeof(struct vfs_busy_cpu));
		free(mp->mnt_busy, M_MOUNT, sizeof(*mp->mnt_busy));
		free(mp, M_MOUNT, sizeof(*mp));
	}
}

/*
 * Release a mount point.
 */
void
vfs_mount_free(struct mount *mp)
{
#ifdef BIO_PROVIDER_ENABLED
	KASSERT(mp->mnt_io_devvp == NULL);
	KASSERT(mp->mnt_io_ops == NULL);
#endif
	atomic_setbits_int(&mp->mnt_flag, MNT_UNMOUNT);
	/*
	 * A failed mount was never linked into mountlist and has dropped its
	 * initial busy reference.
	 */
	vfs_busy_gate(mp, 1);
	mtx_enter(&mp->mnt_busy->mb_mtx);
	KASSERT(vfs_busy_count(mp) == 0);
	mtx_leave(&mp->mnt_busy->mb_mtx);
	mtx_enter(&mp->mnt_busy->mb_updtmtx);
	vfs_mount_read_gate(mp, 1);
	KASSERT(vfs_mount_read_count(mp) == 0);
	mtx_leave(&mp->mnt_busy->mb_updtmtx);
	atomic_dec_int(&mp->mnt_vfc->vfc_refcount);
	vfs_mount_rele(mp);
}

static int
vfs_busy_drain(struct mount *mp, int flags)
{
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;
	int error;

	vfs_busy_gate(mp, 1);
	mtx_enter(&mp->mnt_busy->mb_mtx);
	while (vfs_busy_count(mp) != 0) {
		if (!ISSET(flags, VB_WAIT)) {
			mtx_leave(&mp->mnt_busy->mb_mtx);
			vfs_busy_gate(mp, 0);
			return EBUSY;
		}
		msleep(mp->mnt_busy, &mp->mnt_busy->mb_mtx, PWAIT,
		    "vfsdrain", 0);
	}
	/* The per-CPU counts are reset after every reader finishes leaving. */
	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		bc->mbc_refs = 0;
		mtx_leave(&bc->mbc_mtx);
	}
	mtx_leave(&mp->mnt_busy->mb_mtx);
	mtx_enter(&mp->mnt_busy->mb_updtmtx);
	error = vfs_mount_read_drain(mp, ISSET(flags, VB_WAIT));
	mtx_leave(&mp->mnt_busy->mb_updtmtx);
	if (error)
		vfs_busy_gate(mp, 0);
	return error;
}

/*
 * The creator alone holds mnt_lock for reading. Other readers use the per-CPU
 * counts.
 */
void
vfs_mount_exclusive(struct mount *mp)
{
	KASSERT(mp->mnt_busy->mb_creator == curproc);
	if (rw_enter(&mp->mnt_lock, RW_UPGRADE | RW_NOSLEEP) != 0)
		panic("vfs_mount_exclusive: shared mount lock");
	(void)vfs_busy_drain(mp, VB_WAIT);
}

/*
 * If undo fails, the mount remains live. Retry the root lookup before
 * attaching it.
 */
void
vfs_mount_shared(struct mount *mp)
{
	KASSERT(mp->mnt_busy->mb_creator == curproc);
	KASSERT(mp->mnt_busy->mb_borrows == 0);
	vfs_busy_gate(mp, 0);
	(void)rw_enter(&mp->mnt_lock, RW_DOWNGRADE);
}

void
vfs_mount_finish(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(mp->mnt_busy->mb_creator == curproc);
	mp->mnt_busy->mb_creator = NULL;
	rw_exit_read(&mp->mnt_lock);
}

void
vfs_mount_discard(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(mp->mnt_busy->mb_creator == curproc);

	if (!rw_write_held(&mp->mnt_lock))
		vfs_mount_exclusive(mp);
	KASSERT(mp->mnt_busy->mb_borrows == 0);

	mp->mnt_busy->mb_creator = NULL;
	atomic_setbits_int(&mp->mnt_flag, MNT_UNMOUNT);
	vfs_unbusy(mp);
	vfs_mount_free(mp);
}

/*
 * A busy reference keeps the mount alive. Callers protect the initial pointer
 * with the kernel lock, a live vnode, or a mount reference. Readers delay
 * unmount without changing mnt_refs or mnt_lock. A blocked reader keeps its
 * storage reference through the final access to the rwlock.
 */
int
vfs_busy(struct mount *mp, int flags)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	int rwflags = ISSET(flags, VB_WRITE) ? RW_WRITE : RW_READ;
	int error = 0;
#ifdef WITNESS
	int lopflags = LOP_NEWORDER;

	if (ISSET(flags, VB_DUPOK))
		lopflags |= LOP_DUPOK;
#endif

	if (!ISSET(flags, VB_WAIT))
		rwflags |= RW_NOSLEEP;
#ifdef WITNESS
	if (ISSET(flags, VB_DUPOK))
		rwflags |= RW_DUPOK;
#endif
	if (!ISSET(flags, VB_WRITE)) {
		if (ISSET(flags, VB_DEVICE)) {
			/*
			 * The device can still point to the filesystem that
			 * VFS_MOUNT is setting up.
			 */
			KERNEL_ASSERT_LOCKED();
			if (mp->mnt_busy->mb_creator != NULL &&
			    mp->mnt_busy->mb_creator != curproc)
				return EBUSY;
		}
		if (vfs_busy_read_try(mp)) {
			goto read_admitted;
		}
		if (READ_ONCE(mb->mb_shutdown)) {
			if (!ISSET(flags, VB_WAIT))
				return EBUSY;
			vfs_mount_take(mp);
			goto shutdown_wait;
		}
		/*
		 * During mount rollback, the creating thread may take a nested
		 * read while it holds the mount write lock.
		 */
		if (rw_write_held(&mp->mnt_lock) &&
		    mp->mnt_busy->mb_creator == curproc) {
			KASSERT(mp->mnt_busy->mb_borrows != UINT_MAX);
			mp->mnt_busy->mb_borrows++;
			return 0;
		}
		if (!ISSET(flags, VB_WAIT)) {
			return EBUSY;
		}
	}

	vfs_mount_take(mp);
	if (rw_enter(&mp->mnt_lock, rwflags) != 0) {
		error = EBUSY;
		goto out;
	}
	if (ISSET(mp->mnt_flag, MNT_UNMOUNT)) {
		rw_exit(&mp->mnt_lock);
		error = EBUSY;
		goto out;
	}
	if (READ_ONCE(mb->mb_shutdown)) {
		rw_exit(&mp->mnt_lock);
		goto shutdown_wait;
	}
	if (!ISSET(flags, VB_WRITE)) {
		/*
		 * The shared mount lock excludes a writer while converting
		 * the reference. Shutdown can still block new readers.
		 */
		if (!vfs_busy_read_try(mp)) {
			if (!READ_ONCE(mb->mb_shutdown))
				panic("vfs_busy: closed shared admission");
			rw_exit_read(&mp->mnt_lock);
			goto shutdown_wait;
		}
		rw_exit_read(&mp->mnt_lock);
		vfs_mount_rele(mp);
		goto read_admitted;
	}

	error = vfs_busy_drain(mp, flags);
	if (error)
		rw_exit_write(&mp->mnt_lock);
	goto out;

shutdown_wait:
	/*
	 * Retry callers may still hold a covered vnode lock. Keep them asleep
	 * until that mount disappears, without holding its writer lock.
	 */
	error = EBUSY;
	if (ISSET(flags, VB_WAIT)) {
		mtx_enter(&mb->mb_updtmtx);
		while (!ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT)) {
			KASSERT(mb->mb_readwaiters != UINT_MAX);
			mb->mb_readwaiters++;
			msleep(&mb->mb_updtmtx, &mb->mb_updtmtx, PWAIT,
			    "vfsdown", 0);
			mb->mb_readwaiters--;
		}
		mtx_leave(&mb->mb_updtmtx);
	}
out:
	vfs_mount_rele(mp);
	return error;
read_admitted:
#ifdef WITNESS
	if (ISSET(flags, VB_WAIT))
		WITNESS_CHECKORDER(&mp->mnt_lock.rwl_lock_obj, lopflags, NULL);
	WITNESS_LOCK(&mp->mnt_lock.rwl_lock_obj, lopflags);
#endif
	return 0;
}

void
vfs_unbusy(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_busy_cpu *bc;

	if (rw_write_held(&mp->mnt_lock)) {
		if (mb->mb_borrows != 0) {
			mb->mb_borrows--;
			return;
		}
		if (!ISSET(mp->mnt_flag, MNT_UNMOUNT))
			vfs_busy_gate(mp, 0);
		else
			vfs_mount_read_wake(mp);
		rw_exit_write(&mp->mnt_lock);
		return;
	}
	WITNESS_UNLOCK(&mp->mnt_lock.rwl_lock_obj, 0);
	bc = cpumem_enter(mb->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	if (!bc->mbc_closed) {
		bc->mbc_refs--;
		mtx_leave(&bc->mbc_mtx);
		/*
		 * cpumem_leave() is a no-op at this pin. Do not fetch
		 * mb_cpus or touch the mount after this unlock.
		 */
		return;
	}
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mb->mb_cpus, bc);

	/*
	 * The reader remains counted until the drain mutex protects its
	 * wakeup.
	 */
	mtx_enter(&mb->mb_mtx);
	bc = cpumem_enter(mb->mb_cpus);
	mtx_enter(&bc->mbc_mtx);
	bc->mbc_refs--;
	mtx_leave(&bc->mbc_mtx);
	cpumem_leave(mb->mb_cpus, bc);
	wakeup(mb);
	mtx_leave(&mb->mb_mtx);
}

/* Diagnostics freeze all local balances in CPU order and unlock in reverse. */
int
vfs_isbusy(struct mount *mp)
{
	struct vfs_busy_cpu *bc, *last = NULL, *prev;
	struct cpumem_iter cmi;
	uint64_t refs = 0, readers = 0;

	if (rw_status(&mp->mnt_lock) != 0)
		return 1;
	mtx_enter(&mp->mnt_busy->mb_mtx);
	CPUMEM_FOREACH(bc, &cmi, mp->mnt_busy->mb_cpus) {
		mtx_enter(&bc->mbc_mtx);
		refs += bc->mbc_refs;
		readers += bc->mbc_updtrefs;
		last = bc;
	}
	for (bc = last; bc != NULL; bc = prev) {
		prev = bc->mbc_prev;
		mtx_leave(&bc->mbc_mtx);
	}
	mtx_leave(&mp->mnt_busy->mb_mtx);
	return refs != 0 || readers != 0;
}

#ifdef WITNESS
void
vfs_assert_busy(struct mount *mp)
{
	witness_assert(&mp->mnt_lock.rwl_lock_obj, LA_LOCKED);
}
#endif

/*
 * Lookup a filesystem type, and if found allocate and initialize
 * a mount structure for it.
 *
 * Devname is usually updated by mount(8) after booting.
 */
int
vfs_rootmountalloc(char *fstypename, char *devname, struct mount **mpp)
{
	struct vfsconf *vfsp;
	struct mount *mp;

	vfsp = vfs_byname(fstypename);
	if (vfsp == NULL)
		return (ENODEV);
	mp = vfs_mount_alloc(NULL, vfsp);
	atomic_setbits_int(&mp->mnt_flag, MNT_RDONLY);
	mp->mnt_stat.f_mntonname[0] = '/';
	strlcpy(mp->mnt_stat.f_mntfromname, devname, MNAMELEN);
	strlcpy(mp->mnt_stat.f_mntfromspec, devname, MNAMELEN);
	*mpp = mp;
	return (0);
 }

/*
 * Lookup a mount point by filesystem identifier.
 */
struct mount *
vfs_getvfs(fsid_t *fsid)
{
	struct mount *mp;

	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (mp->mnt_stat.f_fsid.val[0] == fsid->val[0] &&
		    mp->mnt_stat.f_fsid.val[1] == fsid->val[1]) {
			return (mp);
		}
	}

	return (NULL);
}

#ifdef NFSSERVER
/*
 * Select the mount under the list mutex. If an update is in progress,
 * keep the mount allocated while waiting without the mutex. The caller
 * holds no vnode and must call vfs_mount_read_leave() on success.
 */
struct mount *
vfs_getvfs_read(fsid_t *fsid)
{
	struct mount *mp;
	int error;

	mtx_enter(&mountlist_mtx);
	mp = vfs_getvfs(fsid);
	if (mp == NULL || vfs_mount_read_enter(mp, NULL)) {
		mtx_leave(&mountlist_mtx);
		return mp;
	}
	vfs_mount_take(mp);
	mtx_leave(&mountlist_mtx);
	error = vfs_mount_read_wait(mp, NULL);
	vfs_mount_rele(mp);
	return error ? NULL : mp;
}
#endif

/*
 * Get a new unique fsid
 */
void
vfs_getnewfsid(struct mount *mp)
{
	static u_short xxxfs_mntid;

	fsid_t tfsid;
	int mtype;

	mtype = mp->mnt_vfc->vfc_typenum;
	mp->mnt_stat.f_fsid.val[0] = makedev(nblkdev + mtype, 0);
	mp->mnt_stat.f_fsid.val[1] = mtype;
	if (xxxfs_mntid == 0)
		++xxxfs_mntid;
	tfsid.val[0] = makedev(nblkdev + mtype, xxxfs_mntid);
	tfsid.val[1] = mtype;
	if (!TAILQ_EMPTY(&mountlist)) {
		while (vfs_getvfs(&tfsid)) {
			tfsid.val[0]++;
			xxxfs_mntid++;
		}
	}
	mp->mnt_stat.f_fsid.val[0] = tfsid.val[0];
}

/*
 * Set vnode attributes to VNOVAL
 */
void
vattr_null(struct vattr *vap)
{

	vap->va_type = VNON;
	/*
	 * Don't get fancy: u_quad_t = u_int = VNOVAL leaves the u_quad_t
	 * with 2^31-1 instead of 2^64-1.  Just write'm out and let
	 * the compiler do its job.
	 */
	vap->va_mode = VNOVAL;
	vap->va_nlink = VNOVAL;
	vap->va_uid = VNOVAL;
	vap->va_gid = VNOVAL;
	vap->va_fsid = VNOVAL;
	vap->va_fileid = VNOVAL;
	vap->va_size = VNOVAL;
	vap->va_blocksize = VNOVAL;
	vap->va_atime.tv_sec = VNOVAL;
	vap->va_atime.tv_nsec = VNOVAL;
	vap->va_mtime.tv_sec = VNOVAL;
	vap->va_mtime.tv_nsec = VNOVAL;
	vap->va_ctime.tv_sec = VNOVAL;
	vap->va_ctime.tv_nsec = VNOVAL;
	vap->va_gen = VNOVAL;
	vap->va_flags = VNOVAL;
	vap->va_rdev = VNOVAL;
	vap->va_bytes = VNOVAL;
	vap->va_filerev = VNOVAL;
	vap->va_vaflags = 0;
}

/*
 * Routines having to do with the management of the vnode table.
 */
long numvnodes;

/* Counts completed fresh objects and outstanding pool requests. */
static u_int vnode_alloc_slots;

/* The reservation counts this vnode before pool_get can sleep. */
static int
vnode_alloc_reserve(void)
{
	u_int count, limit, seen, target;

	count = READ_ONCE(vnode_alloc_slots);
	for (;;) {
		target = READ_ONCE(maxvnodes);
		/*
		 * Small targets still leave room for concurrent short-lived
		 * reservations.
		 */
		limit = target < 16 ? target + 16 : 2 * target;
		if (count == INT_MAX ||
		    (count >= limit && READ_ONCE(vnode_listmap) != 0))
			return 0;
		seen = atomic_cas_uint(&vnode_alloc_slots, count, count + 1);
		if (seen == count)
			return 1;
		count = seen;
	}
}

/*
 * A scan stops at its original tail or at the budget for this free-list class.
 * Keep its class visible until the filesystem accepts or rejects the claim.
 */
static struct vnode *
vnode_getfree_home(struct vnode_free_shard *home, int held, long *remaining)
{
	struct freelst *list = &home->vfs_list[held];
	struct vnode *vp, *last = NULL;
	int locked, stop;

	while (*remaining > 0) {
		mtx_enter(&home->vfs_mtx);
		vp = TAILQ_FIRST(list);
		if (vp == NULL) {
			mtx_leave(&home->vfs_mtx);
			break;
		}
		(*remaining)--;
		if (last == NULL)
			last = TAILQ_LAST(list, freelst);
		stop = vp == last;

		vnode_interlock_enter(vp);
		KASSERT(vp->v_usecount == 0);
		KASSERT(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST);
		if ((vp->v_lflag & (VXLOCK | VRECYCLE)) ||
		    vp->v_lflag >= VCURSORREF || vp->v_inactcount ||
		    vp->v_getcount) {
			TAILQ_REMOVE(list, vp, v_freelist);
			TAILQ_INSERT_TAIL(list, vp, v_freelist);
			mtx_leave(&vp->v_interlock);
			mtx_leave(&home->vfs_mtx);
		} else {
			vp->v_lflag |= VRECYCLE;
			home->vfs_queries[held]++;
			vnode_list_remove(home, vp, held);
			atomic_clearbits_int(&vp->v_bioflag, VBIOONFREELIST);
			mtx_leave(&vp->v_interlock);
			mtx_leave(&home->vfs_mtx);
			locked = VOP_ISLOCKED(vp);

			mtx_enter(&home->vfs_mtx);
			if (locked) {
				vnode_interlock_enter(vp);
				KASSERT(vp->v_usecount == 0);
				KASSERT(!(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST));
				KASSERT(vp->v_lflag & VRECYCLE);
				vp->v_lflag &= ~VRECYCLE;
				if (vp->v_lflag & VXWANT) {
					vp->v_lflag &= ~VXWANT;
					wakeup(vp);
				}
				vnode_list_insert(home, vp,
				    atomic_load_int(&vp->v_holdcnt) != 0, 0);
				atomic_setbits_int(&vp->v_bioflag, VBIOONFREELIST);
				mtx_leave(&vp->v_interlock);
			}
			if (--home->vfs_queries[held] == 0 && TAILQ_EMPTY(list))
				atomic_clearbits_int(&vnode_listmap,
				    vnode_listbit(home, held));
			mtx_leave(&home->vfs_mtx);
			if (!locked)
				return vp;
		}

		if (stop)
			break;
	}
	return NULL;
}

/* Rotate the starting home and exhaust one class before trying the other. */
static struct vnode *
vnode_getfree(int held)
{
	static u_int hand;
	struct vnode_free_shard *home;
	struct vnode *vp;
	long remaining;
	u_int i, index, local, start, pass;

	local = cpu_number() & (VNODE_FREE_SHARDS - 1);
	start = atomic_inc_int_nv(&hand);
	for (pass = 0; pass < 2; pass++, held ^= 1) {
		remaining = READ_ONCE(numvnodes);
		for (i = 0; i <= VNODE_FREE_SHARDS && remaining > 0; i++) {
			index = i == 0 ? local :
			    (start + i - 1) & (VNODE_FREE_SHARDS - 1);
			if (i != 0 && index == local)
				continue;
			home = &vnode_free_shards[index];
			if ((READ_ONCE(vnode_listmap) &
			    vnode_listbit(home, held)) == 0)
				continue;
			vp = vnode_getfree_home(home, held, &remaining);
			if (vp != NULL)
				return vp;
		}
	}
	return NULL;
}

/*
 * Return the next vnode from the free list.
 */
int
getnewvnode(enum vtagtype tag, struct mount *mp, const struct vops *vops,
    struct vnode **vpp)
{
	struct proc *p = curproc;
	u_int listmap, target, seen, wanted, alternate;
	long count;
	int fresh, held;
	static u_int toggle;
	struct vnode *vp;
	int64_t numbufs;


	/*
	 * allow maxvnodes to increase if the buffer cache itself
	 * is big enough to justify it. (we don't shrink it ever)
	 */
	numbufs = bufcache_numbufs();
	wanted = MIN(numbufs, INT_MAX);
	target = READ_ONCE(maxvnodes);
	while (target < wanted) {
		seen = atomic_cas_uint((volatile u_int *)&maxvnodes,
		    target, wanted);
		if (seen == target) {
			target = wanted;
			break;
		}
		target = seen;
	}

	/*
	 * Prefer fresh vnodes below the target or when both lists are empty.
	 * Alternate on held-only lists to preserve cached buffers.
	 * Above the fallback limit, grow only when both classes are empty.
	 */
	count = READ_ONCE(numvnodes);
	alternate = (atomic_inc_int_nv(&toggle) & 1) && count / 2 <= target;
	listmap = READ_ONCE(vnode_listmap);
	held = (listmap & ((1U << VNODE_FREE_SHARDS) - 1)) == 0;
	fresh = (count < target || listmap == 0 || (held && alternate)) &&
	    vnode_alloc_reserve();
	vp = fresh ? NULL : vnode_getfree(held);
	if (vp == NULL) {
		if (!fresh && !vnode_alloc_reserve()) {
			tablefull("vnode");
			*vpp = NULL;
			return ENFILE;
		}
		vp = pool_get(&vnode_pool, PR_WAITOK | PR_ZERO);
		RBT_INIT(buf_rb_bufs, &vp->v_bufs_tree);
		cache_tree_init(&vp->v_nc_tree);
		cache_smr_init(&vp->v_nc_smr);
		mtx_init(&vp->v_cache_dst_mtx, IPL_NONE);
		TAILQ_INIT(&vp->v_cache_dst);
		/*
		 * Survives vnode reuse because waiters from the previous use
		 * can still return.
		 */
		mtx_init(&vp->v_interlock, IPL_BIO);
		mtx_init(&vp->v_output_mtx, IPL_BIO);
		mtx_init(&vp->v_buf_mtx, IPL_BIO);
#ifdef UPC
		rw_init(&vp->v_iolock, "upcio");
#endif
		atomic_inc_long((volatile unsigned long *)&numvnodes);
		vp->v_lflag = VRECYCLE;
	} else {
		if (vp->v_type != VBAD) {
			int legacy = 0;

			if (vp->v_type == VCHR || vp->v_type == VBLK ||
			    (vp->v_op->vop_flags &
			    (VOP_RECLAIM_MPSAFE | VOP_INACTIVE_MPSAFE)) !=
			    (VOP_RECLAIM_MPSAFE | VOP_INACTIVE_MPSAFE)) {
				legacy = vfs_kernel_enter();
			}
			(void)vgonel_mode(vp, p, VGONE_RESERVED);
			if (legacy)
				KERNEL_UNLOCK();
		}
#ifdef DIAGNOSTIC
		if (vp->v_data) {
			vprint("cleaned vnode", vp);
			panic("cleaned vnode isn't");
		}
		if (vnumoutput(vp) != 0)
			panic("Clean vnode has pending I/O's");
#endif
		KASSERT(vp->v_exec_refs == 0);
		KASSERT(vp->v_rename == 0);
		KASSERT(vp->v_quota_refs == 0);
		vp->v_flag = 0;
		vp->v_socket = NULL;
	}
	/*
	 * No buffer list from the previous use of this vnode remains active.
	 */
	mtx_enter(&vp->v_buf_mtx);
	KASSERT(vp->v_numclean == 0 && vp->v_numdirty == 0 &&
	    vp->v_numscans == 0);
	KASSERT(LIST_EMPTY(&vp->v_cleanblkhd));
	KASSERT(LIST_EMPTY(&vp->v_dirtyblkhd));
#ifdef UPC
	/* LOGICAL writeback counts must be zero before vnode reuse. */
	if (vnode_uvm(vp) != NULL) {
		KASSERT(vp->v_syncer_dirty == 0);
		vp->v_syncer_dirty = 0;
		KASSERT(vp->v_syncer_retained == 0);
		vp->v_syncer_retained = 0;
	}
#endif
	mtx_leave(&vp->v_buf_mtx);
	/*
	 * No output requests or waiters remain from the previous use of this
	 * vnode.
	 */
	mtx_enter(&vp->v_output_mtx);
	KASSERT(vp->v_numoutput == 0 && vp->v_iowait == 0);
	mtx_leave(&vp->v_output_mtx);
	vbioerror_clear(vp);
	/* All writes for the old vnode have finished reporting errors. */
	WRITE_ONCE(vp->v_wb_err, 0);
	WRITE_ONCE(vp->v_attrflags, 0);
#ifdef UPC
	KASSERT(vp->v_ioproc == NULL &&
	    vp->v_writeflags == 0 &&
	    vp->v_backing_file == 0);
	/* Preserve v_ioseq, including permanent saturation, across reuse. */
	KASSERT(vp->v_ioreaders == 0);
	/* Clear the deadline. Preserve v_attrseq across reuse. */
	WRITE_ONCE(vp->v_attrexpire, 0);
	KASSERT(vp->v_event == NULL);
	uvm_pc_dirty_vnode_init(vp);
#endif
	cache_purge(vp);
	KASSERT(vp->v_nc_smr.root == NULL && vp->v_fpl_writers == 0);
	vp->v_type = VNON;
	vp->v_tag = tag;
	vp->v_op = vops;
	insmntque(vp, mp);
	vnode_interlock_enter(vp);
	/*
	 * The vnode is new or recycled. No other reference can race this
	 * store.
	 */
	KASSERT(vp->v_getcount == 0 && vp->v_getstate == 0 &&
	    vp->v_inactcount == 0 && vp->v_reclaimproc == NULL);
	WRITE_ONCE(vp->v_usecount, 1);
	vp->v_data = NULL;
	KASSERT(vp->v_lflag & VRECYCLE);
	vp->v_lflag &= ~VRECYCLE;
	if (vp->v_lflag & VXWANT) {
		vp->v_lflag &= ~VXWANT;
		wakeup(vp);
	}
	mtx_leave(&vp->v_interlock);
	*vpp = vp;
	return (0);
}

/*
 * Move a vnode from one mount queue to another.
 */
void
insmntque(struct vnode *vp, struct mount *mp)
{
	struct mount *oldmp;
	struct vfs_vnode_marker *marker;

	cache_fpl_write_begin(vp);
	oldmp = vp->v_mount;
	if (oldmp != NULL) {
		mtx_enter(&oldmp->mnt_vnodelock);
		LIST_FOREACH(marker, &oldmp->mnt_vnode_markers, vm_entry) {
			if (marker->vm_next == vp)
				marker->vm_next = TAILQ_NEXT(vp, v_mntvnodes);
		}
		TAILQ_REMOVE(&oldmp->mnt_vnodelist, vp, v_mntvnodes);
		vn_syncer_setmount(vp, NULL);
		mtx_leave(&oldmp->mnt_vnodelock);
	}
	if (mp != NULL) {
		mtx_enter(&mp->mnt_vnodelock);
		vn_syncer_setmount(vp, mp);
#ifdef UPC
		vnode_read_policy(vp, READ_ONCE(mp->mnt_io_flags));
#endif
		TAILQ_INSERT_TAIL(&mp->mnt_vnodelist, vp, v_mntvnodes);
		mtx_leave(&mp->mnt_vnodelock);
	}
	cache_fpl_write_end(vp);
}

/*
 * Create a vnode for a block device.
 * Used for root filesystem, argdev, and swap areas.
 * Also used for memory file system special devices.
 */
int
bdevvp(dev_t dev, struct vnode **vpp)
{
	return (getdevvp(dev, vpp, VBLK));
}

/*
 * Create a vnode for a character device.
 * Used for console handling.
 */
int
cdevvp(dev_t dev, struct vnode **vpp)
{
	return (getdevvp(dev, vpp, VCHR));
}

/*
 * Create a vnode for a device.
 * Used by bdevvp (block device) for root file system etc.,
 * and by cdevvp (character device) for console.
 */
int
getdevvp(dev_t dev, struct vnode **vpp, enum vtype type)
{
	struct vnode *vp;
	int error;

	if (dev == NODEV) {
		*vpp = NULL;
		return (0);
	}

	if ((*vpp = getdevalias(dev, type)) != NULL)
		return (0);

	error = getnewvnode(VT_NON, NULL, &spec_vops, &vp);
	if (error) {
		*vpp = NULL;
		return (error);
	}
	vp->v_type = type;
	checkalias(vp, dev);
	if (vp->v_type == VCHR && cdevsw[major(vp->v_rdev)].d_type == D_TTY)
		vp->v_flag |= VISTTY;
	*vpp = vp;
	return (0);
}

/*
 * Check to see if the new vnode represents a special device
 * for which we already have a vnode (either because of
 * bdevvp() or because of a different vnode representing the
 * same special device). If such an alias exists, link the new
 * vnode into the alias list.
 */
void
checkalias(struct vnode *nvp, dev_t nvp_rdev)
{
	struct proc *p = curproc;
	struct vnode *vp;
	struct vnodechain *vchain;
	u_int vpid;

	if (nvp->v_type != VBLK && nvp->v_type != VCHR)
		return;

	vchain = &speclisth[SPECHASH(nvp_rdev)];
loop:
	SLIST_FOREACH(vp, vchain, v_specnext) {
		if (nvp_rdev != vp->v_rdev || nvp->v_type != vp->v_type) {
			continue;
		}
		/*
		 * Alias, but not in use, so flush it out.
		 */
		if (vp->v_usecount == 0) {
			vgonel(vp, p);
			goto loop;
		}
		vpid = vp->v_id;
		if (vget(vp, LK_EXCLUSIVE)) {
			goto loop;
		}
		if (vpid != vp->v_id) {
			vput(vp);
			goto loop;
		}
		break;
	}

	nvp->v_specinfo = malloc(sizeof(struct specinfo), M_VNODE,
		M_WAITOK);
	nvp->v_rdev = nvp_rdev;
	nvp->v_hashchain = vchain;
	nvp->v_specmountpoint = NULL;
	nvp->v_speclockf = NULL;
	nvp->v_specbitmap = NULL;
	if (nvp->v_type == VCHR &&
	    (cdevsw[major(nvp_rdev)].d_flags & D_CLONE) &&
	    (minor(nvp_rdev) >> CLONE_SHIFT == 0)) {
		if (vp != NULL)
			nvp->v_specbitmap = vp->v_specbitmap;
		else
			nvp->v_specbitmap = malloc(CLONE_MAPSZ,
			    M_VNODE, M_WAITOK | M_ZERO);
	}
	SLIST_INSERT_HEAD(vchain, nvp, v_specnext);
	if (vp != NULL) {
		nvp->v_flag |= VALIASED;
		vp->v_flag |= VALIASED;
		vput(vp);
	}
}

static struct vnode *
getdevalias(dev_t dev, enum vtype type)
{
	struct proc *p = curproc;
	struct vnode *vp;
	struct vnodechain *vchain;

	/*
	 * Reuse active block device vnodes created by bdevvp().
	 */
	if (type != VBLK)
		return (NULL);

	vchain = &speclisth[SPECHASH(dev)];
loop:
	SLIST_FOREACH(vp, vchain, v_specnext) {
		if (dev != vp->v_rdev || type != vp->v_type ||
		    vp->v_tag != VT_NON)
			continue;
		if (vp->v_usecount == 0) {
			vgonel(vp, p);
			goto loop;
		}
		if (vget(vp, LK_EXCLUSIVE))
			goto loop;
		VOP_UNLOCK(vp);
		return (vp);
	}

	return (NULL);
}

/*
 * Take the free-list mutex before the interlock when reviving an idle vnode.
 */
static int
vget_reference_locked(struct vnode_free_shard *home, struct vnode *vp)
{
	int listed;

	MUTEX_ASSERT_LOCKED(&home->vfs_mtx);
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	if (vp->v_lflag & VRECYCLE)
		return (-1);

	listed = READ_ONCE(vp->v_bioflag) & VBIOONFREELIST;
	if (vp->v_usecount == 0 && listed) {
		vnode_list_remove(home, vp,
		    atomic_load_int(&vp->v_holdcnt) != 0);
		atomic_clearbits_int(&vp->v_bioflag, VBIOONFREELIST);
	}
	vusecount_inc(vp);
	return (listed);
}

static void
vget_reference(struct vnode *vp, struct vget_state *state)
{
	struct vnode_free_shard *home = vnode_home(vp);

	KERNEL_ASSERT_LOCKED();
	MUTEX_ASSERT_UNLOCKED(&vp->v_interlock);
	MUTEX_ASSERT_UNLOCKED(&home->vfs_mtx);

	mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	state->vg_onfreelist = vget_reference_locked(home, vp);
	mtx_leave(&vp->v_interlock);
	mtx_leave(&home->vfs_mtx);
	state->vg_ref = state->vg_onfreelist >= 0;
}

/*
 * The interlock protects the pending vget group. Join it before exposing a
 * provisional reference. ACTIVE records an established reference, FREE
 * records the original free-list position, and INACTIVE records an inactive
 * callback that can finish while vget sleeps. Preserve the state until the
 * last pending vget finishes.
 */
#define VGET_ACTIVE	0x01
#define VGET_FREE	0x02
#define VGET_INACTIVE	0x04

/*
 * With v_interlock held, the caller keeps the selected vnode valid, excludes
 * provisional or inactive vnodes and checks the vnode before unlocking. The
 * CAS only increments an existing reference. Zero and UINT_MAX cannot be
 * incremented.
 */
static int
vget_reference_try(struct vnode *vp)
{
	u_int refs, actual;

	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	refs = READ_ONCE(vp->v_usecount);
	for (;;) {
		if (refs == 0 || refs == UINT_MAX)
			return (0);
		actual = atomic_cas_uint(&vp->v_usecount, refs, refs + 1);
		if (actual == refs) {
			membar_enter_after_atomic();
			return (1);
		}
		refs = actual;
	}
}

static int
vget_prepare_common(struct vnode *vp, int flags, struct vget_state *state,
    int retained)
{
	const struct vops *ops;
	int eligible = 0, locked = 1;

#ifdef MULTIPROCESSOR
	locked = _kernel_lock_held();
#endif
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	memset(state, 0, sizeof(*state));
	if (!retained)
		KERNEL_ASSERT_LOCKED();
	else if (flags != (LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL))
		return (EINVAL);

	ops = vp->v_op;
	if ((vp->v_lflag & (VXLOCK | VRECYCLE)) ||
	    (vp->v_inactcount != 0 &&
	    (ops->vop_flags & VOP_INACTIVE_MPSAFE)))
		return (EBUSY);
	if (READ_ONCE(vp->v_usecount) == UINT_MAX ||
	    ((flags & LK_TYPE_MASK) &&
	    (vp->v_lockcount == UINT_MAX || vp->v_getcount == UINT_MAX)))
		return (EAGAIN);

#ifdef VOP_FSYNC_LAZY_MPSAFE
	eligible = retained && !cold && panicstr == NULL &&
	    vp->v_type == VREG && ops != NULL &&
	    (ops->vop_flags & VOP_FSYNC_LAZY_MPSAFE) &&
	    ops->vop_lock != NULL && ops->vop_unlock != NULL &&
	    ops->vop_islocked != NULL && ops->vop_fsync != NULL &&
	    vp->v_getcount == 0 &&
	    vp->v_inactcount == 0 && READ_ONCE(vp->v_usecount) != 0;
#endif
	if (retained && !locked && !eligible)
		return (EAGAIN);
	if (eligible) {
		if (!vget_reference_try(vp))
			return (EAGAIN);
		state->vg_ref = 1;
		state->vg_retained = 1;
	}

	state->vg_ops = ops;
	state->vg_flags = flags;
	if (flags & LK_TYPE_MASK) {
		if (vp->v_getcount == 0) {
			vp->v_getstate =
			    (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST) ?
			    VGET_FREE : 0;
			if (vp->v_inactcount != 0)
				vp->v_getstate |= VGET_INACTIVE;
		}
		if (vp->v_inactcount == 0 &&
		    READ_ONCE(vp->v_usecount) > vp->v_getcount)
			vp->v_getstate |= VGET_ACTIVE;

		/*
		 * Hold a reference before the last release can run inactive
		 * with our lock request pending. Only a listed vnode needs
		 * the free list mutex before we can take the reference.
		 */
		if (!state->vg_ref &&
		    !(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)) {
			vusecount_inc(vp);
			state->vg_ref = 1;
		}
		vp->v_lockcount++;
		vp->v_getcount++;
		state->vg_pin = 1;
		state->vg_pending = 1;
	}

	return (0);
}

/*
 * The directory or hash lock keeps vp valid on entry. Take the interlock
 * before dropping that lock. Return an established reference and a pin for
 * vget_finish(), which runs after all these locks are released. Preparation
 * calls no filesystem code. Mount policy is protected separately. Use the
 * kernel lock for initializing and special-file vnodes whose vectors can
 * change under the inode lock. Return no reference or pin for a provisional,
 * inactive or zero-reference vnode.
 */
int
vget_prepare_identity(struct vnode *vp, struct vget_state *state)
{
	const struct vops *ops;
	enum vtype type;
	int error = EAGAIN;

	memset(state, 0, sizeof(*state));
	vnode_interlock_enter(vp);
	type = READ_ONCE(vp->v_type);
	if (cold || panicstr != NULL ||
		(type != VREG && type != VDIR && type != VLNK) ||
		(vp->v_lflag & (VXLOCK | VRECYCLE)) ||
		(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST) ||
		vp->v_getcount != 0 || vp->v_inactcount != 0 ||
		vp->v_lockcount == UINT_MAX)
		goto out;
	ops = READ_ONCE(vp->v_op);
	if (ops == NULL ||
		ops->vop_lock == NULL || ops->vop_unlock == NULL)
		goto out;
	if (!vget_reference_try(vp))
		goto out;

	state->vg_ops = ops;
	state->vg_flags = LK_EXCLUSIVE;
	state->vg_ref = 1;
	state->vg_pin = 1;
	state->vg_pending = 1;
	vp->v_getstate = VGET_ACTIVE;
	vp->v_lockcount++;
	vp->v_getcount++;
	error = 0;

out:
	mtx_leave(&vp->v_interlock);
	return (error);
}

/*
 * The SMR walk references only the final parent. The CAS can fail on
 * contention. Never revive an idle vnode or use an inactive or provisional
 * reference here.
 */
int
vref_fplookup(struct vnode *vp, u_int identity, u_long sequence)
{
	u_int refs;
	int acquired = 0;

	vnode_interlock_enter(vp);
	if (READ_ONCE(vp->v_id) != identity ||
	    READ_ONCE(vp->v_fpl_seq) != sequence || (sequence & 1) ||
	    vp->v_fpl_valid == 0 || vp->v_type != VDIR ||
	    (vp->v_lflag & (VXLOCK | VRECLAIM | VRECYCLE)) ||
	    (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST) ||
	    vp->v_getcount != 0 || vp->v_inactcount != 0)
		goto out;
	refs = READ_ONCE(vp->v_usecount);
	if (refs != 0 && refs != UINT_MAX &&
	    atomic_cas_uint(&vp->v_usecount, refs, refs + 1) == refs) {
		membar_enter_after_atomic();
		acquired = 1;
	}
out:
	mtx_leave(&vp->v_interlock);
	return (acquired);
}

/*
 * An active leaf needs only a reference. An idle leaf requires taking the
 * free-list mutex and rechecking v_id under both that mutex and v_interlock.
 * The lookup first leaves SMR and releases its other locks.
 */
int
vref_fplookup_leaf(struct vnode *vp, u_int id, enum vtype type)
{
	struct vnode_free_shard *home = vnode_home(vp);
	int slow, acquired = 0;

	slow = READ_ONCE(vp->v_usecount) == 0;
	if (slow)
		mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	if (READ_ONCE(vp->v_id) != id || vp->v_type != type ||
	    (vp->v_lflag & (VXLOCK | VRECLAIM | VRECYCLE)) ||
	    vp->v_getcount != 0 || vp->v_inactcount != 0)
		goto out;
	if (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST) {
		if (slow && READ_ONCE(vp->v_usecount) == 0) {
			acquired = vget_reference_locked(home, vp) >= 0;
		}
	} else
		acquired = vget_reference_try(vp);
out:
	mtx_leave(&vp->v_interlock);
	if (slow)
		mtx_leave(&home->vfs_mtx);
	return (acquired);
}

int
vget_prepare(struct vnode *vp, int flags, struct vget_state *state)
{
	return (vget_prepare_common(vp, flags, state, 0));
}

int
vget_prepare_retained(struct vnode *vp, int flags,
    struct vget_state *state)
{
	return (vget_prepare_common(vp, flags, state, 1));
}

/* The reference is established only after the vnode lock succeeds. */
static void
vget_establish_locked(struct vnode *vp, struct vget_state *state)
{
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	if (state->vg_pending) {
		KASSERT(vp->v_getcount != 0);
		vp->v_getcount--;
		state->vg_pending = 0;
	}

	/*
	 * A successful get is an established reference, including flags == 0.
	 */
	if (vp->v_getcount != 0)
		vp->v_getstate |= VGET_ACTIVE;
	else
		vp->v_getstate = 0;
}

static void
vget_establish(struct vnode *vp, struct vget_state *state)
{
	vnode_interlock_enter(vp);
	vget_establish_locked(vp, state);
	mtx_leave(&vp->v_interlock);
}

/*
 * Both kinds of request use the saved lock callback. A regular vget checks
 * again after taking the lock. A retained request starts before closure.
 * vclean waits for its pin, including the code that runs after the filesystem
 * unlocks the vnode.
 */
static int
vget_finish_common(struct vnode *vp, struct vget_state *state)
{
	struct vop_lock_args a;
	struct vop_unlock_args ua;
	int error, closed, held = 0;

	MUTEX_ASSERT_UNLOCKED(&vnode_mtx);
	MUTEX_ASSERT_UNLOCKED(&vp->v_interlock);

	if (!state->vg_ref)
		vget_reference(vp, state);
	if (!state->vg_ref) {
		KASSERT(!state->vg_pin && !state->vg_pending);
		return ENOENT;
	}
	if ((state->vg_flags & LK_TYPE_MASK) == 0) {
		vget_establish(vp, state);
		return (0);
	}

	KASSERT(state->vg_pin && state->vg_pending);
	KASSERT(vp->v_op == state->vg_ops);
	if (!state->vg_retained &&
	    !(state->vg_ops->vop_flags & VOP_LOCK_MPSAFE)) {
		held = vfs_kernel_enter();
	}

	a.a_vp = vp;
	a.a_flags = state->vg_flags;
	if (state->vg_ops->vop_lock == NULL)
		error = EOPNOTSUPP;
	else
		error = (state->vg_ops->vop_lock)(&a);

	if (!state->vg_retained) {
		vnode_interlock_enter(vp);
		closed = (vp->v_lflag & VXLOCK) != 0;
		if (error == 0 && !closed) {
			/*
			 * The filesystem lock protects this successful attempt.
			 * Finish its pin and reference while VXLOCK is clear.
			 * No drainer can need a wakeup before this unlock.
			 */
			KASSERT(vp->v_lockcount != 0);
			vp->v_lockcount--;
			state->vg_pin = 0;
			vget_establish_locked(vp, state);
		}
		mtx_leave(&vp->v_interlock);
		if (error == 0 && closed) {
			ua.a_vp = vp;
			if (state->vg_ops->vop_unlock != NULL)
				(void)(state->vg_ops->vop_unlock)(&ua);
			error = ENOENT;
		}
	}

	if (held)
		KERNEL_UNLOCK();
	if (error != 0)
		return (error);

	state->vg_locked = 1;
	if (state->vg_retained)
		vget_establish(vp, state);
	return (0);
}

int
vget_finish_retained(struct vnode *vp, struct vget_state *state)
{
	return (vget_finish_common(vp, state));
}

/* Regular vget callers retain automatic rollback and LK_RETRY. */
int
vget_finish(struct vnode *vp, struct vget_state *state)
{
	int error;

	error = vget_finish_common(vp, state);
	if (error != 0 && !state->vg_ref)
		return (error);
	if (error != 0 && (state->vg_flags & LK_RETRY)) {
		/* Never carry an attempt pin into same-vnode VXLOCK waiting. */
		vn_lock_unpin(vp);
		state->vg_pin = 0;
		error = vn_lock(vp, state->vg_flags);
		if (error == 0) {
			state->vg_locked = 1;
			vget_establish(vp, state);
		}
	}
	if (error != 0)
		vget_abort(vp, state);
	return (error);
}

/*
 * The caller has finished using the selected vnode. If the group used an
 * established reference and drops the last reference, run inactive unless an
 * existing callback will do so. This also covers a kernel-locked vget when
 * another thread drops its last established reference without the kernel
 * lock. A group with only provisional references restores the original list
 * and inactive state. Keep the group marker until rollback is complete.
 */
static void
vget_abort_locked(struct vnode *vp, struct vget_state *state)
{
	int normal, restore, locked = 1;

	KASSERT(state->vg_ref && state->vg_pending && !state->vg_locked);
	MUTEX_ASSERT_UNLOCKED(&vnode_mtx);
	MUTEX_ASSERT_UNLOCKED(&vp->v_interlock);

	if (state->vg_pin) {
		vn_lock_unpin(vp);
		state->vg_pin = 0;
	}

	vnode_interlock_enter(vp);
	KASSERT(vp->v_getcount != 0);
	normal = (vp->v_getstate & VGET_ACTIVE) && vp->v_inactcount == 0;
	if (normal) {
		if (--vp->v_getcount == 0)
			vp->v_getstate = 0;
		mtx_leave(&vp->v_interlock);
		memset(state, 0, sizeof(*state));
		if (vrele_nonlast(vp))
			return;
#ifdef MULTIPROCESSOR
		locked = _kernel_lock_held();
#endif
		if (!locked)
			KERNEL_LOCK();
		(void)vrele(vp);
		if (!locked)
			KERNEL_UNLOCK();
		return;
	}

	KERNEL_ASSERT_LOCKED();
	/*
	 * The inactive callback still running will put the vnode on its list.
	 */
	restore = (vp->v_getstate & VGET_FREE) ||
	    ((vp->v_getstate & VGET_INACTIVE) && vp->v_inactcount == 0);
	restore = vusecount_dec(vp) == 0 && restore;
	if (--vp->v_getcount == 0)
		vp->v_getstate = 0;
	mtx_leave(&vp->v_interlock);
	memset(state, 0, sizeof(*state));
	if (restore)
		vputonfreelist(vp);
}

void
vget_abort(struct vnode *vp, struct vget_state *state)
{
	int held;

	held = vfs_kernel_enter();
	vget_abort_locked(vp, state);
	if (held)
		KERNEL_UNLOCK();
}

/*
 * A reference found to be last before unlock uses vput's locked inactive
 * path. Otherwise keep the reference and pin until the saved unlock callback
 * returns. If the reference is now last, vrele reacquires the vnode lock
 * under the kernel lock. Drop the pin before inactive or recycling. Do not
 * touch vp after the nonfinal CAS succeeds.
 */
void
vput_retained(struct vnode *vp, struct vget_state *state)
{
	struct vop_unlock_args a;
	int locked = 1;

	KASSERT(state->vg_ref && state->vg_locked && !state->vg_pending);
	MUTEX_ASSERT_UNLOCKED(&vnode_mtx);
	MUTEX_ASSERT_UNLOCKED(&vp->v_interlock);

	if (!state->vg_retained) {
		KASSERT(!state->vg_pin);
		memset(state, 0, sizeof(*state));
		vput(vp);
		return;
	}

	KASSERT(state->vg_pin && state->vg_ops == vp->v_op);
#ifdef MULTIPROCESSOR
	locked = _kernel_lock_held();
#endif
	if (locked || READ_ONCE(vp->v_usecount) == 1) {
		if (!locked)
			KERNEL_LOCK();
		vn_lock_unpin(vp);
		memset(state, 0, sizeof(*state));
		vput(vp);
		if (!locked)
			KERNEL_UNLOCK();
		return;
	}

	a.a_vp = vp;
	(void)(state->vg_ops->vop_unlock)(&a);
	vn_lock_unpin(vp);
	memset(state, 0, sizeof(*state));
	if (vrele_nonlast(vp))
		return;

	KERNEL_LOCK();
	(void)vrele(vp);
	KERNEL_UNLOCK();
}

/*
 * A successful call returns a vnode reference and the requested vnode lock.
 * If the vnode is being cleaned out for another use, wait for the
 * transition to finish unless LK_NOWAIT was specified. Return failure
 * in either case. The vnode may now belong to another filesystem.
 */
static int
vget_locked(struct vnode *vp, int flags)
{
	struct vget_state state;
	struct vnode_free_shard *home = vnode_home(vp);
	int error;

	KERNEL_ASSERT_LOCKED();
	if ((flags & LK_TYPE_MASK) == 0) {
		mtx_enter(&home->vfs_mtx);
		vnode_interlock_enter(vp);
		error = vget_prepare(vp, flags, &state);
		if (error == 0) {
			(void)vget_reference_locked(home, vp);
			if (vp->v_getcount != 0)
				vp->v_getstate |= VGET_ACTIVE;
		}
		mtx_leave(&vp->v_interlock);
		mtx_leave(&home->vfs_mtx);
		if (error != EBUSY || (flags & LK_NOWAIT))
			return error;
		vnode_interlock_enter(vp);
	} else {
		vnode_interlock_enter(vp);
		error = vget_prepare(vp, flags, &state);
	}
	if (error == EBUSY && (flags & LK_NOWAIT) == 0) {
		if (vp->v_lflag & (VXLOCK | VRECYCLE)) {
			vp->v_lflag |= VXWANT;
			msleep_nsec(vp, &vp->v_interlock, PINOD, "vget", INFSLP);
		} else if (vp->v_inactcount != 0) {
			msleep_nsec(&vp->v_inactcount, &vp->v_interlock, PINOD,
			    "vinactive", INFSLP);
		}
		error = ENOENT;
	}
	mtx_leave(&vp->v_interlock);
	if (error != 0)
		return (error);
	return (vget_finish(vp, &state));
}

int
vget(struct vnode *vp, int flags)
{
	int held;
	int result;

	held = vfs_kernel_enter();
	result = vget_locked(vp, flags);
	if (held)
		KERNEL_UNLOCK();
	return result;
}



/* Vnode reference. */
void
vref(struct vnode *vp)
{
	u_int refs, actual;

	/*
	 * Without the kernel lock the caller must already have an independent
	 * reference. Looking at a positive count does not protect a raw
	 * pointer. Use vget in that case. The interlock protects transitions
	 * from zero and the last release into inactive.
	 */
#ifdef DIAGNOSTIC
	if (READ_ONCE(vp->v_type) == VNON)
		panic("vref on a VNON vnode");
#endif
	refs = READ_ONCE(vp->v_usecount);
	for (;;) {
		if (refs == 0)
			panic("vref used where vget required");
		if (refs == (u_int)-1)
			panic("vref: reference overflow");
		actual = atomic_cas_uint(&vp->v_usecount, refs, refs + 1);
		if (actual == refs) {
			membar_enter_after_atomic();
			return;
		}
		refs = actual;
	}
}

/*
 * The atomic decrement requires another reference to remain. All count changes
 * use atomic operations. The caller has released the VM object lock, vnode
 * lock and v_iolock. After success it may use vp only under separate
 * protection. An entry kernel lock can be retained across unlock. The final
 * reference is released under v_interlock.
 */
int
vrele_nonlast(struct vnode *vp)
{
	u_int refs, actual;

	refs = READ_ONCE(vp->v_usecount);
	for (;;) {
		KASSERT(refs != 0);
		if (refs == 1)
			return (0);
		membar_exit_before_atomic();
		actual = atomic_cas_uint(&vp->v_usecount, refs, refs - 1);
		if (actual == refs)
			return (1);
		refs = actual;
	}
}



static void
vputonfreelist_locked(struct vnode *vp)
{
	struct vnode_free_shard *home = vnode_home(vp);

	MUTEX_ASSERT_LOCKED(&home->vfs_mtx);
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
#ifdef DIAGNOSTIC
	if (vp->v_usecount != 0)
		panic("Use count is not zero!");
	if (atomic_load_int(&vp->v_holdcnt) == 0 && vp->v_lockcount != 0)
		panic("%s: lock count is not zero", __func__);
	if (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)
		panic("vnode already on free list");
#endif

	atomic_setbits_int(&vp->v_bioflag, VBIOONFREELIST);
	atomic_clearbits_int(&vp->v_bioflag, VBIOERROR);
	vnode_list_insert(home, vp, atomic_load_int(&vp->v_holdcnt) != 0,
	    vp->v_type == VBAD);
}

void
vputonfreelist(struct vnode *vp)
{
	struct vnode_free_shard *home = vnode_home(vp);
	mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	vputonfreelist_locked(vp);
	mtx_leave(&vp->v_interlock);
	mtx_leave(&home->vfs_mtx);
}

/*
 * Only a possible last release needs the interlock. Decrement to zero and
 * mark the vnode inactive together. Reviving a vnode takes the free-list
 * mutex before the same interlock, so a temporary reference held by inactive
 * cannot be mistaken for an established reference.
 */
static int
vref_final(struct vnode *vp)
{
	u_int refs;

	if (vrele_nonlast(vp))
		return (0);
	vnode_interlock_enter(vp);
	refs = vusecount_dec(vp);
	if (refs == 0) {
		if (vp->v_inactcount == UINT_MAX)
			panic("vref_final: inactive owner overflow");
		vp->v_inactcount++;
	}
	mtx_leave(&vp->v_interlock);
	return (refs == 0);
}

/*
 * The inactive count spans the callback and final free-list insertion.
 * inactive can recycle its vnode. Even if the vnode is already listed, reuse
 * waits for that count to reach zero. Take its home queue mutex before the
 * interlock.
 */
static void
vinactive_finish(struct vnode *vp)
{
	struct vnode_free_shard *home = vnode_home(vp);
	int wake;

	mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	KASSERT(vp->v_inactcount != 0);
	if (vp->v_usecount == 0 && vp->v_inactcount == 1 &&
	    !(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST))
		vputonfreelist_locked(vp);
	wake = --vp->v_inactcount == 0;
	mtx_leave(&vp->v_interlock);

	mtx_leave(&home->vfs_mtx);
	if (wake)
		wakeup(&vp->v_inactcount);
}

/*
 * Even when locking fails, keep the vnode alive until its final list
 * insertion.
 */
static void
vinactive_abort(struct vnode *vp)
{
	vinactive_finish(vp);
}

/*
 * v_interlock protects the count of pending inactive lock attempts. Reclaim
 * waits for this attempt before draining the filesystem lock. Finish inactive
 * even if VXLOCK appears during the wait. Drop the pin before inactive can
 * unlock and recycle the vnode. On every return, including a lock error,
 * *legacy tells vrele_final to release the one level acquired here, if any.
 * Incoming kernel-lock levels remain held.
 */
static int
vinactive_lock(struct vnode *vp, int *legacy)
{
	struct vop_lock_args a;
	const struct vops *ops;
	int error;

	*legacy = 0;
	vnode_interlock_enter(vp);
	KASSERT(vp->v_inactcount != 0);
	if (vp->v_lflag & VXLOCK) {
		mtx_leave(&vp->v_interlock);
		return ENOENT;
	}
	if (vp->v_lockcount == UINT_MAX)
		panic("vinactive_lock: pin overflow");
	ops = vp->v_op;
	vp->v_lockcount++;
	mtx_leave(&vp->v_interlock);
	if (cold || panicstr != NULL || db_active ||
	    (ops->vop_flags & (VOP_INACTIVE_MPSAFE | VOP_LOCK_MPSAFE)) !=
	    (VOP_INACTIVE_MPSAFE | VOP_LOCK_MPSAFE))
		*legacy = vfs_kernel_enter();
	a.a_vp = vp;
	a.a_flags = LK_EXCLUSIVE;
	if (ops->vop_lock == NULL)
		error = EOPNOTSUPP;
	else
		error = (ops->vop_lock)(&a);
	KASSERT(vp->v_op == ops);
	vn_lock_unpin(vp);
	return error;
}

/* The caller's reference lasts until filesystem unlock returns. */
void
vput(struct vnode *vp)
{
	KASSERT(vp != NULL && READ_ONCE(vp->v_usecount) != 0);
	VOP_UNLOCK(vp);
	(void)vrele(vp);
}

/*
 * Vnode release - use for active VNODES.
 * If count drops to zero, call inactive routine and return to freelist.
 * Returns 0 if it did not sleep.
 */
static int
vrele_final(struct vnode *vp)
{
	struct proc *p = curproc;
	int legacy, error;

#ifdef DIAGNOSTIC
	if (vp == NULL)
		panic("vrele: null vp");
#endif
#ifdef DIAGNOSTIC
	if (vp->v_usecount == 0) {
		vprint("vrele: bad ref count", vp);
		panic("vrele: ref cnt");
	}
#endif
	if (!vref_final(vp)) {
		return (0);
	}

#ifdef DIAGNOSTIC
	if (vp->v_writecount != 0) {
		vprint("vrele: bad writecount", vp);
		panic("vrele: v_writecount != 0");
	}
#endif

	error = vinactive_lock(vp, &legacy);
	if (error == 0)
		VOP_INACTIVE(vp, p);
	if (legacy)
		KERNEL_UNLOCK();
	if (error != 0) {
#ifdef DIAGNOSTIC
		vprint("vrele: cannot lock", vp);
#endif
		vinactive_abort(vp);
		return (1);
	}
	vinactive_finish(vp);
	return (1);
}

int
vrele(struct vnode *vp)
{
	return vrele_final(vp);
}

/*
 * I/O and registered-read callers retain a vnode reference. Reclaim cannot
 * change its identity. Inactive must acquire exclusive v_iolock before
 * final list insertion. A completed inactive callback may still be
 * finishing after a previously prepared vget establishes a reference.
 * Reads, including exclusive LOGICAL preparation, and whole writes retain
 * that reference. Inactive's remaining cleanup does not. A positive use
 * count alone is insufficient. All hold updates use CAS, including those
 * under the interlock. A first or last listed hold also takes the list
 * mutex before the interlock and rechecks count and membership.
 */
static void
vhold_adjust(struct vnode *vp, int take)
{
	struct vnode_free_shard *home = vnode_home(vp);
	struct freelst *from;
	u_int boundary = take ? 0 : 1, holds, actual;
	int listed = 0, crossing, protected = 0;

#ifdef UPC
	/* Completion interrupts cannot inspect the thread's I/O guard list. */
	protected = curproc != NULL && curcpu()->ci_idepth == 0 &&
	    vn_identity_held(vp) &&
	    READ_ONCE(vp->v_usecount) != 0 &&
	    (READ_ONCE(vp->v_inactcount) == 0 || vn_io_ref_held(vp)) &&
	    !(READ_ONCE(vp->v_lflag) & (VXLOCK | VRECLAIM | VRECYCLE)) &&
	    !(READ_ONCE(vp->v_bioflag) & VBIOONFREELIST);
#endif
	if (!protected) {
		vnode_interlock_enter(vp);
		if (atomic_load_int(&vp->v_holdcnt) == boundary &&
		    (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)) {
			mtx_leave(&vp->v_interlock);
			mtx_enter(&home->vfs_mtx);
			vnode_interlock_enter(vp);
			listed = 1;
		}
		crossing = atomic_load_int(&vp->v_holdcnt) == boundary;
		if (crossing && (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)) {
			MUTEX_ASSERT_LOCKED(&home->vfs_mtx);
			KASSERT(vp->v_usecount == 0);
			from = &home->vfs_list[!take];
			TAILQ_REMOVE(from, vp, v_freelist);
			/*
			 * Setting the destination bit first keeps the vnode visible
			 * during a list move.
			 */
			vnode_list_insert(home, vp, take, 0);
			if (TAILQ_EMPTY(from) && home->vfs_queries[!take] == 0)
				atomic_clearbits_int(&vnode_listmap,
				    vnode_listbit(home, !take));
		}
	}

	holds = atomic_load_int(&vp->v_holdcnt);
	for (;;) {
		if (take && holds == UINT_MAX)
			panic("vhold: hold overflow");
		if (!take && holds == 0)
			panic("vdrop: zero holdcnt");
		if (!take)
			membar_exit_before_atomic();
		actual = atomic_cas_uint(&vp->v_holdcnt, holds,
		    take ? holds + 1 : holds - 1);
		if (actual == holds)
			break;
		holds = actual;
	}

	if (take)
		membar_enter_after_atomic();
	if (!protected)
		mtx_leave(&vp->v_interlock);
	if (listed)
		mtx_leave(&home->vfs_mtx);
}

/* Page or buffer structure gets a reference. */
void
vhold(struct vnode *vp)
{
	vhold_adjust(vp, 1);
}

/* Lose interest in a vnode. */
void
vdrop(struct vnode *vp)
{
	vhold_adjust(vp, 0);
}

/*
 * Each file or map entry that reports writeback errors keeps a cursor.
 * Completion updates this atomic word independently of VBIOERROR. The first
 * error is retained until a reader sets SEEN. Only then can a later error
 * start another event. After 2^23 events the sequence wraps and can match an
 * old cursor. The word survives the free list and is reset on vnode reuse.
 */
#define VWB_ERRNO_MASK	0x000000ffU
#define VWB_SEEN		0x00000100U
#define VWB_COUNTER_STEP	0x00000200U
#define VWB_COUNTER_MASK	0xfffffe00U

CTASSERT(sizeof(u_int) == 4);

void
vwb_error_record(struct vnode *vp, int error)
{
	u_int old, next, actual;

	if (error == 0)
		return;
	/*
	 * Negative internal results and values outside the field are not errno.
	 */
	if ((u_int)error > VWB_ERRNO_MASK)
		error = EIO;
	old = READ_ONCE(vp->v_wb_err);
	for (;;) {
		if ((old & VWB_ERRNO_MASK) != 0 && (old & VWB_SEEN) == 0) {
			/*
			 * The CAS is required even if the new value is
			 * unchanged. A reader may have set SEEN meanwhile.
			 */
			next = old;
		} else {
			next = old & VWB_COUNTER_MASK;
			if (old & VWB_SEEN)
				next += VWB_COUNTER_STEP;
			next = (next & VWB_COUNTER_MASK) | (u_int)error;
		}
		actual = atomic_cas_uint(&vp->v_wb_err, old, next);
		if (actual == old)
			return;
		old = actual;
	}
}

/* An unseen event remains eligible for a description opened afterward. */
u_int
vwb_error_sample(struct vnode *vp)
{
	u_int value;

	value = READ_ONCE(vp->v_wb_err);
	return ((value & VWB_SEEN) != 0 ? value : 0);
}

/* A cursor is zero or a seen word returned by sample/advance. */
int
vwb_error_check(struct vnode *vp, u_int cursor)
{
	u_int value;

	value = READ_ONCE(vp->v_wb_err);
	return (value != cursor ? (int)(value & VWB_ERRNO_MASK) : 0);
}

/*
 * f_mtx protects a shared file cursor and the map write lock protects a
 * persistent map-entry cursor. A private cursor needs neither. No cursor lock
 * spans filesystem I/O.
 */
int
vwb_error_advance(struct vnode *vp, u_int *cursor)
{
	u_int old, next, actual;

	old = READ_ONCE(vp->v_wb_err);
	for (;;) {
		if (old == *cursor || (old & VWB_ERRNO_MASK) == 0)
			return (0);
		next = old | VWB_SEEN;
		if ((old & VWB_SEEN) == 0) {
			actual = atomic_cas_uint(&vp->v_wb_err, old, next);
			if (actual != old) {
				old = actual;
				continue;
			}
		}
		/*
		 * Do not consume a newer event by
		 * reloading after acknowledgement.
		 */
		*cursor = next;
		return ((int)(next & VWB_ERRNO_MASK));
	}
}

/*
 * Changes to v_bioflag are atomic even under the list mutex. Error completion
 * can change the same word without that mutex. The list mutex still protects
 * its links. PAGEIO records its error before vwakeup. Waiters synchronize
 * through v_output_mtx.
 */
u_int
vbioflag(struct vnode *vp)
{
	return (READ_ONCE(vp->v_bioflag));
}

int
vbioerror(struct vnode *vp)
{
	return ((vbioflag(vp) & VBIOERROR) ? EIO : 0);
}

void
vbioerror_set(struct vnode *vp, int error)
{
	vwb_error_record(vp, error);
	atomic_setbits_int(&vp->v_bioflag, VBIOERROR);
}

void
vbioerror_clear(struct vnode *vp)
{
	atomic_clearbits_int(&vp->v_bioflag, VBIOERROR);
}

/*
 * Remove any vnodes in the vnode table belonging to mount point mp.
 *
 * If MNT_NOFORCE is specified, there should not be any active ones,
 * return error if any are found (nb: this is a user error, not a
 * system error). If MNT_FORCE is specified, detach any active vnodes
 * that are found.
 */
#ifdef DEBUG_SYSCTL
int busyprt = 0;	/* print out busy vnodes */
struct ctldebug debug_vfs_busyprt = { "vfs_busyprt", &busyprt };
#endif

static int
vnode_cursor_enter(struct vnode *vp)
{
	int admitted;

	vnode_interlock_enter(vp);
	admitted = !(vp->v_lflag & VRECYCLE);
	if (admitted) {
		if (vp->v_lflag > UINT_MAX - VCURSORREF)
			panic("vnode cursor overflow");
		vp->v_lflag += VCURSORREF;
	}
	mtx_leave(&vp->v_interlock);
	return admitted;
}

static void
vnode_cursor_wait(struct vnode *vp)
{
	vnode_interlock_enter(vp);
	if (vp->v_lflag & VRECYCLE) {
		vp->v_lflag |= VXWANT;
		msleep_nsec(vp, &vp->v_interlock, PINOD, "vcurres", INFSLP);
	}
	mtx_leave(&vp->v_interlock);
}

int
vfs_mount_foreach_vnode(struct mount *mp,
    int (*func)(struct vnode *, void *), void *arg)
{
	struct vfs_vnode_marker marker;
	struct vnode *vp;
	int error = 0;

	KERNEL_ASSERT_LOCKED();
	mtx_enter(&mp->mnt_vnodelock);
	marker.vm_next = TAILQ_FIRST(&mp->mnt_vnodelist);
	LIST_INSERT_HEAD(&mp->mnt_vnode_markers, &marker, vm_entry);
	while ((vp = marker.vm_next) != NULL) {
		if (!vnode_cursor_enter(vp)) {
			mtx_leave(&mp->mnt_vnodelock);
			vnode_cursor_wait(vp);
			mtx_enter(&mp->mnt_vnodelock);
			continue;
		}
		marker.vm_next = TAILQ_NEXT(vp, v_mntvnodes);
		mtx_leave(&mp->mnt_vnodelock);
		error = func(vp, arg);
		vnode_interlock_enter(vp);
		KASSERT(vp->v_lflag >= VCURSORREF);
		vp->v_lflag -= VCURSORREF;
		mtx_leave(&vp->v_interlock);
		mtx_enter(&mp->mnt_vnodelock);
		if (error != 0)
			break;
	}
	LIST_REMOVE(&marker, vm_entry);
	mtx_leave(&mp->mnt_vnodelock);
	return (error);
}

/* Take the buffer lock before the vnode interlock, as for buffer removal. */
static int
vfs_mount_vnode_select(struct mount *mp, struct vnode *vp,
    int (*select)(struct vnode *, void *), void *arg)
{
	int selected = -1;

	MUTEX_ASSERT_LOCKED(&mp->mnt_vnodelock);

	mtx_enter(&vp->v_buf_mtx);
	vnode_interlock_enter(vp);
	if (vp->v_mount == mp &&
	    (vp->v_lflag & (VXLOCK | VRECLAIM | VRECYCLE)) == 0)
		selected = select(vp, arg);
	mtx_leave(&vp->v_interlock);
	mtx_leave(&vp->v_buf_mtx);
	return selected;
}

/*
 * The nonblocking selector checks buffer membership and vnode state. Zero
 * means clean, positive means work, and negative means the state could not be
 * checked. Keep clean vnodes in place. Take the interlock before dropping the
 * list mutex. Callbacks run on a referenced, exclusively locked vnode without
 * the list mutex. A cursor follows insmntque moves. Use a bounded vget for
 * idle vnodes and callbacks requiring the kernel lock.
 */
int
vfs_mount_foreach_vnode_locked(struct mount *mp,
    int (*select)(struct vnode *, void *),
    int (*func)(struct vnode *, void *), void *arg, int *skipped)
{
	struct vfs_vnode_marker marker;
	struct vget_state state;
	struct vnode *vp;
	int error = 0, held, selected;

	mtx_enter(&mp->mnt_vnodelock);
	marker.vm_next = TAILQ_FIRST(&mp->mnt_vnodelist);
	LIST_INSERT_HEAD(&mp->mnt_vnode_markers, &marker, vm_entry);

	while ((vp = marker.vm_next) != NULL) {
		held = 0;
		selected = vfs_mount_vnode_select(mp, vp, select, arg);
		if (selected <= 0)
			goto next;
		error = vget_prepare_identity(vp, &state);
		if (error != 0) {
			mtx_leave(&mp->mnt_vnodelock);
			held = vfs_kernel_enter();
			mtx_enter(&mp->mnt_vnodelock);
			vp = marker.vm_next;
			if (vp == NULL) {
				mtx_leave(&mp->mnt_vnodelock);
				if (held)
					KERNEL_UNLOCK();
				mtx_enter(&mp->mnt_vnodelock);
				error = 0;
				break;
			}
			selected = vfs_mount_vnode_select(mp, vp, select, arg);
			if (selected <= 0)
				goto next;
			vnode_interlock_enter(vp);
			error = vget_prepare(vp,
			    LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL, &state);
			mtx_leave(&vp->v_interlock);
		} else
			state.vg_flags |= LK_NOWAIT | LK_RECURSEFAIL;

next:
		marker.vm_next = TAILQ_NEXT(vp, v_mntvnodes);
		mtx_leave(&mp->mnt_vnodelock);
		if (selected > 0 && error == 0)
			error = vget_finish(vp, &state);
		if (held)
			KERNEL_UNLOCK();

		if (selected == 0)
			error = 0;
		else if (selected < 0 || error != 0) {
			*skipped = MIN(*skipped + 1, 65536);
			error = 0;
		} else {
			if (vp->v_mount == mp)
				error = func(vp, arg);
			vput(vp);
		}

		mtx_enter(&mp->mnt_vnodelock);
		if (error != 0)
			break;
	}

	LIST_REMOVE(&marker, vm_entry);
	mtx_leave(&mp->mnt_vnodelock);
	return error;
}

struct vflush_args {
	struct vnode *skipvp;
	int busy;
	int flags;
};

int
vflush_vnode(struct vnode *vp, void *arg)
{
	struct vflush_args *va = arg;
	struct proc *p = curproc;
	int empty, s;

	if (vp == va->skipvp) {
		return (0);
	}

	if ((va->flags & SKIPSYSTEM) && (vp->v_flag & VSYSTEM)) {
		return (0);
	}

	/*
	 * If WRITECLOSE is set, only flush out regular file
	 * vnodes open for writing.
	 */
	if ((va->flags & WRITECLOSE) &&
	    (vp->v_writecount == 0 || vp->v_type != VREG)) {
		return (0);
	}

	/*
	 * With v_usecount == 0, all we need to do is clear
	 * out the vnode data structures and we are done.
	 */
	if (READ_ONCE(vp->v_usecount) == 0 && vrecycle(vp, p))
		return (0);

	/*
	 * If FORCECLOSE is set, forcibly close the vnode.
	 * For block or character devices, revert to an
	 * anonymous device. For all other files, just kill them.
	 */
	if (va->flags & FORCECLOSE) {
		if (vp->v_type != VBLK && vp->v_type != VCHR) {
			vgonel(vp, p);
		} else {
			vclean(vp, 0, p);
			vnode_interlock_enter(vp);
			vp->v_op = &spec_vops;
			mtx_leave(&vp->v_interlock);
			insmntque(vp, NULL);
		}
		return (0);
	}

	/*
	 * If set, this is allowed to ignore vnodes which don't
	 * have changes pending to disk.
	 * XXX Might be nice to check per-fs "inode" flags, but
	 * generally the filesystem is sync'd already, right?
	 */
	s = splbio();
	empty = (va->flags & IGNORECLEAN) &&
	    buf_vlist_empty(vp, BUF_VLIST_DIRTY);
	splx(s);

	if (empty)
		return (0);

#if defined(DEBUG_SYSCTL) && (defined(DEBUG) || defined(DIAGNOSTIC))
	if (busyprt)
		vprint("vflush: busy vnode", vp);
#endif
	va->busy++;
	return (0);
}

int
vflush(struct mount *mp, struct vnode *skipvp, int flags)
{
	struct vflush_args va;
	va.skipvp = skipvp;
	va.busy = 0;
	va.flags = flags;

	vfs_mount_foreach_vnode(mp, vflush_vnode, &va);

	if (va.busy)
		return (EBUSY);
	return (0);
}

/*
 * Disassociate the underlying file system from a vnode.
 */
void
vclean(struct vnode *vp, int flags, struct proc *p)
{
	struct vclean_state state;

	if (vclean_start(vp, flags, p, 0, &state) >= 0)
		vclean_finish(vp, &state);
}

#ifdef UPC
static void
vclean_read_open(struct vnode *vp, struct vclean_state *state)
{
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	if (!state->vs_readclosed)
		return;

	KASSERT(READ_ONCE(vp->v_ioreaders) == VN_READERS_CLOSED);
	membar_producer();
	WRITE_ONCE(vp->v_ioreaders, 0);
	state->vs_readclosed = 0;
	wakeup(&vp->v_ioreaders);
}
#endif

/*
 * Close and drain optimistic reads before waiting for I/O access. Neither
 * wait holds the inode, so a read can finish its faults or acquire shared
 * access for a fallback. Set VXLOCK only after both waits have finished.
 * Keep I/O access, closure and any temporary reference through vclean_finish.
 */
static int
vclean_start(struct vnode *vp, int flags, struct proc *p, int mode,
    struct vclean_state *state)
{
	int active, error;
#ifdef UPC
	u_int generation, readers, actual;
	int admitted = 0;
#endif

	memset(state, 0, sizeof(*state));
	vnode_interlock_enter(vp);
#ifdef UPC
again:
#endif
	/*
	 * Inactive can try to recycle its active vnode while the outer
	 * clean holds a reference and VXLOCK. Reject that attempt first.
	 */
	active = READ_ONCE(vp->v_usecount) != 0;
	if (mode == VGONE_IDLE && active)
		goto out;
	if ((vp->v_lflag & VXLOCK) ||
	    ((vp->v_lflag & VRECYCLE) && mode != VGONE_RESERVED)) {
#ifdef UPC
		vn_io_leave(&state->vs_io);
#endif
		vp->v_lflag |= VXWANT;
		msleep_nsec(vp, &vp->v_interlock, PINOD, "vgone", INFSLP);
		goto out;
	}
#ifdef UPC
	if (!admitted) {
		readers = READ_ONCE(vp->v_ioreaders);
		if (readers & VN_READERS_CLOSED) {
			/* Inactive must not wait while holding its outer I/O lock. */
			if (READ_ONCE(vp->v_ioproc) == curproc)
				goto out;
			if (vp->v_lflag > UINT_MAX - VCURSORREF)
				panic("vnode cursor overflow");
			vp->v_lflag += VCURSORREF;
			generation = vp->v_iogen;
			while (READ_ONCE(vp->v_ioreaders) & VN_READERS_CLOSED)
				msleep_nsec(&vp->v_ioreaders, &vp->v_interlock,
				    PINOD, "upcrecl", INFSLP);
			KASSERT(vp->v_lflag >= VCURSORREF);
			vp->v_lflag -= VCURSORREF;
			if (vp->v_iogen != generation)
				goto out;
			/* The preceding cleaner aborted before changing the vnode. */
			goto again;
		}
		if (READ_ONCE(vp->v_ioproc) == curproc) {
			/* A registered syscall still has its file reference. */
			KASSERT(mode == VGONE_IDLE && !active && readers == 0);
		}
		/* Protect an idle vnode from reuse without making it active. */
		if (vp->v_lflag > UINT_MAX - VCURSORREF)
			panic("vnode cursor overflow");
		vp->v_lflag += VCURSORREF;
		generation = vp->v_iogen;
		for (;;) {
			actual = atomic_cas_uint(&vp->v_ioreaders, readers,
			    readers | VN_READERS_CLOSED);
			if (actual == readers)
				break;
			readers = actual;
			KASSERT(!(readers & VN_READERS_CLOSED));
		}
		state->vs_readclosed = 1;
		mtx_leave(&vp->v_interlock);
		while ((READ_ONCE(vp->v_ioreaders) &
		    ~VN_READERS_CLOSED) != 0) {
			/* The last reader wakes without taking the interlock. */
			sleep_setup(&vp->v_ioreaders, PINOD, "upcread");
			membar_consumer();
			readers = READ_ONCE(vp->v_ioreaders);
			sleep_finish(INFSLP,
			    (readers & ~VN_READERS_CLOSED) != 0);
		}
		membar_sync();
		if (vn_io_reclaim_enter(vp, &state->vs_io) != 0)
			panic("vclean: recursive I/O");
		vnode_interlock_enter(vp);
		KASSERT(vp->v_lflag >= VCURSORREF);
		vp->v_lflag -= VCURSORREF;
		/* Another cleaner may have completed while this one waited. */
		if (vp->v_iogen != generation)
			goto out;
		admitted = 1;
		goto again;
	}
#endif
	KASSERT(mode != VGONE_RESERVED || (!active && (vp->v_lflag & VRECYCLE)));
	KASSERT(vp->v_reclaimproc == NULL && !(vp->v_lflag & VRECLAIM));
	vp->v_lflag |= VXLOCK;
#ifdef UPC
	/* Invalidate writers that saved an identity before taking v_iolock. */
	vp->v_iogen++;
#endif
	/*
	 * If the vnode is in use, take a reference so its count cannot
	 * fall to zero and start another attempt to recycle it while
	 * we clean it out.
	 */
	state->vs_active = active;
	if (active)
		vusecount_inc(vp);
	mtx_leave(&vp->v_interlock);
	cache_fpl_write_begin(vp);

	vnode_interlock_enter(vp);

	while (vp->v_lockcount > 0) {
		/*
		 * VXLOCK prevents new lock attempts. Wait for pending locks
		 * and pins before draining the filesystem lock. Its holder
		 * can still pin the final unlock.
		 */
		msleep_nsec(&vp->v_lockcount, &vp->v_interlock, PINOD, "vop_lock",
		    INFSLP);
	}
	mtx_leave(&vp->v_interlock);

	/*
	 * Even if the count is zero, the VOP_INACTIVE routine may still
	 * have the object locked while it cleans it out. The VOP_LOCK
	 * ensures that the VOP_INACTIVE routine is done with its work.
	 * For active vnodes, it ensures that no other activity can
	 * occur while the underlying object is being cleaned out.
	 */
	VOP_LOCK(vp, LK_EXCLUSIVE | LK_DRAIN);

	/*
	 * A thread may have dropped the filesystem lock while its unlock
	 * callback still holds a pin. With new lock acquisitions excluded,
	 * wait for those pins before accessing private data. Dropping a pin
	 * needs no filesystem lock.
	 */
	vnode_interlock_enter(vp);
	while (vp->v_lockcount > 0)
		msleep_nsec(&vp->v_lockcount, &vp->v_interlock, PINOD, "vop_tail",
		    INFSLP);
	mtx_leave(&vp->v_interlock);

	/*
	 * Clean out any VM data associated with the vnode.
	 */
	uvm_vnp_terminate(vp);
	/*
	 * Clean out any buffers associated with the vnode.
	 */
	if (flags & DOCLOSE) {
		error = vinvalbuf(vp, V_SAVE, NOCRED, p, 0, INFSLP);
		if (error) {
			printf("vclean: failed to flush buffers, error %d; "
			    "discarding dirty buffers", error);
			if (vp->v_mount != NULL)
				printf("; mounted on: %s",
				    vp->v_mount->mnt_stat.f_mntonname);
			printf("\n");
			vinvalbuf(vp, 0, NOCRED, p, 0, INFSLP);
		}
	}
	/*
	 * If purging an active vnode, it must be closed and
	 * deactivated before being reclaimed. Note that the
	 * VOP_INACTIVE will unlock the vnode
	 */
	if (active) {
		if (flags & DOCLOSE)
			VOP_CLOSE(vp, FNONBLOCK, NOCRED, p);
		VOP_INACTIVE(vp, p);
	} else {
		/*
		 * Any other processes trying to obtain this lock must first
		 * wait for VXLOCK to clear, then call the new lock operation.
		 */
		VOP_UNLOCK(vp);
	}

	/*
	 * Truncating an unlinked file during inactive can attach a new VM
	 * object. Detach it before the filesystem frees the inode. VXLOCK
	 * excludes new users. Since inactive unlocked the vnode, reacquire
	 * the drain lock before detaching the second object.
	 */
	if (active && vnode_uvm(vp) != NULL) {
		VOP_LOCK(vp, LK_EXCLUSIVE | LK_DRAIN);
		uvm_vnp_terminate(vp);
		VOP_UNLOCK(vp);
	}

	/*
	 * New private-data lookups are blocked and existing ones drained
	 * through the switch to dead_vops. A lookup cannot reach data already
	 * freed.
	 */
	vnode_interlock_enter(vp);
	vp->v_lflag |= VRECLAIM;
	vp->v_reclaimproc = curproc;
	while (vp->v_lockcount > 0)
		msleep_nsec(&vp->v_lockcount, &vp->v_interlock, PINOD, "vop_query",
		    INFSLP);
	mtx_leave(&vp->v_interlock);
	if (VOP_RECLAIM(vp, p))
		panic("vclean: cannot reclaim");
	cache_purge(vp);

	/*
	 * Done with purge, notify sleepers of the grim news.
	 */
	vnode_interlock_enter(vp);
	vp->v_op = &dead_vops;
	vp->v_reclaimproc = NULL;
	vp->v_lflag &= ~VRECLAIM;
	mtx_leave(&vp->v_interlock);
	VN_KNOTE(vp, NOTE_REVOKE);
	vp->v_tag = VT_NON;
#ifdef VFSLCKDEBUG
	vp->v_flag &= ~VLOCKSWORK;
#endif
	return (active);

out:
#ifdef UPC
	vn_io_leave(&state->vs_io);
	vclean_read_open(vp, state);
#endif
	mtx_leave(&vp->v_interlock);
	return -1;
}

static void
vclean_finish(struct vnode *vp, struct vclean_state *state)
{
	struct vnode_free_shard *home = vnode_home(vp);
	int do_wakeup = 0;

	mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	if (state->vs_active) {
		if (vusecount_dec(vp) == 0) {
			if (atomic_load_int(&vp->v_holdcnt) > 0)
				panic("vclean: not clean");
			vputonfreelist_locked(vp);
		}
	}

	KASSERT(vp->v_reclaimproc == NULL && !(vp->v_lflag & VRECLAIM));
	KASSERT(vp->v_lflag & VXLOCK);
	vp->v_lflag &= ~VXLOCK;
#ifdef UPC
	/* The interlocks still exclude reuse while I/O access is released. */
	vn_io_leave(&state->vs_io);
	vclean_read_open(vp, state);
#endif
	if ((vp->v_lflag & (VRECYCLE | VXWANT)) == VXWANT) {
		vp->v_lflag &= ~VXWANT;
		do_wakeup = 1;
	}
	mtx_leave(&vp->v_interlock);
	cache_fpl_write_end(vp);
	mtx_leave(&home->vfs_mtx);
	if (do_wakeup)
		wakeup(vp);
}

/*
 * Recycle an unused vnode to the front of the free list.
 */
int
vrecycle(struct vnode *vp, struct proc *p)
{
	return vgonel_mode(vp, p, VGONE_IDLE);
}

/*
 * Eliminate all activity associated with a vnode
 * in preparation for reuse.
 */
void
vgone(struct vnode *vp)
{
	struct proc *p = curproc;
	vgonel(vp, p);
}

/*
 * vgone, with struct proc.
 */
void
vgonel(struct vnode *vp, struct proc *p)
{
	(void)vgonel_mode(vp, p, 0);
}

static int
vgonel_mode(struct vnode *vp, struct proc *p, int mode)
{
	struct vnode_free_shard *home = vnode_home(vp);
	struct vclean_state state;
	struct specinfo *si;
	struct vnode *vq;
	struct vnode *vx;
	int purgespec = 0;

	/* The kernel lock protects the special-device hash. */
	if ((vp->v_type == VBLK || vp->v_type == VCHR) &&
	    vp->v_specinfo != NULL)
		KERNEL_ASSERT_LOCKED();

	if (vclean_start(vp, DOCLOSE, p, mode, &state) < 0)
		return 0;
	KASSERT(vp->v_uvcount == 0);
	/*
	 * Delete from old mount point vnode list, if on one.
	 */
	if (vp->v_mount != NULL)
		insmntque(vp, NULL);
	/*
	 * If special device, remove it from special device alias list
	 * if it is on one.
	 */
	if ((vp->v_type == VBLK || vp->v_type == VCHR) &&
	    vp->v_specinfo != NULL) {
		if ((vp->v_flag & VALIASED) == 0 && vp->v_type == VCHR &&
		    (cdevsw[major(vp->v_rdev)].d_flags & D_CLONE) &&
		    (minor(vp->v_rdev) >> CLONE_SHIFT == 0)) {
			free(vp->v_specbitmap, M_VNODE, CLONE_MAPSZ);
		}
		SLIST_REMOVE(vp->v_hashchain, vp, vnode, v_specnext);
		if (vp->v_flag & VALIASED) {
			vx = NULL;
			SLIST_FOREACH(vq, vp->v_hashchain, v_specnext) {
				if (vq->v_rdev != vp->v_rdev ||
				    vq->v_type != vp->v_type)
					continue;
				if (vx)
					break;
				vx = vq;
			}
			if (vx == NULL)
				panic("missing alias");
			if (vq == NULL)
				vx->v_flag &= ~VALIASED;
			vp->v_flag &= ~VALIASED;
		}
		purgespec = 1;
	}
	/*
	 * If it is on the freelist and not already at the head,
	 * move it to the head of the list.
	 */
	vnode_interlock_enter(vp);
	vp->v_type = VBAD;
	mtx_leave(&vp->v_interlock);

	if (purgespec) {
		si = lf_purgespec(&vp->v_specinfo);
		free(si, M_VNODE, sizeof(*si));
	}

	/*
	 * Move onto the free list, unless we were called from
	 * getnewvnode and we're not on any free list
	 */
	mtx_enter(&home->vfs_mtx);
	vnode_interlock_enter(vp);
	if (vp->v_usecount == 0 &&
	    (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)) {
		if (atomic_load_int(&vp->v_holdcnt) > 0)
			panic("vgonel: not clean");

		if (TAILQ_FIRST(&home->vfs_list[0]) != vp) {
			TAILQ_REMOVE(&home->vfs_list[0], vp, v_freelist);
			TAILQ_INSERT_HEAD(&home->vfs_list[0], vp, v_freelist);
		}
	}
	mtx_leave(&vp->v_interlock);
	mtx_leave(&home->vfs_mtx);

	vclean_finish(vp, &state);
	return 1;
}

/*
 * Lookup a vnode by device number.
 */
int
vfinddev(dev_t dev, enum vtype type, struct vnode **vpp)
{
	struct vnode *vp;
	int rc =0;

	SLIST_FOREACH(vp, &speclisth[SPECHASH(dev)], v_specnext) {
		if (dev != vp->v_rdev || type != vp->v_type)
			continue;
		*vpp = vp;
		rc = 1;
		break;
	}
	return (rc);
}

/*
 * Revoke all the vnodes corresponding to the specified minor number
 * range (endpoints inclusive) of the specified major.
 */
void
vdevgone(int maj, int minl, int minh, enum vtype type)
{
	struct vnode *vp;
	int mn;

	for (mn = minl; mn <= minh; mn++)
		if (vfinddev(makedev(maj, mn), type, &vp))
			VOP_REVOKE(vp, REVOKEALL);
}

/*
 * Calculate the total number of references to a special device.
 */
int
vcount(struct vnode *vp)
{
	struct vnode *vq;
	int count;

loop:
	if ((vp->v_flag & VALIASED) == 0)
		return (vp->v_usecount);
	count = 0;
	SLIST_FOREACH(vq, vp->v_hashchain, v_specnext) {
		if (vq->v_rdev != vp->v_rdev || vq->v_type != vp->v_type)
			continue;
		/*
		 * Alias, but not in use, so flush it out.
		 */
		if (vq->v_usecount == 0 && vq != vp) {
			vgone(vq);
			goto loop;
		}
		count += vq->v_usecount;
	}
	return (count);
}

#if defined(DEBUG) || defined(DIAGNOSTIC)
/*
 * Print out a description of a vnode.
 */
static char *typename[] =
   { "VNON", "VREG", "VDIR", "VBLK", "VCHR", "VLNK", "VSOCK", "VFIFO", "VBAD" };

void
vprint(char *label, struct vnode *vp)
{
	char buf[64];
	u_int lflags = READ_ONCE(vp->v_lflag);

	if (label != NULL)
		printf("%s: ", label);
	/* The diagnostic snapshot does not need to acquire the vnode lock. */
	printf("%p, type %s, use %u, write %u, hold %u, output %u, wait %u,",
		vp, typename[vp->v_type], vp->v_usecount, vp->v_writecount,
		atomic_load_int(&vp->v_holdcnt), READ_ONCE(vp->v_numoutput),
		READ_ONCE(vp->v_iowait));
	buf[0] = '\0';
	if (vp->v_flag & VROOT)
		strlcat(buf, "|VROOT", sizeof buf);
	if (vp->v_flag & VTEXT)
		strlcat(buf, "|VTEXT", sizeof buf);
	if (vp->v_flag & VSYSTEM)
		strlcat(buf, "|VSYSTEM", sizeof buf);
	if (lflags & VXLOCK)
		strlcat(buf, "|VXLOCK", sizeof buf);
	if (lflags & VXWANT)
		strlcat(buf, "|VXWANT", sizeof buf);
	if (READ_ONCE(vp->v_bioflag) & VBIOONFREELIST)
		strlcat(buf, "|VBIOONFREELIST", sizeof buf);
	if (READ_ONCE(vp->v_bioflag) & VBIOONSYNCLIST)
		strlcat(buf, "|VBIOONSYNCLIST", sizeof buf);
	if (vp->v_flag & VALIASED)
		strlcat(buf, "|VALIASED", sizeof buf);
	if (buf[0] != '\0')
		printf(" flags (%s)", &buf[1]);
	if (vp->v_data == NULL) {
		printf("\n");
	} else {
		printf("\n\t");
		VOP_PRINT(vp);
	}
}
#endif /* DEBUG || DIAGNOSTIC */

#ifdef DEBUG
/*
 * List all of the locked vnodes in the system.
 * Called when debugging the kernel.
 */
void
printlockedvnodes(void)
{
	struct mount *mp;
	struct vnode *vp;

	printf("Locked vnodes\n");

	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (vfs_busy(mp, VB_READ|VB_NOWAIT))
			continue;
		TAILQ_FOREACH(vp, &mp->mnt_vnodelist, v_mntvnodes) {
			if (VOP_ISLOCKED(vp))
				vprint(NULL, vp);
		}
		vfs_unbusy(mp);
	}

}
#endif

#ifndef SMALL_KERNEL
/*
 * Top level filesystem related information gathering.
 */
int
vfs_sysctl(int *name, u_int namelen, void *oldp, size_t *oldlenp, void *newp,
    size_t newlen, struct proc *p)
{
	struct vfsconf *vfsp, *tmpvfsp;
	struct bcachestats snapshot;
	int ret;

	/* all sysctl names at this level are at least name and field */
	if (namelen < 2)
		return (ENOTDIR);		/* overloaded */

	if (name[0] != VFS_GENERIC) {
		vfsp = vfs_bytypenum(name[0]);
		if (vfsp == NULL || vfsp->vfc_vfsops->vfs_sysctl == NULL)
			return (EOPNOTSUPP);

		return ((*vfsp->vfc_vfsops->vfs_sysctl)(&name[1], namelen - 1,
		    oldp, oldlenp, newp, newlen, p));
	}

	switch (name[1]) {
	case VFS_MAXTYPENUM:
		return (sysctl_rdint(oldp, oldlenp, newp, maxvfsconf));

	case VFS_CONF:
		if (namelen < 3)
			return (ENOTDIR);	/* overloaded */

		vfsp = vfs_bytypenum(name[2]);
		if (vfsp == NULL)
			return (EOPNOTSUPP);

		/* Make a copy, clear out kernel pointers */
		tmpvfsp = malloc(sizeof(*tmpvfsp), M_TEMP, M_WAITOK|M_ZERO);
		memcpy(tmpvfsp, vfsp, sizeof(*tmpvfsp));
		tmpvfsp->vfc_vfsops = NULL;

		ret = sysctl_rdstruct(oldp, oldlenp, newp, tmpvfsp,
		    sizeof(struct vfsconf));

		free(tmpvfsp, M_TEMP, sizeof(*tmpvfsp));
		return (ret);
	case VFS_BCACHESTAT:	/* buffer cache statistics */
		bufcache_stats(&snapshot);
		ret = sysctl_rdstruct(oldp, oldlenp, newp, &snapshot,
		    sizeof(snapshot));
		return(ret);
	}
	return (EOPNOTSUPP);
}
#endif /* SMALL_KERNEL */

/*
 * Check to see if a filesystem is mounted on a block device.
 */
int
vfs_mountedon(struct vnode *vp)
{
	struct vnode *vq;
	int error = 0;

	if (vp->v_specmountpoint != NULL)
		return (EBUSY);
	if (vp->v_flag & VALIASED) {
		SLIST_FOREACH(vq, vp->v_hashchain, v_specnext) {
			if (vq->v_rdev != vp->v_rdev ||
			    vq->v_type != vp->v_type)
				continue;
			if (vq->v_specmountpoint != NULL) {
				error = EBUSY;
				break;
			}
		}
	}
	return (error);
}

#ifdef NFSSERVER
/*
 * Build hash lists of net addresses and hang them off the mount point.
 * Called by vfs_export() to set up the lists of export addresses.
 */
int
vfs_hang_addrlist(struct mount *mp, struct netexport *nep,
    struct export_args *argp)
{
	struct netcred *np;
	struct radix_node_head *rnh;
	int nplen, i;
	struct radix_node *rn;
	struct sockaddr *saddr, *smask = NULL;
	int error;

	if (argp->ex_addrlen == 0) {
		if (mp->mnt_flag & MNT_DEFEXPORTED)
			return (EPERM);
		np = &nep->ne_defexported;
		/* fill in the kernel's ucred from userspace's xucred */
		if ((error = crfromxucred(&np->netc_anon, &argp->ex_anon)))
			return (error);
		atomic_setbits_int(&mp->mnt_flag, MNT_DEFEXPORTED);
		goto finish;
	}
	if (argp->ex_addrlen > MLEN || argp->ex_masklen > MLEN ||
	    argp->ex_addrlen < 0 || argp->ex_masklen < 0)
		return (EINVAL);
	nplen = sizeof(struct netcred) + argp->ex_addrlen + argp->ex_masklen;
	np = (struct netcred *)malloc(nplen, M_NETADDR, M_WAITOK|M_ZERO);
	np->netc_len = nplen;
	saddr = (struct sockaddr *)(np + 1);
	error = copyin(argp->ex_addr, saddr, argp->ex_addrlen);
	if (error)
		goto out;
	if (saddr->sa_len > argp->ex_addrlen)
		saddr->sa_len = argp->ex_addrlen;
	if (argp->ex_masklen) {
		smask = (struct sockaddr *)((caddr_t)saddr + argp->ex_addrlen);
		error = copyin(argp->ex_mask, smask, argp->ex_masklen);
		if (error)
			goto out;
		if (smask->sa_len > argp->ex_masklen)
			smask->sa_len = argp->ex_masklen;
	}
	/* fill in the kernel's ucred from userspace's xucred */
	if ((error = crfromxucred(&np->netc_anon, &argp->ex_anon)))
		goto out;
	i = saddr->sa_family;
	switch (i) {
	case AF_INET:
		if ((rnh = nep->ne_rtable_inet) == NULL) {
			if (!rn_inithead((void **)&nep->ne_rtable_inet,
			    offsetof(struct sockaddr_in, sin_addr))) {
				error = ENOBUFS;
				goto out;
			}
			rnh = nep->ne_rtable_inet;
		}
		break;
	default:
		error = EINVAL;
		goto out;
	}
	rn = rn_addroute(saddr, smask, rnh, np->netc_rnodes, 0);
	if (rn == NULL || np != (struct netcred *)rn) { /* already exists */
		error = EPERM;
		goto out;
	}
finish:
	np->netc_exflags = argp->ex_flags;
	return (0);
out:
	free(np, M_NETADDR, np->netc_len);
	return (error);
}

int
vfs_free_netcred(struct radix_node *rn, void *w, u_int id)
{
	struct radix_node_head *rnh = (struct radix_node_head *)w;
	struct netcred * np = (struct netcred *)rn;

	rn_delete(rn->rn_key, rn->rn_mask, rnh, NULL);
	free(np, M_NETADDR, np->netc_len);
	return (0);
}

/*
 * Free the net address hash lists that are hanging off the mount points.
 */
void
vfs_free_addrlist(struct netexport *nep)
{
	struct radix_node_head *rnh;

	if ((rnh = nep->ne_rtable_inet) != NULL) {
		rn_walktree(rnh, vfs_free_netcred, rnh);
		free(rnh, M_RTABLE, sizeof(*rnh));
		nep->ne_rtable_inet = NULL;
	}
}
#endif /* NFSSERVER */

int
vfs_export(struct mount *mp, struct netexport *nep, struct export_args *argp)
{
#ifdef NFSSERVER
	int error;

	if (argp->ex_flags & MNT_DELEXPORT) {
		vfs_free_addrlist(nep);
		atomic_clearbits_int(&mp->mnt_flag, (MNT_EXPORTED | MNT_DEFEXPORTED));
	}
	if (argp->ex_flags & MNT_EXPORTED) {
		if ((error = vfs_hang_addrlist(mp, nep, argp)) != 0)
			return (error);
		atomic_setbits_int(&mp->mnt_flag, MNT_EXPORTED);
	}
	return (0);
#else
	return (ENOTSUP);
#endif /* NFSSERVER */
}

struct netcred *
vfs_export_lookup(struct mount *mp, struct netexport *nep, struct mbuf *nam)
{
#ifdef NFSSERVER
	struct netcred *np;
	struct radix_node_head *rnh;
	struct sockaddr *saddr;

	np = NULL;
	if (READ_ONCE(mp->mnt_flag) & MNT_EXPORTED) {
		/*
		 * Lookup in the export list first.
		 */
		if (nam != NULL) {
			saddr = mtod(nam, struct sockaddr *);
			switch(saddr->sa_family) {
			case AF_INET:
				rnh = nep->ne_rtable_inet;
				break;
			default:
				rnh = NULL;
				break;
			}
			if (rnh != NULL)
				np = (struct netcred *)rn_match(saddr, rnh);
		}
		/*
		 * If no address match, use the default if it exists.
		 */
		if (np == NULL &&
		    (READ_ONCE(mp->mnt_flag) & MNT_DEFEXPORTED))
			np = &nep->ne_defexported;
	}
	return (np);
#else
	return (NULL);
#endif /* NFSSERVER */
}

/*
 * Do the usual access checking.
 * file_mode, uid and gid are from the vnode in question,
 * while acc_mode and cred are from the VOP_ACCESS parameter list
 */
int
vaccess(enum vtype type, mode_t file_mode, uid_t uid, gid_t gid,
    mode_t acc_mode, struct ucred *cred)
{
	mode_t mask;

	/* User id 0 always gets read/write access. */
	if (cred->cr_uid == 0) {
		/* For VEXEC, at least one of the execute bits must be set. */
		if ((acc_mode & VEXEC) && type != VDIR &&
		    (file_mode & (S_IXUSR|S_IXGRP|S_IXOTH)) == 0)
			return EACCES;
		return 0;
	}

	mask = 0;

	/* Otherwise, check the owner. */
	if (cred->cr_uid == uid) {
		if (acc_mode & VEXEC)
			mask |= S_IXUSR;
		if (acc_mode & VREAD)
			mask |= S_IRUSR;
		if (acc_mode & VWRITE)
			mask |= S_IWUSR;
		return (file_mode & mask) == mask ? 0 : EACCES;
	}

	/* Otherwise, check the groups. */
	if (groupmember(gid, cred)) {
		if (acc_mode & VEXEC)
			mask |= S_IXGRP;
		if (acc_mode & VREAD)
			mask |= S_IRGRP;
		if (acc_mode & VWRITE)
			mask |= S_IWGRP;
		return (file_mode & mask) == mask ? 0 : EACCES;
	}

	/* Otherwise, check everyone else. */
	if (acc_mode & VEXEC)
		mask |= S_IXOTH;
	if (acc_mode & VREAD)
		mask |= S_IROTH;
	if (acc_mode & VWRITE)
		mask |= S_IWOTH;
	return (file_mode & mask) == mask ? 0 : EACCES;
}

int
vnoperm(struct vnode *vp)
{
	if (vp->v_flag & VROOT || vp->v_mount == NULL)
		return 0;

	return (vp->v_mount->mnt_flag & MNT_NOPERM);
}

struct rwlock vfs_stall_lock = RWLOCK_INITIALIZER("vfs_stall");
unsigned int vfs_stalling = 0;

int
vfs_stall(struct proc *p, int stall)
{
	struct mount *mp, *next;
	int allerror = 0, error;

	if (stall) {
		atomic_inc_int(&vfs_stalling);
		rw_enter_write(&vfs_stall_lock);
	}

	/*
	 * The loop variable mp is protected by vfs_busy() so that it cannot
	 * be unmounted while VFS_SYNC() sleeps.  Traverse forward to keep the
	 * lock order consistent with dounmount().
	 */
	for (mp = vfs_mount_next(NULL, 0); mp != NULL; mp = next) {
		if (stall) {
			error = vfs_busy(mp, VB_WRITE|VB_WAIT|VB_DUPOK);
			if (error) {
				printf("%s: busy\n", mp->mnt_stat.f_mntonname);
				allerror = error;
				goto next;
			}
			uvm_vnp_sync(mp);
			error = VFS_SYNC(mp, MNT_WAIT, stall, p->p_ucred, p);
			if (error) {
				printf("%s: failed to sync\n",
				    mp->mnt_stat.f_mntonname);
				vfs_unbusy(mp);
				allerror = error;
				goto next;
			}
			atomic_setbits_int(&mp->mnt_flag, MNT_STALLED);
		} else {
			if (mp->mnt_flag & MNT_STALLED) {
				atomic_clearbits_int(&mp->mnt_flag, MNT_STALLED);
				vfs_unbusy(mp);
			}
		}
next:
		next = vfs_mount_next(mp, 0);
		vfs_mount_rele(mp);
	}

	if (!stall) {
		rw_exit_write(&vfs_stall_lock);
		atomic_dec_int(&vfs_stalling);
	}

	return (allerror);
}

void
vfs_stall_barrier(void)
{
	if (__predict_false(vfs_stalling)) {
		rw_enter_read(&vfs_stall_lock);
		rw_exit_read(&vfs_stall_lock);
	}
}

/* Writers cannot reopen either gate once shutdown closes it. */
static void
vfs_shutdown_gate(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_busy_cpu *bc;
	struct cpumem_iter cmi;

	mtx_enter(&mb->mb_updtmtx);
	if (!mb->mb_shutdown) {
		WRITE_ONCE(mb->mb_shutdown, VFS_SHUTDOWN_CLOSED);
		CPUMEM_FOREACH(bc, &cmi, mb->mb_cpus) {
			mtx_enter(&bc->mbc_mtx);
			bc->mbc_closed = 1;
			bc->mbc_updtclosed = 1;
			mtx_leave(&bc->mbc_mtx);
		}
	}
	mtx_leave(&mb->mb_updtmtx);
}

struct vfs_shutdown_sync_state {
	struct proc *ss_proc;
	int ss_error;
};

static int vfs_shutdown_children(struct mount *);

/* Report a skipped unmount only once across both passes. */
static int
vfs_report_unmount(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	int report;

	mtx_enter(&mb->mb_updtmtx);
	report = !ISSET(mb->mb_shutdown, VFS_UNMOUNT_REPORTED);
	WRITE_ONCE(mb->mb_shutdown,
	    mb->mb_shutdown | VFS_UNMOUNT_REPORTED);
	mtx_leave(&mb->mb_updtmtx);
	return report;
}

static void
vfs_unmount_idle(struct mount *mp)
{
	if (vfs_report_unmount(mp))
		printf("unmount of %s skipped after eight idle seconds\n",
		    mp->mnt_stat.f_mntonname);
}

static int
vfs_shutdown_sync_select(struct vnode *vp, void *arg)
{
	return vp->v_type == VREG;
}

static int
vfs_shutdown_sync_vnode(struct vnode *vp, void *arg)
{
	struct vfs_shutdown_sync_state *ss = arg;
	struct proc *p = ss->ss_proc;
	int error;

	error = VOP_FSYNC(vp, p->p_ucred, MNT_WAIT, p);
	if (ss->ss_error == 0)
		ss->ss_error = error;
	return 0;
}

/*
 * Shutdown can sync through reference-only pins without draining them. The
 * writer locks protect mount geometry. This terminal ASYNC change is never
 * published to admitted readers or restored by an older sync operation.
 */
static int
vfs_shutdown_sync_mount(struct mount *mp, struct proc *p)
{
	struct vfs_shutdown_sync_state ss;
	int error, skipped;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	if (ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT | MNT_RDONLY))
		return 0;
	if (VFS_IOPENDING(mp) == VFS_IO_NORESPONSE)
		return ETIMEDOUT;
	error = rw_enter(&mp->mnt_lock, RW_WRITE | RW_NOSLEEP);
	if (error != 0)
		return error;
	error = rw_enter(&mp->mnt_updtlock, RW_WRITE | RW_NOSLEEP);
	if (error != 0) {
		rw_exit_write(&mp->mnt_lock);
		return error;
	}
	mtx_enter(&mp->mnt_mtx);
	atomic_clearbits_int(&mp->mnt_flag, MNT_ASYNC);
	mp->mnt_sync_async = 0;
	mtx_leave(&mp->mnt_mtx);
	uvm_vnp_sync_mount(mp);
	error = VFS_SYNC(mp, MNT_WAIT, 0, p->p_ucred, p);
	if (ISSET(READ_ONCE(mp->mnt_flag), MNT_QUOTA)) {
		/* Quota sync can dirty pages after the filesystem scan. */
		ss.ss_proc = p;
		ss.ss_error = error;
		skipped = 0;
		(void)vfs_mount_foreach_vnode_locked(mp,
		    vfs_shutdown_sync_select, vfs_shutdown_sync_vnode,
		    &ss, &skipped);
		error = ss.ss_error;
		if (error == 0 && skipped != 0)
			error = EBUSY;
	}
	rw_exit_write(&mp->mnt_updtlock);
	rw_exit_write(&mp->mnt_lock);
	return error;
}

/* The worker retains the mount until it records completion. */
static void
vfs_shutdown_finish(struct mount *mp, int error, uint64_t runtime)
{
	struct vfs_busy_state *mb = mp->mnt_busy;

	KERNEL_ASSERT_LOCKED();
	mtx_enter(&mb->mb_updtmtx);
	mb->mb_shutdown_error = error;
	mb->mb_shutdown_worker.runtime = runtime;
	WRITE_ONCE(mb->mb_shutdown,
	    (mb->mb_shutdown & ~(VFS_SHUTDOWN_RUNNING |
	    VFS_SHUTDOWN_STALLED)) | VFS_SHUTDOWN_DONE);
	wakeup(mb);
	mtx_leave(&mb->mb_updtmtx);
}

/* The main thread has already waited for mount readers to leave. */
static int
vfs_shutdown_unmount_mount(struct mount *mp)
{
	int error;

	KERNEL_ASSERT_LOCKED();
	if (ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT))
		return 0;
	error = rw_enter(&mp->mnt_lock, RW_WRITE | RW_NOSLEEP);
	if (error != 0)
		return error;
	error = vfs_busy_drain(mp, VB_NOWAIT);
	if (error == 0 && vfs_shutdown_children(mp))
		error = EBUSY;
	if (error != 0) {
		vfs_unbusy(mp);
		return error;
	}
	return dounmount(mp, MNT_FORCE, curproc);
}

static void
vfs_shutdown_run_mount(struct mount *mp, int worker)
{
	struct timespec ts;
	uint64_t runtime = 0;
	int error, unmount;

	KERNEL_ASSERT_LOCKED();
	unmount = ISSET(READ_ONCE(mp->mnt_busy->mb_shutdown),
	    VFS_SHUTDOWN_UNMOUNT);
	error = unmount ? vfs_shutdown_unmount_mount(mp) :
	    vfs_shutdown_sync_mount(mp, curproc);
	if (error != 0 && !unmount)
		printf("shutdown sync of %s failed with error %d\n",
		    mp->mnt_stat.f_mntonname, error);
	if (worker) {
		(void)clock_gettime(curproc, CLOCK_THREAD_CPUTIME_ID, &ts);
		runtime = TIMESPEC_TO_NSEC(&ts);
	}
	vfs_shutdown_finish(mp, error, runtime);
	vfs_mount_rele(mp);
}

static void
vfs_shutdown_thread(void *arg)
{
	struct mount *mp = arg;

	KERNEL_ASSERT_LOCKED();
	/* The child can run before kthread_create() returns to its creator. */
	mp->mnt_busy->mb_shutdown_worker.proc = curproc;
	while (vfs_shutdown_sync_starting)
		(void)tsleep_nsec(&vfs_shutdown_sync_starting, PWAIT,
		    "vfsstart", INFSLP);
	vfs_shutdown_run_mount(mp, 1);
	kthread_exit(0);
}

/* Local creation failures run here after all mounts have been started. */
static void
vfs_shutdown_run_inline(struct mount *mp)
{
	u_int state = READ_ONCE(mp->mnt_busy->mb_shutdown);

	KERNEL_ASSERT_LOCKED();
	KASSERT(!vfs_shutdown_sync_starting);
	if ((state & (VFS_SHUTDOWN_INLINE | VFS_SHUTDOWN_RUNNING)) ==
	    (VFS_SHUTDOWN_INLINE | VFS_SHUTDOWN_RUNNING))
		vfs_shutdown_run_mount(mp, 0);
}

static int
vfs_shutdown_start_mount(struct mount *mp, int unmount)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	u_int state;
	int error;

	KERNEL_ASSERT_LOCKED();
	mtx_enter(&mb->mb_updtmtx);
	if (ISSET(mb->mb_shutdown, VFS_SHUTDOWN_RUNNING)) {
		mtx_leave(&mb->mb_updtmtx);
		return EBUSY;
	}
	mb->mb_shutdown_error = 0;
	mb->mb_shutdown_worker.runtime = 0;
	state = mb->mb_shutdown & ~(VFS_SHUTDOWN_DONE |
	    VFS_SHUTDOWN_STALLED | VFS_SHUTDOWN_UNMOUNT | VFS_SHUTDOWN_FINAL);
	state |= VFS_SHUTDOWN_RUNNING;
	if (unmount)
		state |= VFS_SHUTDOWN_UNMOUNT;
	WRITE_ONCE(mb->mb_shutdown, state);
	mtx_leave(&mb->mb_updtmtx);
	vfs_mount_take(mp);
	if (ISSET(state, VFS_SHUTDOWN_INLINE))
		return 0;
	error = kthread_create(vfs_shutdown_thread, mp, NULL, "vfsshutdown");
	if (error != 0) {
		if (ISSET(READ_ONCE(mp->mnt_flag), MNT_LOCAL)) {
			mtx_enter(&mb->mb_updtmtx);
			WRITE_ONCE(mb->mb_shutdown,
			    mb->mb_shutdown | VFS_SHUTDOWN_INLINE);
			mtx_leave(&mb->mb_updtmtx);
			return 0;
		}
		vfs_shutdown_finish(mp, error, 0);
		vfs_mount_rele(mp);
	}
	return error;
}

/* Queue every mount before releasing workers or running local fallbacks. */
static void
vfs_shutdown_sync_start(int initial)
{
	struct mount *mp, *next;
	struct vfs_busy_state *mb;
	int error;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	vfs_shutdown_sync_starting = 1;
	for (mp = vfs_mount_next(NULL, 1); mp != NULL; mp = next) {
		vfs_shutdown_gate(mp);
		(void)VFS_IOPENDING(mp);
		if (ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT | MNT_RDONLY) ||
		    mp->mnt_data == NULL)
			goto next;
		mb = mp->mnt_busy;
		mtx_enter(&mb->mb_updtmtx);
		if (ISSET(mb->mb_shutdown, VFS_SHUTDOWN_RUNNING)) {
			if (!initial)
				WRITE_ONCE(mb->mb_shutdown,
				    mb->mb_shutdown | VFS_SHUTDOWN_FINAL);
			mtx_leave(&mb->mb_updtmtx);
			goto next;
		}
		mtx_leave(&mb->mb_updtmtx);
		error = vfs_shutdown_start_mount(mp, 0);
		if (error != 0)
			printf("shutdown sync of %s failed with error %d\n",
			    mp->mnt_stat.f_mntonname, error);
next:
		next = vfs_mount_next(mp, 1);
		vfs_mount_rele(mp);
	}
#ifdef UPC
	if (initial)
		uvm_vnp_sync_start();
#endif
	vfs_shutdown_sync_starting = 0;
	wakeup(&vfs_shutdown_sync_starting);
	for (mp = vfs_mount_next(NULL, 1); mp != NULL; mp = next) {
		vfs_shutdown_run_inline(mp);
		next = vfs_mount_next(mp, 1);
		vfs_mount_rele(mp);
	}
}

struct vfs_shutdown_wait {
	uint64_t sw_since;
	uint64_t sw_runtime;
	uint64_t sw_idle;
};

/* Keep the final CPU interval after the worker publishes completion. */
static uint64_t
vfs_shutdown_runtime(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct tusage tu;
	struct proc *p;

	KERNEL_ASSERT_LOCKED();
	if (!ISSET(READ_ONCE(mb->mb_shutdown), VFS_SHUTDOWN_RUNNING))
		return mb->mb_shutdown_worker.runtime;
	p = mb->mb_shutdown_worker.proc;
	if (p == NULL)
		return 0;
	tuagg_get_proc(&tu, p);
	return TIMESPEC_TO_NSEC(&tu.tu_runtime);
}

/* Hold the scheduler lock until the idle decision is recorded. */
static int
vfs_shutdown_worker_asleep(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct proc *p;

	KERNEL_ASSERT_LOCKED();
	MUTEX_ASSERT_LOCKED(&sched_lock);
	if (!ISSET(mb->mb_shutdown, VFS_SHUTDOWN_RUNNING))
		return 1;
	p = mb->mb_shutdown_worker.proc;
	return p != NULL && p->p_stat == SSLEEP &&
	    !ISSET(p->p_flag, P_INSCHED);
}

/*
 * Charge only the latest sample when no I/O is pending and the worker is
 * asleep. Subtract its CPU time and advance the baseline on every sample.
 * A short wake for polling does not clear prior idle time. Pending I/O does.
 * Run-queue delay hidden between samples can add at most that sample's
 * actual elapsed time. The requested sleep between samples is 100 ms.
 */
static int
vfs_shutdown_sample(struct mount *mp, struct vfs_shutdown_wait *sw,
    int pending)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	uint64_t now, runtime, elapsed, used;
	int asleep, expired;

	KERNEL_ASSERT_LOCKED();
	if (pending == VFS_IO_PENDING) {
		mtx_enter(&mb->mb_updtmtx);
		WRITE_ONCE(mb->mb_shutdown,
		    mb->mb_shutdown & ~(VFS_SHUTDOWN_IDLE |
		    VFS_SHUTDOWN_STALLED));
		mtx_leave(&mb->mb_updtmtx);
	}
	SCHED_LOCK();
	runtime = vfs_shutdown_runtime(mp);
	asleep = vfs_shutdown_worker_asleep(mp);
	now = nsecuptime();
	if (pending == VFS_IO_PENDING)
		sw->sw_idle = 0;
	else if (sw->sw_since != 0 && asleep && runtime >= sw->sw_runtime) {
		elapsed = now - sw->sw_since;
		used = runtime - sw->sw_runtime;
		if (elapsed > used)
			sw->sw_idle += MIN(elapsed - used,
			    SEC_TO_NSEC(8) - sw->sw_idle);
	}
	sw->sw_since = now;
	sw->sw_runtime = runtime;
	expired = asleep && sw->sw_idle >= SEC_TO_NSEC(8);
	SCHED_UNLOCK();
	return expired;
}

/* A stalled worker receives no second idle interval without new I/O. */
static int
vfs_shutdown_wait_mount(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_shutdown_wait sw = { 0 };
	u_int state;
	int error, expired, idle, pending;

	KERNEL_ASSERT_LOCKED();
	vfs_shutdown_run_inline(mp);
	while (ISSET(READ_ONCE(mb->mb_shutdown), VFS_SHUTDOWN_RUNNING)) {
		pending = VFS_IOPENDING(mp);
		expired = vfs_shutdown_sample(mp, &sw, pending);
		if (pending != VFS_IO_PENDING &&
		    (expired || ISSET(READ_ONCE(mb->mb_shutdown),
		    VFS_SHUTDOWN_STALLED))) {
			pending = VFS_IOPENDING(mp);
			if (pending == VFS_IO_PENDING) {
				(void)vfs_shutdown_sample(mp, &sw, pending);
				continue;
			}
			mtx_enter(&mb->mb_updtmtx);
			SCHED_LOCK();
			state = mb->mb_shutdown;
			idle = ISSET(state, VFS_SHUTDOWN_RUNNING) &&
			    vfs_shutdown_worker_asleep(mp) &&
			    (ISSET(state, VFS_SHUTDOWN_STALLED) ||
			    sw.sw_idle >= SEC_TO_NSEC(8));
			if (idle) {
				state |= VFS_SHUTDOWN_STALLED;
				if (ISSET(state, VFS_SHUTDOWN_UNMOUNT))
					state |= VFS_SHUTDOWN_IDLE;
				WRITE_ONCE(mb->mb_shutdown, state);
			}
			SCHED_UNLOCK();
			mtx_leave(&mb->mb_updtmtx);
			if (idle)
				break;
		}
		(void)tsleep_nsec(mb, PWAIT, "vfswork", MSEC_TO_NSEC(100));
	}
	mtx_enter(&mb->mb_updtmtx);
	error = ISSET(mb->mb_shutdown, VFS_SHUTDOWN_RUNNING) ?
	    EBUSY : mb->mb_shutdown_error;
	mtx_leave(&mb->mb_updtmtx);
	return error;
}

static void
vfs_shutdown_sync_wait(void)
{
	struct mount *mp, *next;
	int error;

	KERNEL_ASSERT_LOCKED();
	for (mp = vfs_mount_next(NULL, 1); mp != NULL; mp = next) {
		(void)vfs_shutdown_wait_mount(mp);
		if (!ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT) &&
		    (READ_ONCE(mp->mnt_busy->mb_shutdown) &
		    (VFS_SHUTDOWN_RUNNING | VFS_SHUTDOWN_FINAL)) ==
		    VFS_SHUTDOWN_FINAL) {
			error = vfs_shutdown_start_mount(mp, 0);
			if (error == 0)
				(void)vfs_shutdown_wait_mount(mp);
			else
				printf("shutdown sync of %s failed with "
				    "error %d\n",
				    mp->mnt_stat.f_mntonname, error);
		}
		if (READ_ONCE(mp->mnt_busy->mb_shutdown) & VFS_SHUTDOWN_STALLED)
			printf("shutdown sync of %s skipped after eight "
			    "idle seconds\n", mp->mnt_stat.f_mntonname);
		next = vfs_mount_next(mp, 1);
		vfs_mount_rele(mp);
	}
}

/*
 * Pending device work and requests to a responding NFS server have no
 * deadline. The client's no-response state is idle despite retransmissions.
 * A sleeping holder is bounded only after other I/O on that device or NFS
 * mount stops. Reference releases do not restart the eight-second idle
 * interval. Only samples that find the worker asleep consume idle time,
 * after subtracting worker CPU time. A later pass tries an idle mount once
 * without waiting again.
 */
static int
vfs_busy_shutdown(struct mount *mp)
{
	struct vfs_busy_state *mb = mp->mnt_busy;
	struct vfs_shutdown_wait sw = { 0 };
	u_int state;
	int locked = 0, expired, idle, pending;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	vfs_shutdown_gate(mp);
	for (;;) {
		if (ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT))
			break;
		pending = VFS_IOPENDING(mp);
		expired = vfs_shutdown_sample(mp, &sw, pending);
		if (!locked && !ISSET(READ_ONCE(mb->mb_shutdown),
		    VFS_SHUTDOWN_RUNNING) && rw_enter(&mp->mnt_lock,
		    RW_WRITE | RW_NOSLEEP) == 0)
			locked = 1;
		if (locked && pending != VFS_IO_NORESPONSE &&
		    vfs_busy_drain(mp, VB_NOWAIT) == 0)
			return 0;
		if (pending != VFS_IO_PENDING &&
		    (expired || ISSET(READ_ONCE(mb->mb_shutdown),
		    VFS_SHUTDOWN_IDLE))) {
			pending = VFS_IOPENDING(mp);
			if (pending == VFS_IO_PENDING) {
				(void)vfs_shutdown_sample(mp, &sw, pending);
				continue;
			}
			state = READ_ONCE(mb->mb_shutdown);
			if (!locked && !ISSET(state, VFS_SHUTDOWN_RUNNING) &&
			    rw_enter(&mp->mnt_lock, RW_WRITE | RW_NOSLEEP) == 0)
				locked = 1;
			if (locked && pending != VFS_IO_NORESPONSE &&
			    vfs_busy_drain(mp, VB_NOWAIT) == 0)
				return 0;
			/* A final release must precede this verdict. */
			mtx_enter(&mb->mb_mtx);
			mtx_enter(&mb->mb_updtmtx);
			idle = pending == VFS_IO_NORESPONSE || !locked;
			idle = idle || vfs_busy_count(mp) != 0 ||
			    vfs_mount_read_count(mp) != 0;
			SCHED_LOCK();
			idle = idle && vfs_shutdown_worker_asleep(mp) &&
			    (ISSET(mb->mb_shutdown, VFS_SHUTDOWN_IDLE) ||
			    sw.sw_idle >= SEC_TO_NSEC(8));
			if (idle) {
				state = mb->mb_shutdown | VFS_SHUTDOWN_IDLE;
				if (ISSET(state, VFS_SHUTDOWN_RUNNING))
					state |= VFS_SHUTDOWN_STALLED;
				WRITE_ONCE(mb->mb_shutdown, state);
			}
			SCHED_UNLOCK();
			mtx_leave(&mb->mb_updtmtx);
			mtx_leave(&mb->mb_mtx);
			if (idle)
				break;
		}
		(void)tsleep_nsec(&nowake, PWAIT, "vfsunmnt",
		    MSEC_TO_NSEC(100));
	}
	if (locked)
		vfs_unbusy(mp);
	return EBUSY;
}

/* A skipped child must not be entered again by forced ancestor unmount. */
static int
vfs_shutdown_children(struct mount *parent)
{
	struct mount *mp, *next;
	int found;

	KERNEL_ASSERT_LOCKED();
	KASSERT(rw_write_held(&parent->mnt_lock));
	for (mp = vfs_mount_next(parent, 0); mp != NULL; mp = next) {
		found = mp->mnt_vnodecovered != NULL &&
		    mp->mnt_vnodecovered->v_mount == parent;
		if (found) {
			if (vfs_report_unmount(parent))
				printf("unmount of %s skipped because %s is "
				    "still mounted\n",
				    parent->mnt_stat.f_mntonname,
				    mp->mnt_stat.f_mntonname);
			vfs_mount_rele(mp);
			return 1;
		}
		next = vfs_mount_next(mp, 0);
		vfs_mount_rele(mp);
	}
	return 0;
}

/*
 * Unmount all file systems.
 * We traverse the list in reverse order under the assumption that doing so
 * will avoid needing to worry about dependencies.
 */
int
vfs_unmountall(void)
{
	struct mount *mp, *nmp;
	int allerror, error, again = 1;

	KERNEL_ASSERT_LOCKED();

 retry:
	allerror = 0;
	for (mp = vfs_mount_next(NULL, 1); mp != NULL; mp = nmp) {
		if (cold || panicstr != NULL)
			error = vfs_busy(mp, VB_WRITE | VB_NOWAIT);
		else
			error = vfs_busy_shutdown(mp);
		nmp = vfs_mount_next(mp, 1);
		if (error != 0) {
			if (!ISSET(READ_ONCE(mp->mnt_flag), MNT_UNMOUNT)) {
				if (ISSET(READ_ONCE(mp->mnt_busy->mb_shutdown),
				    VFS_SHUTDOWN_IDLE))
					vfs_unmount_idle(mp);
				else
					printf("unmount of %s failed with "
					    "error %d\n",
					    mp->mnt_stat.f_mntonname, error);
				allerror = 1;
			}
			vfs_mount_rele(mp);
			continue;
		}
		if (!cold && panicstr == NULL && vfs_shutdown_children(mp)) {
			allerror = 1;
			vfs_unbusy(mp);
			vfs_mount_rele(mp);
			continue;
		}
		if (cold || panicstr != NULL)
			error = dounmount(mp, MNT_FORCE, curproc);
		else {
			vfs_unbusy(mp);
			error = vfs_shutdown_start_mount(mp, 1);
			if (error == 0)
				error = vfs_shutdown_wait_mount(mp);
		}
		if (error != 0) {
			if (error == EBUSY &&
			    ISSET(READ_ONCE(mp->mnt_busy->mb_shutdown),
			    VFS_SHUTDOWN_IDLE))
				vfs_unmount_idle(mp);
			else
				printf("unmount of %s failed with error %d\n",
				    mp->mnt_stat.f_mntonname, error);
			allerror = 1;
		}
		vfs_mount_rele(mp);
	}

	if (allerror) {
		printf("WARNING: some file systems would not unmount\n");
		if (again) {
			printf("retrying\n");
			again = 0;
			goto retry;
		}
	}
	return allerror;
}

/*
 * The claimed buffer keeps its vnode association during output. Read the
 * callback under the interlock. Only the common callback can run without the
 * kernel lock. No filesystem VOP is entered here.
 */
int
vn_bwrite_generic(struct vnode *vp)
{
	int generic;

	vnode_interlock_enter(vp);
	generic = !ISSET(vp->v_lflag, VXLOCK) &&
	    vp->v_op->vop_bwrite == vop_generic_bwrite;
	mtx_leave(&vp->v_interlock);
	return (generic);
}

static int vfs_syncwait_internal(struct proc *, int, int);

/* Sync and unmount file systems before shutting down. */
void
vfs_shutdown(struct proc *p)
{
	int nbusy, normal;

#ifdef ACCOUNTING
	acct_shutdown();
#endif

	printf("syncing disks...");
	normal = !cold && panicstr == NULL;

	if (panicstr == NULL) {
		if (normal)
			vfs_shutdown_sync_start(1);
		else
			sys_sync(p, NULL, NULL);
		(void)vfs_unmountall();
		if (normal) {
			vfs_shutdown_sync_start(0);
			vfs_shutdown_sync_wait();
		}
	}

#if NSOFTRAID > 0
	sr_quiesce();
#endif

	nbusy = vfs_syncwait_internal(p, 1, normal);
	if (nbusy)
		printf(" giving up\n");
	else
		printf(" done\n");
}

/*
 * Sync file systems and wait for busy buffers to finish.
 */
int
vfs_syncwait(struct proc *p, int verbose)
{
	return vfs_syncwait_internal(p, verbose, 0);
}

static int
vfs_syncwait_internal(struct proc *p, int verbose, int shutdown)
{
	struct buf *bp;
	int iter, nbusy, dcount, s;
#ifdef MULTIPROCESSOR
	int hold_count;
#endif

	KERNEL_ASSERT_LOCKED();
	if (!shutdown)
		sys_sync(p, NULL, NULL);

	/* Wait for sync to finish. */
	dcount = 10000;
	for (iter = 0; iter < 20; iter++) {
again:
		bp = shutdown ? buf_shutdownscan(&nbusy) : buf_syncscan(&nbusy);
		if (bp != NULL) {
			/* Soft updates may redirty this buffer after output. */
			s = splbio();
			buf_acquire(bp);
			splx(s);
			bawrite(bp);
			if (dcount-- <= 0) {
				if (verbose)
					printf("softdep ");
				return 1;
			}
			/*
			 * Mapping and output may sleep while other headers
			 * are released.
			 */
			goto again;
		}
		if (nbusy == 0)
			break;
		if (verbose)
			printf("%d ", nbusy);
		if (!cold && panicstr == NULL) {
			/*
			 * Completion tasks must run before the next scan.
			 * The last normal iteration reports a fresh count.
			 */
			if (iter == 19)
				break;
			(void)tsleep_nsec(&nowake, PWAIT, "vfsflush",
			    MSEC_TO_NSEC(40 * (iter + 1)));
			continue;
		}
		/* Cold and panic shutdown can only poll for completion. */
#ifdef MULTIPROCESSOR
		if (__mp_lock_held(&kernel_lock, curcpu()))
			hold_count = __mp_release_all(&kernel_lock);
		else
			hold_count = 0;
#endif
		DELAY(40000 * iter);
#ifdef MULTIPROCESSOR
		if (hold_count)
			__mp_acquire_count(&kernel_lock, hold_count);
#endif
	}

	return nbusy;
}


/*
 * Routines dealing with vnodes and buffers
 */

/*
 * The vnode remains valid until the matching vwakeup. Its mutex protects the
 * output count and waiters. Release it before callbacks, vnode release or page
 * completion.
 */
void
vstartio(struct vnode *vp)
{
	(void)vstartio_waited(vp);
}

/* Registering the new output also returns whether a thread is waiting. */
int
vstartio_waited(struct vnode *vp)
{
	int waited;

	mtx_enter(&vp->v_output_mtx);
	if (vp->v_numoutput == UINT_MAX)
		panic("vstartio: numoutput overflow");
	vp->v_numoutput++;
	waited = vp->v_iowait != 0;
	mtx_leave(&vp->v_output_mtx);
	return (waited);
}

u_int
vnumoutput(struct vnode *vp)
{
	u_int count;

	mtx_enter(&vp->v_output_mtx);
	count = vp->v_numoutput;
	mtx_leave(&vp->v_output_mtx);
	return count;
}

/*
 * The caller holds the vnode while waiting for its output count to reach zero.
 */
int
vwaitforio(struct vnode *vp, int slpflag, char *wmesg, uint64_t timeo)
{
	int error = 0;

	mtx_enter(&vp->v_output_mtx);
	if (vp->v_numoutput == 0) {
		mtx_leave(&vp->v_output_mtx);
		return (0);
	}
	if (vp->v_iowait == UINT_MAX)
		panic("vwaitforio: waiter overflow");
	vp->v_iowait++;
#ifdef BIO_PROVIDER_ENABLED
	mtx_leave(&vp->v_output_mtx);
	/* New writes see v_iowait before entering the device queue. */
	buf_promote_vnode(vp);
#ifdef UPC
	uvm_pc_job_promote_vnode(vp);
#endif
	mtx_enter(&vp->v_output_mtx);
#endif
	while (vp->v_numoutput != 0) {
		error = msleep_nsec(&vp->v_numoutput, &vp->v_output_mtx,
		    slpflag | (PRIBIO + 1), wmesg, timeo);
		if (error)
			break;
	}
	vp->v_iowait--;
	mtx_leave(&vp->v_output_mtx);

	return (error);
}

/* Completing the last write wakes the threads waiting for output. */
void
vwakeup(struct vnode *vp)
{
	if (vp == NULL)
		return;
	mtx_enter(&vp->v_output_mtx);
	if (vp->v_numoutput == 0)
		panic("vwakeup: neg numoutput");
	if (--vp->v_numoutput == 0 && vp->v_iowait != 0)
		wakeup(&vp->v_numoutput);
	mtx_leave(&vp->v_output_mtx);
}



/*
 * Flush out and invalidate all buffers associated with a vnode.
 * Called with the underlying object locked.
 */
int
vinvalbuf(struct vnode *vp, int flags, struct ucred *cred, struct proc *p,
    int slpflag, uint64_t slptimeo)
{
	struct buf_walk walk;
	struct buf *bp;
	int s, error, list, present;

#ifdef VFSLCKDEBUG
	if ((vp->v_flag & VLOCKSWORK) && !VOP_ISLOCKED(vp))
		panic("%s: vp isn't locked, vp %p", __func__, vp);
#endif

restart:
	if (flags & V_SAVE) {
		vwaitforio(vp, 0, "vinvalbuf", INFSLP);
		if (!buf_vlist_empty(vp, BUF_VLIST_DIRTY)) {
			if ((error = VOP_FSYNC(vp, cred, MNT_WAIT, p)) != 0)
				return (error);
			if (vnumoutput(vp) != 0 ||
			    !buf_vlist_empty(vp, BUF_VLIST_DIRTY))
				panic("%s: dirty bufs, vp %p", __func__, vp);
		}
	}
	for (list = BUF_VLIST_CLEAN; list <= BUF_VLIST_DIRTY; list++) {
		buf_walk_init(&walk, vp, list);
		while (buf_walk_next(&walk, &bp)) {
			if (bp == NULL)
				goto pause;
			if ((flags & V_SAVEMETA) && bp->b_lblkno < 0) {
				buf_unclaim(bp);
				goto pause;
			}
			s = splbio();
			bufcache_take(bp);
			/*
			 * NFS can queue a delayed write while this caller
			 * sleeps.
			 */
			if ((bp->b_flags & B_DELWRI) && (flags & V_SAVE)) {
				buf_acquire(bp);
				splx(s);
				(void)VOP_BWRITE(bp);
			} else {
				buf_acquire_nomap(bp);
				bp->b_flags |= B_INVAL;
				brelse(bp);
				splx(s);
			}
pause:
			buf_walk_pause(&walk);
		}
		buf_walk_done(&walk);
	}
	/*
	 * The final check includes newly added buffers and registers a wait
	 * for a header that is still claimed.
	 */
	for (list = BUF_VLIST_CLEAN; list <= BUF_VLIST_DIRTY; list++) {
		error = buf_vlist_wait(vp, list,
		    (flags & V_SAVEMETA) ? BUF_VWAIT_SKIPMETA : 0,
		    slpflag, slptimeo, &present);
		if (error != 0)
			return (error);
		if (present)
			goto restart;
	}
	return (0);
}

void
vflushbuf(struct vnode *vp, int sync)
{
	struct buf_walk walk;
	struct buf *bp;
	int s, present;

loop:
	buf_walk_init(&walk, vp, BUF_VLIST_DIRTY);
	while (buf_walk_next(&walk, &bp)) {
		if (bp == NULL)
			goto pause;
		if ((bp->b_flags & B_DELWRI) == 0)
			panic("vflushbuf: not dirty");
		s = splbio();
		bufcache_take(bp);
		buf_acquire(bp);
		splx(s);
		/* Indirect output has no cheap per-vnode join below. */
		if (bp->b_vp == vp || sync == 0)
			(void)bawrite(bp);
		else
			(void)bwrite(bp);
pause:
		buf_walk_pause(&walk);
	}
	buf_walk_done(&walk);
	if (sync == 0)
		return;
	/*
	 * A dirty buffer can be claimed before vstartio increments v_numoutput.
	 */
	(void)buf_vlist_wait(vp, BUF_VLIST_DIRTY, 0, 0, INFSLP, &present);
	if (present)
		goto loop;
	vwaitforio(vp, 0, "vflushbuf", INFSLP);
	if (!buf_vlist_empty(vp, BUF_VLIST_DIRTY))
		goto loop;
}


#ifdef DDB
#include <machine/db_machdep.h>
#include <ddb/db_interface.h>

void
vfs_buf_print(void *b, int full,
    int (*pr)(const char *, ...) __attribute__((__format__(__kprintf__,1,2))))
{
	struct buf *bp = b;

	(*pr)("  vp %p lblkno 0x%llx blkno 0x%llx dev 0x%x\n"
	      "  proc %p error %d flags %lb\n",
	    bp->b_vp, (int64_t)bp->b_lblkno, (int64_t)bp->b_blkno, bp->b_dev,
	    bp->b_proc, bp->b_error, bp->b_flags, B_BITS);

	(*pr)("  bufsize 0x%lx bcount 0x%lx resid 0x%lx\n"
	      "  data %p saveaddr %p iodone %p\n",
	    bp->b_bufsize, bp->b_bcount, (long)bp->b_resid,
	    bp->b_data, bp->b_saveaddr,
	    bp->b_iodone);

	(*pr)("  dirty {off 0x%x end 0x%x} valid {off 0x%x end 0x%x}\n",
	    bp->b_dirtyoff, bp->b_dirtyend, bp->b_validoff, bp->b_validend);

}

const char *vtypes[] = { VTYPE_NAMES };
const char *vtags[] = { VTAG_NAMES };

void
vfs_vnode_print(void *v, int full,
    int (*pr)(const char *, ...) __attribute__((__format__(__kprintf__,1,2))))
{
	struct vnode *vp = v;

	(*pr)("tag %s(%d) type %s(%d) mount %p typedata %p\n",
	      (u_int)vp->v_tag >= nitems(vtags)? "<unk>":vtags[vp->v_tag],
	      vp->v_tag,
	      (u_int)vp->v_type >= nitems(vtypes)? "<unk>":vtypes[vp->v_type],
	      vp->v_type, vp->v_mount, vp->v_mountedhere);

	/* DDB may have stopped a CPU holding the output mutex. */
	(*pr)("data %p usecount %d writecount %d holdcnt %d "
	      "numoutput %u iowait %u\n",
	      vp->v_data, vp->v_usecount, vp->v_writecount,
	      atomic_load_int(&vp->v_holdcnt), READ_ONCE(vp->v_numoutput),
	      READ_ONCE(vp->v_iowait));

	/* uvm_object_printit(&vp->v_uobj, full, pr); */

	if (full) {
		struct buf_link *link;
		struct buf *bp;

		(*pr)("clean bufs:\n");
		LIST_FOREACH(link, &vp->v_cleanblkhd, bl_entry) {
			bp = link->bl_buf;
			if (bp == NULL)
				continue;
			(*pr)(" bp %p\n", bp);
			vfs_buf_print(bp, full, pr);
		}

		(*pr)("dirty bufs:\n");
		LIST_FOREACH(link, &vp->v_dirtyblkhd, bl_entry) {
			bp = link->bl_buf;
			if (bp == NULL)
				continue;
			(*pr)(" bp %p\n", bp);
			vfs_buf_print(bp, full, pr);
		}
	}
}

void
vfs_mount_print(struct mount *mp, int full,
    int (*pr)(const char *, ...) __attribute__((__format__(__kprintf__,1,2))))
{
	struct vfsconf *vfc = mp->mnt_vfc;
	struct vnode *vp;
	int cnt;

	(*pr)("flags %b\nvnodecovered %p syncer %p data %p\n",
	    mp->mnt_flag, MNT_BITS,
	    mp->mnt_vnodecovered, mp->mnt_syncer, mp->mnt_data);

	(*pr)("vfsconf: ops %p name \"%s\" num %d ref %u flags 0x%x\n",
	    vfc->vfc_vfsops, vfc->vfc_name, vfc->vfc_typenum,
	    vfc->vfc_refcount, vfc->vfc_flags);

	(*pr)("statvfs cache: bsize %x iosize %x\n"
	    "blocks %llu free %llu avail %lld\n",
	    mp->mnt_stat.f_bsize, mp->mnt_stat.f_iosize, mp->mnt_stat.f_blocks,
	    mp->mnt_stat.f_bfree, mp->mnt_stat.f_bavail);

	(*pr)("  files %llu ffiles %llu favail %lld\n", mp->mnt_stat.f_files,
	    mp->mnt_stat.f_ffree, mp->mnt_stat.f_favail);

	(*pr)("  f_fsidx {0x%x, 0x%x} owner %u ctime 0x%llx\n",
	    mp->mnt_stat.f_fsid.val[0], mp->mnt_stat.f_fsid.val[1],
	    mp->mnt_stat.f_owner, mp->mnt_stat.f_ctime);

	(*pr)("  syncwrites %llu asyncwrites = %llu\n",
	    mp->mnt_stat.f_syncwrites, mp->mnt_stat.f_asyncwrites);

	(*pr)("  syncreads %llu asyncreads = %llu\n",
	    mp->mnt_stat.f_syncreads, mp->mnt_stat.f_asyncreads);

	(*pr)("  fstype \"%s\" mnton \"%s\" mntfrom \"%s\" mntspec \"%s\"\n",
	    mp->mnt_stat.f_fstypename, mp->mnt_stat.f_mntonname,
	    mp->mnt_stat.f_mntfromname, mp->mnt_stat.f_mntfromspec);

	(*pr)("locked vnodes:");
	/* XXX would take mountlist lock, except ddb has no context */
	cnt = 0;
	TAILQ_FOREACH(vp, &mp->mnt_vnodelist, v_mntvnodes) {
		if (VOP_ISLOCKED(vp)) {
			if (cnt == 0)
				(*pr)("\n  %p", vp);
			else if ((cnt % (72 / (sizeof(void *) * 2 + 4))) == 0)
				(*pr)(",\n  %p", vp);
			else
				(*pr)(", %p", vp);
			cnt++;
		}
	}
	(*pr)("\n");

	if (full) {
		(*pr)("all vnodes:");
		/* XXX would take mountlist lock, except ddb has no context */
		cnt = 0;
		TAILQ_FOREACH(vp, &mp->mnt_vnodelist, v_mntvnodes) {
			if (cnt == 0)
				(*pr)("\n  %p", vp);
			else if ((cnt % (72 / (sizeof(void *) * 2 + 4))) == 0)
				(*pr)(",\n  %p", vp);
			else
				(*pr)(", %p", vp);
			cnt++;
		}
		(*pr)("\n");
	}
}
#endif /* DDB */

#ifdef UPC
struct vnode_event *
vn_event_alloc(void)
{
	struct vnode_event *ve;

	ve = pool_get(&vnode_event_pool, PR_WAITOK | PR_ZERO);
	mtx_init(&ve->ve_mtx, IPL_NONE);
	klist_init_mutex(&ve->ve_klist, &ve->ve_mtx);
	return ve;
}

void
vn_event_free(struct vnode_event *ve)
{
	KASSERT(ve->ve_refs == 0);
	klist_free(&ve->ve_klist);
	pool_put(&vnode_event_pool, ve);
}

/* Retain the object before dropping the interlock to take its mutex. */
struct vnode_event *
vn_event_enter(struct vnode *vp)
{
	struct vnode_event *ve;

	if (READ_ONCE(vp->v_event) == NULL)
		return NULL;
	vnode_interlock_enter(vp);
	ve = vp->v_event;
	if (ve != NULL) {
		if (ve->ve_refs == UINT_MAX)
			panic("vnode event reference overflow");
		ve->ve_refs++;
	}
	mtx_leave(&vp->v_interlock);
	if (ve != NULL)
		mtx_enter(&ve->ve_mtx);
	return ve;
}

void
vn_event_leave(struct vnode *vp, struct vnode_event *ve)
{
	mtx_leave(&ve->ve_mtx);
	vnode_interlock_enter(vp);
	KASSERT(ve->ve_refs != 0);
	if (--ve->ve_refs == 0 && vp->v_event != ve)
		wakeup(ve);
	mtx_leave(&vp->v_interlock);
}

/* Return an unused allocation for the caller to free after unlocking. */
struct vnode_event *
vn_event_attach(struct vnode *vp, struct vnode_event *allocated,
    struct knote *kn, off_t size)
{
	struct vnode_event *ve;

	vnode_interlock_enter(vp);
	ve = vp->v_event;
	if (ve == NULL) {
		ve = allocated;
		allocated = NULL;
	}
	mtx_enter(&ve->ve_mtx);
	KASSERT(!ve->ve_revoked);
	ve->ve_size = size;
	klist_insert_locked(&ve->ve_klist, kn);
	if (vp->v_event == NULL)
		WRITE_ONCE(vp->v_event, ve);
	mtx_leave(&ve->ve_mtx);
	mtx_leave(&vp->v_interlock);
	return allocated;
}

/*
 * Removing the last knote stops new references. Earlier callbacks have
 * left the event mutex. Remaining references can only visit the empty
 * list and drop their count, without taking a kqueue or filesystem lock.
 * A new attach may install another object while this one drains.
 */
void
vn_event_detach(struct vnode *vp, struct knote *kn)
{
	struct vnode_event *ve;
	int last;

	vnode_interlock_enter(vp);
	ve = vp->v_event;
	KASSERT(ve != NULL);
	mtx_enter(&ve->ve_mtx);
	klist_remove_locked(&ve->ve_klist, kn);
	last = klist_empty(&ve->ve_klist);
	if (last)
		WRITE_ONCE(vp->v_event, NULL);
	mtx_leave(&ve->ve_mtx);
	if (last) {
		while (ve->ve_refs != 0)
			msleep_nsec(ve, &vp->v_interlock, PINOD, "vnevent",
			    INFSLP);
	}
	mtx_leave(&vp->v_interlock);
	if (last)
		vn_event_free(ve);
}
#endif

void
copy_statfs_info(struct statfs *sbp, struct mount *mp)
{
	const struct statfs *mbp;

	strncpy(sbp->f_fstypename, mp->mnt_vfc->vfc_name, MFSNAMELEN);

	if (sbp == (mbp = &mp->mnt_stat))
		return;

	mtx_enter(&mp->mnt_mtx);
	sbp->f_fsid = mbp->f_fsid;
	sbp->f_owner = mbp->f_owner;
	sbp->f_flags = mbp->f_flags;
	bio_mountstats(sbp, mbp);
	sbp->f_namemax = mbp->f_namemax;
	sbp->f_ctime = mbp->f_ctime;
	memcpy(sbp->f_mntonname, mp->mnt_stat.f_mntonname, MNAMELEN);
	memcpy(sbp->f_mntfromname, mp->mnt_stat.f_mntfromname, MNAMELEN);
	memcpy(sbp->f_mntfromspec, mp->mnt_stat.f_mntfromspec, MNAMELEN);
	memcpy(&sbp->mount_info, &mp->mnt_stat.mount_info,
	    sizeof(union mount_info));
	mtx_leave(&mp->mnt_mtx);
}

#ifdef UPC
/*
 * One mutex protects the vnode event snapshot and MP filter list. Data and
 * metadata have already changed. Filter callbacks do not lock vnodes,
 * filesystems or VM objects or inspect inodes. The knote's file reference
 * keeps the storage alive after revoke.
 */
void
vn_event_notify(struct vnode *vp, long hint, off_t size)
{
	struct vnode_event *ve;

	ve = vn_event_enter(vp);
	if (ve == NULL)
		return;
	if (hint & NOTE_REVOKE)
		ve->ve_revoked = 1;
	else if (!ve->ve_revoked)
		ve->ve_size = size;
	knote_locked(&ve->ve_klist, hint);
	vn_event_leave(vp, ve);
}

/*
 * Commit data and timestamps before testing for regular-file filters.
 * Registration snapshots the resulting size under the event mutex. The
 * pointer may only be followed after taking a temporary reference.
 * Always report size changes and revoke through vn_event_notify().
 */
void
vn_event_write(struct vnode *vp, off_t size)
{
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	membar_sync();
	if (READ_ONCE(vp->v_event) == NULL)
		return;
	vn_event_notify(vp, NOTE_WRITE, size);
}

#endif

/*
 * Existing vnode producers still notify their list under the kernel lock. The
 * additional filesystem callback snapshots the file size for MP FFS filters.
 * Revoke must reach those filters even after vclean changes the vector to
 * dead_vops and frees the inode.
 */
void
vn_knote(struct vnode *vp, long hint)
{
#ifdef UPC
	const struct vops *ops;
#endif
	int held;

	/*
	 * Finish the change before testing for listeners. Registration after
	 * this test observes the new state. Do not follow the list head or
	 * event pointer without its lock. Registration takes a fresh size
	 * snapshot.
	 */
	membar_sync();
#ifdef UPC
	if (READ_ONCE(SLIST_FIRST(&vp->v_klist.kl_list)) == NULL &&
	    READ_ONCE(vp->v_event) == NULL) {
		if (hint & NOTE_REVOKE)
			vn_event_notify(vp, hint, 0);
		return;
	}
#else
	if (READ_ONCE(SLIST_FIRST(&vp->v_klist.kl_list)) == NULL)
		return;
#endif
	held = vfs_kernel_enter();
	knote_locked(&vp->v_klist, hint);

#ifdef UPC
	ops = READ_ONCE(vp->v_op);
	if (hint & NOTE_REVOKE)
		vn_event_notify(vp, hint, 0);
	else if (vp->v_type == VREG && ops->vop_knote != NULL)
		(ops->vop_knote)(vp, hint);
#endif
	if (held)
		KERNEL_UNLOCK();
}
