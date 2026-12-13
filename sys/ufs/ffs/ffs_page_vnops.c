/*	$OpenBSD$	*/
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

#include <sys/atomic.h>

#include <miscfs/fifofs/fifo.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/ufsmount.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>

#include <uvm/uvm_extern.h>
#include <uvm/uvm_vnode.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>

static int ffs_read_pages(struct vop_read_args *);
static int ffs_write_pages(struct vop_write_args *);
static int ffs_copy_to_pages(struct vnode *, struct uio *, size_t, int,
    struct ucred *);
static int ffs_trim_short_write(struct vnode *, off_t, int, struct ucred *);
static int ffs_write_begin(void *);
static int ffs_write_end(void *);

static int
ffs_vop_read_pages(void *v)
{
	struct vop_read_args *ap = v;

	if (ap->a_vp->v_type != VREG)
		return (ffs_read(v));
	if (ap->a_ioflag & IO_PAGER_READ)
		return (EOPNOTSUPP);
	return (ffs_read_pages(ap));
}

static int
ffs_vop_write_pages(void *v)
{
	struct vop_write_args *ap = v;

	if (ap->a_vp->v_type != VREG)
		return (ffs_write(v));
	if (ap->a_ioflag & IO_WBPROGRESS)
		ap->a_uio->uio_wb_done = 0;
	if (ap->a_ioflag & IO_WBERROR)
		ap->a_uio->uio_wb_error = 0;
	if (ap->a_ioflag & IO_PAGER_WRITE)
		return (EOPNOTSUPP);
	return (ffs_write_pages(ap));
}

