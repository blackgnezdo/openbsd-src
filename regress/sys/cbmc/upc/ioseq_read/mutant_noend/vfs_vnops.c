/*	$OpenBSD: vfs_vnops.c,v 1.128 2026/06/12 12:20:25 kirill Exp $	*/
/*	$NetBSD: vfs_vnops.c,v 1.20 1996/02/04 02:18:41 christos Exp $	*/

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
 *	@(#)vfs_vnops.c	8.5 (Berkeley) 12/8/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/resourcevar.h>
#include <sys/signalvar.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/vnode.h>
#include <sys/ioctl.h>
#include <sys/tty.h>
#include <sys/specdev.h>
#include <sys/unistd.h>

#include <machine/atomic.h>

#include <uvm/uvm_extern.h>
#include <uvm/uvm_object.h>
#include <uvm/uvm_pager.h>
#include <uvm/uvm_vnode.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <sys/device.h>
#include <sys/percpu.h>
#include <uvm/uvm_pc_io.h>
#endif

int vn_read(struct file *, struct uio *, int);
int vn_write(struct file *, struct uio *, int);
int vn_kqfilter(struct file *, struct knote *);
int vn_closefile(struct file *, struct proc *);
int vn_seek(struct file *, off_t *, int, struct proc *);

struct vn_fsync_state {
	struct mount *vf_mount;
	struct mount *vf_identity_mount;
	const struct vops *vf_ops;
	u_int vf_id;
};

static int vn_fsync_begin(struct vnode *, struct vn_fsync_state *);
static int vn_fsync_valid(struct vnode *, const struct vn_fsync_state *);
static int vn_fsync_end(struct vn_fsync_state *, int);
static int vn_stat_convert(enum vtype, const struct vattr *, struct stat *);
static int vn_lock_common(struct vnode *, int, int, struct vn_lock_guard *);

#ifdef UPC
static int vn_io_user(struct vnode *, struct uio *, int, struct ucred *, int,
    int *);
static int vn_write_async(struct vnode *);
static struct vn_io_guard *vn_io_read_guard(struct vnode *);
static int vn_reader_register(struct vnode *, struct vn_io_guard *);
static void vn_reader_unregister(struct vn_io_guard *);
static int vn_io_anyheld(void);
static int vn_io_lock(struct vnode *, int, int, int, struct ucred *,
    struct vn_io_guard *);
#endif

const struct fileops vnops = {
	.fo_read	= vn_read,
	.fo_write	= vn_write,
	.fo_ioctl	= vn_ioctl,
	.fo_kqfilter	= vn_kqfilter,
	.fo_stat	= vn_statfile,
	.fo_close	= vn_closefile,
	.fo_seek	= vn_seek,
};

/*
 * Common code for vnode open operations.
 * Check permissions, and call the VOP_OPEN or VOP_CREATE routine.
 */
int
vn_open(struct nameidata *ndp, int fmode, int cmode)
{
	struct vnode *vp;
	int waitmount = ndp->ni_cnd.cn_flags & CN_MOUNTWAIT;
	struct proc *p = ndp->ni_cnd.cn_proc;
	struct ucred *cred = p->p_ucred;
	struct vattr va;
	struct cloneinfo *cip;
	int error;
#ifdef UPC
	struct vn_io_guard ioguard = { 0 };
#endif

	/*
	 * The only valid flags to pass in here from NDINIT are
	 * KERNELPATH, BYPASSUNVEIL or CN_MOUNTWAIT. This function overrides the
	 * nameiop based on the fmode and cmode flags, so validate that
	 * our caller has not set other flags or operations in the nameidata
	 * structure.
	 */
	KASSERT((ndp->ni_cnd.cn_flags & ~(KERNELPATH | BYPASSUNVEIL |
	    CN_MOUNTWAIT)) == 0);
	KASSERT(ndp->ni_cnd.cn_nameiop == 0);

        if ((fmode & (FREAD|FWRITE)) == 0)
		return (EINVAL);
	if ((fmode & (O_TRUNC | FWRITE)) == O_TRUNC)
		return (EINVAL);
	if ((fmode & (O_CREAT | O_DIRECTORY)) == (O_CREAT | O_DIRECTORY))
		return (EINVAL);
	if (fmode & O_CREAT) {
		ndp->ni_cnd.cn_nameiop = CREATE;
		ndp->ni_cnd.cn_flags |= LOCKPARENT | LOCKLEAF;
		if ((fmode & O_EXCL) == 0 && (fmode & O_NOFOLLOW) == 0)
			ndp->ni_cnd.cn_flags |= FOLLOW;
		if ((error = namei(ndp)) != 0)
			return (error);

		if (ndp->ni_vp == NULL) {
			vattr_null(&va);
			va.va_type = VREG;
			va.va_mode = cmode;
			if (fmode & O_EXCL)
				va.va_vaflags |= VA_EXCLUSIVE;
			ndp->ni_cnd.cn_flags |= waitmount;
			error = VOP_CREATE(ndp->ni_dvp, &ndp->ni_vp,
					   &ndp->ni_cnd, &va);
			if (error == EAGAIN &&
			    (ndp->ni_cnd.cn_flags & CN_CREATEWAIT)) {
				vfs_create_wait(ndp->ni_dvp);
				return error;
			}
			vput(ndp->ni_dvp);
			if (error)
				return (error);
			fmode &= ~O_TRUNC;
			vp = ndp->ni_vp;
		} else {
			VOP_ABORTOP(ndp->ni_dvp, &ndp->ni_cnd);
			if (ndp->ni_dvp == ndp->ni_vp)
				vrele(ndp->ni_dvp);
			else
				vput(ndp->ni_dvp);
			ndp->ni_dvp = NULL;
			vp = ndp->ni_vp;
			if (fmode & O_EXCL) {
				error = EEXIST;
				goto bad;
			}
			if (vp->v_type == VDIR) {
				error = EISDIR;
				goto bad;
			}
			fmode &= ~O_CREAT;
		}
	} else {
		ndp->ni_cnd.cn_nameiop = LOOKUP;
		ndp->ni_cnd.cn_flags |= ((fmode & O_NOFOLLOW) ? NOFOLLOW : FOLLOW) | LOCKLEAF;
		if ((error = namei(ndp)) != 0)
			return (error);
		vp = ndp->ni_vp;
	}
#ifdef UPC
	if ((fmode & O_TRUNC) &&
	    (error = vn_io_enter(vp, 1, &ioguard)) != 0)
		goto bad;
#endif
	if (vp->v_type == VSOCK) {
		error = EOPNOTSUPP;
		goto bad;
	}
	if (vp->v_type == VLNK) {
		error = ELOOP;
		goto bad;
	}
	if ((fmode & O_DIRECTORY) && vp->v_type != VDIR) {
		error = ENOTDIR;
		goto bad;
	}
	if ((fmode & O_CREAT) == 0) {
		if (fmode & FREAD) {
			if ((error = VOP_ACCESS(vp, VREAD, cred, p)) != 0)
				goto bad;
		}
		if (fmode & FWRITE) {
			if (vp->v_type == VDIR) {
				error = EISDIR;
				goto bad;
			}
			if ((error = vn_writechk(vp)) != 0 ||
			    (error = VOP_ACCESS(vp, VWRITE, cred, p)) != 0)
				goto bad;
		}
	}
	if ((fmode & O_TRUNC) && vp->v_type == VREG) {
		vattr_null(&va);
		va.va_size = 0;
		if ((error = VOP_SETATTR(vp, &va, cred, p)) != 0)
			goto bad;
	}
	if ((error = VOP_OPEN(vp, fmode, cred, p)) != 0)
		goto bad;

#ifdef UPC
	vn_io_leave(&ioguard);
#endif

	if (vp->v_flag & VCLONED) {
		cip = (struct cloneinfo *)vp->v_data;

		vp->v_flag &= ~VCLONED;

		ndp->ni_vp = cip->ci_vp;	/* return cloned vnode */
		vp->v_data = cip->ci_data;	/* restore v_data */
		VOP_UNLOCK(vp);			/* keep a reference */
		vp = ndp->ni_vp;		/* for the increment below */

		free(cip, M_TEMP, sizeof(*cip));
	}

	if (fmode & FWRITE)
		vwritecount_inc(vp);
	return (0);
bad:
#ifdef UPC
	vn_io_leave(&ioguard);
#endif
	vput(vp);
	return (error);
}

/*
 * Check for write permissions on the specified vnode.
 * Prototype text segments cannot be written.
 */
int
vn_writechk(struct vnode *vp)
{
	int error = 0, held;

	/*
	 * Disallow write attempts on read-only file systems;
	 * unless the file is a socket or a block or character
	 * device resident on the file system.
	 */
	if (vp->v_mount && (vp->v_mount->mnt_flag & MNT_RDONLY)) {
		switch (vp->v_type) {
		case VREG:
		case VDIR:
		case VLNK:
			return (EROFS);
		case VNON:
		case VCHR:
		case VSOCK:
		case VFIFO:
		case VBAD:
		case VBLK:
			break;
		}
	}
	/*
	 * If there's shared text associated with
	 * the vnode, try to free it up once.  If
	 * we fail, we can't allow writing.
	 */
	if (READ_ONCE(vp->v_exec_refs) == 0 &&
	    (READ_ONCE(vp->v_flag) & VTEXT) == 0)
		return 0;
	/*
	 * The inode lock excludes the first exec reference. Take the kernel
	 * lock to detach shared text.
	 */
	held = vfs_kernel_enter();
	if (vp->v_exec_refs != 0 ||
	    ((vp->v_flag & VTEXT) && !uvm_vnp_uncache(vp)))
		error = ETXTBSY;
	if (held)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Check whether a write operation would exceed the file size rlimit
 * for the process, if one should be applied for this operation.
 * If a partial write should take place, the uio is adjusted and the
 * amount by which the request would have exceeded the limit is returned
 * via the 'overrun' argument.
 */
int
vn_fsizechk(struct vnode *vp, struct uio *uio, int ioflag, ssize_t *overrun)
{
	struct proc *p = uio->uio_procp;

	*overrun = 0;
	if (vp->v_type == VREG && p != NULL && !(ioflag & IO_NOLIMIT)) {
		rlim_t limit = lim_cur_proc(p, RLIMIT_FSIZE);

		/* if already at or over the limit, send the signal and fail */
		if (uio->uio_offset >= limit) {
			psignal(p, SIGXFSZ);
			return (EFBIG);
		}

		/* otherwise, clamp the write to stay under the limit */
		if (uio->uio_resid > limit - uio->uio_offset) {
			*overrun = uio->uio_resid - (limit - uio->uio_offset);
			uio->uio_resid = limit - uio->uio_offset;
		}
	}

	return (0);
}

/*
 * Exec preparation and vnode-backed vmcmds hold an executable-image reference
 * in addition to the caller's vnode reference. The kernel lock protects the
 * count and VTEXT. The vnode lock serializes the first reference with open
 * for writing. Drop it before argument faults, interpreter lookup or
 * attaching VM.
 */
int
vn_exec_hold(struct vnode *vp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (vp->v_type != VREG)
		return EACCES;
	if (vp->v_writecount != 0)
		return ETXTBSY;
	if (vp->v_exec_refs == UINT_MAX)
		return EAGAIN;

	vp->v_exec_refs++;
	return 0;
}

void
vn_exec_ref(struct vnode *vp)
{
	KERNEL_ASSERT_LOCKED();
	KASSERT(vp->v_exec_refs != 0 && vp->v_exec_refs != UINT_MAX);
	vp->v_exec_refs++;
}

void
vn_exec_mapped(struct vnode *vp)
{
#ifdef UPC
	struct uvm_vnode *uvn = vnode_uvm(vp);
#endif

	KERNEL_ASSERT_LOCKED();
	KASSERT(vp->v_exec_refs != 0);
	/* A script or failed preparation must not mark unrelated mmap refs. */
#ifdef UPC
	KASSERT(uvn != NULL);
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	vp->v_flag |= VTEXT;
	uvm_vnp_settext(uvn, 1);
	rw_exit(uvn->u_obj.vmobjlock);
#else
	vp->v_flag |= VTEXT;
#endif
}

void
vn_exec_rele(struct vnode *vp)
{
	struct uvm_vnode *uvn;

	KERNEL_ASSERT_LOCKED();
	KASSERT(vp->v_exec_refs != 0);

	if (--vp->v_exec_refs != 0)
		return;

	uvn = vnode_uvm(vp);
	if (uvn == NULL) {
		vp->v_flag &= ~VTEXT;
		return;
	}

	/* The last preparation may fail without ever creating a mapping. */
#ifdef UPC
	rw_enter(uvn->u_obj.vmobjlock, RW_WRITE);
	if (uvn->u_obj.uo_refs == 0) {
		vp->v_flag &= ~VTEXT;
		uvm_vnp_settext(uvn, 0);
	}
#else
	rw_enter(uvn->u_obj.vmobjlock, RW_READ);
	if (uvn->u_obj.uo_refs == 0)
		vp->v_flag &= ~VTEXT;
#endif
	rw_exit(uvn->u_obj.vmobjlock);
}

/*
 * Vnode close call
 */
/* Writer accounting is complete. Preserve the original VOP_CLOSE flags. */
static int
vn_close_vnode(struct vnode *vp, int flags, struct ucred *cred, struct proc *p)
{
	int error;

	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error != 0) {
		vrele(vp);
		return error;
	}
	error = VOP_CLOSE(vp, flags, cred, p);
	vput(vp);
	return (error);
}

int
vn_close(struct vnode *vp, int flags, struct ucred *cred, struct proc *p)
{
	if (flags & FWRITE)
		vwritecount_dec(vp);
	return vn_close_vnode(vp, flags, cred, p);
}

/*
 * Package up an I/O request on a vnode into a uio and do it.
 */
int
vn_rdwr(enum uio_rw rw, struct vnode *vp, caddr_t base, int len, off_t offset,
    enum uio_seg segflg, int ioflg, struct ucred *cred, size_t *aresid,
    struct proc *p)
{
	struct uio auio;
	struct iovec aiov;
	struct vn_fsync_state state = { 0 };
	const struct vops *ops;
	int error;

	if (len < 0)
		return (EINVAL);
	if (rw == UIO_WRITE && len != 0 && (ioflg & IO_SYNC)) {
		ops = READ_ONCE(vp->v_op);
		if (ops != NULL && ops->vop_fsync_commit != NULL) {
			/* The volume commit must run without the vnode lock. */
			if (ioflg & IO_NODELOCKED)
				return (EOPNOTSUPP);
			error = vn_fsync_begin(vp, &state);
			if (error)
				return (error);
		}
	}
	auio.uio_iov = &aiov;
	auio.uio_iovcnt = 1;
	aiov.iov_base = base;
	aiov.iov_len = len;
	auio.uio_resid = len;
	auio.uio_offset = offset;
	auio.uio_segflg = segflg;
	auio.uio_rw = rw;
	auio.uio_procp = p;

#ifdef UPC
	/*
	 * Kernel callers use the same whole-call I/O lock and faultable copies.
	 * They cannot restart a syscall here: exec may have replaced its address
	 * space before resetting caught signals. Wait without interruption.
	 */
	if (segflg == UIO_USERSPACE && len > 0 && uvm_pc_enabled(vp)) {
		error = vn_io_user(vp, &auio, ioflg, cred, 0, NULL);
		goto done;
	}
#endif
	if ((ioflg & IO_NODELOCKED) == 0) {
		error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		if (error)
			goto done;
	}
	if (!vn_fsync_valid(vp, &state))
		error = EIO;
	else if (rw == UIO_READ) {
		if (ioflg & IO_DIRREAD)
			error = VOP_READ_DIR(vp, &auio, ioflg, cred);
		else
			error = VOP_READ(vp, &auio, ioflg, cred);
	} else {
		error = VOP_WRITE(vp, &auio, ioflg, cred);
	}
	if ((ioflg & IO_NODELOCKED) == 0)
		VOP_UNLOCK(vp);

done:
	error = vn_fsync_end(&state, error);
	if (aresid)
		*aresid = auio.uio_resid;
	else
		if (auio.uio_resid && error == 0)
			error = EIO;
	return (error);
}

#ifdef UPC
/*
 * Allocate iovec storage before taking v_iolock. A later source snapshot
 * uses space already reserved for its chunk, with no vnode lock, busy page
 * or VM lock held. Keeping v_iolock cannot block pageout or a source fault.
 */
static void * __attribute__((__noinline__))
vn_io_alloc_retry(size_t size, int sleepflags, int *error)
{
	struct uvm_reclaim_state reclaim = { 0 };
	void *buf;
	int minfree, free;

	KASSERT(size > 0 && size <= MAXPHYS);
	minfree = uvmexp.reserve_kernel + atop(round_page(size));
	for (;;) {
		free = atomic_load_sint(&uvmexp.free);
		if (free > minfree) {
			buf = malloc(size, M_TEMP, M_NOWAIT);
			if (buf != NULL)
				return buf;
			if (atomic_load_sint(&uvmexp.free) > minfree) {
				*error = ENOMEM;
				return NULL;
			}
		}
		*error = uvm_reclaim_wait_alloc(&reclaim, "vnioalloc",
		    minfree, sleepflags);
		if (*error != 0)
			return NULL;
		buf = malloc(size, M_TEMP, M_NOWAIT);
		if (buf != NULL)
			return buf;
	}
}

#ifdef MULTIPROCESSOR
/* Nested getattr borrows I/O while attach holds the exclusive inode lock. */
int
vn_mmap_tryenter(struct vnode *vp, struct vn_lock_guard *guard,
    struct vn_io_guard *own)
{
	int error;

	if (READ_ONCE(vp->v_type) != VREG)
		return ENODEV;
	if (vn_io_lock(vp, 0, RW_READ | RW_NOSLEEP, 0, NULL, own) != 0 ||
	    own->ug_vp == NULL)
		return EBUSY;
	error = vn_lock_common(vp, LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
	    VN_LOCK_FAULT, guard);
	if (error == 0 && uvm_pc_enabled(vp))
		return 0;
	if (error == 0)
		vn_unlock_vop(guard);
	vn_io_leave(own);
	return EBUSY;
}

/* One identity interval covers the inode wait, snapshot and unlock. */
int
vn_getattr_enter(struct vnode *vp, struct vn_lock_guard *guard,
    struct vn_io_guard *own)
{
	const struct vops *ops;
	int error;

	KERNEL_ASSERT_UNLOCKED();
	memset(guard, 0, sizeof(*guard));
	memset(own, 0, sizeof(*own));
	ops = READ_ONCE(vp->v_op);
	if (READ_ONCE(vp->v_type) != VREG || ops == NULL ||
	    ops->vop_pageio_mode == VNODE_PAGEIO_NONE ||
	    (ops->vop_flags & (VOP_GETATTR_MPSAFE | VOP_LOCK_MPSAFE)) !=
	    (VOP_GETATTR_MPSAFE | VOP_LOCK_MPSAFE))
		return ENOENT;
	if (!vn_identity_held(vp) && !vn_reader_register(vp, own))
		return EBUSY;
	error = vn_lock_common(vp, LK_SHARED | LK_RECURSEFAIL,
	    VN_LOCK_GETATTR, guard);
	if (error != 0 && own->ug_registered)
		vn_reader_unregister(own);
	return error;
}

void
vn_getattr_leave(struct vn_lock_guard *guard, struct vn_io_guard *own)
{

	vn_unlock_vop(guard);
	if (own->ug_registered)
		vn_reader_unregister(own);
	else
		vn_io_leave(own);
}
#endif

/*
 * This hint reads only the referenced vnode and immutable operations. Repeat
 * the checks with the vnode registered for reading or v_iolock held before
 * using filesystem-private data.
 */
static int
vn_read_eligible(struct vnode *vp)
{
	const struct vops *ops = READ_ONCE(vp->v_op);

	return uvm_pc_read_mpsafe() && ops != NULL &&
	    ((ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL &&
	    (ops->vop_flags & VOP_READ_MPSAFE)) ||
	    (ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
	    (ops->vop_flags & VOP_READ_CACHED))) &&
	    ops->vop_read != NULL && ops->vop_lock != NULL &&
	    ops->vop_unlock != NULL && READ_ONCE(vp->v_type) == VREG;
}

/*
 * The fault keeps a VM object reference but has dropped its map, amap and
 * object locks. A supported callback retains identity through filesystem
 * unlock.
 * A current I/O guard or read registration already provides that protection.
 * Other callers take a vnode pin.
 * It must bypass v_iolock because a writer copying its source, or a reader
 * copying to an mmap destination, may already hold that lock. The inode lock
 * protects backing allocation, and the VM refuses a fault during write
 * rollback. A mount policy reference keeps flags and geometry stable through
 * unlock. Any kernel lock held on entry is preserved. Other filesystems and
 * architectures use the kernel-locked callbacks. Success transfers any
 * level in vf_kernel to the caller for one vn_fault_leave after the
 * fault work. Failure releases its own level and leaves no active guard.
 */
int
vn_fault_enter(struct vnode *vp, int write, struct vn_fault_guard *guard)
{
#if defined(MULTIPROCESSOR) && defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && \
    defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	const struct vops *ops;
	struct mount *mp;
	u_int flags;
	int closed, supported, protected;
#endif
	int error;

	memset(guard, 0, sizeof(*guard));
	KASSERT(write == 0 || write == 1);
#if defined(MULTIPROCESSOR) && defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && \
    defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	if (!_kernel_lock_held()) {
		protected = vn_identity_held(vp);
		if (!protected)
			vnode_interlock_enter(vp);
		closed = (READ_ONCE(vp->v_lflag) & VXLOCK) != 0;
		ops = vp->v_op;
		supported = !closed && uvm_pc_write_mpsafe() &&
		    PMAP_PREFER_ALIGN() == 0 && ops != NULL &&
		    (ops->vop_flags & VOP_PAGE_MPSAFE) &&
		    ops->vop_pageprepare != NULL &&
		    ops->vop_pageio != NULL && ops->vop_lock != NULL &&
		    ops->vop_unlock != NULL && vp->v_type == VREG &&
		    ((ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL &&
		    ops->vop_pagemap != NULL) || vn_logical_mpsafe(ops));
		if (!protected)
			mtx_leave(&vp->v_interlock);
		if (closed) {
			return EIO;
		}
		if (supported) {
			error = vn_lock_vop(vp,
			    LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
			    VN_LOCK_FAULT, &guard->vf_lock);
			if (error != 0) {
				if (error != EBUSY && error != EAGAIN) {
					return error == ENOENT ? EIO : error;
				}
				goto retry;
			}
			/*
			 * Retained identity covers entry to the mount policy read
			 * section.
			 */
			mp = vp->v_mount;
			if (mp == NULL) {
				vn_unlock_vop(&guard->vf_lock);

				return EIO;
			}
			if (!vfs_mount_read_enter(mp, &flags)) {
				vn_unlock_vop(&guard->vf_lock);
				goto fallback;
			}
			if (write && (flags & MNT_RDONLY)) {
				vn_unlock_vop(&guard->vf_lock);
				vfs_mount_read_leave(mp);

				return EROFS;
			}
			guard->vf_vp = vp;
			guard->vf_mount = mp;

			return 0;
		}
	}
fallback:
#endif
	guard->vf_kernel = vfs_kernel_enter();
	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error != 0) {
		if (guard->vf_kernel)
			KERNEL_UNLOCK();
		memset(guard, 0, sizeof(*guard));
		return error;
	}
	guard->vf_vp = vp;
	return 0;
#if defined(MULTIPROCESSOR) && defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && \
    defined(__HAVE_PMAP_MPSAFE_IO_COPY)
retry:

	/*
	 * No inode, vnode pin, policy reference or VM lock crosses this wait.
	 * A read or write may retain its I/O lock while the fault retries.
	 */
	(void)tsleep_nsec(vp, PVM, "upcfault", MSEC_TO_NSEC(1));
	return ERESTART;
#endif
}

