/*	$OpenBSD: vfs_vops.c,v 1.39 2026/06/10 00:04:38 beck Exp $	*/
/*
 * Copyright (c) 2010 Thordur I. Bjornsson <thib@openbsd.org> 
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
 *
 * Copyright (c) 1992, 1993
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
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS AS IS'' AND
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
 */

#include <sys/param.h>
#include <sys/proc.h>
#include <sys/file.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/limits.h>
#include <sys/lock.h>
#include <sys/unistd.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/buf.h>
#include <sys/namei.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif
#ifdef UPC
#include <uvm/uvm_extern.h>
#include <uvm/uvm_pc.h>
#endif

#ifdef VFSLCKDEBUG
#define ASSERT_VP_ISLOCKED(vp) do {				\
	if (((vp)->v_flag & VLOCKSWORK) && !VOP_ISLOCKED(vp)) {	\
		VOP_PRINT(vp);					\
		panic("vp not locked");				\
	}							\
} while (0)
#else
#define ASSERT_VP_ISLOCKED(vp)  /* nothing */
#endif

/*
 * The mount reference and policy stay valid through the callback. Each VOP
 * retains its reference and inode lock rules. Do not pin a vnode across
 * callbacks that can unlock and relock it. Readers must not wait for an update
 * under an inode lock. sys_mount blocks readers before taking the root inode
 * lock.
 */
struct vop_namespace {
	struct mount *ns_mount;
	struct mount *ns_previous;
	struct mount *ns_lifetime;
	const struct vops *ns_ops;
	int ns_legacy;
	int ns_wait;
};

/*
 * Success transfers any kernel-lock level recorded in ns_legacy to the
 * caller, which must call vop_namespace_leave(). ns_mount records the
 * mount reference independently. Errors release any level acquired here.
 */
static int
vop_namespace_enter(struct vnode *dvp, u_int capability,
    struct vop_namespace *state)
{
	struct mount *mp;
	int error = EBUSY;

	memset(state, 0, sizeof(*state));
	state->ns_ops = dvp->v_op;
	if (cold || panicstr != NULL || db_active ||
	    !(state->ns_ops->vop_flags & capability))
		goto legacy;

	mp = dvp->v_mount;
	if (mp == NULL)
		goto legacy;
	if (mp->mnt_flag & MNT_UNMOUNT)
		goto busy;

	/* If the mount is busy, call the VOP with the kernel lock. */
	if (rw_write_held(&mp->mnt_updtlock) ||
	    rw_write_held(&mp->mnt_lock)) {
		state->ns_lifetime = mp;
		goto legacy;
	}
	if (!vfs_mount_read_enter(mp, NULL)) {
		if (mp->mnt_flag & MNT_UNMOUNT)
			goto busy;
		state->ns_wait = curproc->p_vfs_admitted != mp;
		goto legacy;
	}

	if (capability == VOP_NAMESPACE_MPSAFE &&
	    (mp->mnt_flag & MNT_RDONLY)) {
		vfs_mount_read_leave(mp);
		error = EROFS;
		goto busy;
	}

	state->ns_mount = mp;
	state->ns_previous = curproc->p_vfs_admitted;
	curproc->p_vfs_admitted = mp;
	state->ns_lifetime = mp;
	state->ns_legacy = 0;
	return 0;

busy:
	return error;

legacy:
	state->ns_legacy = vfs_kernel_enter();
	state->ns_ops = dvp->v_op;
	return 0;
}

static void
vop_namespace_leave(struct vop_namespace *state)
{
	if (state->ns_mount != NULL) {
		curproc->p_vfs_admitted = state->ns_previous;
		vfs_mount_read_leave(state->ns_mount);
	}
	if (state->ns_legacy)
		KERNEL_UNLOCK();
}

/*
 * Close keeps its caller's reference and inode lock. Inactive keeps the inode
 * locked until unlock and keeps the vnode storage afterward. Reclaim starts
 * after private lookups and inode users have drained. Use the kernel lock for
 * vectors that require it. MP-safe callbacks preserve an inherited
 * kernel lock. Enter records its optional new level in vr_legacy. The
 * caller must call vop_retirement_leave once after the callback, including
 * callback failure. Leave releases only that level.
 */
struct vop_retirement {
	const struct vops *vr_ops;
	int vr_legacy;
};

static void
vop_retirement_enter(struct vnode *vp, u_int capability,
    struct vop_retirement *state)
{
	memset(state, 0, sizeof(*state));
	state->vr_ops = vp->v_op;
	if (cold || panicstr != NULL || db_active ||
	    !(state->vr_ops->vop_flags & capability) ||
	    (capability == VOP_RECLAIM_MPSAFE && !vnode_reclaiming(vp))) {
		state->vr_legacy = vfs_kernel_enter();
		state->vr_ops = vp->v_op;
	}
}

static void
vop_retirement_leave(struct vop_retirement *state)
{
	if (state->vr_legacy)
		KERNEL_UNLOCK();
}

/*
 * These queries can inspect an inode without locking it. Reclaim first blocks
 * new queries, then waits for existing pins before destroying the inode. Drop
 * the pin before any callback that waits for this vnode's inode lock or for
 * reclaim to finish. Success transfers any vq_pin or new vq_legacy level
 * to the caller, which must call vop_query_leave once. Failure retains
 * neither. Incoming kernel-lock levels remain held.
 */
struct vop_query {
	const struct vops *vq_ops;
	int vq_pin;
	int vq_legacy;
};

static int
vop_query_enter(struct vnode *vp, struct vop_query *state)
{
	memset(state, 0, sizeof(*state));

	/*
	 * The CPUs are stopped in DDB, so taking their mutexes could block
	 * forever.
	 */
	if (db_active) {
		state->vq_ops = vp->v_op;
		return 0;
	}
#ifdef UPC
	if (vn_identity_held(vp)) {
		state->vq_ops = vp->v_op;
		return 0;
	}
#endif

	vnode_interlock_enter(vp);
	state->vq_ops = vp->v_op;
	if (state->vq_ops->vop_flags & VOP_RECLAIM_MPSAFE) {
		if ((vp->v_lflag & VRECLAIM) &&
		    (vp->v_reclaimproc == NULL || vp->v_reclaimproc != curproc)) {
			mtx_leave(&vp->v_interlock);
			return EBADF;
		}
		if (vp->v_lockcount == UINT_MAX)
			panic("vop_query: pin overflow");
		vp->v_lockcount++;
		state->vq_pin = 1;
	}
	mtx_leave(&vp->v_interlock);

	if (!state->vq_pin) {
		state->vq_legacy = vfs_kernel_enter();
		state->vq_ops = vp->v_op;
	}
	return 0;
}

static void
vop_query_leave(struct vnode *vp, struct vop_query *state)
{
	if (state->vq_pin)
		vn_lock_unpin(vp);
	if (state->vq_legacy)
		KERNEL_UNLOCK();
}

