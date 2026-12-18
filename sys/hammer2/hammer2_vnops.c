/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2022-2023 Tomohiro Kusumi <tkusumi@netbsd.org>
 * Copyright (c) 2011-2022 The DragonFly Project.  All rights reserved.
 *
 * This code is derived from software contributed to The DragonFly Project
 * by Matthew Dillon <dillon@dragonflybsd.org>
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 * 3. Neither the name of The DragonFly Project nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific, prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "hammer2.h"

#include <sys/limits.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/namei.h>
#include <sys/uio.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/specdev.h>

#include <uvm/uvm.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_pc_io.h>
#include <uvm/uvm_vnode.h>

#include <miscfs/fifofs/fifo.h>

#ifdef DIAGNOSTIC
extern int prtactive;
#endif

static int
hammer2_inactive(void *v)
{
	struct vop_inactive_args /* {
		struct vnode *a_vp;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);

#ifdef DIAGNOSTIC
	if (prtactive && vp->v_usecount != 0)
		vprint("hammer2_inactive: pushing active", vp);
#endif
	/*
	 * Take the inode lock to interlock with changes to ip->vp and
	 * the last unlink. The inode can be reached without the vnode.
	 */
	hammer2_inode_lock(ip, 0);
	if (ip->flags & HAMMER2_INODE_ISUNLINKED) {
		/*
		 * Since vrecycle() need not reclaim the vnode, queue the
		 * unlinked inode for deletion on media while we have it.
		 */
		if ((ip->flags & HAMMER2_INODE_DELETING) == 0) {
			atomic_set_int(&ip->flags, HAMMER2_INODE_DELETING);
			hammer2_inode_delayed_sideq(ip);
		}
		hammer2_inode_unlock(ip);

		/* Recycle immediately if possible. */
		VOP_UNLOCK(vp);
		vrecycle(vp, ap->a_p);
	} else {
		hammer2_inode_unlock(ip);

		VOP_UNLOCK(vp);
	}

	return (0);
}

static int
hammer2_reclaim(void *v)
{
	struct vop_reclaim_args /* {
		struct vnode *a_vp;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_dev_t *hmp;
	hammer2_devvp_t *e;
	hammer2_inode_t *ip = VTOI(vp);

#ifdef DIAGNOSTIC
	if (prtactive && vp->v_usecount != 0)
		vprint("hammer2_reclaim: pushing active", vp);
#endif
	if (ip == NULL)
		return (0);

	/* The inode lock is required to disconnect it. */
	hammer2_inode_lock(ip, 0);

	/* Purge old data structures associated with the inode. */
	cache_purge(vp);

	hmp = ip->pmp->pfs_hmps[0];
	KASSERT(hmp);
	TAILQ_FOREACH(e, &hmp->devvp_list, entry)
		vrele(e->devvp);

	vnode_interlock_enter(vp);
	vp->v_data = NULL;
	ip->vp = NULL;
	mtx_leave(&vp->v_interlock);

	/*
	 * Delete the file on-media.  This should have been handled by the
	 * inactivation.  The operation is likely still queued on the inode
	 * though so only complain if the stars don't align.
	 */
	if ((ip->flags & (HAMMER2_INODE_ISUNLINKED | HAMMER2_INODE_DELETING)) ==
	    HAMMER2_INODE_ISUNLINKED) {
		atomic_set_int(&ip->flags, HAMMER2_INODE_DELETING);
		hammer2_inode_delayed_sideq(ip);
		hprintf("inum %016llx unlinked but not disposed\n",
		    (long long)ip->meta.inum);
	}
	hammer2_inode_unlock(ip);

	/*
	 * Modified inodes will already be on SIDEQ or SYNCQ, no further
	 * action is needed.
	 *
	 * We cannot safely synchronize the inode from inside the reclaim
	 * due to potentially deep locks held as-of when the reclaim occurs.
	 * Interactions and potential deadlocks abound.  We also can't do it
	 * here without desynchronizing from the related directory entrie(s).
	 */
	hammer2_inode_drop(ip); /* vp ref */

	/*
	 * XXX handle background sync when ip dirty, kernel will no longer
	 * notify us regarding this inode because there is no longer a
	 * vnode attached to it.
	 */
	return (0);
}

/*
 * Currently this function synchronizes the front-end inode state to the
 * backend chain topology, then flushes the inode's chain and sub-topology
 * to backend media.  This function does not flush the root topology down to
 * the inode.
 */
static int
hammer2_fsync(void *v)
{
	struct vop_fsync_args /* {
		struct vnode *a_vp;
		struct ucred *a_cred;
		int a_waitfor;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);
	int error = 0, chain_error = 0, error2;
	uint64_t target;

	/*
	 * Flush dirty pages before flushing the inode. Pageout can
	 * change the block references in the inode's chain. Some
	 * changes cached entirely in the hammer2_inode structure may
	 * also require reads when we synchronize the inode below.
	 */
	if (vp->v_type == VREG) {
		if (ap->a_waitfor == MNT_LAZY)
			return (uvm_pc_flush_lazy(vp));
		error = uvm_pc_flush(vp, 0, 0, UVM_PC_SYNC);
		if (error)
			return (error);
	} else if (vp->v_type == VBLK || vp->v_type == VCHR) {
		error = spec_fsync(v);
		if (error)
			return (error);
	}
	hammer2_trans_init(ip->pmp, 0);

	/* Flush any inode changes. */
	hammer2_inode_lock(ip, 0);
	if (ip->flags & (HAMMER2_INODE_RESIZED|HAMMER2_INODE_MODIFIED))
		chain_error |= hammer2_inode_chain_sync(ip);

	/*
	 * Flush dirty chains related to the inode.
	 *
	 * NOTE! We are not in a flush transaction.  The inode remains on
	 *	 the sideq so the filesystem syncer can synchronize it to
	 *	 the volume root.
	 */
	chain_error |= hammer2_inode_chain_flush(ip, HAMMER2_XOP_INODE_STOP);

	hammer2_inode_unlock(ip);
	hammer2_trans_done(ip->pmp, 0);

	if (error == 0)
		error = hammer2_error_to_errno(chain_error);
	if (ap->a_waitfor != MNT_LAZY) {
		target = hammer2_wsync_target(ip->wsync);
		error2 = hammer2_pfs_fsync_devices(ip->pmp, ap->a_waitfor);
		if (error == 0)
			error = error2;
		if (error == 0 && ap->a_waitfor == MNT_WAIT)
			error = hammer2_wsync_waitfor(ip->wsync, target);
	}
	if (error == 0)
		error = hammer2_pfs_error(ip->pmp);
	hammer2_pfs_record_error(ip->pmp, error);
	return (error);
}

/*
 * Internal VOP_FSYNC callers such as the syncer do not invoke this
 * callback. VFS drops the vnode lock and retains the mount read
 * reference across the commit. A whole-PFS commit is conservative
 * but includes ancestor dependencies.
 */
static int
hammer2_fsync_commit(struct mount *mp)
{
	hammer2_pfs_t *pmp = mp->mnt_data;

	if (READ_ONCE(pmp->rdonly))
		return (hammer2_pfs_error(pmp));
	return (hammer2_pfs_commit(pmp));
}

enum hammer2_resize {
	HAMMER2_RESIZE,
	HAMMER2_PREPARE,
	HAMMER2_ROLLBACK
};

static int hammer2_upc_truncate(struct vnode *, off_t, enum hammer2_resize);

/* VN_KNOTE can run after the inode has been detached. */
static void
hammer2_knote(struct vnode *vp, long hint)
{
	struct vnode_event *ve;

	ve = vn_event_enter(vp);
	if (ve != NULL) {
		knote_locked(&ve->ve_klist, hint);
		vn_event_leave(vp, ve);
	}
}

/* Readers of an event must never wait on the vnode or inode lock. */
static void
hammer2_notify(struct vnode *vp, long hint)
{
	hammer2_inode_t *ip = VTOI(vp);

	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	if (vp->v_type == VREG) {
		membar_sync();
		vn_event_notify(vp, hint, ip->meta.size);
		return;
	}
	vnode_interlock_enter(vp);
	ip->event_size = ip->meta.size;
	mtx_leave(&vp->v_interlock);
	VN_KNOTE(vp, hint);
}

static int
hammer2_access(void *v)
{
	struct vop_access_args /* {
		struct vnode *a_vp;
		int a_mode;
		struct ucred *a_cred;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);

	/* Nobody may write an immutable inode. */
	if ((ap->a_mode & VWRITE) && (ip->meta.uflags & IMMUTABLE))
		return (EPERM);

	return (vaccess(vp->v_type, ip->meta.mode & ALLPERMS,
	    hammer2_inode_to_uid(ip), hammer2_inode_to_gid(ip), ap->a_mode,
	    ap->a_cred));
}

static int
hammer2_getattr(void *v)
{
	struct vop_getattr_args /* {
		struct vnode *a_vp;
		struct vattr *a_vap;
		struct ucred *a_cred;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	hammer2_inode_t *ip = VTOI(vp);
	struct mount *mp = vp->v_mount;
	int entered = ap->a_flags & VGETATTR_ADMITTED;

	if (entered && (mp == NULL || !vfs_mount_read_enter(mp, NULL)))
		return (EAGAIN);

	/* Some callers hold only a reference to this vnode. */
	hammer2_mtx_sh(&ip->lock);
	vap->va_fsid = READ_ONCE(mp->mnt_stat.f_fsid.val[0]);
	vap->va_fileid = ip->meta.inum;
	vap->va_mode = ip->meta.mode & ~S_IFMT;
	vap->va_nlink = ip->meta.nlinks;
	vap->va_uid = hammer2_inode_to_uid(ip);
	vap->va_gid = hammer2_inode_to_gid(ip);
	vap->va_rdev = (vp->v_type == VCHR || vp->v_type == VBLK) ?
	    makedev(ip->meta.rmajor, ip->meta.rminor) : NODEV;
	vap->va_size = ip->meta.size;
	vap->va_flags = ip->meta.uflags;
	hammer2_time_to_timespec(ip->meta.ctime, &vap->va_ctime);
	hammer2_time_to_timespec(ip->meta.mtime, &vap->va_mtime);
#ifdef HAMMER2_ATIME
	hammer2_time_to_timespec(ip->meta.atime, &vap->va_atime);
#else
	hammer2_time_to_timespec(ip->meta.mtime, &vap->va_atime);
#endif
	vap->va_gen = 1;
	vap->va_blocksize = READ_ONCE(mp->mnt_stat.f_iosize);
	if (ip->meta.type == HAMMER2_OBJTYPE_DIRECTORY) {
		/*
		 * We cannot calculate directory use separately from the
		 * files under it, so assume one inode for now.
		 */
		vap->va_bytes = HAMMER2_INODE_BYTES;
	} else {
		vap->va_bytes = hammer2_inode_data_count(ip);
	}
	vap->va_type = hammer2_get_vtype(ip->meta.type);
	vap->va_filerev = 0;
	hammer2_mtx_unlock(&ip->lock);
	if (entered)
		vfs_mount_read_leave(mp);

	return (0);
}

static int
hammer2_chown(struct vnode *vp, uid_t uid, gid_t gid, struct ucred *cred)
{
	hammer2_inode_t *ip = VTOI(vp);
	struct uuid uuid_uid, uuid_gid;
	uid_t ouid;
	gid_t ogid;
	uint64_t ctime;
	uint32_t imode;
	int error;

	hammer2_mtx_assert_ex(&ip->lock);

	ouid = hammer2_inode_to_uid(ip);
	ogid = hammer2_inode_to_gid(ip);

	if (uid == (uid_t)VNOVAL)
		uid = ouid;
	if (gid == (gid_t)VNOVAL)
		gid = ogid;
	/*
	 * If we do not own the file, are trying to change its uid, or
	 * are changing the group to one we do not belong to, the caller
	 * must be the superuser or the call fails.
	 */
	if ((cred->cr_uid != uid || uid != ouid ||
	    (gid != ogid && !groupmember(gid, cred))) &&
	    (error = suser_ucred(cred)))
		return (error);

	imode = ip->meta.mode;
	if (gid != ogid && cred->cr_uid != 0)
		imode &= ~S_ISGID;
	hammer2_guid_to_uuid(&uuid_uid, uid);
	hammer2_guid_to_uuid(&uuid_gid, gid);
	if (bcmp(&uuid_uid, &ip->meta.uid, sizeof(uuid_uid)) ||
	    bcmp(&uuid_gid, &ip->meta.gid, sizeof(uuid_gid)) ||
	    ip->meta.mode != imode) {
		hammer2_update_time(&ctime);
		hammer2_inode_modify(ip);
		hammer2_spin_ex(&ip->cluster_spin);
		ip->meta.uid = uuid_uid;
		ip->meta.gid = uuid_gid;
		ip->meta.mode = imode;
		ip->meta.ctime = ctime;
		hammer2_spin_unex(&ip->cluster_spin);
	}

	return (0);
}