/* Consume a successful guard, including its optional vf_kernel level. */
void
vn_fault_leave(struct vn_fault_guard *guard)
{
	struct vnode *vp = guard->vf_vp;

	KASSERT(vp != NULL);

	if (guard->vf_lock.vg_vp != NULL)
		vn_unlock_vop(&guard->vf_lock);
	else
		VOP_UNLOCK(vp);
	if (guard->vf_mount != NULL)
		vfs_mount_read_leave(guard->vf_mount);
	if (guard->vf_kernel)
		KERNEL_UNLOCK();
	memset(guard, 0, sizeof(*guard));
}

/*
 * UVM_VNODE_PC is set after activation. The caller either holds its I/O
 * lock or validates this snapshot against v_ioseq, including a two-word
 * off_t load. Backing providers use the locked size path because their
 * writes bypass v_iolock. Persistent objects may have no VM references, but
 * stay bound to the vnode.
 */
int
vn_cached_size(struct vnode *vp, off_t *size)
{
	struct uvm_vnode *uvn = vnode_uvm(vp);
	u_int flags;

	if (uvn == NULL || vn_is_backing_file(vp))
		return 0;
	flags = READ_ONCE(uvn->u_flags);
	membar_consumer();
	if ((flags & (UVM_VNODE_VALID | UVM_VNODE_CANPERSIST |
	    UVM_VNODE_PC | UVM_VNODE_BLOCKED | UVM_VNODE_RESIZING)) !=
	    (UVM_VNODE_VALID | UVM_VNODE_CANPERSIST | UVM_VNODE_PC))
		return 0;
	*size = uvn->u_size;
	return 1;
}

/*
 * LOGICAL providers set the deadline only after reconciling attributes,
 * pages and EOF. They invalidate it before changing that state, including
 * invalidation outside an I/O writer. The kernel lock serializes these
 * short, non-sleeping updates. Saturation disables the shortcut instead of
 * allowing a generation to recur.
 */
void
vn_attr_setdeadline(struct vnode *vp, time_t deadline)
{
	u_long sequence;

	KERNEL_ASSERT_LOCKED();

	sequence = READ_ONCE(vp->v_attrseq);
	if (sequence == ULONG_MAX)
		return;
	KASSERT((sequence & 1) == 0);
	WRITE_ONCE(vp->v_attrseq, sequence + 1);
	membar_producer();
	WRITE_ONCE(vp->v_attrexpire, deadline);
	membar_producer();
	if (sequence != ULONG_MAX - 1)
		WRITE_ONCE(vp->v_attrseq, sequence + 2);
}

void
vn_attr_invalidate(struct vnode *vp)
{
	vn_attr_setdeadline(vp, 0);
}

/* A sequence check covers a possibly two-word time_t load. */
int
vn_attr_fresh(struct vnode *vp, u_long *token)
{
	u_long sequence;
	time_t deadline;

	sequence = READ_ONCE(vp->v_attrseq);
	if (sequence == 0 || (sequence & 1))
		return 0;
	membar_consumer();
	deadline = READ_ONCE(vp->v_attrexpire);
	membar_consumer();
	if (sequence != READ_ONCE(vp->v_attrseq) ||
	    deadline == 0 || gettime() >= deadline)
		return 0;
	if (token != NULL)
		*token = sequence;
	return 1;
}

int
vn_attr_valid(struct vnode *vp, u_long token)
{
	u_long sequence;

	/* The generation check must follow all loads from the cached pages. */
	membar_consumer();
	return vn_attr_fresh(vp, &sequence) && sequence == token;
}

/* Reclaim registration retains the binding without taking a vnode pin. */
static int
vn_reader_register(struct vnode *vp, struct vn_io_guard *guard)
{
	u_int readers, actual;

	memset(guard, 0, sizeof(*guard));
	readers = READ_ONCE(vp->v_ioreaders);
	for (;;) {
		if (readers & VN_READERS_CLOSED ||
		    readers == VN_READERS_CLOSED - 1)
			return 0;
		actual = atomic_cas_uint(&vp->v_ioreaders, readers,
		    readers + 1);
		if (actual == readers) {
			membar_enter_after_atomic();
			guard->ug_vp = vp;
			guard->ug_proc = curproc;
			guard->ug_registered = 1;
			LIST_INSERT_HEAD(&curproc->p_vnio_guards, guard,
			    ug_proc_link);
			return 1;
		}
		readers = actual;
	}
}

static void
vn_reader_unregister(struct vn_io_guard *guard)
{
	struct vnode *vp = guard->ug_vp;
	u_int readers;

	KASSERT(guard->ug_registered && guard->ug_proc == curproc &&
	    !guard->ug_acquired && !guard->ug_shared && !guard->ug_provider);
	LIST_REMOVE(guard, ug_proc_link);
	memset(guard, 0, sizeof(*guard));
	membar_exit_before_atomic();
	readers = atomic_dec_int_nv(&vp->v_ioreaders);
	KASSERT(readers != (u_int)-1 && readers != VN_READERS_CLOSED - 1);
	if (readers == VN_READERS_CLOSED)
		wakeup(&vp->v_ioreaders);
}

/*
 * Reclaim registration keeps the cached size attached to this vnode. The
 * sequence check excludes a concurrent resize, including a split off_t
 * load on 32-bit machines. LOGICAL files also require fresh attributes.
 */
static int
vn_seek_cached_size(struct vnode *vp, off_t *size)
{
	struct vn_io_guard guard;
	const struct vops *ops;
	u_long sequence, attrsequence = 0;
	int valid = 0;

	if (READ_ONCE(vp->v_type) != VREG ||
	    (READ_ONCE(vp->v_ioseq) & 1) ||
	    !vn_reader_register(vp, &guard))
		return 0;
	sequence = READ_ONCE(vp->v_ioseq);
	membar_consumer();
	ops = READ_ONCE(vp->v_op);
	if (!(sequence & 1) && ops != NULL &&
	    ((ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL &&
	    (vn_read_attrflags(vp) & VATTR_READ)) ||
	    (ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
	    (ops->vop_flags & VOP_READ_CACHED) &&
	    ((ops->vop_flags & VOP_PAGE_LOCAL) ||
	    vn_attr_fresh(vp, &attrsequence)))) &&
	    vn_cached_size(vp, size)) {
		membar_consumer();
		valid = sequence == READ_ONCE(vp->v_ioseq) &&
		    (attrsequence == 0 || vn_attr_valid(vp, attrsequence));
	}
	vn_reader_unregister(&guard);
	return valid;
}

/* A saturated counter disables optimistic reads for this vnode storage. */
static void
vn_ioseq_begin(struct vnode *vp)
{
	u_long sequence = READ_ONCE(vp->v_ioseq);

	KASSERT(rw_write_held(&vp->v_iolock));
	if (sequence == ULONG_MAX)
		return;
	KASSERT((sequence & 1) == 0);
	WRITE_ONCE(vp->v_ioseq, sequence + 1);
	membar_producer();
}

static void
vn_ioseq_end(struct vnode *vp)
{
	u_long sequence = READ_ONCE(vp->v_ioseq);

	KASSERT(rw_write_held(&vp->v_iolock));
	KASSERT(sequence & 1);

	if (sequence == ULONG_MAX)
		return;

	membar_producer();
	WRITE_ONCE(vp->v_ioseq, sequence - 1);
}