const struct vops ffs_page_vops = {
	.vop_lookup	= ufs_lookup,
	.vop_create	= ufs_create,
	.vop_mknod	= ufs_mknod,
	.vop_open	= ufs_open,
	.vop_close	= ufs_close,
	.vop_access	= ufs_access,
	.vop_getattr	= ufs_getattr,
	.vop_setattr	= ufs_setattr,
	.vop_read	= ffs_vop_read_pages,
	.vop_readahead	= ffs_readahead_pages,
	.vop_write	= ffs_vop_write_pages,
	.vop_flags = VOP_FSYNC_MPSAFE | VOP_FPL_LOOKUP | VOP_READ_DIR_MPSAFE |
	    VOP_LOOKUP_MPSAFE | VOP_NAMESPACE_MPSAFE | VOP_LOCK_MPSAFE |
	    VOP_METADATA_MPSAFE |
	    VOP_READ_PAGER_MPSAFE | VOP_WRITE_PAGER_MPSAFE |
	    VOP_CLOSE_MPSAFE | VOP_INACTIVE_MPSAFE | VOP_RECLAIM_MPSAFE |
	    VOP_GETATTR_MPSAFE |
#ifdef __HAVE_PMAP_MPSAFE_FRAME_CLAIM
	    VOP_READ_MPSAFE |
#endif
#if defined(__HAVE_PMAP_MPSAFE_FRAME_CLAIM) && defined(__HAVE_PMAP_MPSAFE_IO_COPY)
	    VOP_WRITE_MPSAFE | VOP_WRITE_STAGE_MPSAFE | VOP_PAGE_MPSAFE |
#endif
#ifdef BIO_PROVIDER_ENABLED
	    VOP_FSYNC_LAZY_MPSAFE |
#endif
	    0,
	.vop_knote = ufs_knote,
	.vop_pageio_mode = VNODE_PAGEIO_PHYSICAL,
	.vop_pageio	= ffs_vop_pageio,
	.vop_pagemap	= ffs_vop_pagemap,
	.vop_pageprepare = ffs_vop_pageprepare,
	.vop_write_begin = ffs_write_begin,
	.vop_write_end = ffs_write_end,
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

/*
 * A syscall retains shared v_iolock for its complete uio. Copying may fault,
 * so the VM releases inode, object and policy locks before touching user
 * memory. Kernel and provider callers retain their existing vnode lock.
 */
static int
ffs_read_pages(struct vop_read_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct mount *mp = vp->v_mount;
	struct uio *uio = ap->a_uio;
	struct vn_read_context *context = NULL;
	struct vop_readahead_args ahead;
	struct uvm_pc_window win;
	off_t first, filesize, progress;

	voff_t next;
	u_int mntflags, readflags = 0;
	size_t n;
	int error = 0, kernel = 0, policy = 0, inode = 0;
	int bsize, bshift, sequential, cold, single = 0;

	/* Direct callers may only initialize the original argument prefix. */
	if (ap->a_ioflag & IO_READ_CONTEXT) {
		context = ap->a_context;
		KASSERT(context != NULL && context->rc_guard != NULL &&
		    context->rc_guard->ug_vp == vp &&
		    vn_io_held(vp));
		KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);
	} else {
		KERNEL_ASSERT_LOCKED();
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		if (uio->uio_segflg != UIO_SYSSPACE)
			return EINVAL;
	}
	if ((uio->uio_segflg != UIO_USERSPACE &&
	    uio->uio_segflg != UIO_SYSSPACE) ||
	    uio->uio_rw != UIO_READ || uio->uio_offset < 0)
		return EINVAL;
	if (uio->uio_resid == 0)
		return 0;
	if (context == NULL)
		readflags = vn_read_attrflags(vp);

	/*
	 * Sample geometry and size before copying. A closed mount policy or a
	 * backing provider uses the kernel-locked path. The inode excludes
	 * provider writes during the size sample. No policy or inode lock spans
	 * a user fault, including while unmount waits for the I/O lock.
	 */
	if (context != NULL) {
		if (!vn_is_backing_file(vp))
			policy = vfs_mount_read_enter(mp, &mntflags);
		if (!policy) {
			kernel = vfs_kernel_enter();
			error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
			if (error != 0)
				goto out;
			inode = 1;
			mntflags = mp->mnt_flag;
		}
	} else
		mntflags = mp->mnt_flag;
	bsize = ip->i_fs->fs_bsize;
	bshift = ip->i_fs->fs_bshift;

	/* A cold object still gets its first size from the inode. */
	if (context == NULL || !vn_cached_size(vp, &filesize)) {
		mtx_enter(&ip->i_mtx);
		filesize = DIP(ip, size);
		mtx_leave(&ip->i_mtx);
	}
	first = uio->uio_offset;
	sequential = (ap->a_ioflag & IO_SEQUENTIAL) != 0;
	if ((ap->a_ioflag & IO_READ_HINT) == 0) {
		mtx_enter(&ip->i_mtx);
		sequential = (first >> bshift) - 1 == ip->i_ci.ci_lastr;
		mtx_leave(&ip->i_mtx);
	}
	sequential |= uio->uio_resid > bsize - (first & (bsize - 1));
	if (policy)
		vfs_mount_read_leave(mp);
	if (inode)
		VOP_UNLOCK(vp);
	if (kernel)
		KERNEL_UNLOCK();
	policy = inode = kernel = 0;

	while (uio->uio_resid != 0 && uio->uio_offset < filesize) {
		progress = uio->uio_offset;
		cold = context != NULL && context->rc_file != NULL &&
		    sequential && (vnode_uvm(vp) == NULL ||
		    uvm_pc_read_missing(vp, trunc_page((voff_t)progress)));
		n = MIN(uio->uio_resid, (single ? PAGE_SIZE : MAXBSIZE) -
		    (uio->uio_offset & PAGE_MASK));
		n = MIN(n, filesize - uio->uio_offset);
		n = vn_readahead_limit(context, uio->uio_offset, n);
		if (context != NULL)
			error = uvm_pc_read_move(vp, uio, n, ap->a_cred);
		else {
			error = uvm_pc_getrange(vp, uio->uio_offset, n,
			    UVM_PC_READONLY | UVM_PC_DIRECT, &win);
			if (error != 0 && n > PAGE_SIZE -
			    (uio->uio_offset & PAGE_MASK)) {
				single = 1;
				continue;
			}
			if (error == 0) {
				error = uvm_pc_window_move(&win, uio, n);
				uvm_pc_putrange(&win, 0);
			}
		}
		if (error != 0)
			break;
		if (context != NULL && context->rc_file != NULL)
			vn_readahead(vp, context, progress, uio->uio_offset,
			    filesize, cold);
	}

	if ((ap->a_ioflag & IO_READ_HINT) == 0 &&
	    uio->uio_offset != first) {
		mtx_enter(&ip->i_mtx);
		ip->i_ci.ci_lastr = (uio->uio_offset - 1) >> bshift;
		mtx_leave(&ip->i_mtx);
	}

	/* A syscall marks access once, after its resident and callback copies. */
	if (context == NULL)
		vn_mark_access(vp, readflags);
	if ((context == NULL || context->rc_file == NULL) &&
	    uio->uio_offset != first && error == 0 && sequential &&
	    (ap->a_ioflag & IO_BACKING_FILE) == 0 &&
	    uio->uio_offset <= LLONG_MAX - PAGE_MASK) {
		next = round_page((voff_t)uio->uio_offset);
		if (next < trunc_page((voff_t)filesize) &&
		    uvm_pc_read_missing(vp, next)) {
			if (context != NULL) {
				kernel = vfs_kernel_enter();
				vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
				inode = 1;
			}
			memset(&ahead, 0, sizeof(ahead));
			ahead.a_vp = vp;
			ahead.a_offset = uio->uio_offset;
			ahead.a_length = MIN(MAXBSIZE, MAXPHYS);
			(void)ffs_readahead_pages(&ahead);
		}
	}
out:
	if (policy)
		vfs_mount_read_leave(mp);
	if (inode)
		VOP_UNLOCK(vp);
	if (kernel)
		KERNEL_UNLOCK();
	return error;
}

/*
 * Early writeback needs two adjacent accepted write calls. The exclusive
 * vnode lock protects these offsets, independent of buffer clustering.
 * Probes and internal chunks never advance it. Pressure, aging and explicit
 * synchronization do not consult it. A miss only defers optional output.
 */
static int
ffs_write_sequential(struct inode *ip, off_t off)
{

	KASSERT(VOP_ISLOCKED(ITOV(ip)) == LK_EXCLUSIVE);
	return ip->i_writeend_valid && ip->i_writeend == off;
}

static void
ffs_record_write_end(struct inode *ip, off_t end)
{

	KASSERT(VOP_ISLOCKED(ITOV(ip)) == LK_EXCLUSIVE);
	ip->i_writeend = end;
	ip->i_writeend_valid = 1;
}

