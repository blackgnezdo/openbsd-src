/*	$OpenBSD: ffs_vfsops.c,v 1.201 2025/09/20 13:53:36 mpi Exp $	*/
/*	$NetBSD: ffs_vfsops.c,v 1.19 1996/02/09 22:22:26 christos Exp $	*/

/*
 * Copyright (c) 1989, 1991, 1993, 1994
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
 *	@(#)ffs_vfsops.c	8.14 (Berkeley) 11/28/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/kernel.h>
#include <sys/vnode.h>
#include <sys/socket.h>
#include <sys/mount.h>
#include <sys/rwlock.h>
#include <sys/buf.h>
#include <sys/mbuf.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/sysctl.h>
#include <sys/pool.h>
#include <sys/dkio.h>
#include <sys/disk.h>
#include <sys/specdev.h>
#ifdef UPC
#include <sys/atomic.h>
#include <sys/disklabel.h>
#endif

#include <ufs/ufs/quota.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/dir.h>
#include <ufs/ufs/ufs_extern.h>
#include <ufs/ufs/dirhash.h>

#include <ufs/ffs/fs.h>
#include <ufs/ffs/ffs_extern.h>
#include <ufs/ffs/ffs_cgcache.h>

#include <uvm/uvm_extern.h>
#ifdef UPC
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#endif

int ffs_sbupdate(struct ufsmount *, int);
static int ffs_sbwrite(struct ufsmount *, int, int);
int ffs_reload_vnode(struct vnode *, void *);
static int ffs_sync_select(struct vnode *, void *);
int ffs_sync_vnode(struct vnode *, void *);
int ffs_validate(struct fs *);
#ifdef UPC
static int ffs_sync_metadata(struct mount *, int);
#endif

void ffs1_compat_read(struct fs *, struct ufsmount *, daddr_t);
void ffs1_compat_write(struct fs *, struct ufsmount *);

#ifdef UPC
static int ffs_fsync_flush;
#endif

const struct vfsops ffs_vfsops = {
	.vfs_flags	= VFS_ROOT_MPSAFE | VFS_STATFS_MPSAFE |
			    VFS_SYNC_MPSAFE | VFS_FH_MPSAFE,
	.vfs_mount	= ffs_mount,
	.vfs_start	= ufs_start,
	.vfs_unmount	= ffs_unmount,
	.vfs_root	= ufs_root,
	.vfs_quotactl	= ufs_quotactl,
	.vfs_statfs	= ffs_statfs,
	.vfs_sync	= ffs_sync,
	.vfs_iopending	= ufs_iopending,
	.vfs_vget	= ffs_vget,
	.vfs_fhget	= ffs_fhget,
	.vfs_fhtovp	= ffs_fhtovp,
	.vfs_vptofh	= ffs_vptofh,
	.vfs_init	= ffs_init,
#ifndef SMALL_KERNEL
	.vfs_sysctl	= ffs_sysctl,
#endif /* SMALL_KERNEL */
	.vfs_checkexp	= ufs_check_export,
#ifdef UPC
	.vfs_sync_metadata = ffs_sync_metadata,
#endif
};

#ifdef UPC
static int
ffs_sync_metadata(struct mount *mp, int waitfor)
{
	KASSERT(vfs_isbusy(mp));
	return ffs_cgcache_sync(VFSTOUFS(mp), waitfor);
}
#endif

struct inode_vtbl ffs_vtbl = {
	.iv_truncate	= ffs_truncate,
	.iv_update	= ffs_update,
	.iv_inode_alloc	= ffs_inode_alloc,
	.iv_inode_free	= ffs_inode_free,
	.iv_buf_alloc	= ffs_balloc,
	.iv_bufatoff	= ffs_bufatoff
};

int
ffs_checkrange(struct mount *mp, uint32_t ino)
{
	struct fs *fs = VFSTOUFS(mp)->um_fs;
	u_int32_t inited;
	u_int cg;
	int error;

	if (ino < ROOTINO || ino >= fs->fs_ncg * fs->fs_ipg)
		return ESTALE;
	/*
	 * FFS2 initializes inode blocks lazily. An NFS file handle can
	 * name an inode in a block that has never been initialized.
	 */
	if (fs->fs_magic != FS_UFS2_MAGIC)
		return 0;
	cg = ino_to_cg(fs, ino);
	error = ffs_cg_inited(VFSTOUFS(mp), cg, &inited);
	if (error != 0)
		return error;
	if (cg * fs->fs_ipg + inited < ino)
		return ESTALE;
	return 0;
}

/*
 * Called by main() when ufs is going to be mounted as root.
 */

struct pool ffs_ino_pool;
struct pool ffs_dinode1_pool;
#ifdef FFS2
struct pool ffs_dinode2_pool;
#endif

int
ffs_mountroot(void)
{
	struct fs *fs;
	struct mount *mp;
	struct proc *p = curproc;	/* XXX */
	struct ufsmount *ump;
	int error;

	/*
	 * Get vnodes for swapdev and rootdev.
	 */
	swapdev_vp = NULL;
	if ((error = bdevvp(swapdev, &swapdev_vp)) ||
	    (error = bdevvp(rootdev, &rootvp))) {
		printf("ffs_mountroot: can't setup bdevvp's\n");
		if (swapdev_vp)
			vrele(swapdev_vp);
		return (error);
	}

	if ((error = vfs_rootmountalloc("ffs", "root_device", &mp)) != 0) {
		vrele(swapdev_vp);
		vrele(rootvp);
		return (error);
	}

	if ((error = ffs_mountfs(rootvp, mp, p)) != 0) {
		vfs_unbusy(mp);
		vfs_mount_free(mp);
		vrele(swapdev_vp);
		vrele(rootvp);
		return (error);
	}

	vfs_mount_insert(mp);
	ump = VFSTOUFS(mp);
	fs = ump->um_fs;
	strlcpy(fs->fs_fsmnt, mp->mnt_stat.f_mntonname, sizeof(fs->fs_fsmnt));
	(void)vfs_statfs_refresh(mp, p);
	vfs_mount_read_publish(mp);
	vfs_unbusy(mp);
	inittodr(fs->fs_time);

	return (0);
}

/* The caller is updating the mount and has entered vfs_sync_enter(). */
int
ffs_set_rw(struct mount *mp)
{
	struct ufsmount *ump = VFSTOUFS(mp);
	struct fs *fs = ump->um_fs;
	u_int8_t *dirs;
	int error;

	KASSERT(fs->fs_ronly && fs->fs_contigdirs == NULL);

	dirs = malloc(fs->fs_ncg, M_UFSMNT, M_WAITOK | M_ZERO);
	ffs_cgcache_block(mp);
	error = ffs_sbwrite(ump, MNT_WAIT, 1);
	if (error)
		free(dirs, M_UFSMNT, fs->fs_ncg);
	else {
		fs->fs_contigdirs = dirs;
		fs->fs_clean = 0;
		fs->fs_ronly = 0;
	}
	ffs_cgcache_unblock(mp);
	return (error);
}

/* The mount or unmount caller has drained writers and blocked the CG cache. */
static void
ffs_set_ronly(struct fs *fs)
{
	fs->fs_ronly = 1;
	fs->fs_fmod = 0;
	fs->fs_clean = (fs->fs_flags & FS_UNCLEAN) == 0;
	free(fs->fs_contigdirs, M_UFSMNT, fs->fs_ncg);
	fs->fs_contigdirs = NULL;
}

/*
 * VFS Operations.
 *
 * mount system call
 */