/*
 * The caller holds a vnode reference or excludes recycling. Lock status is a
 * nonblocking query, so it needs no operation pin or vnode interlock. MP-safe
 * reclaim vectors keep their lock-query storage valid for a short SMR read.
 * Legacy vectors retain kernel-lock serialization, including cloned device
 * vnode setup.
 */
int
VOP_ISLOCKED(struct vnode *vp)
{
	struct vop_islocked_args a;
	const struct vops *ops;
	int error, held = 0;

	a.a_vp = vp;
	ops = READ_ONCE(vp->v_op);
	if (!db_active && !(ops->vop_flags & VOP_RECLAIM_MPSAFE)) {
		held = vfs_kernel_enter();
		ops = vp->v_op;
	}
	if (ops->vop_islocked == NULL)
		error = EOPNOTSUPP;
	else
		error = (ops->vop_islocked)(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

/*
 * These callers hold only the directory lock. Keep the mount referenced
 * until its read reference is acquired. This helper consumes the incoming
 * namespace state, including ns_legacy, before waiting. Its caller must
 * not call vop_namespace_leave() again after it returns.
 */
static int
vop_lookup_wait(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp,
    struct vop_namespace *state)
{
	const struct vops *ops = state->ns_ops;
	struct mount *mp = vfs_mount_take(dvp->v_mount), *previous;
	u_int id = READ_ONCE(dvp->v_id);
	struct vop_lookup_args a;
	int error, admitted;

	*vpp = NULL;
	VOP_UNLOCK(dvp);
	vop_namespace_leave(state);

	error = vfs_mount_read_wait(mp, NULL);
	admitted = error == 0;

	/* A saturated attempt count can refuse even a retrying lock. */
	while (vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY) != 0)
		yield();
	if (!admitted || dvp->v_mount != mp || dvp->v_type != VDIR ||
	    dvp->v_op != ops) {
		error = ENOENT;
		goto out;
	}

	/* A changed generation requires a fresh filesystem search. */
	if (READ_ONCE(dvp->v_id) != id)
		cnp->cn_flags &= ~MAKEENTRY;

	previous = curproc->p_vfs_admitted;
	curproc->p_vfs_admitted = mp;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;
	error = ops->vop_lookup(&a);
	curproc->p_vfs_admitted = previous;

out:
	if (admitted)
		vfs_mount_read_leave(mp);
	vfs_mount_rele(mp);
	return error;
}

int
VOP_LOOKUP(struct vnode *dvp, struct vnode **vpp, 
    struct componentname *cnp)
{
	struct vop_lookup_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;

	if (dvp->v_op->vop_lookup == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(dvp, VOP_LOOKUP_MPSAFE, &state);
	if (error != 0) {
		*vpp = NULL;
		if (error == EBUSY && (cnp->cn_flags & CN_MOUNTWAIT))
			return ENOENT;
		return error;
	}
	if (state.ns_wait && (cnp->cn_flags & CN_MOUNTWAIT))
		return vop_lookup_wait(dvp, vpp, cnp, &state);
	error = (state.ns_ops->vop_lookup)(&a);
	vop_namespace_leave(&state);
	return error;
}

/* Release the prepared parent before waiting for the mount. */
void
vfs_create_wait(struct vnode *dvp)
{
	struct mount *mp = vfs_mount_take(dvp->v_mount);

	vput(dvp);
	if (vfs_mount_read_wait(mp, NULL) == 0)
		vfs_mount_read_leave(mp);
	vfs_mount_rele(mp);
}

/*
 * Only an aborted spelling can request a new pathname lookup. Each
 * callback retains its normal parent consumption on every return.
 * Success passes the namespace scope to the caller, including any
 * ns_legacy level. The caller must call vop_namespace_leave(). Errors
 * release that scope here.
 */
static int
vop_create_enter(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vop_namespace *state, int consume)
{
	int error, wait = cnp->cn_flags & CN_MOUNTWAIT;

	cnp->cn_flags &= ~(CN_MOUNTWAIT | CN_CREATEWAIT);
	error = vop_namespace_enter(dvp, VOP_NAMESPACE_MPSAFE, state);
	if (error == 0 && (!wait || !state->ns_wait))
		return 0;

	*vpp = NULL;
	VOP_ABORTOP(dvp, cnp);
	if (error == 0) {
		vop_namespace_leave(state);
		cnp->cn_flags |= CN_CREATEWAIT;
		if (consume)
			vfs_create_wait(dvp);
		return EAGAIN;
	}
	if (consume)
		vput(dvp);
	if (wait && error == EBUSY)
		return ENOENT;
	return error;
}

int
VOP_CREATE(struct vnode *dvp, struct vnode **vpp, 
    struct componentname *cnp, struct vattr *vap)
{
	struct vop_create_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;
	a.a_vap = vap;

	ASSERT_VP_ISLOCKED(dvp);

	if (dvp->v_op->vop_create == NULL)
		return (EOPNOTSUPP);

	error = vop_create_enter(dvp, vpp, cnp, &state, 0);
	if (error != 0)
		return error;
	error = (state.ns_ops->vop_create)(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_MKNOD(struct vnode *dvp, struct vnode **vpp, 
    struct componentname *cnp, struct vattr *vap)
{
	struct vop_mknod_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;
	a.a_vap = vap;

	ASSERT_VP_ISLOCKED(dvp);

	if (dvp->v_op->vop_mknod == NULL)
		return (EOPNOTSUPP);

	error = vop_create_enter(dvp, vpp, cnp, &state, 0);
	if (error != 0)
		return error;
	error = (state.ns_ops->vop_mknod)(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_OPEN(struct vnode *vp, int mode, struct ucred *cred, struct proc *p)
{
	struct vop_open_args a;
	struct vop_namespace state;
	int error;
	a.a_vp = vp;
	a.a_mode = mode;
	a.a_cred = cred;
	a.a_p = p;

	KASSERT(p == curproc);

	if (vp->v_op->vop_open == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error != 0)
		return error;
	error = state.ns_ops->vop_open(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_CLOSE(struct vnode *vp, int fflag, struct ucred *cred, struct proc *p)
{
	struct vop_close_args a;
	struct vop_retirement state;
	int error;

	a.a_vp = vp;
	a.a_fflag = fflag;
	a.a_cred = cred;
	a.a_p = p;
	KASSERT(p == NULL || p == curproc);
	ASSERT_VP_ISLOCKED(vp);
	vop_retirement_enter(vp, VOP_CLOSE_MPSAFE, &state);
	if (state.vr_ops->vop_close == NULL)
		error = EOPNOTSUPP;
	else
		error = (state.vr_ops->vop_close)(&a);
	vop_retirement_leave(&state);
	return error;
}

int
VOP_ACCESS(struct vnode *vp, int mode, struct ucred *cred, struct proc *p)
{
	struct vop_access_args a;
	struct vop_namespace state;
	int error;
	a.a_vp = vp;
	a.a_mode = mode;
	a.a_cred = cred;
	a.a_p = p;

	KASSERT(p == curproc);
	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_op->vop_access == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error != 0)
		return error;
	error = state.ns_ops->vop_access(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_GETATTR(struct vnode *vp, struct vattr *vap, struct ucred *cred, 
    struct proc *p)
{
	return (vn_getattr(vp, vap, cred, p, NULL));
}

/* stat saves the vnode type before dropping its protection. */
int
vn_getattr(struct vnode *vp, struct vattr *vap, struct ucred *cred,
    struct proc *p, enum vtype *type)
{
	struct vop_getattr_args a;
	struct vop_query state;
	int error, held;
#if defined(UPC) && defined(MULTIPROCESSOR)
	struct vn_lock_guard guard;
	struct vn_io_guard own;
#endif

	a.a_vp = vp;
	a.a_vap = vap;
	a.a_cred = cred;
	a.a_p = p;

	KASSERT(p == curproc);
#ifdef UPC
	a.a_flags = 0;
	a.a_guard = NULL;
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
		if (vn_getattr_enter(vp, &guard, &own) == 0) {
			a.a_flags = VGETATTR_ADMITTED;
			a.a_guard = &guard;
			error = (vp->v_op->vop_getattr)(&a);
			if (error == 0 && type != NULL)
				*type = vp->v_type;
			vn_getattr_leave(&guard, &own);
			if (error != EAGAIN)
				return (error);
			a.a_flags = 0;
			a.a_guard = NULL;
		}
	}
#endif
#endif

	/*
	 * getattr may run without the inode lock. Pin private data against
	 * reclaim.
	 */
	held = vfs_kernel_enter();
	error = vop_query_enter(vp, &state);
	if (error == 0) {
		if (state.vq_ops->vop_getattr == NULL)
			error = EOPNOTSUPP;
		else
			error = (state.vq_ops->vop_getattr)(&a);
		if (error == 0 && type != NULL)
			*type = vp->v_type;
		vop_query_leave(vp, &state);
	}
	if (held)
		KERNEL_UNLOCK();
	return error;
}

static int
vop_setattr(struct vnode *vp, struct vattr *vap, struct ucred *cred,
    struct proc *p)
{
	struct vop_setattr_args a;
	int error;
#ifdef UPC
	struct vn_io_guard guard;
	int serial = 0;
#endif
	a.a_vp = vp;
	a.a_vap = vap;
	a.a_cred = cred;
	a.a_p = p;

	KASSERT(p == curproc);
	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_op->vop_setattr == NULL)
		return (EOPNOTSUPP);

#ifdef UPC
	if (vn_pageio_mode(vp) != VNODE_PAGEIO_NONE) {
		if ((error = vn_io_enter(vp, 1, &guard)) != 0)
			return (error);
		serial = 1;

		if (vap->va_size != VNOVAL &&
		    (vn_is_backing_file(vp) || vp->v_writeflags)) {
			error = vn_is_backing_file(vp) ? EBUSY : EDEADLK;
			vn_io_leave(&guard);
			return (error);
		}
	}
	cache_fpl_write_begin(vp);
	error = (vp->v_op->vop_setattr)(&a);
	cache_fpl_write_end(vp);
	if (serial)
		vn_io_leave(&guard);
	return (error);
#else
	cache_fpl_write_begin(vp);
	error = (vp->v_op->vop_setattr)(&a);
	cache_fpl_write_end(vp);
	return (error);
#endif
}

int
VOP_SETATTR(struct vnode *vp, struct vattr *vap, struct ucred *cred,
    struct proc *p)
{
	struct vop_namespace state;
	int error;

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error != 0)
		return error;
	error = vop_setattr(vp, vap, cred, p);
	vop_namespace_leave(&state);
	return error;
}

unsigned int
vn_pageio_mode(struct vnode *vp)
{
	const struct vops *vops = vp->v_op;
	const struct vnode_pageout_ops *ops;

	if (vp->v_type != VREG || vops->vop_pageio == NULL ||
	    vops->vop_pageprepare == NULL)
		return VNODE_PAGEIO_NONE;
	if (vops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL)
		return vops->vop_pagemap != NULL && vops->vop_pageout_ops == NULL ?
		    VNODE_PAGEIO_PHYSICAL : VNODE_PAGEIO_NONE;
	if (vops->vop_pageio_mode != VNODE_PAGEIO_LOGICAL)
		return VNODE_PAGEIO_NONE;
	ops = vops->vop_pageout_ops;
	if (ops == NULL || ops->vu_version != VNODE_PAGEOUT_OPS_VERSION ||
	    ops->vu_write == NULL || ops->vu_release == NULL ||
	    ((ops->vu_sync == NULL) != (ops->vu_discard == NULL)) ||
	    vops->vop_pagemap != NULL)
		return VNODE_PAGEIO_NONE;
#ifdef UPC
	/* Version 3 limits concurrent mount operations and dirty data. */
	if (vp->v_mount == NULL ||
	    READ_ONCE(vp->v_mount->mnt_writeback_domain) == NULL)
		return VNODE_PAGEIO_NONE;
#else
	return VNODE_PAGEIO_NONE;
#endif
	/* Logical writeback uses the cookie prepared for each object page. */
	return VNODE_PAGEIO_LOGICAL;
}

int
VOP_PAGEIO_CRED(struct vnode *vp, caddr_t data, off_t off, size_t len, int rw,
    int flags, struct ucred *cred)
{
	struct vop_pageio_args a;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (rw != UIO_READ || vn_pageio_mode(vp) == VNODE_PAGEIO_NONE)
		return (EOPNOTSUPP);
	if (vp->v_op->vop_pageio_mode == VNODE_PAGEIO_LOGICAL && cred == NULL)
		return EACCES;

	a.a_vp = vp;
	a.a_data = data;
	a.a_offset = off;
	a.a_len = len;
	a.a_rw = rw;
	a.a_flags = flags;
	a.a_cred = cred;
	a.a_pages = NULL;
	a.a_npages = a.a_accepted = 0;
	return ((vp->v_op->vop_pageio)(&a));
}

int
VOP_PAGEIO_PAGES_CRED(struct vnode *vp, struct vm_page **pages, int npages,
    off_t off, size_t len, int flags, struct ucred *cred, int *accepted)
{
	struct vop_pageio_args a;
	int error;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	*accepted = 0;
	/* Logical filesystems retain their credentialed linear-image path. */
	if (vn_pageio_mode(vp) != VNODE_PAGEIO_PHYSICAL)
		return EOPNOTSUPP;
	a.a_vp = vp;
	a.a_data = NULL;
	a.a_offset = off;
	a.a_len = len;
	a.a_rw = UIO_READ;
	a.a_flags = flags;
	a.a_cred = cred;
	a.a_pages = pages;
	a.a_npages = npages;
	a.a_accepted = 0;
	error = (vp->v_op->vop_pageio)(&a);
	*accepted = a.a_accepted;
	return error;
}

int
VOP_PAGEMAP(struct vnode *vp, struct uvm_pc_window *window)
{
	struct vop_pagemap_args a;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_PHYSICAL)
		return (EOPNOTSUPP);

	a.a_vp = vp;
	a.a_window = window;
	return ((vp->v_op->vop_pagemap)(&a));
}

int
VOP_PAGEPREPARE(struct vnode *vp, off_t off, size_t len, struct ucred *cred)
{
	struct vop_pageprepare_args a;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_PHYSICAL)
		return (EOPNOTSUPP);

	a.a_vp = vp;
	a.a_offset = off;
	a.a_len = len;
	a.a_cred = cred;
	a.a_cookie = NULL;
	return ((vp->v_op->vop_pageprepare)(&a));
}

/*
 * The caller holds the exclusive vnode lock but no busy page or object lock.
 */
int
VOP_PAGEPREPARE_RETAIN(struct vnode *vp, off_t off, size_t len,
    struct ucred *cred, struct vnode_pageprep *token)
{
	struct vop_pageprepare_args a;
	const struct vnode_pageout_ops *ops;
	int error;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	memset(token, 0, sizeof(*token));
	if (vn_pageio_mode(vp) != VNODE_PAGEIO_LOGICAL)
		return EOPNOTSUPP;
	if (cred == NULL || off < 0 || (off & PAGE_MASK) != 0 || len != PAGE_SIZE ||
	    (uint64_t)off > LLONG_MAX - len)
		return EINVAL;
	ops = vp->v_op->vop_pageout_ops;
	token->vpp_ops = ops;
	a.a_vp = vp;
	a.a_offset = off;
	a.a_len = len;
	a.a_cred = cred;
	a.a_cookie = &token->vpp_cookie;
	error = vp->v_op->vop_pageprepare(&a);
	if (error == EINPROGRESS)
		error = EIO;
	if (error == 0 && token->vpp_cookie == NULL)
		error = EIO;
	if (error != 0)
		vn_pageprep_release(token);
	return error;
}

/* Exactly one reference (clear before the no-sleep/no-reentry callback). */
void
vn_pageprep_release(struct vnode_pageprep *token)
{
	const struct vnode_pageout_ops *ops = token->vpp_ops;
	void *cookie = token->vpp_cookie;

	memset(token, 0, sizeof(*token));
	if (cookie != NULL) {
		KASSERT(ops != NULL && ops->vu_version == VNODE_PAGEOUT_OPS_VERSION);
		KASSERT(ops->vu_release != NULL);
		ops->vu_release(cookie);
	}
}

/*
 * PG_BUSY and the KVA mapping protect the destination through the read and
 * tail zeroing. The vnode pin keeps the saved read and unlock callbacks
 * valid. Only the pager supplies this kernel destination.
 */
int
VOP_READ_PAGER(struct vnode *vp, struct uio *uio, struct ucred *cred,
    const struct vn_lock_guard *guard)
{
	struct vop_read_args a;

	KASSERT(guard != NULL && guard->vg_vp == vp && guard->vg_acquired);
	KASSERT(guard->vg_ops == vp->v_op);
	KASSERT(guard->vg_ops->vop_flags & VOP_READ_PAGER_MPSAFE);
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(uio->uio_rw == UIO_READ && uio->uio_segflg == UIO_SYSSPACE);
	KASSERT(uio->uio_iovcnt == 1 && uio->uio_iov[0].iov_len ==
	    uio->uio_resid);

	memset(&a, 0, sizeof(a));
	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = IO_VMIO | IO_PAGER_READ;
	a.a_cred = cred;
	return guard->vg_ops->vop_read(&a);
}

/*
 * Namespace lookup holds the exclusive directory lock and uses private kernel
 * memory. It also protects mount policy across inode waits. Preserve
 * the caller's kernel lock. A blocking wait releases it in mi_switch().
 * Buffer submission handles provider fallback.
 */
int
VOP_READ_DIR(struct vnode *vp, struct uio *uio, int ioflag,
	struct ucred *cred)
{
#if defined(MULTIPROCESSOR) && defined(BIO_PROVIDER_ENABLED)
	struct vop_read_args a;
	const struct vops *ops;
	struct mount *mp;
	struct bio_provider *provider;
	int error;
#endif

#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held() &&
	    (vp->v_op->vop_flags & VOP_LOOKUP_MPSAFE)) {
		struct vop_read_args direct;

		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		memset(&direct, 0, sizeof(direct));
		direct.a_vp = vp;
		direct.a_uio = uio;
		direct.a_ioflag = ioflag;
		direct.a_cred = cred;
		return (vp->v_op->vop_read)(&direct);
	}
#endif
	KERNEL_ASSERT_LOCKED();
	KASSERT((ioflag & (IO_DIRREAD | IO_NODELOCKED)) ==
		(IO_DIRREAD | IO_NODELOCKED));
	KASSERT(uio->uio_rw == UIO_READ && uio->uio_segflg == UIO_SYSSPACE);
	KASSERT(uio->uio_iovcnt == 1 && uio->uio_offset >= 0);
	KASSERT(uio->uio_iov[0].iov_len == uio->uio_resid);
	KASSERT(vp->v_type == VDIR && VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

#if defined(MULTIPROCESSOR) && defined(BIO_PROVIDER_ENABLED)
	mp = vp->v_mount;
	if (!cold && panicstr == NULL && mp != NULL &&
	    vfs_mount_read_enter(mp, NULL)) {
		/*
		 * Sample the mounted binding only
		 * under its update reader.
		 */
		provider = mp->mnt_io_provider;
		ops = vp->v_op;
		if (vp->v_mount == mp && ops != NULL &&
			(ops->vop_flags & VOP_READ_DIR_MPSAFE) &&
			ops->vop_read != NULL && provider != NULL &&
			(provider->bp_caps & BIO_CAP_NOVFS) != 0 &&
			vn_lock_pin(vp) == 0) {
			memset(&a, 0, sizeof(a));
			a.a_vp = vp;
			a.a_uio = uio;
			a.a_ioflag = ioflag;
			a.a_cred = cred;
			error = ops->vop_read(&a);
			/*
			 * Drop the reference before the callback,
			 * vnode unlock or ancestor wait.
			 */
			vn_lock_unpin(vp);
			vfs_mount_read_leave(mp);
			return error;
		}
		vfs_mount_read_leave(mp);
	}
#endif

	/* On failure use the locked read and return its error. */
	return VOP_READ(vp, uio, ioflag & ~IO_DIRREAD, cred);
}

int
VOP_READ(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred)
{
#ifdef UPC
	return (vn_read_dispatch(vp, uio, ioflag, cred, NULL));
#else
	struct vop_read_args a;
	int error, held;

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = ioflag;
	a.a_cred = cred;

	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_op->vop_read == NULL)
		return (EOPNOTSUPP);
	held = vfs_kernel_enter();
	error = vp->v_op->vop_read(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
#endif
}

#ifdef UPC
/* User callbacks retain the whole-call I/O lock while taking user faults. */
int
vn_read_dispatch(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, struct vn_read_context *context)
{
	struct vop_read_args a;
	struct vn_io_guard guard;
	const struct vops *ops;
	int error, serial = 0, kernel = 0;

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = ioflag & ~IO_READ_CONTEXT;
	a.a_cred = cred;
	a.a_context = context;

	if (context != NULL) {
		KASSERT(context->rc_guard != NULL &&
		    context->rc_guard->ug_vp == vp &&
		    vn_io_held(vp));
		KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);
		ops = context->rc_guard->ug_ops;
		if (ops->vop_read == NULL)
			return EOPNOTSUPP;
		if (!uvm_pc_read_mpsafe() ||
		    !(ops->vop_flags & VOP_READ_MPSAFE))
			kernel = vfs_kernel_enter();
		a.a_ioflag |= IO_READ_CONTEXT;
		error = ops->vop_read(&a);
		goto out;
	}

	kernel = vfs_kernel_enter();
	ASSERT_VP_ISLOCKED(vp);
	if (vp->v_op->vop_read == NULL) {
		error = EOPNOTSUPP;
		goto out;
	}

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_NONE && !(ioflag & IO_BACKING_FILE) &&
	    !vn_is_backing_file(vp)) {
		if ((error = vn_io_read_enter(vp, 1, cred, 0, &guard)) != 0)
			goto out;
		serial = 1;
	}

	error = (vp->v_op->vop_read)(&a);
	if (serial)
		vn_io_leave(&guard);

out:
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

#endif

/*
 * Pager source is resident kernel memory. Neither user copy nor a UPC grant
 * is involved.
 */
int
VOP_WRITE_PAGER(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, const struct vn_lock_guard *guard)
{
	struct vop_write_args a;

	KASSERT(guard != NULL && guard->vg_vp == vp && guard->vg_acquired);
	KASSERT(guard->vg_ops == vp->v_op);
	KASSERT(guard->vg_ops->vop_flags & VOP_WRITE_PAGER_MPSAFE);
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vp->v_type == VREG && uio->uio_rw == UIO_WRITE);
	KASSERT(uio->uio_segflg == UIO_SYSSPACE && uio->uio_iovcnt == 1);
	KASSERT(uio->uio_iov->iov_len == uio->uio_resid);
	KASSERT((ioflag & ~IO_NOCACHE) == 0);

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = ioflag | IO_PAGER_WRITE | IO_VMIO | IO_NOLIMIT |
	    IO_WBERROR | IO_WBPROGRESS;
	a.a_cred = cred;
#ifdef UPC
	a.a_context = NULL;
#endif
	return (guard->vg_ops->vop_write)(&a);
}

int
VOP_WRITE(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
#ifdef UPC
	return (vn_write_dispatch(vp, uio, ioflag, cred, NULL));
#else
	struct vop_write_args a;
	int error, held;

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = ioflag;
	a.a_cred = cred;
	ASSERT_VP_ISLOCKED(vp);
	if (vp->v_op->vop_write == NULL)
		return (EOPNOTSUPP);
	held = vfs_kernel_enter();
	error = (vp->v_op->vop_write)(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
#endif
}

#ifdef UPC
/* Use the same write callback for user chunks and kernel-locked callers. */
int
vn_write_dispatch(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, struct vn_write_context *context)
{
	struct vop_write_args a;
	struct vn_io_guard guard;
	int error, serial = 0, locked = 0;

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = ioflag & ~IO_WRITE_CONTEXT;
	a.a_cred = cred;
	a.a_context = context;

	if (context != NULL) {
		KERNEL_ASSERT_UNLOCKED();
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		KASSERT(rw_write_held(&vp->v_iolock));
		KASSERT(vp->v_ioproc == curproc &&
		    (vp->v_writeflags & VN_IO_WRITE_ACTIVE));
		KASSERT(vp->v_op->vop_flags & VOP_WRITE_MPSAFE);
		KASSERT(uvm_pc_write_mpsafe());
		KASSERT((ioflag & (IO_APPEND | IO_BACKING_FILE |
		    IO_NODELOCKED)) == 0);
		KASSERT(context->wc_resident ==
		    ((ioflag & IO_WRITE_CHUNK) == 0));
		KASSERT(!(ioflag & IO_WRITE_CHUNK) || !(ioflag & IO_UNIT));
		KASSERT(!context->wc_resident || (context->wc_object == NULL &&
		    uio->uio_segflg == UIO_USERSPACE));
		KASSERT(uio->uio_segflg == UIO_USERSPACE ||
		    uio->uio_segflg == UIO_SYSSPACE);
		context->wc_retry = 0;
		a.a_ioflag |= IO_WRITE_CONTEXT;
		return ((vp->v_op->vop_write)(&a));
	}

#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
		KERNEL_LOCK();
		locked = 1;
	}
#endif
	ASSERT_VP_ISLOCKED(vp);
	if (vp->v_op->vop_write == NULL) {
		error = EOPNOTSUPP;
		goto out;
	}

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_NONE && (ioflag & IO_WRITE_CHUNK) &&
	    (vp->v_ioproc != curproc || !vp->v_writeflags)) {
		error = EINVAL;
		goto out;
	}

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_NONE) {
		if ((error = vn_io_enter(vp, VN_IO_ENTER_NODELOCKED |
		    ((ioflag & IO_BACKING_FILE) ? VN_IO_ENTER_BACKING : 0),
		    &guard)) != 0)
			goto out;
		serial = 1;
		if (!(ioflag & IO_BACKING_FILE) &&
		    (vn_is_backing_file(vp) ||
		    (vp->v_writeflags && !(ioflag & IO_WRITE_CHUNK)))) {
			error = vn_is_backing_file(vp) ? EBUSY : EDEADLK;
			goto out;
		}
	}

	if (serial && !(ioflag & (IO_WRITE_CHUNK | IO_BACKING_FILE)))
		error = vn_write_kernel(vp, uio, ioflag, cred);
	else
		error = (vp->v_op->vop_write)(&a);

out:
	if (serial)
		vn_io_leave(&guard);
	if (locked)
		KERNEL_UNLOCK();
	return (error);
}

