/*	$OpenBSD: uvm_vnode.c,v 1.155 2026/11/30 20:54:46 kettenis Exp $	*/
/*	$NetBSD: uvm_vnode.c,v 1.36 2000/11/24 20:34:01 chs Exp $	*/

/*
 * Copyright (c) 1997 Charles D. Cranor and Washington University.
 * Copyright (c) 1991, 1993
 *      The Regents of the University of California.
 * Copyright (c) 1990 University of Utah.
 *
 * All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * the Systems Programming Group of the University of Utah Computer
 * Science Department.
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
 *      @(#)vnode_pager.c       8.8 (Berkeley) 2/13/94
 * from: Id: uvm_vnode.c,v 1.1.2.26 1998/02/02 20:38:07 chuck Exp
 */

/*
 * uvm_vnode.c: the vnode pager.
 */

#include <sys/param.h>
#include <sys/atomic.h>
#include <sys/systm.h>
#include <sys/pool.h>
#include <sys/proc.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/buf.h>
#include <sys/lock.h>
#include <sys/disklabel.h>
#include <sys/fcntl.h>
#include <sys/conf.h>
#include <sys/rwlock.h>
#include <sys/dkio.h>
#include <sys/specdev.h>

#include <uvm/uvm.h>
#include <uvm/uvm_vnode.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#endif

/*
 * private global data structure
 *
 * we keep a list of writeable active vnode-backed VM objects for sync op.
 * we keep a simpleq of vnodes that are currently being sync'd.
 */
struct pool			uvm_vnode_pool;
TAILQ_HEAD(, uvm_vnode)		uvn_wlist =	/* [W] writeable uvns */
    TAILQ_HEAD_INITIALIZER(uvn_wlist);
static struct mutex uvn_wlist_mtx = MUTEX_INITIALIZER(IPL_VM);
#ifdef UPC
static unsigned int uvn_wcount;		/* [W] bounded cleaner pass size */
static struct uvm_vnode *uvn_wpending;	/* [a] pending list additions */
#endif
SIMPLEQ_HEAD(, uvm_vnode)	uvn_sync_q;	/* [S] sync'ing uvns */
struct rwlock uvn_sync_lock;			/* locks sync operation */

extern int rebooting;

/*
 * functions
 */
void		 uvn_cluster(struct uvm_object *, voff_t, voff_t *, voff_t *);
void		 uvn_detach(struct uvm_object *);
boolean_t	 uvn_flush(struct uvm_object *, voff_t, voff_t, int);
int		 uvn_get(struct uvm_object *, voff_t, vm_page_t *, int *, int,
		     vm_prot_t, int, int);
void		 uvn_init(void);
int		 uvn_io(struct uvm_vnode *, vm_page_t *, int, int, int, int *);
int		 uvn_put(struct uvm_object *, vm_page_t *, int, boolean_t);
void		 uvn_reference(struct uvm_object *);
static int	 uvn_write_retry(int, int);

#ifdef UPC
/*
 * A new writable object uses the next link until a list operation collects it.
 * Removal holds the object lock and collects pending additions under the list
 * mutex before using the previous link. No object lock is taken here.
 */
static void
uvn_writeable_drain(void)
{
	struct uvm_vnode *uvn, *next;

	MUTEX_ASSERT_LOCKED(&uvn_wlist_mtx);

	uvn = atomic_swap_ptr(&uvn_wpending, NULL);
	membar_consumer();
	while (uvn != NULL) {
		next = TAILQ_NEXT(uvn, u_wlist);
		TAILQ_INSERT_TAIL(&uvn_wlist, uvn, u_wlist);
		uvn_wcount++;
		uvn = next;
	}
}
#endif

/* A cleaner only tries the object lock while holding the list mutex. */
static void
uvn_writeable_add(struct uvm_vnode *uvn)
{
#ifdef UPC
	struct uvm_vnode *head, *actual;
#endif

	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	KASSERT(!(uvn->u_flags & UVM_VNODE_WRITEABLE));
#ifdef UPC
	uvn->u_flags |= UVM_VNODE_WRITEABLE;
	head = READ_ONCE(uvn_wpending);
	for (;;) {
		TAILQ_NEXT(uvn, u_wlist) = head;
		membar_producer();
		actual = atomic_cas_ptr(&uvn_wpending, head, uvn);
		if (actual == head)
			break;
		head = actual;
	}
#else
	mtx_enter(&uvn_wlist_mtx);
	uvn->u_flags |= UVM_VNODE_WRITEABLE;
	TAILQ_INSERT_TAIL(&uvn_wlist, uvn, u_wlist);
	mtx_leave(&uvn_wlist_mtx);
#endif
}

static void
uvn_writeable_remove(struct uvm_vnode *uvn)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	KASSERT(uvn->u_flags & UVM_VNODE_WRITEABLE);

	mtx_enter(&uvn_wlist_mtx);
#ifdef UPC
	uvn_writeable_drain();
#endif
	TAILQ_REMOVE(&uvn_wlist, uvn, u_wlist);
	uvn->u_flags &= ~UVM_VNODE_WRITEABLE;
#ifdef UPC
	KASSERT(uvn_wcount != 0);
	uvn_wcount--;
#endif
	mtx_leave(&uvn_wlist_mtx);
}

/*
 * master pager structure
 */
const struct uvm_pagerops uvm_vnodeops = {
	.pgo_init = uvn_init,
	.pgo_reference = uvn_reference,
	.pgo_detach = uvn_detach,
	.pgo_flush = uvn_flush,
	.pgo_get = uvn_get,
	.pgo_put = uvn_put,
	.pgo_cluster = uvn_cluster,
	/* use generic version of this: see uvm_pager.c */
	.pgo_mk_pcluster = uvm_mk_pcluster,
};

/*
 * the ops!
 */
/*
 * uvn_init
 *
 * init pager private data structures.
 */
void
uvn_init(void)
{
#if defined(UPC) && defined(MULTIPROCESSOR) && defined(__LP64__) && \
    CACHELINESIZE == 64
	/* Keep every reader field in the object's last cache line. */
	CTASSERT(__alignof__(struct uvm_vnode) == CACHELINESIZE);
	CTASSERT(sizeof(struct uvm_vnode) % CACHELINESIZE == 0);
	CTASSERT(offsetof(struct uvm_vnode, u_memt_smr) >=
	    sizeof(struct uvm_vnode) - CACHELINESIZE);
	CTASSERT(offsetof(struct uvm_vnode, u_vnode) >=
	    sizeof(struct uvm_vnode) - CACHELINESIZE);
	CTASSERT(offsetof(struct uvm_vnode, u_flags) >=
	    sizeof(struct uvm_vnode) - CACHELINESIZE);
	CTASSERT(offsetof(struct uvm_vnode, u_size) >=
	    sizeof(struct uvm_vnode) - CACHELINESIZE);
#endif
	pool_init(&uvm_vnode_pool, sizeof(struct uvm_vnode),
	    MAX(ALIGN(1), __alignof__(struct uvm_vnode)), IPL_NONE,
	    PR_WAITOK, "uvmvnodes", NULL);
	/* note: uvn_sync_q init'd in uvm_vnp_sync() */
	rw_init_flags(&uvn_sync_lock, "uvnsync", RWL_IS_VNODE);
#ifdef UPC
	uvm_page_smr_init();
	uvm_pc_map_init();
	uvm_pc_worker_init();
	uvm_pc_read_init();
#endif
}

/*
 * uvn_attach
 *
 * attach a vnode structure to a VM object.  if the vnode is already
 * attached, then just bump the reference count by one and return the
 * VM object.   if not already attached, attach and return the new VM obj.
 * the "accessprot" tells the max access the attaching thread wants to
 * our pages.
 *
 * => in fact, nothing should be locked so that we can sleep here.
 */
/*
 * The vnode reference keeps its storage valid across allocation.  Install
 * the initialized descriptor once.  It and its lock survive vnode reuse.
 * A losing caller destroys its unused allocation.  Activation checks the
 * filesystem identity separately.
 */
static struct uvm_vnode *
uvn_alloc(struct vnode *vp)
{
	struct uvm_vnode *uvn, *allocated;

	KASSERT(READ_ONCE(vp->v_usecount) != 0);

	uvn = vnode_uvm(vp);
	if (uvn != NULL)
		return uvn;

	allocated = pool_get(&uvm_vnode_pool, PR_WAITOK | PR_ZERO);
	uvm_obj_init(&allocated->u_obj, &uvm_vnodeops, 0);
	allocated->u_vnode = vp;
#ifdef UPC
	allocated->u_memt_smr.root = NULL;
	allocated->u_memt_smr.enabled = 0;
	TAILQ_INIT(&allocated->u_dirtyq);
	LIST_INIT(&allocated->u_wb_jobs);
#endif

	membar_producer();
	uvn = atomic_cas_ptr(&vp->v_uvm, NULL, allocated);
	membar_consumer();
	if (uvn == NULL)
		uvn = allocated;

	if (uvn != allocated) {
#ifdef UPC
		KASSERT(allocated->u_memt_smr.root == NULL);
#endif
		uvm_obj_destroy(&allocated->u_obj);
		pool_put(&uvm_vnode_pool, allocated);
	}
	return uvn;
}

#ifdef UPC
/* Reclassify the resident object without walking its pages. */
void
uvm_vnp_settext(struct uvm_vnode *uvn, int text)
{
	int npages = uvn->u_obj.uo_npages;

	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));

	if (!!(uvn->u_flags & UVM_VNODE_TEXT) == !!text)
		return;

	if (text) {
		uvn->u_flags |= UVM_VNODE_TEXT;
		uvm_page_reclassify(UVM_PAGE_VNODE, UVM_PAGE_VTEXT, npages);
	} else {
		uvn->u_flags &= ~UVM_VNODE_TEXT;
		uvm_page_reclassify(UVM_PAGE_VTEXT, UVM_PAGE_VNODE, npages);
	}
}

/* Reuse and invalidation expire the object's boot-fixed history tag. */
void
uvm_vnp_reclaim_invalidate(struct uvm_vnode *uvn)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	uvm_reclaim_invalidate(&uvn->u_obj);
}

#endif
/* Activate with the vnode and object locked. */
static void
uvn_activate(struct uvm_vnode *uvn, voff_t size)
{
	struct vnode *vp = uvn->u_vnode;

	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	KASSERT((uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_BLOCKED)) == 0);
	/* now set up the uvn. */
	KASSERT(uvn->u_obj.uo_refs == 0);
#ifdef UPC
	KASSERT(uvn->u_obj.uo_npages == 0);
#endif
	atomic_inc_int(&uvn->u_obj.uo_refs);
	uvn->u_nio = 0;
	uvn->u_wb_deadline = 0;
	uvn->u_wb_serial = 0;
	uvn->u_wb_failures = 0;
	uvn->u_size = size;
#ifdef UPC
	KASSERT(uvn->u_memt_smr.root == NULL);
	WRITE_ONCE(uvn->u_memt_smr.enabled, 0);
	KASSERT(uvn->u_dirty_pages == 0);
	KASSERT(uvn->u_wb_pages == 0);
	uvn->u_fileid = 0;
	timerclear(&uvn->u_wb_lasterror);
	uvn->u_wb_devvp = NULL;
	uvn->u_io_class = 0;
	uvn->u_cleanleft = 0;
	uvn->u_reclaim_next = 0;
	KASSERT(uvn->u_faultwait == 0);
	uvn->u_write_serial = 0;
	WRITE_ONCE(uvn->u_wb_pending, 0);
	WRITE_ONCE(uvn->u_sync_pending, 0);
#endif
	uvn->u_flags = UVM_VNODE_VALID|UVM_VNODE_CANPERSIST;
#ifdef UPC
	uvm_vnp_settext(uvn, vp->v_flag & VTEXT);
	uvm_vnp_reclaim_invalidate(uvn);
#endif

	/*
	 * this reference will stay as long as there is a valid
	 * mapping of the vnode. dropped when the reference count
	 * goes to zero [and we either free or persist].
	 */
	vref(vp);
}

/*
 * An existing valid object needs no new attributes. Activating a new one
 * requires current attributes and an exclusive vnode lock. The caller's
 * reference keeps the vnode allocated across sleeps. Its operations and mount
 * still need to be checked after waking.
 */
