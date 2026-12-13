/*	$OpenBSD: ufs_ihash.c,v 1.33 2026/10/14 09:44:30 kirill Exp $	*/
/*	$NetBSD: ufs_ihash.c,v 1.3 1996/02/09 22:36:04 christos Exp $	*/

/*
 * Copyright (c) 1982, 1986, 1989, 1991, 1993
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
 *	@(#)ufs_ihash.c	8.4 (Berkeley) 12/30/93
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/atomic.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ext2fs/ext2fs_extern.h>

#include <crypto/siphash.h>

/*
 * Structures associated with inode caching.
 */
LIST_HEAD(ihashhead, inode) *ihashtbl;
u_long	ihash;		/* size of hash table - 1 */
SIPHASH_KEY ihashkey;
/* The bucket lock protects both the inode lookup and its key check. */
static struct mutex *ihashlocks;

struct ihashhead *ufs_ihash(dev_t, ufsino_t);
#define INOHASH(device, inum) ufs_ihash((device), (inum))

struct ihashhead *
ufs_ihash(dev_t dev, ufsino_t inum)
{
	SIPHASH_CTX ctx;

	SipHash24_Init(&ctx, &ihashkey);
	SipHash24_Update(&ctx, &dev, sizeof(dev));
	SipHash24_Update(&ctx, &inum, sizeof(inum));

	return (&ihashtbl[SipHash24_End(&ctx) & ihash]);
}

/*
 * Initialize inode hash table.
 */
void
ufs_ihashinit(void)
{
	u_long bucket;

	ihashtbl = hashinit(initialvnodes, M_UFSMNT, M_WAITOK, &ihash);
	ihashlocks = mallocarray(ihash + 1, sizeof(*ihashlocks),
	    M_UFSMNT, M_WAITOK | M_ZERO);
	for (bucket = 0; bucket <= ihash; bucket++)
		mtx_init(&ihashlocks[bucket], IPL_NONE);
	arc4random_buf(&ihashkey, sizeof(ihashkey));
}

/*
 * Use the device/inum pair to find the incore inode, and return a pointer
 * to it. If it is in core, but locked, wait for it.
 */

struct vnode *
ufs_ihashget(struct mount *mp, dev_t dev, ufsino_t inum, int fh)
{
	struct ihashhead *ipp = INOHASH(dev, inum);
	struct mutex *mtx = &ihashlocks[ipp - ihashtbl];
	struct inode *ip, *selected = NULL;
	struct vnode *vp = NULL;
	struct mount *selected_mount = NULL;
	const struct vops *ops = NULL;
	struct vget_state state;
	u_int vid = 0;
	int error = EAGAIN, found, held = 0;

retry:
	if (!cold && panicstr == NULL && curproc->p_vfs_admitted != mp)
		vfs_assert_busy(mp);
#ifdef MULTIPROCESSOR
	if (_kernel_lock_held() && (cold || panicstr != NULL ||
	    rw_write_held(&mp->mnt_lock)))
#endif
		goto locked;
	found = 0;
	mtx_enter(mtx);
	LIST_FOREACH(ip, ipp, i_hash) {
		if (inum != ip->i_number || dev != ip->i_dev)
			continue;
		found = 1;
		vp = ITOV(ip);
		error = vget_prepare_identity(vp, &state);
		if (error == 0) {
			selected = ip;
			vid = READ_ONCE(vp->v_id);
			selected_mount = vp->v_mount;
			ops = state.vg_ops;
		}
		break;
	}
	mtx_leave(mtx);
	if (!found) {
		vp = NULL;
		goto out;
	}
	if (error != 0) {
		/*
		 * The failed attempt kept no reference. Repeat the bucket
		 * lookup under the kernel lock. Vnode storage persists but
		 * can be recycled before vget. Accept only the identity
		 * checked below. Do not reuse the first lookup's pointer.
		 */
		if (!held)
			held = vfs_kernel_enter();
locked:
		vp = NULL;
		mtx_enter(mtx);
		LIST_FOREACH(ip, ipp, i_hash) {
			if (inum != ip->i_number || dev != ip->i_dev)
				continue;
			vp = ITOV(ip);
			selected = ip;
			vid = READ_ONCE(vp->v_id);
			selected_mount = vp->v_mount;
			ops = vp->v_op;
			break;
		}
		mtx_leave(mtx);
		if (vp == NULL)
			goto out;
		if (vget(vp, LK_EXCLUSIVE) != 0)
			goto retry;
	} else if (vget_finish(vp, &state) != 0)
		goto retry;

	/*
	 * vnode storage alone never preserves a filesystem-private inode.
	 * Use the current association only after the lock and closure check.
	 * The selected pointer is compared, never dereferenced after a wait.
	 * The outer VFS_VGET mount reference covers the change of locks and
	 * hash-miss allocation/read. It is not a remount-policy lock:
	 * mutable inode state is read only after locking the inode.
	 */
	ip = VTOI(vp);
	if (READ_ONCE(vp->v_id) != vid || vp->v_op != ops ||
		vp->v_mount != selected_mount || selected_mount != mp ||
		mp == NULL || ip == NULL || ip != selected || ITOV(ip) != vp ||
		ip->i_dev != dev || ip->i_number != inum) {
		vput(vp);
		goto retry;
	}
	/*
	 * A file handle lookup checks the link count with the inode locked.
	 * Waiting for a local open file to close could block forced unmount.
	 * An allocator must still wait for the old inode to be reclaimed.
	 */
	if (fh)
		goto out;
	/* The condition is adapted from ufs_inactive(). */
	if ((
#ifdef EXT2FS
		IS_EXT2_VNODE(vp) ? ip->i_e2fs_nlink <= 0 :
#endif
		DIP(ip, nlink) <= 0) && (mp->mnt_flag & MNT_RDONLY) == 0) {
		/* Let the inactive routine reclaim the unlinked inode. */
		vput(vp);
		if (!held)
			held = vfs_kernel_enter();
		yield();
		goto retry;
	}
out:
	if (held)
		KERNEL_UNLOCK();
	return (vp);
}