int
VOP_WRITE_BEGIN(struct vnode *vp, struct uio *uio, int flags,
    struct ucred *cred, struct vn_write_state *state)
{
	struct vop_write_begin_args a;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vp->v_ioproc == curproc && vp->v_writeflags);

	if (vp->v_op->vop_write_begin == NULL)
		return (EOPNOTSUPP);

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_ioflag = flags;
	a.a_cred = cred;
	a.a_state = state;
	return (vp->v_op->vop_write_begin(&a));
}

int
VOP_WRITE_END(struct vnode *vp, struct uio *uio, struct ucred *cred,
    struct vn_write_state *state, int error)
{
	struct vop_write_end_args a;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vp->v_ioproc == curproc && vp->v_writeflags);

	if (vp->v_op->vop_write_end == NULL)
		return (EOPNOTSUPP);

	a.a_vp = vp;
	a.a_uio = uio;
	a.a_cred = cred;
	a.a_state = state;
	a.a_error = error;
	return (vp->v_op->vop_write_end(&a));
}
#endif

int
VOP_IOCTL(struct vnode *vp, u_long command, void *data, int fflag, 
    struct ucred *cred, struct proc *p)
{
	struct vop_ioctl_args a;
	a.a_vp = vp;
	a.a_command = command;
	a.a_data = data;
	a.a_fflag = fflag;
	a.a_cred = cred;
	a.a_p = p;