static int
hammer2_chmod(struct vnode *vp, mode_t mode, struct ucred *cred)
{
	hammer2_inode_t *ip = VTOI(vp);
	uint64_t ctime;
	uint32_t imode;
	int error;

	hammer2_mtx_assert_ex(&ip->lock);

	if (cred->cr_uid != hammer2_inode_to_uid(ip) &&
	    (error = suser_ucred(cred)))
		return (error);
	if (cred->cr_uid) {
		if (vp->v_type != VDIR && (mode & S_ISTXT)) {
			error = EFTYPE;
			return (error);
		}
		if (!groupmember(hammer2_inode_to_gid(ip), cred) &&
		    (mode & S_ISGID)) {
			error = EPERM;
			return (error);
		}
	}

	imode = ip->meta.mode;
	imode &= ~ALLPERMS;
	imode |= (mode & ALLPERMS);
	if (ip->meta.mode != imode) {
		hammer2_update_time(&ctime);
		hammer2_inode_modify(ip);
		hammer2_spin_ex(&ip->cluster_spin);
		ip->meta.mode = imode;
		ip->meta.ctime = ctime;
		hammer2_spin_unex(&ip->cluster_spin);
	}

	return (0);
}

static int
hammer2_setattr(void *v)
{
	struct vop_setattr_args /* {
		struct vnode *a_vp;
		struct vattr *a_vap;
		struct ucred *a_cred;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vattr *vap = ap->a_vap;
	struct ucred *cred = ap->a_cred;
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_key_t oldsize;
	uint64_t ctime;
	int error = 0, error2, rdonly;
	long hint = NOTE_ATTRIB;

	/*
	 * Normally disallow setattr if there is no space, unless we
	 * are in emergency mode (might be needed to chflags -R noschg
	 * files prior to removal).
	 */
	if ((READ_ONCE(ip->pmp->flags) & HAMMER2_PMPF_EMERG) == 0 &&
	    hammer2_vfs_enospace(ip, 0, cred) > 1)
		return (ENOSPC);

	/* Check for unsettable attributes. */
	if (vap->va_type != VNON ||
	    vap->va_nlink != (nlink_t)VNOVAL ||
	    vap->va_fsid != (long)VNOVAL ||
	    vap->va_fileid != (u_quad_t)VNOVAL ||
	    vap->va_blocksize != (long)VNOVAL ||
	    vap->va_rdev != (dev_t)VNOVAL ||
	    vap->va_bytes != (u_quad_t)VNOVAL ||
	    vap->va_gen != (u_long)VNOVAL)
		return (EINVAL);

	error = hammer2_pfs_memory_check(ip->pmp,
	    vap->va_size != (u_quad_t)VNOVAL && vap->va_size <= ip->meta.size);
	if (error)
		return (error);

	hammer2_trans_init(ip->pmp, 0);
	hammer2_inode_lock(ip, 0);
	oldsize = ip->meta.size;
	rdonly = READ_ONCE(ip->pmp->rdonly);

	if (vap->va_flags != (u_long)VNOVAL) {
		if (vap->va_flags & ~(SF_APPEND | SF_IMMUTABLE |
		    UF_APPEND | UF_IMMUTABLE | UF_NODUMP)) {
			error = EOPNOTSUPP;
			goto done;
		}
		if (rdonly) {
			error = EROFS;
			goto done;
		}
		if (cred->cr_uid != hammer2_inode_to_uid(ip) &&
		    (error = suser_ucred(cred)))
			goto done;
		if (((ip->meta.uflags & (SF_IMMUTABLE | SF_APPEND)) &&
		    (cred->cr_uid != 0 || READ_ONCE(securelevel) > 0)) ||
		    (cred->cr_uid != 0 && (vap->va_flags & SF_SETTABLE))) {
			error = EPERM;
			goto done;
		}
		if (ip->meta.uflags != vap->va_flags) {
			hammer2_update_time(&ctime);
			hammer2_inode_modify(ip);
			hammer2_spin_ex(&ip->cluster_spin);
			WRITE_ONCE(ip->meta.uflags, vap->va_flags);
			ip->meta.ctime = ctime;
			hammer2_spin_unex(&ip->cluster_spin);
		}
		if (ip->meta.uflags & (IMMUTABLE | APPEND))
			goto done;
	}
	if (ip->meta.uflags & (IMMUTABLE | APPEND)) {
		error = EPERM;
		goto done;
	}

	if (vap->va_uid != (uid_t)VNOVAL || vap->va_gid != (gid_t)VNOVAL) {
		if (rdonly) {
			error = EROFS;
			goto done;
		}
		error = hammer2_chown(vp, vap->va_uid, vap->va_gid, cred);
		if (error)
			goto done;
	}

	if (vap->va_size != (u_quad_t)VNOVAL && ip->meta.size != vap->va_size) {
		switch (vp->v_type) {
		case VDIR:
			error = EISDIR;
			goto done;
		case VLNK:
		case VREG:
			if (rdonly) {
				error = EROFS;
				goto done;
			}
			if (vap->va_size > LLONG_MAX) {
				error = EFBIG;
				goto done;
			}
			/*
			 * The vnode lock serializes size changes. Drop the
			 * inode lock before draining pageout. The resize
			 * code takes upc_lock before the inode lock.
			 */
			hammer2_inode_unlock(ip);
			hammer2_trans_done(ip->pmp, HAMMER2_TRANS_SIDEQ);
			error = hammer2_upc_truncate(vp, vap->va_size,
			    HAMMER2_RESIZE);
			hammer2_trans_init(ip->pmp, 0);
			hammer2_inode_lock(ip, 0);
			if (error)
				goto done;
			hammer2_update_time(&ctime);
			hammer2_inode_modify(ip);
			ip->meta.ctime = ctime;
			ip->meta.mtime = ctime;
			break;
		default:
			error = EINVAL;
			goto done;
		}
	}

	if ((vap->va_vaflags & VA_UTIMES_CHANGE) ||
	    vap->va_atime.tv_nsec != VNOVAL ||
	    vap->va_mtime.tv_nsec != VNOVAL) {
		if (rdonly) {
			error = EROFS;
			goto done;
		}
		if (cred->cr_uid != hammer2_inode_to_uid(ip) &&
		    (error = suser_ucred(cred)) &&
		    ((vap->va_vaflags & VA_UTIMES_NULL) == 0 ||
		    (error = VOP_ACCESS(vp, VWRITE, cred, ap->a_p))))
			goto done;
		hammer2_inode_modify(ip);
		hammer2_update_time(&ip->meta.ctime);
		if (vap->va_atime.tv_nsec != VNOVAL)
			ip->meta.atime =
			    hammer2_timespec_to_time(&vap->va_atime);
		if (vap->va_mtime.tv_nsec != VNOVAL)
			ip->meta.mtime =
			    hammer2_timespec_to_time(&vap->va_mtime);
	}

	if (vap->va_mode != (mode_t)VNOVAL) {
		if (rdonly) {
			error = EROFS;
			goto done;
		}
		error = hammer2_chmod(vp, vap->va_mode, cred);
		if (error)
			goto done;
	}
	KKASSERT(error == 0);
done:
	/*
	 * If a truncation is still pending, sync the inode chain now.
	 * A later extension must not find the old data chains beyond EOF.
	 */
	if (READ_ONCE(ip->flags) & HAMMER2_INODE_RESIZED) {
		error2 = hammer2_error_to_errno(hammer2_inode_chain_sync(ip));
		hammer2_pfs_record_error(ip->pmp, error2);
		if (error == 0)
			error = error2;
	}
	if (ip->meta.size != oldsize) {
		hint |= NOTE_WRITE;
		if (ip->meta.size > oldsize)
			hint |= NOTE_EXTEND;
		else
			hint |= NOTE_TRUNCATE;
	}

	hammer2_inode_unlock(ip);
	hammer2_trans_done(ip->pmp, HAMMER2_TRANS_SIDEQ);
	if (error == 0 || (hint & NOTE_WRITE))
		hammer2_notify(vp, hint);
	return (error);
}

struct hammer2_dirbuf {
	char	*data;
	size_t	size;
	size_t	used;
	off_t	offset;
};

static int
hammer2_write_dirent(struct hammer2_dirbuf *db, hammer2_key_t key, ino_t ino,
    uint8_t type, uint16_t len, const char *name)
{
	struct dirent *dp;
	size_t reclen;

	if (len == 0 || len > MAXNAMLEN || memchr(name, '/', len) != NULL ||
	    memchr(name, '\0', len) != NULL)
		return (EIO);
	reclen = DIRENT_RECSIZE(len);
	if (reclen > db->size - db->used)
		return (ENOBUFS);

	dp = (struct dirent *)(db->data + db->used);
	memset(dp, 0, reclen);
	dp->d_fileno = ino & HAMMER2_DIRHASH_USERMSK;
	dp->d_type = type;
	dp->d_namlen = len;
	dp->d_reclen = reclen;
	memcpy(dp->d_name, name, len);

	/*
	 * Strip off bit 63 to return a nonnegative offset to userland.
	 * The next lookup includes its starting key, so advance past
	 * the entry we just returned.
	 */
	key &= HAMMER2_DIRHASH_USERMSK;
	if (key < HAMMER2_DIRHASH_USERMSK)
		++key;
	dp->d_off = db->offset = key;
	db->used += reclen;
	return (0);
}