static int
ffs_mount_work(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	struct vnode *devvp;
	struct ufs_args *args = data;
	struct ufsmount *ump = NULL;
	struct fs *fs;
	char fname[MNAMELEN];
	char fspec[MNAMELEN];
	int error = 0, flags;
	int ronly;

	/*
	 * If updating, check whether changing from read-only to
	 * read/write; if there is no device name, that's all we do.
	 */
	if (mp->mnt_flag & MNT_UPDATE) {
		ump = VFSTOUFS(mp);
		fs = ump->um_fs;
		devvp = ump->um_devvp;
		error = 0;
		ronly = fs->fs_ronly;

		if (ronly == 0 && (mp->mnt_flag & MNT_RDONLY)) {
			/* Flush any dirty data */
			error = VFS_SYNC(mp, MNT_WAIT, 0, p->p_ucred, p);
			if (error)
				goto error_1;

			/*
			 * Get rid of files open for writing.
			 */
			flags = WRITECLOSE;
			if (args == NULL)
				flags |= IGNORECLEAN;
			if (mp->mnt_flag & MNT_FORCE)
				flags |= FORCECLOSE;
			error = ffs_flushfiles(mp, flags, p);
			atomic_setbits_int(&mp->mnt_flag, MNT_RDONLY);
			ronly = 1;
		}

		if (!error && (mp->mnt_flag & MNT_RELOAD))
			error = ffs_reload(mp, ndp->ni_cnd.cn_cred, p);
		if (error)
			goto error_1;

		if (ronly && (mp->mnt_flag & MNT_WANTRDWR)) {
			if (fs->fs_clean == 0) {
				if (mp->mnt_flag & MNT_FORCE) {
					printf(
"WARNING: %s was not properly unmounted\n",
					    fs->fs_fsmnt);
				} else {
					printf(
"WARNING: R/W mount of %s denied.  Filesystem is not clean - run fsck\n",
					    fs->fs_fsmnt);
					error = EROFS;
					goto error_1;
				}
			}

			ronly = 0;
		}
		if (args == NULL)
			goto success;
		if (args->fspec == NULL) {
			/*
			 * Process export requests.
			 */
			error = vfs_export(mp, &ump->um_export, 
			    &args->export_info);
			if (error)
				goto error_1;
			else
				goto success;
		}
	}

	/*
	 * Not an update, or updating the name: look up the name
	 * and verify that it refers to a sensible block device.
	 */
	error = copyinstr(args->fspec, fspec, sizeof(fspec), NULL);
	if (error)
		goto error_1;

	if (disk_map(fspec, fname, MNAMELEN, DM_OPENBLCK) == -1)
		memcpy(fname, fspec, sizeof(fname));

	NDINIT(ndp, LOOKUP, FOLLOW, UIO_SYSSPACE, fname, p);
	if ((error = namei(ndp)) != 0)
		goto error_1;

	devvp = ndp->ni_vp;

	if (devvp->v_type != VBLK) {
		error = ENOTBLK;
		goto error_2;
	}

	if (major(devvp->v_rdev) >= nblkdev) {
		error = ENXIO;
		goto error_2;
	}

	if (mp->mnt_flag & MNT_UPDATE) {
		/*
		 * UPDATE
		 * If it's not the same vnode, or at least the same device
		 * then it's not correct.
		 */

		if (devvp != ump->um_devvp) {
			if (devvp->v_rdev == ump->um_devvp->v_rdev) {
				vrele(devvp);
			} else {
				error = EINVAL;	/* needs translation */
			}
		} else
			vrele(devvp);
		/*
		 * Update device name only on success
		 */
		if (!error) {
			/*
			 * Save "mounted from" info for mount point (NULL pad)
			 */
			mtx_enter(&mp->mnt_mtx);
			memset(mp->mnt_stat.f_mntfromname, 0, MNAMELEN);
			strlcpy(mp->mnt_stat.f_mntfromname, fname, MNAMELEN);
			memset(mp->mnt_stat.f_mntfromspec, 0, MNAMELEN);
			strlcpy(mp->mnt_stat.f_mntfromspec, fspec, MNAMELEN);
			mtx_leave(&mp->mnt_mtx);
		}
	} else {
		/*
		 * Since this is a new mount, we want the names for
		 * the device and the mount point copied in.  If an
		 * error occurs,  the mountpoint is discarded by the
		 * upper level code.
		 */
		memset(mp->mnt_stat.f_mntonname, 0, MNAMELEN);
		strlcpy(mp->mnt_stat.f_mntonname, path, MNAMELEN);
		memset(mp->mnt_stat.f_mntfromname, 0, MNAMELEN);
		strlcpy(mp->mnt_stat.f_mntfromname, fname, MNAMELEN);
		memset(mp->mnt_stat.f_mntfromspec, 0, MNAMELEN);
		strlcpy(mp->mnt_stat.f_mntfromspec, fspec, MNAMELEN);

		error = ffs_mountfs(devvp, mp, p);
	}

	if (error)
		goto error_2;

	/*
	 * Initialize FS stat information in mount struct; uses both
	 * mp->mnt_stat.f_mntonname and mp->mnt_stat.f_mntfromname
	 *
	 * This code is common to root and non-root mounts
	 */
	if (args) {
		mtx_enter(&mp->mnt_mtx);
		memcpy(&mp->mnt_stat.mount_info.ufs_args, args, sizeof(*args));
		mtx_leave(&mp->mnt_mtx);
	}
	vfs_statfs_refresh(mp, p);

success:
	if (path && (mp->mnt_flag & MNT_UPDATE)) {
		/* Update clean flag after changing read-onlyness. */
		fs = ump->um_fs;
		if (fs->fs_ronly) {
			if (ronly)
				return (0);
			return (ffs_set_rw(mp));
		}
		if (ronly)
			ffs_set_ronly(fs);
		error = ffs_sbupdate(ump, MNT_WAIT);
		if (error && ronly) {
			/* A failed write may have reached the disk as clean. */
			atomic_setbits_int(&mp->mnt_flag, MNT_KEEPRDONLY);
		}
		return (error);
	}
	return (0);

error_2:	/* error with devvp held */
	vrele (devvp);

error_1:	/* no state to back out */
	return (error);
}

int
ffs_mount(struct mount *mp, const char *path, void *data,
    struct nameidata *ndp, struct proc *p)
{
	int error;
	int update = (mp->mnt_flag & MNT_UPDATE) != 0;

	/* Mount markers must complete even when async I/O is requested. */
	vfs_sync_enter(mp);
	if (update)
		ffs_cgcache_block(mp);
	error = ffs_mount_work(mp, path, data, ndp, p);
	if (update)
		ffs_cgcache_unblock(mp);
	vfs_sync_leave(mp);
	return error;
}

struct ffs_reload_args {
	struct fs *fs;
	struct proc *p;
	struct ucred *cred;
	struct vnode *devvp;
};

int
ffs_reload_vnode(struct vnode *vp, void *args) 
{
	struct ffs_reload_args *fra = args;
	struct inode *ip;
	struct buf *bp;
#ifdef UPC
	struct vn_io_guard guard;
	int resizing = 0;
#endif
	int error;

	/*
	 * Step 4: invalidate all inactive vnodes.
	 */
	if (vp->v_usecount == 0) {
		vgonel(vp, fra->p);
		return (0);
	}

	/*
	 * Step 5: invalidate all cached file data.
	 */
	if (vget(vp, LK_EXCLUSIVE))
		return (0);
#ifdef UPC
	/* A read keeps its inode and map stable until the whole copy ends. */
	if ((error = vn_io_enter(vp, 1, &guard)) != 0) {
		vput(vp);
		return error;
	}
#endif

	cache_fpl_write_begin(vp);
	ip = VTOI(vp);
	ufs_bmap_update_begin(ip);
#ifdef UPC
	if (uvm_pc_enabled(vp) && vnode_uvm(vp) != NULL) {
		/* Keep existing mappings attached while replacing their pages. */
		error = uvm_pc_resize_begin(vp, 0, 0);
		if (error != 0)
			goto out;
		resizing = 1;
		error = uvm_pc_flush(vp, 0, 0, UVM_PC_DISCARD);
		if (error != 0)
			goto out;
	}
#endif
	if (vinvalbuf(vp, 0, fra->cred, fra->p, 0, INFSLP))
		panic("ffs_reload: dirty2");

	/*
	 * Step 6: re-read inode data for all active vnodes.
	 */
	error = bread(fra->devvp, 
	    fsbtodb(fra->fs, ino_to_fsba(fra->fs, ip->i_number)),
	    (int)fra->fs->fs_bsize, &bp);
	if (error) {
		brelse(bp);
		goto out;
	}

	if (fra->fs->fs_magic == FS_UFS1_MAGIC)
		*ip->i_din1 = *((struct ufs1_dinode *)bp->b_data +
		    ino_to_fsbo(fra->fs, ip->i_number));
#ifdef FFS2
	else
		*ip->i_din2 = *((struct ufs2_dinode *)bp->b_data +
		    ino_to_fsbo(fra->fs, ip->i_number));
#endif /* FFS2 */
	ip->i_effnlink = DIP(ip, nlink);
#ifdef UPC
	/* Reload replaces the whole dinode, including a watched file's size. */
	if (uvm_pc_enabled(vp))
		ufs_reload_setsize(ip, DIP(ip, size));
	if (resizing) {
		uvm_pc_resize_commit(vp, DIP(ip, size));
		resizing = 0;
	}
#endif
	brelse(bp);
out:
#ifdef UPC
	if (resizing)
		uvm_pc_resize_abort(vp);
#endif
	ufs_bmap_update_end(ip);
	/*
	 * Reload also invalidates names derived from the old directory image.
	 */
	if (error == 0)
		cache_purge(vp);
	cache_fpl_write_end(vp);
#ifdef UPC
	vn_io_leave(&guard);
#endif
	vput(vp);
	return (error);
}

/*
 * Reload all incore data for a filesystem (used after running fsck on
 * the root filesystem and finding things to fix). The filesystem must
 * be mounted read-only.
 *
 * Things to do to update the mount:
 *	1) invalidate all cached meta-data.
 *	2) re-read superblock from disk.
 *	3) re-read summary information from disk.
 *	4) invalidate all inactive vnodes.
 *	5) invalidate all cached file data.
 *	6) re-read inode data for all active vnodes.
 */
