/*	$OpenBSD: ffs_vnops.c,v 1.103 2025/03/27 23:30:54 tedu Exp $	*/
/*	$NetBSD: ffs_vnops.c,v 1.7 1996/05/11 18:27:24 mycroft Exp $	*/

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
 *	@(#)ffs_vnops.c	8.10 (Berkeley) 8/10/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sched.h>
#include <sys/resourcevar.h>
#include <sys/kernel.h>
#include <sys/stat.h>
#include <sys/buf.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/malloc.h>
#include <sys/signalvar.h>
#include <sys/pool.h>
#include <sys/event.h>
#include <sys/specdev.h>

#ifdef UPC
#include <sys/atomic.h>
#endif

#include <miscfs/fifofs/fifo.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/ufsmount.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>

#include <uvm/uvm_extern.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#endif

const struct vops ffs_vops = {
	.vop_lookup	= ufs_lookup,
	.vop_create	= ufs_create,
	.vop_mknod	= ufs_mknod,
	.vop_open	= ufs_open,
	.vop_close	= ufs_close,
	.vop_access	= ufs_access,
	.vop_getattr	= ufs_getattr,
	.vop_setattr	= ufs_setattr,
	.vop_read	= ffs_read,
	.vop_write	= ffs_write,
	.vop_flags = VOP_FSYNC_MPSAFE | VOP_FPL_LOOKUP | VOP_READ_DIR_MPSAFE |
	    VOP_LOOKUP_MPSAFE | VOP_NAMESPACE_MPSAFE | VOP_LOCK_MPSAFE |
	    VOP_METADATA_MPSAFE |
	    VOP_READ_PAGER_MPSAFE | VOP_WRITE_PAGER_MPSAFE |
	    VOP_CLOSE_MPSAFE | VOP_INACTIVE_MPSAFE | VOP_RECLAIM_MPSAFE |
#ifdef BIO_PROVIDER_ENABLED
	    VOP_FSYNC_LAZY_MPSAFE |
#endif
	    0,
	.vop_ioctl	= ufs_ioctl,
	.vop_kqfilter	= ufs_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= ffs_fsync,
	.vop_remove	= ufs_remove,
	.vop_link	= ufs_link,
	.vop_rename	= ufs_rename,
	.vop_mkdir	= ufs_mkdir,
	.vop_rmdir	= ufs_rmdir,
	.vop_symlink	= ufs_symlink,
	.vop_readdir	= ufs_readdir,
	.vop_readlink	= ffs_readlink,
	.vop_abortop	= vop_generic_abortop,
	.vop_inactive	= ufs_inactive,
	.vop_reclaim	= ffs_reclaim,
	.vop_lock	= ufs_lock,
	.vop_unlock	= ufs_unlock,
	.vop_bmap	= ufs_bmap,
	.vop_strategy	= ufs_strategy,
	.vop_print	= ufs_print,
	.vop_islocked	= ufs_islocked,
	.vop_pathconf	= ufs_pathconf,
	.vop_advlock	= ufs_advlock,
	.vop_bwrite	= vop_generic_bwrite
};

const struct vops ffs_specvops = {
	.vop_close	= ufsspec_close,
	.vop_access	= ufs_access,
	.vop_getattr	= ufs_getattr,
	.vop_setattr	= ufs_setattr,
	.vop_read	= ufsspec_read,
	.vop_write	= ufsspec_write,
	.vop_fsync	= ffs_fsync,
	.vop_inactive	= ufs_inactive,
	.vop_reclaim	= ffs_reclaim,
	.vop_lock	= ufs_lock,
	.vop_unlock	= ufs_unlock,
	.vop_print	= ufs_print,
	.vop_islocked	= ufs_islocked,

	/* XXX: Keep in sync with spec_vops */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_open	= spec_open,
	.vop_ioctl	= spec_ioctl,
	.vop_kqfilter	= spec_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_remove	= vop_generic_badop,
	.vop_link	= vop_generic_badop,
	.vop_rename	= vop_generic_badop,
	.vop_mkdir	= vop_generic_badop,
	.vop_rmdir	= vop_generic_badop,
	.vop_symlink	= vop_generic_badop,
	.vop_readdir	= vop_generic_badop,
	.vop_readlink	= vop_generic_badop,
	.vop_abortop	= vop_generic_badop,
	.vop_bmap	= vop_generic_bmap,
	.vop_strategy	= spec_strategy,
	.vop_pathconf	= spec_pathconf,
	.vop_advlock	= spec_advlock,
	.vop_bwrite	= vop_generic_bwrite,
};

#ifdef FIFO
const struct vops ffs_fifovops = {
	.vop_close	= ufsfifo_close,
	.vop_access	= ufs_access,
	.vop_getattr	= ufs_getattr,
	.vop_setattr	= ufs_setattr,
	.vop_read	= ufsfifo_read,
	.vop_write	= ufsfifo_write,
	.vop_fsync	= ffs_fsync,
	.vop_inactive	= ufs_inactive,
	.vop_reclaim	= ffsfifo_reclaim,
	.vop_lock	= ufs_lock,
	.vop_unlock	= ufs_unlock,
	.vop_print	= ufs_print,
	.vop_islocked	= ufs_islocked,
	.vop_bwrite	= vop_generic_bwrite,

	/* XXX: Keep in sync with fifo_vops */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_open	= fifo_open,
	.vop_ioctl	= fifo_ioctl,
	.vop_kqfilter	= fifo_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_remove	= vop_generic_badop,
	.vop_link	= vop_generic_badop,
	.vop_rename	= vop_generic_badop,
	.vop_mkdir	= vop_generic_badop,
	.vop_rmdir	= vop_generic_badop,
	.vop_symlink	= vop_generic_badop,
	.vop_readdir	= vop_generic_badop,
	.vop_readlink	= vop_generic_badop,
	.vop_abortop	= vop_generic_badop,
	.vop_bmap	= vop_generic_bmap,
	.vop_strategy	= vop_generic_badop,
	.vop_pathconf	= fifo_pathconf,
	.vop_advlock	= fifo_advlock
};
#endif /* FIFO */

/*
 * The metadata dispatcher retains the inode and mount policy through copyout.
 */
int
ffs_readlink(void *v)
{
	struct vop_readlink_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct uio *uio = ap->a_uio;
	struct buf *bp;
	char *data;
	off_t left;
	int error = 0, available, count;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vp->v_type == VLNK);

	if (DIP(ip, size) < ip->i_ump->um_maxsymlinklen)
		return ufs_readlink(v);
	if (uio->uio_rw != UIO_READ || uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;
	while (uio->uio_resid != 0) {
		left = DIP(ip, size) - uio->uio_offset;
		if (left <= 0)
			break;
		bp = NULL;
		error = bread(vp, lblkno(ip->i_fs, uio->uio_offset),
		    ip->i_fs->fs_bsize, &bp);
		if (error != 0) {
			if (bp != NULL)
				brelse(bp);
			break;
		}
		data = (char *)bp->b_data + blkoff(ip->i_fs, uio->uio_offset);
		available = ip->i_fs->fs_bsize - bp->b_resid -
		    blkoff(ip->i_fs, uio->uio_offset);
		if (available <= 0) {
			brelse(bp);
			break;
		}
		count = MIN((off_t)available, left);
		count = MIN((size_t)count, uio->uio_resid);
		ip->i_ci.ci_lastr = lblkno(ip->i_fs, uio->uio_offset);
		error = uiomove(data, count, uio);
		brelse(bp);
		if (error != 0)
			break;
	}
	if (!(vp->v_mount->mnt_flag & MNT_NOATIME) ||
	    (UFS_INODE_FLAGS(ip) & (IN_CHANGE | IN_UPDATE)))
		UFS_INODE_SET(ip, IN_ACCESS);
	return error;
}

int
ffs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp;
	struct inode *ip;
	struct uio *uio;
	struct fs *fs;
	struct buf *bp;
	daddr_t lbn, nextlbn;
	off_t bytesinfile;
	int size, xfersize, blkoffset;
	int error, pager, dirread, kernel_io;

	vp = ap->a_vp;
	pager = (ap->a_ioflag & IO_PAGER_READ) != 0;
	dirread = (ap->a_ioflag & IO_DIRREAD) != 0;
	kernel_io = pager || dirread;
	ip = VTOI(vp);
	uio = ap->a_uio;
	if (pager) {
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		KASSERT((ap->a_ioflag & IO_VMIO) != 0);
		KASSERT(uio->uio_rw == UIO_READ &&
		    uio->uio_segflg == UIO_SYSSPACE && vp->v_type == VREG);
	}

	if (dirread) {
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE && vp->v_type == VDIR);
		KASSERT((ap->a_ioflag & IO_NODELOCKED) != 0);
		KASSERT(uio->uio_rw == UIO_READ &&
		    uio->uio_segflg == UIO_SYSSPACE && uio->uio_offset >= 0);
	}