/* Sample NOATIME before copying. Pending changes are checked afterwards. */
void
vn_mark_access(struct vnode *vp, u_int readflags)
{
	u_int flags;

	/* The flag check must follow the copy's loads on weakly ordered CPUs. */
	membar_consumer();
	flags = READ_ONCE(vp->v_attrflags);
	if ((!(readflags & VATTR_NOATIME) ||
	    (flags & (VATTR_CHANGE | VATTR_UPDATE))) &&
	    !(flags & VATTR_ACCESS))
		atomic_setbits_int(&vp->v_attrflags, VATTR_ACCESS);
}

/*
 * The wait requires dropping exactly one vnode lock. For FFS, LK_EXCLUSIVE
 * means the calling thread still holds its recursive inode lock. LK_EXCLOTHER
 * after unlock means a different thread acquired it. Restore an unexpected
 * recursive level and return without waiting.
 */
static int
vn_unlock_for_io(struct vnode *vp)
{
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	VOP_UNLOCK(vp);
	if (VOP_ISLOCKED(vp) == LK_EXCLUSIVE) {
		/*
		 * The vnode is still locked recursively. Restore the lock
		 * depth without waiting for VXLOCK.
		 */
		if (VOP_LOCK(vp, LK_EXCLUSIVE) != 0)
			panic("%s: recursive restore", __func__);
		return (EDEADLK);
	}
	return (0);
}

/* A nested read requires this thread to hold v_iolock shared. */
static struct vn_io_guard *
vn_io_read_guard(struct vnode *vp)
{
	struct vn_io_guard *guard;

	LIST_FOREACH(guard, &curproc->p_vnio_guards, ug_proc_link) {
		KASSERT(guard->ug_proc == curproc);
		KASSERT(guard->ug_registered || guard->ug_acquired);
		if (guard->ug_acquired && guard->ug_shared && guard->ug_vp == vp)
			return guard;
	}
	return NULL;
}

/* A foreign shared lock or a provider guard is not this thread's I/O. */
int
vn_io_held(struct vnode *vp)
{
	if (vp == NULL)
		return 0;
	if (READ_ONCE(vp->v_ioproc) == curproc) {
		KASSERT(rw_write_held(&vp->v_iolock));
		return 1;
	}
	if (vn_io_read_guard(vp) != NULL) {
		KASSERT(rw_lock_held(&vp->v_iolock));
		return 1;
	}
	return 0;
}

/* Staging waits are forbidden under any inherited I/O lock. */
static int
vn_io_anyheld(void)
{
	struct vn_io_guard *guard;

	LIST_FOREACH(guard, &curproc->p_vnio_guards, ug_proc_link) {
		KASSERT(guard->ug_proc == curproc);
		if (guard->ug_acquired)
			return 1;
	}
	return 0;
}

/* Reclaim drains this thread's registration before changing vnode identity. */
int
vn_identity_held(struct vnode *vp)
{
	struct vn_io_guard *guard;

	if (vp == NULL)
		return 0;
	if (vn_io_held(vp))
		return 1;
	LIST_FOREACH(guard, &curproc->p_vnio_guards, ug_proc_link) {
		KASSERT(guard->ug_proc == curproc);
		if (guard->ug_registered && guard->ug_vp == vp)
			return 1;
	}
	return 0;
}

/* Reads, getters and whole writes retain their caller's established reference. */
int
vn_io_ref_held(struct vnode *vp)
{
	struct vn_io_guard *guard;

	if (READ_ONCE(vp->v_ioproc) == curproc &&
	    READ_ONCE(vp->v_writeflags) != 0)
		return 1;
	LIST_FOREACH(guard, &curproc->p_vnio_guards, ug_proc_link) {
		KASSERT(guard->ug_proc == curproc);
		if (guard->ug_vp == vp &&
		    (guard->ug_read || guard->ug_registered))
			return 1;
	}
	return 0;
}

/* Identity capture waits as a reader and never acquires exclusive I/O. */
#define VN_IO_ENTER_CAPTURE	0x04

/*
 * File reads and logical changes enter here. A caller holding the inode tries
 * first and drops that lock before waiting. Fault preparation does not change
 * logical bytes and bypasses this boundary. Registered backing writes retain
 * their inode lock but cannot wait for v_iolock: a read fault may depend on
 * that I/O. They still receive a guard and leave through the common boundary.
 * Reclaim takes the exclusive lock before setting VXLOCK.
 */
static int
vn_io_lock(struct vnode *vp, int entry, int flags, int reclaim,
    struct ucred *cred, struct vn_io_guard *guard)
{
	const struct vops *ops;
	struct vn_io_guard *reader;
	struct vattr va;
	u_int generation;
	int error, dropped = 0, kernel = 0, how, prepare = 0, refresh;
	int shared = (flags & RW_OPMASK) == RW_READ;
	int locked = (entry & VN_IO_ENTER_NODELOCKED) != 0;

	KASSERT((entry & ~(VN_IO_ENTER_NODELOCKED |
	    VN_IO_ENTER_BACKING | VN_IO_ENTER_CAPTURE)) == 0);
	KASSERT(!(entry & VN_IO_ENTER_CAPTURE) ||
	    (shared && !locked && !reclaim && cred == NULL &&
	    !(entry & VN_IO_ENTER_BACKING)));

	memset(guard, 0, sizeof(*guard));
	/* Before taking v_iolock, inspect only the referenced vnode and vector. */
	ops = READ_ONCE(vp->v_op);
	generation = READ_ONCE(vp->v_iogen);
	if ((entry & VN_IO_ENTER_BACKING) && !vn_is_backing_file(vp))
		return EINVAL;
	if (ops == NULL || READ_ONCE(vp->v_type) != VREG ||
	    ops->vop_pageio_mode == VNODE_PAGEIO_NONE)
		return 0;

	if (READ_ONCE(vp->v_ioproc) == curproc) {
		KASSERT(rw_write_held(&vp->v_iolock));
		guard->ug_vp = vp;
		guard->ug_ops = ops;
		guard->ug_generation = generation;
		return 0;
	}

	if (entry & VN_IO_ENTER_BACKING) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(locked && !shared && !reclaim);
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		if (READ_ONCE(vp->v_lflag) & VXLOCK)
			return EIO;
		guard->ug_vp = vp;
		guard->ug_ops = ops;
		guard->ug_proc = curproc;
		guard->ug_generation = generation;
		guard->ug_provider = 1;
		return 0;
	}

	reader = vn_io_read_guard(vp);
	if (reader != NULL) {
		if (!shared)
			return (flags & RW_NOSLEEP) ? EBUSY : EDEADLK;
		guard->ug_vp = vp;
		guard->ug_ops = reader->ug_ops;
		guard->ug_proc = curproc;
		guard->ug_shared = 1;
		return 0;
	}

	/* A NULL credential requests identity capture without a logical refresh. */
	refresh = shared && cred != NULL && !(flags & RW_NOSLEEP) &&
	    ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
	    !(ops->vop_flags & VOP_PAGE_LOCAL);

retry:
	dropped = 0;
	how = prepare ? (flags & ~RW_OPMASK) | RW_WRITE : flags;
	if (locked)
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	error = rwq_enter(&vp->v_iolock,
	    how | RW_NOSLEEP | RW_NOSPIN);
	if (error != 0) {
		if (flags & RW_NOSLEEP)
			goto out;
		if (locked) {
			if ((error = vn_unlock_for_io(vp)) != 0)
				goto out;
			dropped = 1;
			if (!kernel)
				kernel = vfs_kernel_enter();
		}
		error = rwq_enter(&vp->v_iolock, how);
	}
	if (error != 0) {
		if (dropped)
			vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		goto out;
	}

	guard->ug_vp = vp;
	guard->ug_proc = curproc;
	guard->ug_acquired = 1;
	guard->ug_shared = shared && !prepare;
	guard->ug_read = shared;
	/* Track every held I/O lock without granting writers a read reference. */
	LIST_INSERT_HEAD(&curproc->p_vnio_guards, guard, ug_proc_link);
	if (!guard->ug_shared) {
		WRITE_ONCE(vp->v_ioproc, curproc);
		vn_ioseq_begin(vp);
	}

	if (!reclaim && ((READ_ONCE(vp->v_lflag) & VXLOCK) ||
	    vp->v_op == NULL || vp->v_mount == NULL || !uvm_pc_enabled(vp) ||
	    (!shared && (vp->v_op != ops || vp->v_iogen != generation))))
		error = EIO;
	guard->ug_ops = vp->v_op;
	if (!shared)
		guard->ug_generation = vp->v_iogen;

	/* Record I/O protection before restoring a dropped inode lock. */
	if (dropped)
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error == 0 && refresh && !prepare &&
	    guard->ug_ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
	    !vn_attr_fresh(vp, NULL)) {
		/* Refresh can discard pages. Drop the shared v_iolock first. */
		vn_io_leave(guard);
		prepare = 1;
		goto retry;
	}

	if (error == 0 && prepare) {
		/*
		 * Another reader may have refreshed while we waited. Fault-time
		 * GETATTR borrows an existing read and cannot discard its pages.
		 */
		if (!vn_attr_fresh(vp, NULL)) {
			if (!kernel)
				kernel = vfs_kernel_enter();
			if (!locked)
				error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
			if (error == 0) {
				error = VOP_GETATTR(vp, &va, cred, curproc);
				if (!locked)
					VOP_UNLOCK(vp);
			}
		}
		if (error == 0) {
			vn_ioseq_end(vp);
			WRITE_ONCE(vp->v_ioproc, NULL);
			(void)rwq_enter(&vp->v_iolock, RW_DOWNGRADE);
			guard->ug_shared = 1;
		}
	}

	if (error != 0)
		vn_io_leave(guard);

out:
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

int
vn_io_tryenter(struct vnode *vp, struct vn_io_guard *guard)
{
	return vn_io_lock(vp, 0, RW_WRITE | RW_NOSLEEP, 0, NULL, guard);
}

int
vn_io_enter(struct vnode *vp, int entry, struct vn_io_guard *guard)
{
	return vn_io_lock(vp, entry, RW_WRITE, 0, NULL, guard);
}

int
vn_io_read_enter(struct vnode *vp, int locked, struct ucred *cred,
    int sleepflags, struct vn_io_guard *guard)
{
	return vn_io_lock(vp, locked,
	    RW_READ | ((sleepflags & PCATCH) ? RW_INTR : 0), 0, cred, guard);
}

int
vn_io_reclaim_enter(struct vnode *vp, struct vn_io_guard *guard)
{
	return vn_io_lock(vp, 0, RW_WRITE, 1, NULL, guard);
}

void
vn_io_leave(struct vn_io_guard *guard)
{
	struct vnode *vp = guard->ug_vp;

	KASSERT(!guard->ug_registered);
	if (guard->ug_provider) {
		KASSERT(guard->ug_proc == curproc && !guard->ug_acquired);
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	}

	if (guard->ug_acquired) {
		KASSERT(guard->ug_proc == curproc);
		if (guard->ug_proc_link.le_prev != NULL)
			LIST_REMOVE(guard, ug_proc_link);
		if (!guard->ug_shared) {
			KASSERT(vp->v_ioproc == curproc);
			vn_ioseq_end(vp);
			WRITE_ONCE(vp->v_ioproc, NULL);
		}
		rwq_exit(&vp->v_iolock);
	}

	memset(guard, 0, sizeof(*guard));
}

int
vn_is_backing_file(struct vnode *vp)
{
	return READ_ONCE(vp->v_backing_file) != 0;
}

/*
 * Register while holding the exclusive vnode lock, before exposing the
 * provider pointer.
 */
int
vn_backing_claim(struct vnode *vp)
{
	struct vn_io_guard guard;
	int error;

	if (!uvm_pc_enabled(vp))
		return (0);
	if ((error = vn_io_enter(vp, 1, &guard)) != 0)
		return (error);
	if (vn_is_backing_file(vp) || vp->v_writeflags)
		error = EBUSY;
	else
		error = uvm_pc_provider_check(vp);
	if (error == 0)
		WRITE_ONCE(vp->v_backing_file, 1);
	vn_io_leave(&guard);
	return (error);
}

/* The provider has removed its registration and waited for all users. */
void
vn_backing_release(struct vnode *vp)
{
	KERNEL_ASSERT_LOCKED();
	membar_producer();
	WRITE_ONCE(vp->v_backing_file, 0);
}

/*
 * Advance by the number of bytes the filesystem accepted. The caller sets
 * the offset selected by the filesystem, including append and direct reads.
 */
static void
vn_io_advance(struct uio *uio, size_t len)
{
	struct iovec *iov;
	size_t n;

	KASSERT(len <= uio->uio_resid);
	while (len > 0) {
		KASSERT(uio->uio_iovcnt > 0);
		iov = uio->uio_iov;
		if (iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
			continue;
		}
		n = MIN(len, iov->iov_len);
		iov->iov_base = (char *)iov->iov_base + n;
		iov->iov_len -= n;
		uio->uio_resid -= n;
		len -= n;
	}
}

/* This cleanup follows WRITE_END once while exclusive I/O remains held. */
static void
vn_write_release(struct vn_write_state *state)
{

	uvm_pc_write_end(state->uw_object);
	state->uw_object = NULL;
}

/*
 * Kernel writers need the same rollback state as user writes. Keep
 * exclusive I/O while waiting for wiring or writeback resources.
 * Resume at the first byte still in the uio and finish the write once.
 * Return with the caller's vnode lock held.
 */
int
vn_write_kernel(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred)
{
	struct vn_write_state state;
	struct uvm_pc_domain *domain;
	unsigned int generation;
	int error, retry;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);
	KASSERT(!vp->v_writeflags);
	if (uio->uio_segflg != UIO_SYSSPACE)
		return (EINVAL);
	if (uio->uio_resid == 0)
		return (0);
	memset(&state, 0, sizeof(state));
	vp->v_writeflags = VN_IO_WRITE_ACTIVE;
	for (;;) {
		generation = uvm_vnp_wiregen();
		/*
		 * A wiring retry can release the vnode after a caller's check.
		 */
		if ((error = vn_writechk(vp)) != 0)
			break;
		error = VOP_WRITE_BEGIN(vp, uio, ioflag, cred, &state);
		if (error != EAGAIN)
			break;
		if ((error = vn_unlock_for_io(vp)) != 0)
			break;
		uvm_vnp_wirewait(generation);
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	}
	if (error != 0)
		goto out;

	ioflag = (ioflag & ~(IO_APPEND | IO_UNIT)) | IO_WRITE_CHUNK;
	for (;;) {
		error = VOP_WRITE(vp, uio, ioflag, cred);
		if (error != UVM_PC_RETRYDIRTY && error != UVM_PC_RETRYMAP &&
		    error != UVM_PC_RETRYCOPY)
			break;
		retry = error;
		domain = retry == UVM_PC_RETRYDIRTY ?
		    uvm_pc_domain_hold(vp) : NULL;
		error = vn_unlock_for_io(vp);
		if (error == 0) {
			if (retry == UVM_PC_RETRYDIRTY)
				error = uvm_pc_domain_wait(domain, 0);
			else if (retry == UVM_PC_RETRYMAP)
				error = uvm_pc_map_wait_write(0);
			else
				error = uvm_pc_copy_wait(0);
			vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		}
		uvm_pc_domain_rele(domain);
		if (error != 0 || uio->uio_resid == 0)
			break;
	}
	error = VOP_WRITE_END(vp, uio, cred, &state, error);
out:
	/* Release the write state with the vnode locked, as in putrange(). */
	vn_write_release(&state);
	vp->v_writeflags = 0;
	return (error);
}