struct uvm_object *
uvn_attach(struct vnode *vp, vm_prot_t accessprot)
{
	struct uvm_vnode *uvn;
	struct vattr vattr;
	struct partinfo pi;
	const struct vops *ops;
	struct mount *mp;
	u_quad_t used_vnode_size = 0;
	u_int vid;
	int result, inherited, acquired = 0;

	/* if we're mapping a BLK device, make sure it is a disk. */
	if (vp->v_type == VBLK && bdevsw[major(vp->v_rdev)].d_type != D_DISK)
		return NULL;
	ops = vp->v_op;
	mp = vp->v_mount;
	vid = vp->v_id;
	/* LK_EXCLOTHER means another thread holds the exclusive vnode lock. */
	inherited = VOP_ISLOCKED(vp) == LK_EXCLUSIVE;
	uvn = uvn_alloc(vp);
	if (uvn == NULL || vp->v_id != vid || vp->v_op != ops ||
	    vp->v_mount != mp)
		return NULL;

retry:
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	if (uvn->u_flags & UVM_VNODE_BLOCKED) {
		/*
		 * A caller holding the vnode lock may have nested locks that
		 * this routine cannot release.
		 */
		if (inherited) {
			rw_exit(uvn->u_obj.vmobjlock);
			return NULL;
		}
		/*
		 * The thread draining the object may need the vnode lock before
		 * it can wake this waiter.
		 */
		if (acquired) {
			rw_exit(uvn->u_obj.vmobjlock);
			VOP_UNLOCK(vp);
			acquired = 0;
			rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
		}
		while (uvn->u_flags & UVM_VNODE_BLOCKED) {
			uvn->u_flags |= UVM_VNODE_WANTED;
			rwsleep_nsec(uvn, uvn->u_obj.vmobjlock, PVM, "uvn_attach",
			    INFSLP);
		}
		rw_exit(uvn->u_obj.vmobjlock);
		if (vp->v_id != vid || vp->v_op != ops || vp->v_mount != mp)
			return NULL;
		goto retry;
	}
	if (uvn->u_flags & UVM_VNODE_VALID)
		goto reference;
	rw_exit(uvn->u_obj.vmobjlock);

	if (!inherited && !acquired) {
		result = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY | LK_RECURSEFAIL);
		if (result != 0)
			return NULL;
		acquired = 1;
	}
	if (vp->v_id != vid || vp->v_op != ops || vp->v_mount != mp)
		goto failed;

	/* Allocation and vnode acquisition may both have slept since entry. */
	if (vp->v_type == VBLK) {
		int held;

		held = vfs_kernel_enter();
		/*
		 * We could implement this as a specfs getattr call, but:
		 *
		 *	(1) VOP_GETATTR() would get the file system
		 *	    vnode operation, not the specfs operation.
		 *
		 *	(2) All we want is the size, anyhow.
		 */
		result = (*bdevsw[major(vp->v_rdev)].d_ioctl)(vp->v_rdev,
		    DIOCGPART, (caddr_t)&pi, FREAD, curproc);
		if (result == 0) {
			/* XXX should remember blocksize */
			used_vnode_size = (u_quad_t)pi.disklab->d_secsize *
			    (u_quad_t)DL_GETPSIZE(pi.part);
		}
		if (held)
			KERNEL_UNLOCK();
	} else {
		result = VOP_GETATTR(vp, &vattr, curproc->p_ucred, curproc);
		if (result == 0)
			used_vnode_size = vattr.va_size;
	}

	if (result != 0)
		goto failed;
	if (vp->v_id != vid || vp->v_op != ops || vp->v_mount != mp)
		goto failed;
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	if (uvn->u_flags & UVM_VNODE_BLOCKED) {
		rw_exit(uvn->u_obj.vmobjlock);
		goto retry;
	}
	/*
	 * Another attach may have initialized the object while this thread
	 * waited. Its saved attributes then take precedence.
	 */
	if (uvn->u_flags & UVM_VNODE_VALID)
		goto reference;
	uvn_activate(uvn, used_vnode_size);
#ifdef UPC
	if (vp->v_type != VBLK)
		uvn->u_fileid = vattr.va_fileid;
#endif
	goto attached;

reference:
	/* regain vref if we were persisting */
	if (atomic_inc_int_nv(&uvn->u_obj.uo_refs) == 1)
		vref(vp);
attached:
#ifdef UPC
	if (uvm_pc_enabled(vp)) {
		if (uvm_pc_read_mpsafe())
			uvm_page_smr_enable(&uvn->u_obj);
		/* Make activation visible to resident readers. */
		membar_producer();
		WRITE_ONCE(uvn->u_flags, uvn->u_flags | UVM_VNODE_PC);
	}
#endif

	/* if write access, we need to add it to the wlist */
	if ((accessprot & PROT_WRITE) &&
	    !(uvn->u_flags & UVM_VNODE_WRITEABLE))
		uvn_writeable_add(uvn);

	if (uvn->u_flags & UVM_VNODE_WANTED)
		wakeup(uvn);
	rw_exit(uvn->u_obj.vmobjlock);
	if (acquired)
		VOP_UNLOCK(vp);
	return &uvn->u_obj;
failed:
	if (acquired)
		VOP_UNLOCK(vp);
	return NULL;
}

/*
 * uvn_reference
 *
 * duplicate a reference to a VM object.  Note that the reference
 * count must already be at least one (the passed in reference) so
 * there is no chance of the uvn being killed out here.
 *
 * => caller must be using the same accessprot as was used at attach time
 */

void
uvn_reference(struct uvm_object *uobj)
{
#ifdef DEBUG
	struct uvm_vnode *uvn = (struct uvm_vnode *) uobj;
#endif

	rw_enter(uobj->vmobjlock, RW_WRITE);
#ifdef DEBUG
	if ((uvn->u_flags & UVM_VNODE_VALID) == 0) {
		printf("uvn_reference: ref=%d, flags=0x%x\n",
		    uobj->uo_refs, uvn->u_flags);
		panic("uvn_reference: invalid state");
	}
#endif
	KASSERT(uobj->uo_refs > 0);
	atomic_inc_int(&uobj->uo_refs);
	rw_exit(uobj->vmobjlock);
}

/*
 * uvn_detach drops the caller's object reference.  The object is unlocked on
 * entry.  Outstanding asynchronous I/O can defer final cleanup.
 */
void
uvn_detach(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn;
	struct vnode *vp;
	int oldflags;
#ifdef UPC
	struct uvm_pc_image *private_image = NULL;
#endif

#ifdef MULTIPROCESSOR
	/*
	 * vmobjlock serializes decrements and transitions to and from zero.
	 * Only a holder can add a reference without the lock.  If uo_refs
	 * is one, we hold the sole reference and the count cannot grow.
	 * The fast path needs no vnode flag change or kernel-locked callback.
	 * The object and its lock stay allocated through the wakeups in
	 * rw_exit(), even if the vnode is recycled.
	 *
	 * Other last-reference cases keep their reference while switching
	 * locks.  The kernel lock must be acquired before vmobjlock.  Another
	 * thread can attach between releasing and reacquiring vmobjlock, so the
	 * slow path checks the count again.  Callers already holding the kernel
	 * lock go directly to that path.
	 */
	if (!_kernel_lock_held()) {
		rw_enter(uobj->vmobjlock, RW_WRITE);
		KASSERT(READ_ONCE(uobj->uo_refs) > 0);
		if (READ_ONCE(uobj->uo_refs) > 1) {
			atomic_dec_int(&uobj->uo_refs);
			rw_exit(uobj->vmobjlock);
			return;
		}
		uvn = (struct uvm_vnode *)uobj;
		vp = uvn->u_vnode;
		if ((uvn->u_flags & (UVM_VNODE_VALID |
		    UVM_VNODE_CANPERSIST | UVM_VNODE_BLOCKED)) ==
		    (UVM_VNODE_VALID | UVM_VNODE_CANPERSIST)) {
			/*
			 * VTEXT may remain set after the last mapping.  Uncache
			 * or release of the last exec reference clears it under
			 * the kernel lock.  This protects exec preparations
			 * that have yet to attach the object.
			 */
			atomic_dec_int(&uobj->uo_refs);
#ifdef UPC
			private_image = uvm_pc_reserve_reclaim(uvn);
#endif
			/*
			 * Once the last reference is dropped, unlocking ends
			 * access to the object and its vnode association.
			 */
			rw_exit(uobj->vmobjlock);
			goto release_vnode;
		}
		rw_exit(uobj->vmobjlock);
	}
#endif
	KERNEL_LOCK();
	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(READ_ONCE(uobj->uo_refs) > 0);
	if (atomic_dec_int_nv(&uobj->uo_refs) != 0) {
		rw_exit(uobj->vmobjlock);
		KERNEL_UNLOCK();
		return;
	}

	/* get other pointers ... */
	uvn = (struct uvm_vnode *) uobj;
	vp = uvn->u_vnode;

	/* No mapping remains.  An unattached exec preparation may remain. */
#ifdef UPC
	if (vp->v_exec_refs == 0) {
		vp->v_flag &= ~VTEXT;
		uvm_vnp_settext(uvn, 0);
	}
#else
	if (vp->v_exec_refs == 0)
		vp->v_flag &= ~VTEXT;
#endif

	/*
	 * we just dropped the last reference to the uvn.   see if we can
	 * let it "stick around".
	 */
	if (uvn->u_flags & UVM_VNODE_CANPERSIST) {
		/*
		 * Dropping the last mapping or temporary reference leaves
		 * persistent pages on their current queues.  The page daemon
		 * ages them.  This avoids walking every page and changing its
		 * pmap state under the kernel lock on each last detach.  Final
		 * flush and explicit invalidation still handle their pages.
		 */
#ifdef UPC
		private_image = uvm_pc_reserve_reclaim(uvn);
#endif
		/*
		 * The zero reference count ends access to the object after
		 * unlocking.
		 */
		rw_exit(uobj->vmobjlock);
		KERNEL_UNLOCK();
		goto release_vnode;
	}

	/* its a goner! */
	uvn->u_flags |= UVM_VNODE_DYING;
#ifdef UPC
#endif

	/*
	 * even though we may unlock in flush, no one can gain a reference
	 * to us until we clear the "dying" flag [because it blocks
	 * attaches].  we will not do that until after we've disposed of all
	 * the pages with uvn_flush().  note that before the flush the only
	 * pages that could be marked PG_BUSY are ones that are in async
	 * pageout by the daemon.  (there can't be any pending "get"'s
	 * because there are no references to the object).
	 */
	(void) uvn_flush(uobj, 0, 0, PGO_CLEANIT|PGO_FREE|PGO_ALLPAGES);

	/*
	 * given the structure of this pager, the above flush request will
	 * create the following state: all the pages that were in the object
	 * have either been free'd or they are marked PG_BUSY and in the 
	 * middle of an async io. If we still have pages we set the "relkill"
	 * state, so that in the case the vnode gets terminated we know 
	 * to leave it alone. Otherwise we'll kill the vnode when it's empty.
	 */
	uvn->u_flags |= UVM_VNODE_RELKILL;
	/* wait on any outstanding io */
	while (uobj->uo_npages && uvn->u_flags & UVM_VNODE_RELKILL) {
		uvn->u_flags |= UVM_VNODE_IOSYNC;
		rwsleep_nsec(&uvn->u_nio, uobj->vmobjlock, PVM, "uvn_term",
		    INFSLP);
	}

	if ((uvn->u_flags & UVM_VNODE_RELKILL) == 0) {
		/*
		 * Termination took over object cleanup. This detach still has
		 * its vnode reference to release.
		 */
		rw_exit(uobj->vmobjlock);
		KERNEL_UNLOCK();
		goto release_vnode;
	}

	/*
	 * The empty object is no longer valid. A sync scan that still holds the
	 * vnode checks the object again before adding a reference.
	 */
	if (uvn->u_flags & UVM_VNODE_WRITEABLE)
		uvn_writeable_remove(uvn);
	KASSERT(RBT_EMPTY(uvm_objtree, &uobj->memt));
#ifdef UPC
	KASSERT(uvn->u_dirty_pages == 0);
	KASSERT(uvn->u_wb_pages == 0);
	uvn->u_wb_devvp = NULL;
	uvn->u_io_class = 0;
	KASSERT(!(uvn->u_write_prepared & UVM_PC_PRIVATE_BORROWED));
	uvn->u_write_prepared = 0;
	private_image = uvn->u_private_image;
	uvn->u_private_image = NULL;
#endif

	oldflags = uvn->u_flags;
	uvn->u_flags = 0;

	/* wake up any sleepers */
	if (oldflags & UVM_VNODE_WANTED)
		wakeup(uvn);
	/*
	 * The object now has no pages, list entries or private buffer. An
	 * outstanding exec reference keeps VTEXT set. Whether this thread
	 * finished cleanup or RELKILL was cleared by termination, release_vnode
	 * drops its vnode reference. Only that reference and the detached
	 * buffer may be used after vmobjlock is released.
	 */
	rw_exit(uobj->vmobjlock);
	KERNEL_UNLOCK();
release_vnode:
#ifdef UPC
	/* The free task releases the detached buffer. */
	uvm_pc_reserve_free(private_image);
#endif
	/*
	 * The inactive path checks the vnode and inserts it on the free list
	 * under its own locks.
	 */
	(void)vrele(vp);
}