	KASSERT(p == curproc);
	if (vp->v_op->vop_ioctl == NULL)
		return (EOPNOTSUPP);

	return ((vp->v_op->vop_ioctl)(&a));
}

int
VOP_KQFILTER(struct vnode *vp, int fflag, struct knote *kn)
{
	struct vop_kqfilter_args a;
	a.a_vp = vp;
	a.a_fflag = fflag;
	a.a_kn = kn;

	if (vp->v_op->vop_kqfilter == NULL)
		return (EOPNOTSUPP);

	return ((vp->v_op->vop_kqfilter)(&a));
}

int
VOP_REVOKE(struct vnode *vp, int flags)
{
	struct vop_revoke_args a;
	a.a_vp = vp;
	a.a_flags = flags;

	if (vp->v_op->vop_revoke == NULL)
		return (EOPNOTSUPP);

	return ((vp->v_op->vop_revoke)(&a));
}

/*
 * The caller holds a reference and the exclusive vnode lock. Retained identity
 * covers a nested sync. Other callers take a pin through the callback. A
 * successful capability check allows the mount try without waiting for an
 * update. The caller releases only a pin this function actually took.
 */
static int
vop_fsync_enter(struct vnode *vp, const struct vops *ops, int waitfor,
    int *pinned)
{
	int admitted = 0, protected = 0;

	*pinned = 0;
	if (cold || panicstr != NULL || ops == NULL || ops->vop_islocked == NULL ||
	    VOP_ISLOCKED(vp) != LK_EXCLUSIVE)
		return (0);
#ifdef UPC
	protected = vn_identity_held(vp);
#endif
	if (!protected)
		vnode_interlock_enter(vp);
	if ((READ_ONCE(vp->v_lflag) & (VXLOCK | VRECLAIM)) != 0 ||
	    READ_ONCE(vp->v_inactcount) != 0 || READ_ONCE(vp->v_usecount) == 0 ||
	    (!protected && vp->v_lockcount == UINT_MAX) || vp->v_op != ops)
		goto out;
	if ((ops->vop_flags & VOP_FSYNC_MPSAFE) != 0 &&
	    (vp->v_type == VREG || vp->v_type == VDIR || vp->v_type == VLNK))
		admitted = 1;
	else if (waitfor == MNT_LAZY && vp->v_type == VREG &&
	    (ops->vop_flags & VOP_FSYNC_LAZY_MPSAFE) != 0)
		admitted = 1;
	if (admitted && !protected) {
		vp->v_lockcount++;
		*pinned = 1;
	}
out:
	if (!protected)
		mtx_leave(&vp->v_interlock);
	return (admitted);
}