/* A stage-local policy reference never spans copy recovery or a retry wait. */
static int
ffs_write_stage_enter(struct vnode *vp, int flags)
{
	struct mount *mp = vp->v_mount;
	struct fs *fs = VTOI(vp)->i_fs;
	u_int mntflags;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);
	KERNEL_ASSERT_UNLOCKED();

	if ((flags & IO_SYNC) || !uvm_pc_write_mpsafe() ||
	    PMAP_PREFER_ALIGN() != 0 || vp->v_type != VREG ||
	    vn_pageio_mode(vp) != VNODE_PAGEIO_PHYSICAL || mp == NULL ||
	    vn_is_backing_file(vp) || !vfs_mount_read_enter(mp, &mntflags))
		return 0;
	if ((mntflags & (MNT_RDONLY | MNT_SYNCHRONOUS)) || fs->fs_ronly ||
	    fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK)) {
		vfs_mount_read_leave(mp);
		return 0;
	}
	return 1;
}

/* The entire write is checked before the first copy or change to the file. */
static int
ffs_write_begin(void *v)
{
	struct vop_write_begin_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uio *uio = ap->a_uio;
	struct vn_write_state *state = ap->a_state;
	struct uio check = *uio;
	off_t end, size;
	int error, mpsafe = state->uw_mpsafe, policy = 0;

	memset(state, 0, sizeof(*state));
	state->uw_mpsafe = mpsafe;
	if (mpsafe) {
		if (uio->uio_rw != UIO_WRITE ||
		    (uio->uio_segflg == UIO_USERSPACE &&
		    uio->uio_procp != curproc) ||
		    !ffs_write_stage_enter(vp, ap->a_ioflag))
			return EOPNOTSUPP;
		policy = 1;
		/* The inode lock keeps this object active. */
		if (!vn_cached_size(vp, &size) || size != DIP(ip, size)) {
			error = EOPNOTSUPP;
			goto out;
		}
	} else
		KERNEL_ASSERT_LOCKED();
	if (fs->fs_ronly) {
		error = EROFS;
		goto out;
	}
	if (ap->a_ioflag & IO_APPEND)
		check.uio_offset = DIP(ip, size);
	if ((DIP(ip, flags) & APPEND) && check.uio_offset != DIP(ip, size)) {
		error = EPERM;
		goto out;
	}
	if (check.uio_offset < 0 || check.uio_resid > fs->fs_maxfilesize ||
	    check.uio_offset > fs->fs_maxfilesize - check.uio_resid) {
		error = EFBIG;
		goto out;
	}
	if (mpsafe) {
		if (!(ap->a_ioflag & IO_NOLIMIT)) {
			rlim_t limit = lim_cur_proc(curproc, RLIMIT_FSIZE);

			/* Clamping and SIGXFSZ use the original locked path. */
			if (check.uio_offset >= limit ||
			    check.uio_resid > limit - check.uio_offset) {
				error = EOPNOTSUPP;
				goto out;
			}
		}
	} else {
		error = vn_fsizechk(vp, &check, ap->a_ioflag,
		    &state->uw_overrun);
		if (error != 0)
			goto out;
	}

	state->uw_size = DIP(ip, size);
	state->uw_start = check.uio_offset;
	state->uw_resid = check.uio_resid;
	state->uw_flags = ap->a_ioflag;
	if (!(ap->a_ioflag & IO_SYNC) &&
	    !(vp->v_mount->mnt_flag & MNT_SYNCHRONOUS) &&
	    fs->fs_bsize >= PAGE_SIZE && !(fs->fs_bsize & PAGE_MASK))
		state->uw_blocksize = fs->fs_bsize;
	end = check.uio_offset + check.uio_resid;
	if (end > state->uw_size) {
		error = uvm_pc_write_begin(vp,
		    lblktosize(fs, lblkno(fs, state->uw_size)), end,
		    &state->uw_object);
		if (error != 0)
			goto out;
	}

	/*
	 * All chunks use the same sequential-write decision. The offset is
	 * recorded when the write ends.
	 */
	ip->i_writeseq = ffs_write_sequential(ip, check.uio_offset);
	uio->uio_offset = check.uio_offset;
	uio->uio_resid = check.uio_resid;
	error = 0;
out:
	if (policy)
		vfs_mount_read_leave(vp->v_mount);
	return (error);
}

/*
 * The data pages have completed under the exclusive inode lock. A mapping
 * can have come from an earlier buffered write whose indirect pointers are
 * still delayed. Complete the covering leaves before their parents, then
 * let the caller write the inode. Take one buffer at a time so waiting
 * for a cleaner never holds a parent or child it may need.
 */
static int
ffs_sync_indirect_range(struct vnode *vp, off_t start, off_t end)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct indir path[NIADDR + 1];
	struct buf *bp;
	daddr_t first, last, lbn, previous, metalbn, block;
	int depth, num, level, error, run;

	first = MAX(lblkno(fs, start), NDADDR);
	last = lblkno(fs, end - 1);
	if (first > last)
		return (0);

	error = ufs_getlbns(vp, last, path, &depth);
	if (error)
		return (error);

	for (level = 1; level < depth; level++) {
		previous = 0;
		for (lbn = first; lbn <= last;
		    lbn += NINDIR(fs) - path[num - 1].in_off) {
			error = ufs_getlbns(vp, lbn, path, &num);
			if (error)
				return (error);
			if (num <= level)
				continue;
			metalbn = path[num - level].in_lbn;
			if (metalbn == previous)
				continue;
			previous = metalbn;
			if (!buf_incore(vp, metalbn))
				continue;
			/* bread calls getblk to wait for ongoing output. */
			error = bread(vp, metalbn, fs->fs_bsize, &bp);
			if (error || !ISSET(bp->b_flags, B_DELWRI)) {
				brelse(bp);
				if (error)
					return (error);
				continue;
			}
			/* Write the indirect pointer now, including on MNT_ASYNC mounts. */
			SET(bp->b_flags, B_NOCACHE);
			error = bwrite(bp);
			if (error)
				return (error);
		}
	}

	/*
	 * Async metadata failure may discard buffers. Bypass cached block runs.
	 * A retained error in another range cannot alone fail this write.
	 */
	if (vbioerror(vp)) {
		for (lbn = first; lbn <= last; lbn += run + 1) {
			error = ufs_bmaparray(vp, lbn, &block, path, &num,
			    &run);
			if (error)
				return (error);
			if (block == -1)
				return (EIO);
		}
	}
	return (0);
}