int
ffs_reload(struct mount *mountp, struct ucred *cred, struct proc *p)
{
	struct vnode *devvp;
	caddr_t space;
	struct fs *fs, *newfs;
	int i, blks, size, error;
	int32_t *lp;
	struct buf *bp = NULL;
	struct ffs_reload_args fra;

	if ((mountp->mnt_flag & MNT_RDONLY) == 0)
		return (EINVAL);
	/*
	 * Step 1: invalidate all cached meta-data.
	 */
	devvp = VFSTOUFS(mountp)->um_devvp;
	vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
	error = vinvalbuf(devvp, 0, cred, p, 0, INFSLP);
	VOP_UNLOCK(devvp);
	if (error)
		panic("ffs_reload: dirty1");

	/*
	 * Step 2: re-read superblock from disk.
	 */
	fs = VFSTOUFS(mountp)->um_fs;

	error = bread(devvp, fs->fs_sblockloc / DEV_BSIZE, SBSIZE, &bp);
	if (error) {
		brelse(bp);
		return (error);
	}

	newfs = (struct fs *)bp->b_data;
	if (ffs_validate(newfs) == 0 || newfs->fs_ncg != fs->fs_ncg ||
	    newfs->fs_cgsize != fs->fs_cgsize ||
	    newfs->fs_cssize != fs->fs_cssize ||
	    newfs->fs_sbsize != fs->fs_sbsize ||
	    newfs->fs_contigsumsize != fs->fs_contigsumsize ||
	    newfs->fs_bsize != fs->fs_bsize || newfs->fs_fsize != fs->fs_fsize ||
	    newfs->fs_frag != fs->fs_frag) {
		brelse(bp);
		return (EINVAL);
	}
	error = ffs_cgcache_reset(VFSTOUFS(mountp));
	if (error != 0) {
		brelse(bp);
		return error;
	}

	/*
	 * Copy pointer fields back into superblock before copying in	XXX
	 * new superblock. These should really be in the ufsmount.	XXX
	 * Note that important parameters (eg fs_ncg) are unchanged.
	 */
	/*
	 * Wait for readers that entered while reset waited for another
	 * group.
	 */
	ffs_cgcache_block(mountp);
	newfs->fs_csp = fs->fs_csp;
	newfs->fs_maxcluster = fs->fs_maxcluster;
	newfs->fs_ronly = fs->fs_ronly;
	newfs->fs_contigdirs = fs->fs_contigdirs;
	newfs->fs_fmod = fs->fs_fmod;
	memcpy(fs, newfs, fs->fs_sbsize);
	/* Install the new geometry without sleeping after the final drain. */
	ffs_cgcache_unblock(mountp);
	if (fs->fs_sbsize < SBSIZE)
		bp->b_flags |= B_INVAL;
	brelse(bp);
	VFSTOUFS(mountp)->um_maxsymlinklen = fs->fs_maxsymlinklen;
	ffs1_compat_read(fs, VFSTOUFS(mountp), fs->fs_sblockloc);
	ffs_oldfscompat(fs);
	(void)vfs_statfs_refresh(mountp, p);
	/*
	 * Step 3: re-read summary information from disk.
	 */
	blks = howmany(fs->fs_cssize, fs->fs_fsize);
	space = (caddr_t)fs->fs_csp;
	for (i = 0; i < blks; i += fs->fs_frag) {
		size = fs->fs_bsize;
		if (i + fs->fs_frag > blks)
			size = (blks - i) * fs->fs_fsize;
		error = bread(devvp, fsbtodb(fs, fs->fs_csaddr + i), size, &bp);
		if (error) {
			brelse(bp);
			return (error);
		}
		memcpy(space, bp->b_data, size);
		space += size;
		brelse(bp);
	}
	/*
	 * We no longer know anything about clusters per cylinder group.
	 */
	if (fs->fs_contigsumsize > 0) {
		lp = fs->fs_maxcluster;
		for (i = 0; i < fs->fs_ncg; i++)
			*lp++ = fs->fs_contigsumsize;
	}

	fra.p = p;
	fra.cred = cred;
	fra.fs = fs;
	fra.devvp = devvp;

	error = vfs_mount_foreach_vnode(mountp, ffs_reload_vnode, &fra);

	return (error);
}

/*
 * Checks if a super block is sane enough to be mounted.
 */
int
ffs_validate(struct fs *fsp)
{
#ifdef FFS2
	if (fsp->fs_magic != FS_UFS2_MAGIC && fsp->fs_magic != FS_UFS1_MAGIC)
		return (0); /* Invalid magic */
#else
	if (fsp->fs_magic != FS_UFS1_MAGIC)
		return (0); /* Invalid magic */
#endif /* FFS2 */

	if ((u_int)fsp->fs_bsize > MAXBSIZE)
		return (0); /* Invalid block size */

	if ((u_int)fsp->fs_bsize < sizeof(struct fs))
		return (0); /* Invalid block size */

	if ((u_int)fsp->fs_sbsize > SBSIZE)
		return (0); /* Invalid super block size */

	if ((u_int)fsp->fs_frag > MAXFRAG || fragtbl[fsp->fs_frag] == NULL)
		return (0); /* Invalid number of fragments */

	if (fsp->fs_inodefmt == FS_42INODEFMT)
		return (0); /* Obsolete format, support broken in 2014 */
	if (fsp->fs_maxsymlinklen <= 0)
		return (0); /* Invalid max size of short symlink */

	return (1); /* Super block is okay */
}

/*
 * Possible locations for the super-block.
 */
const int sbtry[] = SBLOCKSEARCH;

#ifdef UPC
/*
 * UPC submits one VM page at a time. Reject providers that cannot transfer
 * an independent unit within one page. Otherwise later page fills and
 * writeback would fail. Query block providers with DIOCGPART. MFS addresses
 * memory and has no disklabel ioctl. Larger sectors need clustered page I/O.
 */
static int
ffs_pageio_checkdev(struct vnode *devvp, struct fs *fs, struct ucred *cred,
    struct proc *p)
{
	struct partinfo pi;
	u_int secsize;
	int error;

	/*
	 * The format needs more than 1 KiB for its superblock. Valid block
	 * sizes are powers of two. Each page-map segment covers one such
	 * block, even when its EOF tail consists of 512-byte fragments.
	 */
	CTASSERT(sizeof(struct fs) > UVM_PC_MIN_RUN / 2);
	CTASSERT(MINBSIZE >= UVM_PC_MIN_RUN);
	if (fs->fs_bsize < UVM_PC_MIN_RUN ||
	    (fs->fs_bsize & (fs->fs_bsize - 1)) != 0)
		return (EOPNOTSUPP);

	if (devvp->v_tag == VT_MFS && devvp->v_type == VBLK)
		secsize = DEV_BSIZE;
	else {
		memset(&pi, 0, sizeof(pi));
		error = vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
		if (error != 0)
			return (EOPNOTSUPP);
		error = VOP_IOCTL(devvp, DIOCGPART, &pi, FREAD, cred, p);
		secsize = error == 0 && pi.disklab != NULL ?
		    pi.disklab->d_secsize : 0;
		VOP_UNLOCK(devvp);
	}
	if (secsize < DEV_BSIZE || secsize > PAGE_SIZE ||
	    (secsize & (secsize - 1)) != 0 ||
	    PAGE_SIZE % secsize != 0 || fs->fs_fsize % secsize != 0)
		return (EOPNOTSUPP);
	return (0);
}
#endif

/*
 * Common code for mount and mountroot
 */