/* Read-ahead state retains no vnode, VM page, request or file reference. */
#define VN_READAHEAD_START (16 * 1024)

struct vn_readahead_request {
	off_t rr_offset;
	size_t rr_length;
	u_long rr_generation;
};

/* The caller holds f_mtx. Do not release an older scheduler's busy flag. */
static void
vn_readahead_reset(struct file *fp)
{
	struct file_readahead *ra = fp->f_readahead;

	ra->fra_next = -1;
	ra->fra_end = ra->fra_trigger = 0;
	WRITE_ONCE(ra->fra_size, 0);
}

/* Inactive warm streams add no mutex or generation update to resident reads. */
static void
vn_readahead_begin(struct file *fp, off_t offset,
    struct vn_read_context *context)
{
	struct file_readahead *ra;

	context->rc_file = fp != NULL && fp->f_readahead != NULL ? fp : NULL;
	context->rc_ra_owned = 0;
	context->rc_ra_generation = 0;
	if (context->rc_file == NULL)
		return;
	ra = fp->f_readahead;
	context->rc_ra_generation = READ_ONCE(ra->fra_generation);
	if (READ_ONCE(ra->fra_size) == 0)
		return;
	mtx_enter(&fp->f_mtx);
	context->rc_ra_generation = ra->fra_generation;
	if (ra->fra_size != 0 && ra->fra_generation != ULONG_MAX) {
		context->rc_ra_generation = ++ra->fra_generation;
		context->rc_ra_owned = 1;
		if (offset != ra->fra_next || ra->fra_generation == ULONG_MAX)
			vn_readahead_reset(fp);
		ra->fra_next = offset;
	}
	mtx_leave(&fp->f_mtx);
}

/* Check the midpoint within a large read, without shortening the syscall. */
size_t
vn_readahead_limit(struct vn_read_context *context, off_t offset, size_t n)
{
	struct file *fp;
	struct file_readahead *ra;

	if (context == NULL || (fp = context->rc_file) == NULL)
		return n;
	ra = fp->f_readahead;
	if (READ_ONCE(ra->fra_size) == 0)
		return n;
	mtx_enter(&fp->f_mtx);
	if (context->rc_ra_owned &&
	    context->rc_ra_generation == ra->fra_generation &&
	    ra->fra_trigger > offset)
		n = MIN(n, (uint64_t)(ra->fra_trigger - offset));
	mtx_leave(&fp->f_mtx);
	return n;
}

/* A failed older pread must not cancel a newer call's stream. */
static void
vn_readahead_error(struct vn_read_context *context)
{
	struct file *fp = context->rc_file;
	struct file_readahead *ra;

	if (fp == NULL || !context->rc_ra_owned)
		return;
	ra = fp->f_readahead;
	mtx_enter(&fp->f_mtx);
	if (context->rc_ra_generation == ra->fra_generation) {
		if (ra->fra_generation != ULONG_MAX)
			ra->fra_generation++;
		vn_readahead_reset(fp);
	}
	mtx_leave(&fp->f_mtx);
}

/*
 * Only a sequential demand miss activates an inactive stream. Active streams
 * advance on resident copies too, issuing the next extent at the midpoint.
 * Concurrent positioned reads share this open-file stream. The most recent
 * generation wins. First activation is exclusive, even if two previously
 * inactive calls began together. No lock survives a successful plan.
 */
static int
vn_readahead_plan(struct vn_read_context *context, off_t first, off_t last,
    off_t size, int cold, struct vn_readahead_request *request)
{
	struct file *fp = context->rc_file;
	struct file_readahead *ra;
	off_t next;
	int planned = 0;

	if (fp == NULL || first < 0 || last < first || size < 0)
		return 0;
	ra = fp->f_readahead;
	if (!cold && READ_ONCE(ra->fra_size) == 0)
		return 0;

	mtx_enter(&fp->f_mtx);
	if (context->rc_ra_generation != ra->fra_generation ||
	    ra->fra_generation == ULONG_MAX)
		goto out;
	if (!context->rc_ra_owned) {
		if (!cold || ra->fra_size != 0)
			goto out;
		context->rc_ra_generation = ++ra->fra_generation;
		context->rc_ra_owned = 1;
		if (ra->fra_generation == ULONG_MAX) {
			vn_readahead_reset(fp);
			goto out;
		}
		ra->fra_next = first;
	}
	if (first != ra->fra_next) {
		vn_readahead_reset(fp);
		ra->fra_next = first;
	}
	if (last >= size || last > LLONG_MAX - PAGE_MASK) {
		vn_readahead_reset(fp);
		goto out;
	}
	if (last == first)
		goto out;

	/* A missing promised page shrinks the ramp after error or eviction. */
	if (cold && first < ra->fra_end)
		vn_readahead_reset(fp);
	if (ra->fra_size == 0) {
		if (!cold)
			goto out;
		WRITE_ONCE(ra->fra_size, MAX(PAGE_SIZE, VN_READAHEAD_START));
	}

	ra->fra_next = last;
	if (ra->fra_busy || (ra->fra_end != 0 && last < ra->fra_trigger))
		goto out;
	next = MAX((off_t)round_page((voff_t)last), ra->fra_end);
	if (next >= (off_t)trunc_page((voff_t)size)) {
		vn_readahead_reset(fp);
		goto out;
	}

	request->rr_offset = next;
	request->rr_length = ra->fra_size;
	request->rr_generation = ra->fra_generation;
	ra->fra_busy = 1;
	planned = 1;

out:
	mtx_leave(&fp->f_mtx);
	return planned;
}

/* An unknown limit means the device callback was not reached. */
static void
vn_readahead_commit(struct vn_read_context *context,
    const struct vn_readahead_request *request, size_t queued, size_t limit)
{
	struct file *fp = context->rc_file;
	struct file_readahead *ra = fp->f_readahead;
	size_t target;

	mtx_enter(&fp->f_mtx);
	KASSERT(ra->fra_busy);
	ra->fra_busy = 0;
	if (request->rr_generation != ra->fra_generation)
		goto out;
	if (limit == (size_t)-1)
		goto out;
	limit = trunc_page(limit);
	if (limit < PAGE_SIZE) {
		vn_readahead_reset(fp);
		goto out;
	}
	target = MIN(request->rr_length, limit);
	if (queued != 0) {
		KASSERT((queued & PAGE_MASK) == 0 && queued <= target);
		KASSERT(request->rr_offset <= LLONG_MAX - queued);
		ra->fra_end = request->rr_offset + queued;
		ra->fra_trigger = request->rr_offset +
		    MAX(PAGE_SIZE, trunc_page(queued / 2));
		if (queued == target)
			target = target >= limit / 2 ? limit : target * 2;
	}
	/* Refusal can lower a device cap, but never grows the window. */
	WRITE_ONCE(ra->fra_size, target);
out:
	mtx_leave(&fp->f_mtx);
}

/*
 * The syscall holds a file reference until this function returns. A worker
 * retains the vnode and BUSY pages, never context or rc_file. No file mutex
 * spans I/O, vnode or kernel-lock acquisition. If a nonblocking lock or
 * allocation fails, the unchanged trigger retries on later progress.
 * BMAP can still read indirect metadata synchronously.
 */
void
vn_readahead(struct vnode *vp, struct vn_read_context *context,
    off_t first, off_t last, off_t size, int cold)
{
	struct vn_readahead_request request;
	struct vop_readahead_args a;
	struct vn_io_guard guard;
	const struct vops *ops = READ_ONCE(vp->v_op);
	int kernel = 0, admitted = 0;

	if (ops == NULL || ops->vop_readahead == NULL || context == NULL ||
	    !vn_readahead_plan(context, first, last, size, cold, &request))
		return;

	memset(&a, 0, sizeof(a));
	a.a_limit = (size_t)-1;
	if (!vn_io_held(vp)) {
		if (vn_io_lock(vp, 0, RW_READ | RW_NOSLEEP, 0, NULL,
		    &guard) != 0)
			goto out;
		admitted = 1;
		if (guard.ug_vp != vp)
			goto out;
	}

	ops = vp->v_op;
	if (ops == NULL || ops->vop_readahead == NULL ||
	    ops->vop_pageio_mode != VNODE_PAGEIO_PHYSICAL ||
	    vn_is_backing_file(vp))
		goto out;

	kernel = vfs_kernel_enter();
	if (vn_lock(vp, LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL) != 0)
		goto out;
	if (READ_ONCE(context->rc_file->f_readahead->fra_generation) ==
	    request.rr_generation) {
		a.a_vp = vp;
		a.a_offset = request.rr_offset;
		a.a_length = request.rr_length;
		(void)ops->vop_readahead(&a);
	}
	VOP_UNLOCK(vp);

out:
	if (kernel)
		KERNEL_UNLOCK();
	if (admitted)
		vn_io_leave(&guard);
	vn_readahead_commit(context, &request, a.a_queued, a.a_limit);
}

/* Try resident pages before taking the shared I/O lock. */
static int
vn_read_user(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, int sleepflags, struct file *fp)
{
	struct vn_io_guard guard, registration;
	struct vn_read_context context = { 0 };
	const struct vops *ops;
	struct uio stream;
	struct iovec iov;
	off_t filesize, progress;
	size_t n, target, before, count = uio->uio_resid;
	u_long sequence = 0, attrsequence = 0;
	size_t copied = 0;
	u_int readflags = 0;
	int error, registered = 0;

	KASSERT(uio->uio_segflg == UIO_USERSPACE && uio->uio_rw == UIO_READ);

	if (ioflag & IO_NODELOCKED)
		return EINVAL;
	if (uio->uio_offset < 0 ||
	    count > (u_int64_t)(LLONG_MAX - uio->uio_offset))
		return EINVAL;
	if (count == 0)
		return 0;
	if (uio->uio_iovcnt <= 0 || uio->uio_iovcnt > IOV_MAX)
		return EINVAL;

	vn_readahead_begin(fp, uio->uio_offset, &context);

	/* A syscall's file reference keeps vnode storage valid throughout. */
	if (uvm_pc_read_mpsafe() && (sleepflags & PCATCH) &&
	    uio->uio_procp == curproc && uio->uio_iovcnt == 1 &&
	    uio->uio_iov->iov_len >= count &&
	    !(READ_ONCE(vp->v_ioseq) & 1) &&
	    vn_reader_register(vp, &registration)) {
		registered = 1;
		sequence = READ_ONCE(vp->v_ioseq);
		membar_consumer();
		ops = READ_ONCE(vp->v_op);
		readflags = vn_read_attrflags(vp);
		if (!(sequence & 1) && ops != NULL &&
		    ((ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL &&
		    (readflags & VATTR_READ)) ||
		    (ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
		    (ops->vop_flags & VOP_READ_CACHED) &&
		    ((ops->vop_flags & VOP_PAGE_LOCAL) ||
		    vn_attr_fresh(vp, &attrsequence)))) &&
		    vn_cached_size(vp, &filesize)) {
			/* Validate a possibly two-word EOF before using it. */
			membar_consumer();
			if (sequence != READ_ONCE(vp->v_ioseq) ||
			    (attrsequence != 0 &&
			    !vn_attr_valid(vp, attrsequence)))
				goto fallback;
			stream = *uio;
			iov = *uio->uio_iov;
			stream.uio_iov = &iov;
			n = uio->uio_offset < filesize ?
			    MIN(count, filesize - uio->uio_offset) : 0;
			target = n;
			n = vn_readahead_limit(&context, uio->uio_offset, n);
			error = n == 0 ? 0 :
			    uvm_pc_read_resident(vp, &stream, n, filesize);
			if (error != EAGAIN && (error != 0 ||
			    (n == target && count - stream.uio_resid == n))) {
				membar_consumer();
				if (sequence == READ_ONCE(vp->v_ioseq) &&
				    (attrsequence == 0 ||
				    vn_attr_valid(vp, attrsequence))) {
					progress = uio->uio_offset;
					vn_io_advance(uio, count - stream.uio_resid);
					uio->uio_offset = stream.uio_offset;
					context.rc_guard = &registration;
					if (error == 0)
						vn_readahead(vp, &context, progress,
						    uio->uio_offset, filesize, 0);
					else
						vn_readahead_error(&context);
					if (readflags & VATTR_READ)
						vn_mark_access(vp, readflags);
					vn_reader_unregister(&registration);
					return error;
				}
			}
			if (error == 0)
				copied = count - stream.uio_resid;
		}
	}

	/* Registration protects the vnode until the shared lock is held. */
fallback:
	readflags = 0;
	error = vn_io_read_enter(vp, 0, cred, sleepflags, &guard);
	if (registered)
		vn_reader_unregister(&registration);
	if (error != 0) {
		vn_readahead_error(&context);
		return error;
	}

	if (guard.ug_vp == NULL)
		error = EIO;
	else {
		context.rc_guard = &guard;
		/* Reuse a prefix only within the same content and freshness epoch. */
		if (copied != 0 && guard.ug_shared) {
			membar_consumer();
			if (sequence == READ_ONCE(vp->v_ioseq) &&
			    (attrsequence == 0 ||
			    vn_attr_valid(vp, attrsequence))) {
				progress = uio->uio_offset;
				vn_io_advance(uio, copied);
				uio->uio_offset = stream.uio_offset;
				vn_readahead(vp, &context, progress,
				    uio->uio_offset, filesize, 0);
			}
		}
		readflags = vn_read_attrflags(vp);
		/*
		 * The resident copy needs only vnode metadata and held cache
		 * pages. A miss continues at the current offset through the
		 * filesystem while retaining the same whole-call I/O lock.
		 */
		while (((guard.ug_ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL &&
		    (readflags & VATTR_READ)) ||
		    (guard.ug_ops->vop_pageio_mode == VNODE_PAGEIO_LOGICAL &&
		    guard.ug_shared)) && vn_cached_size(vp, &filesize)) {
			if (uio->uio_offset >= filesize) {
				vn_readahead(vp, &context, uio->uio_offset,
				    uio->uio_offset, filesize, 0);
				goto out;
			}
			n = MIN(uio->uio_resid, filesize - uio->uio_offset);
			n = vn_readahead_limit(&context, uio->uio_offset, n);
			before = uio->uio_resid;
			progress = uio->uio_offset;
			error = uvm_pc_read_resident(vp, uio, n, filesize);
			if (error != 0 && error != EAGAIN)
				goto out;
			vn_readahead(vp, &context, progress,
			    uio->uio_offset, filesize, 0);
			if (uio->uio_resid == 0)
				goto out;
			if (before - uio->uio_resid != n)
				break;
		}
		error = vn_read_dispatch(vp, uio, ioflag, cred, &context);
	}

out:
	if (error != 0)
		vn_readahead_error(&context);
	if (readflags & VATTR_READ)
		vn_mark_access(vp, readflags);
	vn_io_leave(&guard);
	return error;
}

/*
 * The completed chunk's pages are visible and no longer busy. The caller drops
 * the object and vnode locks but retains v_iolock, the file reference and
 * saved write state. Background writeback needs no v_iolock. Other
 * file operations wait without holding the vnode lock. A context switch
 * preserves the entry kernel lock depth. The I/O guard retains vnode identity
 * across the switch.
 */
static void
vn_write_yield(struct vnode *vp, int service)
{

	if (service && (curcpu()->ci_schedstate.spc_schedflags &
	    SPCF_SHOULDYIELD) == 0)
		return;
	KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);
	KASSERT(rw_write_held(&vp->v_iolock));
	KASSERT(vp->v_ioproc == curproc && vp->v_writeflags);
	yield();
}

#define VN_WRITE_YIELD_BYTES (256 * 1024)