/*
 * A write past EOF can also expose zeroed bytes in the old last block
 * and in the first payload block. A sparse gap between them has no I/O.
 */
static int
ffs_sync_data_range(struct vnode *vp, off_t osize, off_t start, off_t end)
{
	struct fs *fs = VTOI(vp)->i_fs;
	off_t base, tail;
	int error;

	if (start > osize) {
		base = lblktosize(fs, lblkno(fs, start));
		tail = blkoff(fs, osize);
		if (base > osize && tail != 0) {
			error = uvm_pc_flush(vp, osize, fs->fs_bsize - tail,
			    UVM_PC_SYNC);
			if (error != 0)
				return error;
		}
		start = MAX(osize, base);
	}
	end = ffs_page_flush_end(vp, end);
	return uvm_pc_flush(vp, start, end - start, UVM_PC_SYNC);
}

/*
 * Saved data must be flushed before a retryable error can become a short
 * write.
 */
static int
ffs_sync_written(struct vnode *vp, off_t osize, int flags, off_t end,
    size_t written, int error, int *synced)
{
	off_t start = end - (off_t)written;
	int completion, mapretry;

	if (!(flags & IO_SYNC) || (error != 0 && (flags & IO_UNIT)))
		return error;

	/*
	 * Only the data setup and pre-EOF trim paths may request a private
	 * retry.
	 */
	mapretry = vp->v_writeflags & VN_IO_MAPRETRY;
	vp->v_writeflags &= ~VN_IO_MAPRETRY;
	KASSERT(written != 0);
	completion = ffs_sync_data_range(vp, osize, start, end);
	if (completion == 0)
		completion = ffs_sync_indirect_range(vp, start, end);
	if (completion == 0)
		completion = UFS_UPDATE(VTOI(vp), 1);
	if (completion == 0)
		completion = ffs_sync_dev_cache(vp->v_mount);
	vp->v_writeflags |= mapretry;
	KASSERT(completion != UVM_PC_RETRYMAP);
	if (completion == 0) {
		*synced = 1;
		return error;
	}

	/* A pre-existing hard error must not disappear during completion. */
	if (error != 0 && error != EAGAIN && error != EINTR && error != ERESTART)
		return error;

	/*
	 * The write error passes through here. A retryable completion
	 * error still reaches the user unless uw_synced is set.
	 */
	return completion;
}

static int
ffs_write_end(void *v)
{
	struct vop_write_end_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct uio *uio = ap->a_uio;
	struct vn_write_state *state = ap->a_state;
	off_t end;
	int error = ap->a_error, rollback, policy = 0;

	VN_IO_ASSERT_EXCLUSIVE(vp);

	if (state->uw_mpsafe) {
		/* Trim, rollback and retries keep their locked path. */
		if (error != 0 || state->uw_ending ||
		    !ffs_write_stage_enter(vp, state->uw_flags))
			return EOPNOTSUPP;
		policy = 1;
		end = state->uw_size;
		if (state->uw_resid > uio->uio_resid)
			end = MAX(end, uio->uio_offset);
		if (DIP(ip, size) > end) {
			error = EOPNOTSUPP;
			goto out;
		}
	} else
		KERNEL_ASSERT_LOCKED();

	if (!state->uw_ending) {
		/*
		 * An earlier chunk may already have extended the file when a
		 * later chunk runs short of pages. WRITE_END has the starting
		 * size and trims the file to the bytes the write accepted. A
		 * missing map leaves EOF and the saved state intact. The
		 * caller can drop the vnode lock and retry the trim before
		 * returning a signal error.
		 */
		if ((vp->v_writeflags & VN_IO_MAPRETRY) &&
		    !(error != 0 && (state->uw_flags & IO_UNIT))) {
			end = state->uw_size;
			if (state->uw_resid > uio->uio_resid)
				end = MAX(end, uio->uio_offset);
			rollback = ffs_trim_short_write(vp, end, state->uw_flags,
			    ap->a_cred);
			if (rollback == UVM_PC_RETRYMAP) {
				error = rollback;
				goto out;
			}
			if (rollback != 0 && (error == 0 || error == EAGAIN ||
			    error == EINTR || error == ERESTART)) {
				/*
				 * A real cleanup failure is not a short write.
				 */
				error = rollback;
				if (error == EAGAIN || error == EINTR ||
				    error == ERESTART)
					error = EIO;
			}
		}
		if (state->uw_resid > uio->uio_resid) {
			if (ap->a_cred && ap->a_cred->cr_uid != 0 && !vnoperm(vp))
				DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
			VN_KNOTE(vp, NOTE_WRITE |
			    (DIP(ip, size) > state->uw_size ? NOTE_EXTEND : 0));
			error = ffs_sync_written(vp, state->uw_size,
			    state->uw_flags, uio->uio_offset,
			    state->uw_resid - uio->uio_resid, error,
			    &state->uw_synced);
		}
		state->uw_enderror = error;
		state->uw_ending = 1;
	}
	error = state->uw_enderror;
	if (error != 0 && (state->uw_flags & IO_UNIT)) {
		rollback = ffs_trim_short_write(vp, state->uw_size,
		    state->uw_flags, ap->a_cred);
		if (rollback == UVM_PC_RETRYMAP) {
			error = rollback;
			goto out;
		}
		uio->uio_offset = state->uw_start;
		uio->uio_resid = state->uw_resid;
	}

	/*
	 * Only the bytes accepted after rollback count toward sequential write
	 * detection. A sequential writer may start output for its completed
	 * final block or a full batch of dirty pages. Random writes leave
	 * output to memory pressure, aging or an explicit sync. Adjacent
	 * chunks of a single write cannot establish a stream.
	 */
	if (state->uw_resid > uio->uio_resid) {
		ffs_record_write_end(ip, uio->uio_offset);
		if (ip->i_writeseq && !(state->uw_flags & IO_SYNC)) {
			if (blkoff(ip->i_fs, uio->uio_offset) == 0)
				(void)uvm_pc_flush_lazy(vp);
			else
				uvm_pc_writebehind(vp);
		}
	}
	ip->i_writeseq = 0;
	uio->uio_resid += state->uw_overrun;
out:
	if (policy)
		vfs_mount_read_leave(vp->v_mount);
	return (error);
}

