/*	$OpenBSD: ufs_inode.c,v 1.47 2024/07/13 14:37:56 beck Exp $	*/
/*	$NetBSD: ufs_inode.c,v 1.7 1996/05/11 18:27:52 mycroft Exp $	*/

/*
 * Copyright (c) 1991, 1993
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
 *	@(#)ufs_inode.c	8.7 (Berkeley) 7/22/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/malloc.h>
#include <sys/namei.h>
#include <sys/lockf.h>

#ifdef UPC
#include <sys/atomic.h>
#endif

#include <uvm/uvm_extern.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#ifdef UFS_DIRHASH
#include <ufs/ufs/dir.h>
#include <ufs/ufs/dirhash.h>
#endif

/*
 * Last reference to an inode. If necessary, write or delete it.
 */
int
ufs_inactive(void *v)
{
	struct vop_inactive_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	mode_t mode;
	u_int mntflags;
	int error = 0;
	int held, recycle;
#ifdef DIAGNOSTIC
	extern int prtactive;

	if (prtactive && READ_ONCE(vp->v_usecount) != 0) {
		held = vfs_kernel_enter();
		vprint("ufs_inactive: pushing active", vp);
		if (held)
			KERNEL_UNLOCK();
	}
#endif

	/*
	 * Ignore inodes related to stale file handles.
	 */
	if (ip->i_din1 == NULL || DIP(ip, mode) == 0)
		goto out;

	/* The inode lock keeps the mount attached through this snapshot. */
	if (vfs_mount_read_enter(vp->v_mount, &mntflags))
		vfs_mount_read_leave(vp->v_mount);
	else {
		held = vfs_kernel_enter();
		mntflags = vp->v_mount->mnt_flag;
		if (held)
			KERNEL_UNLOCK();
	}
	if (DIP(ip, nlink) <= 0 && (mntflags & MNT_RDONLY) == 0) {
		if (getinoquota(ip) == 0)
			(void)ufs_quota_free_inode(ip, NOCRED);

		/*
		 * inactive holds the inode exclusively after the last use and
		 * before free-list insertion. Truncating a regular file can
		 * attach and detach a VM reference. A temporary vnode
		 * reference prevents that detach from entering inactive again
		 * or calling vref on a zero count. v_interlock protects taking
		 * that reference and its matching release before the usual
		 * vrecycle check. The reference is needed even if another
		 * thread still has one because that thread can release it
		 * during inactive. No lookup can acquire the first use while
		 * inactive runs.
		 */
		vnode_interlock_enter(vp);
		KASSERT(vp->v_inactcount != 0 || (vp->v_lflag & VXLOCK));
		KASSERT((READ_ONCE(vp->v_bioflag) & VBIOONFREELIST) == 0);
		vusecount_inc(vp);
		mtx_leave(&vp->v_interlock);
		error = UFS_TRUNCATE(ip, (off_t)0, 0, NOCRED);
		vnode_interlock_enter(vp);
		vusecount_dec(vp);
		mtx_leave(&vp->v_interlock);

		DIP_ASSIGN(ip, rdev, 0);
		mode = DIP(ip, mode);
		DIP_ASSIGN(ip, mode, 0);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);

		UFS_INODE_FREE(ip, ip->i_number, mode);
	}

	if (UFS_INODE_FLAGS(ip) &
	    (IN_ACCESS | IN_CHANGE | IN_MODIFIED | IN_UPDATE)) {
		UFS_UPDATE(ip, 0);
	}
out:
	/* Free-list placement clears VBIOERROR without recycling this inode. */
	if (vp->v_tag == VT_UFS)
		ufs_bmap_invalidate(ip);
	/* No private inode access is permitted after the unlock callback. */
	recycle = ip->i_din1 == NULL || DIP(ip, mode) == 0;
	VOP_UNLOCK(vp);

	/*
	 * If we are done with the inode, reclaim it
	 * so that it can be reused immediately.
	 */
	if (recycle) {
		held = vfs_kernel_enter();
		vrecycle(vp, ap->a_p);
		if (held)
			KERNEL_UNLOCK();
	}

	return (error);
}

/*
 * Reclaim an inode so that it can be used for other purposes.
 */
int
ufs_reclaim(struct vnode *vp)
{
	struct inode *ip;
#ifdef DIAGNOSTIC
	int held;

	extern int prtactive;

	if (prtactive && READ_ONCE(vp->v_usecount) != 0) {
		held = vfs_kernel_enter();
		vprint("ufs_reclaim: pushing active", vp);
		if (held)
			KERNEL_UNLOCK();
	}
#endif

	if (!vnode_reclaiming(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(vp->v_lflag & VXLOCK);
	}
	ip = VTOI(vp);
	/*
	 * Cancelled waiters wake and the inode leaves the hash before its
	 * storage is freed.
	 */
	lf_purge(&ip->i_lockf);

	/* The final timestamps are written after the inode is drained. */
	if (ip->i_din1 != NULL) {
		if (UFS_INODE_FLAGS(ip) & IN_LAZYMOD)
			UFS_INODE_SET(ip, IN_MODIFIED);
		if (UFS_INODE_FLAGS(ip) &
		    (IN_ACCESS | IN_CHANGE | IN_UPDATE | IN_MODIFIED))
			UFS_UPDATE(ip, 0);
	}

	/*
	 * Remove the inode from its hash chain.
	 */
	ufs_ihashrem(ip);
	/*
	 * Purge old data structures associated with the inode.
	 */
	cache_purge(vp);

	if (ip->i_devvp) {
		vrele(ip->i_devvp);
	}
#ifdef UFS_DIRHASH
	if (vp->v_type == VDIR && ip->i_dirhash != NULL)
		ufsdirhash_free(ip);
#endif
	ufs_quota_delete(ip);
	return (0);
}

/*
 * The exclusive inode lock serializes size changes with directory operations.
 * i_mtx serializes FFS event readers and getattr snapshots. Ext2 still uses
 * the kernel lock. The UPC event list has its own mutex, taken after i_mtx.
 * Notification follows the size change.
 */
void
ufs_setsize(struct inode *ip, u_int64_t size)
{
#ifdef EXT2FS
	int held;
#endif
#ifdef UPC
	struct vnode *vp = ITOV(ip);
	struct vnode_event *ve;
#endif

#ifdef EXT2FS
	if (ip->i_ump->um_fstype == UM_EXT2FS) {
		held = vfs_kernel_enter();
		DIP_ASSIGN(ip, size, size);
		if (held)
			KERNEL_UNLOCK();
		return;
	}
#endif
	mtx_enter(&ip->i_mtx);
#ifdef UPC
#ifdef DIAGNOSTIC
	/* Reload updates size. Provider I/O uses its own guard. */
	if (uvm_pc_enabled(vp) && DIP(ip, size) != size &&
	    !vn_is_backing_file(vp))
		VN_IO_ASSERT_EXCLUSIVE(vp);
#endif
	ve = uvm_pc_enabled(vp) ? vn_event_enter(vp) : NULL;
	if (ve != NULL) {
		DIP_ASSIGN(ip, size, size);
		ve->ve_size = size;
		vn_event_leave(vp, ve);
	} else
#endif
		DIP_ASSIGN(ip, size, size);
	mtx_leave(&ip->i_mtx);
}

#ifdef UPC
void
ufs_reload_setsize(struct inode *ip, u_int64_t size)
{
	ufs_setsize(ip, size);
}
#endif