/*
 * A write larger than its device's share can wait again between chunks while
 * retaining v_iolock. No busy page, source pin or partial charge crosses the
 * wait. Registration keeps the device valid before exclusive entry. An
 * unmount cancels that wait so it can drain the registrations.
 */
static int
vn_write_guard_valid(const struct vn_io_guard *guard)
{
	struct vnode *vp = guard->ug_vp;

	if (vn_io_held(vp))
		return 1;
	return !(READ_ONCE(vp->v_lflag) & VXLOCK) &&
	    READ_ONCE(vp->v_iogen) == guard->ug_generation &&
	    READ_ONCE(vp->v_op) == guard->ug_ops &&
	    READ_ONCE(vp->v_mount) != NULL &&
	    (!guard->ug_registered ||
	    !(READ_ONCE(vp->v_mount->mnt_flag) & MNT_UNMOUNT));
}

static int
vn_wait_dirty(struct vnode *vp, struct vn_io_guard *guard,
    struct vnode *devvp, int sleepflags)
{
	int error;

	if (!(sleepflags & PCATCH) || devvp == NULL)
		return 0;
	KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);
	KASSERT(guard->ug_vp == vp);
	KASSERT(!guard->ug_acquired ||
	    (!guard->ug_shared && rw_write_held(&vp->v_iolock)));
	for (;;) {
		if (!vn_write_guard_valid(guard))
			return EIO;
		if (uvm_pc_dirty_throttled(devvp) <= 0)
			return 0;
		error = uvm_pc_dirty_wait(devvp, sleepflags);
		if (!vn_write_guard_valid(guard))
			return EIO;
		if (error != 0)
			return error;
	}
}

/* Registration keeps the mount's device valid through write preparation. */
static int
vn_write_prepare(struct vnode *vp, struct vn_io_guard *guard,
    struct vnode **devvpp, int sleepflags)
{
	*devvpp = NULL;
	if (!vn_reader_register(vp, guard))
		return EIO;
	if (vp->v_op == NULL || vp->v_mount == NULL ||
	    (READ_ONCE(vp->v_lflag) & VXLOCK) || !uvm_pc_enabled(vp)) {
		vn_reader_unregister(guard);
		return EIO;
	}

	guard->ug_ops = vp->v_op;
	guard->ug_generation = vp->v_iogen;
	if ((sleepflags & PCATCH) &&
	    guard->ug_ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL)
		*devvpp = vp->v_mount->mnt_wb_devvp;
	return 0;
}

/*
 * Try the MP-safe write callback first. Refusal leaves the uio and file
 * bytes unchanged. A user-copy fault is an accepted attempt and reaches the
 * syscall loop only after the vnode lock and every busy page are released.
 */
static int
vn_write_chunk(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, struct uvm_object *token, int service, int locked,
    int last)
{
	struct vn_write_context context;
	struct vn_lock_guard lockguard;
	off_t offset __unused = uio->uio_offset;
	size_t resid __unused = uio->uio_resid;
	int error = 0, dispatched = 0, kernel;

	VN_IO_ASSERT_EXCLUSIVE(vp);
	KASSERT(vp->v_writeflags & VN_IO_WRITE_ACTIVE);

	vp->v_writeflags |= VN_IO_MAPRETRY;
	if (service) {
		KERNEL_ASSERT_UNLOCKED();
		if (locked ||
		    vn_lock_vop(vp, LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
		    VN_LOCK_WRITE, &lockguard) == 0) {
			memset(&context, 0, sizeof(context));
			context.wc_object = token;
			context.wc_last = last;
			error = vn_write_dispatch(vp, uio, ioflag, cred, &context);
			dispatched = !context.wc_retry;
			if (!dispatched) {
				KASSERT(error == EAGAIN);
				KASSERT(uio->uio_offset == offset &&
				    uio->uio_resid == resid);
			}
			if (!locked)
				vn_unlock_vop(&lockguard);
		}
	}

	if (!dispatched) {
		kernel = vfs_kernel_enter();
		if (!locked)
			vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		error = VOP_WRITE(vp, uio, ioflag, cred);
		if (!locked)
			VOP_UNLOCK(vp);
		if (kernel)
			KERNEL_UNLOCK();
	}

	vp->v_writeflags &= ~VN_IO_MAPRETRY;
	return error;
}

#ifdef NFSSERVER
/*
 * The request owns the mbufs and holds the mount and I/O references.
 * Release the inode for the page copy and reacquire it for attributes.
 */
int
vn_read_nfs(struct vnode *vp, struct uio *uio, struct ucred *cred,
    struct vn_io_guard *guard)
{
	struct vn_read_context context = { .rc_guard = guard };
	u_int readflags;
	int error;

	KASSERT(uio->uio_segflg == UIO_SYSSPACE);
	if (guard->ug_vp != vp || !guard->ug_shared ||
	    !vn_read_eligible(vp) || vn_is_backing_file(vp))
		return VOP_READ(vp, uio, IO_NODELOCKED, cred);

	readflags = vn_read_attrflags(vp);
	if ((error = vn_unlock_for_io(vp)) != 0)
		return error;
	error = vn_read_dispatch(vp, uio, 0, cred, &context);
	if (readflags & VATTR_READ)
		vn_mark_access(vp, readflags);
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	return error;
}

/*
 * A request fits in one chunk. Its kernel vectors cannot fault or
 * alias the file. Keep the exclusive I/O lock across resource waits
 * and return with the inode locked for the post-operation attributes.
 */
int
vn_write_nfs(struct vnode *vp, struct uio *uio, int flags,
    struct ucred *cred, struct vn_io_guard *guard)
{
	struct vn_write_state state = { 0 };
	struct uvm_pc_domain *domain;
	unsigned int generation;
	int error, finish, held;

	KASSERT(uio->uio_segflg == UIO_SYSSPACE);
	if (guard->ug_vp != vp || (flags & IO_SYNC) ||
	    PMAP_PREFER_ALIGN() != 0 || !vn_write_async(vp) ||
	    vn_is_backing_file(vp) ||
	    !uvm_pc_kernel_input(uio, uio->uio_resid))
		return VOP_WRITE(vp, uio, flags, cred);

	VN_IO_ASSERT_EXCLUSIVE(vp);
	KASSERT(!vp->v_writeflags);
	flags = (flags & ~IO_NODELOCKED) | IO_NOLIMIT;
	vp->v_writeflags = VN_IO_WRITE_ACTIVE;
	state.uw_mpsafe = (vp->v_op->vop_flags & VOP_WRITE_STAGE_MPSAFE) != 0;
	for (;;) {
		generation = uvm_vnp_wiregen();
		if ((error = vn_writechk(vp)) != 0)
			goto out;
		held = state.uw_mpsafe ? 0 : vfs_kernel_enter();
		error = VOP_WRITE_BEGIN(vp, uio, flags, cred, &state);
		if (held)
			KERNEL_UNLOCK();
		if (error == EOPNOTSUPP && state.uw_mpsafe) {
			state.uw_mpsafe = 0;
			continue;
		}
		if (error != EAGAIN)
			break;
		if ((error = vn_unlock_for_io(vp)) != 0)
			goto out;
		uvm_vnp_wirewait(generation);
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	}
	if (error != 0)
		goto out;

	domain = uvm_pc_domain_hold(vp);
	for (;;) {
		error = vn_write_chunk(vp, uio, flags | IO_WRITE_CHUNK,
		    cred, state.uw_object, 1, 1, 1);
		if (error == 0 && uio->uio_resid != 0)
			error = EIO;
		if (error != UVM_PC_RETRYMAP && error != UVM_PC_RETRYDIRTY &&
		    error != UVM_PC_RETRYCOPY)
			break;
		VOP_UNLOCK(vp);
		if (error == UVM_PC_RETRYMAP)
			error = uvm_pc_map_wait_write(0);
		else if (error == UVM_PC_RETRYDIRTY)
			error = uvm_pc_domain_wait(domain, 0);
		else
			error = uvm_pc_copy_wait(0);
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		if (error != 0 || uio->uio_resid == 0)
			break;
	}
	for (;;) {
		held = state.uw_mpsafe ? 0 : vfs_kernel_enter();
		vp->v_writeflags |= VN_IO_MAPRETRY;
		finish = VOP_WRITE_END(vp, uio, cred, &state, error);
		vp->v_writeflags &= ~VN_IO_MAPRETRY;
		if (held)
			KERNEL_UNLOCK();
		if (finish == EOPNOTSUPP && state.uw_mpsafe) {
			state.uw_mpsafe = 0;
			continue;
		}
		if (finish != UVM_PC_RETRYMAP)
			break;
		VOP_UNLOCK(vp);
		(void)uvm_pc_map_wait_write(0);
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	}
	error = finish;
	uvm_pc_domain_rele(domain);
out:
	vn_write_release(&state);
	vp->v_writeflags = 0;
	return error;
}
#endif

/* Copy an exceptional alias image with no vnode, VM or busy-page lock. */
static int
vn_copyin_iov(const struct uio *uio, void *buffer, size_t len)
{
	char *data = buffer;
	size_t n;
	int i, error;

	for (i = 0; i < uio->uio_iovcnt && len != 0; i++) {
		n = MIN(len, uio->uio_iov[i].iov_len);
		if (n == 0)
			continue;
		error = copyin(uio->uio_iov[i].iov_base, data, n);
		if (error != 0)
			return error;
		data += n;
		len -= n;
	}
	return len == 0 ? 0 : EINVAL;
}

/* Complete a filesystem block before releasing one chunk of the input. */
static size_t
vn_write_chunk_len(const struct uio *uio, size_t blocksize)
{
	size_t len = MIN(uio->uio_resid, MAXPHYS);

	if (blocksize != 0 && len < uio->uio_resid) {
		KASSERT(blocksize <= MAXPHYS && powerof2(blocksize));
		len -= (uio->uio_offset + len) & (blocksize - 1);
	}
	return len;
}

/*
 * Save append, rollback and synchronous completion state across all chunks.
 * Resident disjoint user bytes copy directly into file pages. A mapping of
 * this file is snapshotted before allocation can zero its old EOF tail or
 * expose a page beyond EOF. Resolve other source faults after releasing the
 * vnode and local windows. A repeated fault snapshots one piece to handle
 * source remapping without retaining source pages or a VM lock.
 * An incomplete new page retries from a complete saved image.
 */
static int
vn_write_user(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, struct iovec *iov, struct vn_io_guard *guard,
    struct vnode *devvp, int sleepflags, int *slow)
{
	struct vn_write_state state;
	struct uvm_pc_domain *domain = NULL;
	struct uio stream, saved;
	struct iovec piece;
	char *snapshot = NULL;
	off_t faultoff = -1;
	size_t n, before, done, count = uio->uio_resid, service_bytes = 0;
	unsigned long limit;
	unsigned int wiregen;
	int kernel, mpsafe, service = slow != NULL;
	int error, enderror, begun = 0, chunkwait = 0, snap = 0;
	int first = -1, alias, locked = 0;

	VN_IO_ASSERT_EXCLUSIVE(vp);

	if (vn_is_backing_file(vp))
		return EBUSY;
	if (vp->v_writeflags)
		return EDEADLK;

	memcpy(iov, uio->uio_iov, uio->uio_iovcnt * sizeof(*iov));
	stream = *uio;
	stream.uio_iov = iov;
	memset(&state, 0, sizeof(state));
	vp->v_writeflags = VN_IO_WRITE_ACTIVE;
	if (sleepflags & PCATCH)
		vp->v_writeflags |= VN_IO_RECYCLE;

	/* Check for a source alias before locking the first chunk's vnode. */
	if (service)
		first = uvm_pc_source_alias(vp, &stream,
		    MIN(stream.uio_resid, MAXPHYS));
	/* A refusal retries under the kernel lock before state changes. */
	mpsafe = service && !(ioflag & IO_SYNC) &&
	    (vp->v_op->vop_flags & VOP_WRITE_STAGE_MPSAFE);
	kernel = mpsafe ? 0 : vfs_kernel_enter();
	for (;;) {
		wiregen = uvm_vnp_wiregen();
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		if (service && !vn_write_async(vp)) {
			*slow = 1;
			VOP_UNLOCK(vp);
			error = 0;
			goto done;
		}
		KASSERT(devvp == NULL || devvp == vp->v_mount->mnt_wb_devvp);
		state.uw_mpsafe = mpsafe;
		error = VOP_WRITE_BEGIN(vp, &stream, ioflag, cred, &state);
		if (error == EOPNOTSUPP && mpsafe) {
			VOP_UNLOCK(vp);
			mpsafe = 0;
			kernel = vfs_kernel_enter();
			first = -1;
			continue;
		}
		if (error == 0)
			domain = uvm_pc_domain_hold(vp);
		locked = error == 0 && service && first == 0 &&
		    state.uw_blocksize != 0 &&
		    state.uw_start + state.uw_resid > state.uw_size;
		if (!locked)
			VOP_UNLOCK(vp);
		if (error != EAGAIN)
			break;
		uvm_vnp_wirewait(wiregen);
		first = -1;
	}
	if (error != 0)
		goto done;
	if (kernel)
		KERNEL_UNLOCK();

	begun = 1;
	if (devvp != NULL && state.uw_resid != 0) {
		limit = uvm_pc_dirty_limit(devvp);
		chunkwait = (((uint64_t)state.uw_resid +
		    (state.uw_start & PAGE_MASK) + PAGE_MASK) >> PAGE_SHIFT) >
		    limit;
	}