/*
 * The copy uses prepared storage and cannot take a user fault while holding
 * the pages.
 */
static int
ffs_copy_to_pages(struct vnode *vp, struct uio *uio, size_t len, int ioflag,
    struct ucred *cred)
{
	struct inode *ip = VTOI(vp);
	struct uvm_pc_window win;
	off_t end = uio->uio_offset + len;
	size_t n, copied, first;
	int error, puterror, flags, changed, faulted, single = 0;

	while (uio->uio_offset < end) {
		n = MIN(end - uio->uio_offset,
		    (single ? PAGE_SIZE : MAXBSIZE) -
		    (uio->uio_offset & PAGE_MASK));
		flags = UVM_PC_WRITE | UVM_PC_NEEDMAP | UVM_PC_DIRECT;
		first = PAGE_SIZE - (uio->uio_offset & PAGE_MASK);
		/* A later user iovec fault must retain earlier iovec credit. */
		if (uio->uio_segflg == UIO_SYSSPACE ||
		    (uio->uio_iovcnt == 1 && uio->uio_iov->iov_len >= n)) {
			/* Edge pages retain bytes outside this write. */
			if (uio->uio_offset & PAGE_MASK)
				n = MIN(n, first);
			else if (n >= PAGE_SIZE) {
				n &= ~PAGE_MASK;
				flags |= UVM_PC_FULLWRITE;
			}
		}

		/*
		 * A synchronous provider may be completing an upper request.
		 * Try the wider reservation before falling back to one page.
		 * Other writers can wait for a full window.
		 */
		if (n > first && (ioflag & (IO_SYNC | IO_BACKING_FILE)) ==
		    (IO_SYNC | IO_BACKING_FILE))
			flags |= UVM_PC_NOWAIT;
		error = uvm_pc_getrange(vp, uio->uio_offset, n, flags, &win);
		if (error != 0 && n > first) {
			/*
			 * A partial window can still supply a prefix of this
			 * write.
			 */
			single = 1;
			continue;
		}
		if (error != 0)
			return (error);

		copied = uio->uio_resid;
#ifdef DIAGNOSTIC
		if (!(ioflag & IO_BACKING_FILE))
			VN_IO_ASSERT_EXCLUSIVE(vp);
#endif
		error = uvm_pc_window_move(&win, uio, n);
		copied -= uio->uio_resid;
		faulted = error == UVM_PC_RETRYUSER;
		changed = copied != 0 || faulted;

		puterror = uvm_pc_putrange(&win, 0);
		if (puterror != 0)
			error = puterror;
		if (changed)
			UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		if (faulted) {
			/* A failed piece can change bytes without advancing uio. */
			if (cred && cred->cr_uid != 0 && !vnoperm(vp))
				DIP_ASSIGN(ip, mode, DIP(ip, mode) &
				    ~(ISUID | ISGID));
			VN_KNOTE(vp, NOTE_WRITE);
		}
		if (error != 0)
			return (error);
	}
	return (0);
}

/* All windows and the local resize interval have been released. */
static int
ffs_trim_short_write(struct vnode *vp, off_t size, int flags, struct ucred *cred)
{
	struct inode *ip = VTOI(vp);
	int error, recorded;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (DIP(ip, size) <= size)
		return 0;
	error = ffs_truncate_report(ip, size, flags & IO_SYNC, cred,
	    &recorded);

	/*
	 * This path only shrinks. A map miss precedes EOF change and frees.
	 * Tail preparation may already have backed an in-file hole. That
	 * initialized allocation is retained and skipped by BMAP on retry.
	 */
	if (error == UVM_PC_RETRYMAP)
		return error;
	if (error != 0) {
		/*
		 * A trim error is recorded on the vnode even if the write
		 * already returned an error.
		 */
		if (recorded)
			atomic_setbits_int(&vp->v_bioflag, VBIOERROR);
		else
			vbioerror_set(vp, error);
	}
	return error;
}

