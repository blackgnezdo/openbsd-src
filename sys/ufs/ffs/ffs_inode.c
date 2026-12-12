/*	$OpenBSD: ffs_inode.c,v 1.83 2024/02/03 18:51:58 beck Exp $	*/
/*	$NetBSD: ffs_inode.c,v 1.10 1996/05/11 18:27:19 mycroft Exp $	*/

/*
 * Copyright (c) 1982, 1986, 1989, 1993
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
 *	@(#)ffs_inode.c	8.8 (Berkeley) 10/19/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/buf.h>
#include <sys/vnode.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/resourcevar.h>

#include <uvm/uvm_extern.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#endif

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <ufs/ffs/ffs_cgcache.h>

int ffs_indirtrunc(struct inode *, daddr_t, daddr_t, daddr_t, int, long *);

union ffs_inode_image {
	struct ufs1_dinode d1;
#ifdef FFS2
	struct ufs2_dinode d2;
#endif
};

/*
 * The caller holds the buffer busy. Check the input and saved slot before
 * changing any bytes. Pack from the saved image so a concurrent inode change
 * cannot alter it.
 */
static int
ffs_inode_image_pack(struct buf *bp, int size, int slot, const void *image,
    size_t image_len)
{
	if (size <= 0 || bp->b_data == NULL || bp->b_resid != 0 ||
	    bp->b_bcount != size || bp->b_bufsize < size || image_len == 0 ||
	    image_len > (size_t)size || (size_t)size % image_len != 0 ||
	    slot < 0 || (size_t)slot >= (size_t)size / image_len) {
		bp->b_flags |= B_INVAL;
		return EIO;
	}

	memcpy((char *)bp->b_data + (size_t)slot * image_len, image, image_len);
	return 0;
}

/*
 * Update the access, modified, and inode change times as specified by the
 * IN_ACCESS, IN_UPDATE, and IN_CHANGE flags respectively. The IN_MODIFIED
 * flag is used to specify that the inode needs to be updated but that the
 * times have already been set.  The IN_LAZYMOD flag is used to specify
 * that the inode needs to be updated at some point, by reclaim if not
 * in the course of other changes; this is used to defer writes just to
 * update device timestamps.  If waitfor is set, then wait for the disk
 * write of the inode to complete.
 */