/*
 * uvm_vnp_terminate: external hook to clear out a vnode's VM
 *
 * called in two cases:
 *  [1] when a persisting vnode vm object (i.e. one with a zero reference
 *      count) needs to be freed so that a vnode can be reused.  this
 *      happens under "getnewvnode" in vfs_subr.c.   if the vnode from
 *      the free list is still attached (i.e. not VBAD) then vgone is
 *	called.   as part of the vgone trace this should get called to
 *	free the vm object.   this is the common case.
 *  [2] when a filesystem is being unmounted by force (MNT_FORCE,
 *	"umount -f") the vgone() function is called on active vnodes
 *	on the mounted file systems to kill their data (the vnodes become
 *	"dead" ones [see src/sys/miscfs/deadfs/...]).  that results in a
 *	call here (even if the uvn is still in use -- i.e. has a non-zero
 *	reference count).  this case happens at "umount -f" and during a
 *	"reboot/halt" operation.
 *
 * => the caller must XLOCK and VOP_LOCK the vnode before calling us
 *	[protects us from getting a vnode that is already in the DYING
 *	 state...]
 * => in case [2] the uvn is still alive after this call, but all I/O
 *	ops will fail (due to the backing vnode now being "dead").  this
 *	will prob. kill any process using the uvn due to pgo_get failing.
 */
void
uvm_vnp_terminate(struct vnode *vp)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj;
	int oldflags;
#ifdef UPC
	struct uvm_pc_image *private_image;
#endif

	if (uvn == NULL)
		return;
	uobj = &uvn->u_obj;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	if ((uvn->u_flags & UVM_VNODE_VALID) == 0) {
		rw_exit(uobj->vmobjlock);
		return;
	}

	/*
	 * must be a valid uvn that is not already dying (because XLOCK
	 * protects us from that).
	 */
#ifdef DEBUG
	/*
	 * debug check: are we yanking the vnode out from under our uvn?
	 */
	if (uvn->u_obj.uo_refs) {
		printf("uvm_vnp_terminate(%p): terminating active vnode "
		    "(refs=%d)\n", uvn, uvn->u_obj.uo_refs);
	}
#endif

	/*
	 * it is possible that the uvn was detached and is in the relkill
	 * state [i.e. waiting for async i/o to finish].
	 * we take over the vnode now and cancel the relkill.
	 * we want to know when the i/o is done so we can recycle right
	 * away.   note that a uvn can only be in the RELKILL state if it
	 * has a zero reference count.
	 */
	if (uvn->u_flags & UVM_VNODE_RELKILL)
		uvn->u_flags &= ~UVM_VNODE_RELKILL;	/* cancel RELKILL */

	/*
	 * block the uvn by setting the dying flag, and then flush the
	 * pages.
	 *
	 * also, note that we tell I/O that we are already VOP_LOCK'd so
	 * that uvn_io doesn't attempt to VOP_LOCK again.
	 *
	 * XXXCDC: setting VNISLOCKED on an active uvn which is being terminated
	 *	due to a forceful unmount might not be a good idea.  maybe we
	 *	need a way to pass in this info to uvn_flush through a
	 *	pager-defined PGO_ constant [currently there are none].
	 */
	uvn->u_flags |= UVM_VNODE_DYING|UVM_VNODE_VNISLOCKED;
#ifdef UPC
	/*
	 * A retained fault must recheck the closing vnode even before write
	 * end.
	 */
	uvn->u_write_serial++;
	if (uvn->u_faultwait != 0)
		wakeup(&uvn->u_faultwait);
#endif

	(void) uvn_flush(&uvn->u_obj, 0, 0, PGO_CLEANIT|PGO_FREE|PGO_ALLPAGES);

	/*
	 * as we just did a flush we expect all the pages to be gone or in
	 * the process of going.  sleep to wait for the rest to go [via iosync].
	 */
	while (uvn->u_obj.uo_npages) {
#ifdef DEBUG
		struct vm_page *pp;
		RBT_FOREACH(pp, uvm_objtree, &uvn->u_obj.memt) {
			if ((pp->pg_flags & PG_BUSY) == 0)
				panic("uvm_vnp_terminate: detected unbusy pg");
		}
		if (uvn->u_nio == 0)
			panic("uvm_vnp_terminate: no I/O to wait for?");
		printf("uvm_vnp_terminate: waiting for I/O to fin.\n");
		/*
		 * XXXCDC: this is unlikely to happen without async i/o so we
		 * put a printf in just to keep an eye on it.
		 */
#endif
		uvn->u_flags |= UVM_VNODE_IOSYNC;
		rwsleep_nsec(&uvn->u_nio, uobj->vmobjlock, PVM, "uvn_term",
		    INFSLP);
	}

	/*
	 * done.   now we free the uvn if its reference count is zero
	 * (true if we are zapping a persisting uvn).   however, if we are
	 * terminating a uvn with active mappings we let it live ... future
	 * calls down to the vnode layer will fail.
	 */
#ifdef UPC
	KASSERT(uvn->u_dirty_pages == 0);
	KASSERT(uvn->u_wb_pages == 0);
	uvn->u_wb_devvp = NULL;
	uvn->u_io_class = 0;
	KASSERT(!(uvn->u_write_prepared & UVM_PC_PRIVATE_BORROWED));
	uvn->u_write_prepared = 0;
	private_image = uvn->u_private_image;
	uvn->u_private_image = NULL;
#endif

	oldflags = uvn->u_flags;
	if (uvn->u_obj.uo_refs) {
		/*
		 * uvn must live on it is dead-vnode state until all references
		 * are gone.   restore flags.    clear CANPERSIST state.
		 */
		uvn->u_flags &= ~(UVM_VNODE_DYING|UVM_VNODE_VNISLOCKED|
		      UVM_VNODE_WANTED|UVM_VNODE_CANPERSIST);
	} else {
		/*
		 * free the uvn now.   note that the vref reference is already
		 * gone [it is dropped when we enter the persist state].
		 */
		if (uvn->u_flags & UVM_VNODE_WRITEABLE)
			uvn_writeable_remove(uvn);
		uvn->u_flags = 0;	/* uvn is history, clear all bits */
	}

	if (oldflags & UVM_VNODE_WANTED)
		wakeup(uvn);

	rw_exit(uobj->vmobjlock);
#ifdef UPC
	uvm_pc_reserve_free(private_image);
#endif
}

/*
 * NOTE: currently we have to use VOP_READ/VOP_WRITE because they go
 * through the buffer cache and allow I/O in any size.  These VOPs use
 * synchronous i/o.  [vs. VOP_STRATEGY which can be async, but doesn't
 * go through the buffer cache or allow I/O sizes larger than a
 * block].  we will eventually want to change this.
 *
 * issues to consider:
 *   uvm provides the uvm_aiodesc structure for async i/o management.
 * there are two tailq's in the uvm. structure... one for pending async
 * i/o and one for "done" async i/o.   to do an async i/o one puts
 * an aiodesc on the "pending" list (protected by splbio()), starts the
 * i/o and returns VM_PAGER_PEND.    when the i/o is done, we expect
 * some sort of "i/o done" function to be called (at splbio(), interrupt
 * time).   this function should remove the aiodesc from the pending list
 * and place it on the "done" list and wakeup the daemon.   the daemon
 * will run at normal spl() and will remove all items from the "done"
 * list and call the "aiodone" hook for each done request (see uvm_pager.c).
 * [in the old vm code, this was done by calling the "put" routine with
 * null arguments which made the code harder to read and understand because
 * you had one function ("put") doing two things.]
 *
 * so the current pager needs:
 *   int uvn_aiodone(struct uvm_aiodesc *)
 *
 * => return 0 (aio finished, free it). otherwise requeue for later collection.
 * => called with pageq's locked by the daemon.
 *
 * general outline:
 * - drop "u_nio" (this req is done!)
 * - if (object->iosync && u_naio == 0) { wakeup &uvn->u_naio }
 * - get "page" structures (atop?).
 * - handle "wanted" pages
 * dont forget to look at "object" wanted flag in all cases.
 */

/*
 * uvn_flush cleans or frees resident pages.  PGO_CLEANIT can wait for I/O, so
 * the caller may need to release higher-level locks such as a map lock first.
 * Without PGO_CLEANIT or PGO_FREE the call does not block.  PGO_ALLPAGES
 * selects the entire object.  The caller must enter without page queue locks
 * because this routine can acquire them.  An I/O error returns FALSE.
 *
 * Synchronous cleaning waits for a busy page and looks it up again by offset.
 * Another pageout may have failed and left it dirty even after the I/O count
 * fell to zero.  The page may also have been freed while the caller slept.
 */
boolean_t
uvn_flush(struct uvm_object *uobj, voff_t start, voff_t stop, int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *) uobj;
	struct vm_page *pp, *nextpp = NULL, key;
	struct vm_page *pps[MAXBSIZE >> PAGE_SHIFT], **ppsp;
	int npages, result, lookup = 1;
	boolean_t retval, needs_clean;
	voff_t curoff, resumeoff;

	KASSERT(rw_write_held(uobj->vmobjlock));
#ifdef UPC
	/* A partial invalidation conservatively expires all old history. */
	if (flags & PGO_FREE)
		uvm_vnp_reclaim_invalidate(uvn);
#endif

	/*
	 * Callers that need an empty range prevent new pages from entering.
	 * UPC holds the vnode lock and teardown sets DYING.  These callers
	 * check completion.  A legacy truncate can
	 * leave busy pages marked RELEASED until the I/O finishes.
	 *
	 * msync(MS_INVALIDATE) retains stock concurrent-fault behavior.
	 * POSIX requires subsequent references to obtain data consistent
	 * with storage sometime between msync entry and the first
	 * subsequent memory reference.  The resident-page tree need not be
	 * empty: a page inserted during I/O may remain.  Do not restart this
	 * walk to chase pages dirtied behind its cursor.
	 */

#ifdef UPC
	if ((uvn->u_flags & UVM_VNODE_PC) &&
	    (flags & (PGO_CLEANIT|PGO_FREE)))
		return uvm_pc_flush_object(uobj, start, stop, flags);