	while (stream.uio_resid != 0) {
		if (chunkwait && stream.uio_resid < state.uw_resid) {
			error = vn_wait_dirty(vp, guard, devvp, sleepflags);
			if (error != 0)
				break;
		}
		if (!snap) {
			n = vn_write_chunk_len(&stream, state.uw_blocksize);
			alias = first;
			first = -1;
			if (alias < 0)
				alias = uvm_pc_source_alias(vp, &stream, n);
			if (alias) {
				if (snapshot == NULL) {
					snapshot = malloc(MAXPHYS, M_TEMP, M_NOWAIT);
					if (snapshot == NULL)
						snapshot = vn_io_alloc_retry(MAXPHYS,
						    sleepflags, &error);
					if (snapshot == NULL)
						break;
				}
				error = vn_copyin_iov(&stream, snapshot, n);
				if (error != 0)
					break;
				piece.iov_base = snapshot;
				piece.iov_len = n;
				saved = stream;
				saved.uio_iov = &piece;
				saved.uio_iovcnt = 1;
				saved.uio_segflg = UIO_SYSSPACE;
				saved.uio_resid = n;
				snap = 1;
			}
		}
		if (snap) {
			/* Keep a saved image unchanged across resource retries. */
			before = saved.uio_resid;
			error = vn_write_chunk(vp, &saved,
			    (ioflag & ~(IO_APPEND | IO_UNIT)) | IO_WRITE_CHUNK,
			    cred, state.uw_object, service, locked,
			    saved.uio_resid == stream.uio_resid);
			done = before - saved.uio_resid;
			vn_io_advance(&stream, done);
			stream.uio_offset = saved.uio_offset;
			if (saved.uio_resid == 0)
				snap = 0;
		} else {
			before = stream.uio_resid;
			n = vn_write_chunk_len(&stream, state.uw_blocksize);
			stream.uio_resid = n;
			error = vn_write_chunk(vp, &stream,
			    (ioflag & ~(IO_APPEND | IO_UNIT)) | IO_WRITE_CHUNK,
			    cred, state.uw_object, service, locked,
			    n == before);
			done = n - stream.uio_resid;
			stream.uio_resid = before - done;
		}
		if (locked && (error != 0 || stream.uio_resid != 0)) {
			VOP_UNLOCK(vp);
			locked = 0;
		}
		service_bytes += done;
		if (error == UVM_PC_RETRYUSER || error == UVM_PC_RETRYFULL) {
			int full = error == UVM_PC_RETRYFULL;

			KASSERT(!snap && stream.uio_resid != 0);
			if (!full && faultoff != stream.uio_offset) {
				faultoff = stream.uio_offset;
				error = uvm_pc_user_fault(&stream);
				if (error != 0)
					break;
				continue;
			}
			if (snapshot == NULL) {
				snapshot = malloc(MAXPHYS, M_TEMP, M_NOWAIT);
				if (snapshot == NULL)
					snapshot = vn_io_alloc_retry(MAXPHYS,
					    sleepflags, &error);
				if (snapshot == NULL)
					break;
			}
			if (full) {
				/* No bytes of this page were credited. */
				KASSERT((stream.uio_offset & PAGE_MASK) == 0 &&
				    stream.uio_resid >= PAGE_SIZE);
				n = PAGE_SIZE;
				error = vn_copyin_iov(&stream, snapshot, n);
			} else {
				while (stream.uio_iovcnt > 0 &&
				    stream.uio_iov->iov_len == 0) {
					stream.uio_iov++;
					stream.uio_iovcnt--;
				}
				if (stream.uio_iovcnt == 0) {
					error = EINVAL;
					break;
				}
				n = MIN(stream.uio_resid, stream.uio_iov->iov_len);
				n = MIN(n, PAGE_SIZE -
				    (stream.uio_offset & PAGE_MASK));
				n = MIN(n, PAGE_SIZE -
				    ((vaddr_t)stream.uio_iov->iov_base & PAGE_MASK));
				error = copyin(stream.uio_iov->iov_base, snapshot, n);
			}
			if (error != 0)
				break;
			piece.iov_base = snapshot;
			piece.iov_len = n;
			saved = stream;
			saved.uio_iov = &piece;
			saved.uio_iovcnt = 1;
			saved.uio_segflg = UIO_SYSSPACE;
			saved.uio_resid = n;
			snap = 1;
			continue;
		}
		if (error == UVM_PC_RETRYCOPY) {
			error = uvm_pc_copy_wait(sleepflags);
			if (error == 0)
				continue;
		}
		if (error == UVM_PC_RETRYMAP || error == UVM_PC_RETRYDIRTY) {
			KASSERT(stream.uio_resid != 0);
			error = error == UVM_PC_RETRYDIRTY ?
			    uvm_pc_domain_wait(domain, sleepflags) :
			    uvm_pc_map_wait_write(sleepflags);
			if (error == 0)
				continue;
		}
		if (error != 0)
			break;
		if (done == 0) {
			error = EIO;
			break;
		}
		if (stream.uio_resid != 0 &&
		    service_bytes >= VN_WRITE_YIELD_BYTES) {
			vn_write_yield(vp, service);
			service_bytes = 0;
		}
	}

	kernel = state.uw_mpsafe ? 0 : vfs_kernel_enter();
	for (;;) {
		if (!locked)
			vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		vp->v_writeflags |= VN_IO_MAPRETRY;
		enderror = VOP_WRITE_END(vp, &stream, cred, &state, error);
		vp->v_writeflags &= ~VN_IO_MAPRETRY;
		VOP_UNLOCK(vp);
		locked = 0;
		if (enderror == EOPNOTSUPP && state.uw_mpsafe) {
			state.uw_mpsafe = 0;
			kernel = vfs_kernel_enter();
			continue;
		}
		if (enderror != UVM_PC_RETRYMAP) {
			error = enderror;
			break;
		}
		/* Finish trim or IO_UNIT rollback before reporting a signal. */
		(void)uvm_pc_map_wait_write(0);
	}

done:
	vn_write_release(&state);
	uvm_pc_domain_rele(domain);
	vp->v_writeflags = 0;
	if (snapshot != NULL)
		free(snapshot, M_TEMP, MAXPHYS);

	if (begun) {
		KASSERT(stream.uio_resid <= count);
		if ((ioflag & IO_SYNC) && stream.uio_resid < count &&
		    !state.uw_synced &&
		    (error == EAGAIN || error == EINTR || error == ERESTART))
			error = EIO;
		vn_io_advance(uio, count - stream.uio_resid);
		uio->uio_offset = stream.uio_offset;
	}
	if (kernel)
		KERNEL_UNLOCK();

	KASSERT(error != UVM_PC_RETRYMAP && error != UVM_PC_RETRYDIRTY &&
	    error != UVM_PC_RETRYUSER && error != UVM_PC_RETRYCOPY &&
	    error != UVM_PC_RETRYFULL);
	return error;
}

/*
 * Registration retains the vnode binding before resident v_iolock entry.
 * The object stays allocated with the vnode. The sequence validates its
 * size, including a split off_t load. Only a strict EOF append can try
 * without BEGIN/END. Its size is checked again under v_iolock.
 */
static int
vn_write_growing(struct vnode *vp, const struct uio *uio,
    const struct vn_io_guard *prepared, int *append)
{
	u_long sequence;
	off_t size;

	*append = 0;
	KASSERT(prepared->ug_registered && prepared->ug_vp == vp);
	sequence = READ_ONCE(vp->v_ioseq);
	if (sequence & 1)
		return 0;
	membar_consumer();
	if (!vn_cached_size(vp, &size))
		return 0;
	membar_consumer();
	if (sequence != READ_ONCE(vp->v_ioseq))
		return 0;
	if (uio->uio_offset == size) {
		*append = 1;
		return 0;
	}
	return uio->uio_offset > size ||
	    uio->uio_resid > size - uio->uio_offset;
}

/*
 * Finish one resident vector before allocation or BEGIN/END. A copy may
 * credit a prefix before faulting. Keep v_iolock, release all pages and
 * other locks, then resume the suffix. A multi-piece source mapping of this
 * file uses the snapshot path before any destination bytes change.
 * A single-piece overwrite needs no alias lookup. Revocation faults its
 * source before its first store. Append always checks for an alias because
 * a failed copy clears the attempted append before source-fault recovery.
 *
 * Exceptional recovery reserves only the remaining snapshot with a try,
 * never waiting behind a writer which already reserved credits before
 * waiting for v_iolock. IO_UNIT errors return no credited prefix, as in
 * the FFS in-place write path.
 */
static int
vn_write_resident(struct vnode *vp, struct uio *uio, int ioflag,
    struct ucred *cred, const struct vn_io_guard *prepared,
    struct vnode *devvp, int *error)
{
	struct vn_io_guard guard;
	struct vn_lock_guard lockguard;
	struct vn_write_context context;
	struct uio stream;
	struct iovec iov;
	void *snapshot = NULL;
	off_t faultoff = -1, beforeoff __unused, size;
	size_t count = uio->uio_resid, before __unused, snaplen = 0;
	unsigned long pages;
	int done = 0, active = 0, attempted = 0, charged = 0;
	int kernel, copywaited = 0, append, sourcecheck;

	KERNEL_ASSERT_UNLOCKED();

	if ((ioflag & (IO_APPEND | IO_SYNC)) || devvp == NULL ||
	    uio->uio_procp != curproc || uio->uio_iovcnt != 1 ||
	    uio->uio_iov->iov_len < count || uio->uio_offset < 0 ||
	    count == 0 || count > MAXBSIZE ||
	    (uint64_t)uio->uio_offset > LLONG_MAX - PAGE_MASK - count)
		return 0;

	/* Overlapping growth and gaps keep their prepared path. */
	if (vn_write_growing(vp, uio, prepared, &append))
		return 0;

	pages = atop(round_page(count + (uio->uio_offset & PAGE_MASK)));
	if (!uvm_pc_dirty_low(devvp, pages))
		return 0;
	sourcecheck = count > PAGE_SIZE - (uio->uio_offset & PAGE_MASK) ||
	    count > PAGE_SIZE - ((vaddr_t)uio->uio_iov->iov_base & PAGE_MASK);
	if (!append && sourcecheck &&
	    uvm_pc_source_alias(vp, uio, count))
		return 0;

	if (vn_io_tryenter(vp, &guard) != 0) {
		/* Keep the resident path after waiting for v_iolock. */
		if (vn_io_enter(vp, 0, &guard) != 0)
			return 0;
		if (!uvm_pc_dirty_low(devvp, pages))
			goto out;
		/* The source mapping may have changed while we slept. */
		if (!append && sourcecheck &&
		    uvm_pc_source_alias(vp, uio, count))
			goto out;
	}

	if (guard.ug_vp != vp || !guard.ug_acquired ||
	    guard.ug_ops != prepared->ug_ops ||
	    guard.ug_generation != prepared->ug_generation ||
	    vn_is_backing_file(vp) || vp->v_writeflags)
		goto out;

	if (append) {
		append = (ioflag & IO_UNIT) && vn_cached_size(vp, &size) &&
		    uio->uio_offset == size;
		if (!append && sourcecheck &&
		    uvm_pc_source_alias(vp, uio, count))
			goto out;
	}

	stream = *uio;
	iov = *uio->uio_iov;
	stream.uio_iov = &iov;
	for (;;) {
		/* A failed append clears padding before fault recovery. */
		if (append &&
		    uvm_pc_source_alias(vp, &stream, stream.uio_resid)) {
			if (!attempted)
				goto out;
			break;
		}
		if (vn_lock_vop(vp, LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL,
		    VN_LOCK_WRITE, &lockguard) != 0) {
			if (!attempted)
				goto out;
			break;
		}
		memset(&context, 0, sizeof(context));
		context.wc_device = devvp;
		context.wc_resident = 1;
		context.wc_append = append;
		vp->v_writeflags = VN_IO_WRITE_ACTIVE | VN_IO_MAPRETRY;
		active = 1;
		before = stream.uio_resid;
		beforeoff = stream.uio_offset;
		*error = vn_write_dispatch(vp, &stream, ioflag, cred, &context);
		vn_unlock_vop(&lockguard);
		if (context.wc_retry) {
			KASSERT(*error == EAGAIN);
			KASSERT(stream.uio_offset == beforeoff &&
			    stream.uio_resid == before);
			if (!attempted)
				goto out;
			break;
		}
		done = 1;
		KASSERT(stream.uio_resid <= before);
		KASSERT(*error != 0 || stream.uio_resid == 0);
		if (*error != UVM_PC_RETRYUSER &&
		    *error != UVM_PC_RETRYCOPY)
			goto publish;
		KASSERT(stream.uio_resid != 0);
		attempted = 1;
		if (*error == UVM_PC_RETRYCOPY) {
			if (copywaited)
				break;
			copywaited = 1;
			*error = uvm_pc_copy_wait(PCATCH);
			if (*error != 0)
				goto publish;
			continue;
		}
		if (faultoff == stream.uio_offset)
			break;
		faultoff = stream.uio_offset;
		/* No vnode lock, busy page, frame or VM lock survives dispatch. */
		*error = uvm_pc_user_fault(&stream);
		if (*error != 0)
			goto publish;
	}

	/* Preserve the accepted prefix. Snapshot and retry only the suffix. */
	snaplen = stream.uio_resid;
	*error = uvm_pc_write_tryenter(snaplen);
	if (*error != 0)
		goto publish;
	charged = 1;
	snapshot = malloc(snaplen, M_TEMP, M_NOWAIT);
	if (snapshot == NULL) {
		*error = ENOMEM;
		goto publish;
	}
	*error = copyin(stream.uio_iov->iov_base, snapshot, snaplen);
	if (*error != 0)
		goto publish;
	iov.iov_base = snapshot;
	iov.iov_len = snaplen;
	stream.uio_segflg = UIO_SYSSPACE;

	kernel = vfs_kernel_enter();
	*error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (*error == 0) {
		vp->v_writeflags = 0;
		active = 0;
		*error = vn_write_kernel(vp, &stream, ioflag, cred);
		VOP_UNLOCK(vp);
	}
	if (kernel)
		KERNEL_UNLOCK();

publish:
	/* On IO_UNIT errors, do not advance the caller's uio. */
	KASSERT(stream.uio_resid <= count);
	if (*error == 0 || !(ioflag & IO_UNIT)) {
		vn_io_advance(uio, count - stream.uio_resid);
		uio->uio_offset = stream.uio_offset;
	}

out:
	if (active)
		vp->v_writeflags = 0;
	if (snapshot != NULL)
		free(snapshot, M_TEMP, snaplen);
	vn_io_leave(&guard);
	if (charged)
		uvm_pc_write_leave(snaplen);
	return done;
}

static int
vn_io_user(struct vnode *vp, struct uio *uio, int ioflag, struct ucred *cred,
    int sleepflags, int *slow)
{
	struct vn_io_guard guard, saved;
	struct vnode *devvp;
	struct iovec *iov;
	size_t allocsz;
	unsigned long pages;
	int error;

	KASSERT(uio->uio_segflg == UIO_USERSPACE);

	if (uio->uio_rw == UIO_READ)
		return vn_read_user(vp, uio, ioflag, cred, sleepflags, NULL);
	if ((ioflag & IO_NODELOCKED) || VOP_ISLOCKED(vp) == LK_EXCLUSIVE ||
	    uio->uio_procp != curproc)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;
	if (vn_io_anyheld())
		return EDEADLK;
	if (uio->uio_iovcnt <= 0 || uio->uio_iovcnt > IOV_MAX)
		return EINVAL;

	if ((error = vn_write_prepare(vp, &saved, &devvp, sleepflags)) != 0)
		return error;
	if (!vn_write_guard_valid(&saved)) {
		error = EIO;
		goto release;
	}
	if (slow != NULL && (sleepflags & PCATCH) &&
	    vn_write_resident(vp, uio, ioflag, cred, &saved, devvp, &error))
		goto release;

	/* Skip the dirty-page wait only below the device's low watermark. */
	pages = uio->uio_resid <= SSIZE_MAX - 2 * PAGE_MASK ?
	    atop(round_page(uio->uio_resid + PAGE_MASK)) : ULONG_MAX;
	if (devvp == NULL || !uvm_pc_dirty_low(devvp, pages)) {
		error = vn_wait_dirty(vp, &saved, devvp, sleepflags);
		if (error != 0)
			goto release;
	}

	allocsz = uio->uio_iovcnt * sizeof(*iov);
	error = uvm_pc_write_enter(allocsz + MAXPHYS, sleepflags);
	if (error != 0)
		goto release;
	iov = malloc(allocsz, M_TEMP, M_NOWAIT);
	if (iov == NULL)
		iov = vn_io_alloc_retry(allocsz, sleepflags, &error);
	if (iov == NULL)
		goto leave;

	if ((error = vn_io_enter(vp, 0, &guard)) != 0)
		goto free;
	if (guard.ug_vp != vp || guard.ug_ops != saved.ug_ops ||
	    guard.ug_generation != saved.ug_generation) {
		error = EIO;
		goto out;
	}
	if (slow != NULL &&
	    guard.ug_ops->vop_pageio_mode != VNODE_PAGEIO_PHYSICAL &&
	    !vn_logical_mpsafe(guard.ug_ops)) {
		*slow = 1;
		error = 0;
		goto out;
	}

	error = vn_write_user(vp, uio, ioflag, cred, iov,
	    &guard, devvp, sleepflags, slow);

out:
	vn_io_leave(&guard);
free:
	free(iov, M_TEMP, allocsz);
leave:
	uvm_pc_write_leave(allocsz + MAXPHYS);
release:
	vn_reader_unregister(&saved);
	return error;
}

#endif