int
ffs_mountfs(struct vnode *devvp, struct mount *mp, struct proc *p)
{
	struct ufsmount *ump;
	struct buf *bp;
	struct fs *fs;
	dev_t dev;
	caddr_t space;
	daddr_t sbloc;
	int error, i, blks, size, ronly;
	int32_t *lp;
	struct ucred *cred;
	u_int64_t maxfilesize;					/* XXX */

	dev = devvp->v_rdev;
	cred = p ? p->p_ucred : NOCRED;
	/*
	 * Disallow multiple mounts of the same device.
	 * Disallow mounting of a device that is currently in use
	 * (except for root, which might share swap device for miniroot).
	 * Flush out any old buffers remaining from a previous use.
	 */
	if ((error = vfs_mountedon(devvp)) != 0)
		return (error);
	if (vcount(devvp) > 1 && devvp != rootvp)
		return (EBUSY);
	vn_lock(devvp, LK_EXCLUSIVE | LK_RETRY);
	error = vinvalbuf(devvp, V_SAVE, cred, p, 0, INFSLP);
	VOP_UNLOCK(devvp);
	if (error)
		return (error);

	ronly = (mp->mnt_flag & MNT_RDONLY) != 0;
	error = VOP_OPEN(devvp, ronly ? FREAD : FREAD|FWRITE, FSCRED, p);
	if (error)
		return (error);

	bp = NULL;
	ump = NULL;

	/*
	 * Try reading the super-block in each of its possible locations.
	 */
	for (i = 0; sbtry[i] != -1; i++) {
		if (bp != NULL) {
			bp->b_flags |= B_NOCACHE;
			brelse(bp);
			bp = NULL;
		}

		error = bread(devvp, sbtry[i] / DEV_BSIZE, SBSIZE, &bp);
		if (error)
			goto out;

		fs = (struct fs *) bp->b_data;
		sbloc = sbtry[i];

		/*
		 * Do not look for an FFS1 file system at SBLOCK_UFS2. Doing so
		 * will find the wrong super-block for file systems with 64k
		 * block size.
		 */
		if (fs->fs_magic == FS_UFS1_MAGIC && sbloc == SBLOCK_UFS2)
			continue;

		if (ffs_validate(fs))
			break; /* Super block validated */
	}

	if (sbtry[i] == -1) {
		error = EINVAL;
		goto out;
	}

#ifdef UPC
	/* Both writable and read-only UPC mounts need page-sized transfers. */
	error = ffs_pageio_checkdev(devvp, fs, cred, p);
	if (error != 0)
		goto out;
#endif

	fs->fs_fmod = 0;
	fs->fs_flags &= ~FS_UNCLEAN;
	if (fs->fs_clean == 0) {
		if (ronly || (mp->mnt_flag & MNT_FORCE)) {
			printf(
"WARNING: %s was not properly unmounted\n",
			    fs->fs_fsmnt);
		} else {
			printf(
"WARNING: R/W mount of %s denied.  Filesystem is not clean - run fsck\n",
			    fs->fs_fsmnt);
			error = EROFS;
			goto out;
		}
	}

	if (fs->fs_postblformat == FS_42POSTBLFMT && !ronly) {
#ifndef SMALL_KERNEL
		printf("ffs_mountfs(): obsolete rotational table format, "
		    "please use fsck_ffs(8) -c 1\n");
#endif
		error = EROFS;
		goto out;
	}

	ump = malloc(sizeof *ump, M_UFSMNT, M_WAITOK|M_ZERO);
	ump->um_fs = malloc((u_long)fs->fs_sbsize, M_UFSMNT,
	    M_WAITOK);

	if (fs->fs_magic == FS_UFS1_MAGIC)
		ump->um_fstype = UM_UFS1;
#ifdef FFS2
	else
		ump->um_fstype = UM_UFS2;
#endif

	memcpy(ump->um_fs, bp->b_data, fs->fs_sbsize);
	if (fs->fs_sbsize < SBSIZE)
		bp->b_flags |= B_INVAL;
	brelse(bp);
	bp = NULL;
	fs = ump->um_fs;

	ffs1_compat_read(fs, ump, sbloc);

	if (fs->fs_clean == 0)
		fs->fs_flags |= FS_UNCLEAN;
	fs->fs_ronly = ronly;
	size = fs->fs_cssize;
	blks = howmany(size, fs->fs_fsize);
	if (fs->fs_contigsumsize > 0)
		size += fs->fs_ncg * sizeof(int32_t);
	space = malloc((u_long)size, M_UFSMNT, M_WAITOK);
	fs->fs_csp = (struct csum *)space;
	for (i = 0; i < blks; i += fs->fs_frag) {
		size = fs->fs_bsize;
		if (i + fs->fs_frag > blks)
			size = (blks - i) * fs->fs_fsize;
		error = bread(devvp, fsbtodb(fs, fs->fs_csaddr + i), size, &bp);
		if (error) {
			free(fs->fs_csp, M_UFSMNT, 0);
			goto out;
		}
		memcpy(space, bp->b_data, size);
		space += size;
		brelse(bp);
		bp = NULL;
	}
	if (fs->fs_contigsumsize > 0) {
		fs->fs_maxcluster = lp = (int32_t *)space;
		for (i = 0; i < fs->fs_ncg; i++)
			*lp++ = fs->fs_contigsumsize;
	}
	mp->mnt_data = ump;
	mp->mnt_stat.f_fsid.val[0] = (long)dev;
	/* Use on-disk fsid if it exists, else fake it */
	if (fs->fs_id[0] != 0 && fs->fs_id[1] != 0)
		mp->mnt_stat.f_fsid.val[1] = fs->fs_id[1];
	else
		mp->mnt_stat.f_fsid.val[1] = mp->mnt_vfc->vfc_typenum;
	mp->mnt_stat.f_namemax = MAXNAMLEN;
	atomic_setbits_int(&mp->mnt_flag, MNT_LOCAL);
	ump->um_mountp = mp;
	rw_init(&ump->um_rename, "ufsrename");
	for (int n = 0; n < UFS_RENAME_NAMES; n++)
		rw_init(&ump->um_names[n], "ufsname");
#ifdef QUOTA
	rw_init(&ump->um_quotactllock, "quotactl");
#endif
	ump->um_dev = dev;
	ump->um_devvp = devvp;
	(void)bio_provider_bind(mp, devvp);
	ump->um_nindir = fs->fs_nindir;
	ump->um_bptrtodb = fs->fs_fsbtodb;
	ump->um_seqinc = fs->fs_frag;
	ump->um_maxsymlinklen = fs->fs_maxsymlinklen;
	for (i = 0; i < MAXQUOTAS; i++)
		ump->um_quotas[i] = NULL;

	devvp->v_specmountpoint = mp;
	ffs_oldfscompat(fs);

	if (ronly)
		fs->fs_contigdirs = NULL;
	else {
		fs->fs_contigdirs = malloc((u_long)fs->fs_ncg,
		    M_UFSMNT, M_WAITOK|M_ZERO);
	}

	/*
	 * Set FS local "last mounted on" information (NULL pad)
	 */
	memset(fs->fs_fsmnt, 0, sizeof(fs->fs_fsmnt));
	strlcpy(fs->fs_fsmnt, mp->mnt_stat.f_mntonname, sizeof(fs->fs_fsmnt));

#if 0
	if (mp->mnt_flag & MNT_ROOTFS) {
		/*
		 * Root mount; update timestamp in mount structure.
		 * this will be used by the common root mount code
		 * to update the system clock.
		 */
		mp->mnt_time = fs->fs_time;
	}
#endif

	/*
	 * XXX
	 * Limit max file size.  Even though ffs can handle files up to 16TB,
	 * we do limit the max file to 2^31 pages to prevent overflow of
	 * a 32-bit unsigned int.  The buffer cache has its own checks but
	 * a little added paranoia never hurts.
	 */
	ump->um_savedmaxfilesize = fs->fs_maxfilesize;		/* XXX */
	maxfilesize = FS_KERNMAXFILESIZE(PAGE_SIZE, fs);
	if (fs->fs_maxfilesize > maxfilesize)			/* XXX */
		fs->fs_maxfilesize = maxfilesize;		/* XXX */
	/* The superblock write requires initialized cylinder-group locks. */
	error = ffs_cgcache_init(ump);
#ifdef UPC
	if (error == 0) {
		error = uvm_pc_worker_prepare(devvp, fs->fs_bsize);
		if (error != 0)
			ffs_cgcache_destroy(ump, 0);
	}
#endif
	if (error != 0) {
		if (fs->fs_contigdirs != NULL)
			free(fs->fs_contigdirs, M_UFSMNT, fs->fs_ncg);
		free(fs->fs_csp, M_UFSMNT, 0);
		goto out;
	}
	if (ronly == 0) {
		fs->fs_fmod = 1;
		fs->fs_clean = 0;
		error = ffs_sbupdate(ump, MNT_WAIT);
		if (error != 0) {
			ffs_cgcache_destroy(ump, 0);
			free(fs->fs_contigdirs, M_UFSMNT, fs->fs_ncg);
			free(fs->fs_csp, M_UFSMNT, 0);
			goto out;
		}
	}
#ifdef UPC
	uvm_pc_writebehind_device(devvp, bio_writebehind_openings(devvp));
	if (uvm_pc_provider_class(devvp) == UVM_PC_IO_PHYSICAL) {
		uvm_pc_dirty_device_register(devvp);
		mp->mnt_wb_devvp = devvp;
	}
#endif
	return (0);
out:
	bio_provider_unbind(mp);
	if (devvp->v_specinfo)
		devvp->v_specmountpoint = NULL;
	if (bp)
		brelse(bp);

	vn_lock(devvp, LK_EXCLUSIVE|LK_RETRY);
	(void)VOP_CLOSE(devvp, ronly ? FREAD : FREAD|FWRITE, cred, p);
	VOP_UNLOCK(devvp);

	if (ump) {
		free(ump->um_fs, M_UFSMNT, ump->um_fs->fs_sbsize);
		free(ump, M_UFSMNT, sizeof(*ump));
		mp->mnt_data = NULL;
	}
	return (error);
}

/*
 * Sanity checks for old file systems.
 */