int
ffs_update(struct inode *ip, int waitfor)
{
	struct vnode *vp, *devvp;
	struct fs *fs;
	struct buf *bp;
	union ffs_inode_image image;
	size_t image_len;
	daddr_t blkno;
	u_int mntflags;
	int error, size, slot, update;
#ifdef MULTIPROCESSOR
	int metadata_locked = 0, unlocked;
#ifdef BIO_PROVIDER_ENABLED
	int policy = 0;
#endif
#endif

	vp = ITOV(ip);
	/* Reclaim records the calling process while draining the inode lock. */
	if (rrw_status(&ip->i_lock) != RW_WRITE && !vnode_reclaiming(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(vp->v_lflag & VXLOCK);
	}
	/*
	 * The lazy callback holds a vnode pin and the exclusive inode lock.
	 * Inactive can write an inode with its mode cleared. Reclaim has
	 * already stopped new users and drained existing ones. The mount
	 * policy reference and i_mtx are released before buffer I/O. If policy
	 * reads are closed the kernel lock is taken before i_mtx and dropped
	 * after the snapshot. Waiting and inactive callers keep their original
	 * kernel lock depth.
	 */
#ifdef MULTIPROCESSOR
	unlocked = !_kernel_lock_held();
	if (unlocked) {
		KASSERT(!cold && panicstr == NULL);
#ifdef BIO_PROVIDER_ENABLED
		if (vfs_mount_read_enter(vp->v_mount, &mntflags))
			policy = 1;
		else
#endif
		{
			KERNEL_LOCK();
			metadata_locked = 1;
			mntflags = vp->v_mount->mnt_flag;
		}
	} else
#endif
	{
		KERNEL_ASSERT_LOCKED();
		mntflags = vp->v_mount->mnt_flag;
	}

	/*
	 * A single critical section copies the fields and clears their update
	 * flags.
	 */
	mtx_enter(&ip->i_mtx);
	(void)ufs_itimes_locked(vp, mntflags);
	update = (UFS_INODE_FLAGS(ip) & IN_MODIFIED) != 0 || waitfor != 0;
	if (update) {
		UFS_INODE_CLEAR(ip, IN_MODIFIED | IN_LAZYMOD);
		fs = ip->i_fs;
		/*
		 * Old-format UID and GID corrections apply to the dinode being
		 * copied.
		 */
		if (fs->fs_magic == FS_UFS1_MAGIC &&
		    fs->fs_inodefmt < FS_44INODEFMT) {
			ip->i_din1->di_ouid = ip->i_ffs1_uid;
			ip->i_din1->di_ogid = ip->i_ffs1_gid;
		}
		devvp = ip->i_devvp;
		blkno = fsbtodb(fs, ino_to_fsba(fs, ip->i_number));
		size = fs->fs_bsize;
		slot = ino_to_fsbo(fs, ip->i_number);
		/*
		 * The exclusive inode lock or reclaim drain stabilizes the
		 * image.
		 */
		if (ip->i_effnlink != DIP(ip, nlink))
			panic("ffs_update: bad link cnt");
#ifdef FFS2
		if (ip->i_ump->um_fstype == UM_UFS2) {
			image.d2 = *ip->i_din2;
			image_len = sizeof(image.d2);
		} else
#endif
		{
			image.d1 = *ip->i_din1;
			image_len = sizeof(image.d1);
		}
	}
	mtx_leave(&ip->i_mtx);
#ifdef MULTIPROCESSOR
#ifdef BIO_PROVIDER_ENABLED
	if (policy)
		vfs_mount_read_leave(vp->v_mount);
#endif
	if (metadata_locked)
		KERNEL_UNLOCK();
#endif
	if (!update)
		return (0);

	error = bread(devvp, blkno, size, &bp);
	if (error == 0)
		error = ffs_inode_image_pack(bp, size, slot, &image, image_len);
	if (error) {
		brelse(bp);
		goto out;
	}

	if (waitfor == FFS_UPDATE_FORCE)
		/* Allocation rollback needs the unlink on disk before reuse. */
		bp->b_flags |= B_NOCACHE;
	/*
	 * bwrite applies the mounted device's asynchronous write policy,
	 * including the fallback path.
	 */
	if (waitfor != 0)
		error = bwrite(bp);
	else
		bdwrite(bp);
	/*
	 * Buffer output handles device completion and can release bp before
	 * returning. On synchronous error, restore the inode update flags
	 * without touching bp.
	 */
out:
	if (error != 0)
		/* The current inode still needs an on-disk update. */
		UFS_INODE_SET(ip, IN_MODIFIED);
	return (error);
}

#define	SINGLE	0	/* index of single indirect block */
#define	DOUBLE	1	/* index of double indirect block */
#define	TRIPLE	2	/* index of triple indirect block */

/*
 * Truncate the inode oip to at most length size, freeing the
 * disk blocks.
 */
static int ffs_truncate_common(struct inode *, off_t, int, struct ucred *,
    int *);
static int ffs_truncate_work(struct inode *, off_t, int, struct ucred *,
    int *, int);
#ifdef UPC
static int ffs_indirtrunc_report(struct inode *, daddr_t, daddr_t, daddr_t,
    int, long *, int *);
#endif
int
ffs_truncate(struct inode *ip, off_t length, int flags, struct ucred *cred)
{
	return ffs_truncate_common(ip, length, flags, cred, NULL);
}

#ifdef UPC
/* Only UPC shrink rollback uses the saved error details. */
int
ffs_truncate_report(struct inode *ip, off_t length, int flags,
    struct ucred *cred, int *recorded)
{
	KASSERT(recorded != NULL);
	KASSERT(uvm_pc_enabled(ITOV(ip)) && ITOV(ip)->v_type == VREG);
	KASSERT(length >= 0 && length < DIP(ip, size));
	return ffs_truncate_common(ip, length, flags, cred, recorded);
}
#endif

static int
ffs_truncate_locked(struct inode *ip, off_t length, int flags, struct ucred *cred,
    int *recorded, int admitted)
{
	off_t start;
	int error;

	if (recorded != NULL)
		*recorded = 0;

	/*
	 * A mount reference keeps geometry valid across cylinder-group waits
	 * and rollback.
	 */
	ffs_cgcache_hold(ip->i_ump);

	/* Every removed descendant lies at or beyond this cut. */
	if (length < 0 || DIP(ip, size) > LLONG_MAX)
		ufs_bmap_update_begin(ip);
	else {
		start = MIN(length, (off_t)DIP(ip, size));
		ufs_bmap_update_range(ip, lblkno(ip->i_fs, start), LLONG_MAX);
	}
	error = ffs_truncate_work(ip, length, flags, cred, recorded, admitted);
	if (error != 0)
		ufs_bmap_invalidate(ip);
	ufs_bmap_update_end(ip);
	ffs_cgcache_release(ip->i_ump);
	return (error);
}

static int
ffs_truncate_common(struct inode *ip, off_t length, int flags, struct ucred *cred,
    int *recorded)
{
	struct vnode *vp = ITOV(ip);
	struct mount *mp = vp->v_mount;
	int held = 0, admitted = 0, result;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);

	/* Inactive and rollback both try the lock without waiting. */
	if (!cold && panicstr == NULL && mp != NULL)
		admitted = vfs_mount_read_enter(mp, NULL);
	if (!admitted)
		held = vfs_kernel_enter();
	result = ffs_truncate_locked(ip, length, flags, cred, recorded,
	    admitted);
	if (admitted)
		vfs_mount_read_leave(mp);
	if (held)
		KERNEL_UNLOCK();
	return result;
}