#endif

	/* A refused background pass must not promote itself to sync I/O. */
	if ((flags & PGO_CLEANIT) &&
	    (flags & (PGO_SYNCIO | PGO_FREE)) == 0 &&
	    !uvm_vnp_writeback_ready(uobj))
		return FALSE;

	/* get init vals and determine how we are going to traverse object */
	retval = TRUE;		/* return value */
	if (flags & PGO_ALLPAGES) {
		start = 0;
		stop = round_page(uvn->u_size);
	} else {
		start = trunc_page(start);
		stop = MIN(round_page(stop), round_page(uvn->u_size));
	}

	/*
	 * PG_CLEANCHK: this bit is used by the pgo_mk_pcluster function as
	 * a _hint_ as to how up to date the PG_CLEAN bit is.   if the hint
	 * is wrong it will only prevent us from clustering... it won't break
	 * anything.   we clear all PG_CLEANCHK bits here, and pgo_mk_pcluster
	 * will set them as it syncs PG_CLEAN.   This is only an issue if we
	 * are looking at non-inactive pages (because inactive page's PG_CLEAN
	 * bit is always up to date since there are no mappings).
	 * [borrowed PG_CLEANCHK idea from FreeBSD VM]
	 */
	if ((flags & PGO_CLEANIT) != 0) {
		KASSERT(uobj->pgops->pgo_mk_pcluster != 0);
		key.offset = start;
		for (pp = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
		    pp != NULL && pp->offset < stop;
		    pp = RBT_NEXT(uvm_objtree, pp))
			atomic_clearbits_int(&pp->pg_flags, PG_CLEANCHK);
	}

	ppsp = NULL;		/* XXX: shut up gcc */
	for (curoff = start; curoff < stop; curoff += PAGE_SIZE) {
		resumeoff = curoff;
		/*
		 * A cached successor is valid only while the object stays locked.
		 * Page waits and pager output require offset-based reselection.
		 */
		if (lookup) {
			key.offset = curoff;
			pp = RBT_NFIND(uvm_objtree, &uobj->memt, &key);
			lookup = 0;
		} else
			pp = nextpp;
		nextpp = NULL;
		if (pp == NULL || pp->offset >= stop)
			break;
		curoff = pp->offset;
		/* Save the successor before this page can be freed. */
		nextpp = RBT_NEXT(uvm_objtree, pp);
		/*
		 * Invalidation must not wait behind its own vnode-held writer.
		 */
		if ((pp->pg_flags & PG_BUSY) &&
		    (flags & (PGO_CLEANIT|PGO_FREE)) == PGO_FREE) {
			atomic_setbits_int(&pp->pg_flags, PG_RELEASED);
			continue;
		}
		if ((pp->pg_flags & PG_BUSY) != 0 &&
		    ((flags & PGO_FREE) != 0 ||
		    (flags & (PGO_CLEANIT|PGO_SYNCIO)) ==
		    (PGO_CLEANIT|PGO_SYNCIO))) {
			nextpp = NULL;
			lookup = 1;
			uvm_pagewait(pp, uobj->vmobjlock, "uvn_flsh");
			pp = NULL;
			rw_enter(uobj->vmobjlock, RW_WRITE);
			curoff = resumeoff - PAGE_SIZE;
			continue;
		}
		/*
		 * handle case where we do not need to clean page (either
		 * because we are not clean or because page is not dirty or
		 * is busy):
		 *
		 * NOTE: we are allowed to deactivate a non-wired active
		 * PG_BUSY page, but once a PG_BUSY page is on the inactive
		 * queue it must stay put until it is !PG_BUSY (so as not to
		 * confuse pagedaemon).
		 */
		if ((flags & PGO_CLEANIT) == 0 || (pp->pg_flags & PG_BUSY) != 0) {
			needs_clean = FALSE;
		} else {
			/*
			 * freeing: nuke all mappings so we can sync
			 * PG_CLEAN bit with no race
			 */
			if (pp->pg_flags & PG_CLEAN) {
				if ((flags & PGO_FREE) && (uvm_pageq_state(pp) & PQ_ACTIVE))
					pmap_page_protect(pp, PROT_NONE);
				needs_clean = pmap_is_modified(pp);
				if (needs_clean)
					atomic_clearbits_int(&pp->pg_flags, PG_CLEAN);
			}
			atomic_setbits_int(&pp->pg_flags, PG_CLEANCHK);

			needs_clean = ((pp->pg_flags & PG_CLEAN) == 0);
		}

		/* if we don't need a clean, deactivate/free pages then cont. */
		if (!needs_clean) {
			if (flags & PGO_DEACTIVATE) {
				uvm_pagedeactivate(pp);
			} else if (flags & PGO_FREE) {
				pmap_page_protect(pp, PROT_NONE);
				uvm_pagefree(pp);
			}
			continue;
		}

		/*
		 * PGO_CLEANIT selects this idle dirty page for output.  The
		 * pager may cluster it with neighbouring pages.  The center is
		 * marked busy immediately before the pager call.
		 */
		uvm_page_busy_enter(pp);
		UVM_PAGE_OWN(pp, "uvn_flush");
		pmap_page_protect(pp, PROT_READ);
		ppsp = pps;
		npages = sizeof(pps) / sizeof(struct vm_page *);

		uvm_pageq_lock(uvm_pageq_nodeof(pp));
		/* Output may release the center and its cached successor. */
		nextpp = NULL;
		lookup = 1;
		result = uvm_pager_put(uobj, pp, &ppsp, &npages,
			   flags | PGO_DOACTCLUST, start, stop);
		pp = NULL;

		/*
		 * Vnode output returns with every submitted slot cleared.
		 * The center may have been released.  Only its saved offset
		 * survives.  Reselect under the object lock on every retry.
		 */

		/*
		 * A non-waiting pager mapping may have run out of space.
		 * Retry once with a waiting allocation.  uvn_put() can also
		 * return AGAIN when the vnode is being recycled.  Waiting for
		 * that vnode here would block its page cleanup.
		 */
		if (result == VM_PAGER_AGAIN && (flags & PGO_SYNCIO) == 0 &&
		    uvm_vnp_writeback_ready(uobj)) {
			flags |= PGO_SYNCIO;
			/*
			 * Buffer output may have released the former center
			 * page.
			 */
			curoff = resumeoff - PAGE_SIZE;
			continue;
		}
		KASSERT(result != VM_PAGER_PEND);
		KASSERT(ppsp[0] == NULL);
		if (result != VM_PAGER_OK)
			retval = FALSE;

	}		/* end of "pp" for loop */

	return retval;
}

/*
 * uvn_cluster
 *
 * we are about to do I/O in an object at offset.   this function is called
 * to establish a range of offsets around "offset" in which we can cluster
 * I/O.
 */

void
uvn_cluster(struct uvm_object *uobj, voff_t offset, voff_t *loffset,
    voff_t *hoffset)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *) uobj;
#ifdef UPC
	struct vm_page *pg;
#endif

	*loffset = offset;

	KASSERT(rw_write_held(uobj->vmobjlock));

	if (*loffset >= uvn->u_size) {
#ifdef UPC
		pg = uvm_pagelookup(uobj, offset);
		if ((uvn->u_flags & UVM_VNODE_PC) && pg != NULL &&
		    uvm_pc_pageout_bytes(pg, uvn->u_size) != 0) {
			*hoffset = offset + PAGE_SIZE;
			return;
		}
#endif
		panic("uvn_cluster: offset out of range");
	}

	/*
	 * XXX: old pager claims we could use VOP_BMAP to get maxcontig value.
	 */
	*hoffset = *loffset + MAXBSIZE;
	if (*hoffset > round_page(uvn->u_size))	/* past end? */
		*hoffset = round_page(uvn->u_size);
}

/*
 * uvn_put writes pages to the backing vnode.  The map may remain locked,
 * although an unlocked map is preferable.  PGO_SYNCIO requests synchronous I/O.
 * VOP_READ and VOP_WRITE currently complete synchronously.  Buffer output
 * finishes each submitted slot and clears its pointer.
 */
/*
 * Vnode writes return synchronously even without WAITOK.  Only complete pages
 * known to have reached the provider count as successful.  A failed buffer may
 * have consumed bytes without writing a whole page.  Each slot is cleared once
 * under the object lock so no caller can reuse a released page pointer.
 * PGO_FREE explicitly requests disposal.  Otherwise failed and unsubmitted
 * pages remain dirty for retry.  A cluster error cannot mark an individual page
 * clean.
 */
static void
uvn_put_finish(struct uvm_object *uobj, struct vm_page **pps, int npages,
    int completed, int result, int flags)
{
	struct vm_page *pg;
	int i, discard;

	KASSERT(rw_write_held(uobj->vmobjlock));
	KASSERT(completed >= 0 && completed <= npages);
	KASSERT(result != VM_PAGER_PEND);
	for (i = 0; i < npages; i++) {
		pg = pps[i];
		KASSERT(pg != NULL && pg != PGO_DONTCARE);
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		KASSERT((pg->pg_flags & PG_FAKE) == 0);
		/*
		 * The slot is cleared before any wakeup, free or queue change
		 * makes its pointer unsafe.
		 */
		pps[i] = NULL;
		if (i < completed) {
			pmap_clear_modify(pg);
			atomic_setbits_int(&pg->pg_flags, PG_CLEAN|PG_CLEANCHK);
		} else
			atomic_clearbits_int(&pg->pg_flags, PG_CLEAN);

		/*
		 * PG_RELEASED requests disposal when invalidation does not
		 * write the page.
		 */
		discard = (pg->pg_flags & PG_RELEASED) != 0;
		if ((flags & PGO_FREE) && (i < completed ||
		    ((flags & PGO_KEEPDIRTY) == 0 &&
		    (result != VM_PAGER_AGAIN || (flags & PGO_SYNCIO)))))
			discard = 1;
		if (discard) {
			if (i >= completed && (pg->pg_flags & PG_RELEASED) == 0) {
				static struct timeval lasttime;
				static const struct timeval interval = { 5, 0 };

				if (ratecheck(&lasttime, &interval))
					printf("uvn_put: discarding failed image "
					    "obj=%p offset=0x%llx\n", uobj,
					    (long long)pg->offset);
			}
			atomic_setbits_int(&pg->pg_flags, PG_RELEASED);
		} else if (flags & PGO_DEACTIVATE)
			uvm_pagedeactivate(pg);
		else if (i < completed && (flags & PGO_PDFREECLUST))
			pmap_clear_reference(pg);
		/*
		 * The helper removes pmap entries and takes the page queue lock
		 * as needed.
		 */
		uvm_page_unbusy(&pg, 1);
	}
}

int
uvn_put(struct uvm_object *uobj, struct vm_page **pps, int npages, int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	int dying, retval, completed = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));

#ifdef UPC
	if (uvn->u_flags & UVM_VNODE_PC)
		return uvm_pc_put(uobj, pps, npages, flags);
#endif

	/*
	 * Unless the caller is recycling the vnode, a reference keeps it
	 * allocated during output.  This also covers cached vnodes after the
	 * file closes.  The pager copies its own data so the FFS write callback
	 * need not uncache it recursively.  If another thread is recycling the
	 * vnode, the reference cannot be obtained.  That thread cleans the
	 * pages.  VM_PAGER_AGAIN leaves them for that cleanup.
	 */
	dying = (uvn->u_flags & UVM_VNODE_DYING);
	if (!dying) {
		if (vget(uvn->u_vnode, LK_NOWAIT)) {
			uvn_put_finish(uobj, pps, npages, 0, VM_PAGER_AGAIN, flags);
			return VM_PAGER_AGAIN;
		}
	}

	retval = uvn_io(uvn, pps, npages, flags, UIO_WRITE, &completed);
	uvn_put_finish(uobj, pps, npages, completed, retval, flags);

	if (!dying)
		vrele(uvn->u_vnode);

	return retval;
}

/*
 * Resource, space and quota errors can be retried without losing data.
 * Record hard errors in the vnode history and keep failed images dirty.
 * Explicit FREE and invalidation retain their existing disposal rules.
 * Do not discard an entire cluster after one provider operation fails.
 */
static int
uvn_write_retry(int error, int transferred)
{
	switch (error) {
	case ESTALE:
		/* NFS can return an old error before consuming this image. */
		return !transferred;
	case EAGAIN:
	case EBUSY:
	case EINTR:
	case ERESTART:
	case ENOMEM:
	case ENOSPC:
	case EDQUOT:
		return 1;
	default:
		return 0;
	}
}

/*
 * On a failed bulk read this call releases only the pages it acquired.
 * Supplied pages and PGO_DONTCARE entries were never added to its list.  Valid
 * pages remain cached.  PG_FAKE and released pages cannot become available for
 * faults.
 */
static void
uvn_get_abort(struct uvm_object *uobj, struct vm_page **pps,
    struct vm_page **acquired, int npages)
{
	struct vm_page *pg;
	int i;

	KASSERT(rw_write_held(uobj->vmobjlock));
	for (i = 0; i < npages; i++) {
		pg = acquired[i];
		if (pg == NULL)
			continue;
		KASSERT(pg->uobject == uobj && (pg->pg_flags & PG_BUSY));
		KASSERT(pps[i] == NULL || pps[i] == pg);
		pps[i] = NULL;
		if (pg->pg_flags & PG_FAKE)
			atomic_setbits_int(&pg->pg_flags, PG_RELEASED);
		if ((pg->pg_flags & PG_RELEASED) == 0) {
			/*
			 * A filled page has not yet received the fault's
			 * activation.
			 */
			uvm_pageactivate(pg);
		}
		uvm_page_unbusy(&pg, 1);
		acquired[i] = NULL;
	}
}

/*
 * uvn_get reads pages synchronously.  An unlocked map is preferable but not
 * required.  PGO_ALLPAGES requests every page.  With PGO_LOCKED the caller
 * holds the fault data structures locked.  offset names pps[0], which may
 * differ from pps[centeridx].  The caller must check for released pages.  A
 * failed slow read releases only newly acquired pages and leaves supplied pages
 * and PGO_DONTCARE slots with the caller.
 */
int
uvn_get(struct uvm_object *uobj, voff_t offset, struct vm_page **pps,
    int *npagesp, int centeridx, vm_prot_t access_type, int advice, int flags)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	voff_t current_offset;
	struct vm_page *ptmp;
	struct vm_page *local[16], **acquired;
	int nslots, slot;
	int lcv, result, gotpages;
	boolean_t done;

	KASSERT(rw_lock_held(uobj->vmobjlock));
	KASSERT(rw_write_held(uobj->vmobjlock) ||
	    ((flags & PGO_LOCKED) != 0 && (access_type & PROT_WRITE) == 0));

	/*
	 * The page count must be valid before indexing the stack array or
	 * allocating a larger one.
	 */
	if (pps == NULL || npagesp == NULL || *npagesp <= 0 ||
	    centeridx < 0 || centeridx >= *npagesp ||
	    offset > (voff_t)LLONG_MAX -
	    ((voff_t)(*npagesp - 1) << PAGE_SHIFT)) {
		if (npagesp != NULL)
			*npagesp = 0;
		if ((flags & PGO_LOCKED) == 0)
			rw_exit(uobj->vmobjlock);
		return VM_PAGER_BAD;
	}

	/* step 1: handled the case where fault data structures are locked. */
	if (flags & PGO_LOCKED) {
		/*
		 * gotpages is the current number of pages we've gotten (which
		 * we pass back up to caller via *npagesp.
		 */
		gotpages = 0;
		/*
		 * Hold the object lock while mapping or wiring resident
		 * pages.
		 */
		if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_BLOCKED)) !=
		    UVM_VNODE_VALID) {
			*npagesp = 0;
			return VM_PAGER_UNLOCK;
		}