#ifdef DIAGNOSTIC
	if (uio->uio_rw != UIO_READ)
		panic("ffs_read: mode");
	if (vp->v_type == VLNK) {
		if (DIP(ip, size) < ip->i_ump->um_maxsymlinklen)
			panic("ffs_read: short symlink");
	} else if (vp->v_type != VREG && vp->v_type != VDIR)
		panic("ffs_read: type %d", vp->v_type);
#endif
	fs = ip->i_fs;
	if (uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;

	for (error = 0, bp = NULL; uio->uio_resid > 0; bp = NULL) {
		if ((bytesinfile = DIP(ip, size) - uio->uio_offset) <= 0)
			break;
		lbn = lblkno(fs, uio->uio_offset);
		nextlbn = lbn + 1;
		size = fs->fs_bsize;
		blkoffset = blkoff(fs, uio->uio_offset);
		xfersize = fs->fs_bsize - blkoffset;
		if (uio->uio_resid < xfersize)
			xfersize = uio->uio_resid;
		if (bytesinfile < xfersize)
			xfersize = bytesinfile;

		if (lblktosize(fs, nextlbn) >= DIP(ip, size))
			error = bread(vp, lbn, size, &bp);
		else if (lbn - 1 == ip->i_ci.ci_lastr ||
		    uio->uio_resid > xfersize) {
			/*
			 * Building an optional cluster can invoke callbacks
			 * that require the kernel lock.
			 */
			if (kernel_io)
				KERNEL_LOCK();
			error = bread_cluster(vp, lbn, size, &bp);
			if (kernel_io)
				KERNEL_UNLOCK();
		} else
			error = bread(vp, lbn, size, &bp);
		if (error)
			break;
		/*
		 * The exclusive inode lock also protects the sequential read
		 * hint.
		 */
		ip->i_ci.ci_lastr = lbn;

		/*
		 * We should only get a nonzero b_resid on an I/O error.
		 * If a short read did not report an error, do not let
		 * uiomove() copy uninitialized data.
		 */
		size -= bp->b_resid;
		if (size <= blkoffset)
			break;
		size -= blkoffset;
		if (size < xfersize)
			xfersize = size;
		/*
		 * For kernel I/O the destination is a pager page or the
		 * private directory buffer.
		 */
		error = uiomove(bp->b_data + blkoffset, xfersize, uio);
		if (error)
			break;
		brelse(bp);
	}
	if (bp != NULL)
		brelse(bp);
	/* The mount lock protects this policy update. */
	if (kernel_io)
		KERNEL_LOCK();
	if (!(vp->v_mount->mnt_flag & MNT_NOATIME) ||
	    (UFS_INODE_FLAGS(ip) & (IN_CHANGE | IN_UPDATE)))
		UFS_INODE_SET(ip, IN_ACCESS);
	if (kernel_io)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Vnode op for writing.
 */
int
ffs_write(void *v)
{
	struct vop_write_args *ap = v;
	struct vnode *vp;
	struct uio *uio;
	struct inode *ip;
	struct fs *fs;
	struct buf *bp;
	daddr_t lbn;
	off_t osize;
	int blkoffset, error, extended, flags, ioflag, ioerror, size, xfersize;
	int recorded, io_recorded, pager;
	size_t resid;
	ssize_t overrun;

	extended = 0;
	ioflag = ap->a_ioflag;
	pager = (ioflag & IO_PAGER_WRITE) != 0;
	uio = ap->a_uio;
	if (ioflag & IO_WBPROGRESS)
		uio->uio_wb_done = 0;
	if (ioflag & IO_WBERROR)
		uio->uio_wb_error = 0;
	vp = ap->a_vp;
	ip = VTOI(vp);
	if (pager) {
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		KASSERT(vp->v_type == VREG && uio->uio_rw == UIO_WRITE);
		KASSERT(uio->uio_segflg == UIO_SYSSPACE);
		KASSERT((ioflag & (IO_VMIO|IO_NOLIMIT)) == (IO_VMIO|IO_NOLIMIT));
		KASSERT((ioflag & (IO_APPEND|IO_UNIT|IO_SYNC)) == 0);
		/*
		 * This path cannot extend the file, roll back a write or
		 * unlock the caller's vnode.
		 */
		if (uio->uio_offset < 0 || uio->uio_offset > DIP(ip, size) ||
		    uio->uio_resid > DIP(ip, size) - uio->uio_offset)
			return EAGAIN;
	}

#ifdef DIAGNOSTIC
	if (uio->uio_rw != UIO_WRITE)
		panic("ffs_write: mode");
#endif

	/*
	 * If writing 0 bytes, succeed and do not change
	 * update time or file offset (standards compliance)
	 */
	if (uio->uio_resid == 0)
		return (0);

	switch (vp->v_type) {
	case VREG:
		if (ioflag & IO_APPEND)
			uio->uio_offset = DIP(ip, size);
		if ((DIP(ip, flags) & APPEND) && uio->uio_offset != DIP(ip, size))
			return (EPERM);
		/* FALLTHROUGH */
	case VLNK:
		break;
	case VDIR:
		if ((ioflag & IO_SYNC) == 0)
			panic("ffs_write: nonsync dir write");
		break;
	default:
		panic("ffs_write: type %d", vp->v_type);
	}

	fs = ip->i_fs;
	if (uio->uio_offset < 0 ||
	    (u_int64_t)uio->uio_offset + uio->uio_resid > fs->fs_maxfilesize)
		return (EFBIG);

	/* do the filesize rlimit check */
	if ((error = vn_fsizechk(vp, uio, ioflag, &overrun)))
		return (error);

	resid = uio->uio_resid;
	osize = DIP(ip, size);
	flags = ioflag & IO_SYNC ? B_SYNC : 0;

	for (error = 0; uio->uio_resid > 0;) {
		lbn = lblkno(fs, uio->uio_offset);
		blkoffset = blkoff(fs, uio->uio_offset);
		xfersize = fs->fs_bsize - blkoffset;
		if (uio->uio_resid < xfersize)
			xfersize = uio->uio_resid;
		if (fs->fs_bsize > xfersize)
			flags |= B_CLRBUF;
		else
			flags &= ~B_CLRBUF;

		/* Allocation, quota and rollback use their existing locking. */
		if (pager)
			KERNEL_LOCK();
		if (ioflag & IO_WBERROR)
			error = ffs_balloc_report(ip, uio->uio_offset, xfersize,
			    ap->a_cred, flags, &bp, &recorded);
		else
			error = UFS_BUF_ALLOC(ip, uio->uio_offset, xfersize,
			    ap->a_cred, flags, &bp);
		if (error != 0) {
			if (pager)
				KERNEL_UNLOCK();
			if (ioflag & IO_WBERROR)
				uio->uio_wb_error = recorded;
			break;
		}
		if (uio->uio_offset + xfersize > DIP(ip, size)) {
			UFS_SET_SIZE(ip, uio->uio_offset + xfersize);
			uvm_vnp_setsize(vp, DIP(ip, size));
			extended = 1;
		}
		/*
		 * Pager output copies its saved data. Uncaching the vnode here
		 * could wait for that same output.
		 */
		if ((ioflag & IO_VMIO) == 0)
			(void)uvm_vnp_uncache(vp);
		if (pager)
			KERNEL_UNLOCK();

		/* The claimed buffer validates only its completed prefix. */
		size = blksize(fs, ip, lbn) - bp->b_resid;
		if (size <= blkoffset) {
			brelse(bp);
			error = EIO;
			break;
		}
		size -= blkoffset;
		if (size < xfersize)
			xfersize = size;

		error = uiomove(bp->b_data + blkoffset, xfersize, uio);
		/*
		 * If the buffer is not already filled and we encounter an
		 * error while trying to fill it, we have to clear out any
		 * garbage data from the pages instantiated for the buffer.
		 * If we do not, a failed uiomove() during a write can leave
		 * the prior contents of the pages exposed to a userland mmap.
		 *
		 * Note that we don't need to clear buffers that were
		 * allocated with the B_CLRBUF flag set.
                 */
		if (error != 0 && !(flags & B_CLRBUF))
			memset(bp->b_data + blkoffset, 0, xfersize);
		if (error == 0 && xfersize != 0)
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);

		if (ioflag & IO_NOCACHE)
			bp->b_flags |= B_NOCACHE;

		if (ioflag & IO_SYNC) {
			ioerror = bwrite_report(bp,
			    (ioflag & IO_WBERROR) ? &io_recorded : NULL);
			if (error == 0) {
				error = ioerror;
				if (ioflag & IO_WBERROR)
					uio->uio_wb_error = io_recorded;
			}
		} else if (xfersize + blkoffset == fs->fs_bsize) {
			bawrite(bp);
		} else
			bdwrite(bp);

		/* Credit only a whole, successfully handed-off buffer image. */
		if (error == 0 && (ioflag & IO_WBPROGRESS))
			uio->uio_wb_done = resid - uio->uio_resid;
		if (error || xfersize == 0)
			break;
	}
	/*
	 * The usual credential checks and knote notifications apply here too.
	 */
	if (pager)
		KERNEL_LOCK();
	/*
	 * If we successfully wrote any data, and we are not the superuser
	 * we clear the setuid and setgid bits as a precaution against
	 * tampering.
	 */
	if (resid > uio->uio_resid && ap->a_cred && ap->a_cred->cr_uid != 0 &&
	    !vnoperm(vp))
		DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
	if (resid > uio->uio_resid)
		VN_KNOTE(vp, NOTE_WRITE | (extended ? NOTE_EXTEND : 0));
	if (error) {
		if (ioflag & IO_UNIT) {
			(void)UFS_TRUNCATE(ip, osize,
			    ioflag & IO_SYNC, ap->a_cred);
			uio->uio_offset -= resid - uio->uio_resid;
			uio->uio_resid = resid;
			if (ioflag & IO_WBPROGRESS)
				uio->uio_wb_done = 0;
		}
	} else if (resid > uio->uio_resid && (ioflag & IO_SYNC)) {
		error = UFS_UPDATE(ip, 1);
#ifdef UPC
		if (error == 0)
			error = ffs_sync_dev_cache(vp->v_mount);
#endif
	}
	/* correct the result for writes clamped by vn_fsizechk() */
	uio->uio_resid += overrun;
	if (pager)
		KERNEL_UNLOCK();
	return (error);
}