static int
hammer2_readdir(void *v)
{
	struct vop_readdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_xop_readdir_t *xop;
	const hammer2_inode_data_t *data;
	hammer2_blockref_t bref;
	struct hammer2_dirbuf db;
	hammer2_tid_t inum;
	const char *name;
	uint16_t len;
	int error = 0, eof = 0;

	if (vp->v_type != VDIR)
		return (ENOTDIR);
	if (uio->uio_rw != UIO_READ || uio->uio_offset < 0 ||
	    uio->uio_resid <= 0)
		return (EINVAL);

	/* A fault in the destination must not wait for a directory chain. */
	db.size = MIN(uio->uio_resid, MAXBSIZE);
	db.data = malloc(db.size, M_TEMP, M_WAITOK);
	db.used = 0;
	db.offset = uio->uio_offset;
	hammer2_inode_lock(ip, HAMMER2_RESOLVE_SHARED);
	/*
	 * Handle artificial entries. The hash code is designed so that
	 * keys 0x0000-0x7fff remain available after stripping bit 63.
	 *
	 * Entry 0 is used for '.' and entry 1 is used for '..'. Do not
	 * allow '..' to cross the mount point into the super-root.
	 */
	if (db.offset == 0) {
		error = hammer2_write_dirent(&db, 0, ip->meta.inum, DT_DIR,
		    1, ".");
		if (error)
			goto done;
	}
	if (db.offset == 1) {
		inum = ip == ip->pmp->iroot ? ip->meta.inum : ip->meta.iparent;
		error = hammer2_write_dirent(&db, 1, inum, DT_DIR, 2, "..");
		if (error)
			goto done;
	}
	if (db.offset == HAMMER2_DIRHASH_USERMSK) {
		eof = 1;
		goto done;
	}

	/* Restore the visible bit to look up the remaining entries. */
	xop = hammer2_xop_alloc(ip, 0);
	xop->lkey = db.offset | HAMMER2_DIRHASH_VISIBLE;
	/* One extra entry distinguishes a full buffer from the end. */
	xop->limit = (db.size - db.used) / DIRENT_RECSIZE(1) + 1;
	hammer2_xop_start(&xop->head, &hammer2_readdir_desc);
	for (;;) {
		error = hammer2_xop_collect(&xop->head, 0);
		error = hammer2_error_to_errno(error);
		if (error == ENOENT) {
			error = 0;
			eof = 1;
			break;
		}
		if (error)
			break;
		hammer2_cluster_bref(&xop->head.cluster, &bref);
		switch (bref.type) {
		case HAMMER2_BREF_TYPE_INODE:
			data = &hammer2_xop_gdata(&xop->head)->ipdata;
			error = hammer2_write_dirent(&db, bref.key,
			    data->meta.inum, hammer2_get_dtype(data->meta.type),
			    data->meta.name_len, data->filename);
			hammer2_xop_pdata(&xop->head);
			break;
		case HAMMER2_BREF_TYPE_DIRENT:
			len = bref.embed.dirent.namlen;
			if (len <= sizeof(bref.check.buf))
				name = bref.check.buf;
			else
				name = hammer2_xop_gdata(&xop->head)->buf;
			error = hammer2_write_dirent(&db, bref.key,
			    bref.embed.dirent.inum,
			    hammer2_get_dtype(bref.embed.dirent.type),
			    len, name);
			if (len > sizeof(bref.check.buf))
				hammer2_xop_pdata(&xop->head);
			break;
		default:
			error = EIO;
			break;
		}
		if (error)
			break;
		if (db.offset == HAMMER2_DIRHASH_USERMSK) {
			eof = 1;
			break;
		}
	}
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
done:
	hammer2_inode_unlock(ip);
	if (error == ENOBUFS)
		error = db.used == 0 ? EINVAL : 0;
	if (!error && db.used) {
		off_t start = uio->uio_offset;

		uio->uio_offset = 0;
		error = uiomove(db.data, db.used, uio);
		uio->uio_offset = error ? start : db.offset;
	}
	free(db.data, M_TEMP, db.size);
	if (ap->a_eofflag)
		*ap->a_eofflag = !error && eof;
	return (error);
}

/*
 * Compression and checksums cover a whole logical block. Reserve space
 * before mounting so that output can merge a page with its neighbours
 * without waiting for another page from the same VM object.
 */
#define HAMMER2_UPC_BLOCKS 6
struct hammer2_upc {
	struct mutex lock;
	unsigned int busy;
	struct rwlock backing_lock;
	struct uvm_pc_backing *backing[HAMMER2_UPC_BLOCKS];
	char *block[HAMMER2_UPC_BLOCKS];
};

static void
hammer2_upc_free(struct hammer2_upc *pool)
{
	int i;

	KASSERT(pool->busy == 0);
	rw_enter_write(&pool->backing_lock);
	for (i = 0; i < HAMMER2_UPC_BLOCKS; i++) {
		if (pool->backing[i] == NULL)
			break;
		if (pool->block[i] != NULL)
			uvm_pc_backing_drop(pool->backing[i], 0);
		uvm_pc_backing_free(pool->backing[i], 0);
	}
	rw_exit_write(&pool->backing_lock);
	free(pool, M_HAMMER2, sizeof(*pool));
}

int
hammer2_upc_init(hammer2_pfs_t *pmp)
{
	struct hammer2_upc *pool;
	int i;

	pool = malloc(sizeof(*pool), M_HAMMER2, M_WAITOK | M_ZERO);
	mtx_init(&pool->lock, IPL_VM);
	rw_init(&pool->backing_lock, "h2stage");
	rw_enter_write(&pool->backing_lock);
	for (i = 0; i < HAMMER2_UPC_BLOCKS; i++) {
		pool->backing[i] = uvm_pc_backing_alloc_wait(HAMMER2_PBUFSIZE,
		    &pool->backing_lock);
		if (pool->backing[i] == NULL)
			break;
		pool->block[i] = uvm_pc_backing_hold(pool->backing[i]);
		if (pool->block[i] == NULL)
			break;
	}
	rw_exit_write(&pool->backing_lock);
	if (i != HAMMER2_UPC_BLOCKS) {
		hammer2_upc_free(pool);
		return (ENOMEM);
	}
	pmp->upc = pool;
	return (0);
}

void
hammer2_upc_fini(hammer2_pfs_t *pmp)
{
	struct hammer2_upc *pool = pmp->upc;

	pmp->upc = NULL;
	if (pool != NULL)
		hammer2_upc_free(pool);
}

/* Keep the first block available to reclaim even under sustained writes. */
static char *
hammer2_upc_get(struct hammer2_upc *pool)
{
	int first = uvm_pc_reclaim_worker_p(curproc) ? 0 : 1;
	int i;

	mtx_enter(&pool->lock);
	for (;;) {
		for (i = first; i < HAMMER2_UPC_BLOCKS; i++) {
			if (pool->busy & (1U << i))
				continue;
			pool->busy |= 1U << i;
			mtx_leave(&pool->lock);
			return (pool->block[i]);
		}
		msleep_nsec(pool, &pool->lock, PRIBIO, "h2block", INFSLP);
	}
}

static void
hammer2_upc_put(struct hammer2_upc *pool, char *block)
{
	int i;

	for (i = 0; i < HAMMER2_UPC_BLOCKS; i++)
		if (pool->block[i] == block)
			break;
	KASSERT(i < HAMMER2_UPC_BLOCKS);
	mtx_enter(&pool->lock);
	KASSERT(pool->busy & (1U << i));
	pool->busy &= ~(1U << i);
	wakeup(pool);
	mtx_leave(&pool->lock);
}

/*
 * Only the backing block is read here. Other dirty pages of this block
 * remain in UVM. Their output takes the same lock and reads the result
 * of this transfer before replacing its own bytes.
 */
static int
hammer2_upc_io(struct vnode *vp, off_t off, char *dst, const char *src,
    size_t len)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_pfs_t *pmp = ip->pmp;
	off_t base;
	size_t pos, n, valid;
	char *block;
	int error = 0;

	if (off < 0 || len == 0 || len > MAXBSIZE || off > LLONG_MAX - len)
		return (EINVAL);
	block = hammer2_upc_get(pmp->upc);
	if (src != NULL)
		rw_enter_write(&ip->upc_lock);
	else
		rw_enter_read(&ip->upc_lock);
	if (off + len > ip->meta.size) {
		error = EIO;
		goto out;
	}
	while (len != 0) {
		pos = off & HAMMER2_PBUFMASK;
		base = off - pos;
		n = MIN(len, HAMMER2_PBUFSIZE - pos);
		valid = MIN(ip->meta.size - base, HAMMER2_PBUFSIZE);
		/*
		 * For a partial overwrite, read in the missing bytes
		 * before replacing the portion being written. The
		 * strategy code supplies zeros for holes.
		 */
		if (src == NULL || pos != 0 || n < valid) {
			error = hammer2_block_io(vp, base, block, 0);
			if (error)
				break;
		}
		if (src != NULL) {
			memcpy(block + pos, src, n);
			memset(block + valid, 0, HAMMER2_PBUFSIZE - valid);
			error = hammer2_block_io(vp, base, block, 1);
			if (error)
				break;
			src += n;
		} else {
			memcpy(dst, block + pos, n);
			dst += n;
		}
		off += n;
		len -= n;
	}
out:
	rw_exit(&ip->upc_lock);
	hammer2_upc_put(pmp->upc, block);
	return (error == EAGAIN ? EIO : error);
}

static int
hammer2_pageio(void *v)
{
	struct vop_pageio_args *ap = v;

	if (ap->a_rw != UIO_READ || ap->a_data == NULL)
		return (EOPNOTSUPP);
	return (hammer2_upc_io(ap->a_vp, ap->a_offset, ap->a_data, NULL,
	    ap->a_len));
}

static int
hammer2_pageprepare(void *v)
{
	struct vop_pageprepare_args *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);
	int error;

	if (READ_ONCE(ip->pmp->rdonly) ||
	    (READ_ONCE(ip->pmp->flags) & HAMMER2_PMPF_EMERG))
		return (EROFS);
	if (READ_ONCE(ip->meta.uflags) & IMMUTABLE)
		return (EPERM);
	/* Pageout may have failed while the writer waited for dirty pages. */
	error = READ_ONCE(ip->pmp->write_error);
	if (error)
		return (error);
	if (hammer2_vfs_enospace(ip, ap->a_len, ap->a_cred) == 2)
		return (ENOSPC);
	/*
	 * We cannot preallocate disk blocks at the logical level. We
	 * will not know the compressed size until pageout. The VM
	 * retains the vnode, file offset and credential until release.
	 */
	*ap->a_cookie = vp;
	return (0);
}

static void
hammer2_page_release(void *cookie)
{
}

/*
 * EAGAIN asks UPC to keep the pages dirty and retry later. Use it for a
 * memory shortage, which is not a writeback error.
 */
static int
hammer2_pageout_error(int error)
{
	return (error == ENOMEM ? EAGAIN : error);
}

static int
hammer2_page_write(void *cookie, const void *data, off_t off, size_t len)
{
	return (hammer2_pageout_error(hammer2_upc_io(cookie, off, NULL, data,
	    len)));
}

static int
hammer2_page_writev(void *const *cookies, const void *data, off_t off,
    size_t len, int npages)
{
	int i;

	for (i = 1; i < npages; i++)
		KASSERT(cookies[i] == cookies[0]);
	return (hammer2_pageout_error(hammer2_upc_io(cookies[0], off, NULL,
	    data, len)));
}

static const struct vnode_pageout_ops hammer2_pageops = {
	.vu_version = VNODE_PAGEOUT_OPS_VERSION,
	.vu_write = hammer2_page_write,
	.vu_writev = hammer2_page_writev,
	.vu_release = hammer2_page_release
};

/*
 * The caller excludes pageout of the affected regular file blocks.
 * Preserve embedded bytes before switching to a block table. On shrink
 * erase the backing tail so an extension cannot expose old data.
 */
static int
hammer2_upc_size(struct vnode *vp, off_t size, enum hammer2_resize how)
{
	hammer2_inode_t *ip = VTOI(vp);
	hammer2_pfs_t *pmp = ip->pmp;
	off_t old = ip->meta.size, base;
	char *block = NULL;
	size_t pos;
	int convert, trim, error = 0, finish;

	convert = (ip->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA) &&
	    size > HAMMER2_EMBEDDED_BYTES;
	trim = size < old && (size & HAMMER2_PBUFMASK) &&
	    !(ip->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA);
	base = MIN(old, size) & ~HAMMER2_PBUFMASK64;
	pos = MIN(old, size) - base;
	if ((convert && old != 0) || trim)
		block = hammer2_upc_get(pmp->upc);

	hammer2_trans_init(pmp, 0);
	rw_enter_write(&ip->upc_lock);
	if (convert) {
		/*
		 * Crossing HAMMER2_EMBEDDED_BYTES changes DIRECTDATA.
		 * Prepare the inode's indirect block table now so that
		 * pageout cannot mistake embedded data for blockrefs.
		 * The inode and its chain must agree on the new layout
		 * even if we have yet to extend the file.
		 */
		hammer2_inode_lock(ip, 0);
		error = hammer2_block_promote(ip,
		    how == HAMMER2_PREPARE ? old : size, block);
		hammer2_inode_unlock(ip);
		goto out;
	}
	if (trim) {
		/*
		 * If EOF lands in the middle of a logical block, preserve
		 * the bytes before EOF and zero the tail so a subsequent
		 * extension cannot expose stale data.
		 */
		error = hammer2_block_io(vp, base, block, 0);
		/*
		 * A failed write must still lose its extension if the
		 * tail cannot be read. Record the error before allowing
		 * another extension or a volume header write.
		 */
		if (error && how != HAMMER2_ROLLBACK)
			goto out;
		if (error == 0)
			memset(block + pos, 0, HAMMER2_PBUFSIZE - pos);
	}
	hammer2_inode_lock(ip, 0);
	ip->osize = old;
	ip->meta.size = size;
	hammer2_inode_modify(ip);
	if (size < old) {
		/*
		 * Always set HAMMER2_INODE_RESIZED on truncation so that
		 * chain sync removes whole blocks beyond EOF and clears
		 * the unused tail of any embedded data.
		 */
		atomic_set_int(&ip->flags, HAMMER2_INODE_RESIZED);
		finish = hammer2_error_to_errno(hammer2_inode_chain_sync(ip));
		if (error == 0)
			error = finish;
	}
	hammer2_inode_unlock(ip);
	if (error == 0 && block != NULL)
		error = hammer2_block_io(vp, base, block, 1);
	if (error)
		hammer2_pfs_record_error(pmp, error);
out:
	rw_exit_write(&ip->upc_lock);
	hammer2_trans_done(pmp, 0);
	if (block != NULL)
		hammer2_upc_put(pmp->upc, block);
	return (error);
}