/*
 * Classic mapped files retain uvn_flush and text-detach compatibility.
 * The inode excludes activation of a newly allocated, invalid VM object.
 */
static void
ffs_truncate_vm(struct vnode *vp, off_t length, int uncache)
{
	if (vnode_uvm(vp) == NULL && READ_ONCE(vp->v_exec_refs) == 0 &&
	    (READ_ONCE(vp->v_flag) & VTEXT) == 0)
		return;
	uvm_vnp_setsize(vp, length);
	if (uncache)
		(void)uvm_vnp_uncache(vp);
}


static int
ffs_truncate_work(struct inode *oip, off_t length, int flags, struct ucred *cred,
    int *recorded, int admitted __unused)
{
	struct vnode *ovp;
	daddr_t lastblock;
	daddr_t bn, lbn, lastiblock[NIADDR], indir_lbn[NIADDR];
	daddr_t oldblks[NDADDR + NIADDR], newblks[NDADDR + NIADDR] __unused;
	struct fs *fs;
	struct buf *bp;
	int offset, size, level;
	long count, nblocks, vflags, blocksreleased = 0;
	int i, aflags, error, allerror = 0;
#ifdef UPC
	int error_recorded;
#endif
	off_t osize;

	if (length < 0)
		return (EINVAL);
	ovp = ITOV(oip);

	if (ovp->v_type != VREG &&
	    ovp->v_type != VDIR &&
	    ovp->v_type != VLNK)
		return (0);

	if (DIP(oip, size) == length)
		return (0);

	if (ovp->v_type == VLNK &&
	    DIP(oip, size) < oip->i_ump->um_maxsymlinklen) {
#ifdef DIAGNOSTIC
		if (length != 0)
			panic("ffs_truncate: partial truncate of symlink");
#endif
		memset(SHORTLINK(oip), 0, (size_t) DIP(oip, size));
		UFS_SET_SIZE(oip, 0);
		UFS_INODE_SET(oip, IN_CHANGE | IN_UPDATE);
		return (UFS_UPDATE(oip, 1));
	}

	if ((error = getinoquota(oip)) != 0)
		return (error);

	fs = oip->i_fs;
	if (length > fs->fs_maxfilesize)
		return (EFBIG);

	oip->i_ci.ci_lasta = oip->i_ci.ci_clen 
	    = oip->i_ci.ci_cstart = oip->i_ci.ci_lastw = 0;
#ifdef UPC
	/*
	 * Invalidate sequential write history on every attempted size
	 * change.
	 */
	if (ovp->v_type == VREG)
		oip->i_writeend_valid = oip->i_writeseq = 0;
#endif

	osize = DIP(oip, size);
#ifdef UPC
	if (uvm_pc_enabled(ovp)) {
		/*
		 * Block reuse must wait for faults and page I/O using the old
		 * extent.
		 */
		error = uvm_pc_resize_begin(ovp, length,
		    lblktosize(fs, lblkno(fs, MIN(osize, length))));
		if (error != 0)
			return (error);
		if (osize < length) {
			error = ffs_prepare_page_backing(ovp, length - 1, 1, length, cred,
			    B_CLRBUF | ((flags & IO_SYNC) ? B_SYNC : 0));
			/*
			 * Expanding a fragment may already have increased the
			 * file size.
			 */
			ffs_page_resize_commit(ovp, DIP(oip, size));
			if (error != 0)
				return (error);
			if (flags & IO_SYNC) {
				error = uvm_pc_flush(ovp, osize,
				    ffs_page_flush_end(ovp, length) - osize,
				    UVM_PC_SYNC |
				    (admitted ? UVM_PC_ADMITTED : 0));
				if (error != 0)
					return (error);
			}
			UFS_INODE_SET(oip, IN_CHANGE | IN_UPDATE);
			return (UFS_UPDATE(oip, 1));
		}
		error = ffs_truncate_page_tail(oip, length, cred, flags,
		    &allerror, recorded);
		if (error != 0) {
			uvm_pc_resize_abort(ovp);
			return (error);
		}
		/*
		 * Keep pageout excluded until all removed extents are released.
		 */
		goto freeblocks;
	}
#endif
	/*
	 * Lengthen the size of the file. We must ensure that the
	 * last byte of the file is allocated. Since the smallest
	 * value of osize is 0, length will be at least 1.
	 */
	if (osize < length) {
		aflags = B_CLRBUF;
		if (flags & IO_SYNC)
			aflags |= B_SYNC;
		error = UFS_BUF_ALLOC(oip, length - 1, 1, 
				   cred, aflags, &bp);
		if (error)
			return (error);
		UFS_SET_SIZE(oip, length);
		ffs_truncate_vm(ovp, length, 1);
		if (aflags & B_SYNC)
			allerror = bwrite(bp);
		else
			bawrite(bp);
		UFS_INODE_SET(oip, IN_CHANGE | IN_UPDATE);
		error = UFS_UPDATE(oip, 1);
		return (allerror ? allerror : error);
	}
	/*
	 * Shorten the size of the file. If the file is not being
	 * truncated to a block boundary, the contents of the
	 * partial block following the end of the file must be
	 * zero'ed in case it ever becomes accessible again because
	 * of subsequent file growth. Directories however are not
	 * zero'ed as they should grow back initialized to empty.
	 */
	offset = blkoff(fs, length);
	if (offset == 0) {
		UFS_SET_SIZE(oip, length);
		ffs_truncate_vm(ovp, length, 0);
	} else {
		lbn = lblkno(fs, length);
		aflags = B_CLRBUF;
		if (flags & IO_SYNC)
			aflags |= B_SYNC;
		error = UFS_BUF_ALLOC(oip, length - 1, 1,
				   cred, aflags, &bp);
		if (error)
			return (error);
		UFS_SET_SIZE(oip, length);
		ffs_truncate_vm(ovp, length, 1);
		size = blksize(fs, oip, lbn);
		if (ovp->v_type != VDIR)
			memset(bp->b_data + offset, 0, size - offset);
		buf_adjcnt(bp, size);
		if (aflags & B_SYNC)
			allerror = bwrite(bp);
		else
			bawrite(bp);
	}
#ifdef UPC
freeblocks:
#endif
	/*
	 * Calculate index into inode's block list of
	 * last direct and indirect blocks (if any)
	 * which we want to keep.  Lastblock is -1 when
	 * the file is truncated to 0.
	 */
	lastblock = lblkno(fs, length + fs->fs_bsize - 1) - 1;
	lastiblock[SINGLE] = lastblock - NDADDR;
	lastiblock[DOUBLE] = lastiblock[SINGLE] - NINDIR(fs);
	lastiblock[TRIPLE] = lastiblock[DOUBLE] - NINDIR(fs) * NINDIR(fs);
	nblocks = btodb(fs->fs_bsize);

	/*
	 * Update file and block pointers on disk before we start freeing
	 * blocks.  If we crash before free'ing blocks below, the blocks
	 * will be returned to the free list.  lastiblock values are also
	 * normalized to -1 for calls to ffs_indirtrunc below.
	 */
	for (level = TRIPLE; level >= SINGLE; level--) {
		oldblks[NDADDR + level] = DIP(oip, ib[level]);
		if (lastiblock[level] < 0) {
			DIP_ASSIGN(oip, ib[level], 0);
			lastiblock[level] = -1;
		}
	}

	for (i = 0; i < NDADDR; i++) {
		oldblks[i] = DIP(oip, db[i]);
		if (i > lastblock)
			DIP_ASSIGN(oip, db[i], 0);
	}

	UFS_INODE_SET(oip, IN_CHANGE | IN_UPDATE);
	if ((error = UFS_UPDATE(oip, 1)) != 0 && allerror == 0) {
		allerror = error;
		if (recorded != NULL)
			*recorded = 0;
	}

	/*
	 * Having written the new inode to disk, save its new configuration
	 * and put back the old block pointers long enough to process them.
	 * Note that we save the new block configuration so we can check it
	 * when we are done.
	 */
	for (i = 0; i < NDADDR; i++) {
		newblks[i] = DIP(oip, db[i]);
		DIP_ASSIGN(oip, db[i], oldblks[i]);
	}

	for (i = 0; i < NIADDR; i++) {
		newblks[NDADDR + i] = DIP(oip, ib[i]);
		DIP_ASSIGN(oip, ib[i], oldblks[NDADDR + i]);
	}

	UFS_SET_SIZE(oip, osize);
	/*
	 * UPC retains surviving object pages. Only metadata buffers remain.
	 */
	vflags = ((length > 0 && !uvm_pc_enabled(ovp)) ? V_SAVE : 0) |
	    V_SAVEMETA;
	error = vinvalbuf(ovp, vflags, cred, curproc, 0, INFSLP);
	if (allerror == 0) {
		allerror = error;
		/* UPC skips V_SAVE: this is only a buffer-wait result. */
		if (recorded != NULL)
			*recorded = 0;
	}

	/*
	 * Indirect blocks first.
	 */
	indir_lbn[SINGLE] = -NDADDR;
	indir_lbn[DOUBLE] = indir_lbn[SINGLE] - NINDIR(fs) - 1;
	indir_lbn[TRIPLE] = indir_lbn[DOUBLE] - NINDIR(fs) * NINDIR(fs) - 1;
	for (level = TRIPLE; level >= SINGLE; level--) {
		bn = DIP(oip, ib[level]);
		if (bn != 0) {
#ifdef UPC
			error = ffs_indirtrunc_report(oip, indir_lbn[level],
			    fsbtodb(fs, bn), lastiblock[level], level, &count,
			    &error_recorded);
#else
			error = ffs_indirtrunc(oip, indir_lbn[level],
			    fsbtodb(fs, bn), lastiblock[level], level, &count);
#endif
			if (error && allerror == 0) {
				allerror = error;
#ifdef UPC
				if (recorded != NULL)
					*recorded = error_recorded;
#endif
			}
			blocksreleased += count;
			if (lastiblock[level] < 0) {
				DIP_ASSIGN(oip, ib[level], 0);
				(void)ffs_blkfree(oip, bn, fs->fs_bsize);
				blocksreleased += nblocks;
			}
		}
		if (lastiblock[level] >= 0)
			goto done;
	}

	/*
	 * All whole direct blocks or frags.
	 */
	for (i = NDADDR - 1; i > lastblock; i--) {
		long bsize;

		bn = DIP(oip, db[i]);
		if (bn == 0)
			continue;

		DIP_ASSIGN(oip, db[i], 0);
		bsize = blksize(fs, oip, i);
		(void)ffs_blkfree(oip, bn, bsize);
		blocksreleased += btodb(bsize);
	}
	if (lastblock < 0)
		goto done;

	/*
	 * Finally, look for a change in size of the
	 * last direct block; release any frags.
	 */
	bn = DIP(oip, db[lastblock]);
	if (bn != 0) {
		long oldspace, newspace;

		/*
		 * Calculate amount of space we're giving
		 * back as old block size minus new block size.
		 */
		oldspace = blksize(fs, oip, lastblock);
		UFS_SET_SIZE(oip, length);
		newspace = blksize(fs, oip, lastblock);
		if (newspace == 0)
			panic("ffs_truncate: newspace");
		if (oldspace - newspace > 0) {
			/*
			 * Block number of space to be free'd is
			 * the old block # plus the number of frags
			 * required for the storage we're keeping.
			 */
			bn += numfrags(fs, newspace);
			(void)ffs_blkfree(oip, bn, oldspace - newspace);
			blocksreleased += btodb(oldspace - newspace);
		}
	}
done:
#ifdef DIAGNOSTIC
	for (level = SINGLE; level <= TRIPLE; level++)
		if (newblks[NDADDR + level] != DIP(oip, ib[level]))
			panic("ffs_truncate1");
	for (i = 0; i < NDADDR; i++)
		if (newblks[i] != DIP(oip, db[i]))
			panic("ffs_truncate2");
#endif /* DIAGNOSTIC */
	/*
	 * Put back the real size.
	 */
	UFS_SET_SIZE(oip, length);
	mtx_enter(&oip->i_mtx);
	if (DIP(oip, blocks) >= blocksreleased)
		DIP_ADD(oip, blocks, -blocksreleased);
	else	/* sanity */
		DIP_ASSIGN(oip, blocks, 0);
	mtx_leave(&oip->i_mtx);
	UFS_INODE_SET(oip, IN_CHANGE);
	(void)ufs_quota_free_blocks(oip, blocksreleased, NOCRED);
#ifdef UPC
	if (uvm_pc_enabled(ovp))
		ffs_page_resize_commit(ovp, length);
#endif
	return (allerror);
}