#ifdef UPC
/*
 * Kernel fsync still returns a saved data error before later errors. File and
 * mapping callers use their own error sequence after this callback and still
 * issue the drive-cache barrier.
 */
static int
ffs_fsync_dev_cache(struct vnode *vp, int flags)
{
	int error;

	if ((flags & VFSYNC_OBSERVE) == 0) {
		error = vbioerror(vp);
		if (error != 0)
			return (error);
	}
	return ffs_sync_dev_cache(vp->v_mount);
}
#endif

/*
 * The exclusive inode lock keeps the inode valid. Callers without the kernel
 * lock also retain a mount update reference while using filesystem geometry.
 * An asynchronous inode update can fail and leave an older clean buffer in the
 * cache. Only a comparison with the current inode can establish that no update
 * is needed.
 */
static int
ffs_fsync_clean(struct inode *ip)
{
	struct vnode *vp = ITOV(ip);
	struct fs *fs = ip->i_fs;
	struct buf *bp;
	size_t inodesize;
	int pending, same, slot;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE || vnode_reclaiming(vp));

	if (!buf_vlist_empty(vp, BUF_VLIST_DIRTY) || vnumoutput(vp) != 0)
		return (0);
	mtx_enter(&ip->i_mtx);
	pending = UFS_INODE_FLAGS(ip) & (IN_ACCESS | IN_CHANGE | IN_UPDATE |
	    IN_MODIFIED | IN_LAZYMOD);
	mtx_leave(&ip->i_mtx);
	if (pending || fs->fs_bsize <= 0 || fs->fs_bsize > MAXPHYS)
		return (0);
	slot = ino_to_fsbo(fs, ip->i_number);