static int
hammer2_upc_truncate(struct vnode *vp, off_t size, enum hammer2_resize how)
{
	hammer2_inode_t *ip = VTOI(vp);
	off_t old = ip->meta.size;
	int error;

	if (size < 0 || size > LLONG_MAX - HAMMER2_PBUFMASK)
		return (EFBIG);
	if (size == old)
		return (0);
	/* Symbolic links have no file pages to drain. */
	if (vp->v_type == VLNK) {
		error = hammer2_upc_size(vp, size, how);
		if (ip->meta.size != old)
			uvm_vnp_setsize(vp, ip->meta.size);
		return (error);
	}
	error = uvm_pc_resize_begin(vp, size,
	    MIN(size, old) & ~HAMMER2_PBUFMASK64);
	if (error)
		return (error);
	error = hammer2_upc_size(vp, size, how);
	if (ip->meta.size == old)
		uvm_pc_resize_abort(vp);
	else
		uvm_pc_resize_commit(vp, ip->meta.size);
	return (error);
}

static int
hammer2_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	struct uvm_pc_window win;
	off_t size;
	size_t n;
	int error, finish;

	if (vp->v_type == VDIR)
		return (EISDIR);
	if (vp->v_type != VREG || uio->uio_offset < 0 ||
	    uio->uio_rw != UIO_READ)
		return (EINVAL);
	/*
	 * VFS interlocks size changes for the duration of the read.
	 * A read with an I/O context can fault with the vnode unlocked.
	 * As in the cached read path, we do not update atime here.
	 */
	size = VTOI(vp)->meta.size;
	while (uio->uio_resid != 0 && uio->uio_offset < size) {
		n = MIN(uio->uio_resid, MAXBSIZE - (uio->uio_offset & PAGE_MASK));
		n = MIN(n, size - uio->uio_offset);
		if (ap->a_ioflag & IO_READ_CONTEXT)
			error = uvm_pc_read_move(vp, uio, n, ap->a_cred);
		else {
			error = uvm_pc_getrange_cred(vp, uio->uio_offset, n,
			    UVM_PC_READONLY | UVM_PC_DIRECT, ap->a_cred, &win);
			if (error == 0) {
				error = uvm_pc_window_move(&win, uio, n);
				finish = uvm_pc_putrange(&win, 0);
				if (!error)
					error = finish;
			}
		}
		if (error)
			return (error);
	}
	return (0);
}

static int
hammer2_write_begin(void *v)
{
	struct vop_write_begin_args *ap = v;
	struct vn_write_state *state = ap->a_state;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);
	struct uio check = *ap->a_uio;
	off_t end;
	int error;

	if (READ_ONCE(ip->pmp->rdonly) ||
	    (READ_ONCE(ip->pmp->flags) & HAMMER2_PMPF_EMERG))
		return (EROFS);
	/* Set up the append before checking the file size limit. */
	if (ap->a_ioflag & IO_APPEND)
		check.uio_offset = ip->meta.size;
	if ((ip->meta.uflags & IMMUTABLE) || ((ip->meta.uflags & APPEND) &&
	    check.uio_offset != ip->meta.size))
		return (EPERM);
	if (check.uio_offset < 0 ||
	    check.uio_offset > LLONG_MAX - HAMMER2_PBUFMASK ||
	    check.uio_resid > LLONG_MAX - HAMMER2_PBUFMASK - check.uio_offset)
		return (EFBIG);
	error = hammer2_pfs_memory_check(ip->pmp,
	    check.uio_segflg == UIO_SYSSPACE);
	if (error)
		return (error);
	error = vn_fsizechk(vp, &check, ap->a_ioflag, &state->uw_overrun);
	if (error)
		return (error);
	state->uw_size = ip->meta.size;
	state->uw_start = check.uio_offset;
	state->uw_resid = check.uio_resid;
	state->uw_flags = ap->a_ioflag;
	state->uw_blocksize = HAMMER2_PBUFSIZE;
	end = check.uio_offset + check.uio_resid;
	if (end > state->uw_size) {
		/* Rollback must be able to drain the entire old EOF block. */
		error = uvm_pc_write_begin(vp,
		    state->uw_size & ~HAMMER2_PBUFMASK64, end,
		    &state->uw_object);
		if (error)
			return (error);
	}
	ap->a_uio->uio_offset = check.uio_offset;
	ap->a_uio->uio_resid = check.uio_resid;
	return (0);
}

static int
hammer2_write(void *v)
{
	struct vop_write_args *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);
	struct uio *uio = ap->a_uio;
	struct uvm_pc_window win;
	off_t end, old;
	size_t n, before;
	int error = 0, finish, growing;

	if (vp->v_type != VREG)
		return (EINVAL);
	if (!(ap->a_ioflag & IO_WRITE_CHUNK))
		return (EOPNOTSUPP);
	while (uio->uio_resid != 0) {
		n = MIN(uio->uio_resid, MAXBSIZE - (uio->uio_offset & PAGE_MASK));
retry:
		old = ip->meta.size;
		end = uio->uio_offset + n;
		growing = end > old;
		if (growing) {
			error = uvm_pc_resize_begin(vp, end,
			    old & ~HAMMER2_PBUFMASK64);
			if (error)
				break;
			/* Allocate the first block before consuming input. */
			if (end > HAMMER2_EMBEDDED_BYTES &&
			    (ip->meta.op_flags & HAMMER2_OPFLAG_DIRECTDATA)) {
				error = hammer2_upc_size(vp, end,
				    HAMMER2_PREPARE);
				if (error) {
					uvm_pc_resize_abort(vp);
					break;
				}
			}
		}
		error = uvm_pc_getrange_cred(vp, uio->uio_offset, n,
		    UVM_PC_WRITE | UVM_PC_NEEDMAP, ap->a_cred, &win);
		if (error) {
			if (growing)
				uvm_pc_resize_abort(vp);
			if (error == UVM_PC_RETRYDIRTY &&
			    n > PAGE_SIZE - (uio->uio_offset & PAGE_MASK)) {
				n = PAGE_SIZE - (uio->uio_offset & PAGE_MASK);
				goto retry;
			}
			break;
		}
		before = uio->uio_resid;
		error = uvm_pc_window_move(&win, uio, n);
		/* Extend the file only as far as we were able to write. */
		if (before != uio->uio_resid && uio->uio_offset > old) {
			finish = hammer2_upc_size(vp, uio->uio_offset,
			    HAMMER2_RESIZE);
			if (finish)
				error = finish;
		}
		finish = uvm_pc_putrange(&win, 0);
		if (growing)
			uvm_pc_resize_commit(vp, ip->meta.size);
		if (!error)
			error = finish;
		if (error)
			break;
	}
	return (error);
}

static int
hammer2_write_end(void *v)
{
	struct vop_write_end_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vn_write_state *state = ap->a_state;
	hammer2_inode_t *ip = VTOI(vp);
	struct uio *uio = ap->a_uio;
	int error = ap->a_error, finish, changed;

	changed = uio->uio_resid < state->uw_resid;
	if (changed) {
		hammer2_trans_init(ip->pmp, 0);
		hammer2_inode_lock(ip, 0);
		/*
		 * If we successfully wrote any data and we are not the
		 * superuser, clear the setuid and setgid bits as a
		 * precaution against tampering.
		 */
		if (ap->a_cred != NULL && ap->a_cred->cr_uid != 0)
			ip->meta.mode &= ~(S_ISUID | S_ISGID);
		hammer2_update_time(&ip->meta.mtime);
		ip->meta.ctime = ip->meta.mtime;
		hammer2_inode_modify(ip);
		hammer2_inode_unlock(ip);
		hammer2_trans_done(ip->pmp, 0);
		/* IO_SYNC must not be downgraded by MNT_ASYNC. */
		if ((state->uw_flags & IO_SYNC) &&
		    !(error && (state->uw_flags & IO_UNIT))) {
			finish = hammer2_fsync(&(struct vop_fsync_args){
			    .a_vp = vp, .a_cred = ap->a_cred,
			    .a_waitfor = MNT_WAIT, .a_p = curproc });
			if (finish == 0)
				state->uw_synced = 1;
			else
				error = finish;
		}
	}
	if (error && (state->uw_flags & IO_UNIT)) {
		/*
		 * Back out any extension and restore the original uio
		 * position. Truncation cannot undo overwrites below the
		 * old EOF.
		 */
		if (ip->meta.size > state->uw_size) {
			finish = hammer2_upc_truncate(vp, state->uw_size,
			    HAMMER2_ROLLBACK);
			if (finish) {
				vbioerror_set(vp, finish);
				if (error == EINTR || error == ERESTART ||
				    error == EAGAIN)
					error = EIO;
			}
		}
		uio->uio_offset = state->uw_start;
		uio->uio_resid = state->uw_resid;
	} else if (changed && !(state->uw_flags & IO_SYNC))
		uvm_pc_writebehind(vp);
	if (changed)
		hammer2_notify(vp, NOTE_WRITE |
		    (ip->meta.size > state->uw_size ? NOTE_EXTEND : 0));
	/* Correct the result for writes clamped by vn_fsizechk(). */
	uio->uio_resid += state->uw_overrun;
	return (error);
}

static int
hammer2_readlink(void *v)
{
	struct vop_readlink_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct uio *uio = ap->a_uio;
	char target[MAXPATHLEN];
	uint64_t size;
	size_t n;
	int error;

	if (vp->v_type != VLNK || uio->uio_offset < 0)
		return (EINVAL);
	size = VTOI(vp)->meta.size;
	while (uio->uio_resid > 0 && uio->uio_offset < size) {
		n = MIN(sizeof(target), uio->uio_resid);
		n = MIN(n, size - uio->uio_offset);
		/* Return the block before a fault on the user's address. */
		error = hammer2_upc_io(vp, uio->uio_offset, target, NULL, n);
		if (error)
			return (error);
		error = uiomove(target, n, uio);
		if (error)
			return (error);
	}
	return (0);
}

/* Write the target before installing the directory entry. */
static int
hammer2_write_target(hammer2_inode_t *ip, const char *target)
{
	struct vnode *vp = ip->vp;
	size_t len = strlen(target);
	uint64_t mtime;
	int error;

	KASSERT(vp->v_type == VLNK && ip->meta.size == 0);
	if (len == 0)
		return (0);
	if (len > HAMMER2_PBUFSIZE)
		return (ENAMETOOLONG);
	error = hammer2_upc_truncate(vp, len, HAMMER2_RESIZE);
	if (error)
		return (error);
	error = hammer2_upc_io(vp, 0, NULL, target, len);
	if (error)
		return (error);
	hammer2_inode_lock(ip, 0);
	hammer2_inode_modify(ip);
	hammer2_update_time(&mtime);
	ip->meta.ctime = mtime;
	ip->meta.mtime = mtime;
	hammer2_inode_unlock(ip);
	return (0);
}

/*
 * A compressed block has no linear mapping. A vnd only needs to know
 * which device requires the deepest nesting of its workers.
 */