#ifdef FFS2
#define BAP(ip, i) (((ip)->i_ump->um_fstype == UM_UFS2) ? bap2[i] : bap1[i])
#define BAP_ASSIGN(ip, i, value)					\
	do {								\
		if ((ip)->i_ump->um_fstype == UM_UFS2)			\
			bap2[i] = (value);				\
		else							\
			bap1[i] = (value);				\
	} while (0)
#else
#define BAP(ip, i) bap1[i]
#define BAP_ASSIGN(ip, i, value) do { bap1[i] = (value); } while (0)
#endif /* FFS2 */

/*
 * Release blocks associated with the inode ip and stored in the indirect
 * block bn.  Blocks are free'd in LIFO order up to (but not including)
 * lastbn.  If level is greater than SINGLE, the block is an indirect block
 * and recursive calls to indirtrunc must be used to cleanse other indirect
 * blocks.
 *
 * NB: triple indirect blocks are untested.
 */
#ifdef UPC
static int ffs_indirtrunc_work(struct inode *, daddr_t, daddr_t, daddr_t,
    int, long *, unsigned int *, int *);

int
ffs_indirtrunc(struct inode *ip, daddr_t lbn, daddr_t dbn,
    daddr_t lastbn, int level, long *countp)
{
	return ffs_indirtrunc_report(ip, lbn, dbn, lastbn, level, countp, NULL);
}