#ifdef FFS2
	if (ip->i_ump->um_fstype == UM_UFS2)
		inodesize = sizeof(*ip->i_din2);
	else
#endif
		inodesize = sizeof(*ip->i_din1);
	if (slot < 0 || (size_t)slot >= fs->fs_bsize / inodesize)
		return (0);
	bp = buf_getclean(ip->i_devvp,
	    fsbtodb(fs, ino_to_fsba(fs, ip->i_number)), fs->fs_bsize);
	if (bp == NULL)
		return (0);

	/*
	 * The comparison covers deferred timestamps as well as the current
	 * inode.
	 */
	mtx_enter(&ip->i_mtx);
	same = (UFS_INODE_FLAGS(ip) & (IN_ACCESS | IN_CHANGE | IN_UPDATE |
	    IN_MODIFIED | IN_LAZYMOD)) == 0 && ip->i_effnlink == DIP(ip, nlink);
	if (same) {
#ifdef FFS2
		if (ip->i_ump->um_fstype == UM_UFS2)
			same = memcmp(ip->i_din2,
			    (struct ufs2_dinode *)bp->b_data + slot,
			    sizeof(*ip->i_din2)) == 0;
		else
#endif
			same = memcmp(ip->i_din1,
			    (struct ufs1_dinode *)bp->b_data + slot,
			    sizeof(*ip->i_din1)) == 0;
	}
	mtx_leave(&ip->i_mtx);
	brelse(bp);
	return (same);
}