/*
 * Retained identity or the explicit pin keeps this vnode's mount binding.
 */
static struct mount *
vop_fsync_mount(struct vnode *vp, const struct vops *ops)
{
	struct mount *mp;
	int protected = 0;

#ifdef UPC
	protected = vn_identity_held(vp);
#endif
	if (!protected) {
		vnode_interlock_enter(vp);
		KASSERT(vp->v_lockcount != 0);
	}
	mp = vp->v_op == ops ? vp->v_mount : NULL;
	if (!protected)
		mtx_leave(&vp->v_interlock);
	if (mp == NULL || !vfs_mount_read_enter(mp, NULL))
		return (NULL);
	return (mp);
}

static int
vop_fsync_dispatch(struct vnode *vp, struct ucred *cred, int waitfor,
    struct proc *p, int flags, const struct vget_state *state)
{
	const struct vops *ops = state != NULL ? state->vg_ops : READ_ONCE(vp->v_op);
	struct mount *mp = NULL;
	struct vop_fsync_args a;
	int admitted = 0, error, held = 0, pinned = 0, supported;
	int retained = state != NULL && state->vg_retained;

	a.a_vp = vp;
	a.a_cred = cred;
	a.a_waitfor = waitfor;
	a.a_p = p;
	a.a_flags = flags;