static int
hammer2_bmap(void *v)
{
	struct vop_bmap_args *ap = v;
	hammer2_dev_t *hmp = VTOI(ap->a_vp)->pmp->pfs_hmps[0];
	hammer2_devvp_t *e;
	struct vnode *devvp;
	unsigned int rank, best;
	int held;

	if (ap->a_bnp != NULL)
		return (EOPNOTSUPP);
	if (ap->a_vpp == NULL)
		return (0);
	devvp = hmp->devvp;
	if (hmp->nvolumes > 1) {
		held = vfs_kernel_enter();
		best = uvm_pc_provider_class(devvp);
		TAILQ_FOREACH(e, &hmp->devvp_list, entry) {
			rank = uvm_pc_provider_class(e->devvp);
			if (rank > best) {
				devvp = e->devvp;
				best = rank;
			}
		}
		if (held)
			KERNEL_UNLOCK();
	}
	*ap->a_vpp = devvp;
	return (0);
}

/* Resolve the spelling while the caller holds the parent vnode lock. */
static int
hammer2_resolve(hammer2_inode_t *dip, struct componentname *cnp,
    hammer2_inode_t **ipp)
{
	hammer2_xop_nresolve_t *xop;
	int error;

	*ipp = NULL;
	hammer2_inode_lock(dip, HAMMER2_RESOLVE_SHARED);
	xop = hammer2_xop_alloc(dip, 0);
	hammer2_xop_setname(&xop->head, cnp->cn_nameptr, cnp->cn_namelen);
	hammer2_xop_start(&xop->head, &hammer2_nresolve_desc);
	error = hammer2_error_to_errno(hammer2_xop_collect(&xop->head, 0));
	if (error == 0)
		*ipp = hammer2_inode_get(dip->pmp, &xop->head, -1, -1);
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	hammer2_inode_unlock(dip);
	return (error);
}

/* Check the parent again after dropping the child lock for VFS_VGET. */
static int
hammer2_dotdot(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp)
{
	hammer2_inode_t *dip = VTOI(dvp);
	struct mount *mp = dvp->v_mount;
	hammer2_tid_t parent = dip->meta.iparent;
	struct vnode *vp;
	int entered, error, lockerror;

	if (dip == dip->pmp->iroot || dip->meta.inum == parent) {
		vref(dvp);
		*vpp = dvp;
		return (0);
	}
	entered = curproc->p_vfs_admitted != mp &&
	    !rw_write_held(&mp->mnt_updtlock) && !rw_write_held(&mp->mnt_lock);
	if (entered && !vfs_mount_read_enter(mp, NULL))
		return (EBUSY);
	VOP_UNLOCK(dvp);
	cnp->cn_flags |= PDIRUNLOCK;
	error = VFS_VGET(mp, parent, &vp);
	if (entered)
		vfs_mount_read_leave(mp);
	if (error == 0) {
		if (vp == dvp) {
			vrele(vp);
			cnp->cn_flags &= ~PDIRUNLOCK;
			return (ENOENT);
		}
		if (vn_lock(dvp, LK_EXCLUSIVE | LK_NOWAIT) == 0) {
			cnp->cn_flags &= ~PDIRUNLOCK;
			if (dvp->v_mount != mp || dvp->v_type != VDIR ||
			    VTOI(dvp) == NULL || vp->v_type != VDIR)
				error = ENOENT;
			else if (VTOI(dvp)->meta.iparent != parent)
				error = CACHE_LOOKUP_RETRY;
			else
				error = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred,
				    cnp->cn_proc);
			if (error)
				vput(vp);
			else
				*vpp = vp;
			return (error);
		}
		vput(vp);
		error = CACHE_LOOKUP_RETRY;
	}
	lockerror = vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
	if (lockerror)
		return (lockerror);
	cnp->cn_flags &= ~PDIRUNLOCK;
	return (error);
}

static int
hammer2_lookup(void *v)
{
	struct vop_lookup_args *ap = v;
	struct componentname *cnp = ap->a_cnp;
	struct vnode *vp, *dvp = ap->a_dvp;
	struct ucred *cred = cnp->cn_cred;
	hammer2_inode_t *ip, *dip;
	int op = cnp->cn_nameiop;
	int last = cnp->cn_flags & ISLASTCN;
	int modify = last && (op == DELETE || op == RENAME);
	int error, retry = 0;

restart:
	*ap->a_vpp = NULL;
	cnp->cn_flags &= ~PDIRUNLOCK;
	if (dvp->v_type != VDIR || dvp->v_op != &hammer2_vops ||
	    (dip = VTOI(dvp)) == NULL)
		return (ENOTDIR);
	KASSERT(VOP_ISLOCKED(dvp) == LK_EXCLUSIVE);
	cache_fpl_publish(dvp, dip->meta.mode, hammer2_inode_to_uid(dip),
	    hammer2_inode_to_gid(dip));
	/* Check access to the directory even on a name cache hit. */
	error = VOP_ACCESS(dvp, VEXEC, cred, cnp->cn_proc);
	if (error)
		return (error);
	if (modify) {
		if (READ_ONCE(dvp->v_mount->mnt_flag) & MNT_RDONLY)
			return (EROFS);
		if (cnp->cn_flags & ISDOTDOT)
			return (EINVAL);
		error = VOP_ACCESS(dvp, VWRITE, cred, cnp->cn_proc);
		if (error)
			return (error);
	} else if (!retry && !(cnp->cn_flags & ISDOTDOT)) {
		/*
		 * Check the name cache before scanning the directory.
		 * A retry must check access again and resolve the name
		 * in the directory itself.
		 */
		error = cache_lookup(dvp, ap->a_vpp, cnp);
		if (error == CACHE_LOOKUP_RETRY) {
			retry = 1;
			goto restart;
		}
		if (error >= 0)
			return (error);
	}

	if (cnp->cn_flags & ISDOTDOT) {
		error = hammer2_dotdot(dvp, &vp, cnp);
		if (error == CACHE_LOOKUP_RETRY)
			goto restart;
		if (error)
			return (error);
	} else if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		if (last && op == RENAME)
			return (EISDIR);
		if (modify)
			cnp->cn_flags |= SAVENAME;
		vref(dvp);
		*ap->a_vpp = dvp;
		return (0);
	} else {
		error = hammer2_resolve(dip, cnp, &ip);
		if (error == ENOENT && last && (op == CREATE || op == RENAME)) {
			if (dip->meta.nlinks == 0 ||
			    (READ_ONCE(dip->flags) & HAMMER2_INODE_ISUNLINKED))
				return (ENOENT);
			/*
			 * Write access allows creation of a file in the
			 * directory. Save the name for the caller.
			 */
			error = VOP_ACCESS(dvp, VWRITE, cred, cnp->cn_proc);
			if (error)
				return (error);
			cnp->cn_flags |= SAVENAME;
			if (!(cnp->cn_flags & LOCKPARENT)) {
				VOP_UNLOCK(dvp);
				cnp->cn_flags |= PDIRUNLOCK;
			}
			return (EJUSTRETURN);
		}
		if (error) {
			/* Cache a missing name unless we may create it. */
			if (error == ENOENT && (cnp->cn_flags & MAKEENTRY) &&
			    !modify && op != CREATE)
				cache_enter(dvp, NULL, cnp);
			return (error);
		}
		error = hammer2_igetv(ip, &vp);
		/*
		 * When checking permissions in a sticky directory, only
		 * root or a caller who owns the directory or the file
		 * may remove or replace the file.
		 */
		if (error == 0 && modify && (dip->meta.mode & S_ISVTX) &&
		    cred->cr_uid != 0 &&
		    cred->cr_uid != hammer2_inode_to_uid(dip) &&
		    cred->cr_uid != hammer2_inode_to_uid(ip) &&
		    !vnoperm(dvp))
			error = EPERM;
		hammer2_inode_unlock(ip);
		if (error) {
			if (vp != NULL)
				vput(vp);
			return (error);
		}
	}
	*ap->a_vpp = vp;
	if (modify)
		cnp->cn_flags |= SAVENAME;
	else if ((cnp->cn_flags & (MAKEENTRY | ISDOTDOT)) == MAKEENTRY)
		cache_enter(dvp, vp, cnp);
	if (vp != dvp && (!last || !(cnp->cn_flags & LOCKPARENT))) {
		VOP_UNLOCK(dvp);
		cnp->cn_flags |= PDIRUNLOCK;
	}
	return (0);
}

static void
hammer2_dir_update(hammer2_inode_t *dip, int links)
{
	uint64_t now;

	hammer2_mtx_assert_ex(&dip->lock);
	hammer2_update_time(&now);
	hammer2_inode_modify(dip);
	dip->meta.mtime = now;
	dip->meta.ctime = now;
	if (dip->meta.nlinks != 1)
		dip->meta.nlinks += links;
}

/*
 * Create the inode and then create the directory entry. Keep the
 * directory vnode locked until the new name is complete.
 */
static int
hammer2_makeinode(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp, struct vattr *vap, const char *target)
{
	hammer2_inode_t *dip = VTOI(dvp), *nip;
	hammer2_tid_t inum;
	int directory = vap->va_type == VDIR;
	int error;

	KASSERT(VOP_ISLOCKED(dvp) == LK_EXCLUSIVE);
	KASSERT(cnp->cn_flags & HASBUF);
	*vpp = NULL;
	if (directory && dip->meta.nlinks >= HAMMER2_LINK_MAX) {
		error = EMLINK;
		goto out;
	}
	error = hammer2_pfs_memory_check(dip->pmp, 0);
	if (error)
		goto out;
	if (READ_ONCE(dip->pmp->rdonly) ||
	    (READ_ONCE(dip->pmp->flags) & HAMMER2_PMPF_EMERG)) {
		error = EROFS;
		goto out;
	}
	if (hammer2_vfs_enospace(dip, 0, cnp->cn_cred) > 1) {
		error = ENOSPC;
		goto out;
	}

	hammer2_trans_init(dip->pmp, 0);
	inum = hammer2_trans_newinum(dip->pmp);
	hammer2_inode_lock(dip, 0);
	nip = hammer2_inode_create_normal(dip, vap, cnp->cn_cred, inum,
	    &error);
	hammer2_inode_unlock(dip);
	if (error) {
		error = hammer2_error_to_errno(error);
		goto done;
	}

	/*
	 * hammer2_igetv() can temporarily release the inode lock. Keep
	 * the new inode off the side queue while we finish the vnode
	 * and any symbolic link contents. Queue it with its directory
	 * after inserting the name.
	 */
	error = hammer2_igetv(nip, vpp);
	if (error) {
		atomic_clear_int(&nip->flags, HAMMER2_INODE_NOSIDEQ);
		hammer2_inode_unlink_finisher(nip, NULL);
		hammer2_inode_unlock(nip);
		goto done;
	}
	hammer2_inode_unlock(nip);
	if (target != NULL)
		error = hammer2_write_target(nip, target);

	/* Lock dip before nip to avoid deadlock. */
	hammer2_inode_lock(dip, 0);
	hammer2_inode_lock(nip, 0);
	atomic_clear_int(&nip->flags, HAMMER2_INODE_NOSIDEQ);
	if (error == 0) {
		cache_withdraw_name(dvp, cnp->cn_nameptr, cnp->cn_namelen);
		error = hammer2_dirent_create(dip, cnp->cn_nameptr,
		    cnp->cn_namelen, nip->meta.inum, nip->meta.type);
	}
	if (error == 0) {
		hammer2_inode_depend(dip, nip);
		hammer2_dir_update(dip, directory);
	} else
		hammer2_inode_unlink_finisher(nip, NULL);
	hammer2_inode_unlock(nip);
	hammer2_inode_unlock(dip);
	if (error) {
		vput(*vpp);
		*vpp = NULL;
	}
done:
	hammer2_trans_done(dip->pmp, HAMMER2_TRANS_SIDEQ);
	if (error == 0)
		VN_KNOTE(dvp, NOTE_WRITE | (directory ? NOTE_LINK : 0));
out:
	if (error || !(cnp->cn_flags & SAVESTART))
		pool_put(&namei_pool, cnp->cn_pnbuf);
	return (error);
}