int
ffs_oldfscompat(struct fs *fs)
{
	int i;

	fs->fs_npsect = max(fs->fs_npsect, fs->fs_nsect);	/* XXX */
	fs->fs_interleave = max(fs->fs_interleave, 1);		/* XXX */
	if (fs->fs_postblformat == FS_42POSTBLFMT)		/* XXX */
		fs->fs_nrpos = 8;				/* XXX */
	if (fs->fs_inodefmt < FS_44INODEFMT) {			/* XXX */
		u_int64_t sizepb = fs->fs_bsize;		/* XXX */
								/* XXX */
		fs->fs_maxfilesize = fs->fs_bsize * NDADDR - 1;	/* XXX */
		for (i = 0; i < NIADDR; i++) {			/* XXX */
			sizepb *= NINDIR(fs);			/* XXX */
			fs->fs_maxfilesize += sizepb;		/* XXX */
		}						/* XXX */
		fs->fs_qbmask = ~fs->fs_bmask;			/* XXX */
		fs->fs_qfmask = ~fs->fs_fmask;			/* XXX */
	}							/* XXX */
	if (fs->fs_avgfilesize <= 0)				/* XXX */
		fs->fs_avgfilesize = AVFILESIZ;			/* XXX */
	if (fs->fs_avgfpdir <= 0)				/* XXX */
		fs->fs_avgfpdir = AFPDIR;			/* XXX */
	return (0);
}

/*
 * Auxiliary function for reading FFS1 super blocks.
 */
void
ffs1_compat_read(struct fs *fs, struct ufsmount *ump, daddr_t sbloc)
{
	if (fs->fs_magic == FS_UFS2_MAGIC)
		return; /* UFS2 */
#if 0
	if (fs->fs_ffs1_flags & FS_FLAGS_UPDATED)
		return; /* Already updated */
#endif
	fs->fs_flags = fs->fs_ffs1_flags;
	fs->fs_sblockloc = sbloc;
	fs->fs_maxbsize = fs->fs_bsize;
	fs->fs_time = fs->fs_ffs1_time;
	fs->fs_size = fs->fs_ffs1_size;
	fs->fs_dsize = fs->fs_ffs1_dsize;
	fs->fs_csaddr = fs->fs_ffs1_csaddr;
	fs->fs_cstotal.cs_ndir = fs->fs_ffs1_cstotal.cs_ndir;
	fs->fs_cstotal.cs_nbfree = fs->fs_ffs1_cstotal.cs_nbfree;
	fs->fs_cstotal.cs_nifree = fs->fs_ffs1_cstotal.cs_nifree;
	fs->fs_cstotal.cs_nffree = fs->fs_ffs1_cstotal.cs_nffree;
	fs->fs_ffs1_flags |= FS_FLAGS_UPDATED;
}

/*
 * Auxiliary function for writing FFS1 super blocks.
 */
void
ffs1_compat_write(struct fs *fs, struct ufsmount *ump)
{
	if (fs->fs_magic != FS_UFS1_MAGIC)
		return; /* UFS2 */

	fs->fs_ffs1_time = fs->fs_time;
	fs->fs_ffs1_cstotal.cs_ndir = fs->fs_cstotal.cs_ndir;
	fs->fs_ffs1_cstotal.cs_nbfree = fs->fs_cstotal.cs_nbfree;
	fs->fs_ffs1_cstotal.cs_nifree = fs->fs_cstotal.cs_nifree;
	fs->fs_ffs1_cstotal.cs_nffree = fs->fs_cstotal.cs_nffree;
}

/*
 * unmount system call
 */
static int
ffs_unmount_work(struct mount *mp, int mntflags, struct proc *p)
{
	struct ufsmount *ump;
	struct fs *fs;
	int error, flags;

	flags = 0;
	if (mntflags & MNT_FORCE)
		flags |= FORCECLOSE;

	ump = VFSTOUFS(mp);
	fs = ump->um_fs;
	error = ffs_flushfiles(mp, flags, p);
	if (error != 0) {
		if ((mntflags & MNT_DOOMED) == 0 ||
		    !TAILQ_EMPTY(&mp->mnt_vnodelist))
			return (error);
		printf("%s: revoked device: metadata sync error %d, "
		    "continuing terminal teardown\n", fs->fs_fsmnt, error);
	}

	if (fs->fs_ronly == 0 && (mntflags & MNT_DOOMED) == 0) {
		fs->fs_clean = (fs->fs_flags & FS_UNCLEAN) == 0;
		error = ffs_sbupdate(ump, MNT_WAIT);
		/* Ignore write errors if mounted RW on a read-only device. */
		if (error && error != EROFS) {
			/* The clean marker may have reached the device. */
			ffs_set_ronly(fs);
			atomic_setbits_int(&mp->mnt_flag, MNT_RDONLY);
			return (error);
		}
	}
	if (!fs->fs_ronly)
		free(fs->fs_contigdirs, M_UFSMNT, fs->fs_ncg);
	ffs_cgcache_destroy(ump, (mntflags & MNT_DOOMED) != 0);
	ump->um_devvp->v_specmountpoint = NULL;
	/* ffs_flushfiles has drained vnode, VM page and device I/O. */
#ifdef UPC
	uvm_pc_writebehind_device(ump->um_devvp, 0);
	if (mp->mnt_wb_devvp != NULL)
		uvm_pc_dirty_device_unregister(mp->mnt_wb_devvp);
	mp->mnt_wb_devvp = NULL;
#endif
	bio_provider_unbind(mp);

	vn_lock(ump->um_devvp, LK_EXCLUSIVE | LK_RETRY);
	vinvalbuf(ump->um_devvp, V_SAVE, NOCRED, p, 0, INFSLP);
	(void)VOP_CLOSE(ump->um_devvp, fs->fs_ronly ? FREAD : FREAD|FWRITE,
	    NOCRED, p);
	vput(ump->um_devvp);
	free(fs->fs_csp, M_UFSMNT, 0);
	free(fs, M_UFSMNT, fs->fs_sbsize);
	free(ump, M_UFSMNT, sizeof(*ump));
	mp->mnt_data = NULL;
	atomic_clearbits_int(&mp->mnt_flag, MNT_LOCAL);
	return (0);
}

int
ffs_unmount(struct mount *mp, int mntflags, struct proc *p)
{
	int error;

	ffs_cgcache_block(mp);

	/*
	 * Terminal revoke cannot leave callbacks after generic mount teardown.
	 */
	if (mntflags & MNT_DOOMED)
		ffs_cgcache_stop(VFSTOUFS(mp));
	error = ffs_unmount_work(mp, mntflags, p);
	if (error != 0 && !(mntflags & MNT_DOOMED))
		ffs_cgcache_unblock(mp);
	return error;
}

/*
 * Flush out all the files in a filesystem.
 */
int
ffs_flushfiles(struct mount *mp, int flags, struct proc *p)
{
	struct ufsmount *ump;
	int error, allerror = 0;

	ump = VFSTOUFS(mp);
	if (mp->mnt_flag & MNT_QUOTA) {
		int i;
		if ((error = vflush(mp, NULL, SKIPSYSTEM|flags)) != 0)
			return (allerror != 0 ? allerror : error);
		/*
		 * Quotas remain active if unmount fails to drain the quota
		 * files.
		 */
		error = qsync(mp);
		if (error != 0 && !(flags & FORCECLOSE))
			return allerror != 0 ? allerror : error;
		allerror = error;
		for (i = 0; i < MAXQUOTAS; i++) {
			if (ump->um_quotas[i] == NULL)
				continue;
			error = quotaoff(p, mp, i);
			if (allerror == 0)
				allerror = error;
		}
		/*
		 * Here we fall through to vflush again to ensure
		 * that we have gotten rid of all the system vnodes.
		 */
	}

	/*
	 * Flush all the files.
	 */
	if ((error = vflush(mp, NULL, flags)) != 0)
		return (allerror != 0 ? allerror : error);
	if ((error = ffs_cgcache_sync(ump, MNT_WAIT)) != 0)
		return allerror != 0 ? allerror : error;
	/*
	 * Flush filesystem metadata.
	 */
	vn_lock(ump->um_devvp, LK_EXCLUSIVE | LK_RETRY);
	error = VOP_FSYNC(ump->um_devvp, p->p_ucred, MNT_WAIT, p);
	VOP_UNLOCK(ump->um_devvp);
	return (allerror != 0 ? allerror : error);
}

/*
 * Get file system statistics.
 */
int
ffs_statfs(struct mount *mp, struct statfs *sbp, struct proc *p)
{
	struct ufsmount *ump;
	struct fs *fs;

	ump = VFSTOUFS(mp);
	fs = ump->um_fs;

#ifdef FFS2
	if (fs->fs_magic != FS_MAGIC && fs->fs_magic != FS_UFS2_MAGIC)
		panic("ffs_statfs");
#else
	if (fs->fs_magic != FS_MAGIC)
		panic("ffs_statfs");
#endif /* FFS2 */

	sbp->f_bsize = fs->fs_fsize;
	sbp->f_iosize = fs->fs_bsize;
	sbp->f_blocks = fs->fs_dsize;
	FFS_SUM_ENTER(ump);
	sbp->f_bfree = fs->fs_cstotal.cs_nbfree * fs->fs_frag +
	    fs->fs_cstotal.cs_nffree;
	sbp->f_bavail = sbp->f_bfree -
	    ((int64_t)fs->fs_dsize * fs->fs_minfree / 100);
	sbp->f_files = fs->fs_ncg * fs->fs_ipg - ROOTINO;
	sbp->f_ffree = fs->fs_cstotal.cs_nifree;
	sbp->f_favail = sbp->f_ffree;
	FFS_SUM_LEAVE(ump);
	copy_statfs_info(sbp, mp);

	return (0);
}