/*
 * The main write path has already checked mount policy and validated the
 * write.
 */
static int
ffs_write_resident(struct vnode *vp, struct uio *uio, int flags,
    int sequential, struct uvm_object *token, int *errorp)
{
	struct inode *ip = VTOI(vp);
	off_t off = uio->uio_offset;
	u_int64_t size = DIP(ip, size);
	size_t len = uio->uio_resid;
	int hit = 0;

	if ((flags & IO_SYNC) || len == 0 ||
	    (DIP(ip, mode) & (ISUID | ISGID)) ||
	    (DIP(ip, flags) & (APPEND | IMMUTABLE)) || (vp->v_flag & VTEXT))
		return 0;
	if ((u_int64_t)off < size && len <= size - (u_int64_t)off)
		/*
		 * WRITE_END, not an internal chunk boundary,
		 * selects final output.
		 */
		hit = uvm_pc_write_resident(vp, uio, len, 0, sequential,
		    token, errorp);

	if (!hit)
		return 0;
	if (uio->uio_resid != len || *errorp == UVM_PC_RETRYUSER) {
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
		/* A failing user piece can change bytes without advancing uio. */
		if (*errorp == UVM_PC_RETRYUSER)
			vn_event_write(vp, size);
	}

	return 1;
}

/* Copy complete pages only after checking all of their existing backing. */
static int
ffs_write_existing(struct vnode *vp, struct uio *uio, int flags,
    struct ucred *cred, int *errorp)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	u_int64_t size = DIP(ip, size);
	off_t off = uio->uio_offset, end;
	size_t len = uio->uio_resid, n;
	daddr_t lbn, bn;
	int error;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	VN_IO_ASSERT_EXCLUSIVE(vp);
	KERNEL_ASSERT_UNLOCKED();

	if (vn_pageio_mode(vp) != VNODE_PAGEIO_PHYSICAL ||
	    (flags & (IO_WRITE_CHUNK | IO_SYNC)) != IO_WRITE_CHUNK ||
	    len == 0 || len > MAXBSIZE || off < 0 ||
	    (off & PAGE_MASK) || (len & PAGE_MASK) ||
	    (u_int64_t)off >= size || len > size - (u_int64_t)off ||
	    fs->fs_bsize < PAGE_SIZE || (fs->fs_bsize & PAGE_MASK) ||
	    (DIP(ip, mode) & (ISUID | ISGID)) ||
	    (DIP(ip, flags) & (APPEND | IMMUTABLE)) || (vp->v_flag & VTEXT))
		return 0;
	if (uio->uio_segflg != UIO_SYSSPACE &&
	    (uio->uio_segflg != UIO_USERSPACE || uio->uio_iovcnt != 1 ||
	    uio->uio_iov->iov_len < len))
		return 0;

	/* A refusal must precede every copy and leave the uio unchanged. */
	end = off + len;
	while (off < end) {
		lbn = lblkno(fs, off);
		n = MIN(end - off, fs->fs_bsize - blkoff(fs, off));
		if (blkoff(fs, off) + n > blksize(fs, ip, lbn))
			return 0;
		error = VOP_BMAP(vp, lbn, NULL, &bn, NULL);
		if (error != 0) {
			*errorp = error;
			return 1;
		}
		if (bn == -1)
			return 0;
		off += n;
	}

	/* The exclusive vnode lock keeps these block mappings unchanged. */
	*errorp = ffs_copy_to_pages(vp, uio, len, flags, cred);
	return 1;
}

/* A whole IO_UNIT append can finish without allocating or registering BEGIN. */
static int
ffs_write_whole_append(struct vnode *vp, struct uio *uio, int flags,
    int *errorp)
{
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uvm_pc_append append;
	off_t off = uio->uio_offset, base;
	size_t len = uio->uio_resid, bytes, blockoff;

	if (!(flags & IO_UNIT) || (flags & IO_SYNC) || len == 0 ||
	    off != DIP(ip, size) || fs->fs_bsize < PAGE_SIZE ||
	    (fs->fs_bsize & PAGE_MASK) ||
	    (DIP(ip, mode) & (ISUID | ISGID)) ||
	    (DIP(ip, flags) & (APPEND | IMMUTABLE)) || (vp->v_flag & VTEXT))
		return 0;
	blockoff = blkoff(fs, off);
	bytes = blksize(fs, ip, lblkno(fs, off));
	if (blockoff == 0 || blockoff >= bytes || len > bytes - blockoff)
		return 0;
	base = off - blockoff;
	if (!uvm_pc_append_resident(vp, uio, len, base + bytes,
	    &append, errorp))
		return 0;
	if (*errorp == 0) {
		KASSERT(uio->uio_resid == 0);
		UFS_SET_SIZE(ip, uio->uio_offset);
		uvm_pc_append_finish(&append);
		UFS_INODE_SET(ip, IN_CHANGE | IN_UPDATE);
	}
	return 1;
}