/*
 * The caller holds a vnode reference and no vnode or file-offset lock.
 * Wait for transient mount activity before taking either lock. Retain
 * inherited kernel-lock nesting. A blocking wait releases it in mi_switch.
 */
static int
vn_fsync_begin(struct vnode *vp, struct vn_fsync_state *state)
{
	const struct vops *ops;
	struct mount *mp = NULL;
	int error = 0, protected = 0;
#ifdef UPC
	struct vn_io_guard capture;
#endif

	memset(state, 0, sizeof(*state));

	/*
	 * Capture a mount reference under short shared I/O, then release I/O
	 * before waiting on mount busy/update state. Other vnode types retain
	 * their existing interlock protection for this capture.
	 */
#ifdef UPC
	error = vn_io_lock(vp, 0, RW_READ, 0, NULL, &capture);
	if (error != 0)
		return error;
	protected = capture.ug_vp != NULL && vn_io_held(vp);
#endif
	if (!protected)
		vnode_interlock_enter(vp);
	if ((READ_ONCE(vp->v_lflag) & VXLOCK) != 0) {
		error = EIO;
		goto captured;
	}
	ops = READ_ONCE(vp->v_op);
	if (ops == NULL) {
		error = EIO;
		goto captured;
	}

	/* Mount detachment joins lifecycle before changing this binding. */
	mp = vp->v_mount;
	state->vf_ops = ops;
	state->vf_id = READ_ONCE(vp->v_id);
	state->vf_identity_mount = mp;
	if (mp != NULL)
		vfs_mount_take(mp);

captured:
#ifdef UPC
	if (protected)
		vn_io_leave(&capture);
	else
#endif
		mtx_leave(&vp->v_interlock);
	if (mp == NULL)
		return (error);

	/* The storage reference covers the wait for the mount read reference. */
	error = vfs_mount_read_wait(mp, NULL);
	if (error == 0)
		state->vf_mount = mp;
	vfs_mount_rele(mp);
	return (error);
}

/*
 * The vnode or file-offset lock may sleep, so the check precedes any file
 * changes. The file reference keeps vnode storage alive. This cancellation
 * check reads only identity fields. The callback's inode or I/O protection
 * covers all filesystem access after the check.
 */
static int
vn_fsync_valid(struct vnode *vp, const struct vn_fsync_state *state)
{
	int valid;

	/*
	 * Without an fsync reservation, the write saved no vnode state to
	 * check.
	 */
	if (state->vf_ops == NULL)
		return (1);
	valid = (READ_ONCE(vp->v_lflag) & VXLOCK) == 0 &&
	    READ_ONCE(vp->v_id) == state->vf_id &&
	    READ_ONCE(vp->v_op) == state->vf_ops &&
	    READ_ONCE(vp->v_mount) == state->vf_identity_mount;
	return (valid);
}

static int
vn_fsync_end(struct vn_fsync_state *state, int error)
{
	if (state->vf_mount != NULL) {
		if (error == 0 && state->vf_ops->vop_fsync_commit != NULL)
			error = state->vf_ops->vop_fsync_commit(state->vf_mount);
		vfs_mount_read_leave(state->vf_mount);
	}
	return (error);
}

/*
 * Keep the mount read reference through vnode unlock. An error before the
 * filesystem call leaves the file's writeback cursor for its next fsync.
 */
int
vn_fsync_observe(struct vnode *vp, struct ucred *cred, struct proc *p,
    int *observe)
{
	struct vn_fsync_state state;
	int error, held = 0;

	if (observe != NULL)
		*observe = 0;

	error = vn_fsync_begin(vp, &state);
	if (error)
		return (error);

	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error == 0) {
		/*
		 * Forced unmount may have detached the referenced vnode.
		 * The vnode pin protects the callback and unlock even when the
		 * filesystem has no vnode lock operations.
		 */
		if ((state.vf_ops->vop_flags & VOP_FSYNC_MPSAFE) == 0)
			held = vfs_kernel_enter();
		if (state.vf_ops == &dead_vops || !vn_fsync_valid(vp, &state)) {
			error = EIO;
		} else {
			if (observe != NULL)
				*observe = 1;
			error = VOP_FSYNC_OBSERVE(vp, cred, MNT_WAIT, p);
		}
		VOP_UNLOCK(vp);
		if (held)
			KERNEL_UNLOCK();
	}

	return (vn_fsync_end(&state, error));
}

int
vn_fsync_file(struct file *fp, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	int error, writeback_error, observe;

	KASSERT(fp->f_type == DTYPE_VNODE);
	error = vn_fsync_observe(vp, fp->f_cred, p, &observe);
	if (!observe)
		return (error);

	/* dup and fork share the cursor. Drop its mutex before I/O. */
	mtx_enter(&fp->f_mtx);
	writeback_error = vwb_error_advance(vp, &fp->f_wb_cursor);
	mtx_leave(&fp->f_mtx);

	/* The filesystem error takes precedence over a pending writeback error. */
	return (error != 0 ? error : writeback_error);
}

#ifdef UPC
/* The hint is advisory. dup and concurrent pread share the open file. */
static int
vn_read_flags(struct file *fp, struct uio *uio)
{
	struct file_readahead *ra = fp->f_readahead;
	off_t next;
	int flags = 0;

	if (ra == NULL)
		goto out;
	flags |= IO_READ_HINT;
#ifdef __LP64__
	next = READ_ONCE(ra->fra_readnext);
#else
	mtx_enter(&fp->f_mtx);
	next = ra->fra_readnext;
	mtx_leave(&fp->f_mtx);
#endif
	if (uio->uio_offset == next)
		flags |= IO_SEQUENTIAL;
out:
	if (fp->f_flag & FNONBLOCK)
		flags |= IO_NDELAY;
	return flags;
}
#endif

/*
 * File table vnode read routine.
 */
int
vn_read(struct file *fp, struct uio *uio, int fflags)
{
	struct vnode *vp = fp->f_data;
	struct ucred *cred = fp->f_cred;
	size_t count = uio->uio_resid;
	off_t offset;
	int error;
#ifdef UPC
	int lockoffset, kernel = 0;

	if (uio->uio_segflg == UIO_USERSPACE && vn_read_eligible(vp)) {
		lockoffset = (fflags & FO_POSITION) == 0;
		if (lockoffset)
			rw_enter_write(&fp->f_offsetlock);
		if ((fflags & FO_POSITION) == 0)
			uio->uio_offset = fp->f_offset;
		error = vn_read_user(vp, uio, vn_read_flags(fp, uio),
		    cred, PCATCH, fp);
		goto update;
	}
#endif

	KERNEL_LOCK();

#ifdef UPC
	kernel = 1;
	lockoffset = (fflags & FO_POSITION) == 0 &&
	    (vp->v_type == VREG || vp->v_type == VDIR);
	if (lockoffset)
		rw_enter_write(&fp->f_offsetlock);
	if (uio->uio_segflg == UIO_USERSPACE && uvm_pc_enabled(vp)) {
		if ((fflags & FO_POSITION) == 0)
			uio->uio_offset = fp->f_offset;
		error = vn_read_user(vp, uio, vn_read_flags(fp, uio),
		    cred, PCATCH, fp);
		goto update;
	}
#endif
	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);

	if ((fflags & FO_POSITION) == 0)
		offset = uio->uio_offset = fp->f_offset;
	else
		offset = uio->uio_offset;

	/* no wrap around of offsets except on character devices */
#ifdef UPC
	if (vp->v_type != VCHR && (offset < 0 ||
	    count > (u_int64_t)(LLONG_MAX - offset))) {
#else
	if (vp->v_type != VCHR && count > LLONG_MAX - offset) {
#endif
		error = EINVAL;
		goto done;
	}

	if (vp->v_type == VDIR) {
		error = EISDIR;
		goto done;
	}

	error = VOP_READ(vp, uio, (fp->f_flag & FNONBLOCK) ? IO_NDELAY : 0,
	    cred);
#ifdef UPC
done:
	VOP_UNLOCK(vp);
update:
#endif
	if ((fflags & FO_POSITION) == 0) {
		mtx_enter(&fp->f_mtx);
		fp->f_offset += count - uio->uio_resid;
		mtx_leave(&fp->f_mtx);
#ifdef UPC
		if (lockoffset)
			rw_exit_write(&fp->f_offsetlock);
#endif
	}
#ifndef UPC
done:
	VOP_UNLOCK(vp);
	KERNEL_UNLOCK();
#else
	if (kernel)
		KERNEL_UNLOCK();
#endif
	return (error);
}

#ifdef UPC
/* Before taking v_iolock, this is only a hint from the vector and type. */
static int
vn_write_eligible(struct vnode *vp)
{
	const struct vops *ops = READ_ONCE(vp->v_op);

	return uvm_pc_write_mpsafe() && ops != NULL &&
	    (ops->vop_flags & VOP_WRITE_MPSAFE) &&
	    ops->vop_write != NULL && ops->vop_lock != NULL &&
	    ops->vop_unlock != NULL &&
	    (ops->vop_pageio_mode == VNODE_PAGEIO_PHYSICAL ||
	    vn_logical_mpsafe(ops)) && READ_ONCE(vp->v_type) == VREG;
}

static int
vn_write_async(struct vnode *vp)
{
	KASSERT(vn_io_held(vp));

	/* The write callback checks the flags again while holding the mount. */
	return vn_write_eligible(vp) && uvm_pc_enabled(vp) &&
	    vp->v_mount != NULL &&
	    !(READ_ONCE(vp->v_mount->mnt_io_flags) &
	    (MNT_RDONLY | MNT_SYNCHRONOUS));
}
#endif

/*
 * File table vnode write routine.
 */
int
vn_write(struct file *fp, struct uio *uio, int fflags)
{
	struct vnode *vp = fp->f_data;
	struct ucred *cred = fp->f_cred;
	struct vn_fsync_state fsync_state = { .vf_mount = NULL };
	int error, ioflag = IO_UNIT;
#ifdef UPC
	int lockoffset, service = 0, slow = 0;
#endif
	size_t count;

#if defined(UPC) && defined(MULTIPROCESSOR) && \
    defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	service = !_kernel_lock_held() && uio->uio_procp == curproc &&
	    uio->uio_segflg == UIO_USERSPACE && !(fp->f_flag & FFSYNC) &&
	    PMAP_PREFER_ALIGN() == 0 && vn_write_eligible(vp);
	if (service) {
		lockoffset = (fflags & FO_POSITION) == 0;
		if (lockoffset && (fp->f_flag & O_APPEND))
			ioflag |= IO_APPEND;
		if (fp->f_flag & FNONBLOCK)
			ioflag |= IO_NDELAY;
		if (lockoffset)
			rw_enter_write(&fp->f_offsetlock);
		goto userwrite;
	}
#endif
#ifdef UPC
legacy_write:
#endif
	KERNEL_LOCK();

	/* note: pwrite/pwritev are unaffected by O_APPEND */
	if (vp->v_type == VREG && (fp->f_flag & O_APPEND) &&
	    (fflags & FO_POSITION) == 0)
		ioflag |= IO_APPEND;
	if (fp->f_flag & FNONBLOCK)
		ioflag |= IO_NDELAY;
	if ((fp->f_flag & FFSYNC) ||
	    (vp->v_mount && (vp->v_mount->mnt_flag & MNT_SYNCHRONOUS)))
		ioflag |= IO_SYNC;
	/* Take the mount read reference before changing data or taking the offset lock. */
	if ((ioflag & IO_SYNC) && uio->uio_resid != 0) {
		error = vn_fsync_begin(vp, &fsync_state);
		if (error) {
			KERNEL_UNLOCK();
			return (error);
		}
	}
#ifdef UPC
	lockoffset = (fflags & FO_POSITION) == 0 &&
	    (vp->v_type == VREG || vp->v_type == VDIR);
	if (lockoffset)
		rw_enter_write(&fp->f_offsetlock);
	if (!vn_fsync_valid(vp, &fsync_state)) {
		if (lockoffset)
			rw_exit_write(&fp->f_offsetlock);
		error = EIO;
		goto finish;
	}
	if (uio->uio_segflg == UIO_USERSPACE && uvm_pc_enabled(vp)) {
#if defined(MULTIPROCESSOR) && defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && \
    defined(__HAVE_PMAP_MPSAFE_IO_COPY)
userwrite:
#endif
		if ((fflags & FO_POSITION) == 0)
			uio->uio_offset = fp->f_offset;
		count = uio->uio_resid;
		error = vn_io_user(vp, uio, ioflag, cred, PCATCH,
		    service ? &slow : NULL);
		if (slow) {
			if (lockoffset)
				rw_exit_write(&fp->f_offsetlock);
			service = slow = 0;
			ioflag = IO_UNIT;
			goto legacy_write;
		}
		goto update;
	}
#endif
	error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	if (error) {
#ifdef UPC
		if (lockoffset)
			rw_exit_write(&fp->f_offsetlock);
#endif
		goto finish;
	}

	if ((fflags & FO_POSITION) == 0)
		uio->uio_offset = fp->f_offset;
	count = uio->uio_resid;
	if (!vn_fsync_valid(vp, &fsync_state))
		error = EIO;
	else
		error = VOP_WRITE(vp, uio, ioflag, cred);
#ifdef UPC
	VOP_UNLOCK(vp);
update:
	/*
	 * Translate the internal retry result before returning to
	 * dofilewritev().
	 */
	KASSERT(error != UVM_PC_RETRYMAP);
#endif
	if ((fflags & FO_POSITION) == 0) {
		mtx_enter(&fp->f_mtx);
		if (ioflag & IO_APPEND)
			fp->f_offset = uio->uio_offset;
		else
			fp->f_offset += count - uio->uio_resid;
		mtx_leave(&fp->f_mtx);
#ifdef UPC
		if (lockoffset)
			rw_exit_write(&fp->f_offsetlock);
#endif
	}

#ifndef UPC
	VOP_UNLOCK(vp);
#endif
finish:
#ifdef UPC
	if (service)
		return error;
#endif
	error = vn_fsync_end(&fsync_state, error);
	KERNEL_UNLOCK();
	return (error);
}

/*
 * File table wrapper for vn_stat
 */
int
vn_statfile(struct file *fp, struct stat *sb, struct proc *p)
{
	struct vnode *vp = fp->f_data;
#ifndef UPC
	int error;

	KERNEL_LOCK();
	error = vn_stat(vp, sb, p);
	KERNEL_UNLOCK();

	return (error);
#else
	return (vn_stat(vp, sb, p));
#endif
}

/*
 * vnode stat routine.
 */
int
vn_stat(struct vnode *vp, struct stat *sb, struct proc *p)
{
	struct vattr va;
	enum vtype type;
	int error;

	error = vn_getattr(vp, &va, p->p_ucred, p, &type);
	if (error)
		return (error);
	return (vn_stat_convert(type, &va, sb));
}