struct ffs_sync_args {
	int allerror;
	struct proc *p;
	int waitfor;
	int nlink0;
	int inflight;
	struct ucred *cred;
};

#ifdef UPC
/*
 * The mounted provider remains allocated until this call returns. DIRECT
 * or ACYCLIC providers with PAGEIO retain a reference and supply a flush
 * callback. Other providers keep their existing filesystem behavior.
 * A generic cache ioctl does not establish bounded I/O dependencies or
 * hardware support.
 */
int
ffs_sync_dev_cache(struct mount *mp)
{
	int error, held;

	/*
	 * Sample vfs.ffs.fsync_flush after data and metadata I/O completes.
	 * Changing it cannot cancel a cache flush already in progress.
	 */
	if (!READ_ONCE(ffs_fsync_flush))
		return 0;
	if (mp == NULL || mp->mnt_io_provider == NULL ||
	    ((mp->mnt_io_provider->bp_caps & BIO_CAP_NOVFS) == 0 ||
	    (mp->mnt_io_provider->bp_caps & BIO_CAP_PAGEIO) == 0))
		return 0;

	/* Even a provider that has started closing can return a sync error. */
	held = vfs_kernel_enter();
	error = bio_provider_sync(mp->mnt_io_provider);
	if (held)
		KERNEL_UNLOCK();
	return error;
}
#endif

/* A clean sample skips reference acquisition, including on the free list. */
static int
ffs_sync_select(struct vnode *vp, void *arg)
{
	struct ffs_sync_args *fsa = arg;
	struct inode *ip;
	u_int flags;

	MUTEX_ASSERT_LOCKED(&vp->v_buf_mtx);
	MUTEX_ASSERT_LOCKED(&vp->v_interlock);

	/* The mount's syncer vnode has no inode or pending filesystem work. */
	if (vp->v_type == VNON && vp->v_tag == VT_VFS)
		return 0;
	if (vp->v_type == VNON || vp->v_data == NULL)
		return -1;
	ip = VTOI(vp);
	flags = UFS_INODE_FLAGS(ip);
	if ((flags & (IN_ACCESS | IN_CHANGE | IN_MODIFIED | IN_UPDATE)) ||
	    (fsa->waitfor == MNT_WAIT && (flags & IN_LAZYMOD)) ||
	    vp->v_numdirty != 0)
		return 1;

	/*
	 * Dirty candidates are counted after their reference and lock complete.
	 */
	if (READ_ONCE(ip->i_effnlink) == 0)
		fsa->nlink0 = MIN(fsa->nlink0 + 1, 65536);
	return 0;
}

int
ffs_sync_vnode(struct vnode *vp, void *arg)
{
	struct ffs_sync_args *fsa = arg;
	struct inode *ip;
	int error, nlink0 = 0;

	/*
	 * The marker iterator acquired the reference and exclusive vnode lock.
	 */
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE || vp->v_type == VNON);
	if (vp->v_type == VNON || vp->v_data == NULL)
		return (0);

	ip = VTOI(vp);

	if (READ_ONCE(ip->i_effnlink) == 0)
		nlink0 = 1;

	if ((UFS_INODE_FLAGS(ip) &
	    (IN_ACCESS | IN_CHANGE | IN_MODIFIED | IN_UPDATE)) == 0 &&
	    !(fsa->waitfor == MNT_WAIT &&
	    (UFS_INODE_FLAGS(ip) & IN_LAZYMOD)) &&
	    buf_vlist_empty(vp, BUF_VLIST_DIRTY))
		goto end;

	/*
	 * The exclusive fsync lock below protects deferred timestamp updates.
	 */
	if (fsa->waitfor == MNT_WAIT && (UFS_INODE_FLAGS(ip) & IN_LAZYMOD))
		UFS_INODE_SET(ip, IN_MODIFIED);
	if ((error = VOP_FSYNC(vp, fsa->cred, fsa->waitfor, fsa->p)))
		fsa->allerror = error;

end:
	fsa->nlink0 = MIN(fsa->nlink0 + nlink0, 65536);
	return (0);
}

/*
 * Go through the disk queues to initiate sandbagged IO;
 * go through the inodes to write those that have been modified;
 * initiate the writing of the super block if it has been modified.
 *
 * Should always be called with the mount point locked.
 */
int
ffs_sync(struct mount *mp, int waitfor, int stall, struct ucred *cred, struct proc *p)
{
	struct ufsmount *ump = VFSTOUFS(mp);
	struct fs *fs;
	int error, allerror = 0, clean, fmod;
	struct ffs_sync_args fsa;
	uint64_t cg_generation;

#ifdef UPC
	if (waitfor == MNT_LAZY &&
	    ISSET(READ_ONCE(ump->um_devvp->v_wbopenings), BIO_WB_SHARED)) {
		struct vnode *devvp = ump->um_devvp;
		u_int queue;

		/* A mount sync holds the device across the capacity update. */
		KERNEL_LOCK();
		queue = bio_writebehind_openings(devvp);
		KERNEL_UNLOCK();
		if (queue != READ_ONCE(devvp->v_wbopenings))
			uvm_pc_writebehind_device(devvp, queue);
	}
#endif

	fs = ump->um_fs;
	if (stall)
		ffs_cgcache_block(mp);
	/*
	 * Write back modified superblock.
	 * Consistency check that the superblock
	 * is still in the buffer cache.
	 */
	FFS_STATE_ENTER(ump);
	if (fs->fs_fmod != 0 && fs->fs_ronly != 0) {
		printf("fs = %s\n", fs->fs_fsmnt);
		panic("update: rofs mod");
	}
	FFS_STATE_LEAVE(ump);

	/*
	 * Write back each (modified) inode.
	 */
	fsa.allerror = 0;
	fsa.p = p;
	fsa.cred = cred;
	fsa.waitfor = waitfor;
	fsa.nlink0 = 0;
	fsa.inflight = 0;

	/*
	 * Don't traverse the vnode list if we want to skip all of them.
	 */
	if (waitfor != MNT_LAZY) {
		vfs_mount_foreach_vnode_locked(mp, ffs_sync_select,
		    ffs_sync_vnode, &fsa, &fsa.inflight);
		allerror = fsa.allerror;
	}

	/*
	 * Force stale file system control information to be flushed.
	 */
	if (waitfor != MNT_LAZY) {
		vn_lock(ump->um_devvp, LK_EXCLUSIVE | LK_RETRY);
		if ((error = VOP_FSYNC(ump->um_devvp, cred, waitfor, p)) != 0)
			allerror = error;
		VOP_UNLOCK(ump->um_devvp);
	}
#ifdef QUOTA
	if (READ_ONCE(mp->mnt_flag) & MNT_QUOTA) {
		int held;

		held = vfs_kernel_enter();
		if ((error = qsync(mp)) != 0 && allerror == 0)
			allerror = error;
		if (held)
			KERNEL_UNLOCK();
	}
#endif
	/* Include metadata created by quota sync before any clean marker. */
	if ((error = ffs_cgcache_sync(ump, waitfor)) != 0)
		allerror = error;
	/*
	 * Write back modified superblock.
	 */
	FFS_STATE_ENTER(ump);
	cg_generation = ffs_cg_generation(ump);
	clean = fs->fs_clean;
	fmod = fs->fs_fmod;
	if (stall && fs->fs_ronly == 0) {
		fs->fs_fmod = 1;
		if (allerror == 0 && fsa.nlink0 == 0 && fsa.inflight == 0) {
			fs->fs_clean = (fs->fs_flags & FS_UNCLEAN) ? 0 : 1;
#if 0
			printf("%s force clean (dangling %d inflight %d)\n",
			    mp->mnt_stat.f_mntonname, fsa.nlink0, fsa.inflight);
#endif
		} else {
			fs->fs_clean = 0;
#if 0
			printf("%s force dirty (dangling %d inflight %d)\n",
			    mp->mnt_stat.f_mntonname, fsa.nlink0, fsa.inflight);
#endif
		}
	}
	error = fs->fs_fmod != 0;
	FFS_STATE_LEAVE(ump);
	if (error && (error = ffs_sbupdate(ump, waitfor)) != 0)
		allerror = error;
	FFS_STATE_ENTER(ump);
	fs->fs_clean = clean;
	fs->fs_fmod = !fs->fs_ronly && (fmod || allerror != 0 ||
	    ffs_cg_generation(ump) != cg_generation);
	FFS_STATE_LEAVE(ump);

#ifdef UPC
	/* NOWAIT may still have queued metadata: a Flush cannot certify it. */
	if (allerror == 0 && waitfor == MNT_WAIT)
		allerror = ffs_sync_dev_cache(mp);
#endif
	if (stall)
		ffs_cgcache_unblock(mp);
	return (allerror);
}