static int
ffs_write_pages(struct vop_write_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct inode *ip = VTOI(vp);
	struct fs *fs = ip->i_fs;
	struct uio *uio = ap->a_uio;
	struct ffs_bmap_hint hint;
	struct vn_write_context *context = NULL;
	struct mount *mp = vp->v_mount;
	off_t osize, end, off;
	size_t resid, n, prepared, consumed;
	ssize_t overrun = 0;
	u_int mntflags;
	int error, allocerror, resizing, synced = 0, ioflag = ap->a_ioflag;
	int sequential, policy = 0, whole = 0, blockwrite, resizeactive = 0;
	int resident = 0;

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

#ifdef DIAGNOSTIC
	if (!(ioflag & IO_BACKING_FILE))
		VN_IO_ASSERT_EXCLUSIVE(vp);
#endif

	if (ioflag & IO_WRITE_CONTEXT) {
		context = ap->a_context;
		KASSERT(context != NULL);
		whole = context->wc_resident;
		KASSERT(whole == ((ioflag & IO_WRITE_CHUNK) == 0));
		KERNEL_ASSERT_UNLOCKED();

		if (!uvm_pc_write_mpsafe() || PMAP_PREFER_ALIGN() != 0)
			goto refused;
		if (mp == NULL || vn_is_backing_file(vp) ||
		    ip->i_din1 == NULL || DIP(ip, mode) == 0 ||
		    !vfs_mount_read_enter(mp, &mntflags))
			goto refused;
		policy = 1;
		if (whole) {
			if (context->wc_object != NULL ||
			    context->wc_device == NULL ||
			    context->wc_device != mp->mnt_wb_devvp ||
			    context->wc_device != ip->i_ump->um_devvp ||
			    (ioflag & (IO_APPEND | IO_SYNC)))
				goto refused;
			/*
			 * VFS accounts for the copied prefix and faults
			 * after releasing pages.
			 */
			if (uio->uio_segflg != UIO_USERSPACE ||
			    uio->uio_procp != curproc || uio->uio_iovcnt != 1 ||
			    uio->uio_iov->iov_len < uio->uio_resid ||
			    uio->uio_resid > MAXBSIZE)
				goto refused;
		}
		/* Synchronous mount work uses the kernel-locked path. */
		if (mntflags & (MNT_RDONLY | MNT_SYNCHRONOUS))
			goto refused;
	} else
		KERNEL_ASSERT_LOCKED();
	if (uio->uio_rw != UIO_WRITE ||
	    (uio->uio_segflg != UIO_SYSSPACE &&
	    !(uio->uio_segflg == UIO_USERSPACE &&
	    ((ioflag & IO_WRITE_CHUNK) || whole)))) {
		error = EINVAL;
		goto done;
	}
	if (uio->uio_resid == 0) {
		error = 0;
		goto done;
	}
	if (fs->fs_ronly) {
		error = EROFS;
		goto done;
	}
	if (ioflag & IO_APPEND)
		uio->uio_offset = DIP(ip, size);
	if ((DIP(ip, flags) & APPEND) && uio->uio_offset != DIP(ip, size)) {
		error = EPERM;
		goto done;
	}
	if (uio->uio_offset < 0 || uio->uio_resid > fs->fs_maxfilesize ||
	    uio->uio_offset > fs->fs_maxfilesize - uio->uio_resid) {
		error = EFBIG;
		goto done;
	}

	/*
	 * WRITE_BEGIN checks the file-size limit and signal conditions once
	 * for all chunks of this write.
	 */
	if (whole && !(ioflag & IO_NOLIMIT)) {
		rlim_t limit = lim_cur_proc(curproc, RLIMIT_FSIZE);

		/* The WRITE_BEGIN path clamps the size and delivers signals. */
		if (uio->uio_offset >= limit ||
		    uio->uio_resid > limit - uio->uio_offset)
			goto refused;
	}
	if (!whole && !(ioflag & IO_WRITE_CHUNK) &&
	    (error = vn_fsizechk(vp, uio, ioflag, &overrun)) != 0)
		goto done;

	if (ioflag & IO_WRITE_CHUNK) {
		KASSERT(vp->v_ioproc == curproc && vp->v_writeflags);
		sequential = ip->i_writeseq;
	} else
		sequential = ffs_write_sequential(ip, uio->uio_offset);
	resid = uio->uio_resid;
	osize = DIP(ip, size);
	end = uio->uio_offset + resid;
	resizing = end > osize;
	if (whole && resizing) {
		if (!context->wc_append ||
		    !ffs_write_whole_append(vp, uio, ioflag, &error))
			goto refused;
		resident = 1;
	} else if (((ioflag & IO_WRITE_CHUNK) || whole) &&
	    !vn_is_backing_file(vp))
		resident = ffs_write_resident(vp, uio, ioflag,
		    whole ? 0 : sequential,
		    context != NULL ? context->wc_object : NULL, &error);
	if (resident) {
		if (whole)
			KASSERT(uio->uio_resid <= resid);
		if (whole && uio->uio_resid < resid) {
			ffs_record_write_end(ip, uio->uio_offset);
			if (resizing)
				vn_event_notify(vp, NOTE_WRITE | NOTE_EXTEND,
				    DIP(ip, size));
			else
				vn_event_write(vp, osize);
			if (sequential && error == 0) {
				int held = 0;

				if (fs->fs_bsize < PAGE_SIZE ||
				    (fs->fs_bsize & PAGE_MASK))
					held = vfs_kernel_enter();
				if (blkoff(fs, uio->uio_offset) == 0)
					(void)uvm_pc_flush_lazy(vp);
				else
					uvm_pc_writebehind(vp);
				if (held)
					KERNEL_UNLOCK();
			}
		}
		goto done;
	}
	if (context != NULL && !whole && !resizing &&
	    context->wc_object == NULL &&
	    ffs_write_existing(vp, uio, ioflag, ap->a_cred, &error))
		goto copied;
	blockwrite = (ioflag & IO_WRITE_CHUNK) && !(ioflag & IO_SYNC) &&
	    !(mp->mnt_flag & MNT_SYNCHRONOUS) && fs->fs_bsize >= PAGE_SIZE &&
	    !(fs->fs_bsize & PAGE_MASK);
	if (context != NULL && (whole || !blockwrite || !resizing ||
	    uio->uio_offset != osize ||
	    context->wc_object != &vnode_uvm(vp)->u_obj))
		goto refused;
	if (resizing && !blockwrite) {
		error = uvm_pc_resize_begin(vp, end,
		    lblktosize(fs, lblkno(fs, osize)));
		if (error != 0)
			goto done;
		resizeactive = 1;
	}
	for (error = 0; uio->uio_resid != 0;) {
		off = uio->uio_offset;
		n = MIN(uio->uio_resid, MAXBSIZE - (off & PAGE_MASK));
		if (blockwrite) {
			error = ffs_write_user_block(vp, uio, n, ap->a_cred,
			    0, &consumed, &hint, &resizeactive,
			    context != NULL ? context->wc_object : NULL);
			KASSERT(context == NULL || error != 0 || consumed != 0);
		} else
			error = ffs_write_new_block(vp, uio, n, ap->a_cred,
			    (ioflag & IO_SYNC) ? B_SYNC : 0, &consumed, &hint);
		if (error != 0)
			break;
		if (consumed != 0)
			continue;
		if (blockwrite)
			n = MIN(n, fs->fs_bsize - blkoff(fs, off));
		/*
		 * This iteration can reuse the lookup of its first block.
		 * Between write_alloc and prepare_write the exclusive vnode
		 * lock has stayed held and the block pointer is unchanged.
		 * Each allocation covers a filesystem block, even when the
		 * input range is split into pages.
		 */
		allocerror = ffs_prepare_write_backing(vp, off, n, ap->a_cred,
		    (ioflag & IO_SYNC) ? B_SYNC : 0, &prepared, &hint);
		if (prepared != 0)
			error = ffs_copy_to_pages(vp, uio, prepared, ioflag,
			    ap->a_cred);
		/*
		 * Blocks already backed remain available if a later allocation
		 * fails.
		 */
		if (error == 0)
			error = allocerror;
		if (error != 0)
			break;
		KASSERT(prepared == n);
	}
copied:
	if (resizeactive)
		ffs_page_resize_commit(vp, DIP(ip, size));
	if (error != 0 && resizing && !(ioflag & IO_UNIT) &&
	    !(vp->v_writeflags & VN_IO_MAPRETRY)) {
		end = osize;
		if (resid > uio->uio_resid)
			end = MAX(end, uio->uio_offset);
		(void)ffs_trim_short_write(vp, end, ioflag, ap->a_cred);
	}

	if (!(ioflag & IO_WRITE_CHUNK) &&
	    resid > uio->uio_resid && ap->a_cred && ap->a_cred->cr_uid != 0 &&
	    !vnoperm(vp))
		DIP_ASSIGN(ip, mode, DIP(ip, mode) & ~(ISUID | ISGID));
	if (!(ioflag & IO_WRITE_CHUNK) && resid > uio->uio_resid)
		VN_KNOTE(vp, NOTE_WRITE | (DIP(ip, size) > osize ? NOTE_EXTEND : 0));
	if (!(ioflag & IO_WRITE_CHUNK) && resid > uio->uio_resid)
		error = ffs_sync_written(vp, osize, ioflag,
		    uio->uio_offset, resid - uio->uio_resid, error, &synced);
	if (error != 0 && (ioflag & IO_UNIT)) {
		(void)UFS_TRUNCATE(ip, osize, ioflag & IO_SYNC, ap->a_cred);
		uio->uio_offset -= resid - uio->uio_resid;
		uio->uio_resid = resid;
	}

	/*
	 * The pages and resize interval are released before choosing output. A
	 * user write uses the decision from WRITE_BEGIN across block
	 * boundaries and records the final offset in WRITE_END. A standalone
	 * write records the accepted bytes here, after any IO_UNIT rollback.
	 */
	if (!(ioflag & IO_WRITE_CHUNK) && resid > uio->uio_resid)
		ffs_record_write_end(ip, uio->uio_offset);
	if (sequential && resid > uio->uio_resid && !(ioflag & IO_SYNC) &&
	    (context == NULL || !context->wc_last)) {
		int held;

		/*
		 * Buffer writeback starts after the pages are unbusied and the
		 * resize finishes.
		 */
		if ((ioflag & IO_WRITE_CHUNK) ||
		    blkoff(fs, uio->uio_offset) != 0)
			uvm_pc_writebehind(vp);
		else {
			held = vfs_kernel_enter();
			(void)uvm_pc_flush_lazy(vp);
			if (held)
				KERNEL_UNLOCK();
		}
	}
done:
	uio->uio_resid += overrun;
	if (policy)
		vfs_mount_read_leave(mp);
	return (error);
refused:
	KASSERT(context != NULL);
	context->wc_retry = 1;

	error = EAGAIN;
	goto done;
}

/*
 * Vnode op for reading.
 */