#ifdef UPC
		if (UVM_OBJ_IS_VNODE(uobj) && (uvn->u_flags & UVM_VNODE_PC) &&
		    ((uvn->u_flags & UVM_VNODE_RESIZING) ||
		    ((access_type & PROT_WRITE) && vn_is_backing_file(
		    uvn->u_vnode)))) {

			*npagesp = 0;
			return VM_PAGER_UNLOCK;
		}
#endif

		/*
		 * step 1a: get pages that are already resident.   only do this
		 * if the data structures are locked (i.e. the first time
		 * through).
		 */
		done = TRUE;	/* be optimistic */

		for (lcv = 0, current_offset = offset ; lcv < *npagesp ;
		    lcv++, current_offset += PAGE_SIZE) {
			/* do we care about this page?  if not, skip it */
			if (pps[lcv] == PGO_DONTCARE)
				continue;

			/* lookup page */
			ptmp = uvm_pagelookup(uobj, current_offset);
			if (current_offset >= uvn->u_size)
				ptmp = NULL;
#ifdef UPC
			if (uvm_pc_snapshot_page(uvn, current_offset))
				ptmp = NULL;
#endif

			/*
			 * to be useful must get a non-busy page
			 */
#ifdef UPC
			if (ptmp != NULL && (uvn->u_flags & UVM_VNODE_PC) &&
			    lcv == centeridx && (access_type & PROT_WRITE) &&
			    (ptmp->pg_filemap == NULL ||
			    uvn->u_write_prepared == 0))
				ptmp = NULL;
#endif
			if (ptmp == NULL ||
			    (ptmp->pg_flags & (PG_BUSY|PG_FAKE|PG_RELEASED))) {
				if (lcv == centeridx) {
					/* need to do a wait or I/O! */
					done = FALSE;
				}
				if ((flags & PGO_ALLPAGES) != 0) {
					done = FALSE;
					break;
				}
				continue;
			}

			/*
			 * The object remains locked through pmap_enter() and
			 * insertion into the result array.  This resident page
			 * need not be marked busy.
			 */
#ifdef UPC
			if (lcv == centeridx && (uvn->u_flags & UVM_VNODE_PC) &&
			    (access_type & PROT_WRITE)) {


				/*
				 * Only the page that faulted can receive a
				 * writable PTE.  Neighbouring pages are mapped
				 * read-only.  A page with retained backing
				 * needs only a new dirty charge, which can be
				 * made under the object lock before installing
				 * the PTE.  Even a write with an active
				 * rollback range can grant access to existing
				 * backing this way because no metadata changes.
				 * Allocation, resize and device checks require
				 * vnode-first locking.
				 */
				if (uvn->u_io_class == UVM_PC_IO_LOGICAL) {
					if (!uvm_pc_dirty_tryenter_logical(uobj,
					    &ptmp, 1)) {
						done = FALSE;
						continue;
					}
				} else if ((flags & PGO_USER) &&
				    uvn->u_io_class == UVM_PC_IO_PHYSICAL &&
				    ptmp->wire_count == 0) {
					if (!uvm_pc_dirty_tryenter_user(uobj,
					    &ptmp, 1)) {
						done = FALSE;
						continue;
					}
				} else
					uvm_pc_dirty_enter_batch(uobj, &ptmp, 1);

				atomic_setbits_int(&ptmp->pg_flags, PG_WRITEGRANTED);
				atomic_clearbits_int(&ptmp->pg_flags, PG_CLEAN);
			}
#endif
			pps[lcv] = ptmp;
			gotpages++;

		}

		/*
		 * XXX: given the "advice", should we consider async read-ahead?
		 * XXX: fault current does deactivate of pages behind us.  is
		 * this good (other callers might now).
		 */
		/*
		 * XXX: read-ahead currently handled by buffer cache (bread)
		 * level.
		 * XXX: no async i/o available.
		 * XXX: so we don't do anything now.
		 */

		/*
		 * step 1c: now we've either done everything needed or we to
		 * unlock and do some waiting or I/O.
		 */
		*npagesp = gotpages;		/* let caller know */
		return done ? VM_PAGER_OK : VM_PAGER_UNLOCK;
	}

#ifdef UPC
	/* UPC unlocked faults prepare vnode-first and then restart. */
	KASSERT((uvn->u_flags & UVM_VNODE_PC) == 0);
#endif

	/*
	 * A single fault or small cluster records new busy pages on the stack.
	 * Larger clusters allocate the array before taking any page busy.
	 * Failure unwinds only the pages acquired by this call.
	 */
	nslots = (flags & PGO_ALLPAGES) ? *npagesp : 1;
	acquired = local;
	if (nslots > (int)nitems(local)) {
		acquired = mallocarray(nslots, sizeof(*acquired), M_TEMP,
		    M_NOWAIT | M_ZERO);
		if (acquired == NULL) {
			rw_exit(uobj->vmobjlock);
			return VM_PAGER_AGAIN;
		}
	} else
		memset(acquired, 0, nslots * sizeof(*acquired));

	for (lcv = 0, current_offset = offset; lcv < *npagesp;
	    lcv++, current_offset += PAGE_SIZE) {
		if (pps[lcv] != NULL ||
		    (lcv != centeridx && (flags & PGO_ALLPAGES) == 0))
			continue;
		/*
		 * A page can become resident between the locked lookup and
		 * this pass. If it is busy, wait and repeat the lookup since
		 * the page may be gone by the time we get the lock back.
		 *
		 * Put a valid resident page in pps[lcv] as soon as we make
		 * it busy. For a newly allocated page, leave pps[lcv] NULL
		 * until I/O fills the page and we can clear PG_FAKE.
		 */
		slot = (flags & PGO_ALLPAGES) ? lcv : 0;
		for (;;) {
			if (!uvm_vnp_fault_ready(uobj, current_offset)) {
				result = (uvn->u_flags & UVM_VNODE_BLOCKED) ?
				    VM_PAGER_AGAIN : VM_PAGER_BAD;
				goto failed;
			}
			ptmp = uvm_pagelookup(uobj, current_offset);
			if (ptmp == NULL) {
				ptmp = uvm_pagealloc(uobj, current_offset, NULL, 0);
				if (ptmp == NULL) {
					rw_exit(uobj->vmobjlock);
					uvm_wait("uvn_getpage");
					rw_enter(uobj->vmobjlock, RW_WRITE);
					continue;
				}
				acquired[slot] = ptmp;
				break;
			}
			if (ptmp->pg_flags & PG_BUSY) {
				uvm_pagewait(ptmp, uobj->vmobjlock, "uvn_get");
				rw_enter(uobj->vmobjlock, RW_WRITE);
				continue;
			}
			/* Idle vnode pages must already have valid contents. */
			KASSERT((ptmp->pg_flags & (PG_FAKE | PG_RELEASED)) == 0);
			uvm_page_busy_enter(ptmp);
			UVM_PAGE_OWN(ptmp, "uvn_get2");
			acquired[slot] = ptmp;
			pps[lcv] = ptmp;
			break;
		}
		if (pps[lcv] != NULL)
			continue;

		/* A failed read supplies no validity for its one FAKE page. */
		result = uvn_io(uvn, &ptmp, 1, PGO_SYNCIO | PGO_NOWAIT,
		    UIO_READ, NULL);
		if (result == VM_PAGER_OK &&
		    !uvm_vnp_fault_ready(uobj, current_offset))
			result = (uvn->u_flags & UVM_VNODE_BLOCKED) ?
			    VM_PAGER_AGAIN : VM_PAGER_BAD;
		if (result == VM_PAGER_OK && (ptmp->pg_flags & PG_RELEASED))
			result = VM_PAGER_AGAIN;
		if (result != VM_PAGER_OK)
			goto failed;
		atomic_clearbits_int(&ptmp->pg_flags, PG_FAKE);
		pmap_clear_modify(ptmp);
#ifdef UPC
		uvm_reclaim_refault(ptmp);
#endif
		pps[lcv] = ptmp;
	}

	/*
	 * Later I/O could release an earlier page while its BUSY claim stayed.
	 */
	for (slot = 0; slot < nslots; slot++) {
		ptmp = acquired[slot];
		if (ptmp == NULL)
			continue;
		if (!uvm_vnp_fault_ready(uobj, ptmp->offset)) {
			result = (uvn->u_flags & UVM_VNODE_BLOCKED) ?
			    VM_PAGER_AGAIN : VM_PAGER_BAD;
			goto failed;
		}
		if (ptmp->pg_flags & PG_RELEASED) {
			result = VM_PAGER_AGAIN;
			goto failed;
		}
	}
	result = VM_PAGER_OK;
	/*
	 * The pages are still busy. The caller must check for released
	 * pages and unbusy the pages when it is done with them.
	 */
	if (acquired != local)
		free(acquired, M_TEMP, nslots * sizeof(*acquired));
	rw_exit(uobj->vmobjlock);
	return result;

failed:
	uvn_get_abort(uobj, (flags & PGO_ALLPAGES) ? pps : pps + centeridx,
	    acquired, nslots);
	if (acquired != local)
		free(acquired, M_TEMP, nslots * sizeof(*acquired));
	rw_exit(uobj->vmobjlock);
	return result;
}

/*
 * uvn_io: do I/O to a vnode
 *
 * => prefer map unlocked (not required)
 * => flags: PGO_SYNCIO -- use sync. I/O
 * => XXX: currently we use VOP_READ/VOP_WRITE which are only sync.
 *	[thus we never do async i/o!  see iodone comment]
 */

/*
 * The object lock protects the writeback retry deadline for buffered and
 * page-cache output. Failure retains dirty pages and the recorded error. Expiry
 * only allows another background attempt. Explicit sync and final disposal keep
 * their usual handling. Several failures in one interval advance the delay
 * once. A successful write can clear it only if the failure serial still
 * matches the value at the start of the write.
 */
int
uvm_vnp_writeback_ready(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;

	KASSERT(rw_write_held(uobj->vmobjlock));
	return uvn->u_wb_deadline == 0 ||
	    getnsecuptime() >= uvn->u_wb_deadline;
}

void
uvm_vnp_writeback_done(struct uvm_object *uobj, uint64_t serial, int error)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	uint64_t now, delay;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (error == 0) {
		if (serial == uvn->u_wb_serial) {
			uvn->u_wb_deadline = 0;
			uvn->u_wb_failures = 0;
		}
		return;
	}
	/*
	 * Invalidate previously started writeback attempts when a failure is
	 * recorded.
	 */
	if (++uvn->u_wb_serial == 0)
		uvn->u_wb_serial++;
	now = getnsecuptime();
	if (now < uvn->u_wb_deadline)
		return;
	/* Delays double from 100 ms to 6.4 s. No timer is needed. */
	delay = MSEC_TO_NSEC(100) << uvn->u_wb_failures;
	if (uvn->u_wb_failures < 6)
		uvn->u_wb_failures++;
	uvn->u_wb_deadline = UINT64_MAX - now < delay ?
	    UINT64_MAX : now + delay;
}