static int
hammer2_mknod(void *v)
{
	struct vop_mknod_args *ap = v;
	int error;

	error = hammer2_makeinode(ap->a_dvp, ap->a_vpp, ap->a_cnp,
	    ap->a_vap, NULL);
	if (error == 0) {
		vput(*ap->a_vpp);
		*ap->a_vpp = NULL;
	}
	return (error);
}

static int
hammer2_mkdir(void *v)
{
	struct vop_mkdir_args *ap = v;
	int error;

	error = hammer2_makeinode(ap->a_dvp, ap->a_vpp, ap->a_cnp,
	    ap->a_vap, NULL);
	vput(ap->a_dvp);
	return (error);
}

static int
hammer2_create(void *v)
{
	struct vop_create_args *ap = v;

	return (hammer2_makeinode(ap->a_dvp, ap->a_vpp, ap->a_cnp,
	    ap->a_vap, NULL));
}

static int
hammer2_symlink(void *v)
{
	struct vop_symlink_args *ap = v;
	int error;

	ap->a_vap->va_type = VLNK;
	error = hammer2_makeinode(ap->a_dvp, ap->a_vpp, ap->a_cnp,
	    ap->a_vap, ap->a_target);
	if (error == 0) {
		vput(*ap->a_vpp);
		*ap->a_vpp = NULL;
	}
	vput(ap->a_dvp);
	return (error);
}

static int
hammer2_unlink(struct vnode *dvp, struct vnode *vp,
    struct componentname *cnp, int directory)
{
	hammer2_inode_t *dip = VTOI(dvp), *ip = VTOI(vp);
	hammer2_xop_unlink_t *xop;
	int error;

	KASSERT(VOP_ISLOCKED(dvp) == LK_EXCLUSIVE);
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	/* Do not allow rmdir(".") or unlink of a directory. */
	if (dvp == vp || (!directory && vp->v_type == VDIR)) {
		error = directory ? EINVAL : EPERM;
		goto out;
	}
	if ((dip->meta.uflags & APPEND) ||
	    (ip->meta.uflags & (IMMUTABLE | APPEND))) {
		error = EPERM;
		goto out;
	}
	error = hammer2_pfs_memory_check(dip->pmp, 1);
	if (error)
		goto out;
	if (READ_ONCE(dip->pmp->rdonly)) {
		error = EROFS;
		goto out;
	}
	if (hammer2_vfs_enospace(dip, 0, cnp->cn_cred) > 1) {
		error = ENOSPC;
		goto out;
	}

	cache_withdraw_name(dvp, cnp->cn_nameptr, cnp->cn_namelen);
	hammer2_trans_init(dip->pmp, 0);
	hammer2_inode_lock(dip, 0);
	xop = hammer2_xop_alloc(dip, HAMMER2_XOP_MODIFYING);
	hammer2_xop_setname(&xop->head, cnp->cn_nameptr, cnp->cn_namelen);
	xop->isdir = directory;
	xop->dopermanent = 0;
	hammer2_xop_start(&xop->head, &hammer2_unlink_desc);
	error = hammer2_error_to_errno(hammer2_xop_collect(&xop->head, 0));
	if (error == 0)
		ip = hammer2_inode_get(dip->pmp, &xop->head, -1, -1);
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	if (error == 0) {
		/*
		 * The caller supplies the locked vnode. Leave recycling
		 * to the last release and queue the modified inode with
		 * its directory.
		 */
		KKASSERT(ip->vp == vp);
		hammer2_inode_unlink_finisher(ip, NULL);
		hammer2_inode_depend(dip, ip);
		hammer2_inode_unlock(ip);
		hammer2_dir_update(dip, -directory);
	}
	hammer2_inode_unlock(dip);
	hammer2_trans_done(dip->pmp, HAMMER2_TRANS_SIDEQ);
	if (error == 0) {
		if (directory)
			cache_purge(vp);
		VN_KNOTE(vp, NOTE_DELETE);
		VN_KNOTE(dvp, NOTE_WRITE | (directory ? NOTE_LINK : 0));
	}
out:
	if ((cnp->cn_flags & (HASBUF | SAVESTART)) == HASBUF)
		pool_put(&namei_pool, cnp->cn_pnbuf);
	return (error);
}

static int
hammer2_rmdir(void *v)
{
	struct vop_rmdir_args *ap = v;
	int error;

	error = hammer2_unlink(ap->a_dvp, ap->a_vp, ap->a_cnp, 1);
	vput(ap->a_vp);
	vput(ap->a_dvp);
	return (error);
}

static int
hammer2_remove(void *v)
{
	struct vop_remove_args *ap = v;

	return (hammer2_unlink(ap->a_dvp, ap->a_vp, ap->a_cnp, 0));
}

/*
 * Both directories and all existing leaves are locked. Recheck the
 * source name because its original lookup released both vnode locks.
 * If another process completed the same rename while we looked up
 * the target, the source and target inodes may now be identical even
 * though the two names were never links to the same file.
 */
static int
hammer2_rename_locked(struct vnode *fdvp, struct vnode *fvp,
    struct componentname *fcnp, struct vnode *tdvp, struct vnode *tvp,
    struct componentname *tcnp)
{
	hammer2_inode_t *fdip = VTOI(fdvp), *fip = VTOI(fvp);
	hammer2_inode_t *tdip = VTOI(tdvp), *tip = tvp ? VTOI(tvp) : NULL;
	hammer2_inode_t *current;
	hammer2_xop_scanlhc_t *sxop;
	hammer2_xop_nrename_t *xop;
	hammer2_key_t tlhc, lhcbase;
	struct ucred *cred = fcnp->cn_cred;
	int error, directory = fvp->v_type == VDIR;

	if (fdip->meta.nlinks == 0 || tdip->meta.nlinks == 0)
		return (ENOENT);
	error = VOP_ACCESS(fdvp, VEXEC | VWRITE, cred, fcnp->cn_proc);
	if (error)
		return (error);
	error = hammer2_resolve(fdip, fcnp, &current);
	if (error)
		return (error);
	if (current != fip)
		error = ENOENT;
	hammer2_inode_unlock(current);
	if (error || fvp == tvp)
		return (error);

	if (tvp && directory != (tvp->v_type == VDIR))
		return (directory ? ENOTDIR : EISDIR);
	if (directory && (READ_ONCE(fvp->v_mountedhere) != NULL ||
	    (tvp && READ_ONCE(tvp->v_mountedhere) != NULL)))
		return (EBUSY);
	if ((fip->meta.uflags & (IMMUTABLE | APPEND)) ||
	    (fdip->meta.uflags & APPEND) ||
	    (tip && ((tip->meta.uflags & (IMMUTABLE | APPEND)) ||
	    (tdip->meta.uflags & APPEND))))
		return (EPERM);
	if ((fdip->meta.mode & S_ISVTX) && cred->cr_uid != 0 &&
	    cred->cr_uid != hammer2_inode_to_uid(fdip) &&
	    cred->cr_uid != hammer2_inode_to_uid(fip) && !vnoperm(fdvp))
		return (EPERM);
	/*
	 * If ".." must be changed, the source directory must not be
	 * above the target in the directory hierarchy. Moving it there
	 * would orphan everything below the source directory. The user
	 * must also have write permission in the source to change "..".
	 */
	if (directory && fdvp != tdvp) {
		rw_assert_wrlock(&tdip->pmp->rename_lock);
		error = VOP_ACCESS(fvp, VWRITE, tcnp->cn_cred, tcnp->cn_proc);
		if (error)
			return (error);
		error = hammer2_checkpath(fip, tdip);
		if (error)
			return (error);
		if (!tip && tdip->meta.nlinks >= HAMMER2_LINK_MAX)
			return (EMLINK);
	}
	error = hammer2_pfs_memory_check(fdip->pmp, 0);
	if (error)
		return (error);
	if (READ_ONCE(fdip->pmp->rdonly) ||
	    (READ_ONCE(fdip->pmp->flags) & HAMMER2_PMPF_EMERG))
		return (EROFS);
	if (hammer2_vfs_enospace(fdip, 0, cred) > 1)
		return (ENOSPC);

	hammer2_trans_init(tdip->pmp, 0);
	if (fdip == tdip)
		hammer2_inode_lock4(fdip, fip, tip, NULL);
	else
		hammer2_inode_lock4(fdip, tdip, fip, tip);

	/*
	 * Find an unused key in the destination hash range. Keep tdip
	 * locked exclusively through the rename since different names
	 * can end up in the same collision space.
	 */
	lhcbase = tlhc = hammer2_dirhash(tcnp->cn_nameptr, tcnp->cn_namelen);
	sxop = hammer2_xop_alloc(tdip, HAMMER2_XOP_MODIFYING);
	sxop->lhc = tlhc;
	hammer2_xop_start(&sxop->head, &hammer2_scanlhc_desc);
	while ((error = hammer2_xop_collect(&sxop->head, 0)) == 0) {
		if (tlhc != sxop->head.cluster.focus->bref.key)
			break;
		++tlhc;
	}
	error = hammer2_error_to_errno(error);
	hammer2_xop_retire(&sxop->head, HAMMER2_XOPMASK_VOP);
	if (error && error != ENOENT)
		goto done;
	if (error == ENOENT)
		++tlhc;
	if ((lhcbase ^ tlhc) & ~HAMMER2_DIRHASH_LOMASK) {
		error = ENOSPC;
		goto done;
	}

	/*
	 * Issue the rename to the backend. The four inode arguments are
	 * fdip, fip, tdip and tip in that order. Update the in-memory
	 * inodes separately once the backend has moved the name.
	 */
	cache_withdraw_name(fdvp, fcnp->cn_nameptr, fcnp->cn_namelen);
	cache_withdraw_name(tdvp, tcnp->cn_nameptr, tcnp->cn_namelen);
	xop = hammer2_xop_alloc(fdip, HAMMER2_XOP_MODIFYING);
	xop->lhc = tlhc;
	hammer2_xop_setip2(&xop->head, fip);
	hammer2_xop_setip3(&xop->head, tdip);
	if (tip)
		hammer2_xop_setip4(&xop->head, tip);
	hammer2_xop_setname(&xop->head, fcnp->cn_nameptr, fcnp->cn_namelen);
	hammer2_xop_setname2(&xop->head, tcnp->cn_nameptr, tcnp->cn_namelen);
	hammer2_xop_start(&xop->head, &hammer2_nrename_desc);
	error = hammer2_error_to_errno(hammer2_xop_collect(&xop->head, 0));
	hammer2_xop_retire(&xop->head, HAMMER2_XOPMASK_VOP);
	if (error)
		goto done;

	/*
	 * The in-memory inode does not maintain a copy of the filename.
	 * For an inode stored under a visible key, the backend has
	 * already changed the name on the chain. Keep the length and
	 * key in step with it.
	 */
	hammer2_inode_modify(fip);
	if (fip->meta.name_key & HAMMER2_DIRHASH_VISIBLE) {
		fip->meta.name_len = tcnp->cn_namelen;
		fip->meta.name_key = tlhc;
	}
	fip->meta.iparent = tdip->meta.inum;
	hammer2_update_time(&fip->meta.ctime);
	/* Adjust the link count of the target if it was replaced. */
	if (tip)
		hammer2_inode_unlink_finisher(tip, NULL);
	if (fdip == tdip)
		hammer2_dir_update(fdip, directory && tip ? -1 : 0);
	else {
		hammer2_dir_update(fdip, -directory);
		hammer2_dir_update(tdip, directory && !tip);
	}
done:
	if (tip)
		hammer2_inode_unlock(tip);
	hammer2_inode_unlock(fip);
	if (tdip != fdip)
		hammer2_inode_unlock(tdip);
	hammer2_inode_unlock(fdip);
	hammer2_trans_done(tdip->pmp, HAMMER2_TRANS_SIDEQ);
	if (error == 0) {
		if (directory && tvp != NULL)
			cache_purge(tvp);
		VN_KNOTE(fdvp, NOTE_WRITE);
		if (tdvp != fdvp)
			VN_KNOTE(tdvp, NOTE_WRITE);
		VN_KNOTE(fvp, NOTE_RENAME);
		if (tvp != NULL)
			VN_KNOTE(tvp, NOTE_DELETE);
	}
	return (error);
}