/*
 * Insert the inode into the hash table, and return it locked.
 */
int
ufs_ihashins(struct inode *ip)
{
	struct inode *curip;
	struct ihashhead *ipp = INOHASH(ip->i_dev, ip->i_number);
	struct mutex *mtx = &ihashlocks[ipp - ihashtbl];
	struct vnode *vp = ITOV(ip);
	struct mount *mp = vp->v_mount;
	dev_t dev = ip->i_dev;

	ufsino_t inum = ip->i_number;
	int error;

	KERNEL_ASSERT_LOCKED();
	error = VOP_LOCK(vp, LK_EXCLUSIVE);
	if (error != 0)
		return (error);
	if (VTOI(vp) != ip || vp->v_mount != mp) {
		VOP_UNLOCK(vp);
		return (ENOENT);
	}
	mtx_enter(mtx);
	LIST_FOREACH(curip, ipp, i_hash) {
		if (inum == curip->i_number && dev == curip->i_dev) {
			error = EEXIST;
			goto out;
		}
	}
	UFS_INODE_SET(ip, IN_HASHED);
	LIST_INSERT_HEAD(ipp, ip, i_hash);
out:
	mtx_leave(mtx);
	if (error != 0)
		VOP_UNLOCK(vp);
	return (error);
}

/*
 * Remove the inode from the hash table.
 */
void
ufs_ihashrem(struct inode *ip)
{
	struct ihashhead *ipp = INOHASH(ip->i_dev, ip->i_number);
	struct mutex *mtx = &ihashlocks[ipp - ihashtbl];
	struct vnode *vp = ITOV(ip);

	/*
	 * The reclaim path holds the inode.
	 * The bucket mutex protects its hash links.
	 */
	if (!vnode_reclaiming(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(vp->v_lflag & VXLOCK);
	}
	mtx_enter(mtx);
	if (ip->i_hash.le_prev != NULL &&
		ISSET(UFS_INODE_FLAGS(ip), IN_HASHED)) {
		LIST_REMOVE(ip, i_hash);
		UFS_INODE_CLEAR(ip, IN_HASHED);
		ip->i_hash.le_next = NULL;
		ip->i_hash.le_prev = NULL;
	}
	mtx_leave(mtx);
}