int
uvn_io(struct uvm_vnode *uvn, vm_page_t *pps, int npages, int flags, int rw,
    int *completed)
{
	struct uvm_object *uobj = &uvn->u_obj;
	struct vnode *vn;
	struct mount *pager_mount = NULL;
	struct vn_lock_guard pager_guard;
#ifdef BIO_PROVIDER_ENABLED
	struct bio_provider *provider;
#endif
	int retained = 0, tryretained, output;
	struct uio uio;
	struct iovec iov;
	vaddr_t kva;
	uint64_t wbserial;
	off_t file_offset;
	int waitf, result, mapinflags;
	size_t got, wanted;
	int vnlocked, netunlocked = 0, triedio = 0;
	int lkflags = (flags & PGO_NOWAIT) ? LK_NOWAIT : 0;
	voff_t uvnsize;
	int past_eof = 0;

	KASSERT(rw_write_held(uobj->vmobjlock));
	if (completed != NULL)
		*completed = 0;

	wbserial = uvn->u_wb_serial;
	if (rw == UIO_WRITE &&
	    (flags & (PGO_SYNCIO | PGO_FREE)) == 0 &&
	    (uvn->u_flags & (UVM_VNODE_DYING | UVM_VNODE_RELKILL)) == 0 &&
	    !uvm_vnp_writeback_ready(uobj))
		return VM_PAGER_AGAIN;

	/* init values */
	waitf = (flags & PGO_SYNCIO) ? M_WAITOK : M_NOWAIT;
	vn = uvn->u_vnode;
	file_offset = pps[0]->offset;

	/* check size */
	if (file_offset >= uvn->u_size) {
		return VM_PAGER_BAD;
	}

	/* first try and map the pages in (without waiting) */
	mapinflags = (rw == UIO_READ) ?
	    UVMPAGER_MAPIN_READ : UVMPAGER_MAPIN_WRITE;

	kva = uvm_pagermapin(pps, npages, mapinflags);
	if (kva == 0 && waitf == M_NOWAIT) {
		return VM_PAGER_AGAIN;
	}

	/*
	 * Incrementing u_nio before dropping the object lock makes termination
	 * wait through mapping allocation and vnode locking.
	 */
	uvn->u_nio++;			/* we have an I/O in progress! */
	/* NOWAIT callers cannot borrow a concurrent terminator's lock. */
	vnlocked = (uvn->u_flags & UVM_VNODE_VNISLOCKED) &&
	    (flags & PGO_NOWAIT) == 0;
	/*
	 * Final detach, reclaim and callers holding existing locks use the
	 * original path.
	 */
	output = rw == UIO_WRITE && (uvn->u_flags &
	    (UVM_VNODE_DYING|UVM_VNODE_RELKILL|UVM_VNODE_VNISLOCKED)) == 0;
	rw_exit(uobj->vmobjlock);
	if (kva == 0)
		kva = uvm_pagermapin(pps, npages,
		    mapinflags | UVMPAGER_MAPIN_WAITOK);

	/*
	 * PG_BUSY retains the pages while the object is unlocked.
	 * The vnode and size still need revalidation below.
	 */
	/* fill out uio/iov */
	iov.iov_base = (caddr_t) kva;
	wanted = (size_t)npages << PAGE_SHIFT;
	iov.iov_len = wanted;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = file_offset;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = rw;
	uio.uio_resid = wanted;
	uio.uio_procp = curproc;
	uio.uio_wb_error = 0;
	uio.uio_wb_done = 0;

	/*
	 * This process may already have the NET_LOCK(), if we
	 * faulted in copyin() or copyout() in the network stack.
	 */
	if (rw_status(&netlock) == RW_WRITE) {
		NET_UNLOCK();
		netunlocked = 1;
	}

	/* do the I/O!  (XXX: curproc?) */
	/*
	 * This process may already have this vnode locked, if we faulted in
	 * copyin() or copyout() on a region backed by this vnode
	 * while doing I/O to the vnode.  If this is the case, don't
	 * panic.. instead, return the error to the user.
	 *
	 * XXX this is a stopgap to prevent a panic.
	 * Ideally, this kind of operation *should* work.
	 */
	result = 0;
	/*
	 * Busy pages, u_nio and the pager mapping keep the data available.
	 * uvn_put also holds a vnode reference for output.  The page daemon has
	 * released the queue lock, map cleaning has detached its list of
	 * objects, and sync has removed this entry from its list.  Nothing here
	 * relies on a previously selected page or list protected only by the
	 * kernel lock.  The retained path excludes existing vnode locks,
	 * teardown and failed nonblocking reservations.
	 */
	tryretained = (rw == UIO_READ || output) && !vnlocked &&
	    !READ_ONCE(cold) && READ_ONCE(panicstr) == NULL;
#ifndef BIO_PROVIDER_ENABLED
	tryretained = 0;
#endif
#ifdef MULTIPROCESSOR
	if (_kernel_lock_held() && rw != UIO_WRITE)
		tryretained = 0;
#endif
	if (tryretained && vn_lock_vop(vn,
	    LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
	    rw == UIO_READ ? VN_LOCK_PAGER_READ : VN_LOCK_PAGER_WRITE,
	    &pager_guard) == 0) {
		/*
		 * A vnode pin alone cannot stabilize remount/reload geometry.
		 */
		pager_mount = vn->v_mount;
		if (pager_mount != NULL &&
		    vfs_mount_read_enter(pager_mount, NULL)) {
#ifdef BIO_PROVIDER_ENABLED
			/*
			 * The checked provider cannot fault on user memory or
			 * call back into VFS.
			 */
			provider = pager_mount->mnt_io_provider;
			retained = provider != NULL &&
			    (provider->bp_caps & BIO_CAP_NOVFS) != 0 &&
			    provider->bp_devvp == pager_mount->mnt_io_devvp &&
			    provider->bp_dev == pager_mount->mnt_io_dev;
#endif
			if (!retained) {
				vn_unlock_vop(&pager_guard);
				vfs_mount_read_leave(pager_mount);
			}
		} else
			vn_unlock_vop(&pager_guard);
	}
	if (!retained) {
		KERNEL_LOCK();
		if (!vnlocked)
			result = vn_lock(vn,
			    LK_EXCLUSIVE | LK_RECURSEFAIL | lkflags);
	}
	if (result == 0) {
		/* The file may have changed while mapping or locking. */
		rw_enter(uobj->vmobjlock, RW_WRITE);
		uvnsize = uvn->u_size;
		rw_exit(uobj->vmobjlock);
		if (file_offset >= uvnsize) {
			past_eof = 1;
		} else {
			/*
			 * Subtract only after the EOF check.  Never add
			 * offsets.
			 */
			if (uvnsize - file_offset < (voff_t)wanted)
				wanted = uvnsize - file_offset;
			iov.iov_len = uio.uio_resid = wanted;
			triedio = 1;
			if (rw == UIO_READ)
				result = retained ? VOP_READ_PAGER(vn, &uio,
				    curproc->p_ucred, &pager_guard) :
				    VOP_READ(vn, &uio, IO_VMIO, curproc->p_ucred);
			else
				/*
				 * Flushing existing pages is not this process's
				 * write.
				 */
				result = retained ? VOP_WRITE_PAGER(vn, &uio,
				    (flags & PGO_PDFREECLUST) ? IO_NOCACHE : 0,
				    curproc->p_ucred, &pager_guard) :
				    VOP_WRITE(vn, &uio,
				    IO_NOLIMIT | IO_WBERROR | IO_WBPROGRESS | IO_VMIO |
				    ((flags & PGO_PDFREECLUST) ? IO_NOCACHE : 0),
				    curproc->p_ucred);
			if (rw == UIO_WRITE && result == 0 && uio.uio_resid != 0)
				result = EIO;
			if (rw == UIO_WRITE && result != 0 &&
			    !uvn_write_retry(result, uio.uio_resid != wanted)) {
				if (uio.uio_wb_error) {
					/*
					 * Reassert the old latch, not an
					 * already reported event.
					 */
					atomic_setbits_int(&vn->v_bioflag, VBIOERROR);
				} else
					vbioerror_set(vn, result);
			}

			if (rw == UIO_WRITE && completed != NULL) {
				/*
				 * On error uio_resid shows how many bytes the
				 * filesystem accepted.  It cannot establish
				 * which pages reached storage.
				 */
				KASSERT(uio.uio_wb_done <= wanted - uio.uio_resid);
				if (result == 0)
					*completed = howmany(wanted, PAGE_SIZE);
				else
					*completed = uio.uio_wb_done >> PAGE_SHIFT;
			}

			/*
			 * Page-in completes before buffered writes are allowed
			 * again.
			 */
			if (result == 0) {
				got = wanted - uio.uio_resid;

				/*
				 * wanted was limited to the file size under the
				 * vnode lock.
				 */
				if (got == 0 || (rw == UIO_READ &&
				    got != wanted)) {
					result = EIO;
				} else if (rw == UIO_READ &&
				    got < ((size_t)npages << PAGE_SHIFT)) {
					memset((void *) (kva + got), 0,
					       ((size_t)npages << PAGE_SHIFT) - got);
				}
			}
		}

		if (!vnlocked) {
			if (retained)
				vn_unlock_vop(&pager_guard);
			else
				VOP_UNLOCK(vn);
		}
	}
	/*
	 * Mount parameters remain stable until the vnode unlock has completed.
	 */
	if (retained)
		vfs_mount_read_leave(pager_mount);
	else
		KERNEL_UNLOCK();

	if (netunlocked)
		NET_LOCK();

	/* now remove pager mapping */
	uvm_pagermapout(kva, npages);

	/* now clean up the object (i.e. drop I/O count) */
	rw_enter(uobj->vmobjlock, RW_WRITE);
	uvn->u_nio--;			/* I/O DONE! */
	if (rw == UIO_WRITE && !past_eof)
		uvm_vnp_writeback_done(uobj, wbserial, result);
	if ((uvn->u_flags & UVM_VNODE_IOSYNC) != 0 && uvn->u_nio == 0) {
		wakeup(&uvn->u_nio);
	}

	/* A size race is EOF, not successful I/O or write refusal. */
	if (past_eof)
		return VM_PAGER_BAD;
	if (result == 0) {
		return VM_PAGER_OK;
	} else if (rw == UIO_WRITE &&
	    (!triedio || uvn_write_retry(result, uio.uio_resid != wanted))) {
		return VM_PAGER_AGAIN;
	} else if (result == EBUSY) {
		KASSERT(flags & PGO_NOWAIT);
		return VM_PAGER_AGAIN;
	} else {
		if (rebooting) {
			KERNEL_LOCK();
			while (rebooting)
				tsleep_nsec(&rebooting, PVM, "uvndead", INFSLP);
			KERNEL_UNLOCK();
		}
		return VM_PAGER_ERROR;
	}
}

/*
 * A synchronous map clean calls the filesystem's fsync even for a clean object.
 * Earlier asynchronous cleaning may already have moved all dirty data into
 * filesystem buffers. The caller keeps an object reference with no busy map or
 * pages and no map or object lock. The map scan checks that the entry still
 * maps this object before advancing its cursor under the map lock. This fsync
 * bypasses the previously reported kernel error only. New I/O errors still
 * propagate.
 */
int
uvm_vnp_fsync(struct uvm_object *uobj)
{
	struct vnode *vp = ((struct uvm_vnode *)uobj)->u_vnode;

	KASSERT(UVM_OBJ_IS_VNODE(uobj));
	return (vn_fsync_observe(vp, curproc->p_ucred, curproc, NULL));
}

/*
 * Both resident lookup and I/O recovery use this test with the object locked
 * until the mapping is installed. The offset is a page start. Comparing
 * directly with size avoids overflow in round_page at the address limit.
 */
int
uvm_vnp_fault_ready(struct uvm_object *uobj, voff_t offset)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;

	KASSERT(rw_lock_held(uobj->vmobjlock));
	KASSERT(UVM_OBJ_IS_VNODE(uobj));
	return ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_BLOCKED)) ==
	    UVM_VNODE_VALID && offset < uvn->u_size);
}

/*
 * uvm_vnp_uncache: disable "persisting" in a vnode... when last reference
 * is gone we will kill the object (flushing dirty pages back to the vnode
 * if needed).
 *
 * => returns TRUE if there was no uvm_object attached or if there was
 *	one and we killed it [i.e. if there is no active uvn]
 * => called with the vnode VOP_LOCK'd [we will unlock it for I/O, if
 *	needed]
 *
 * => XXX: given that we now kill uvn's when a vnode is recycled (without
 *	having to hold a reference on the vnode) and given a working
 *	uvm_vnp_sync(), how does that effect the need for this function?
 *      [XXXCDC: seems like it can die?]
 *
 * => XXX: this function should DIE once we merge the VM and buffer
 *	cache.
 *
 * research shows that this is called in the following places:
 * ext2fs_truncate, ffs_truncate, detrunc[msdosfs]: called when vnode
 *	changes sizes
 * ext2fs_write, WRITE [ufs_readwrite], msdosfs_write: called when we
 *	are written to
 * ex2fs_chmod, ufs_chmod: called if VTEXT vnode and the sticky bit
 *	is off
 * ffs_realloccg: when we can't extend the current block and have
 *	to allocate a new one we call this [XXX: why?]
 * nfsrv_rename, rename_files: called when the target filename is there
 *	and we want to remove it
 * nfsrv_remove, sys_unlink: called on file we are removing
 * nfsrv_access: if VTEXT and we want WRITE access and we don't uncache
 *	then return "text busy"
 * nfs_open: seems to uncache any file opened with nfs
 * vn_writechk: if VTEXT vnode and can't uncache return "text busy"
 * fusefs_open: uncaches any file that is opened
 * fusefs_write: uncaches on every write
 */