/*
 * On entry the destination directory and its leaf, if any, are
 * locked. The source directory and leaf are unlocked unless they
 * are also destination vnodes. Release all vnode references on exit.
 *
 * Serialize the ancestry walk and retries after a lock collision.
 * Never wait for a source lock while holding either destination lock.
 * A conflicting source lock requires a fresh destination lookup.
 */
static int
hammer2_rename(void *v)
{
	struct vop_rename_args *ap = v;
	struct componentname *fcnp = ap->a_fcnp, *tcnp = ap->a_tcnp;
	struct vnode *fdvp = ap->a_fdvp, *fvp = ap->a_fvp;
	struct vnode *tdvp = ap->a_tdvp, *tvp = ap->a_tvp, *waitvp = NULL;
	struct mount *mp = tdvp->v_mount;
	hammer2_pfs_t *pmp = VTOI(tdvp)->pmp;
	int error, serialized = 0, entered = 0;

	/* Avoid ".", ".." and aliases of ".". */
	if ((fcnp->cn_flags | tcnp->cn_flags) & ISDOTDOT ||
	    (fcnp->cn_namelen == 1 && fcnp->cn_nameptr[0] == '.') ||
	    (tcnp->cn_namelen == 1 && tcnp->cn_nameptr[0] == '.') ||
	    fvp == tdvp || fvp == fdvp || tdvp == tvp) {
		error = EINVAL;
		goto out;
	}
	if (ap->a_ns_mount == NULL) {
		if (!vfs_mount_read_enter(mp, NULL)) {
			error = EBUSY;
			goto out;
		}
		entered = 1;
	}
	if (fdvp != tdvp && READ_ONCE(fvp->v_type) == VDIR)
		goto relock;
retry:
	if (tvp == fdvp || tvp == tdvp) {
		error = EINVAL;
		goto out;
	}
	if (fdvp != tdvp) {
		waitvp = fdvp;
		error = vn_lock(fdvp, LK_EXCLUSIVE | LK_NOWAIT);
		if (error) {
			if (error == EBUSY)
				goto relock;
			goto out;
		}
	}
	if (tvp != fvp) {
		waitvp = fvp;
		error = vn_lock(fvp, LK_EXCLUSIVE | LK_NOWAIT);
		if (error) {
			if (fdvp != tdvp)
				VOP_UNLOCK(fdvp);
			if (error == EBUSY)
				goto relock;
			goto out;
		}
	}
	/* Check for a cross-device rename after locking the source. */
	if (fdvp->v_mount != mp || fvp->v_mount != mp ||
	    tdvp->v_mount != mp || (tvp && tvp->v_mount != mp))
		error = EXDEV;
	else if (fdvp->v_op != &hammer2_vops || VTOI(fdvp) == NULL ||
	    VTOI(fvp) == NULL || (tvp && VTOI(tvp) == NULL))
		error = ENOENT;
	else
		error = hammer2_rename_locked(fdvp, fvp, fcnp, tdvp, tvp, tcnp);
	if (fvp != tvp)
		VOP_UNLOCK(fvp);
	if (fdvp != tdvp)
		VOP_UNLOCK(fdvp);
out:
	if (tvp == tdvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if (tvp)
		vput(tvp);
done:
	if (serialized)
		rw_exit_write(&pmp->rename_lock);
	if (entered)
		vfs_mount_read_leave(mp);
	vrele(fdvp);
	vrele(fvp);
	return (error);

relock:
	if (tvp != NULL)
		vput(tvp);
	VOP_UNLOCK(tdvp);
	if (!serialized) {
		rw_enter_write(&pmp->rename_lock);
		serialized = 1;
	}
	if (waitvp != NULL) {
		error = vn_lock(waitvp, LK_EXCLUSIVE);
		if (error) {
			vrele(tdvp);
			goto done;
		}
		VOP_UNLOCK(waitvp);
	}
	KASSERT(tcnp->cn_flags & SAVESTART);
	error = vfs_relookup(tdvp, &tvp, tcnp);
	if (error)
		goto done;
	vrele(tdvp);
	if (tvp && tvp != ap->a_tvp)
		(void)uvm_vnp_uncache(tvp);
	goto retry;
}

static int
hammer2_link(void *v)
{
	struct vop_link_args *ap = v;
	struct componentname *cnp = ap->a_cnp;
	struct vnode *dvp = ap->a_dvp, *vp = ap->a_vp;
	hammer2_inode_t *dip = VTOI(dvp), *ip;
	int error;

	KASSERT(VOP_ISLOCKED(dvp) == LK_EXCLUSIVE);
	if (dvp == vp) {
		error = EPERM;
		goto out;
	}
	error = vn_lock(vp, LK_EXCLUSIVE);
	if (error)
		goto out;
	if (vp->v_mount != dvp->v_mount) {
		error = EXDEV;
		goto unlock;
	}
	if (vp->v_type == VDIR || (ip = VTOI(vp)) == NULL ||
	    ip->meta.nlinks == 0) {
		error = ENOENT;
		goto unlock;
	}
	if (ip->meta.nlinks >= HAMMER2_LINK_MAX) {
		error = EMLINK;
		goto unlock;
	}
	if (ip->meta.uflags & (IMMUTABLE | APPEND)) {
		error = EPERM;
		goto unlock;
	}
	error = hammer2_pfs_memory_check(dip->pmp, 0);
	if (error)
		goto unlock;
	if (READ_ONCE(dip->pmp->rdonly) ||
	    (READ_ONCE(dip->pmp->flags) & HAMMER2_PMPF_EMERG)) {
		error = EROFS;
		goto unlock;
	}
	if (hammer2_vfs_enospace(dip, 0, cnp->cn_cred) > 1) {
		error = ENOSPC;
		goto unlock;
	}

	cache_withdraw_name(dvp, cnp->cn_nameptr, cnp->cn_namelen);
	hammer2_trans_init(ip->pmp, 0);
	hammer2_inode_lock4(dip, ip, NULL, NULL);
	/*
	 * A hard link names its target by inode number. Create the
	 * directory entry before bumping nlinks and updating ip's ctime.
	 */
	error = hammer2_dirent_create(dip, cnp->cn_nameptr, cnp->cn_namelen,
	    ip->meta.inum, ip->meta.type);
	if (error == 0) {
		hammer2_inode_modify(ip);
		++ip->meta.nlinks;
		hammer2_update_time(&ip->meta.ctime);
		hammer2_dir_update(dip, 0);
	}
	hammer2_inode_unlock(ip);
	hammer2_inode_unlock(dip);
	hammer2_trans_done(ip->pmp, HAMMER2_TRANS_SIDEQ);
	if (error == 0) {
		VN_KNOTE(vp, NOTE_LINK);
		VN_KNOTE(dvp, NOTE_WRITE);
	}
unlock:
	VOP_UNLOCK(vp);
out:
	pool_put(&namei_pool, cnp->cn_pnbuf);
	vput(dvp);
	return (error);
}

static int
hammer2_open(void *v)
{
	struct vop_open_args /* {
		struct vnode *a_vp;
		int a_mode;
		struct ucred *a_cred;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip = VTOI(vp);

	/* Files marked append-only must be opened for appending. */
	if ((ip->meta.uflags & APPEND) &&
	    (ap->a_mode & (FWRITE | O_APPEND)) == FWRITE)
		return (EPERM);

	return (0);
}

static int
hammer2_close(void *v)
{
	return (0);
}

static int
hammer2_ioctl(void *v)
{
	struct vop_ioctl_args /* {
		struct vnode *a_vp;
		u_long a_command;
		void *a_data;
		int  a_fflag;
		struct ucred *a_cred;
		struct proc *a_p;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct mount *mp;
	int error;

	/*
	 * An ioctl can sync the file system. Locking the vnode here
	 * would deadlock if the sync tried to lock it again.
	 */
	if (vn_lock_pin(vp) != 0)
		return (EBADF);
	mp = vp->v_mount;
	if (vp->v_op != &hammer2_vops || VTOI(vp) == NULL || mp == NULL)
		error = EBADF;
	else if (!vfs_mount_read_enter(mp, NULL))
		error = EBUSY;
	else {
		error = hammer2_ioctl_impl(vp, ap->a_command, ap->a_data,
		    ap->a_fflag, ap->a_cred);
		vfs_mount_read_leave(mp);
	}
	vn_lock_unpin(vp);
	return (error);
}

static int
hammer2_print(void *v)
{
	struct vop_print_args /* {
		struct vnode *a_vp;
	} */ *ap = v;
	hammer2_inode_t *ip = VTOI(ap->a_vp);

	printf("tag VT_HAMMER2, ino %016llx", (long long)ip->meta.inum);
	printf("\n");

	return (0);
}

static int
hammer2_pathconf(void *v)
{
	struct vop_pathconf_args /* {
		struct vnode *a_vp;
		int a_name;
		register_t *a_retval;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	int error = 0;

	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = HAMMER2_LINK_MAX;
		break;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX; /* < HAMMER2_INODE_MAXNAME */
		break;
	case _PC_PATH_MAX:
		*ap->a_retval = PATH_MAX;
		break;
	case _PC_PIPE_BUF:
		if (vp->v_type == VDIR || vp->v_type == VFIFO)
			*ap->a_retval = PIPE_BUF;
		else
			error = EINVAL;
		break;
	case _PC_CHOWN_RESTRICTED:
		*ap->a_retval = 1;
		break;
	case _PC_NO_TRUNC:
		*ap->a_retval = 1;
		break;
	case _PC_SYNC_IO:
		*ap->a_retval = 0;
		break;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		break;
	case _PC_SYMLINK_MAX:
		*ap->a_retval = MAXPATHLEN;
		break;
	default:
		error = EINVAL;
		break;
	}

	return (error);
}

static int
hammer2_lock(void *v)
{
	struct vop_lock_args /* {
		struct vnode *a_vp;
		int a_flags;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;

	return (rrw_enter(&VTOI(vp)->vnlock, ap->a_flags & LK_RWFLAGS));
}

static int
hammer2_unlock(void *v)
{
	struct vop_unlock_args /* {
		struct vnode *a_vp;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;

	rrw_exit(&VTOI(vp)->vnlock);

	return (0);
}

static int
hammer2_islocked(void *v)
{
	struct vop_islocked_args *ap = v;
	struct vnode *vp = ap->a_vp;
	hammer2_inode_t *ip;
	int status, held = mtx_owned(&vp->v_interlock);

	/* Reclaim disconnects the inode under the vnode interlock. */
	if (!held)
		vnode_interlock_enter(vp);
	ip = VTOI(vp);
	status = ip == NULL || READ_ONCE(vp->v_op)->vop_lock != hammer2_lock ?
	    0 : rrw_status(&ip->vnlock);
	if (!held)
		mtx_leave(&vp->v_interlock);
	return (status);
}

/* The attached knote keeps the event list alive across revoke. */
static void
filt_hammer2detach_reg(struct knote *kn)
{
	vn_event_detach(kn->kn_hook, kn);
}

static int
filt_hammer2event_reg(struct knote *kn, long hint)
{
	struct vnode *vp = kn->kn_hook;
	struct vnode_event *ve = vp->v_event;

	MUTEX_ASSERT_LOCKED(&ve->ve_mtx);
	if (kn->kn_filter == EVFILT_VNODE) {
		kn->kn_fflags |= kn->kn_sfflags & hint;
		if (ve->ve_revoked) {
			kn->kn_flags |= EV_EOF;
			return (1);
		}
		return (kn->kn_fflags != 0);
	}
	if (ve->ve_revoked) {
		kn->kn_flags |= EV_EOF | EV_ONESHOT;
		return (1);
	}
	if (kn->kn_filter == EVFILT_WRITE) {
		kn->kn_data = 0;
		return (1);
	}
	kn->kn_data = ve->ve_size - foffset(kn->kn_fp);
	if (kn->kn_data == 0 && (kn->kn_sfflags & NOTE_EOF)) {
		kn->kn_fflags |= NOTE_EOF;
		return (1);
	}
	if (kn->kn_flags & (__EV_POLL | __EV_SELECT))
		return (1);
	return (kn->kn_data != 0);
}