	KASSERT(p == curproc);
	ASSERT_VP_ISLOCKED(vp);
	if (state != NULL) {
		KASSERT(state->vg_ref && state->vg_locked);
		KASSERT(state->vg_ops == vp->v_op);
	}
	if (ops == NULL || ops->vop_fsync == NULL)
		return (EOPNOTSUPP);
	if (retained) {
		/* Keep the vnode pinned until the unlock callback returns. */
		KASSERT(state->vg_pin && waitfor == MNT_LAZY);
		KASSERT(vp->v_type == VREG &&
		    (ops->vop_flags & VOP_FSYNC_LAZY_MPSAFE));
		KERNEL_ASSERT_UNLOCKED();
		supported = 1;
	} else
		supported = vop_fsync_enter(vp, ops, waitfor, &pinned);
	if (supported) {
		mp = vop_fsync_mount(vp, ops);
		admitted = mp != NULL;
	}
	if (!admitted && pinned) {
		vn_lock_unpin(vp);
		pinned = 0;
	}
	if (admitted) {
		a.a_flags |= VFSYNC_ADMITTED;
	} else {
		held = vfs_kernel_enter();
		/*
		 * Null lock operations cannot preserve a vector across that
		 * wait.
		 */
		ops = vp->v_op;
		if (ops == NULL || ops->vop_fsync == NULL) {
			if (held)
				KERNEL_UNLOCK();
			return (EOPNOTSUPP);
		}
	}
	error = (ops->vop_fsync)(&a);
	if (error == 0 && (flags & VFSYNC_OBSERVE) == 0)
		error = vbioerror(vp);
	if (held)
		KERNEL_UNLOCK();
	if (pinned)
		vn_lock_unpin(vp);
	if (mp != NULL)
		vfs_mount_read_leave(mp);
	return (error);
}

/* The caller keeps its preparation pin until the vnode is unlocked. */
int
VOP_FSYNC_PREPARED(struct vnode *vp, struct ucred *cred, struct proc *p,
    const struct vget_state *state)
{
	KASSERT(state != NULL);
	return (vop_fsync_dispatch(vp, cred, MNT_LAZY, p, 0, state));
}

/*
 * Kernel callers without a file or map cursor still get the saved vnode error.
 */
int
VOP_FSYNC(struct vnode *vp, struct ucred *cred, int waitfor, struct proc *p)
{
	return (vop_fsync_dispatch(vp, cred, waitfor, p, 0, NULL));
}

/*
 * After the filesystem barrier the caller checks its file or map error cursor.
 */
int
VOP_FSYNC_OBSERVE(struct vnode *vp, struct ucred *cred, int waitfor,
    struct proc *p)
{
	return (vop_fsync_dispatch(vp, cred, waitfor, p, VFSYNC_OBSERVE, NULL));
}