static int
ffs_indirtrunc_report(struct inode *ip, daddr_t lbn, daddr_t dbn,
    daddr_t lastbn, int level, long *countp, int *recorded)
{
	unsigned int work = 0;

	return ffs_indirtrunc_work(ip, lbn, dbn, lastbn, level, countp, &work, recorded);
}

/* One budget covers the entire recursive traversal, including parent frees. */
static int
ffs_indirtrunc_work(struct inode *ip, daddr_t lbn, daddr_t dbn,
    daddr_t lastbn, int level, long *countp, unsigned int *work,
    int *recorded)
#else
int
ffs_indirtrunc(struct inode *ip, daddr_t lbn, daddr_t dbn,
    daddr_t lastbn, int level, long *countp)
#endif
{
	int i;
	struct buf *bp;
	struct fs *fs = ip->i_fs;
	struct vnode *vp;
	void *copy = NULL;
	daddr_t nb, nlbn, last;
	long blkcount, factor;
	int nblocks, blocksreleased = 0;
	int error = 0, allerror = 0;
#ifdef UPC
	int error_recorded = 0;
#endif
	int count, limit;
	int32_t *bap1 = NULL;
#ifdef FFS2
	int64_t *bap2 = NULL;
#endif

#ifdef UPC
	if (recorded != NULL)
		*recorded = 0;
#endif
	/*
	 * Calculate index in current block of last
	 * block to be kept.  -1 indicates the entire
	 * block so we need not calculate the index.
	 */
	factor = 1;
	for (i = SINGLE; i < level; i++)
		factor *= NINDIR(fs);
	last = lastbn;
	if (lastbn > 0)
		last /= factor;
	nblocks = btodb(fs->fs_bsize);
	/*
	 * Get buffer of block pointers, zero those entries corresponding
	 * to blocks to be free'd, and update on disk copy first.  Since
	 * double(triple) indirect before single(double) indirect, calls
	 * to bmap on these blocks will fail.  However, we already have
	 * the on disk address, so we have to set the b_blkno field
	 * explicitly instead of letting bread do everything for us.
	 */
	vp = ITOV(ip);
	bp = getblk(vp, lbn, (int)fs->fs_bsize, 0, INFSLP);
	if (!(bp->b_flags & (B_DONE | B_DELWRI))) {
		curproc->p_ru.ru_inblock++;		/* pay for read */
		bio_read_start();
		bp->b_flags |= B_READ;
		if (bp->b_bcount > bp->b_bufsize)
			panic("ffs_indirtrunc: bad buffer size");
		bp->b_blkno = dbn;
		/* Collect before allocating the recursive truncation copy. */
		(void)bio_sync_prepare(bp);
		VOP_STRATEGY(bp->b_vp, bp);
		error = biowait(bp);
	}
	if (error) {
		brelse(bp);
		*countp = 0;
		return (error);
	}

#ifdef FFS2
	if (ip->i_ump->um_fstype == UM_UFS2)
		bap2 = (int64_t *)bp->b_data;
	else
#endif
		bap1 = (int32_t *)bp->b_data;

	if (lastbn != -1) {
		copy = malloc(fs->fs_bsize, M_TEMP, M_WAITOK);
		memcpy(copy, bp->b_data, fs->fs_bsize);

		for (i = last + 1; i < NINDIR(fs); i++)
			BAP_ASSIGN(ip, i, 0);

		if (!DOINGASYNC(vp)) {
#ifdef UPC
			error = bwrite_report(bp, &error_recorded);
#else
			error = bwrite(bp);
#endif
			if (error && allerror == 0) {
				allerror = error;
#ifdef UPC
				if (recorded != NULL)
					*recorded = error_recorded;
#endif
			}
		} else {
			bawrite(bp);
		}

#ifdef FFS2
		if (ip->i_ump->um_fstype == UM_UFS2)
			bap2 = (int64_t *)copy;
		else
#endif
			bap1 = (int32_t *)copy;
	}

	/*
	 * Recursively free totally unused blocks.
	 */
	for (i = NINDIR(fs) - 1, nlbn = lbn + 1 - i * factor; i > last;
	    i--, nlbn += factor) {
		nb = BAP(ip, i);
		if (nb == 0)
			continue;
		if (level > SINGLE) {
#ifdef UPC
			error = ffs_indirtrunc_work(ip, nlbn, fsbtodb(fs, nb),
			    -1, level - 1, &blkcount, work, &error_recorded);
#else
			error = ffs_indirtrunc(ip, nlbn, fsbtodb(fs, nb),
					       -1, level - 1, &blkcount);
#endif
			if (error && allerror == 0) {
				allerror = error;
#ifdef UPC
				if (recorded != NULL)
					*recorded = error_recorded;
#endif
			}
			blocksreleased += blkcount;
		}
		count = 1;
		limit = FFS_BLKFREE_BATCH;
#ifdef UPC
		limit -= *work;
#endif
		/* Adjacent leaf pointers in one CG share one bitmap update. */
		if (level == SINGLE && nb > 0 && nb < fs->fs_size) {
			daddr_t groupbase = nb - dtogd(fs, nb);
			daddr_t prev;

			while (count < limit && i - count > last) {
				prev = nb - count * fs->fs_frag;
				if (prev <= 0 || prev < groupbase ||
				    BAP(ip, i - count) != prev)
					break;
				count++;
			}
		}
		if (ffs_blkfree_run(ip, nb, count) != 0)
			count = 1;
		blocksreleased += nblocks * count;
		i -= count - 1;
		nlbn += (count - 1) * factor;
#ifdef UPC
		if (uvm_pc_enabled(vp) && (*work += count) == FFS_BLKFREE_BATCH) {
			*work = 0;
			sched_pause(yield);
		}
#endif
	}

	/*
	 * Recursively free last partial block.
	 */
	if (level > SINGLE && lastbn >= 0) {
		last = lastbn % factor;
		nb = BAP(ip, i);
		if (nb != 0) {
#ifdef UPC
			error = ffs_indirtrunc_work(ip, nlbn, fsbtodb(fs, nb),
			    last, level - 1, &blkcount, work, &error_recorded);
#else
			error = ffs_indirtrunc(ip, nlbn, fsbtodb(fs, nb),
					       last, level - 1, &blkcount);
#endif
			if (error && allerror == 0) {
				allerror = error;
#ifdef UPC
				if (recorded != NULL)
					*recorded = error_recorded;
#endif
			}
			blocksreleased += blkcount;
		}
	}
	if (copy != NULL) {
		free(copy, M_TEMP, fs->fs_bsize);
	} else {
		bp->b_flags |= B_INVAL;
		brelse(bp);
	}
		
	*countp = blocksreleased;
	return (allerror);
}