static int
filt_hammer2modify_reg(struct kevent *kev, struct knote *kn)
{
	struct vnode *vp = kn->kn_hook;
	struct vnode_event *ve = vp->v_event;
	int active;

	mtx_enter(&ve->ve_mtx);
	active = knote_modify(kev, kn);
	mtx_leave(&ve->ve_mtx);
	return (active);
}

static int
filt_hammer2process_reg(struct knote *kn, struct kevent *kev)
{
	struct vnode *vp = kn->kn_hook;
	struct vnode_event *ve = vp->v_event;
	int active;

	mtx_enter(&ve->ve_mtx);
	active = knote_process(kn, kev);
	mtx_leave(&ve->ve_mtx);
	return (active);
}

static const struct filterops hammer2_reg_filtops = {
	.f_flags	= FILTEROP_ISFD | FILTEROP_MPSAFE,
	.f_detach	= filt_hammer2detach_reg,
	.f_event	= filt_hammer2event_reg,
	.f_modify	= filt_hammer2modify_reg,
	.f_process	= filt_hammer2process_reg,
};

static void filt_hammer2detach(struct knote *);
static int filt_hammer2read(struct knote *, long);
static int filt_hammer2write(struct knote *, long);
static int filt_hammer2vnode(struct knote *, long);

static const struct filterops hammer2read_filtops = {
	.f_flags	= FILTEROP_ISFD,
	.f_attach	= NULL,
	.f_detach	= filt_hammer2detach,
	.f_event	= filt_hammer2read,
};

static const struct filterops hammer2write_filtops = {
	.f_flags	= FILTEROP_ISFD,
	.f_attach	= NULL,
	.f_detach	= filt_hammer2detach,
	.f_event	= filt_hammer2write,
};

static const struct filterops hammer2vnode_filtops = {
	.f_flags	= FILTEROP_ISFD,
	.f_attach	= NULL,
	.f_detach	= filt_hammer2detach,
	.f_event	= filt_hammer2vnode,
};

static int
hammer2_kqfilter(void *v)
{
	struct vop_kqfilter_args /* {
		struct vnode *a_vp;
		int a_fflag;
		struct knote *a_kn;
	} */ *ap = v;
	struct vnode *vp = ap->a_vp;
	struct knote *kn = ap->a_kn;
	const struct filterops *fops;
	struct vnode_event *ve;
	hammer2_inode_t *ip;

	switch (kn->kn_filter) {
	case EVFILT_READ:
		fops = &hammer2read_filtops;
		break;
	case EVFILT_WRITE:
		fops = &hammer2write_filtops;
		break;
	case EVFILT_VNODE:
		fops = &hammer2vnode_filtops;
		break;
	default:
		return (EINVAL);
	}

	if (vn_lock_pin(vp) != 0)
		return (EIO);
	if (vp->v_op != &hammer2_vops || VTOI(vp) == NULL) {
		vn_lock_unpin(vp);
		return (EIO);
	}
	kn->kn_hook = vp;
	if (vp->v_type == VREG) {
		ip = VTOI(vp);
		ve = vn_event_alloc();
		kn->kn_fop = &hammer2_reg_filtops;
		/* Keep the initial size current until the filter is visible. */
		hammer2_mtx_sh(&ip->lock);
		ve = vn_event_attach(vp, ve, kn, ip->meta.size);
		hammer2_mtx_unlock(&ip->lock);
		if (ve != NULL)
			vn_event_free(ve);
	} else {
		kn->kn_fop = fops;
		klist_insert_locked(&vp->v_klist, kn);
	}
	vn_lock_unpin(vp);

	return (0);
}

static void
filt_hammer2detach(struct knote *kn)
{
	struct vnode *vp = (struct vnode *)kn->kn_hook;

	klist_remove_locked(&vp->v_klist, kn);
}

static int
filt_hammer2read(struct knote *kn, long hint)
{
	struct vnode *vp = (struct vnode *)kn->kn_hook;
	hammer2_inode_t *ip;
	off_t size;

	vnode_interlock_enter(vp);
	ip = VTOI(vp);
	/*
	 * If the vnode has been revoked or detached, set the EOF flag
	 * and schedule the knote for deletion.
	 */
	if (hint == NOTE_REVOKE || ip == NULL ||
	    (vp->v_lflag & VRECLAIM) || vp->v_op != &hammer2_vops) {
		mtx_leave(&vp->v_interlock);
		kn->kn_flags |= (EV_EOF | EV_ONESHOT);
		return (1);
	}
	size = ip->event_size;
	mtx_leave(&vp->v_interlock);
	kn->kn_data = size - foffset(kn->kn_fp);
	if (kn->kn_data == 0 && kn->kn_sfflags & NOTE_EOF) {
		kn->kn_fflags |= NOTE_EOF;
		return (1);
	}

	if (kn->kn_flags & (__EV_POLL | __EV_SELECT))
		return (1);

	return (kn->kn_data != 0);
}

static int
filt_hammer2write(struct knote *kn, long hint)
{
	/* On revoke, set the EOF flag and schedule the knote for deletion. */
	if (hint == NOTE_REVOKE) {
		kn->kn_flags |= (EV_EOF | EV_ONESHOT);
		return (1);
	}

	kn->kn_data = 0;
	return (1);
}

static int
filt_hammer2vnode(struct knote *kn, long hint)
{
	if (kn->kn_sfflags & hint)
		kn->kn_fflags |= hint;
	if (hint == NOTE_REVOKE) {
		kn->kn_flags |= EV_EOF;
		return (1);
	}
	return (kn->kn_fflags != 0);
}

/* Initialize the vnode and register special-device aliases. */
int
hammer2_vinit(struct mount *mp, struct vnode **vpp)
{
	struct vnode *vp = *vpp;
	hammer2_inode_t *ip = VTOI(vp);
	dev_t rdev;
	int held, ostate;

	hammer2_mtx_assert_ex(&ip->lock);
	ip->event_size = ip->meta.size;
	vp->v_type = hammer2_get_vtype(ip->meta.type);
	switch (vp->v_type) {
	case VCHR:
	case VBLK:
		vp->v_op = &hammer2_specvops;
		rdev = makedev(ip->meta.rmajor, ip->meta.rminor);
		/*
		 * checkalias() locks an existing vnode for the same device,
		 * which can be another HAMMER2 device node, and may reclaim
		 * an unused one.  Vnode locks come before inode locks, so
		 * drop this inode's lock meanwhile.  The new vnode stays
		 * locked, so nobody else can use it before we return.
		 */
		ostate = hammer2_mtx_temp_release(&ip->lock);
		held = vfs_kernel_enter();
		checkalias(vp, rdev);
		if (held)
			KERNEL_UNLOCK();
		hammer2_mtx_temp_restore(&ip->lock, ostate);
		break;
	case VFIFO:
#ifdef FIFO
		vp->v_op = &hammer2_fifovops;
		break;
#else
		return (EOPNOTSUPP);
#endif /* FIFO */
	default:
		break;
	}

	if (ip->meta.inum == 1)
		vp->v_flag |= VROOT;
	*vpp = vp;

	return (0);
}

/* Global vfs data structures for hammer2. */
const struct vops hammer2_vops = {
	.vop_flags	= VOP_IOCTL_REGULAR
	    | VOP_READ_CACHED | VOP_READ_MPSAFE | VOP_WRITE_MPSAFE
	    | VOP_WRITE_STAGE_MPSAFE | VOP_PAGE_LOCAL | VOP_PAGE_MPSAFE
	    | VOP_GETATTR_MPSAFE | VOP_FSYNC_MPSAFE | VOP_FSYNC_LAZY_MPSAFE
	    | VOP_LOCK_MPSAFE | VOP_LOOKUP_MPSAFE | VOP_NAMESPACE_MPSAFE
	    | VOP_METADATA_MPSAFE | VOP_FPL_LOOKUP | VOP_CLOSE_MPSAFE
	    | VOP_INACTIVE_MPSAFE | VOP_RECLAIM_MPSAFE,
	.vop_pageio	= hammer2_pageio,
	.vop_pageprepare = hammer2_pageprepare,
	.vop_pageio_mode = VNODE_PAGEIO_LOGICAL,
	.vop_pageout_ops = &hammer2_pageops,
	.vop_write_begin = hammer2_write_begin,
	.vop_write_end	= hammer2_write_end,
	.vop_lookup	= hammer2_lookup,
	.vop_create	= hammer2_create,
	.vop_mknod	= hammer2_mknod,
	.vop_open	= hammer2_open,
	.vop_close	= hammer2_close,
	.vop_access	= hammer2_access,
	.vop_getattr	= hammer2_getattr,
	.vop_setattr	= hammer2_setattr,
	.vop_read	= hammer2_read,
	.vop_write	= hammer2_write,
	.vop_ioctl	= hammer2_ioctl,
	.vop_kqfilter	= hammer2_kqfilter,
	.vop_knote	= hammer2_knote,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= hammer2_fsync,
	.vop_fsync_commit = hammer2_fsync_commit,
	.vop_remove	= hammer2_remove,
	.vop_link	= hammer2_link,
	.vop_rename	= hammer2_rename,
	.vop_mkdir	= hammer2_mkdir,
	.vop_rmdir	= hammer2_rmdir,
	.vop_symlink	= hammer2_symlink,
	.vop_readdir	= hammer2_readdir,
	.vop_readlink	= hammer2_readlink,
	.vop_abortop	= vop_generic_abortop,
	.vop_inactive	= hammer2_inactive,
	.vop_reclaim	= hammer2_reclaim,
	.vop_lock	= hammer2_lock,
	.vop_unlock	= hammer2_unlock,
	.vop_bmap	= hammer2_bmap,
	.vop_print	= hammer2_print,
	.vop_islocked	= hammer2_islocked,
	.vop_pathconf	= hammer2_pathconf,
	.vop_advlock	= eopnotsupp,
};

/* Special device vnode ops */
const struct vops hammer2_specvops = {
	.vop_access	= hammer2_access,
	.vop_getattr	= hammer2_getattr,
	.vop_setattr	= hammer2_setattr,
	.vop_inactive	= hammer2_inactive,
	.vop_reclaim	= hammer2_reclaim,
	.vop_lock	= hammer2_lock,
	.vop_unlock	= hammer2_unlock,
	.vop_print	= hammer2_print,
	.vop_islocked	= hammer2_islocked,

	/* XXX: Keep in sync with spec_vops. */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_open	= spec_open,
	.vop_close	= spec_close,
	.vop_read	= spec_read,
	.vop_write	= spec_write,
	.vop_ioctl	= spec_ioctl,
	.vop_kqfilter	= spec_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= hammer2_fsync,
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
const struct vops hammer2_fifovops = {
	.vop_access	= hammer2_access,
	.vop_getattr	= hammer2_getattr,
	.vop_setattr	= hammer2_setattr,
	.vop_inactive	= hammer2_inactive,
	.vop_reclaim	= hammer2_reclaim,
	.vop_lock	= hammer2_lock,
	.vop_unlock	= hammer2_unlock,
	.vop_print	= hammer2_print,
	.vop_islocked	= hammer2_islocked,
	.vop_bwrite	= vop_generic_bwrite,

	/* XXX: Keep in sync with fifo_vops. */
	.vop_lookup	= vop_generic_lookup,
	.vop_create	= vop_generic_badop,
	.vop_mknod	= vop_generic_badop,
	.vop_open	= fifo_open,
	.vop_close	= fifo_close,
	.vop_read	= fifo_read,
	.vop_write	= fifo_write,
	.vop_ioctl	= fifo_ioctl,
	.vop_kqfilter	= fifo_kqfilter,
	.vop_revoke	= vop_generic_revoke,
	.vop_fsync	= hammer2_fsync,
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
	.vop_advlock	= fifo_advlock,
};
#endif /* FIFO */