/*
 * Look up a FFS dinode number to find its incore vnode, otherwise read it
 * in from disk.  If it is in core, wait for the lock bit to clear, then
 * return the inode locked.  Detection and handling of mount points must be
 * done by the calling routine.
 */
/*
 * A cold read holds the new inode exclusively. Copying the dinode onto the
 * stack lets the caller release the buffer before allocating from a dinode
 * pool, calling vput or initializing an alias.
 */
union ffs_vget_dinode {
	struct ufs1_dinode d1;
#ifdef FFS2
	struct ufs2_dinode d2;
#endif
};

/*
 * ffs_vget already has a mount reference. It takes the mount update read
 * reference after inserting and locking the new inode and holds it across no
 * other inode acquisition. Root lookup, an update or unmount writer, a closing
 * mount and devices lacking DIRECT or ACYCLIC continue with the kernel lock
 * held. DIRECT and ACYCLIC both exclude nested filesystem and user-memory I/O
 * even if strategy takes its fallback. A device may start closing after the
 * readiness check, and its errors must reach the caller.
 *
 * The device vnode and mounted provider remain referenced. bread claims the
 * buffer and takes references for the requests it issues. Failure to start the
 * unlocked read, memory pressure, tracing and I/O errors can still require the
 * kernel lock. The update read reference and vnode pin are released before
 * vput or ffs_vinit.
 */
static int
ffs_vget_read_inode(struct inode *ip, union ffs_vget_dinode *dinode,
    int *fstype, int *oldids)
{
	struct vnode *vp = ITOV(ip);
	struct mount *mp = vp->v_mount;
	struct ufsmount *ump = ip->i_ump;
	struct vnode *devvp;
	struct fs *fs;
	struct buf *bp;
	daddr_t block;
	size_t dinodesize;
	int error, size, offset, admitted = 0;
#ifdef BIO_PROVIDER_ENABLED
	struct bio_provider *provider;
#endif

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(VTOI(vp) == ip && ip->i_din1 == NULL);
#ifdef BIO_PROVIDER_ENABLED
	if (!cold && panicstr == NULL && ip->i_number != ROOTINO &&
	    mp != NULL && !rw_write_held(&mp->mnt_lock) &&
	    vfs_mount_read_enter(mp, NULL)) {
		provider = mp->mnt_io_provider;
		if (provider != NULL &&
		    (provider->bp_caps & BIO_CAP_NOVFS) != 0 &&
		    provider->bp_devvp == ump->um_devvp &&
		    provider->bp_dev == ump->um_dev &&
		    vn_lock_pin(vp) == 0)
			admitted = 1;
		else
			vfs_mount_read_leave(mp);
	}
#endif

	/*
	 * Mount flags and geometry may change during the hash and inode waits.
	 */
	fs = ump->um_fs;
	devvp = ump->um_devvp;
	*fstype = ump->um_fstype;
	*oldids = fs->fs_magic == FS_UFS1_MAGIC &&
	    fs->fs_inodefmt < FS_44INODEFMT;
	dinodesize = sizeof(struct ufs1_dinode);
#ifdef FFS2
	if (*fstype == UM_UFS2)
		dinodesize = sizeof(struct ufs2_dinode);
#endif
	block = fsbtodb(fs, ino_to_fsba(fs, ip->i_number));
	size = fs->fs_bsize;
	offset = ino_to_fsbo(fs, ip->i_number);
	error = bread(devvp, block, size, &bp);
	if (error == 0 && (bp->b_resid != 0 || bp->b_bcount != size ||
	    bp->b_bufsize < size || offset < 0 ||
	    (size_t)offset >= (size_t)size / dinodesize)) {
		/*
		 * A partial disk inode cannot be installed or marked valid in
		 * the cache.
		 */
		SET(bp->b_flags, B_INVAL);
		error = EIO;
	}
	if (error == 0) {
#ifdef FFS2
		if (*fstype == UM_UFS2)
			dinode->d2 = ((struct ufs2_dinode *)bp->b_data)[offset];
		else
#endif
			dinode->d1 = ((struct ufs1_dinode *)bp->b_data)[offset];
	}
	brelse(bp);
	if (admitted) {
		vn_lock_unpin(vp);
		vfs_mount_read_leave(mp);
	}
	return (error);
}

static int
ffs_vget_held(struct mount *mp, ino_t ino, struct vnode **vpp, int fh)
{
#ifdef UPC
	const struct vops *vops = &ffs_page_vops;
#else
	const struct vops *vops = &ffs_vops;
#endif
	struct inode *ip;
	union ffs_vget_dinode dinode;
	struct ufsmount *ump;
	struct vnode *vp;
	dev_t dev;
	int error, fstype, oldids;

	if (ino > (ufsino_t)-1)
		panic("ffs_vget: alien ino_t %llu", (unsigned long long)ino);

	ump = VFSTOUFS(mp);
	dev = ump->um_dev;
retry:
	if ((*vpp = ufs_ihashget(mp, dev, ino, fh)) != NULL)
		return (0);

	/* Allocate a new vnode/inode. */
#ifdef MULTIPROCESSOR
	if (!cold && panicstr == NULL && _kernel_lock_held() &&
	    vfs_mount_read_enter(mp, NULL)) {
		error = getnewvnode(VT_UFS, mp, vops, &vp);
		vfs_mount_read_leave(mp);
	} else
#endif
		error = getnewvnode(VT_UFS, mp, vops, &vp);
	if (error != 0) {
		*vpp = NULL;
		return (error);
	}

#ifdef VFSLCKDEBUG
	vp->v_flag |= VLOCKSWORK;
#endif
	ip = pool_get(&ffs_ino_pool, PR_WAITOK|PR_ZERO);
	rrw_init_flags(&ip->i_lock, "inode", RWL_DUPOK | RWL_IS_VNODE);
	mtx_init(&ip->i_mtx, IPL_NONE);
	ip->i_ump = ump;
	vref(ip->i_devvp);
	SMR_PTR_SET_LOCKED(&vp->v_data, ip);
	ip->i_vnode = vp;
	ip->i_fs = ump->um_fs;
	ip->i_dev = dev;
	ip->i_number = ino;
	ip->i_vtbl = &ffs_vtbl;

	/*
	 * Put it onto its hash chain and lock it so that other requests for
	 * this inode will block if they arrive while we are sleeping waiting
	 * for old data structures to be purged or for the contents of the
	 * disk portion of this inode to be read.
	 */
	error = ufs_ihashins(ip);
	
	if (error) {
		/*
		 * VOP_INACTIVE will treat this as a stale file
		 * and recycle it quickly
		 */
		vrele(vp);

		if (error == EEXIST)
			goto retry;

		return (error);
	}


	/*
	 * The inode buffer is read after the hash lookup and exclusive inode
	 * lock.
	 */
	error = ffs_vget_read_inode(ip, &dinode, &fstype, &oldids);
	if (error) {
		/*
		 * The disk inode was never installed. Inactive will release
		 * it.
		 */
		vput(vp);
		*vpp = NULL;
		return (error);
	}

	/*
	 * Release both locks before pool allocation or vnode initialization
	 * can sleep.
	 */
#ifdef FFS2
	if (fstype == UM_UFS2) {
		ip->i_din2 = pool_get(&ffs_dinode2_pool, PR_WAITOK);
		*ip->i_din2 = dinode.d2;
	} else
#endif
	{
		ip->i_din1 = pool_get(&ffs_dinode1_pool, PR_WAITOK);
		*ip->i_din1 = dinode.d1;
	}

	ip->i_effnlink = DIP(ip, nlink);

	/*
	 * Initialize the vnode from the inode, check for aliases.
	 * Note that the underlying vnode may have changed.
	 */
	if ((error = ffs_vinit(mp, &vp)) != 0) {
		vput(vp);
		*vpp = NULL;
		return (error);
	}
#ifdef UPC
	/* A newly allocated inode receives its type in ufs_makeinode(). */
	atomic_setbits_int(&vp->v_attrflags, VATTR_READ);
#endif

	/*
	 * Set up a generation number for this inode if it does not
	 * already have one. This should only happen on old filesystems.
	 */
	if (DIP(ip, gen) == 0) {
		while (DIP(ip, gen) == 0)
			DIP_ASSIGN(ip, gen, arc4random());
		if ((vp->v_mount->mnt_flag & MNT_RDONLY) == 0)
			UFS_INODE_SET(ip, IN_MODIFIED);
	}

	/*
	 * Ensure that uid and gid are correct. This is a temporary
	 * fix until fsck has been changed to do the update.
	 */
	/*
	 * The saved format selects the dinode decoder even if pool allocation
	 * sleeps.
	 */
	if (oldids) {
		ip->i_ffs1_uid = ip->i_din1->di_ouid;
		ip->i_ffs1_gid = ip->i_din1->di_ogid;
	}

	*vpp = vp;

	return (0);
}