/*
 * Synch an open file.
 */
static int
ffs_fsync_impl(void *v)
{
	static const struct timeval dirty_interval = { 2, 0 };
	static struct timeval dirty_last;
	struct vop_fsync_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct buf *bp;
	struct buf_walk walk;
	u_int mntflags;
	int s, error, passes, skipmeta, present, held;

	/* The dispatcher checks the callback and holds the vnode reference. */
	if (ap->a_flags & VFSYNC_ADMITTED) {
		KASSERT(vp->v_type == VREG || vp->v_type == VDIR ||
		    vp->v_type == VLNK);
		KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	} else
		KERNEL_ASSERT_LOCKED();

#ifdef UPC
	if (uvm_pc_enabled(vp)) {
		int pageflush_flags = UVM_PC_SYNC;

		if (ap->a_flags & VFSYNC_ADMITTED)
			pageflush_flags |= UVM_PC_ADMITTED;
		if (ap->a_waitfor == MNT_LAZY)
			error = uvm_pc_flush_lazy(vp);
		else
			/*
			 * MNT_NOWAIT also covers the whole object. The output
			 * queues cannot hold an arbitrarily large dirty file,
			 * and waiting for a slot while holding this vnode can
			 * block a nested provider. This path completes the
			 * data inline. The metadata below still uses the
			 * caller's wait mode.
			 */
			error = uvm_pc_flush(vp, 0, 0, pageflush_flags);
		if (error != 0)
			return (error);
	}
#endif

	if (ap->a_waitfor == MNT_WAIT && ffs_fsync_clean(ip)) {
#ifdef UPC
		/* Clean memory does not imply a stable drive cache. */
		return ffs_fsync_dev_cache(vp, ap->a_flags);
#else
		return (0);
#endif
	}

	/*
	 * Flush all dirty buffers associated with a vnode.
	 */
	passes = NIADDR + 1;
	skipmeta = 0;
	if (ap->a_waitfor == MNT_WAIT)
		skipmeta = 1;
loop:
	error = 0;
	buf_walk_init(&walk, vp, BUF_VLIST_DIRTY);
	while (buf_walk_next(&walk, &bp)) {
		if (bp == NULL)
			goto pause;
		/* A waiting fsync first flushes data buffers only. */
		if ((bp->b_flags & B_DELWRI) == 0)
			panic("ffs_fsync: not dirty");
		if (skipmeta && bp->b_lblkno < 0) {
			buf_unclaim(bp);
			goto pause;
		}

		/*
		 * Both helpers keep the original buffer claim until they
		 * return.
		 */
		bufcache_take(bp);
		buf_acquire(bp);
		/*
		 * On our final pass through, do all I/O synchronously
		 * so that we can find out if our flush is failing
		 * because of write errors.
		 */
		if (ap->a_waitfor == MNT_LAZY)
			bawrite_background(bp);
		else if (passes > 0 || ap->a_waitfor != MNT_WAIT)
			(void)bawrite(bp);
		else
			error = bwrite(bp);
		/* An asynchronous callback may already have released bp. */
		if (error != 0)
			break;
pause:
		buf_walk_pause(&walk);
	}
	buf_walk_done(&walk);
	if (error != 0)
		return (error);
	if (skipmeta) {
		skipmeta = 0;
		goto loop;
	}
	if (ap->a_waitfor == MNT_WAIT) {
		s = splbio();
		vwaitforio(vp, 0, "ffs_fsync", INFSLP);

		/*
		 * Ensure that any filesystem metadata associated
		 * with the vnode has been written.
		 */
		splx(s);
		/*
		 * A dirty buffer may already be claimed when it has no
		 * registered output yet. This wait lets those claims finish
		 * before counting any retry. A wakeup alone cannot count as a
		 * failed pass or restart the scan.
		 */
		if (vp->v_type != VBLK) {
			do {
				(void)buf_vlist_wait(vp, BUF_VLIST_DIRTY,
				    BUF_VWAIT_BUSY, 0, INFSLP, &present);
			} while (present);
			/*
			 * A dirty buffer can start output after the first
			 * wait.
			 */
			s = splbio();
			vwaitforio(vp, 0, "ffs_fsync", INFSLP);
			splx(s);
		}
		if (!buf_vlist_empty(vp, BUF_VLIST_DIRTY)) {
			/*
			 * I/O can reach a mounted block device while its vnode
			 * is locked, so repeatedly flushing it need not empty
			 * the dirty list. On asynchronous mounts bwrite can
			 * also leave delayed writes. For every other
			 * non-device vnode the final synchronous pass should
			 * leave no dirty buffers.
			 */
			if (passes > 0) {
				passes -= 1;
				goto loop;
			}
			if (vp->v_type != VBLK) {
				if (vfs_mount_read_enter(vp->v_mount, &mntflags))
					vfs_mount_read_leave(vp->v_mount);
				else
					mntflags =
					    READ_ONCE(vp->v_mount->mnt_flag);
				if ((mntflags & MNT_ASYNC) == 0) {
					/*
					 * Rate limit only the diagnostic.
					 * Each failed flush still returns EIO.
					 */
					held = vfs_kernel_enter();
					if (ratecheck(&dirty_last, &dirty_interval))
						vprint("ffs_fsync: dirty buffers remain", vp);
					if (held)
						KERNEL_UNLOCK();
					return (EIO);
				}
			}
		}
	}
	error = UFS_UPDATE(VTOI(vp), ap->a_waitfor == MNT_WAIT);
#ifdef UPC
	if (error == 0 && ap->a_waitfor == MNT_WAIT)
		error = ffs_fsync_dev_cache(vp, ap->a_flags);
#endif
	return error;
}