/* Releasing the MP snapshot locks ends access to the vnode state. */
static int
vn_stat_convert(enum vtype type, const struct vattr *va, struct stat *sb)
{
	mode_t mode;

	/*
	 * Copy from vattr table
	 */
	memset(sb, 0, sizeof(*sb));
	sb->st_dev = va->va_fsid;
	sb->st_ino = va->va_fileid;
	mode = va->va_mode;
	switch (type) {
	case VREG:
		mode |= S_IFREG;
		break;
	case VDIR:
		mode |= S_IFDIR;
		break;
	case VBLK:
		mode |= S_IFBLK;
		break;
	case VCHR:
		mode |= S_IFCHR;
		break;
	case VLNK:
		mode |= S_IFLNK;
		break;
	case VSOCK:
		mode |= S_IFSOCK;
		break;
	case VFIFO:
		mode |= S_IFIFO;
		break;
	default:
		return (EBADF);
	}
	sb->st_mode = mode;
	sb->st_nlink = va->va_nlink;
	sb->st_uid = va->va_uid;
	sb->st_gid = va->va_gid;
	sb->st_rdev = va->va_rdev;
	sb->st_size = va->va_size;
	sb->st_atim.tv_sec  = va->va_atime.tv_sec;
	sb->st_atim.tv_nsec = va->va_atime.tv_nsec;
	sb->st_mtim.tv_sec  = va->va_mtime.tv_sec;
	sb->st_mtim.tv_nsec = va->va_mtime.tv_nsec;
	sb->st_ctim.tv_sec  = va->va_ctime.tv_sec;
	sb->st_ctim.tv_nsec = va->va_ctime.tv_nsec;
	sb->st_blksize = va->va_blocksize;
	sb->st_flags = va->va_flags;
	sb->st_gen = va->va_gen;
	sb->st_blocks = va->va_bytes / S_BLKSIZE;
	return (0);
}

/*
 * File table vnode ioctl routine.
 */
int
vn_ioctl(struct file *fp, u_long com, caddr_t data, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	struct vattr vattr;
	int error = ENOTTY;

	KERNEL_LOCK();
	switch (vp->v_type) {
	case VREG:
	case VDIR:
		if (com == FIONREAD) {
			error = VOP_GETATTR(vp, &vattr, p->p_ucred, p);
			if (error)
				break;
			*(int *)data = vattr.va_size - foffset(fp);
		} else if (com == FIOASYNC)			/* XXX */
			error = 0;				/* XXX */
		else if (vp->v_op->vop_flags & VOP_IOCTL_REGULAR)
			error = VOP_IOCTL(vp, com, data, fp->f_flag,
			    p->p_ucred, p);
		break;

	case VFIFO:
	case VCHR:
	case VBLK:
		error = VOP_IOCTL(vp, com, data, fp->f_flag, p->p_ucred, p);
		if (error == 0 && com == TIOCSCTTY) {
			struct session *s = p->p_p->ps_session;
			struct vnode *ovp = s->s_ttyvp;
			s->s_ttyvp = vp;
			vref(vp);
			if (ovp)
				vrele(ovp);
		}
		break;

	default:
		break;
	}
	KERNEL_UNLOCK();

	return (error);
}

/*
 * v_interlock serializes the final decrement with vclean. A retained
 * operation drops the attempt only after its filesystem unlock returns.
 * The caller wakes the drainer after releasing v_interlock.
 */
static int
vn_lockcount_drop_locked(struct vnode *vp)
{
	int wake;

	MUTEX_ASSERT_LOCKED(&vp->v_interlock);
	KASSERT(vp->v_lockcount != 0);

	wake = --vp->v_lockcount == 0;
	return wake && (vp->v_lflag & VXLOCK);
}

/*
 * Check VXLOCK and complete the attempt under one interlock acquisition.
 * A successful lock that raced reclaim keeps its pin through the filesystem
 * unlock. Release the interlock before waking the last drainer.
 */
int
vn_lock_finish(struct vnode *vp, int error)
{
	int do_wakeup;

	vnode_interlock_enter(vp);
	if (error == 0 && (vp->v_lflag & VXLOCK)) {
		mtx_leave(&vp->v_interlock);
		VOP_UNLOCK(vp);
		vn_lock_unpin(vp);
		return ENOENT;
	}
	do_wakeup = vn_lockcount_drop_locked(vp);
	mtx_leave(&vp->v_interlock);
	if (do_wakeup)
		wakeup(&vp->v_lockcount);
	return error;
}

/*
 * The operation pin lasts through the last access to filesystem-private data.
 * The caller keeps a reference and either the kernel lock or a saved unlock
 * callback protects any remaining work. Reclaim waits for the final drop.
 */
void
vn_lock_unpin(struct vnode *vp)
{
	int do_wakeup;

	vnode_interlock_enter(vp);
	do_wakeup = vn_lockcount_drop_locked(vp);
	mtx_leave(&vp->v_interlock);
	if (do_wakeup)
		wakeup(&vp->v_lockcount);
}

/*
 * The vnode must be pinned before the kernel lock is dropped. The caller
 * already protects the vnode and its private data. The pin supplies neither a
 * reference nor a filesystem lock. Fail without waiting if reclaim has
 * started. vclean waits for successful pins before draining the lock or
 * freeing private data.
 */
int
vn_lock_pin(struct vnode *vp)
{
	int error = 0;

	vnode_interlock_enter(vp);
	if (vp->v_lflag & VXLOCK)
		error = ENOENT;
	else if (vp->v_lockcount == UINT_MAX)
		error = EAGAIN;
	else
		vp->v_lockcount++;
	mtx_leave(&vp->v_interlock);
	return error;
}

/*
 * I/O or this thread's read registration retains identity through the inode
 * callback and unlock. Other callers take a pin: vn_lock drops it after
 * VOP_LOCK and rechecks VXLOCK. Retained operations keep it through unlock.
 */
static int
vn_lock_common(struct vnode *vp, int flags, int operation,
    struct vn_lock_guard *guard)
{
	int error;
	const struct vops *ops = NULL;
	struct vop_lock_args a;
	int retained = guard != NULL, supported, acquired = 1;
	int protected = 0, pinned;

#ifdef UPC
	protected = vn_identity_held(vp);
#endif

	if (retained) {
		memset(guard, 0, sizeof(*guard));
		if (vp == NULL || operation < VN_LOCK_WRITE ||
		    operation > VN_LOCK_PAGER_WRITE ||
		    (flags != (LK_SHARED | LK_NOWAIT | LK_RECURSEFAIL) &&
		    flags != (LK_EXCLUSIVE | LK_NOWAIT | LK_RECURSEFAIL) &&
		    !(protected && operation == VN_LOCK_GETATTR &&
		    flags == (LK_SHARED | LK_RECURSEFAIL))) ||
		    (operation != VN_LOCK_GETATTR &&
		    (flags & LK_SHARED)) ||
		    (operation == VN_LOCK_GETATTR && !(flags & LK_SHARED)))
			return EINVAL;
	}

	do {
		pinned = 0;
		if (!protected)
			vnode_interlock_enter(vp);
		if (!protected && (vp->v_lflag & VXLOCK)) {
			if (retained) {
				mtx_leave(&vp->v_interlock);
				return ENOENT;
			}
			/*
			 * NOWAIT also applies while vnode teardown blocks new
			 * operations.
			 */
			if (flags & LK_NOWAIT) {
				mtx_leave(&vp->v_interlock);
				return (EBUSY);
			}
			vp->v_lflag |= VXWANT;
			msleep_nsec(vp, &vp->v_interlock, PINOD, "vn_lock", INFSLP);
			mtx_leave(&vp->v_interlock);
			error = ENOENT;
		} else {
			if (retained) {
				ops = vp->v_op;
				supported = 0;
				if (ops != NULL &&
				    ops->vop_lock != NULL && ops->vop_unlock != NULL) {
					switch (operation) {
#ifdef UPC
					case VN_LOCK_WRITE:
						supported = uvm_pc_write_mpsafe() &&
						    (ops->vop_flags &
						    VOP_WRITE_MPSAFE) && ops->vop_write != NULL;
						break;
					case VN_LOCK_FAULT:
						/*
						 * Remote LOGICAL faults need
						 * more than individual VOP
						 * locks. Shared I/O can keep
						 * GETATTR from revalidating
						 * EOF.
						 */
						supported = uvm_pc_write_mpsafe() &&
						    (ops->vop_flags &
						    VOP_PAGE_MPSAFE) &&
						    ops->vop_pageprepare != NULL &&
						    ops->vop_pageio != NULL &&
						    ((ops->vop_pageio_mode ==
						    VNODE_PAGEIO_PHYSICAL &&
						    ops->vop_pagemap != NULL) ||
						    vn_logical_mpsafe(ops));
						break;
					case VN_LOCK_GETATTR:
						supported = (ops->vop_flags &
						    (VOP_GETATTR_MPSAFE | VOP_LOCK_MPSAFE)) ==
						    (VOP_GETATTR_MPSAFE | VOP_LOCK_MPSAFE) &&
						    ops->vop_getattr != NULL &&
						    ops->vop_islocked != NULL;
						break;
#endif
					case VN_LOCK_PAGER_READ:
						supported = (ops->vop_flags &
						    VOP_READ_PAGER_MPSAFE) &&
						    ops->vop_read != NULL &&
						    ops->vop_islocked != NULL;
#ifdef UPC
						/*
						 * File-backed cache faults must
						 * protect page preparation.
						 */
						if (supported &&
						    vn_pageio_mode(vp) != VNODE_PAGEIO_NONE)
							supported = 0;
#endif
						break;
					case VN_LOCK_PAGER_WRITE:
						supported = (ops->vop_flags &
						    VOP_WRITE_PAGER_MPSAFE) &&
						    ops->vop_write != NULL &&
						    ops->vop_islocked != NULL;
#ifdef UPC
						if (supported &&
						    vn_pageio_mode(vp) != VNODE_PAGEIO_NONE)
							supported = 0;
#endif
						break;
					default:
						break;
					}
				}
				if (!supported || vp->v_type != VREG) {
					if (!protected)
						mtx_leave(&vp->v_interlock);
					return ENOENT;
				}
			}
			if (!protected) {
				/* Drop the lock before retrying on overflow. */
				if (vp->v_lockcount == UINT_MAX) {
					mtx_leave(&vp->v_interlock);
					return EAGAIN;
				}
				vp->v_lockcount++;
				pinned = 1;
				mtx_leave(&vp->v_interlock);
			}

			if (retained) {
				if (operation == VN_LOCK_GETATTR &&
				    VOP_ISLOCKED(vp) == LK_EXCLUSIVE) {
					acquired = 0;
					error = 0;
				} else {
					a.a_vp = vp;
					a.a_flags = flags;
					error = (ops->vop_lock)(&a);
				}
				if (error == 0) {
					guard->vg_vp = vp;
					guard->vg_ops = ops;
					guard->vg_acquired = acquired;
					guard->vg_pinned = pinned;
					return 0;
				}
			} else
				error = VOP_LOCK(vp, flags);

			if (pinned)
				error = vn_lock_finish(vp, error);
			if (error == 0)
				return (0);
		}
	} while ((flags & (LK_RETRY | LK_NOWAIT)) == LK_RETRY);
	return (error);
}

int
vn_lock(struct vnode *vp, int flags)
{

	return vn_lock_common(vp, flags, 0, NULL);
}

int
vn_lock_vop(struct vnode *vp, int flags, int operation,
    struct vn_lock_guard *guard)
{

	if (guard == NULL)
		return EINVAL;
	return vn_lock_common(vp, flags, operation, guard);
}

void
vn_unlock_vop(struct vn_lock_guard *guard)
{
	struct vop_unlock_args a;
	struct vnode *vp;
	const struct vops *ops;
	int pinned;

	KASSERT(guard != NULL && guard->vg_vp != NULL);
	if (guard == NULL || guard->vg_vp == NULL)
		return;
	vp = guard->vg_vp;
	ops = guard->vg_ops;
	pinned = guard->vg_pinned;
	KASSERT(ops == vp->v_op && ops->vop_unlock != NULL);
#ifdef UPC
	KASSERT(pinned || vn_identity_held(vp));
#endif
	if (guard->vg_acquired) {
		a.a_vp = vp;
		(void)(ops->vop_unlock)(&a);
	}
	/* Drop only a pin this operation took for its identity protection. */
	memset(guard, 0, sizeof(*guard));
	if (pinned)
		vn_lock_unpin(vp);
}

/*
 * Close drops both the writer count and vnode reference once. Advisory unlock
 * is handled separately. The vnode callback supplies its required locking.
 * Retrying after the close completes would drop the references twice.
 */
int
vn_closefile(struct file *fp, struct proc *p)
{
	struct vnode *vp = fp->f_data;
	struct flock lf;
	int held;

	if (ISSET(READ_ONCE(fp->f_iflags), FIF_HASLOCK)) {
		held = vfs_kernel_enter();
		lf.l_whence = SEEK_SET;
		lf.l_start = 0;
		lf.l_len = 0;
		lf.l_type = F_UNLCK;
		(void)VOP_ADVLOCK(vp, (caddr_t)fp, F_UNLCK, &lf, F_FLOCK);
		if (held)
			KERNEL_UNLOCK();
	}
	return vn_close(vp, fp->f_flag, fp->f_cred, p);
}

int
vn_kqfilter(struct file *fp, struct knote *kn)
{
	int error;

	KERNEL_LOCK();
	error = VOP_KQFILTER(fp->f_data, fp->f_flag, kn);
	KERNEL_UNLOCK();
	return (error);
}

int
vn_seek(struct file *fp, off_t *offset, int whence, struct proc *p)
{
	struct ucred *cred = p->p_ucred;
	struct vnode *vp = fp->f_data;
	struct vattr vattr;
	off_t newoff;
	int error = 0;
	int special, lockvnode = 1;
#ifdef UPC
	off_t filesize;
	int lockoffset, cachedsize = 0;
#endif

	if (vp->v_type == VFIFO)
		return (ESPIPE);

#ifdef UPC
	lockoffset = vp->v_type == VREG || vp->v_type == VDIR;
	if (lockoffset) {
		rw_enter_write(&fp->f_offsetlock);
		/* These seeks only change the shared file offset. */
		lockvnode = whence != SEEK_SET && whence != SEEK_CUR;
		if (whence == SEEK_END && vn_seek_cached_size(vp, &filesize)) {
			lockvnode = 0;
			cachedsize = 1;
		}
	}
#endif
	if (lockvnode)
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);

	if (vp->v_type == VCHR)
		special = 1;
	else
		special = 0;

	switch (whence) {
	case SEEK_CUR:
		newoff = fp->f_offset + *offset;
		break;
	case SEEK_END:
#ifdef UPC
		if (cachedsize) {
			newoff = *offset + filesize;
			break;
		}
#endif
#ifndef UPC
		KERNEL_LOCK();
#endif
		error = VOP_GETATTR(vp, &vattr, cred, p);
#ifndef UPC
		KERNEL_UNLOCK();
#endif
		if (error)
			goto out;
		newoff = *offset + (off_t)vattr.va_size;
		break;
	case SEEK_SET:
		newoff = *offset;
		break;
	default:
		error = EINVAL;
		goto out;
	}
	if (!special && newoff < 0) {
		error = EINVAL;
		goto out;
	}
	mtx_enter(&fp->f_mtx);
	fp->f_offset = newoff;
#ifdef UPC
	if (fp->f_readahead != NULL) {
		WRITE_ONCE(fp->f_readahead->fra_readnext, -1);
		if (fp->f_readahead->fra_generation != ULONG_MAX)
			fp->f_readahead->fra_generation++;
		vn_readahead_reset(fp);
	}
#endif
	mtx_leave(&fp->f_mtx);
	*offset = newoff;

out:
	if (lockvnode) {
		/* The vnode pin lasts until inode unlock returns. */
		KERNEL_LOCK();
		VOP_UNLOCK(vp);
		KERNEL_UNLOCK();
	}
#ifdef UPC
	if (lockoffset)
		rw_exit_write(&fp->f_offsetlock);
#endif
	return (error);
}

/*
 * Common code for vnode access operations.
 */

/* Check if a directory can be found inside another in the hierarchy */
int
vn_isunder(struct vnode *lvp, struct vnode *rvp, struct proc *p)
{
	int error;

	error = vfs_getcwd_common(lvp, rvp, NULL, NULL, MAXPATHLEN/2, 0, p);

	if (!error)
		return (1);

	return (0);
}