int
uvm_vnp_uncache(struct vnode *vp)
{
	struct uvm_vnode *uvn;
	struct uvm_object *uobj;
	int held, idle;

	/* A real UFS inode lock excludes the first executable-image hold. */
	if (vp->v_tag != VT_UFS || (vp->v_type != VREG && vp->v_type != VDIR) ||
	    VOP_ISLOCKED(vp) != LK_EXCLUSIVE || READ_ONCE(vp->v_exec_refs) ||
	    (READ_ONCE(vp->v_flag) & VTEXT))
		goto lock;
	uvn = vnode_uvm(vp);
	if (uvn == NULL)
		return TRUE;
	uobj = &uvn->u_obj;
	rw_enter_write(uobj->vmobjlock);
#ifdef UPC
	if (uvm_pc_enabled(vp)) {
		idle = uobj->uo_refs == 0;
		rw_exit_write(uobj->vmobjlock);
		return idle;
	}
#endif
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_BLOCKED)) !=
	    UVM_VNODE_VALID) {
		rw_exit_write(uobj->vmobjlock);
		return TRUE;
	}
	if (uobj->uo_refs != 0) {
		uvn->u_flags &= ~UVM_VNODE_CANPERSIST;
		rw_exit_write(uobj->vmobjlock);
		return FALSE;
	}
	rw_exit_write(uobj->vmobjlock);
lock:
	/*
	 * The final flush and VTEXT change require a new check under the kernel
	 * lock.
	 */
	held = vfs_kernel_enter();
	/* An exec preparation can precede the first VM-object attach. */
	uvn = vnode_uvm(vp);
	KERNEL_ASSERT_LOCKED();
	if (vp->v_exec_refs != 0) {
		idle = FALSE;
		goto done;
	}

#ifdef UPC
	if (uvm_pc_enabled(vp)) {
		if (uvn == NULL) {
			vp->v_flag &= ~VTEXT;
			idle = TRUE;
			goto done;
		}
		rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
		idle = uvn->u_obj.uo_refs == 0;
		if (idle) {
			vp->v_flag &= ~VTEXT;
			uvm_vnp_settext(uvn, 0);
		}
		rw_exit(uvn->u_obj.vmobjlock);
		goto done;
	}
#endif
	if (uvn == NULL) {
		vp->v_flag &= ~VTEXT;
		idle = TRUE;
		goto done;
	}
	uobj = &uvn->u_obj;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	if ((uvn->u_flags & UVM_VNODE_VALID) == 0 ||
	    (uvn->u_flags & UVM_VNODE_BLOCKED) != 0) {
		rw_exit(uobj->vmobjlock);
		idle = TRUE;
		goto done;
	}

	/*
	 * we have a valid, non-blocked uvn.   clear persist flag.
	 * if uvn is currently active we can return now.
	 */
	uvn->u_flags &= ~UVM_VNODE_CANPERSIST;
	if (uvn->u_obj.uo_refs) {
		rw_exit(uobj->vmobjlock);
		idle = FALSE;
		goto done;
	}

	/*
	 * uvn is currently persisting!   we have to gain a reference to
	 * it so that we can call uvn_detach to kill the uvn.
	 */
	vref(vp);			/* seems ok, even with VOP_LOCK */
	atomic_inc_int(&uvn->u_obj.uo_refs);	/* value is now 1 */
	rw_exit(uobj->vmobjlock);

#ifdef VFSLCKDEBUG
	/*
	 * carry over sanity check from old vnode pager: the vnode should
	 * be VOP_LOCK'd, and we confirm it here.
	 */
	if ((vp->v_flag & VLOCKSWORK) && !VOP_ISLOCKED(vp))
		panic("uvm_vnp_uncache: vnode not locked!");
#endif

	/*
	 * Without persistence the last vnode reference can initiate I/O.
	 * Detach therefore drops the vnode lock before releasing the reference.
	 * A new exec may start during that interval.  After relocking, the exec
	 * reference count and VTEXT must be checked again before allowing
	 * writes.
	 */
	VOP_UNLOCK(vp);
	uvn_detach(&uvn->u_obj);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);

	idle = vp->v_exec_refs == 0 && (vp->v_flag & VTEXT) == 0;
done:
	if (held)
		KERNEL_UNLOCK();
	return idle;
}

/*
 * uvm_vnp_setsize: grow or shrink a vnode uvn
 *
 * grow   => just update size value
 * shrink => toss un-needed pages
 *
 * => we assume that the caller has a reference of some sort to the
 *	vnode in question so that it will not be yanked out from under
 *	us.
 *
 * called from:
 *  => truncate fns (ext2fs_truncate, ffs_truncate, detrunc[msdos],
 *     fusefs_setattr)
 *  => "write" fns (ext2fs_write, WRITE [ufs/ufs], msdosfs_write, nfs_write
 *     fusefs_write)
 *  => ffs_balloc [XXX: why? doesn't WRITE handle?]
 *  => NFS: nfs_loadattrcache, nfs_getattrcache, nfs_setattr
 *  => union fs: union_newsize
 */

void
uvm_vnp_setsize(struct vnode *vp, off_t newsize)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	struct uvm_object *uobj;
	int held = 0;

	if (uvn == NULL)
		return;
	uobj = &uvn->u_obj;
	rw_enter(uobj->vmobjlock, RW_WRITE);
#ifdef MULTIPROCESSOR
	/*
	 * Page removal callbacks ran with the lock dropped, so this check can
	 * change.
	 */
	if (!_kernel_lock_held() && uvn->u_size > newsize && uobj->uo_npages &&
	    (uvn->u_flags & UVM_VNODE_VALID)
#ifdef UPC
	    && !(uvn->u_flags & UVM_VNODE_PC)
#endif
	    ) {
		rw_exit_write(uobj->vmobjlock);
		held = vfs_kernel_enter();
		rw_enter_write(uobj->vmobjlock);
	}
#endif
	if (uvn->u_flags & UVM_VNODE_VALID) {
#ifdef UPC
		if (uvn->u_size > newsize)
			uvm_vnp_reclaim_invalidate(uvn);
		if (uvn->u_flags & UVM_VNODE_PC) {
#ifdef DIAGNOSTIC
			/* Object activation and setting its size are separate operations. */
			if (newsize != uvn->u_size && !vn_is_backing_file(vp))
				VN_IO_ASSERT_EXCLUSIVE(vp);
#endif
			/*
			 * Logical growth also excludes changes to the
			 * partial EOF page.
			 */
			KASSERT(vn_pageio_mode(vp) != VNODE_PAGEIO_LOGICAL ||
			    newsize == uvn->u_size ||
			    (uvn->u_flags & UVM_VNODE_RESIZING));
			KASSERT(newsize >= uvn->u_size ||
			    (uvn->u_flags & UVM_VNODE_RESIZING));
		} else
#endif

		/*
		 * now check if the size has changed: if we shrink we had better
		 * toss some pages...
		 */

		if (uvn->u_size > newsize && uobj->uo_npages) {
			(void)uvn_flush(&uvn->u_obj, newsize,
			    uvn->u_size, PGO_FREE);
		}
		uvn->u_size = newsize;
	}
	rw_exit(uobj->vmobjlock);
	if (held)
		KERNEL_UNLOCK();
}

/*
 * uvm_vnp_sync: flush all dirty VM pages back to their backing vnodes.
 *
 * => called from sys_sync with no VM structures locked
 * => only one process can do a sync at a time (because the uvn
 *    structure only has one queue for sync'ing).  we ensure this
 *    by holding the uvn_sync_lock while the sync is in progress.
 *    other processes attempting a sync will sleep on this lock
 *    until we are done.
 */
void
uvm_vnp_sync(struct mount *mp)
{
	struct uvm_vnode *uvn;
	struct vnode *vp;
	boolean_t cleaned;
	int selected;
	/*
	 * step 1: ensure we are only ones using the uvn_sync_q by locking
	 * our lock...
	 */
	rw_enter_write(&uvn_sync_lock);

	/*
	 * The write-list mutex protects collection of pointers to permanently
	 * allocated vnode VM objects.  Their allocations survive vnode reuse.
	 * uvn_sync_lock protects the private sync links, which are kept intact
	 * during reuse.  After releasing the list mutex the scan obtains a
	 * reference and checks each current vnode association.  Recycling
	 * before that point already flushed the old object.  No object state is
	 * read before obtaining the reference.
	 */
	SIMPLEQ_INIT(&uvn_sync_q);
	mtx_enter(&uvn_wlist_mtx);
#ifdef UPC
	uvn_writeable_drain();
#endif
	TAILQ_FOREACH(uvn, &uvn_wlist, u_wlist) {
		vp = uvn->u_vnode;
		vnode_interlock_enter(vp);
		selected = mp == NULL || vp->v_mount == mp;
		mtx_leave(&vp->v_interlock);
		if (selected)
			SIMPLEQ_INSERT_HEAD(&uvn_sync_q, uvn, u_syncq);
	}
	mtx_leave(&uvn_wlist_mtx);

	/* step 3: we now have a list of uvn's that may need cleaning. */
	while ((uvn = SIMPLEQ_FIRST(&uvn_sync_q)) != NULL) {
		/*
		 * The entry leaves the sync list before any sleep or reference
		 * attempt.
		 */
		SIMPLEQ_REMOVE_HEAD(&uvn_sync_q, u_syncq);
		vp = uvn->u_vnode;
		/* The kernel lock covers one nonwaiting reference get. */
		if (vget(vp, LK_NOWAIT) != 0)
			continue;
		vnode_interlock_enter(vp);
		selected = mp == NULL || vp->v_mount == mp;
		mtx_leave(&vp->v_interlock);
		if (!selected) {
			vrele(vp);
			continue;
		}
		rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
		/*
		 * Detach or forced unmount may already have invalidated this
		 * object.
		 */
		if ((uvn->u_flags & (UVM_VNODE_VALID|UVM_VNODE_WRITEABLE|
		    UVM_VNODE_BLOCKED)) !=
		    (UVM_VNODE_VALID|UVM_VNODE_WRITEABLE)) {
			rw_exit(uvn->u_obj.vmobjlock);
			vrele(vp);
			continue;
		}
#ifdef UPC
		if ((uvn->u_flags & UVM_VNODE_PC) &&
		    uvn->u_io_class == UVM_PC_IO_LOGICAL) {
			/*
			 * Queue bounded output without waiting for the
			 * server.  The cleaner drops the object lock.
			 */
			WRITE_ONCE(uvn->u_wb_pending, 1);
			WRITE_ONCE(uvn->u_sync_pending, 1);
			if (uvm_pc_clean_object(&uvn->u_obj, 1))
				uvm_pc_cleaner_request();
			vrele(vp);
			continue;
		}
#endif
		/*
		 * The snapshot pin retains the persistent vnode across 0 -> 1.
		 */
		if (atomic_inc_int_nv(&uvn->u_obj.uo_refs) == 1)
			vref(vp);
		cleaned = uvn_flush(&uvn->u_obj, 0, 0,
		    PGO_CLEANIT|PGO_ALLPAGES|PGO_DOACTCLUST);

		/*
		 * if we have the only reference and we just cleaned the uvn,
		 * then we can pull it out of the UVM_VNODE_WRITEABLE state
		 * thus allowing us to avoid thinking about flushing it again
		 * on later sync ops.
		 */
		if (cleaned && uvn->u_nio == 0 && uvn->u_obj.uo_refs == 1 &&
		    (uvn->u_flags & UVM_VNODE_WRITEABLE))
			uvn_writeable_remove(uvn);
		rw_exit(uvn->u_obj.vmobjlock);

		/* now drop our reference to the uvn */
		uvn_detach(&uvn->u_obj);
		vrele(vp);
	}

	rw_exit_write(&uvn_sync_lock);
}

/* Each shutdown worker owns only its mount's vnode traversal. */
static int
uvm_vnp_sync_mount_vnode(struct vnode *vp, void *arg)
{
	struct mount *mp = arg;
	struct uvm_vnode *uvn = vnode_uvm(vp);
	boolean_t cleaned;

	if (uvn == NULL || vget(vp, LK_NOWAIT) != 0)
		return 0;
	if (vp->v_mount != mp) {
		vrele(vp);
		return 0;
	}
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	if ((uvn->u_flags & (UVM_VNODE_VALID | UVM_VNODE_WRITEABLE |
	    UVM_VNODE_BLOCKED)) != (UVM_VNODE_VALID | UVM_VNODE_WRITEABLE)) {
		rw_exit(uvn->u_obj.vmobjlock);
		vrele(vp);
		return 0;
	}
#ifdef UPC
	if ((uvn->u_flags & UVM_VNODE_PC) &&
	    uvn->u_io_class == UVM_PC_IO_LOGICAL) {
		WRITE_ONCE(uvn->u_wb_pending, 1);
		WRITE_ONCE(uvn->u_sync_pending, 1);
		if (uvm_pc_clean_object(&uvn->u_obj, 1))
			uvm_pc_cleaner_request();
		vrele(vp);
		return 0;
	}
#endif
	if (atomic_inc_int_nv(&uvn->u_obj.uo_refs) == 1)
		vref(vp);
	cleaned = uvn_flush(&uvn->u_obj, 0, 0,
	    PGO_CLEANIT | PGO_ALLPAGES | PGO_DOACTCLUST);
	if (cleaned && uvn->u_nio == 0 && uvn->u_obj.uo_refs == 1 &&
	    (uvn->u_flags & UVM_VNODE_WRITEABLE))
		uvn_writeable_remove(uvn);
	rw_exit(uvn->u_obj.vmobjlock);
	uvn_detach(&uvn->u_obj);
	vrele(vp);
	return 0;
}