int
ffs_fsync(void *v)
{
#ifdef UPC
	struct vop_fsync_args *ap = v;
	struct uvm_vnode *uvn = NULL;
	int error;

	if (ap->a_waitfor != MNT_LAZY)
		uvn = uvm_pc_fsync_enter(ap->a_vp);
	error = ffs_fsync_impl(v);
	uvm_pc_fsync_leave(uvn);
	return error;
#else
	return ffs_fsync_impl(v);
#endif
}

/* Lock-status readers retain only the inode storage, not its other data. */
static void
ffs_inode_smr_free(void *arg)
{
	pool_put(&ffs_ino_pool, arg);
}

/*
 * Reclaim an inode so that it can be used for other purposes.
 */
int
ffs_reclaim(void *v)
{
	struct vop_reclaim_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	int error;

	if ((error = ufs_reclaim(vp)) != 0)
		return (error);

	/*
	 * Reclaim has drained filesystem operations and private-data pins.
	 * Stop new lock-status readers before freeing the inode storage.
	 */
	if (!vnode_reclaiming(vp)) {
		KERNEL_ASSERT_LOCKED();
		KASSERT(vp->v_lflag & VXLOCK);
	}
	SMR_PTR_SET_LOCKED(&vp->v_data, NULL);
	ufs_bmap_destroy(ip);

	if (ip->i_din1 != NULL) {
#ifdef FFS2
		if (ip->i_ump->um_fstype == UM_UFS2)
			pool_put(&ffs_dinode2_pool, ip->i_din2);
		else
#endif
			pool_put(&ffs_dinode1_pool, ip->i_din1);
	}

	/* Only i_lock remains accessible to existing SMR readers. */
	smr_init(&ip->i_smr);
	smr_call(&ip->i_smr, ffs_inode_smr_free, ip);

	return (0);
}

#ifdef FIFO
int
ffsfifo_reclaim(void *v)
{
	fifo_reclaim(v);
	return (ffs_reclaim(v));
}
#endif