int
VOP_REMOVE(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	int error;
	struct vop_namespace state;
	struct vop_remove_args a;
	a.a_dvp = dvp;
        a.a_vp = vp;
	a.a_cnp = cnp;

	ASSERT_VP_ISLOCKED(dvp);
	ASSERT_VP_ISLOCKED(vp);

	error = vop_namespace_enter(dvp, VOP_NAMESPACE_MPSAFE, &state);
	if (error == 0) {
		cache_fpl_write_begin(dvp);
		cache_fpl_write_begin(vp);
		error = (state.ns_ops->vop_remove)(&a);
		cache_fpl_write_end(vp);
		cache_fpl_write_end(dvp);
	} else
		VOP_ABORTOP(dvp, cnp);

	if (dvp == vp)
		vrele(vp);
	else
		vput(vp);
	vput(dvp);

	vop_namespace_leave(&state);
	return error;
}

int
VOP_LINK(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	struct vop_link_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vp = vp;
	a.a_cnp = cnp;

	ASSERT_VP_ISLOCKED(dvp);

	if (dvp->v_op->vop_link == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(dvp, VOP_NAMESPACE_MPSAFE, &state);
	if (error != 0) {
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return error;
	}
	error = (state.ns_ops->vop_link)(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_RENAME(struct vnode *fdvp, struct vnode *fvp, 
    struct componentname *fcnp, struct vnode *tdvp, struct vnode *tvp, 
    struct componentname *tcnp)
{
	struct vop_rename_args a;
	struct vop_namespace state;
	int error;
	a.a_fdvp = fdvp;
	a.a_fvp = fvp;
	a.a_fcnp = fcnp;
	a.a_tdvp = tdvp;
	a.a_tvp = tvp;
	a.a_tcnp = tcnp;

	ASSERT_VP_ISLOCKED(tdvp);

	/* Select the mount while the destination inode is locked. */
	error = vop_namespace_enter(tdvp, VOP_NAMESPACE_MPSAFE, &state);
	if (error == 0) {
		if (fdvp->v_mount != tdvp->v_mount)
			error = EXDEV;
		else {
			state.ns_ops = fdvp->v_op;
			if (state.ns_ops->vop_rename == NULL)
				error = EOPNOTSUPP;
		}
	}
	if (error != 0) {
		VOP_ABORTOP(tdvp, tcnp);
		if (tdvp == tvp)
			vrele(tdvp);
		else
			vput(tdvp);
		if (tvp != NULL)
			vput(tvp);
		VOP_ABORTOP(fdvp, fcnp);
		vrele(fdvp);
		vrele(fvp);
		vop_namespace_leave(&state);
		return error;
	}
	/*
	 * A request can already hold a policy reference when an update
	 * closes the gate. The rename must not wait for a second one.
	 */
	a.a_ns_mount = state.ns_lifetime;
	if (a.a_ns_mount == NULL && curproc->p_vfs_admitted == tdvp->v_mount)
		a.a_ns_mount = curproc->p_vfs_admitted;
	/*
	 * Keep the cache transaction's vnodes after the callback consumes them.
	 */
	vref(fdvp);
	vref(tdvp);
	vref(fvp);
	if (tvp != NULL)
		vref(tvp);
	cache_fpl_write_begin(fdvp);
	cache_fpl_write_begin(tdvp);
	cache_fpl_write_begin(fvp);
	if (tvp != NULL)
		cache_fpl_write_begin(tvp);
	a.a_purge = 1;
	error = (state.ns_ops->vop_rename)(&a);
	if (a.a_purge)
		cache_purge_rename(fdvp, tdvp, fvp);
	if (tvp != NULL) {
		cache_fpl_write_end(tvp);
		vrele(tvp);
	}
	cache_fpl_write_end(fvp);
	cache_fpl_write_end(tdvp);
	cache_fpl_write_end(fdvp);
	vrele(fvp);
	vrele(tdvp);
	vrele(fdvp);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_MKDIR(struct vnode *dvp, struct vnode **vpp, 
    struct componentname *cnp, struct vattr *vap)
{
	struct vop_mkdir_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;
	a.a_vap = vap;

	ASSERT_VP_ISLOCKED(dvp);

	if (dvp->v_op->vop_mkdir == NULL)
		return (EOPNOTSUPP);

	error = vop_create_enter(dvp, vpp, cnp, &state, 1);
	if (error != 0)
		return error;
	error = (state.ns_ops->vop_mkdir)(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_RMDIR(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	struct vop_rmdir_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vp = vp;
	a.a_cnp = cnp;

	ASSERT_VP_ISLOCKED(dvp);
	ASSERT_VP_ISLOCKED(vp);

	KASSERT(dvp != vp);

	if (dvp->v_op->vop_rmdir == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(dvp, VOP_NAMESPACE_MPSAFE, &state);
	if (error != 0) {
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		vput(vp);
		return error;
	}
	vref(dvp);
	vref(vp);
	cache_fpl_write_begin(dvp);
	cache_fpl_write_begin(vp);
	error = (state.ns_ops->vop_rmdir)(&a);
	cache_fpl_write_end(vp);
	cache_fpl_write_end(dvp);
	vrele(vp);
	vrele(dvp);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_SYMLINK(struct vnode *dvp, struct vnode **vpp, 
    struct componentname *cnp, struct vattr *vap, char *target)
{
	struct vop_symlink_args a;
	struct vop_namespace state;
	int error;
	a.a_dvp = dvp;
	a.a_vpp = vpp;
	a.a_cnp = cnp;
	a.a_vap = vap;
	a.a_target = target;

	ASSERT_VP_ISLOCKED(dvp);

	if (dvp->v_op->vop_symlink == NULL)
		return (EOPNOTSUPP);

	error = vop_create_enter(dvp, vpp, cnp, &state, 1);
	if (error != 0)
		return error;
	error = (state.ns_ops->vop_symlink)(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_READDIR(struct vnode *vp, struct uio *uio, struct ucred *cred, 
    int *eofflag)
{
	struct vop_readdir_args a;
	struct vop_namespace state;
	int error;
	a.a_vp = vp;
	a.a_uio = uio;
	a.a_cred = cred;
	a.a_eofflag = eofflag;

	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_type != VDIR)
		return (ENOTDIR);

	if (vp->v_op->vop_readdir == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error != 0)
		return error;
	error = state.ns_ops->vop_readdir(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_READLINK(struct vnode *vp, struct uio *uio, struct ucred *cred)
{
	struct vop_readlink_args a;
	struct vop_namespace state;
	int error;
	a.a_vp = vp;
	a.a_uio = uio;
	a.a_cred = cred;

	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_op->vop_readlink == NULL)
		return (EOPNOTSUPP);

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error != 0)
		return error;
	error = state.ns_ops->vop_readlink(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_ABORTOP(struct vnode *dvp, struct componentname *cnp)
{
	struct vop_abortop_args a;
	int error, held = 0;
	a.a_dvp = dvp;
	a.a_cnp = cnp;

	if (dvp->v_op->vop_abortop == NULL)
		return (EOPNOTSUPP);

	if (!(dvp->v_op->vop_flags & VOP_NAMESPACE_MPSAFE))
		held = vfs_kernel_enter();
	error = (dvp->v_op->vop_abortop)(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

int
VOP_INACTIVE(struct vnode *vp, struct proc *p)
{
	struct vop_inactive_args a;
	struct vop_retirement state;
#ifdef UPC
	struct vn_io_guard guard;
#endif
	int error;

	a.a_vp = vp;
	a.a_p = p;
	KASSERT(p == curproc);
	ASSERT_VP_ISLOCKED(vp);
#ifdef UPC
	/* Inactive can truncate before its callback unlocks the vnode. */
	if ((error = vn_io_enter(vp, 1, &guard)) != 0) {
		VOP_UNLOCK(vp);
		return error;
	}
#endif
	vop_retirement_enter(vp, VOP_INACTIVE_MPSAFE, &state);
	if (state.vr_ops->vop_inactive == NULL)
		error = EOPNOTSUPP;
	else
		error = (state.vr_ops->vop_inactive)(&a);
	vop_retirement_leave(&state);
#ifdef UPC
	vn_io_leave(&guard);
#endif
	return error;
}

int
VOP_RECLAIM(struct vnode *vp, struct proc *p)
{
	struct vop_reclaim_args a;
	struct vop_retirement state;
	int error;

	a.a_vp = vp;
	a.a_p = p;
	KASSERT(p == curproc);
	KASSERT((vp->v_lflag & VXLOCK) != 0);
	vop_retirement_enter(vp, VOP_RECLAIM_MPSAFE, &state);
	if (state.vr_ops->vop_reclaim == NULL)
		error = EOPNOTSUPP;
	else
		error = (state.vr_ops->vop_reclaim)(&a);
	vop_retirement_leave(&state);
	return error;
}

int
VOP_LOCK(struct vnode *vp, int flags)
{
	struct vop_lock_args a;
	int error, held = 0;
	a.a_vp = vp;
	a.a_flags = flags;

	MUTEX_ASSERT_UNLOCKED(&vnode_mtx);
	MUTEX_ASSERT_UNLOCKED(&vp->v_interlock);

	if (vp->v_op->vop_lock == NULL)
		return (EOPNOTSUPP);

	if (!(vp->v_op->vop_flags & VOP_LOCK_MPSAFE))
		held = vfs_kernel_enter();
	error = (vp->v_op->vop_lock)(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

int
VOP_UNLOCK(struct vnode *vp)
{
	struct vop_unlock_args a;
	const struct vops *ops;
	int error, held = 0, pinned = 0;

	a.a_vp = vp;
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
#ifdef UPC
		if (vn_identity_held(vp)) {
			ops = vp->v_op;
			if (!(ops->vop_flags & VOP_LOCK_MPSAFE))
				held = vfs_kernel_enter();
			goto dispatch;
		}
#endif
		/*
		 * The held inode lock allows this operation to finish after
		 * reclaim starts.
		 */
		vnode_interlock_enter(vp);
		ops = vp->v_op;
		if (ops->vop_flags & VOP_LOCK_MPSAFE) {
			KASSERT(vp->v_lockcount != UINT_MAX);
			vp->v_lockcount++;
			pinned = 1;
		}
		mtx_leave(&vp->v_interlock);
		if (!pinned)
			held = vfs_kernel_enter();
	}
#endif
#if defined(UPC) && defined(MULTIPROCESSOR)
dispatch:
#endif
	ops = vp->v_op;
	error = ops->vop_unlock == NULL ? EOPNOTSUPP :
	    (ops->vop_unlock)(&a);
	if (pinned)
		vn_lock_unpin(vp);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

int
VOP_BMAP(struct vnode *vp, daddr_t bn, struct vnode **vpp, 
    daddr_t *bnp, int *runp)
{
	struct vop_bmap_args a;
	a.a_vp = vp;
	a.a_bn = bn;
	a.a_vpp = vpp;
	a.a_bnp = bnp;
	a.a_runp = runp;

	ASSERT_VP_ISLOCKED(vp);

	if (vp->v_op->vop_bmap == NULL)
		return (EOPNOTSUPP);

	return ((vp->v_op->vop_bmap)(&a));
}

#if defined(DEBUG) || defined(DIAGNOSTIC) || defined(VFSLCKDEBUG)
int
VOP_PRINT(struct vnode *vp)
{
	struct vop_print_args a;
	struct vop_query state;
	int error, held;

	a.a_vp = vp;
	if ((error = vop_query_enter(vp, &state)) != 0)
		return error;
	held = vfs_kernel_enter();
	if (state.vq_ops->vop_print == NULL)
		error = EOPNOTSUPP;
	else
		error = (state.vq_ops->vop_print)(&a);
	if (held)
		KERNEL_UNLOCK();
	vop_query_leave(vp, &state);
	return error;
}
#endif

/*
 * pathconf runs without the kernel lock. The filesystem lock protects private
 * vnode data. Null-lock callbacks return only constants. Protect mutable
 * mount fields separately or read them atomically.
 */
int
VOP_PATHCONF(struct vnode *vp, int name, register_t *retval)
{
	struct vop_pathconf_args a;
	struct vop_namespace state;
	int error;

	/*
	 * Handle names that are constant across filesystem
	 */
	switch (name) {
	case _PC_PATH_MAX:
		*retval = PATH_MAX;
		return (0);
	case _PC_PIPE_BUF:
		*retval = PIPE_BUF;
		return (0);
	case _PC_ASYNC_IO:
	case _PC_PRIO_IO:
	case _PC_SYNC_IO:
		*retval = 0;
		return (0);

	}

	a.a_vp = vp;
	a.a_name = name;
	a.a_retval = retval;

	ASSERT_VP_ISLOCKED(vp);

	error = vop_namespace_enter(vp, VOP_METADATA_MPSAFE, &state);
	if (error)
		return error;
	if (state.ns_ops->vop_pathconf == NULL)
		error = EOPNOTSUPP;
	else
		error = state.ns_ops->vop_pathconf(&a);
	vop_namespace_leave(&state);
	return error;
}

int
VOP_ADVLOCK(struct vnode *vp, void *id, int op, struct flock *fl, int flags)
{
	struct vop_advlock_args a;
	int error, held;
	a.a_vp = vp;
	a.a_id = id;
	a.a_op = op;
	a.a_fl = fl;
	a.a_flags = flags;

	held = vfs_kernel_enter();
	if (vp->v_op->vop_advlock == NULL)
		error = EOPNOTSUPP;
	else
		error = vp->v_op->vop_advlock(&a);
	if (held)
		KERNEL_UNLOCK();
	return error;
}

int
VOP_STRATEGY(struct vnode *vp, struct buf *bp)
{
	struct vop_strategy_args a;
	a.a_vp = vp;
	a.a_bp = bp;

	if (vp->v_op->vop_strategy == NULL)
		return (EOPNOTSUPP);

	return ((vp->v_op->vop_strategy)(&a));
}

int
VOP_BWRITE(struct buf *bp)
{
	struct vop_bwrite_args a;
	a.a_bp = bp;

	if (bp->b_vp->v_op->vop_bwrite == NULL)
		return (EOPNOTSUPP);

	return ((bp->b_vp->v_op->vop_bwrite)(&a));
}