/* A dead filesystem cannot hold the global sync list ahead of another one. */
void
uvm_vnp_sync_mount(struct mount *mp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	KASSERT(rw_write_held(&mp->mnt_lock));
	(void)vfs_mount_foreach_vnode(mp, uvm_vnp_sync_mount_vnode, mp);
}

#ifdef UPC
/*
 * Queue eligible UPC data across mounts before shutdown waits for a mount.
 * Object selection never waits. Existing worker queues retain accepted work,
 * and a full queue leaves the object's demand pending for the cleaner.
 */
void
uvm_vnp_sync_start(void)
{
	struct uvm_vnode *uvn;
	unsigned int remaining;

	KERNEL_ASSERT_LOCKED();
	KASSERT(!cold && panicstr == NULL);
	remaining = uvm_pc_clean_count();
	while (remaining != 0) {
		mtx_enter(&uvn_wlist_mtx);
		uvn_writeable_drain();
		remaining = MIN(remaining, uvn_wcount);
		uvn = TAILQ_FIRST(&uvn_wlist);
		if (uvn == NULL) {
			mtx_leave(&uvn_wlist_mtx);
			break;
		}
		remaining--;
		TAILQ_REMOVE(&uvn_wlist, uvn, u_wlist);
		TAILQ_INSERT_TAIL(&uvn_wlist, uvn, u_wlist);
		if (rw_enter(uvn->u_obj.vmobjlock,
		    RW_WRITE | RW_NOSLEEP | RW_NOSPIN) != 0) {
			mtx_leave(&uvn_wlist_mtx);
			continue;
		}
		mtx_leave(&uvn_wlist_mtx);
		if (!(uvn->u_flags & UVM_VNODE_PC)) {
			rw_exit(uvn->u_obj.vmobjlock);
			continue;
		}
		WRITE_ONCE(uvn->u_wb_pending, 1);
		if (uvn->u_io_class == UVM_PC_IO_LOGICAL)
			WRITE_ONCE(uvn->u_sync_pending, 1);
		(void)uvm_pc_clean_object(&uvn->u_obj, 1);
	}
	uvm_pc_cleaner_request();
}

/* The object lock excludes cleaning until the new dirty pages are queued. */
void
uvm_pc_writeable(struct uvm_vnode *uvn)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));
	if (!(uvn->u_flags & UVM_VNODE_WRITEABLE))
		uvn_writeable_add(uvn);
}

/* The list lock protects the count, membership and scan position. */
unsigned int
uvm_pc_clean_count(void)
{
	unsigned int count;

	mtx_enter(&uvn_wlist_mtx);
	uvn_writeable_drain();
	count = uvn_wcount;
	mtx_leave(&uvn_wlist_mtx);
	return count;
}

/*
 * At most 16 objects are tried before yielding, each with a separate page
 * budget. List membership keeps storage valid until the object lock is taken.
 * Removal requires both locks. To avoid inversion the scan never waits for an
 * object under the list mutex. Once locked, the object cannot be reassociated
 * until the scan releases it. Only the remaining count survives dropping the
 * list mutex.
 */
unsigned int
uvm_pc_clean(unsigned int remaining, int initial, int *more)
{

	struct uvm_vnode *uvn;
	unsigned int n;

	for (n = 0; n < 16 && remaining != 0; n++, remaining--) {
		mtx_enter(&uvn_wlist_mtx);
		uvn_writeable_drain();
		/* Removing objects may shorten the list between visits. */
		remaining = MIN(remaining, uvn_wcount);
		uvn = TAILQ_FIRST(&uvn_wlist);
		if (uvn == NULL) {
			remaining = 0;
			mtx_leave(&uvn_wlist_mtx);
			break;
		}
		TAILQ_REMOVE(&uvn_wlist, uvn, u_wlist);
		TAILQ_INSERT_TAIL(&uvn_wlist, uvn, u_wlist);
		if (rw_enter(uvn->u_obj.vmobjlock,
		    RW_WRITE | RW_NOSLEEP | RW_NOSPIN) != 0) {
			mtx_leave(&uvn_wlist_mtx);

			continue;
		}
		mtx_leave(&uvn_wlist_mtx);
		if (uvn->u_flags & UVM_VNODE_PC) {

			/*
			 * Drops the object lock. Do not access uvn after the
			 * call.
			 */
			if (uvm_pc_clean_object(&uvn->u_obj, initial))
				*more = 1;
		} else
			rw_exit(uvn->u_obj.vmobjlock);
	}

	return remaining;
}

/* A later writer reattaches with PROT_WRITE before charging pages. */
void
uvm_pc_clean_idle(struct uvm_vnode *uvn)
{
	KASSERT(rw_write_held(uvn->u_obj.vmobjlock));

	if (uvn->u_dirty_pages != 0 || uvn->u_nio != 0 ||
	    uvn->u_flush != NULL || uvn->u_fsync != 0 ||
	    READ_ONCE(uvn->u_sync_pending) ||
	    READ_ONCE(uvn->u_vnode->v_syncer_retained) ||
	    uvn->u_obj.uo_refs != 0 ||
	    !(uvn->u_flags & UVM_VNODE_WRITEABLE))
		return;

	KASSERT(TAILQ_EMPTY(&uvn->u_dirtyq));
	uvn_writeable_remove(uvn);
}
#endif /* UPC */

/*
 * A wiring request increments u_wiring before setting wired_count or marking
 * the map busy. A buffered writer prevents new wires through the entire write
 * but allows faults during user copy. UPC writes check the narrower range
 * reserved for rollback and any device restrictions. vmobjlock protects the
 * object state. uvn_wire_lock lets callers wait for changes after releasing
 * vnode and map locks and clearing map-busy. No object, vnode or map lock may
 * be taken under uvn_wire_lock.
 */
static struct mutex uvn_wire_lock = MUTEX_INITIALIZER(IPL_VM);
static unsigned int uvn_wire_generation;
static unsigned int uvn_wire_active;
static unsigned int uvn_wire_waiters;
static unsigned int uvn_mapwire_generation;
static unsigned int uvn_mapwire_active;
static unsigned int uvn_mapwire_waiters;

static void
uvn_wire_activity(int enter, int blocker)
{
	mtx_enter(&uvn_wire_lock);
	if (enter) {
		uvn_wire_active++;
		if (blocker)
			uvn_mapwire_active++;
	} else {
		KASSERT(uvn_wire_active != 0);
		uvn_wire_active--;
		uvn_wire_generation++;
		if (uvn_wire_waiters != 0)
			wakeup(&uvn_wire_generation);

		if (blocker) {
			KASSERT(uvn_mapwire_active != 0);
			uvn_mapwire_active--;
			uvn_mapwire_generation++;
			if (uvn_mapwire_waiters != 0)
				wakeup(&uvn_mapwire_generation);
		}
	}
	mtx_leave(&uvn_wire_lock);
}

/* A write that excludes map wiring holds an activity reference. */
void
uvm_vnp_wire_activity(int enter)
{
	uvn_wire_activity(enter, 1);
}

#ifdef UPC
/* A waiting fault delays the next write without blocking map wiring. */
void
uvm_vnp_fault_activity(int enter)
{
	uvn_wire_activity(enter, 0);
}
#endif

unsigned int
uvm_vnp_wiregen(void)
{
	unsigned int generation;

	mtx_enter(&uvn_wire_lock);
	generation = uvn_wire_generation;
	mtx_leave(&uvn_wire_lock);
	return generation;
}

/* Wait only in a top-level caller that has no map marked busy. */
int
uvm_vnp_wirewait(unsigned int generation)
{
	int changed;

	mtx_enter(&uvn_wire_lock);
	while (generation == uvn_wire_generation && uvn_wire_active != 0) {
		KASSERT(uvn_wire_waiters != UINT_MAX);
		uvn_wire_waiters++;
		(void)msleep_nsec(&uvn_wire_generation, &uvn_wire_lock,
		    PVM, "vnwire", INFSLP);
		uvn_wire_waiters--;
	}
	changed = generation != uvn_wire_generation;
	mtx_leave(&uvn_wire_lock);
	return changed;
}

unsigned int
uvm_vnp_mapwiregen(void)
{
	unsigned int generation;

	mtx_enter(&uvn_wire_lock);
	generation = uvn_mapwire_generation;
	mtx_leave(&uvn_wire_lock);
	return generation;
}

/*
 * A failed multi-entry wire releases its own earlier wiring requests. Those
 * are not progress by the writer it needs to wait for. Observe only blocker
 * completions here, otherwise a later-entry refusal can retry forever.
 */
int
uvm_vnp_mapwirewait(unsigned int generation)
{
	int changed;

	mtx_enter(&uvn_wire_lock);
	while (generation == uvn_mapwire_generation &&
	    uvn_mapwire_active != 0) {
		KASSERT(uvn_mapwire_waiters != UINT_MAX);
		uvn_mapwire_waiters++;
		(void)msleep_nsec(&uvn_mapwire_generation, &uvn_wire_lock,
		    PVM, "vnmapwire", INFSLP);
		uvn_mapwire_waiters--;
	}
	changed = generation != uvn_mapwire_generation;
	mtx_leave(&uvn_wire_lock);
	return changed;
}

/* Called with the object lock held immediately before a wire grant. */
int
uvm_vnp_wire_blocked(struct uvm_object *uobj, voff_t off)
{
	struct uvm_vnode *uvn;

	KASSERT(rw_lock_held(uobj->vmobjlock));

	if (!UVM_OBJ_IS_VNODE(uobj))
		return 0;

	uvn = (struct uvm_vnode *)uobj;
	if (uvn->u_flags & UVM_VNODE_BLOCKED)
		return EBUSY;
#ifdef UPC
	if (uvn->u_flags & UVM_VNODE_PC) {
		if ((uvn->u_flags & UVM_VNODE_RESIZING) ||
		    uvm_pc_snapshot_page(uvn, off))
			return EBUSY;
		if (vn_is_backing_file(uvn->u_vnode))
			return EACCES;
		if ((uvn->u_flags & UVM_VNODE_WRITING) &&
		    off >= uvn->u_write_first && off < uvn->u_write_end)
			return EBUSY;
	}
#endif
	return 0;
}

/* Map is write locked, but not yet busy. No vnode is acquired here. */
int
uvm_vnp_wire_enter(struct uvm_object *uobj, voff_t start, voff_t end)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;
	int error = 0;

	KASSERT(UVM_OBJ_IS_VNODE(uobj));
	if (end < start)
		return EINVAL;
	rw_enter(uobj->vmobjlock, RW_WRITE);
	if (uvn->u_flags & UVM_VNODE_BLOCKED)
		error = EBUSY;
#ifdef UPC
	else if (uvn->u_flags & UVM_VNODE_PC) {
		if ((uvn->u_flags & UVM_VNODE_RESIZING) ||
		    ((uvn->u_flags & UVM_VNODE_WRITEIMAGE) &&
		    start < uvn->u_wb_end && end > uvn->u_wb_first))
			error = EBUSY;
		else if (vn_is_backing_file(uvn->u_vnode))
			error = EACCES;
		else if ((uvn->u_flags & UVM_VNODE_WRITING) &&
		    start < uvn->u_write_end &&
		    end > uvn->u_write_first)
			error = EBUSY;
	}
#endif
	if (error == 0) {
		uvn->u_wiring++;
		uvn_wire_activity(1, 0);
	}
	rw_exit(uobj->vmobjlock);
	return error;
}

void
uvm_vnp_wire_leave(struct uvm_object *uobj)
{
	struct uvm_vnode *uvn = (struct uvm_vnode *)uobj;

	KASSERT(UVM_OBJ_IS_VNODE(uobj));

	rw_enter(uobj->vmobjlock, RW_WRITE);
	KASSERT(uvn->u_wiring != 0);
	uvn->u_wiring--;
	uvn_wire_activity(0, 0);
	rw_exit(uobj->vmobjlock);
}