/*
 * Hold the mount busy before reading ump, fs or dev. Keep it busy across the
 * hash lookup, allocation and disk read. A thread that already holds the
 * mount write lock must not acquire it recursively. Bootstrap and panic
 * paths use the kernel lock.
 */
static int
ffs_vget_impl(struct mount *mp, ino_t ino, struct vnode **vpp, int fh)
{
	int busy = 0, error, held;

	*vpp = NULL;

	/*
	 * The callback already holds a reference that keeps the mount
	 * geometry valid.
	 */
	if (!cold && panicstr == NULL && curproc->p_vfs_admitted != mp &&
	    !rw_write_held(&mp->mnt_lock)) {
		error = vfs_busy(mp, VB_READ|VB_NOWAIT|VB_DUPOK);
		if (error != 0)
			return (EBUSY);
		busy = 1;
	}

	/* A hash hit can select and lock the inode without the kernel lock. */
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
		*vpp = ufs_ihashget(mp, VFSTOUFS(mp)->um_dev, ino, fh);
		if (*vpp != NULL) {
			error = 0;
			goto out;
		}
	}
#endif
	/*
	 * Cold inode allocation and removal of special-device aliases still
	 * take the kernel lock.
	 */
	held = vfs_kernel_enter();
	error = ffs_vget_held(mp, ino, vpp, fh);
	if (held)
		KERNEL_UNLOCK();
#ifdef MULTIPROCESSOR
out:
#endif
	if (busy)
		vfs_unbusy(mp);
	return (error);
}

int
ffs_vget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	return ffs_vget_impl(mp, ino, vpp, 0);
}

int
ffs_fhget(struct mount *mp, ino_t ino, struct vnode **vpp)
{
	int error;

	error = ffs_vget_impl(mp, ino, vpp, 1);
	if (error == 0 && DIP(VTOI(*vpp), nlink) <= 0) {
		vput(*vpp);
		*vpp = NULL;
		return ESTALE;
	}
	return error;
}

/*
 * File handle to vnode
 *
 * Have to be really careful about stale file handles.
 */
int
ffs_fhtovp(struct mount *mp, struct fid *fhp, struct vnode **vpp)
{
	struct ufid *ufhp;
	int busy, error;

	ufhp = (struct ufid *)fhp;
	if (ufhp->ufid_len != sizeof(*ufhp))
		return EINVAL;

	/*
	 * A file handle holds no vnode reference before VGET. Reading the
	 * cylinder group frontier can release the kernel lock. A mount
	 * reference covers validation and VGET, and an unmount writer prevents
	 * access to the cylinder group table.
	 */
	busy = curproc->p_vfs_admitted != mp;
	if (busy && vfs_busy(mp, VB_READ | VB_NOWAIT | VB_DUPOK) != 0)
		return ESTALE;
	error = ffs_checkrange(mp, ufhp->ufid_ino);
	if (error == 0)
		error = ufs_fhtovp(mp, ufhp, vpp);
	if (busy)
		vfs_unbusy(mp);
	return error;
}

/*
 * Vnode pointer to File handle
 */
int
ffs_vptofh(struct vnode *vp, struct fid *fhp)
{
	struct inode *ip;
	struct ufid *ufhp;

	ip = VTOI(vp);
	ufhp = (struct ufid *)fhp;
	ufhp->ufid_len = sizeof(struct ufid);
	ufhp->ufid_ino = ip->i_number;
	ufhp->ufid_gen = DIP(ip, gen);

	return (0);
}

/*
 * Write a superblock and associated information back to disk.
 */
int
ffs_sbupdate(struct ufsmount *mp, int waitfor)
{
	return ffs_sbwrite(mp, waitfor, 0);
}

static int
ffs_sbwrite(struct ufsmount *mp, int waitfor, int promote)
{
	struct fs *dfs, *fs = mp->um_fs;
	struct buf *bp;
	int blks;
	caddr_t space;
	int i, size, error, allerror = 0;

	/*
	 * First write back the summary information.
	 */
	blks = howmany(fs->fs_cssize, fs->fs_fsize);
	space = (caddr_t)fs->fs_csp;
	for (i = 0; i < blks; i += fs->fs_frag) {
		size = fs->fs_bsize;
		if (i + fs->fs_frag > blks)
			size = (blks - i) * fs->fs_fsize;
		bp = getblk(mp->um_devvp, fsbtodb(fs, fs->fs_csaddr + i),
		    size, 0, INFSLP);
		FFS_SUM_ENTER(mp);
		memcpy(bp->b_data, space, size);
		FFS_SUM_LEAVE(mp);
		space += size;
		if (waitfor != MNT_WAIT)
			bawrite(bp);
		else if ((error = bwrite(bp)))
			allerror = error;
	}

	/*
	 * Now write back the superblock itself. If any errors occurred
	 * up to this point, then fail so that the superblock avoids
	 * being written out as clean.
	 */
	if (allerror) {
		FFS_STATE_ENTER(mp);
		fs->fs_fmod = !fs->fs_ronly;
		FFS_STATE_LEAVE(mp);
		return (allerror);
	}

	bp = getblk(mp->um_devvp,
	    fs->fs_sblockloc >> (fs->fs_fshift - fs->fs_fsbtodb),
	    (int)fs->fs_sbsize, 0, INFSLP);
	FFS_STATE_ENTER(mp);
	fs->fs_fmod = 0;
#ifndef BOOT_KERNEL
	fs->fs_time = gettime();
#endif
	/* cc_summary protects the copy of cstotal. */
	FFS_SUM_ENTER(mp);
	memcpy(bp->b_data, fs, fs->fs_sbsize);
	FFS_SUM_LEAVE(mp);
	FFS_STATE_LEAVE(mp);
	/* Restore compatibility to old file systems.		   XXX */
	dfs = (struct fs *)bp->b_data;				/* XXX */
	if (promote) {
		dfs->fs_ronly = 0;
		dfs->fs_clean = 0;
	}
	if (fs->fs_postblformat == FS_42POSTBLFMT)		/* XXX */
		dfs->fs_nrpos = -1;				/* XXX */
	if (fs->fs_inodefmt < FS_44INODEFMT) {			/* XXX */
		int32_t *lp, tmp;				/* XXX */
								/* XXX */
		lp = (int32_t *)&dfs->fs_qbmask;		/* XXX */
		tmp = lp[4];					/* XXX */
		for (i = 4; i > 0; i--)				/* XXX */
			lp[i] = lp[i-1];			/* XXX */
		lp[0] = tmp;					/* XXX */
	}							/* XXX */
	dfs->fs_maxfilesize = mp->um_savedmaxfilesize;		/* XXX */

	ffs1_compat_write(dfs, mp);

	if (waitfor != MNT_WAIT)
		bawrite(bp);
	else if ((error = bwrite(bp)))
		allerror = error;

	if (allerror != 0) {
		FFS_STATE_ENTER(mp);
		fs->fs_fmod = !fs->fs_ronly;
		FFS_STATE_LEAVE(mp);
	}
	return (allerror);
}

int
ffs_init(struct vfsconf *vfsp)
{
	static int done;

	if (done)
		return (0);

	done = 1;

	ufs_bmap_init();
	pool_init(&ffs_ino_pool, sizeof(struct inode), 0, IPL_NONE,
	    PR_WAITOK, "ffsino", NULL);
	pool_init(&ffs_dinode1_pool, sizeof(struct ufs1_dinode), 0, IPL_NONE,
	    PR_WAITOK, "dino1pl", NULL);
#ifdef FFS2
	pool_init(&ffs_dinode2_pool, sizeof(struct ufs2_dinode), 0, IPL_NONE,
	    PR_WAITOK, "dino2pl", NULL);
#endif

	return (ufs_init(vfsp));
}

#ifndef SMALL_KERNEL
const struct sysctl_bounded_args ffs_vars[] = {
#ifdef UFS_DIRHASH
	{ FFS_DIRHASH_DIRSIZE, &ufs_mindirhashsize, 0, INT_MAX },
	{ FFS_DIRHASH_MAXMEM, &ufs_dirhashmaxmem, 0, INT_MAX },
	{ FFS_DIRHASH_MEM, &ufs_dirhashmem, SYSCTL_INT_READONLY },
#endif
#ifdef UPC
	{ FFS_FSYNC_FLUSH, &ffs_fsync_flush, 0, 1 },
#endif
};

/*
 * fast filesystem related variables.
 */
int
ffs_sysctl(int *name, u_int namelen, void *oldp, size_t *oldlenp, void *newp,
    size_t newlen, struct proc *p)
{
	return sysctl_bounded_arr(ffs_vars, nitems(ffs_vars), name,
	    namelen, oldp, oldlenp, newp, newlen);
}
#endif /* SMALL_KERNEL */
