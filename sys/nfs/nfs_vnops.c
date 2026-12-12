/*	$OpenBSD: nfs_vnops.c,v 1.215 2026/07/02 03:14:52 jsg Exp $	*/
/*	$NetBSD: nfs_vnops.c,v 1.62.4.1 1996/07/08 20:26:52 jtc Exp $	*/

/*
 * Copyright (c) 1989, 1993
 *	The Regents of the University of California.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * Rick Macklem at The University of Guelph.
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
 *	@(#)nfs_vnops.c	8.16 (Berkeley) 5/27/95
 */

/*
 * vnode op calls for Sun NFS version 2 and 3
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/mount.h>
#include <sys/buf.h>
#include <sys/malloc.h>
#include <sys/pool.h>
#include <sys/mbuf.h>
#include <sys/namei.h>
#include <sys/vnode.h>
#ifdef UPC
#include <uvm/uvm.h>
#include <uvm/uvm_pc.h>
#include <uvm/uvm_vnode.h>
#endif
#include <sys/lock.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/lockf.h>
#include <sys/queue.h>
#include <sys/specdev.h>
#include <sys/unistd.h>

#include <miscfs/fifofs/fifo.h>

#include <nfs/nfsproto.h>
#include <nfs/nfs.h>
#include <nfs/nfsnode.h>
#include <nfs/nfsmount.h>
#include <nfs/xdr_subs.h>
#include <nfs/nfs_var.h>
#include <nfs/nfsm_subs.h>

int nfs_access(void *);
int nfs_advlock(void *);
int nfs_bmap(void *);
int nfs_bwrite(void *);
int nfs_close(void *);
int nfs_commit(struct vnode *, u_quad_t, int, struct proc *);
int nfs_create(void *);
int nfs_flush(struct vnode *, struct ucred *, int, struct proc *, int);
int nfs_ioctl(void *);
int nfs_fsync(void *);
int nfs_getattr(void *);
int nfs_islocked(void *);
int nfs_link(void *);
int nfs_lock(void *);
int nfs_lookitup(struct vnode *, char *, int, struct ucred *, struct proc *,
	struct nfsnode **);
int nfs_lookup(void *);
int nfs_mkdir(void *);
int nfs_mknod(void *);
int nfs_mknodrpc(struct vnode *, struct vnode **, struct componentname *,
	struct vattr *);
int nfs_open(void *);
int nfs_pathconf(void *);
int nfs_print(void *);
int nfs_read(void *);
int nfs_readdir(void *);
int nfs_readdirplusrpc(struct vnode *, struct uio *, struct ucred *, int *,
	struct proc *);
int nfs_readdirrpc(struct vnode *, struct uio *, struct ucred *, int *);
int nfs_remove(void *);
int nfs_removerpc(struct vnode *, char *, int, struct ucred *, struct proc *);
int nfs_rename(void *);
int nfs_renameit(struct vnode *, struct componentname *, struct sillyrename *);
int nfs_renamerpc(struct vnode *, char *, int, struct vnode *, char *, int,
	struct ucred *, struct proc *);
int nfs_rmdir(void *);
int nfs_setattr(void *);
int nfs_setattrrpc(struct vnode *, struct vattr *, struct ucred *,
	struct proc *);
int nfs_sillyrename(struct vnode *, struct vnode *,
			 struct componentname *);
int nfs_strategy(void *);
int nfs_symlink(void *);
int nfs_unlock(void *);

void nfs_cache_enter(struct vnode *, struct vnode *, struct componentname *);

int nfsfifo_close(void *);
int nfsfifo_read(void *);
int nfsfifo_reclaim(void *);
int nfsfifo_write(void *);

int nfsspec_access(void *);
int nfsspec_close(void *);
int nfsspec_read(void *);
int nfsspec_write(void *);

#ifdef UPC
static int nfs_getattr_rpc(void *);
static void nfs_mark_fh_stale(struct nfsnode *);
static int nfs_open_pages(struct vop_open_args *);
static int nfs_close_pages(struct vop_close_args *);
static int nfs_setattr_pages(struct vop_setattr_args *);
static int nfs_read_pages(struct vop_read_args *);
static int nfs_pageio(void *);
static int nfs_pageprepare(void *);
static int nfs_write_begin(void *);
static int nfs_write_end(void *);
static int nfs_readrpc_cred(struct vnode *, struct uio *, struct ucred *);
static int nfs_write_fh(struct vnode *, const nfsfh_t *, int,
    const void *, off_t, size_t, struct ucred *, int *, u_char *);
static const struct vnode_pageout_ops nfs_pagewrite_ops;
#endif

/* One immutable vector is selected before the first mount vnode exists. */
#define NFS_VOPS_COMMON \
	.vop_lookup	= nfs_lookup, \
	.vop_create	= nfs_create, \
	.vop_mknod	= nfs_mknod, \
	.vop_open	= nfs_open, \
	.vop_close	= nfs_close, \
	.vop_access	= nfs_access, \
	.vop_getattr	= nfs_getattr, \
	.vop_setattr	= nfs_setattr, \
	.vop_read	= nfs_read, \
	.vop_write	= nfs_write, \
	.vop_ioctl	= nfs_ioctl, \
	.vop_kqfilter	= nfs_kqfilter, \
	.vop_revoke	= vop_generic_revoke, \
	.vop_fsync	= nfs_fsync, \
	.vop_remove	= nfs_remove, \
	.vop_link	= nfs_link, \
	.vop_rename	= nfs_rename, \
	.vop_mkdir	= nfs_mkdir, \
	.vop_rmdir	= nfs_rmdir, \
	.vop_symlink	= nfs_symlink, \
	.vop_readdir	= nfs_readdir, \
	.vop_readlink	= nfs_readlink, \
	.vop_abortop	= vop_generic_abortop, \
	.vop_inactive	= nfs_inactive, \
	.vop_reclaim	= nfs_reclaim, \
	.vop_lock	= nfs_lock, \
	.vop_unlock	= nfs_unlock, \
	.vop_bmap	= nfs_bmap, \
	.vop_strategy	= nfs_strategy, \
	.vop_print	= nfs_print, \
	.vop_islocked	= nfs_islocked, \
	.vop_pathconf	= nfs_pathconf, \
	.vop_advlock	= nfs_advlock, \
	.vop_bwrite	= nfs_bwrite

const struct vops nfs_vops = {
	NFS_VOPS_COMMON
};

#ifdef UPC
const struct vops nfs_page_vops = {
	.vop_flags = VOP_READ_CACHED,
	.vop_pageio = nfs_pageio,
	.vop_pageprepare = nfs_pageprepare,
	.vop_pageio_mode = VNODE_PAGEIO_LOGICAL,
	.vop_pageout_ops = &nfs_pagewrite_ops,
	.vop_write_begin = nfs_write_begin,
	.vop_write_end = nfs_write_end,
	NFS_VOPS_COMMON
};
#endif
#undef NFS_VOPS_COMMON

/* Special device vnode ops. */
const struct vops nfs_specvops = {
	.vop_close	= nfsspec_close,
	.vop_access	= nfsspec_access,
	.vop_getattr	= nfs_getattr,
	.vop_setattr	= nfs_setattr,
	.vop_read	= nfsspec_read,
	.vop_write	= nfsspec_write,
	.vop_fsync	= nfs_fsync,
	.vop_inactive	= nfs_inactive,
	.vop_reclaim	= nfs_reclaim,
	.vop_lock	= nfs_lock,
	.vop_unlock	= nfs_unlock,
	.vop_print	= nfs_print,
	.vop_islocked	= nfs_islocked,

	/* XXX: Keep in sync with spec_vops. */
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
const struct vops nfs_fifovops = {
	.vop_close	= nfsfifo_close,
	.vop_access	= nfsspec_access,
	.vop_getattr	= nfs_getattr,
	.vop_setattr	= nfs_setattr,
	.vop_read	= nfsfifo_read,
	.vop_write	= nfsfifo_write,
	.vop_fsync	= nfs_fsync,
	.vop_inactive	= nfs_inactive,
	.vop_reclaim	= nfsfifo_reclaim,
	.vop_lock	= nfs_lock,
	.vop_unlock	= nfs_unlock,
	.vop_print	= nfs_print,
	.vop_islocked	= nfs_islocked,
	.vop_bwrite	= vop_generic_bwrite,

	/* XXX: Keep in sync with fifo_vops. */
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
	.vop_advlock	= fifo_advlock,
};
#endif /* FIFO */

/*
 * Global variables
 */
extern u_int32_t nfs_true, nfs_false;
extern u_int32_t nfs_xdrneg1;
extern const nfstype nfsv3_type[9];
int nfs_numasync = 0;

void
nfs_cache_enter(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	struct nfsnode *np;

	if (vp != NULL) {
		np = VTONFS(vp);
		np->n_ctime = np->n_vattr.va_ctime.tv_sec;
	} else {
		np = VTONFS(dvp);
		if (!np->n_ctime)
			np->n_ctime = np->n_vattr.va_mtime.tv_sec;
	}

	cache_enter(dvp, vp, cnp);
}

/*
 * nfs access vnode op.
 * For nfs version 2, just return ok. File accesses may fail later.
 * For nfs version 3, use the access rpc to check accessibility. If file modes
 * are changed on the server, accesses might still fail later.
 */
int
nfs_access(void *v)
{
	struct vop_access_args *ap = v;
	struct vnode *vp = ap->a_vp;
	u_int32_t *tl;
	int error = 0, attrflag;
	u_int32_t mode, rmode;
	int v3 = NFS_ISV3(vp);
	int cachevalid;
	struct nfsm_info	info;
	struct mbuf *mb;

	struct nfsnode *np = VTONFS(vp);

	/*
	 * Disallow write attempts on filesystems mounted read-only;
	 * unless the file is a socket, fifo, or a block or character
	 * device resident on the filesystem.
	 */
	if ((ap->a_mode & VWRITE) && (vp->v_mount->mnt_flag & MNT_RDONLY)) {
		switch (vp->v_type) {
		case VREG:
		case VDIR:
		case VLNK:
			return (EROFS);
		default:
			break;
		}
	}

	/*
	 * Check access cache first. If a request has been made for this uid
	 * shortly before, use the cached result.
	 */
	cachevalid = (np->n_accstamp != -1 &&
	    (gettime() - np->n_accstamp) < nfs_attrtimeo(np) &&
	    np->n_accuid == ap->a_cred->cr_uid);

	if (cachevalid) {
		if (!np->n_accerror) {
			if ((np->n_accmode & ap->a_mode) == ap->a_mode)
				return (np->n_accerror);
		} else if ((np->n_accmode & ap->a_mode) == np->n_accmode)
			return (np->n_accerror);
	}

	/*
	 * For nfs v3, do an access rpc, otherwise you are stuck emulating
	 * ufs_access() locally using the vattr. This may not be correct,
	 * since the server may apply other access criteria such as
	 * client uid-->server uid mapping that we do not know about, but
	 * this is better than just returning anything that is lying about
	 * in the cache.
	 */
	if (v3) {
		NFSSTAT_INC(rpccnt[NFSPROC_ACCESS]);
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(v3) + NFSX_UNSIGNED);
		nfsm_fhtom(&mb, vp, v3);
		tl = nfsm_build(&mb, NFSX_UNSIGNED);
		if (ap->a_mode & VREAD)
			mode = NFSV3ACCESS_READ;
		else
			mode = 0;
		if (vp->v_type == VDIR) {
			if (ap->a_mode & VWRITE)
				mode |= (NFSV3ACCESS_MODIFY | NFSV3ACCESS_EXTEND |
					 NFSV3ACCESS_DELETE);
			if (ap->a_mode & VEXEC)
				mode |= NFSV3ACCESS_LOOKUP;
		} else {
			if (ap->a_mode & VWRITE)
				mode |= (NFSV3ACCESS_MODIFY | NFSV3ACCESS_EXTEND);
			if (ap->a_mode & VEXEC)
				mode |= NFSV3ACCESS_EXECUTE;
		}
		*tl = txdr_unsigned(mode);

		info.nmi_procp = ap->a_p;
		info.nmi_cred = ap->a_cred;
		info.nmi_errorp = &error;
		error = nfs_request(vp, NFSPROC_ACCESS, &info);

		if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
			goto nfsmout;
		if (error) {
			m_freem(info.nmi_mrep);
			goto nfsmout;
		}

		tl = (uint32_t *)nfsm_dissect(&info, NFSX_UNSIGNED);
		if (tl == NULL)
			goto nfsmout;
		rmode = fxdr_unsigned(u_int32_t, *tl);
		/*
		 * The NFS V3 spec does not clarify whether or not
		 * the returned access bits can be a superset of
		 * the ones requested, so...
		 */
		if ((rmode & mode) != mode)
			error = EACCES;

		m_freem(info.nmi_mrep);
	} else
		return (nfsspec_access(ap));

	/*
	 * If we got the same result as for a previous, different request, OR
	 * it in. Don't update the timestamp in that case.
	 */
	if (!error || error == EACCES) {
		if (cachevalid && np->n_accstamp != -1 &&
		    error == np->n_accerror) {
			if (!error)
				np->n_accmode |= ap->a_mode;
			else {
				if ((np->n_accmode & ap->a_mode) == ap->a_mode)
					np->n_accmode = ap->a_mode;
			}
		} else {
			np->n_accstamp = gettime();
			np->n_accuid = ap->a_cred->cr_uid;
			np->n_accmode = ap->a_mode;
			np->n_accerror = error;
		}
	}
nfsmout:
	return (error);
}

/*
 * nfs open vnode op
 * Check to see if the type is ok
 * and that deletion is not in progress.
 * For paged in text files, you will need to flush the page cache
 * if consistency is lost.
 */
int
nfs_open(void *v)
{
	struct vop_open_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vattr vattr;
	int error;

	if (vp->v_type != VREG && vp->v_type != VDIR && vp->v_type != VLNK) {
#ifdef DIAGNOSTIC
		printf("open eacces vtyp=%d\n",vp->v_type);
#endif
		return (EACCES);
	}

	/*
	 * Initialize read and write creds here, for swapfiles
	 * and other paths that don't set the creds themselves.
	 */

	if (ap->a_mode & FREAD) {
		if (np->n_rcred) {
			crfree(np->n_rcred);
		}
		np->n_rcred = ap->a_cred;
		crhold(np->n_rcred);
	}
	if (ap->a_mode & FWRITE) {
		if (np->n_wcred) {
			crfree(np->n_wcred);
		}
		np->n_wcred = ap->a_cred;
		crhold(np->n_wcred);
	}

#ifdef UPC
	if (uvm_pc_enabled(vp))
		return (nfs_open_pages(ap));
#endif
	if (np->n_flag & NMODIFIED) {
		error = nfs_vinvalbuf(vp, V_SAVE, ap->a_cred, ap->a_p);
		if (error == EINTR)
			return (error);
		uvm_vnp_uncache(vp);
		NFS_INVALIDATE_ATTRCACHE(np);
		if (vp->v_type == VDIR)
			np->n_direofoffset = 0;
		error = VOP_GETATTR(vp, &vattr, ap->a_cred, ap->a_p);
		if (error)
			return (error);
		np->n_mtime = vattr.va_mtime;
	} else {
		error = VOP_GETATTR(vp, &vattr, ap->a_cred, ap->a_p);
		if (error)
			return (error);
		if (timespeccmp(&np->n_mtime, &vattr.va_mtime, !=)) {
			if (vp->v_type == VDIR)
				np->n_direofoffset = 0;
			error = nfs_vinvalbuf(vp, V_SAVE, ap->a_cred, ap->a_p);
			if (error == EINTR)
				return (error);
			uvm_vnp_uncache(vp);
			np->n_mtime = vattr.va_mtime;
		}
	}
	/* For open/close consistency. */
	NFS_INVALIDATE_ATTRCACHE(np);
	return (0);
}

/*
 * nfs close vnode op
 * What an NFS client should do upon close after writing is a debatable issue.
 * Most NFS clients push delayed writes to the server upon close, basically for
 * two reasons:
 * 1 - So that any write errors may be reported back to the client process
 *     doing the close system call. By far the two most likely errors are
 *     NFSERR_NOSPC and NFSERR_DQUOT to indicate space allocation failure.
 * 2 - To put a worst case upper bound on cache inconsistency between
 *     multiple clients for the file.
 * There is also a consistency problem for Version 2 of the protocol w.r.t.
 * not being able to tell if other clients are writing a file concurrently,
 * since there is no way of knowing if the changed modify time in the reply
 * is only due to the write for this client.
 * (NFS Version 3 provides weak cache consistency data in the reply that
 *  should be sufficient to detect and handle this case.)
 *
 * The current code does the following:
 * for NFS Version 2 - play it safe and flush/invalidate all dirty buffers
 * for NFS Version 3 - flush dirty buffers to the server but don't invalidate
 *		       or commit them (this satisfies 1 and 2 except for the
 *		       case where the server crashes after this close but
 *		       before the commit RPC, which is felt to be "good
 *		       enough". Changing the last argument to nfs_flush() to
 *		       a 1 would force a commit operation, if it is felt a
 *		       commit is necessary now.
 */
int
nfs_close(void *v)
{
	struct vop_close_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	int error = 0;

#ifdef UPC
	if (uvm_pc_enabled(vp))
		return (nfs_close_pages(ap));
#endif
	if (vp->v_type == VREG) {
	    if (np->n_flag & NMODIFIED) {
		if (NFS_ISV3(vp)) {
		    error = nfs_flush(vp, ap->a_cred, MNT_WAIT, ap->a_p, 0);
		    np->n_flag &= ~NMODIFIED;
		} else
		    error = nfs_vinvalbuf(vp, V_SAVE, ap->a_cred, ap->a_p);
		NFS_INVALIDATE_ATTRCACHE(np);
	    }
	    if (np->n_flag & NWRITEERR) {
		np->n_flag &= ~NWRITEERR;
		error = np->n_error;
	    }
	}
	return (error);
}

static inline int
nfsm_loadattr(struct nfsm_info *infop, struct vnode **vpp, struct vattr *vap)
{
	struct vnode *ttvp = *vpp;
	int error;

	error = nfs_loadattrcache(&ttvp, &infop->nmi_md, &infop->nmi_dpos, vap);
	if (error != 0) {
		m_freem(infop->nmi_mrep);
		infop->nmi_mrep = NULL;
		*infop->nmi_errorp = error;
		return error;
	}
	*vpp = ttvp;
	return 0;
}

/*
 * nfs getattr call from vfs.
 */
static int
nfs_getattr_rpc(void *v)
{
	struct vop_getattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0;

	info.nmi_v3 = NFS_ISV3(vp);

	/*
	 * Update local times for special files.
	 */
	if (np->n_flag & (NACC | NUPD))
		np->n_flag |= NCHG;
	/*
	 * First look in the cache.
	 */
	if (nfs_getattrcache(vp, ap->a_vap) == 0)
		return (0);

	NFSSTAT_INC(rpccnt[NFSPROC_GETATTR]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3));
	nfsm_fhtom(&mb, vp, info.nmi_v3);
	info.nmi_procp = ap->a_p;
	info.nmi_cred = ap->a_cred;
	info.nmi_errorp = &error;
	error = nfs_request(vp, NFSPROC_GETATTR, &info);
	if (!error) {
		if (nfsm_loadattr(&info, &vp, ap->a_vap) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);
nfsmout: 
	return (error);
}
#ifndef UPC
int
nfs_getattr(void *v)
{
	return (nfs_getattr_rpc(v));
}
#endif

/*
 * nfs setattr call.
 */
int
nfs_setattr(void *v)
{
	struct vop_setattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vattr *vap = ap->a_vap;
	int hint = NOTE_ATTRIB;
	int error = 0;
	u_quad_t tsize = 0;

#ifdef UPC
	if (uvm_pc_enabled(vp))
		return (nfs_setattr_pages(ap));
#endif
	/*
	 * Setting of flags is not supported.
	 */
	if (vap->va_flags != VNOVAL)
		return (EOPNOTSUPP);

	/*
	 * Disallow write attempts if the filesystem is mounted read-only.
	 */
	if ((vap->va_uid != (uid_t)VNOVAL ||
	    vap->va_gid != (gid_t)VNOVAL ||
	    vap->va_atime.tv_nsec != VNOVAL ||
	    vap->va_mtime.tv_nsec != VNOVAL ||
	    vap->va_mode != (mode_t)VNOVAL) &&
	    (vp->v_mount->mnt_flag & MNT_RDONLY))
		return (EROFS);
	if (vap->va_size != VNOVAL) {
		switch (vp->v_type) {
		case VDIR:
			return (EISDIR);
		case VCHR:
		case VBLK:
		case VSOCK:
		case VFIFO:
			if (vap->va_mtime.tv_nsec == VNOVAL &&
			    vap->va_atime.tv_nsec == VNOVAL &&
			    vap->va_mode == (mode_t)VNOVAL &&
			    vap->va_uid == (uid_t)VNOVAL &&
			    vap->va_gid == (gid_t)VNOVAL)
				return (0);
			vap->va_size = VNOVAL;
			break;
		default:
			/*
			 * Disallow write attempts if the filesystem is
			 * mounted read-only.
			 */
			if (vp->v_mount->mnt_flag & MNT_RDONLY)
				return (EROFS);
			if (vap->va_size == 0)
				error = nfs_vinvalbuf(vp, 0,
				     ap->a_cred, ap->a_p);
			else
				error = nfs_vinvalbuf(vp, V_SAVE,
				     ap->a_cred, ap->a_p);
			if (error)
				return (error);
			tsize = np->n_size;
			np->n_size = np->n_vattr.va_size = vap->va_size;
			uvm_vnp_setsize(vp, np->n_size);
		}
	} else if ((vap->va_mtime.tv_nsec != VNOVAL ||
		vap->va_atime.tv_nsec != VNOVAL) &&
		vp->v_type == VREG &&
		(error = nfs_vinvalbuf(vp, V_SAVE, ap->a_cred,
		    ap->a_p)) == EINTR)
		return (error);
	error = nfs_setattrrpc(vp, vap, ap->a_cred, ap->a_p);
	if (error && vap->va_size != VNOVAL) {
		np->n_size = np->n_vattr.va_size = tsize;
		uvm_vnp_setsize(vp, np->n_size);
	}

	if (vap->va_size != VNOVAL && vap->va_size < tsize)
		hint |= NOTE_TRUNCATE;

	VN_KNOTE(vp, hint); /* XXX setattrrpc? */

	return (error);
}

/* Used as *flagp for nfsm_wcc_data() below */
#define NFSV3_WCCRATTR	0
#define NFSV3_WCCCHK	1

static inline int
nfsm_wcc_data(struct nfsm_info *infop, struct vnode **vpp, int *flagp)
{
	struct timespec mtime;
	int ttattrf, ttretf = 0;
	uint32_t *tl;

	if (infop->nmi_mrep == NULL)
		return 0;

	tl = (uint32_t *)nfsm_dissect(infop, NFSX_UNSIGNED);
	if (tl == NULL)
		return 1;
	if (*tl == nfs_true) {
		tl = (uint32_t *)nfsm_dissect(infop, 6 * NFSX_UNSIGNED);
		if (tl == NULL)
			return 1;
		fxdr_nfsv3time(tl + 2, &mtime);
		if (*flagp != NFSV3_WCCRATTR) {
			ttretf =
			    timespeccmp(&VTONFS(*vpp)->n_mtime, &mtime, !=);
		}
	}
	if (nfsm_postop_attr(infop, vpp, &ttattrf) != 0)
		return 1;
	if (*flagp != NFSV3_WCCRATTR)
		*flagp = ttretf;
	else 
		*flagp = ttattrf;
	return 0;
}

/*
 * Do an nfs setattr rpc.
 */
int
nfs_setattrrpc(struct vnode *vp, struct vattr *vap, struct ucred *cred,
    struct proc *procp)
{
	struct nfsv2_sattr *sp;
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	int error = 0, wccflag = NFSV3_WCCRATTR;
	int v3 = NFS_ISV3(vp);

	info.nmi_v3 = NFS_ISV3(vp);

	NFSSTAT_INC(rpccnt[NFSPROC_SETATTR]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(v3) + NFSX_SATTR(v3));
	nfsm_fhtom(&mb, vp, v3);
	info.nmi_errorp = &error;

	if (info.nmi_v3) {
		nfsm_v3attrbuild(&mb, vap, 1);
		tl = nfsm_build(&mb, NFSX_UNSIGNED);
		*tl = nfs_false;
	} else {
		sp = nfsm_build(&mb, NFSX_V2SATTR);
		if (vap->va_mode == (mode_t)VNOVAL)
			sp->sa_mode = nfs_xdrneg1;
		else
			sp->sa_mode = vtonfsv2_mode(vp->v_type, vap->va_mode);
		if (vap->va_uid == (uid_t)VNOVAL)
			sp->sa_uid = nfs_xdrneg1;
		else
			sp->sa_uid = txdr_unsigned(vap->va_uid);
		if (vap->va_gid == (gid_t)VNOVAL)
			sp->sa_gid = nfs_xdrneg1;
		else
			sp->sa_gid = txdr_unsigned(vap->va_gid);
		sp->sa_size = txdr_unsigned(vap->va_size);
		txdr_nfsv2time(&vap->va_atime, &sp->sa_atime);
		txdr_nfsv2time(&vap->va_mtime, &sp->sa_mtime);
	}

	info.nmi_procp = procp;
	info.nmi_cred = cred;
	error = nfs_request(vp, NFSPROC_SETATTR, &info);

	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &vp, &wccflag) != 0)
			goto nfsmout;
	}
	else if (error == 0) {
		if (nfsm_loadattr(&info, &vp, NULL) != 0)
			goto nfsmout;
	}

	m_freem(info.nmi_mrep);
nfsmout: 
	return (error);
}

static inline nfsfh_t *
nfsm_getfh(struct nfsm_info *infop, int *sizep, int v3)
{
	int size;
	if (v3) {
		uint32_t *tl = (uint32_t *)nfsm_dissect(infop, NFSX_UNSIGNED);
		if (tl == NULL)
			return NULL;
		size = fxdr_unsigned(int, *tl);
		if (size <= 0 || size > NFSX_V3FHMAX) {
			m_freem(infop->nmi_mrep);
			infop->nmi_mrep = NULL;
			*infop->nmi_errorp = EBADRPC;
			return NULL;
		}
	} else
		size = NFSX_V2FH;
	*sizep = size;
	return (nfsfh_t *)nfsm_dissect(infop, nfsm_rndup(size));
}

/*
 * nfs lookup call, one step at a time...
 * First look in cache
 * If not found, unlock the directory nfsnode and do the rpc
 */
int
nfs_lookup(void *v)
{
	struct vop_lookup_args *ap = v;
	struct componentname *cnp = ap->a_cnp;
	struct vnode *dvp = ap->a_dvp;
	struct vnode **vpp = ap->a_vpp;
	struct nfsm_info	info;
	struct mbuf *mb;
	int flags;
	struct vnode *newvp;
	struct nfsmount *nmp;
	long len;
	nfsfh_t *fhp;
	struct nfsnode *np;
	int lockparent, wantparent, error = 0, attrflag, fhsize;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	cnp->cn_flags &= ~PDIRUNLOCK;
	flags = cnp->cn_flags;

	*vpp = NULL;
	newvp = NULL;
	if ((flags & ISLASTCN) && (dvp->v_mount->mnt_flag & MNT_RDONLY) &&
	    (cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME))
		return (EROFS);
	if (dvp->v_type != VDIR)
		return (ENOTDIR);
	lockparent = flags & LOCKPARENT;
	wantparent = flags & (LOCKPARENT|WANTPARENT);
	nmp = VFSTONFS(dvp->v_mount);
	np = VTONFS(dvp);

	/*
	 * Before tediously performing a linear scan of the directory,
	 * check the name cache to see if the directory/name pair
	 * we are looking for is known already.
	 * If the directory/name pair is found in the name cache,
	 * we have to ensure the directory has not changed from
	 * the time the cache entry has been created. If it has,
	 * the cache entry has to be ignored.
	 */
	if ((error = cache_lookup(dvp, vpp, cnp)) >= 0) {
		struct vattr vattr;
		int err2;

		if (error && error != ENOENT) {
			*vpp = NULL;
			return (error);
		}

		if (cnp->cn_flags & PDIRUNLOCK) {
			err2 = vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
			if (err2 != 0) {
				*vpp = NULL;
				return (err2);
			}
			cnp->cn_flags &= ~PDIRUNLOCK;
		}

		err2 = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred, cnp->cn_proc);
		if (err2 != 0) {
			if (error == 0) {
				if (*vpp != dvp)
					vput(*vpp);
				else
					vrele(*vpp);
			}
			*vpp = NULL;
			return (err2);
		}

		if (error == ENOENT) {
			if (!VOP_GETATTR(dvp, &vattr, cnp->cn_cred,
			    cnp->cn_proc) && vattr.va_mtime.tv_sec ==
			    VTONFS(dvp)->n_ctime)
				return (ENOENT);
			cache_purge(dvp);
			np->n_ctime = 0;
			goto dorpc;
		}

		newvp = *vpp;
		if (!VOP_GETATTR(newvp, &vattr, cnp->cn_cred, cnp->cn_proc)
			&& vattr.va_ctime.tv_sec == VTONFS(newvp)->n_ctime)
		{
			NFSSTAT_INC(lookupcache_hits);
			if (cnp->cn_nameiop != LOOKUP && (flags & ISLASTCN))
				cnp->cn_flags |= SAVENAME;
			if ((!lockparent || !(flags & ISLASTCN)) &&
			     newvp != dvp) {
				VOP_UNLOCK(dvp);
				cnp->cn_flags |= PDIRUNLOCK;
			}
			return (0);
		}
		cache_purge(newvp);
		if (newvp != dvp)
			vput(newvp);
		else
			vrele(newvp);
		*vpp = NULL;
	}
dorpc:
	error = 0;
	newvp = NULL;
	NFSSTAT_INC(lookupcache_misses);
	NFSSTAT_INC(rpccnt[NFSPROC_LOOKUP]);
	len = cnp->cn_namelen;
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    NFSX_UNSIGNED + nfsm_rndup(len));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, len, NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp, NFSPROC_LOOKUP, &info);

	if (error) {
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &dvp, &attrflag) != 0)
				goto nfsmout;
		}
		m_freem(info.nmi_mrep);
		goto nfsmout;
	}

	if ((fhp = nfsm_getfh(&info, &fhsize, info.nmi_v3)) == NULL)
		goto nfsmout;

	/*
	 * Handle RENAME case...
	 */
	if (cnp->cn_nameiop == RENAME && wantparent && (flags & ISLASTCN)) {
		if (NFS_CMPFH(np, fhp, fhsize)) {
			m_freem(info.nmi_mrep);
			return (EISDIR);
		}
		error = nfs_nget(dvp->v_mount, fhp, fhsize, &np);
		if (error) {
			m_freem(info.nmi_mrep);
			return (error);
		}
		newvp = NFSTOV(np);
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &newvp, &attrflag) != 0)
				goto nfsmout;
			if (nfsm_postop_attr(&info, &dvp, &attrflag) != 0)
				goto nfsmout;
		} else {
			if (nfsm_loadattr(&info, &newvp, NULL) != 0)
				goto nfsmout;
		}
		*vpp = newvp;
		m_freem(info.nmi_mrep);
		cnp->cn_flags |= SAVENAME;
		if (!lockparent) {
			VOP_UNLOCK(dvp);
			cnp->cn_flags |= PDIRUNLOCK;
		}
		return (0);
	}

	/*
	 * The postop attr handling is duplicated for each if case,
	 * because it should be done while dvp is locked (unlocking
	 * dvp is different for each case).
	 */

	if (NFS_CMPFH(np, fhp, fhsize)) {
		vref(dvp);
		newvp = dvp;
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &newvp, &attrflag) != 0)
				goto nfsmout;
			if (nfsm_postop_attr(&info, &dvp, &attrflag) != 0)
				goto nfsmout;
		} else {
			if (nfsm_loadattr(&info, &newvp, NULL) != 0)
				goto nfsmout;
		}
	} else if (flags & ISDOTDOT) {
		VOP_UNLOCK(dvp);
		cnp->cn_flags |= PDIRUNLOCK;

		error = nfs_nget(dvp->v_mount, fhp, fhsize, &np);
		if (error) {
			if (vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY) == 0)
				cnp->cn_flags &= ~PDIRUNLOCK;
			m_freem(info.nmi_mrep);
			return (error);
		}
		newvp = NFSTOV(np);

		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &newvp, &attrflag) != 0)
				goto nfsmout;
			if (nfsm_postop_attr(&info, &dvp, &attrflag) != 0)
				goto nfsmout;
		} else {
			if (nfsm_loadattr(&info, &newvp, NULL) != 0)
				goto nfsmout;
		}

		if (lockparent && (flags & ISLASTCN)) {
			if ((error = vn_lock(dvp, LK_EXCLUSIVE))) {
				m_freem(info.nmi_mrep);
				vput(newvp);
				return error;
			}
			cnp->cn_flags &= ~PDIRUNLOCK;
		}

	} else {
		error = nfs_nget(dvp->v_mount, fhp, fhsize, &np);
		if (error) {
			m_freem(info.nmi_mrep);
			return error;
		}
		newvp = NFSTOV(np);
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &newvp, &attrflag) != 0)
				goto nfsmout;
			if (nfsm_postop_attr(&info, &dvp, &attrflag) != 0)
				goto nfsmout;
		} else {
			if (nfsm_loadattr(&info, &newvp, NULL) != 0)
				goto nfsmout;
		}
		if (!lockparent || !(flags & ISLASTCN)) {
			VOP_UNLOCK(dvp);
			cnp->cn_flags |= PDIRUNLOCK;
		}
	}

	if (cnp->cn_nameiop != LOOKUP && (flags & ISLASTCN))
		cnp->cn_flags |= SAVENAME;
	if ((cnp->cn_flags & MAKEENTRY) &&
	    (cnp->cn_nameiop != DELETE || !(flags & ISLASTCN))) {
		nfs_cache_enter(dvp, newvp, cnp);
	}

	*vpp = newvp;
	m_freem(info.nmi_mrep);

nfsmout: 
	if (error) {
		/*
		 * We get here only because of errors returned by the RPC.
		 * Otherwise we'd already have returned.
		 */
		if (error == ENOENT && (cnp->cn_flags & MAKEENTRY) &&
		    cnp->cn_nameiop != CREATE) {
			nfs_cache_enter(dvp, NULL, cnp);
		}
		if (newvp != NULL) {
			if (newvp != dvp)
				vput(newvp);
			else
				vrele(newvp);
		}
		if ((cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME) &&
		    (flags & ISLASTCN) && error == ENOENT) {
			if (dvp->v_mount->mnt_flag & MNT_RDONLY)
				error = EROFS;
			else
				error = EJUSTRETURN;
		}
		if (cnp->cn_nameiop != LOOKUP && (flags & ISLASTCN))
			cnp->cn_flags |= SAVENAME;
		*vpp = NULL;
	}
	return (error);
}

/*
 * nfs read call.
 * Just call nfs_bioread() to do the work.
 */
int
nfs_read(void *v)
{
	struct vop_read_args *ap = v;
	struct vnode *vp = ap->a_vp;

#ifdef UPC
	if (uvm_pc_enabled(vp))
		return (nfs_read_pages(ap));
#endif
	if (vp->v_type != VREG)
		return (EPERM);
	return (nfs_bioread(vp, ap->a_uio, ap->a_ioflag, ap->a_cred));
}

/*
 * nfs readlink call
 */
int
nfs_readlink(void *v)
{
	struct vop_readlink_args *ap = v;
	struct vnode *vp = ap->a_vp;

	if (vp->v_type != VLNK)
		return (EPERM);
	return (nfs_bioread(vp, ap->a_uio, 0, ap->a_cred));
}

/*
 * Lock an inode.
 */
int
nfs_lock(void *v)
{
	struct vop_lock_args *ap = v;
	struct vnode *vp = ap->a_vp;

	int flags = ap->a_flags & LK_RWFLAGS;

#ifdef UPC
	/* Reads may revalidate the file and replace its cached object pages. */
	if (uvm_pc_enabled(vp) && (flags & LK_TYPE_MASK) == LK_SHARED)
		flags = (flags & ~LK_TYPE_MASK) | LK_EXCLUSIVE;
#endif
	return rrw_enter(&VTONFS(vp)->n_lock, flags);
}

/*
 * Unlock an inode.
 */
int
nfs_unlock(void *v)
{
	struct vop_unlock_args *ap = v;
	struct vnode *vp = ap->a_vp;

	rrw_exit(&VTONFS(vp)->n_lock);
	return 0;
}

/*
 * Check for a locked inode.
 */
int
nfs_islocked(void *v)
{
	struct vop_islocked_args *ap = v;

	return rrw_status(&VTONFS(ap->a_vp)->n_lock);
}

/*
 * Do a readlink rpc.
 * Called by nfs_doio() from below the buffer cache.
 */
int
nfs_readlinkrpc(struct vnode *vp, struct uio *uiop, struct ucred *cred)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0, len, attrflag;

	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_READLINK]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3));
	nfsm_fhtom(&mb, vp, info.nmi_v3);

	info.nmi_procp = curproc;
	info.nmi_cred = cred;
	error = nfs_request(vp, NFSPROC_READLINK, &info);

	if (info.nmi_v3) {
		if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
			goto nfsmout;
	}
	if (!error) {
		if (nfsm_strsiz(&info, &len, NFS_MAXPATHLEN) != 0)
			goto nfsmout;
		if (nfsm_mtouio(&info, uiop, len) != 0)
			goto nfsmout;
	}

	m_freem(info.nmi_mrep);

nfsmout: 
	return (error);
}

/*
 * nfs read rpc call
 * Ditto above
 */
int
nfs_readrpc(struct vnode *vp, struct uio *uiop)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	struct nfsmount *nmp;
	int error = 0, len, retlen, tsiz, eof, attrflag;

	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;

	eof = 0;

	nmp = VFSTONFS(vp->v_mount);
	tsiz = uiop->uio_resid;
	if (uiop->uio_offset + tsiz > 0xffffffff && !info.nmi_v3)
		return (EFBIG);
	while (tsiz > 0) {
		NFSSTAT_INC(rpccnt[NFSPROC_READ]);
		len = (tsiz > nmp->nm_rsize) ? nmp->nm_rsize : tsiz;
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
		    NFSX_UNSIGNED * 3);
		nfsm_fhtom(&mb, vp, info.nmi_v3);
		tl = nfsm_build(&mb, NFSX_UNSIGNED * 3);
		if (info.nmi_v3) {
			txdr_hyper(uiop->uio_offset, tl);
			*(tl + 2) = txdr_unsigned(len);
		} else {
			*tl++ = txdr_unsigned(uiop->uio_offset);
			*tl++ = txdr_unsigned(len);
			*tl = 0;
		}

		info.nmi_procp = curproc;
		info.nmi_cred = VTONFS(vp)->n_rcred;
		error = nfs_request(vp, NFSPROC_READ, &info);
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
				goto nfsmout;
		}
		if (error) {
			m_freem(info.nmi_mrep);
			goto nfsmout;
		}

		if (info.nmi_v3) {
			tl = (uint32_t *)nfsm_dissect(&info, 2 * NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			eof = fxdr_unsigned(int, *(tl + 1));
		} else {
			if (nfsm_loadattr(&info, &vp, NULL) != 0)
				goto nfsmout;
		}

		if (nfsm_strsiz(&info, &retlen, nmp->nm_rsize) != 0)
			goto nfsmout;
		if (nfsm_mtouio(&info, uiop, retlen) != 0)
			goto nfsmout;
		m_freem(info.nmi_mrep);
		tsiz -= retlen;
		if (info.nmi_v3) {
			if (eof || retlen == 0)
				tsiz = 0;
		} else if (retlen < len)
			tsiz = 0;
	}

nfsmout:
	return (error);
}

/*
 * nfs write call
 */
int
nfs_writerpc(struct vnode *vp, struct uio *uiop, int *iomode, int *must_commit)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	int32_t backup;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	int error = 0, len, tsiz, wccflag = NFSV3_WCCRATTR, rlen, commit;
	int committed = NFSV3WRITE_FILESYNC;

	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;
	info.nmi_mrep = NULL;

#ifdef DIAGNOSTIC
	if (uiop->uio_iovcnt != 1)
		panic("nfs: writerpc iovcnt > 1");
#endif
	*must_commit = 0;
	tsiz = uiop->uio_resid;
	if (uiop->uio_offset + tsiz > 0xffffffff && !info.nmi_v3)
		return (EFBIG);
	while (tsiz > 0) {
		NFSSTAT_INC(rpccnt[NFSPROC_WRITE]);
		len = (tsiz > nmp->nm_wsize) ? nmp->nm_wsize : tsiz;
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3)
		    + 5 * NFSX_UNSIGNED + nfsm_rndup(len));
		nfsm_fhtom(&mb, vp, info.nmi_v3);
		if (info.nmi_v3) {
			tl = nfsm_build(&mb, 5 * NFSX_UNSIGNED);
			txdr_hyper(uiop->uio_offset, tl);
			tl += 2;
			*tl++ = txdr_unsigned(len);
			*tl++ = txdr_unsigned(*iomode);
			*tl = txdr_unsigned(len);
		} else {
			u_int32_t x;

			tl = nfsm_build(&mb, 4 * NFSX_UNSIGNED);
			/* Set both "begin" and "current" to non-garbage. */
			x = txdr_unsigned((u_int32_t)uiop->uio_offset);
			*tl++ = x;	/* "begin offset" */
			*tl++ = x;	/* "current offset" */
			x = txdr_unsigned(len);
			*tl++ = x;	/* total to this offset */
			*tl = x;	/* size of this write */

		}
		nfsm_uiotombuf(&mb, uiop, len);

		info.nmi_procp = curproc;
		info.nmi_cred = VTONFS(vp)->n_wcred;
		error = nfs_request(vp, NFSPROC_WRITE, &info);
		if (info.nmi_v3) {
			wccflag = NFSV3_WCCCHK;
			if (nfsm_wcc_data(&info, &vp, &wccflag) != 0)
				goto nfsmout;
		}

		if (error) {
			goto nfsmout;
		}

		if (info.nmi_v3) {
			wccflag = NFSV3_WCCCHK;
			tl = (uint32_t *)nfsm_dissect(&info,
			    2 * NFSX_UNSIGNED + NFSX_V3WRITEVERF);
			if (tl == NULL)
				goto nfsmout;
			rlen = fxdr_unsigned(int, *tl++);
			if (rlen <= 0) {
				error = NFSERR_IO;
				/* info.nmi_mrep free'd after the loop */
				break;
			} else if (rlen < len) {
				backup = len - rlen;
				uiop->uio_iov->iov_base =
				    (char *)uiop->uio_iov->iov_base -
				    backup;
				uiop->uio_iov->iov_len += backup;
				uiop->uio_offset -= backup;
				uiop->uio_resid += backup;
				len = rlen;
			}
			commit = fxdr_unsigned(int, *tl++);

			/*
			 * Return the lowest commitment level
			 * obtained by any of the RPCs.
			 */
			if (committed == NFSV3WRITE_FILESYNC)
				committed = commit;
			else if (committed == NFSV3WRITE_DATASYNC &&
				commit == NFSV3WRITE_UNSTABLE)
				committed = commit;
			if ((nmp->nm_flag & NFSMNT_HASWRITEVERF) == 0) {
				bcopy(tl, nmp->nm_verf,
				    NFSX_V3WRITEVERF);
				nmp->nm_flag |= NFSMNT_HASWRITEVERF;
			} else if (bcmp(tl,
			    nmp->nm_verf, NFSX_V3WRITEVERF)) {
				*must_commit = 1;
				bcopy(tl, nmp->nm_verf,
				    NFSX_V3WRITEVERF);
			}
		} else {
			if (nfsm_loadattr(&info, &vp, NULL) != 0)
				goto nfsmout;
		}
		if (wccflag)
		    VTONFS(vp)->n_mtime = VTONFS(vp)->n_vattr.va_mtime;
		m_freem(info.nmi_mrep);
		info.nmi_mrep = NULL;
		tsiz -= len;
	}
nfsmout:
	m_freem(info.nmi_mrep);
	*iomode = committed;
	if (error)
		uiop->uio_resid = tsiz;
	return (error);
}

static inline int
nfsm_mtofh(struct nfsm_info *infop, struct vnode *dvp, struct vnode **vpp,
    int *flagp)
{
	struct nfsnode *ttnp;
	nfsfh_t *ttfhp;
	int ttfhsize;
	uint32_t *tl;
	int error;
	int flag;

	if (infop->nmi_v3) {
		tl = (uint32_t *)nfsm_dissect(infop, NFSX_UNSIGNED);
		if (tl == NULL)
			return 1;
		flag = fxdr_unsigned(int, *tl);
	} else
		flag = 1;
	if (flag) {
		if ((ttfhp = nfsm_getfh(infop, &ttfhsize, infop->nmi_v3)) ==
		    NULL) {
			return 1;
		}
		error = nfs_nget(dvp->v_mount, ttfhp, ttfhsize, &ttnp);
		if (error != 0) {
			m_freem(infop->nmi_mrep);
			infop->nmi_mrep = NULL;
			*infop->nmi_errorp = error;
			return error;
		}
		*vpp = NFSTOV(ttnp);
	}
	if (infop->nmi_v3) {
		tl = (uint32_t *)nfsm_dissect(infop, NFSX_UNSIGNED);
		if (tl == NULL)
			return 1;
		if (flag)
			flag = fxdr_unsigned(int, *tl);
		else if (fxdr_unsigned(int, *tl)) {
			if (nfsm_adv(infop, NFSX_V3FATTR) != 0)
				return 1;
		}
	}
	if (flag) {
		if (nfsm_loadattr(infop, vpp, NULL) != 0)
			return 1;
	}
	*flagp = flag;
	return 0;
}

/*
 * nfs mknod rpc
 * For NFS v2 this is a kludge. Use a create rpc but with the IFMT bits of the
 * mode set to specify the file type and the size field for rdev.
 */
int
nfs_mknodrpc(struct vnode *dvp, struct vnode **vpp, struct componentname *cnp,
    struct vattr *vap)
{
	struct nfsv2_sattr *sp;
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	struct vnode *newvp = NULL;
	struct nfsnode *np = NULL;
	int error = 0, wccflag = NFSV3_WCCRATTR, gotvp = 0;
	u_int32_t rdev;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	if (vap->va_type == VCHR || vap->va_type == VBLK)
		rdev = txdr_unsigned(vap->va_rdev);
	else if (vap->va_type == VFIFO || vap->va_type == VSOCK)
		rdev = nfs_xdrneg1;
	else {
		VOP_ABORTOP(dvp, cnp);
		return (EOPNOTSUPP);
	}
	NFSSTAT_INC(rpccnt[NFSPROC_MKNOD]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    4 * NFSX_UNSIGNED + nfsm_rndup(cnp->cn_namelen) +
	    NFSX_SATTR(info.nmi_v3));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, cnp->cn_namelen,
	    NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	if (info.nmi_v3) {
		tl = nfsm_build(&mb, NFSX_UNSIGNED);
		*tl++ = vtonfsv3_type(vap->va_type);
		nfsm_v3attrbuild(&mb, vap, 0);
		if (vap->va_type == VCHR || vap->va_type == VBLK) {
			tl = nfsm_build(&mb, 2 * NFSX_UNSIGNED);
			*tl++ = txdr_unsigned(major(vap->va_rdev));
			*tl = txdr_unsigned(minor(vap->va_rdev));
		}
	} else {
		sp = nfsm_build(&mb, NFSX_V2SATTR);
		sp->sa_mode = vtonfsv2_mode(vap->va_type, vap->va_mode);
		sp->sa_uid = nfs_xdrneg1;
		sp->sa_gid = nfs_xdrneg1;
		sp->sa_size = rdev;
		txdr_nfsv2time(&vap->va_atime, &sp->sa_atime);
		txdr_nfsv2time(&vap->va_mtime, &sp->sa_mtime);
	}

	KASSERT(cnp->cn_proc == curproc);
	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp, NFSPROC_MKNOD, &info);
	if (!error) {
		if (nfsm_mtofh(&info, dvp, &newvp, &gotvp) != 0)
			goto nfsmout;
		if (!gotvp) {
			error = nfs_lookitup(dvp, cnp->cn_nameptr,
			    cnp->cn_namelen, cnp->cn_cred, cnp->cn_proc, &np);
			if (!error)
				newvp = NFSTOV(np);
		}
	}
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	if (error) {
		if (newvp)
			vput(newvp);
	} else {
		if (cnp->cn_flags & MAKEENTRY)
			nfs_cache_enter(dvp, newvp, cnp);
		*vpp = newvp;
	}
	pool_put(&namei_pool, cnp->cn_pnbuf);
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));
	return (error);
}

/*
 * nfs mknod vop
 * just call nfs_mknodrpc() to do the work.
 */
int
nfs_mknod(void *v)
{
	struct vop_mknod_args *ap = v;
	struct vnode *newvp;
	int error;

	error = nfs_mknodrpc(ap->a_dvp, &newvp, ap->a_cnp, ap->a_vap);
	if (!error)
		vput(newvp);

	VN_KNOTE(ap->a_dvp, NOTE_WRITE);

	return (error);
}

int
nfs_create(void *v)
{
	struct vop_create_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vattr *vap = ap->a_vap;
	struct componentname *cnp = ap->a_cnp;
	struct nfsv2_sattr *sp;
	struct nfsm_info	info;
	struct mbuf *mb;
	struct timespec ts;
	u_int32_t *tl;
	struct nfsnode *np = NULL;
	struct vnode *newvp = NULL;
	int error = 0, wccflag = NFSV3_WCCRATTR, gotvp = 0, fmode = 0;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	/*
	 * Oops, not for me..
	 */
	if (vap->va_type == VSOCK)
		return (nfs_mknodrpc(dvp, ap->a_vpp, cnp, vap));

	if (vap->va_vaflags & VA_EXCLUSIVE)
		fmode |= O_EXCL;

again:
	NFSSTAT_INC(rpccnt[NFSPROC_CREATE]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    2 * NFSX_UNSIGNED + nfsm_rndup(cnp->cn_namelen) +
	    NFSX_SATTR(info.nmi_v3));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, cnp->cn_namelen,
	    NFS_MAXNAMLEN) != 0)
		goto nfsmout;
	if (info.nmi_v3) {
		tl = nfsm_build(&mb, NFSX_UNSIGNED);
		if (fmode & O_EXCL) {
			*tl = txdr_unsigned(NFSV3CREATE_EXCLUSIVE);
			tl = nfsm_build(&mb, NFSX_V3CREATEVERF);
			arc4random_buf(tl, sizeof(*tl) * 2);
		} else {
			*tl = txdr_unsigned(NFSV3CREATE_UNCHECKED);
			nfsm_v3attrbuild(&mb, vap, 0);
		}
	} else {
		sp = nfsm_build(&mb, NFSX_V2SATTR);
		sp->sa_mode = vtonfsv2_mode(vap->va_type, vap->va_mode);
		sp->sa_uid = nfs_xdrneg1;
		sp->sa_gid = nfs_xdrneg1;
		sp->sa_size = 0;
		txdr_nfsv2time(&vap->va_atime, &sp->sa_atime);
		txdr_nfsv2time(&vap->va_mtime, &sp->sa_mtime);
	}

	KASSERT(cnp->cn_proc == curproc);
	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp, NFSPROC_CREATE, &info);
	if (!error) {
		if (nfsm_mtofh(&info, dvp, &newvp, &gotvp) != 0)
			goto nfsmout;
		if (!gotvp) {
			error = nfs_lookitup(dvp, cnp->cn_nameptr,
			    cnp->cn_namelen, cnp->cn_cred, cnp->cn_proc, &np);
			if (!error)
				newvp = NFSTOV(np);
		}
	}
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	if (error) {
		if (newvp) {
			vput(newvp);
			newvp = NULL;
		}
		if (info.nmi_v3 && (fmode & O_EXCL) && error == NFSERR_NOTSUPP) {
			fmode &= ~O_EXCL;
			goto again;
		}
	} else if (info.nmi_v3 && (fmode & O_EXCL)) {
		getnanotime(&ts);
		if (vap->va_atime.tv_nsec == VNOVAL)
			vap->va_atime = ts;
		if (vap->va_mtime.tv_nsec == VNOVAL)
			vap->va_mtime = ts;
		error = nfs_setattrrpc(newvp, vap, cnp->cn_cred, cnp->cn_proc);
	}
	if (!error) {
		if (cnp->cn_flags & MAKEENTRY)
			nfs_cache_enter(dvp, newvp, cnp);
		*ap->a_vpp = newvp;
	}
	pool_put(&namei_pool, cnp->cn_pnbuf);
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));
	VN_KNOTE(ap->a_dvp, NOTE_WRITE);
	return (error);
}

/*
 * nfs file remove call
 * To try and make nfs semantics closer to ufs semantics, a file that has
 * other processes using the vnode is renamed instead of removed and then
 * removed later on the last close.
 * - If v_usecount > 1
 *	  If a rename is not already in the works
 *	     call nfs_sillyrename() to set it up
 *     else
 *	  do the remove rpc
 */
int
nfs_remove(void *v)
{
	struct vop_remove_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct nfsnode *np = VTONFS(vp);
	int error = 0;
	struct vattr vattr;

#ifdef DIAGNOSTIC
	if ((cnp->cn_flags & HASBUF) == 0)
		panic("nfs_remove: no name");
	if (vp->v_usecount < 1)
		panic("nfs_remove: bad v_usecount");
#endif
	if (vp->v_type == VDIR)
		error = EPERM;
	else if (vp->v_usecount == 1 || (np->n_sillyrename &&
	    VOP_GETATTR(vp, &vattr, cnp->cn_cred, cnp->cn_proc) == 0 &&
	    vattr.va_nlink > 1)) {
		/*
		 * Purge the name cache so that the chance of a lookup for
		 * the name succeeding while the remove is in progress is
		 * minimized. Without node locking it can still happen, such
		 * that an I/O op returns ESTALE, but since you get this if
		 * another host removes the file..
		 */
		cache_purge(vp);
		/*
		 * throw away biocache buffers, mainly to avoid
		 * unnecessary delayed writes later.
		 */
		error = nfs_vinvalbuf(vp, 0, cnp->cn_cred, cnp->cn_proc);
		/* Do the rpc */
#ifdef UPC
		if (error == 0 || (!uvm_pc_enabled(vp) && error != EINTR))
#else
		if (error != EINTR)
#endif
			error = nfs_removerpc(dvp, cnp->cn_nameptr,
				cnp->cn_namelen, cnp->cn_cred, cnp->cn_proc);
		/*
		 * Kludge City: If the first reply to the remove rpc is lost..
		 *   the reply to the retransmitted request will be ENOENT
		 *   since the file was in fact removed
		 *   Therefore, we cheat and return success.
		 */
		if (error == ENOENT)
			error = 0;
	} else if (!np->n_sillyrename)
		error = nfs_sillyrename(dvp, vp, cnp);
	pool_put(&namei_pool, cnp->cn_pnbuf);
	NFS_INVALIDATE_ATTRCACHE(np);
	VN_KNOTE(vp, NOTE_DELETE);
	VN_KNOTE(dvp, NOTE_WRITE);
	return (error);
}

/*
 * nfs file remove rpc called from nfs_inactive
 */
int
nfs_removeit(struct sillyrename *sp)
{
	KASSERT(VOP_ISLOCKED(sp->s_dvp));
	/*
	 * Make sure that the directory vnode is still valid.
	 *
	 * NFS can potentially try to nuke a silly *after* the directory
	 * has already been pushed out on a forced unmount. Since the silly
	 * is going to go away anyway, this is fine.
	 */
	if (sp->s_dvp->v_type == VBAD)
		return (0);
	return (nfs_removerpc(sp->s_dvp, sp->s_name, sp->s_namlen, sp->s_cred,
		NULL));
}

/*
 * Nfs remove rpc, called from nfs_remove() and nfs_removeit().
 */
int
nfs_removerpc(struct vnode *dvp, char *name, int namelen, struct ucred *cred,
    struct proc *proc)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0, wccflag = NFSV3_WCCRATTR;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_REMOVE]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	     NFSX_UNSIGNED + nfsm_rndup(namelen));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, name, namelen, NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = proc;
	info.nmi_cred = cred;
	error = nfs_request(dvp, NFSPROC_REMOVE, &info);
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));
	return (error);
}

/*
 * nfs file rename call
 */
int
nfs_rename(void *v)
{
	struct vop_rename_args	*ap = v;
	struct vnode *fvp = ap->a_fvp;
	struct vnode *tvp = ap->a_tvp;
	struct vnode *fdvp = ap->a_fdvp;
	struct vnode *tdvp = ap->a_tdvp;
	struct componentname *tcnp = ap->a_tcnp;
	struct componentname *fcnp = ap->a_fcnp;
	int error;

#ifdef DIAGNOSTIC
	if ((tcnp->cn_flags & HASBUF) == 0 ||
	    (fcnp->cn_flags & HASBUF) == 0)
		panic("nfs_rename: no name");
#endif
	/* Check for cross-device rename */
	if ((fvp->v_mount != tdvp->v_mount) ||
	    (tvp && (fvp->v_mount != tvp->v_mount))) {
		error = EXDEV;
		goto out;
	}

	/*
	 * If the tvp exists and is in use, sillyrename it before doing the
	 * rename of the new file over it.
	 */
	if (tvp && tvp->v_usecount > 1 && !VTONFS(tvp)->n_sillyrename &&
	    tvp->v_type != VDIR && !nfs_sillyrename(tdvp, tvp, tcnp)) {
		VN_KNOTE(tvp, NOTE_DELETE);
		vput(tvp);
		tvp = NULL;
	}

	error = nfs_renamerpc(fdvp, fcnp->cn_nameptr, fcnp->cn_namelen,
		tdvp, tcnp->cn_nameptr, tcnp->cn_namelen, tcnp->cn_cred,
		tcnp->cn_proc);

	VN_KNOTE(fdvp, NOTE_WRITE);
	VN_KNOTE(tdvp, NOTE_WRITE);

	if (fvp->v_type == VDIR) {
		if (tvp != NULL && tvp->v_type == VDIR)
			cache_purge(tdvp);
		cache_purge(fdvp);
	}
out:
	if (tdvp == tvp)
		vrele(tdvp);
	else
		vput(tdvp);
	if (tvp)
		vput(tvp);
	vrele(fdvp);
	vrele(fvp);
	/*
	 * Kludge: Map ENOENT => 0 assuming that it is a reply to a retry.
	 */
	if (error == ENOENT)
		error = 0;
	return (error);
}

/*
 * nfs file rename rpc called from nfs_remove() above
 */
int
nfs_renameit(struct vnode *sdvp, struct componentname *scnp,
    struct sillyrename *sp)
{
	return (nfs_renamerpc(sdvp, scnp->cn_nameptr, scnp->cn_namelen,
		sdvp, sp->s_name, sp->s_namlen, scnp->cn_cred, curproc));
}

/*
 * Do an nfs rename rpc. Called from nfs_rename() and nfs_renameit().
 */
int
nfs_renamerpc(struct vnode *fdvp, char *fnameptr, int fnamelen,
    struct vnode *tdvp, char *tnameptr, int tnamelen, struct ucred *cred,
    struct proc *proc)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0, fwccflag = NFSV3_WCCRATTR, twccflag = NFSV3_WCCRATTR;

	info.nmi_v3 = NFS_ISV3(fdvp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_RENAME]);
	mb = info.nmi_mreq = nfsm_reqhead((NFSX_FH(info.nmi_v3) +
	    NFSX_UNSIGNED) * 2 + nfsm_rndup(fnamelen) + nfsm_rndup(tnamelen));
	nfsm_fhtom(&mb, fdvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, fnameptr, fnamelen, NFS_MAXNAMLEN) != 0)
		goto nfsmout;
	nfsm_fhtom(&mb, tdvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, tnameptr, tnamelen, NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = proc;
	info.nmi_cred = cred;
	error = nfs_request(fdvp, NFSPROC_RENAME, &info);
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &fdvp, &fwccflag) != 0)
			goto nfsmout;
		if (nfsm_wcc_data(&info, &tdvp, &twccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	VTONFS(fdvp)->n_flag |= NMODIFIED;
	VTONFS(tdvp)->n_flag |= NMODIFIED;
	if (!fwccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(fdvp));
	if (!twccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(tdvp));
	return (error);
}

/*
 * nfs hard link create call
 */
int
nfs_link(void *v)
{
	struct vop_link_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0, wccflag = NFSV3_WCCRATTR, attrflag = 0;

	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;

	error = vn_lock(vp, LK_EXCLUSIVE);
	if (error != 0) {
		VOP_ABORTOP(dvp, cnp);
		vput(dvp);
		return (error);
	}

	/*
	 * Push all writes to the server, so that the attribute cache
	 * doesn't get "out of sync" with the server.
	 * XXX There should be a better way!
	 */
	VOP_FSYNC(vp, cnp->cn_cred, MNT_WAIT, cnp->cn_proc);

	NFSSTAT_INC(rpccnt[NFSPROC_LINK]);
	mb = info.nmi_mreq = nfsm_reqhead(2 * NFSX_FH(info.nmi_v3) +
	    NFSX_UNSIGNED + nfsm_rndup(cnp->cn_namelen));
	nfsm_fhtom(&mb, vp, info.nmi_v3);
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, cnp->cn_namelen,
	    NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(vp, NFSPROC_LINK, &info);
	if (info.nmi_v3) {
		if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
			goto nfsmout;
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);
nfsmout: 
	pool_put(&namei_pool, cnp->cn_pnbuf);
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!attrflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(vp));
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));

	VN_KNOTE(vp, NOTE_LINK);
	VN_KNOTE(dvp, NOTE_WRITE);
	VOP_UNLOCK(vp);
	vput(dvp);
	return (error);
}

/*
 * nfs symbolic link create call
 */
int
nfs_symlink(void *v)
{
	struct vop_symlink_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vattr *vap = ap->a_vap;
	struct componentname *cnp = ap->a_cnp;
	struct nfsv2_sattr *sp;
	struct nfsm_info	info;
	struct mbuf *mb;
	int slen, error = 0, wccflag = NFSV3_WCCRATTR, gotvp;
	struct vnode *newvp = NULL;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_SYMLINK]);
	slen = strlen(ap->a_target);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    2 * NFSX_UNSIGNED + nfsm_rndup(cnp->cn_namelen) + nfsm_rndup(slen) +
	    NFSX_SATTR(info.nmi_v3));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, cnp->cn_namelen,
	    NFS_MAXNAMLEN) != 0)
		goto nfsmout;
	if (info.nmi_v3)
		nfsm_v3attrbuild(&mb, vap, 0);
	if (nfsm_strtom(&info, &mb, ap->a_target, slen, NFS_MAXPATHLEN) != 0)
		goto nfsmout;
	if (!info.nmi_v3) {
		sp = nfsm_build(&mb, NFSX_V2SATTR);
		sp->sa_mode = vtonfsv2_mode(VLNK, vap->va_mode);
		sp->sa_uid = nfs_xdrneg1;
		sp->sa_gid = nfs_xdrneg1;
		sp->sa_size = nfs_xdrneg1;
		txdr_nfsv2time(&vap->va_atime, &sp->sa_atime);
		txdr_nfsv2time(&vap->va_mtime, &sp->sa_mtime);
	}

	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp, NFSPROC_SYMLINK, &info);
	if (info.nmi_v3) {
		if (!error) {
			if (nfsm_mtofh(&info, dvp, &newvp, &gotvp) != 0)
				goto nfsmout;
		}
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	if (newvp)
		vput(newvp);
	pool_put(&namei_pool, cnp->cn_pnbuf);
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));
	VN_KNOTE(dvp, NOTE_WRITE);
	vput(dvp);
	return (error);
}

/*
 * nfs make dir call
 */
int
nfs_mkdir(void *v)
{
	struct vop_mkdir_args *ap = v;
	struct vnode *dvp = ap->a_dvp;
	struct vattr *vap = ap->a_vap;
	struct componentname *cnp = ap->a_cnp;
	struct nfsv2_sattr *sp;
	struct nfsm_info	info;
	struct mbuf *mb;
	int len;
	struct nfsnode *np = NULL;
	struct vnode *newvp = NULL;
	int error = 0, wccflag = NFSV3_WCCRATTR;
	int gotvp = 0;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	len = cnp->cn_namelen;
	NFSSTAT_INC(rpccnt[NFSPROC_MKDIR]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    NFSX_UNSIGNED + nfsm_rndup(len) + NFSX_SATTR(info.nmi_v3));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, len, NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	if (info.nmi_v3) {
		nfsm_v3attrbuild(&mb, vap, 0);
	} else {
		sp = nfsm_build(&mb, NFSX_V2SATTR);
		sp->sa_mode = vtonfsv2_mode(VDIR, vap->va_mode);
		sp->sa_uid = nfs_xdrneg1;
		sp->sa_gid = nfs_xdrneg1;
		sp->sa_size = nfs_xdrneg1;
		txdr_nfsv2time(&vap->va_atime, &sp->sa_atime);
		txdr_nfsv2time(&vap->va_mtime, &sp->sa_mtime);
	}

	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp, NFSPROC_MKDIR, &info);
	if (!error) {
		if (nfsm_mtofh(&info, dvp, &newvp, &gotvp) != 0)
			goto nfsmout;
	}
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));

	if (error == 0 && newvp == NULL) {
		error = nfs_lookitup(dvp, cnp->cn_nameptr, len, cnp->cn_cred,
			cnp->cn_proc, &np);
		if (!error) {
			newvp = NFSTOV(np);
			if (newvp->v_type != VDIR)
				error = EEXIST;
		}
	}
	if (error) {
		if (newvp)
			vput(newvp);
	} else {
		VN_KNOTE(dvp, NOTE_WRITE|NOTE_LINK);
		if (cnp->cn_flags & MAKEENTRY)
			nfs_cache_enter(dvp, newvp, cnp);
		*ap->a_vpp = newvp;
	}
	pool_put(&namei_pool, cnp->cn_pnbuf);
	vput(dvp);
	return (error);
}

/*
 * nfs remove directory call
 */
int
nfs_rmdir(void *v)
{
	struct vop_rmdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vnode *dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct nfsm_info	info;
	struct mbuf *mb;
	int error = 0, wccflag = NFSV3_WCCRATTR;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_RMDIR]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    NFSX_UNSIGNED + nfsm_rndup(cnp->cn_namelen));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, cnp->cn_nameptr, cnp->cn_namelen,
	    NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = cnp->cn_proc;
	info.nmi_cred = cnp->cn_cred;
	error = nfs_request(dvp,  NFSPROC_RMDIR, &info);
	if (info.nmi_v3) {
		if (nfsm_wcc_data(&info, &dvp, &wccflag) != 0)
			goto nfsmout;
	}
	m_freem(info.nmi_mrep);

nfsmout: 
	pool_put(&namei_pool, cnp->cn_pnbuf);
	VTONFS(dvp)->n_flag |= NMODIFIED;
	if (!wccflag)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(dvp));

	VN_KNOTE(dvp, NOTE_WRITE|NOTE_LINK);
	VN_KNOTE(vp, NOTE_DELETE);

	cache_purge(vp);
	vput(vp);
	vput(dvp);
	/*
	 * Kludge: Map ENOENT => 0 assuming that you have a reply to a retry.
	 */
	if (error == ENOENT)
		error = 0;
	return (error);
}

/*
 * The readdir logic below has a big design bug. It stores the NFS cookie in 
 * the returned uio->uio_offset but does not store the verifier (it cannot).
 * Instead, the code stores the verifier in the nfsnode and applies that
 * verifies to all cookies, no matter what verifier was originally with
 * the cookie.
 *
 * From a practical standpoint, this is not a problem since almost all
 * NFS servers do not change the validity of cookies across deletes
 * and inserts.
 */

struct nfs_dirent {
	u_int32_t cookie[2];
	struct dirent dirent;
};

#define	NFS_DIRHDSIZ	(sizeof (struct nfs_dirent) - (MAXNAMLEN + 1))
#define NFS_DIRENT_OVERHEAD  offsetof(struct nfs_dirent, dirent)

/*
 * nfs readdir call
 */
int
nfs_readdir(void *v)
{
	struct vop_readdir_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct uio *uio = ap->a_uio;
	int tresid, error = 0;
	struct vattr vattr;
	int cnt;
	u_int64_t  newoff = uio->uio_offset;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct uio readdir_uio;
	struct iovec readdir_iovec;
	struct proc * p = uio->uio_procp;
	int done = 0, eof = 0;
	struct ucred *cred = ap->a_cred;
	void *data;

	if (vp->v_type != VDIR)
		return (EPERM);
	/*
	 * First, check for hit on the EOF offset cache
	 */
	if (np->n_direofoffset != 0 && 
	    uio->uio_offset == np->n_direofoffset) {
		if (VOP_GETATTR(vp, &vattr, ap->a_cred, uio->uio_procp) == 0 &&
		    timespeccmp(&np->n_mtime, &vattr.va_mtime, ==)) {
			NFSSTAT_INC(direofcache_hits);
			*ap->a_eofflag = 1;
			return (0);
		}
	}

	if (uio->uio_resid < NFS_FABLKSIZE)
		return (EINVAL);

	tresid = uio->uio_resid;

	if (uio->uio_rw != UIO_READ)
		return (EINVAL);

	if ((nmp->nm_flag & (NFSMNT_NFSV3 | NFSMNT_GOTFSINFO)) == NFSMNT_NFSV3)
		(void)nfs_fsinfo(nmp, vp, cred, p);

	cnt = 5;

	/* M_ZERO to avoid leaking kernel data in dirent padding */
	data = malloc(NFS_DIRBLKSIZ, M_TEMP, M_WAITOK|M_ZERO);
	do {
		struct nfs_dirent *ndp = data;

		readdir_iovec.iov_len = NFS_DIRBLKSIZ;
		readdir_iovec.iov_base = data;
		readdir_uio.uio_offset = newoff;
		readdir_uio.uio_iov = &readdir_iovec;
		readdir_uio.uio_iovcnt = 1;
		readdir_uio.uio_segflg = UIO_SYSSPACE;
		readdir_uio.uio_rw = UIO_READ;
		readdir_uio.uio_resid = NFS_DIRBLKSIZ;
		readdir_uio.uio_procp = curproc;

		if (nmp->nm_flag & NFSMNT_RDIRPLUS) {
			error = nfs_readdirplusrpc(vp, &readdir_uio, cred,
			    &eof, p);
			if (error == NFSERR_NOTSUPP)
				nmp->nm_flag &= ~NFSMNT_RDIRPLUS;
		}
		if ((nmp->nm_flag & NFSMNT_RDIRPLUS) == 0)
			error = nfs_readdirrpc(vp, &readdir_uio, cred, &eof);

		if (error == NFSERR_BAD_COOKIE)
			error = EINVAL;

		while (error == 0 &&
		    ndp < (struct nfs_dirent *)readdir_iovec.iov_base) {
			struct dirent *dp = &ndp->dirent;
			int reclen = dp->d_reclen;

			dp->d_reclen -= NFS_DIRENT_OVERHEAD;
			dp->d_off = fxdr_hyper(&ndp->cookie[0]);

			if (memchr(dp->d_name, '/', dp->d_namlen) != NULL) {
				error = EBADRPC;
				break;
			}

			if (uio->uio_resid < dp->d_reclen) {
				eof = 0;
				done = 1;
				break;
			}

			if ((error = uiomove(dp, dp->d_reclen, uio)))
				break;

			newoff = fxdr_hyper(&ndp->cookie[0]);

			ndp = (struct nfs_dirent *)((u_int8_t *)ndp + reclen);
		}
	} while (!error && !done && !eof && cnt--);

	free(data, M_TEMP, NFS_DIRBLKSIZ);
	data = NULL;

	uio->uio_offset = newoff;

	if (!error && (eof || uio->uio_resid == tresid)) {
		NFSSTAT_INC(direofcache_misses);
		*ap->a_eofflag = 1;
		return (0);
	}

	*ap->a_eofflag = 0;
	return (error);
}

/*
 * The function below stuff the cookies in after the name
 */

/*
 * Readdir rpc call.
 */
int
nfs_readdirrpc(struct vnode *vp, struct uio *uiop, struct ucred *cred,
    int *end_of_directory)
{
	int len, left;
	struct nfs_dirent *ndp = NULL;
	struct dirent *dp = NULL;
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	caddr_t cp;
	nfsuint64 cookie;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct nfsnode *dnp = VTONFS(vp);
	u_quad_t fileno;
	int error = 0, tlen, more_dirs = 1, blksiz = 0, bigenough = 1;
	int attrflag;

	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;

#ifdef DIAGNOSTIC
	if (uiop->uio_iovcnt != 1 ||
		(uiop->uio_resid & (NFS_DIRBLKSIZ - 1)))
		panic("nfs readdirrpc bad uio");
#endif

	txdr_hyper(uiop->uio_offset, &cookie.nfsuquad[0]);

	/*
	 * Loop around doing readdir rpc's of size nm_readdirsize
	 * truncated to a multiple of NFS_READDIRBLKSIZ.
	 * The stopping criteria is EOF or buffer full.
	 */
	while (more_dirs && bigenough) {
		NFSSTAT_INC(rpccnt[NFSPROC_READDIR]);
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3)
		    + NFSX_READDIR(info.nmi_v3));
		nfsm_fhtom(&mb, vp, info.nmi_v3);
		if (info.nmi_v3) {
			tl = nfsm_build(&mb, 5 * NFSX_UNSIGNED);
			*tl++ = cookie.nfsuquad[0];
			*tl++ = cookie.nfsuquad[1];
			if (cookie.nfsuquad[0] == 0 &&
			    cookie.nfsuquad[1] == 0) {
				*tl++ = 0;
				*tl++ = 0;
			} else {
				*tl++ = dnp->n_cookieverf.nfsuquad[0];
				*tl++ = dnp->n_cookieverf.nfsuquad[1];
			}
		} else {
			tl = nfsm_build(&mb, 2 * NFSX_UNSIGNED);
			*tl++ = cookie.nfsuquad[1];
		}
		*tl = txdr_unsigned(nmp->nm_readdirsize);

		info.nmi_procp = uiop->uio_procp;
		info.nmi_cred = cred;
		error = nfs_request(vp, NFSPROC_READDIR, &info);
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
				goto nfsmout;
		}

		if (error) {
			m_freem(info.nmi_mrep);
			goto nfsmout;
		}

		if (info.nmi_v3) {
			tl = (uint32_t *)nfsm_dissect(&info, 2 * NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			dnp->n_cookieverf.nfsuquad[0] = *tl++;
			dnp->n_cookieverf.nfsuquad[1] = *tl;
		}

		tl = (uint32_t *)nfsm_dissect(&info, NFSX_UNSIGNED);
		if (tl == NULL)
			goto nfsmout;
		more_dirs = fxdr_unsigned(int, *tl);

		/* loop thru the dir entries, doctoring them to dirent form */
		while (more_dirs && bigenough) {
			if (info.nmi_v3) {
				tl = (uint32_t *)nfsm_dissect(&info,
				    3 * NFSX_UNSIGNED);
				if (tl == NULL)
					goto nfsmout;
				fileno = fxdr_hyper(tl);
				len = fxdr_unsigned(int, *(tl + 2));
			} else {
				tl = (uint32_t *)nfsm_dissect(&info,
				    2 * NFSX_UNSIGNED);
				if (tl == NULL)
					goto nfsmout;
				fileno = fxdr_unsigned(u_quad_t, *tl++);
				len = fxdr_unsigned(int, *tl);
			}
			if (len <= 0 || len > NFS_MAXNAMLEN) {
				error = EBADRPC;
				m_freem(info.nmi_mrep);
				goto nfsmout;
			}
			tlen = DIRENT_RECSIZE(len) + NFS_DIRENT_OVERHEAD;
			left = NFS_READDIRBLKSIZ - blksiz;
			if (tlen > left) {
				dp->d_reclen += left;
				uiop->uio_iov->iov_base += left;
				uiop->uio_iov->iov_len -= left;
				uiop->uio_resid -= left;
				blksiz = 0;
			}
			if (tlen > uiop->uio_resid)
				bigenough = 0;
			if (bigenough) {
				ndp = (struct nfs_dirent *)
				    uiop->uio_iov->iov_base;
				dp = &ndp->dirent;
				dp->d_fileno = fileno;
				dp->d_namlen = len;
				dp->d_reclen = tlen;
				dp->d_type = DT_UNKNOWN;
				blksiz += tlen;
				if (blksiz == NFS_READDIRBLKSIZ)
					blksiz = 0;
				uiop->uio_resid -= NFS_DIRHDSIZ;
				uiop->uio_iov->iov_base =
				    (char *)uiop->uio_iov->iov_base +
				    NFS_DIRHDSIZ;
				uiop->uio_iov->iov_len -= NFS_DIRHDSIZ;
				if (nfsm_mtouio(&info, uiop, len) != 0)
					goto nfsmout;
				cp = uiop->uio_iov->iov_base;
				tlen -= NFS_DIRHDSIZ + len;
				*cp = '\0';	/* null terminate */
				uiop->uio_iov->iov_base += tlen;
				uiop->uio_iov->iov_len -= tlen;
				uiop->uio_resid -= tlen;
			} else {
				if (nfsm_adv(&info, nfsm_rndup(len)) != 0)
					goto nfsmout;
			}
			if (info.nmi_v3) {
				tl = (uint32_t *)nfsm_dissect(&info,
				    3 * NFSX_UNSIGNED);
			} else {
				tl = (uint32_t *)nfsm_dissect(&info,
				    2 * NFSX_UNSIGNED);
			}
			if (tl == NULL)
				goto nfsmout;
			if (bigenough) {
				if (info.nmi_v3) {
					ndp->cookie[0] = cookie.nfsuquad[0] =
					    *tl++;
				} else
					ndp->cookie[0] = 0;

				ndp->cookie[1] = cookie.nfsuquad[1] = *tl++;
			} else if (info.nmi_v3)
				tl += 2;
			else
				tl++;
			more_dirs = fxdr_unsigned(int, *tl);
		}
		/*
		 * If at end of rpc data, get the eof boolean
		 */
		if (!more_dirs) {
			tl = (uint32_t *)nfsm_dissect(&info, NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			more_dirs = (fxdr_unsigned(int, *tl) == 0);
		}
		m_freem(info.nmi_mrep);
	}
	/*
	 * Fill last record, iff any, out to a multiple of NFS_READDIRBLKSIZ
	 * by increasing d_reclen for the last record.
	 */
	if (blksiz > 0) {
		left = NFS_READDIRBLKSIZ - blksiz;
		dp->d_reclen += left;
		uiop->uio_iov->iov_base = (char *)uiop->uio_iov->iov_base +
		    left;
		uiop->uio_iov->iov_len -= left;
		uiop->uio_resid -= left;
	}

	/*
	 * We are now either at the end of the directory or have filled the
	 * block.
	 */
	if (bigenough) {
		dnp->n_direofoffset = fxdr_hyper(&cookie.nfsuquad[0]);
		if (end_of_directory) *end_of_directory = 1;
	} else {
		if (uiop->uio_resid > 0)
			printf("EEK! readdirrpc resid > 0\n");
	}

nfsmout:
	return (error);
}

/*
 * NFS V3 readdir plus RPC. Used in place of nfs_readdirrpc().
 */
int
nfs_readdirplusrpc(struct vnode *vp, struct uio *uiop, struct ucred *cred,
    int *end_of_directory, struct proc *p)
{
	int len, left;
	struct nfs_dirent *ndirp = NULL;
	struct dirent *dp = NULL;
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	caddr_t cp;
	struct vnode *newvp;
	caddr_t dpossav1, dpossav2;
	struct mbuf *mdsav1, *mdsav2;
	struct nameidata nami, *ndp = &nami;
	struct componentname *cnp = &ndp->ni_cnd;
	nfsuint64 cookie;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct nfsnode *dnp = VTONFS(vp), *np;
	nfsfh_t *fhp;
	u_quad_t fileno;
	int error = 0, tlen, more_dirs = 1, blksiz = 0, doit, bigenough = 1, i;
	int attrflag, fhsize;

#ifdef DIAGNOSTIC
	if (uiop->uio_iovcnt != 1 ||
		(uiop->uio_resid & (NFS_DIRBLKSIZ - 1)))
		panic("nfs readdirplusrpc bad uio");
#endif
	NDINIT(ndp, 0, 0, UIO_SYSSPACE, NULL, p);
	ndp->ni_dvp = vp;
	newvp = NULL;

	txdr_hyper(uiop->uio_offset, &cookie.nfsuquad[0]);

	/*
	 * Loop around doing readdir rpc's of size nm_readdirsize
	 * truncated to a multiple of NFS_READDIRBLKSIZ.
	 * The stopping criteria is EOF or buffer full.
	 */
	while (more_dirs && bigenough) {
		NFSSTAT_INC(rpccnt[NFSPROC_READDIRPLUS]);
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(1) + 6 * NFSX_UNSIGNED);
		nfsm_fhtom(&mb, vp, 1);
		tl = nfsm_build(&mb, 6 * NFSX_UNSIGNED);
		*tl++ = cookie.nfsuquad[0];
		*tl++ = cookie.nfsuquad[1];
		if (cookie.nfsuquad[0] == 0 &&
		    cookie.nfsuquad[1] == 0) {
			*tl++ = 0;
			*tl++ = 0;
		} else {
			*tl++ = dnp->n_cookieverf.nfsuquad[0];
			*tl++ = dnp->n_cookieverf.nfsuquad[1];
		}
		*tl++ = txdr_unsigned(nmp->nm_readdirsize);
		*tl = txdr_unsigned(nmp->nm_rsize);

		info.nmi_procp = uiop->uio_procp;
		info.nmi_cred = cred;
		info.nmi_errorp = &error;
		error = nfs_request(vp, NFSPROC_READDIRPLUS, &info);
		if (nfsm_postop_attr(&info, &vp, &attrflag) != 0)
			goto nfsmout;
		if (error) {
			m_freem(info.nmi_mrep);
			goto nfsmout;
		}

		tl = (uint32_t *)nfsm_dissect(&info, 3 * NFSX_UNSIGNED);
		if (tl == NULL)
			goto nfsmout;
		dnp->n_cookieverf.nfsuquad[0] = *tl++;
		dnp->n_cookieverf.nfsuquad[1] = *tl++;
		more_dirs = fxdr_unsigned(int, *tl);

		/* loop thru the dir entries, doctoring them to 4bsd form */
		while (more_dirs && bigenough) {
			tl = (uint32_t *)nfsm_dissect(&info, 3 * NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			fileno = fxdr_hyper(tl);
			len = fxdr_unsigned(int, *(tl + 2));
			if (len <= 0 || len > NFS_MAXNAMLEN) {
				error = EBADRPC;
				m_freem(info.nmi_mrep);
				goto nfsmout;
			}
			tlen = DIRENT_RECSIZE(len) + NFS_DIRENT_OVERHEAD;
			left = NFS_READDIRBLKSIZ - blksiz;
			if (tlen > left) {
				dp->d_reclen += left;
				uiop->uio_iov->iov_base =
				    (char *)uiop->uio_iov->iov_base + left;
				uiop->uio_iov->iov_len -= left;
				uiop->uio_resid -= left;
				blksiz = 0;
			}
			if (tlen > uiop->uio_resid)
				bigenough = 0;
			if (bigenough) {
				ndirp = (struct nfs_dirent *)
				    uiop->uio_iov->iov_base;
				dp = &ndirp->dirent;
				dp->d_fileno = fileno;
				dp->d_namlen = len;
				dp->d_reclen = tlen;
				dp->d_type = DT_UNKNOWN;
				blksiz += tlen;
				if (blksiz == NFS_READDIRBLKSIZ)
					blksiz = 0;
				uiop->uio_resid -= NFS_DIRHDSIZ;
				uiop->uio_iov->iov_base =
				    (char *)uiop->uio_iov->iov_base +
				    NFS_DIRHDSIZ;
				uiop->uio_iov->iov_len -= NFS_DIRHDSIZ;
				cnp->cn_nameptr = uiop->uio_iov->iov_base;
				cnp->cn_namelen = len;
				if (nfsm_mtouio(&info, uiop, len) != 0)
					goto nfsmout;
				cp = uiop->uio_iov->iov_base;
				tlen -= NFS_DIRHDSIZ + len;
				*cp = '\0';
				uiop->uio_iov->iov_base += tlen;
				uiop->uio_iov->iov_len -= tlen;
				uiop->uio_resid -= tlen;
			} else {
				if (nfsm_adv(&info, nfsm_rndup(len)) != 0)
					goto nfsmout;
			}
			tl = (uint32_t *)nfsm_dissect(&info, 3 * NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			if (bigenough) {
				ndirp->cookie[0] = cookie.nfsuquad[0] = *tl++;
				ndirp->cookie[1] = cookie.nfsuquad[1] = *tl++;
			} else
				tl += 2;

			/*
			 * Since the attributes are before the file handle
			 * (sigh), we must skip over the attributes and then
			 * come back and get them.
			 */
			attrflag = fxdr_unsigned(int, *tl);
			if (attrflag) {
				dpossav1 = info.nmi_dpos;
				mdsav1 = info.nmi_md;
				if (nfsm_adv(&info, NFSX_V3FATTR) != 0)
					goto nfsmout;
				tl = (uint32_t *)
				    nfsm_dissect(&info, NFSX_UNSIGNED);
				if (tl == NULL)
					goto nfsmout;
				doit = fxdr_unsigned(int, *tl);
				if (doit) {
					if ((fhp =
					    nfsm_getfh(&info, &fhsize, 1)) ==
					    NULL)
						goto nfsmout;
					if (NFS_CMPFH(dnp, fhp, fhsize)) {
						vref(vp);
						newvp = vp;
						np = dnp;
					} else {
						error = nfs_nget(vp->v_mount,
						    fhp, fhsize, &np);
						if (error)
							doit = 0;
						else
							newvp = NFSTOV(np);
					}
				}
				if (doit && bigenough) {
					dpossav2 = info.nmi_dpos;
					info.nmi_dpos = dpossav1;
					mdsav2 = info.nmi_md;
					info.nmi_md = mdsav1;
					if (nfsm_loadattr(&info, &newvp,
					    NULL) != 0)
						goto nfsmout;
					info.nmi_dpos = dpossav2;
					info.nmi_md = mdsav2;
					dp->d_type = IFTODT(
						VTTOIF(np->n_vattr.va_type));
					if (cnp->cn_namelen <=
					    NAMECACHE_MAXLEN) {
						ndp->ni_vp = newvp;
						cache_purge(ndp->ni_dvp);
						nfs_cache_enter(ndp->ni_dvp,
						    ndp->ni_vp, cnp);
					}
				}
			} else {
				/* Just skip over the file handle */
				tl = (uint32_t *)
				    nfsm_dissect(&info, NFSX_UNSIGNED);
				if (tl == NULL)
					goto nfsmout;
				i = fxdr_unsigned(int, *tl);
				if (i > 0) {
					if (nfsm_adv(&info, nfsm_rndup(i)) != 0)
						goto nfsmout;
				}
			}
			if (newvp != NULL) {
				if (newvp == vp)
					vrele(newvp);
				else
					vput(newvp);
				newvp = NULL;
			}
			tl = (uint32_t *)nfsm_dissect(&info, NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			more_dirs = fxdr_unsigned(int, *tl);
		}
		/*
		 * If at end of rpc data, get the eof boolean
		 */
		if (!more_dirs) {
			tl = (uint32_t *)nfsm_dissect(&info, NFSX_UNSIGNED);
			if (tl == NULL)
				goto nfsmout;
			more_dirs = (fxdr_unsigned(int, *tl) == 0);
		}
		m_freem(info.nmi_mrep);
	}
	/*
	 * Fill last record, iff any, out to a multiple of NFS_READDIRBLKSIZ
	 * by increasing d_reclen for the last record.
	 */
	if (blksiz > 0) {
		left = NFS_READDIRBLKSIZ - blksiz;
		dp->d_reclen += left;
		uiop->uio_iov->iov_base = (char *)uiop->uio_iov->iov_base +
		    left;
		uiop->uio_iov->iov_len -= left;
		uiop->uio_resid -= left;
	}

	/*
	 * We are now either at the end of the directory or have filled the
	 * block.
	 */
	if (bigenough) {
		dnp->n_direofoffset = fxdr_hyper(&cookie.nfsuquad[0]);
		if (end_of_directory) *end_of_directory = 1;
	} else {
		if (uiop->uio_resid > 0)
			printf("EEK! readdirplusrpc resid > 0\n");
	}

nfsmout:
	if (newvp != NULL) {
		if (newvp == vp)
			vrele(newvp);
		else
			vput(newvp);
	}
	return (error);
}

/*
 * Silly rename. To make the NFS filesystem that is stateless look a little
 * more like the "ufs" a remove of an active vnode is translated to a rename
 * to a funny looking filename that is removed by nfs_inactive on the
 * nfsnode. There is the potential for another process on a different client
 * to create the same funny name between the nfs_lookitup() fails and the
 * nfs_rename() completes, but...
 */
int
nfs_sillyrename(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	struct sillyrename *sp;
	struct nfsnode *np;
	int error;

	cache_purge(dvp);
	np = VTONFS(vp);
	sp = malloc(sizeof(*sp), M_NFSREQ, M_WAITOK);
	sp->s_cred = crdup(cnp->cn_cred);
	sp->s_dvp = dvp;
	vref(dvp);

	if (vp->v_type == VDIR) {
#ifdef DIAGNOSTIC
		printf("nfs: sillyrename dir\n");
#endif
		error = EINVAL;
		goto bad;
	}

	/* Try lookitups until we get one that isn't there */
	while (1) {
		/* Fudge together a funny name */
		u_int32_t rnd[2];

		arc4random_buf(&rnd, sizeof rnd);
		sp->s_namlen = snprintf(sp->s_name, sizeof sp->s_name,
		    ".nfs%08X%08X", rnd[0], rnd[1]);
		if (sp->s_namlen > sizeof sp->s_name)
			sp->s_namlen = strlen(sp->s_name);

		if (nfs_lookitup(dvp, sp->s_name, sp->s_namlen, sp->s_cred,
		    cnp->cn_proc, NULL))
			break;
	}

	error = nfs_renameit(dvp, cnp, sp);
	if (error)
		goto bad;
	error = nfs_lookitup(dvp, sp->s_name, sp->s_namlen, sp->s_cred,
		cnp->cn_proc, &np);
	np->n_sillyrename = sp;
	return (0);
bad:
	vrele(sp->s_dvp);
	crfree(sp->s_cred);
	free(sp, M_NFSREQ, sizeof(*sp));
	return (error);
}

/*
 * Look up a file name and optionally either update the file handle or
 * allocate an nfsnode, depending on the value of npp.
 * npp == NULL	--> just do the lookup
 * *npp == NULL --> allocate a new nfsnode and make sure attributes are
 *			handled too
 * *npp != NULL --> update the file handle in the vnode
 */
int
nfs_lookitup(struct vnode *dvp, char *name, int len, struct ucred *cred,
    struct proc *procp, struct nfsnode **npp)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	struct vnode *newvp = NULL;
	struct nfsnode *np = NULL, *dnp = VTONFS(dvp);
	int error = 0, fhlen, attrflag = 0;
	nfsfh_t *nfhp;

	info.nmi_v3 = NFS_ISV3(dvp);
	info.nmi_errorp = &error;

	NFSSTAT_INC(rpccnt[NFSPROC_LOOKUP]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) + NFSX_UNSIGNED +
	    nfsm_rndup(len));
	nfsm_fhtom(&mb, dvp, info.nmi_v3);
	if (nfsm_strtom(&info, &mb, name, len, NFS_MAXNAMLEN) != 0)
		goto nfsmout;

	info.nmi_procp = procp;
	info.nmi_cred = cred;
	error = nfs_request(dvp, NFSPROC_LOOKUP, &info);
	if (error && !info.nmi_v3) {
		m_freem(info.nmi_mrep);
		goto nfsmout;
	}

	if (npp && !error) {
		if ((nfhp = nfsm_getfh(&info, &fhlen, info.nmi_v3)) == NULL)
			goto nfsmout;
		if (*npp) {
			np = *npp;
#ifdef UPC
			if (uvm_pc_enabled(NFSTOV(np)) &&
			    !NFS_CMPFH(np, nfhp, fhlen)) {
				error = ESTALE;
				nfs_mark_fh_stale(np);
				m_freem(info.nmi_mrep);
				info.nmi_mrep = NULL;
				goto nfsmout;
			}
#endif
			np->n_fhp = &np->n_fh;
			bcopy(nfhp, np->n_fhp, fhlen);
			np->n_fhsize = fhlen;
			newvp = NFSTOV(np);
		} else if (NFS_CMPFH(dnp, nfhp, fhlen)) {
			vref(dvp);
			newvp = dvp;
			np = dnp;
		} else {
			error = nfs_nget(dvp->v_mount, nfhp, fhlen, &np);
			if (error) {
				m_freem(info.nmi_mrep);
				return (error);
			}
			newvp = NFSTOV(np);
		}
		if (info.nmi_v3) {
			if (nfsm_postop_attr(&info, &newvp, &attrflag) != 0)
				goto nfsmout;
			if (!attrflag && *npp == NULL) {
				m_freem(info.nmi_mrep);
				if (newvp == dvp)
					vrele(newvp);
				else
					vput(newvp);
				return (ENOENT);
			}
		} else {
			if (nfsm_loadattr(&info, &newvp, NULL) != 0)
				goto nfsmout;
		}
	}
	m_freem(info.nmi_mrep);
nfsmout:
	if (npp && *npp == NULL) {
		if (error) {
			if (newvp == dvp)
				vrele(newvp);
			else
				vput(newvp);
		} else
			*npp = np;
	}
	return (error);
}

/*
 * Nfs Version 3 commit rpc
 */
int
nfs_commit(struct vnode *vp, u_quad_t offset, int cnt, struct proc *procp)
{
	struct nfsm_info	info;
	struct mbuf *mb;
	u_int32_t *tl;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	int error = 0, wccflag = NFSV3_WCCRATTR;

	if ((nmp->nm_flag & NFSMNT_HASWRITEVERF) == 0)
		return (0);
	NFSSTAT_INC(rpccnt[NFSPROC_COMMIT]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(1));
	nfsm_fhtom(&mb, vp, 1);
	info.nmi_errorp = &error;

	tl = nfsm_build(&mb, 3 * NFSX_UNSIGNED);
	txdr_hyper(offset, tl);
	tl += 2;
	*tl = txdr_unsigned(cnt);

	info.nmi_procp = procp;
	info.nmi_cred = VTONFS(vp)->n_wcred;
	error = nfs_request(vp, NFSPROC_COMMIT, &info);
	if (nfsm_wcc_data(&info, &vp, &wccflag) != 0)
		goto nfsmout;

	if (!error) {
		tl = (uint32_t *)nfsm_dissect(&info, NFSX_V3WRITEVERF);
		if (tl == NULL)
			goto nfsmout;
		if (bcmp(nmp->nm_verf, tl,
			NFSX_V3WRITEVERF)) {
			bcopy(tl, nmp->nm_verf,
				NFSX_V3WRITEVERF);
			error = NFSERR_STALEWRITEVERF;
		}
	}
	m_freem(info.nmi_mrep);

nfsmout:
	return (error);
}

/*
 * Kludge City..
 * - make nfs_bmap() essentially a no-op that does no translation
 * - do nfs_strategy() by doing I/O with nfs_readrpc/nfs_writerpc
 *   (Maybe I could use the process's page mapping, but I was concerned that
 *    Kernel Write might not be enabled and also figured copyout() would do
 *    a lot more work than bcopy() and also it currently happens in the
 *    context of the swapper process (2).
 */
int
nfs_bmap(void *v)
{
	struct vop_bmap_args *ap = v;
	struct vnode *vp = ap->a_vp;

	if (ap->a_vpp != NULL)
		*ap->a_vpp = vp;
	if (ap->a_bnp != NULL)
		*ap->a_bnp = ap->a_bn * btodb(vp->v_mount->mnt_stat.f_iosize);
	return (0);
}

/*
 * Strategy routine.
 * For async requests when nfsiod(s) are running, queue the request by
 * calling nfs_asyncio(), otherwise just all nfs_doio() to do the
 * request.
 */
int
nfs_strategy(void *v)
{
	struct vop_strategy_args *ap = v;
	struct buf *bp = ap->a_bp;
	struct proc *p;
	int error = 0;

	if ((bp->b_flags & (B_PHYS|B_ASYNC)) == (B_PHYS|B_ASYNC))
		panic("nfs physio/async");
	if (bp->b_flags & B_ASYNC)
		p = NULL;
	else
		p = curproc;	/* XXX */
	/*
	 * If the op is asynchronous and an i/o daemon is waiting
	 * queue the request, wake it up and wait for completion
	 * otherwise just do it ourselves.
	 */
	if ((bp->b_flags & B_ASYNC) == 0 || nfs_asyncio(bp, 0))
		error = nfs_doio(bp, p);
	return (error);
}

int
nfs_ioctl(void *v)
{
	return (ENOTTY);
}

/*
 * fsync vnode op. Just call nfs_flush() with commit == 1.
 */
int
nfs_fsync(void *v)
{
	struct vop_fsync_args *ap = v;

	return (nfs_flush(ap->a_vp, ap->a_cred, ap->a_waitfor, ap->a_p, 1));
}

/*
 * Flush all the blocks associated with a vnode.
 *	Walk through the buffer pool and push any dirty pages
 *	associated with the vnode.
 */
int
nfs_flush(struct vnode *vp, struct ucred *cred, int waitfor, struct proc *p,
    int commit)
{
	struct nfsnode *np = VTONFS(vp);
	struct buf *bp;
	int i;
	struct buf_walk walk;
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	uint64_t slptimeo = INFSLP;
	int s, error = 0, slpflag = 0, retv, bvecpos;
	int present, passone = 1;

	u_quad_t off = (u_quad_t)-1, endoff = 0, toff;
#ifndef NFS_COMMITBVECSIZ
#define NFS_COMMITBVECSIZ	20
#endif
	struct buf *bvec[NFS_COMMITBVECSIZ];

#ifdef UPC
	if (uvm_pc_enabled(vp)) {
		if (waitfor != MNT_WAIT)
			return (uvm_pc_flush_lazy(vp));
		return (uvm_pc_flush(vp, 0, 0, UVM_PC_SYNC));
	}
#endif
	if (nmp->nm_flag & NFSMNT_INT)
		slpflag = PCATCH;
	if (!commit)
		passone = 0;
	/*
	 * A b_flags == (B_DELWRI | B_NEEDCOMMIT) block has been written to the
	 * server, but nas not been committed to stable storage on the server
	 * yet. On the first pass, the byte range is worked out and the commit
	 * rpc is done. On the second pass, nfs_writebp() is called to do the
	 * job.
	 */
again:
	bvecpos = 0;
	if (NFS_ISV3(vp) && commit) {
		s = splbio();
		buf_walk_init(&walk, vp, BUF_VLIST_DIRTY);
		while (bvecpos < NFS_COMMITBVECSIZ &&
		    buf_walk_next(&walk, &bp)) {
			if (bp == NULL)
				continue;
			if ((bp->b_flags & (B_DELWRI | B_NEEDCOMMIT))
			    != (B_DELWRI | B_NEEDCOMMIT)) {
				buf_unclaim(bp);
				continue;
			}
			bufcache_take(bp);
			bp->b_flags |= B_WRITEINPROG;
			buf_acquire(bp);

			/*
			 * A list of these buffers is kept so that the
			 * second loop knows which buffers have actually
			 * been committed. This is necessary, since there
			 * may be a race between the commit rpc and new
			 * uncommitted writes on the file.
			 */
			bvec[bvecpos++] = bp;
			toff = ((u_quad_t)bp->b_blkno) * DEV_BSIZE +
				bp->b_dirtyoff;
			if (toff < off)
				off = toff;
			toff += (u_quad_t)(bp->b_dirtyend - bp->b_dirtyoff);
			if (toff > endoff)
				endoff = toff;
		}
		buf_walk_done(&walk);
		splx(s);
	}
	if (bvecpos > 0) {
		/*
		 * Commit data on the server, as required.
		 */
		bio_write_start();
		retv = nfs_commit(vp, off, (int)(endoff - off), p);
		if (retv == NFSERR_STALEWRITEVERF)
			nfs_clearcommit(vp->v_mount);
		/*
		 * Now, either mark the blocks I/O done or mark the
		 * blocks dirty, depending on whether the commit
		 * succeeded.
		 */
		for (i = 0; i < bvecpos; i++) {
			bp = bvec[i];
			bp->b_flags &= ~(B_NEEDCOMMIT | B_WRITEINPROG);
			if (retv) {
				if (i == 0)
					bio_pending_write(-1);
				brelse(bp);
			} else {
				if (i > 0)
					bio_pending_write(1);
				s = splbio();
				buf_undirty(bp);
				vstartio(vp);
				bp->b_flags |= B_ASYNC;
				bp->b_flags &= ~(B_READ|B_DONE|B_ERROR);
				bp->b_error = 0;
				bp->b_wb_error = 0;
				bp->b_dirtyoff = bp->b_dirtyend = 0;
				biodone(bp);
				splx(s);
			}
		}
	}

	/*
	 * Start/do any write(s) that are required.
	 */
loop:
	s = splbio();
	buf_walk_init(&walk, vp, BUF_VLIST_DIRTY);
	while (buf_walk_next(&walk, &bp)) {
		if (bp == NULL)
			continue;
		if ((bp->b_flags & B_DELWRI) == 0)
			panic("nfs_fsync: not dirty");
		if ((passone || !commit) && (bp->b_flags & B_NEEDCOMMIT)) {
			buf_unclaim(bp);
			continue;
		}
		bufcache_take(bp);
		if (passone || !commit) {
			bp->b_flags |= B_ASYNC;
		} else {
			bp->b_flags |= (B_ASYNC|B_WRITEINPROG|B_NEEDCOMMIT);
		}
		buf_acquire(bp);
		splx(s);
		VOP_BWRITE(bp);
		s = splbio();
	}
	buf_walk_done(&walk);
	splx(s);
	if (passone) {
		passone = 0;
		goto again;
	}
	if (waitfor == MNT_WAIT) {
 loop2:
		s = splbio();
		error = vwaitforio(vp, slpflag, "nfs_fsync", slptimeo);
		if (error) {
			splx(s);
			if (nfs_sigintr(nmp, NULL, p))
				return (EINTR);
			if (slpflag == PCATCH) {
				slpflag = 0;
				slptimeo = SEC_TO_NSEC(2);
			}
			goto loop2;
		}
		splx(s);
		/*
		 * An interrupted write can dirty a buffer after the scan or
		 * during the output wait. Without COMMIT, only unclaimed
		 * NEEDCOMMIT buffers may remain. The scan waits for busy
		 * buffers before testing their flags.
		 */
		error = buf_vlist_wait(vp, BUF_VLIST_DIRTY,
		    commit ? 0 : BUF_VWAIT_NOCOMMIT, slpflag, slptimeo, &present);
		/* A redirtied write need not have slept in either wait. */
		if (error || present) {
			if (nfs_sigintr(nmp, NULL, p))
				return (EINTR);
			if (error && slpflag == PCATCH) {
				slpflag = 0;
				slptimeo = SEC_TO_NSEC(2);
			}
		}
		if (present)
			goto loop;
	}
	if (np->n_flag & NWRITEERR) {
		error = np->n_error;
		np->n_flag &= ~NWRITEERR;
	}
	return (error);
}

/*
 * Return POSIX pathconf information applicable to nfs.
 * Fake it. For v3 we could ask the server, but such code
 * hasn't been written yet.
 */
int
nfs_pathconf(void *v)
{
	struct vop_pathconf_args *ap = v;
	struct nfsmount *nmp = VFSTONFS(ap->a_vp->v_mount);
	int error = 0, rsize, wsize;

	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = LINK_MAX;
		break;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX;
		break;
	case _PC_CHOWN_RESTRICTED:
		*ap->a_retval = 1;
		break;
	case _PC_NO_TRUNC:
		*ap->a_retval = 1;
		break;
	case _PC_ALLOC_SIZE_MIN:
		*ap->a_retval = NFS_FABLKSIZE;
		break;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		break;
	case _PC_REC_INCR_XFER_SIZE:
		/* Transfer hints sample each configured word once. */
		rsize = READ_ONCE(nmp->nm_rsize);
		wsize = READ_ONCE(nmp->nm_wsize);
		*ap->a_retval = min(rsize, wsize);
		break;
	case _PC_REC_MAX_XFER_SIZE:
		*ap->a_retval = -1; /* means ``unlimited'' */
		break;
	case _PC_REC_MIN_XFER_SIZE:
		rsize = READ_ONCE(nmp->nm_rsize);
		wsize = READ_ONCE(nmp->nm_wsize);
		*ap->a_retval = min(rsize, wsize);
		break;
	case _PC_REC_XFER_ALIGN:
		*ap->a_retval = PAGE_SIZE;
		break;
	case _PC_SYMLINK_MAX:
		*ap->a_retval = MAXPATHLEN;
		break;
	case _PC_2_SYMLINKS:
		*ap->a_retval = 1;
		break;
	case _PC_TIMESTAMP_RESOLUTION:
		*ap->a_retval = (READ_ONCE(nmp->nm_flag) & NFSMNT_NFSV3) ?
		    1 : 1000;
		break;
	default:
		error = EINVAL;
		break;
	}

	return (error);
}

/*
 * NFS advisory byte-level locks.
 */
int
nfs_advlock(void *v)
{
	struct vop_advlock_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);

	return (lf_advlock(&np->n_lockf, np->n_size, ap->a_id, ap->a_op,
	    ap->a_fl, ap->a_flags));
}

/*
 * Print out the contents of an nfsnode.
 */
int
nfs_print(void *v)
{
#if defined(DEBUG) || defined(DIAGNOSTIC) || defined(VFSLCKDEBUG)
	struct vop_print_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);

	printf("tag VT_NFS, fileid %lld fsid 0x%lx",
		np->n_vattr.va_fileid, np->n_vattr.va_fsid);
#ifdef FIFO
	if (vp->v_type == VFIFO)
		fifo_printinfo(vp);
#endif
	printf("\n");
#endif
	return (0);
}

/*
 * Just call nfs_writebp() with the force argument set to 1.
 */
int
nfs_bwrite(void *v)
{
	struct vop_bwrite_args *ap = v;

	return (nfs_writebp(ap->a_bp, 1));
}

/*
 * This is a clone of vop_generic_bwrite(), except that B_WRITEINPROG isn't set unless
 * the force flag is one and it also handles the B_NEEDCOMMIT flag.
 */
int
nfs_writebp(struct buf *bp, int force)
{
	unsigned long oldflags = bp->b_flags;
	int retv = 1;
	struct proc *p = curproc;	/* XXX */
	off_t off;
	size_t cnt;
	int   s;
	struct vnode *vp;
	struct nfsnode *np;

	if (!buf_busy(bp))
		panic("bwrite: buffer is not busy???");

	vp = bp->b_vp;
	np = VTONFS(vp);

	bp->b_flags &= ~(B_READ|B_DONE|B_ERROR);
	bp->b_error = 0;
	bp->b_wb_error = 0;

	s = splbio();
	buf_undirty(bp);

	if ((oldflags & B_ASYNC) && !(oldflags & B_DELWRI) && p)
		++p->p_ru.ru_oublock;

	vstartio(bp->b_vp);
	splx(s);

	/*
	 * If B_NEEDCOMMIT is set, a commit rpc may do the trick. If not
	 * an actual write will have to be scheduled via. VOP_STRATEGY().
	 * If B_WRITEINPROG is already set, then push it with a write anyhow.
	 */
	if ((oldflags & (B_NEEDCOMMIT | B_WRITEINPROG)) == B_NEEDCOMMIT) {
		off = ((u_quad_t)bp->b_blkno) * DEV_BSIZE + bp->b_dirtyoff;
		cnt = bp->b_dirtyend - bp->b_dirtyoff;

		rw_enter_write(&np->n_commitlock);
		if (!(bp->b_flags & B_NEEDCOMMIT)) {
			rw_exit_write(&np->n_commitlock);
			return (0);
		}

		/*
		 * If it's already been committed by somebody else,
		 * bail.
		 */
		if (!nfs_in_committed_range(vp, bp)) {
			int pushedrange = 0;
			/*
			 * Since we're going to do this, push as much
			 * as we can.
			 */

			if (nfs_in_tobecommitted_range(vp, bp)) {
				pushedrange = 1;
				off = np->n_pushlo;
				cnt = np->n_pushhi - np->n_pushlo;
			}

			bp->b_flags |= B_WRITEINPROG;
			bio_write_start();
			retv = nfs_commit(bp->b_vp, off, cnt, curproc);
			bp->b_flags &= ~B_WRITEINPROG;

			if (retv == 0) {
				if (pushedrange)
					nfs_merge_commit_ranges(vp);
				else
					nfs_add_committed_range(vp, bp);
			} else
				bio_pending_write(-1);
		} else
			retv = 0; /* It has already been committed. */

		rw_exit_write(&np->n_commitlock);
		if (!retv) {
			bp->b_dirtyoff = bp->b_dirtyend = 0;
			bp->b_flags &= ~B_NEEDCOMMIT;
			s = splbio();
			biodone(bp);
			splx(s);
		} else if (retv == NFSERR_STALEWRITEVERF)
			nfs_clearcommit(bp->b_vp->v_mount);
	}
	if (retv) {
		s = splbio();
		if (force)
			bp->b_flags |= B_WRITEINPROG;
		splx(s);
		VOP_STRATEGY(bp->b_vp, bp);
	}

	if( (oldflags & B_ASYNC) == 0) {
		int rtval;

		bp->b_flags |= B_RAW;
		rtval = biowait(bp);
		if (!(oldflags & B_DELWRI) && p) {
			++p->p_ru.ru_oublock;
		}
		brelse(bp);
		return (rtval);
	}

	return (0);
}

/*
 * nfs special file access vnode op.
 * Essentially just get vattr and then imitate iaccess() since the device is
 * local to the client.
 */
int
nfsspec_access(void *v)
{
	struct vop_access_args *ap = v;
	struct vattr va;
	struct vnode *vp = ap->a_vp;
	int error;

	/*
	 * Disallow write attempts on filesystems mounted read-only;
	 * unless the file is a socket, fifo, or a block or character
	 * device resident on the filesystem.
	 */
	if ((ap->a_mode & VWRITE) && (vp->v_mount->mnt_flag & MNT_RDONLY)) {
		switch (vp->v_type) {
		case VREG:
		case VDIR:
		case VLNK:
			return (EROFS);
		default:
			break;
		}
	}

	error = VOP_GETATTR(vp, &va, ap->a_cred, ap->a_p);
	if (error)
		return (error);

	return (vaccess(vp->v_type, va.va_mode, va.va_uid, va.va_gid,
	    ap->a_mode, ap->a_cred));
}

/*
 * Read wrapper for special devices.
 */
int
nfsspec_read(void *v)
{
	struct vop_read_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);

	/*
	 * Set access flag.
	 */
	np->n_flag |= NACC;
	getnanotime(&np->n_atim);
	return (spec_read(ap));
}

/*
 * Write wrapper for special devices.
 */
int
nfsspec_write(void *v)
{
	struct vop_write_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);

	/*
	 * Set update flag.
	 */
	np->n_flag |= NUPD;
	getnanotime(&np->n_mtim);
	return (spec_write(ap));
}

/*
 * Close wrapper for special devices.
 *
 * Update the times on the nfsnode then do device close.
 */
int
nfsspec_close(void *v)
{
	struct vop_close_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vattr vattr;

	if (np->n_flag & (NACC | NUPD)) {
		np->n_flag |= NCHG;
		if (vp->v_usecount == 1 &&
		    (vp->v_mount->mnt_flag & MNT_RDONLY) == 0) {
			vattr_null(&vattr);
			if (np->n_flag & NACC)
				vattr.va_atime = np->n_atim;
			if (np->n_flag & NUPD)
				vattr.va_mtime = np->n_mtim;
			(void)VOP_SETATTR(vp, &vattr, ap->a_cred, ap->a_p);
		}
	}
	return (spec_close(ap));
}

#ifdef FIFO
/*
 * Read wrapper for fifos.
 */
int
nfsfifo_read(void *v)
{
	struct vop_read_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);

	/*
	 * Set access flag.
	 */
	np->n_flag |= NACC;
	getnanotime(&np->n_atim);
	return (fifo_read(ap));
}

/*
 * Write wrapper for fifos.
 */
int
nfsfifo_write(void *v)
{
	struct vop_write_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);

	/*
	 * Set update flag.
	 */
	np->n_flag |= NUPD;
	getnanotime(&np->n_mtim);
	return (fifo_write(ap));
}

/*
 * Close wrapper for fifos.
 *
 * Update the times on the nfsnode then do fifo close.
 */
int
nfsfifo_close(void *v)
{
	struct vop_close_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vattr vattr;

	if (np->n_flag & (NACC | NUPD)) {
		if (np->n_flag & NACC) {
			getnanotime(&np->n_atim);
		}
		if (np->n_flag & NUPD) {
			getnanotime(&np->n_mtim);
		}
		np->n_flag |= NCHG;
		if (vp->v_usecount == 1 &&
		    (vp->v_mount->mnt_flag & MNT_RDONLY) == 0) {
			vattr_null(&vattr);
			if (np->n_flag & NACC)
				vattr.va_atime = np->n_atim;
			if (np->n_flag & NUPD)
				vattr.va_mtime = np->n_mtim;
			(void)VOP_SETATTR(vp, &vattr, ap->a_cred, ap->a_p);
		}
	}
	return (fifo_close(ap));
}

int
nfsfifo_reclaim(void *v)
{
	fifo_reclaim(v);
	return (nfs_reclaim(v));
}
#endif /* ! FIFO */

#ifdef UPC
/*
 * The caller keeps each copy until its bytes reach stable storage. NFSv3 WRITE
 * normally requests UNSTABLE and returns a verifier. IO_SYNC output requests
 * FILESYNC, as the buffer client does. Any reply below FILESYNC still needs
 * COMMIT and a matching verifier before freeing the copies. NFSv2 WRITE
 * already provides stable storage.
 *
 * These RPCs hold the kernel lock but neither the vnode nor the VM object
 * lock. Resizing the object on a reply could wait on the very BUSY pages
 * being written. Keep the server's attributes separate from UPC's cached
 * EOF. Only vnode-locked revalidation may resize the object.
 */

struct nfs_wcc_attrs {
	struct nfs_fattr after_attr;
	struct timespec before_mtime, before_ctime;
	struct timespec after_mtime, after_ctime;
	u_quad_t before_size, after_size;
	int before, after;
};

/* Decoding WCC leaves the cached attributes and file size intact. */
static int
nfs_decode_wcc(struct nfsm_info *info, struct nfs_wcc_attrs *wcc)
{
	struct nfs_fattr *fa;
	u_int32_t *tl;
	u_int present;

	memset(wcc, 0, sizeof(*wcc));
	if (info->nmi_mrep == NULL)
		return (0);
	tl = (u_int32_t *)nfsm_dissect(info, NFSX_UNSIGNED);
	if (tl == NULL)
		return (1);
	present = fxdr_unsigned(u_int, *tl);
	if (present > 1)
		goto bad;
	wcc->before = present;
	if (present) {
		tl = (u_int32_t *)nfsm_dissect(info, 6 * NFSX_UNSIGNED);
		if (tl == NULL)
			return (1);
		wcc->before_size = fxdr_hyper(tl);
		fxdr_nfsv3time(tl + 2, &wcc->before_mtime);
		fxdr_nfsv3time(tl + 4, &wcc->before_ctime);
		if (wcc->before_mtime.tv_nsec < 0 ||
		    wcc->before_mtime.tv_nsec >= 1000000000 ||
		    wcc->before_ctime.tv_nsec < 0 ||
		    wcc->before_ctime.tv_nsec >= 1000000000)
			goto bad;
	}
	tl = (u_int32_t *)nfsm_dissect(info, NFSX_UNSIGNED);
	if (tl == NULL)
		return (1);
	present = fxdr_unsigned(u_int, *tl);
	if (present > 1)
		goto bad;
	wcc->after = present;
	if (present) {
		fa = (struct nfs_fattr *)nfsm_dissect(info, NFSX_V3FATTR);
		if (fa == NULL)
			return (1);
		bcopy(fa, &wcc->after_attr, NFSX_V3FATTR);
		wcc->after_size = fxdr_hyper(&fa->fa3_size);
		fxdr_nfsv3time(&fa->fa3_mtime, &wcc->after_mtime);
		fxdr_nfsv3time(&fa->fa3_ctime, &wcc->after_ctime);
		if (wcc->after_mtime.tv_nsec < 0 ||
		    wcc->after_mtime.tv_nsec >= 1000000000 ||
		    wcc->after_ctime.tv_nsec < 0 ||
		    wcc->after_ctime.tv_nsec >= 1000000000)
			goto bad;
	}
	return (0);
bad:
	*info->nmi_errorp = EBADRPC;
	return (1);
}

/*
 * The kernel lock protects this weak cache consistency hint. Replies can
 * arrive out of order. If the before and after attributes no longer form a
 * chain, the hint is discarded. Successful post-op attributes can refresh
 * the attribute cache. They never change UPC's cached EOF or its saved
 * validation tuple.
 */
static void
nfs_record_wcc(struct vnode *vp, const struct nfs_wcc_attrs *wcc, int error)
{
	struct nfsnode *np = VTONFS(vp);
	int same;

	KERNEL_ASSERT_LOCKED();

	same = error == 0 && wcc->before && wcc->after &&
	    ((np->n_wcc_valid &&
	    wcc->before_size == np->n_wcc_size &&
	    timespeccmp(&wcc->before_mtime, &np->n_wcc_mtime, ==) &&
	    timespeccmp(&wcc->before_ctime, &np->n_wcc_ctime, ==)) ||
	    (np->n_data_attrvalid && wcc->before_size == np->n_data_size &&
	    timespeccmp(&wcc->before_mtime, &np->n_data_mtime, ==) &&
	    timespeccmp(&wcc->before_ctime, &np->n_data_ctime, ==)));
	np->n_wcc_valid = same;
	if (same) {
		np->n_wcc_size = wcc->after_size;
		np->n_wcc_mtime = wcc->after_mtime;
		np->n_wcc_ctime = wcc->after_ctime;
	}
	if (error == 0 && wcc->after) {
		KASSERT(vp->v_type == VREG && uvm_pc_enabled(vp) &&
		    np->n_data_attrvalid);
		if (nfs_cacheattr(&vp, &wcc->after_attr, NULL) == 0)
			return;
	}
	NFS_INVALIDATE_ATTRCACHE(np);
}

/*
 * The reply attributes are decoded without updating the vnode or its VM
 * object.
 */
static int
nfs_skip_reply_attrs(struct nfsm_info *info, int wcc)
{
	u_int32_t *tl;
	u_int present;
	int part;

	if (info->nmi_mrep == NULL)
		return (0);
	if (!info->nmi_v3)
		return (nfsm_adv(info, NFSX_V2FATTR));
	for (part = wcc ? 0 : 1; part < 2; part++) {
		tl = (u_int32_t *)nfsm_dissect(info, NFSX_UNSIGNED);
		if (tl == NULL)
			return (1);
		present = fxdr_unsigned(u_int, *tl);
		if (present > 1) {
			*info->nmi_errorp = EBADRPC;
			return (1);
		}
		if (present && nfsm_adv(info, part == 0 ?
		    6 * NFSX_UNSIGNED : NFSX_V3FATTR) != 0)
			return (1);
	}
	return (0);
}

/* vnode-exclusive PAGEIO uses the invoking credential, not n_rcred. */
static int
nfs_readrpc_cred(struct vnode *vp, struct uio *uio, struct ucred *cred)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct nfsm_info info;
	struct mbuf *mb;
	u_int32_t *tl;
	int error = 0, len, retlen, count, eof = 0;

	if (cred == NULL || uio->uio_offset < 0 || uio->uio_resid < 0)
		return (EINVAL);
	if ((u_quad_t)uio->uio_offset > LLONG_MAX - uio->uio_resid)
		return (EFBIG);
	if (nmp->nm_rsize <= 0)
		return (EIO);
	memset(&info, 0, sizeof(info));
	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;
	info.nmi_procp = curproc;
	info.nmi_cred = cred;
	if (!info.nmi_v3 && (u_quad_t)uio->uio_offset +
	    uio->uio_resid > 0xffffffffULL)
		return (EFBIG);
	while (uio->uio_resid > 0) {
		len = MIN(uio->uio_resid, nmp->nm_rsize);
		if (len <= 0) {
			error = EIO;
			break;
		}
		NFSSTAT_INC(rpccnt[NFSPROC_READ]);
		mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
		    3 * NFSX_UNSIGNED);
		nfsm_fhtom(&mb, vp, info.nmi_v3);
		tl = nfsm_build(&mb, 3 * NFSX_UNSIGNED);
		if (info.nmi_v3) {
			txdr_hyper(uio->uio_offset, tl);
			tl[2] = txdr_unsigned(len);
		} else {
			tl[0] = txdr_unsigned(uio->uio_offset);
			tl[1] = txdr_unsigned(len);
			tl[2] = 0;
		}
		error = nfs_request_nopurge(vp, NFSPROC_READ, &info);
		if (info.nmi_v3 && nfs_skip_reply_attrs(&info, 0) != 0)
			break;
		if (error != 0)
			break;
		if (info.nmi_v3) {
			tl = (u_int32_t *)nfsm_dissect(&info,
			    2 * NFSX_UNSIGNED);
			if (tl == NULL)
				break;
			count = fxdr_unsigned(int, tl[0]);
			eof = fxdr_unsigned(int, tl[1]);
			if (count < 0 || count > len || (eof != 0 && eof != 1)) {
				error = EBADRPC;
				break;
			}
		} else {
			if (nfs_skip_reply_attrs(&info, 0) != 0)
				break;
			count = -1;
		}
		if (nfsm_strsiz(&info, &retlen, len) != 0)
			break;
		if (info.nmi_v3 && (retlen != count ||
		    (retlen == 0 && !eof))) {
			error = EBADRPC;
			break;
		}
		if (nfsm_mtouio(&info, uio, retlen) != 0)
			break;
		m_freem(info.nmi_mrep);
		info.nmi_mrep = NULL;
		if ((info.nmi_v3 && eof) || (!info.nmi_v3 && retlen < len))
			break;
	}
	m_freem(info.nmi_mrep);
	NFS_INVALIDATE_ATTRCACHE(VTONFS(vp));
	return (error);
}

/*
 * The prepared cookie keeps the FH and credential independent of nfsnode edits.
 */
static int
nfs_write_fh_chunk(struct vnode *vp, const nfsfh_t *fh, int fhlen,
    const void *image, off_t off, int len, struct ucred *cred, int stable,
    int *written, int *unstable, u_char *verf)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct nfsm_info info;
	struct nfs_wcc_attrs wcc;
	struct mbuf *mb;
	u_int32_t *tl;
	int error = 0, committed;

	*written = 0;
	*unstable = 0;
	memset(&info, 0, sizeof(info));
	info.nmi_v3 = NFS_ISV3(vp);
	info.nmi_errorp = &error;
	info.nmi_procp = curproc;
	info.nmi_cred = cred;
	NFSSTAT_INC(rpccnt[NFSPROC_WRITE]);
	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(info.nmi_v3) +
	    5 * NFSX_UNSIGNED + nfsm_rndup(len));
	if (info.nmi_v3) {
		nfsm_strtombuf(&mb, (void *)fh, fhlen);
		tl = nfsm_build(&mb, 5 * NFSX_UNSIGNED);
		txdr_hyper(off, tl);
		tl[2] = txdr_unsigned(len);
		tl[3] = txdr_unsigned(stable);
		tl[4] = txdr_unsigned(len);
	} else {
		nfsm_buftombuf(&mb, (void *)fh, NFSX_V2FH);
		tl = nfsm_build(&mb, 4 * NFSX_UNSIGNED);
		tl[0] = tl[1] = txdr_unsigned(off);
		tl[2] = tl[3] = txdr_unsigned(len);
	}

	/*
	 * The RPC gets a copy of the saved data. The caller's buffer position
	 * does not move.
	 */
	nfsm_buftombuf(&mb, (void *)image, len);

	nmp->nm_write_commit_rpcs++;

	error = nfs_request_nopurge(vp, NFSPROC_WRITE, &info);

	nmp->nm_write_commit_rpcs--;
	if (info.nmi_v3 && nfs_decode_wcc(&info, &wcc) != 0)
		goto out;
	if (error != 0)
		goto out;
	if (info.nmi_v3) {
		tl = (u_int32_t *)nfsm_dissect(&info,
		    2 * NFSX_UNSIGNED + NFSX_V3WRITEVERF);
		if (tl == NULL)
			goto out;
		*written = fxdr_unsigned(int, tl[0]);
		committed = fxdr_unsigned(int, tl[1]);
		if (*written <= 0 || *written > len ||
		    committed < NFSV3WRITE_UNSTABLE ||
		    committed > NFSV3WRITE_FILESYNC) {
			error = EBADRPC;
			goto out;
		}
		bcopy(tl + 2, verf, NFSX_V3WRITEVERF);
		switch (committed) {
		case NFSV3WRITE_FILESYNC:
			break;
		case NFSV3WRITE_DATASYNC:
			/*
			 * COMMIT must also make the remaining metadata durable.
			 * This is stricter than the buffer client's handling of
			 * a reply weaker than its FILESYNC request.
			 */
			/* FALLTHROUGH */
		case NFSV3WRITE_UNSTABLE:
			*unstable = 1;
			break;
		}
	} else {
		if (nfs_skip_reply_attrs(&info, 0) != 0)
			goto out;
		*written = len;

	}
out:
	if (info.nmi_v3)
		nfs_record_wcc(vp, &wcc, error);
	m_freem(info.nmi_mrep);
	return (error);
}

/*
 * A short WRITE advances by the byte count the server acknowledges. If the
 * verifier changes after an unstable WRITE, this routine resends the entire
 * saved copy and allows at most one restart. The caller retains the copy on
 * error. The committed level and verifier are returned only after the entire
 * copy succeeds.
 */
static int
nfs_write_fh(struct vnode *vp, const nfsfh_t *fh, int fhlen,
    const void *image, off_t off, size_t len, struct ucred *cred,
    int *unstable, u_char *verf)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	u_char epoch[NFSX_V3WRITEVERF], replyverf[NFSX_V3WRITEVERF];
	size_t sent;
	int error = 0, attempt, chunk, written, pending, replyunstable;
	int v3 = NFS_ISV3(vp);
	int stable = (VTONFS(vp)->n_flag & NWRITEFILESYNC) &&
	    READ_ONCE(vp->v_ioproc) == curproc ?
	    NFSV3WRITE_FILESYNC : NFSV3WRITE_UNSTABLE;

	if (unstable == NULL || verf == NULL)
		return (EINVAL);
	*unstable = 0;
	memset(verf, 0, NFSX_V3WRITEVERF);
	if (cred == NULL || image == NULL || fh == NULL || off < 0 ||
	    len == 0 || len > MAXBSIZE || fhlen <= 0 ||
	    fhlen > NFSX_V3FHMAX || (!v3 && fhlen != NFSX_V2FH))
		return (EINVAL);
	if ((u_quad_t)off > LLONG_MAX - len)
		return (EFBIG);
	if (!v3 && (u_quad_t)off + len > 0xffffffffULL)
		return (EFBIG);
	for (attempt = 0; attempt < 2; attempt++) {
		pending = 0;
		for (sent = 0; sent < len; sent += written) {
			chunk = MIN(len - sent, nmp->nm_wsize);
			if (nmp->nm_wsize <= 0 || chunk <= 0) {
				error = EIO;
				goto out;
			}
			error = nfs_write_fh_chunk(vp, fh, fhlen,
			    (const char *)image + sent, off + sent, chunk,
			    cred, stable, &written, &replyunstable, replyverf);
			if (error != 0)
				goto out;
			if (pending && bcmp(epoch, replyverf,
			    NFSX_V3WRITEVERF) != 0) {

				break;
			}
			if (replyunstable) {
				bcopy(replyverf, epoch, NFSX_V3WRITEVERF);
				pending = 1;
			}
		}
		if (sent == len) {
			*unstable = pending;
			if (pending)
				bcopy(epoch, verf, NFSX_V3WRITEVERF);
			goto out;
		}
		if (attempt == 0) {

			continue;
		}

		error = EIO;
	}
out:
	/* NFSv2 still discards its WRITE reply attributes. */
	if (error != 0 || !v3)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(vp));

	/* An RPC refusal cannot rule out a server-side write. */
	return (error == EAGAIN ? EIO : error);
}

/* The caller supplies the saved data and compares the server's verifier. */
static int
nfs_commit_fh(struct vnode *vp, const nfsfh_t *fh, int fhlen,
    off_t off, u_int32_t count, struct ucred *cred, u_char *verf)
{
	struct nfsmount *nmp = VFSTONFS(vp->v_mount);
	struct nfsm_info info;
	struct nfs_wcc_attrs wcc;
	struct mbuf *mb;
	u_int32_t *tl;
	int error = 0;

	if (!NFS_ISV3(vp) || cred == NULL || fh == NULL || verf == NULL ||
	    off < 0 || fhlen <= 0 || fhlen > NFSX_V3FHMAX)
		return (EINVAL);
	if (count != 0 && (u_quad_t)off > LLONG_MAX - count)
		return (EFBIG);
	memset(verf, 0, NFSX_V3WRITEVERF);
	memset(&info, 0, sizeof(info));
	info.nmi_v3 = 1;
	info.nmi_errorp = &error;
	info.nmi_procp = curproc;
	info.nmi_cred = cred;
	NFSSTAT_INC(rpccnt[NFSPROC_COMMIT]);

	mb = info.nmi_mreq = nfsm_reqhead(NFSX_FH(1) + 3 * NFSX_UNSIGNED);
	nfsm_strtombuf(&mb, (void *)fh, fhlen);
	tl = nfsm_build(&mb, 3 * NFSX_UNSIGNED);
	txdr_hyper(off, tl);
	tl[2] = txdr_unsigned(count);

	nmp->nm_write_commit_rpcs++;

	error = nfs_request_nopurge(vp, NFSPROC_COMMIT, &info);

	nmp->nm_write_commit_rpcs--;
	if (nfs_decode_wcc(&info, &wcc) != 0)
		goto out;
	if (error != 0)
		goto out;
	tl = (u_int32_t *)nfsm_dissect(&info, NFSX_V3WRITEVERF);
	if (tl == NULL)
		goto out;
	bcopy(tl, verf, NFSX_V3WRITEVERF);
out:
	nfs_record_wcc(vp, &wcc, error);
	m_freem(info.nmi_mrep);
	if (error != 0)
		NFS_INVALIDATE_ATTRCACHE(VTONFS(vp));
	return (error == EAGAIN ? EIO : error);
}

/*
 * Reads, writes and mmap share the VM pages of an NFS regular file. The kernel
 * lock protects the RPC client. The vnode lock and v_iolock protect the cache
 * and file size. Output callbacks take neither of the latter locks.
 */
struct nfs_pagewrite_cookie {
	struct vnode *nc_vp;
	struct nfsnode *nc_node;
	struct mount *nc_mount;
	struct ucred *nc_cred;
	nfsfh_t nc_fh;
	off_t nc_offset;
	int nc_fhlen;
};
CTASSERT(sizeof(struct nfs_pagewrite_cookie) <= MAXALLOCSAVE);

/*
 * nr_lock protects the saved images and active WRITE ranges. Nonoverlapping
 * WRITEs can run concurrently. COMMIT and discard block new WRITEs to the
 * vnode and wait for running ones. Drop nr_lock before an RPC or sleep.
 */
#define NFS_UNSTABLE_MAXPAGES 256
#define NFS_WRITEV_MAXPAGES (MAXBSIZE / PAGE_SIZE)

/*
 * Locks used to protect struct members in struct nfs_write_image:
 *	r	nr_lock
 *	I	immutable after mount setup
 */
struct nfs_write_image {
	/* [r] free or active queue entry */
	TAILQ_ENTRY(nfs_write_image) ni_link;
	struct vnode *ni_vp;
	struct ucred *ni_cred;
	nfsfh_t ni_fh;
	off_t ni_offset;
	size_t ni_len;
	int ni_fhlen;
	int ni_rewrite;			/* [r] resend after verifier change */
	int ni_busy;			/* [r] image in use across an RPC */
	u_char ni_verf[NFSX_V3WRITEVERF];
	void *ni_data;			/* [I] dedicated page in nr_data */
};

/*
 * Locks used to protect struct members in struct nfs_unstable_writes:
 *	r	nr_lock
 *	I	immutable after mount setup
 */
struct nfs_unstable_writes {
	struct rwlock nr_lock;
	/* [r] images available for reuse */
	TAILQ_HEAD(, nfs_write_image) nr_free;
	/* [r] images retained for COMMIT */
	TAILQ_HEAD(, nfs_write_image) nr_active;
	void *nr_data;			/* [I] backing for all image buffers */
	u_int nr_count;			/* [r] number of retained images */
	struct nfs_write_image nr_images[NFS_UNSTABLE_MAXPAGES];
};

int
nfs_unstable_init(struct nfsmount *nmp)
{
	struct nfs_unstable_writes *r;
	u_int i;
	int waitok;

	KERNEL_ASSERT_LOCKED();

	if ((nmp->nm_flag & NFSMNT_NFSV3) == 0)
		return (0);

	/* The diskless root is mounted before the pagedaemon starts. */
	waitok = curproc != &proc0;
	r = malloc(sizeof(*r), M_NFSMNT,
	    M_ZERO | (waitok ? M_WAITOK : M_NOWAIT));
	if (r == NULL)
		return (ENOMEM);
	r->nr_data = km_alloc(NFS_UNSTABLE_MAXPAGES * PAGE_SIZE, &kv_any,
	    &kp_dirty, waitok ? &kd_waitok : &kd_trylock);
	if (r->nr_data == NULL) {
		free(r, M_NFSMNT, sizeof(*r));
		return (ENOMEM);
	}
	rw_init(&r->nr_lock, "nfsretain");
	TAILQ_INIT(&r->nr_free);
	TAILQ_INIT(&r->nr_active);
	for (i = 0; i < nitems(r->nr_images); i++) {
		r->nr_images[i].ni_data = (char *)r->nr_data + i * PAGE_SIZE;
		TAILQ_INSERT_TAIL(&r->nr_free, &r->nr_images[i], ni_link);
	}
	nmp->nm_unstable_writes = r;
	return (0);
}

void
nfs_unstable_destroy(struct nfsmount *nmp)
{
	struct nfs_unstable_writes *r = nmp->nm_unstable_writes;

	KERNEL_ASSERT_LOCKED();

	if (r == NULL)
		return;
	KASSERT(r->nr_count == 0 && TAILQ_EMPTY(&r->nr_active));
	km_free(r->nr_data, NFS_UNSTABLE_MAXPAGES * PAGE_SIZE, &kv_any,
	    &kp_dirty);
	free(r, M_NFSMNT, sizeof(*r));
	nmp->nm_unstable_writes = NULL;
}

static int
nfs_unstable_lock(struct vnode *vp, struct nfs_unstable_writes *r)
{
	int flags = RW_WRITE, error;

	if (VFSTONFS(vp->v_mount)->nm_flag & NFSMNT_INT)
		flags |= RW_INTR;
	error = rw_enter(&r->nr_lock, flags);
	return (error == ERESTART ? EINTR : error);
}

static int
nfs_unstable_wait(struct vnode *vp, struct nfs_unstable_writes *r,
    int interruptible)
{
	int priority = PVM, error;

	KASSERT(rw_write_held(&r->nr_lock));

	if (interruptible && (VFSTONFS(vp->v_mount)->nm_flag & NFSMNT_INT))
		priority |= PCATCH;

	/* The condition channel must differ from nr_lock at offset zero. */
	error = rwsleep_nsec(&r->nr_count, &r->nr_lock, priority,
	    "nfslease", INFSLP);
	return (error == ERESTART ? EINTR : error);
}

/*
 * Excluding other operations on this vnode keeps its images valid across the
 * RPCs.
 */
static int
nfs_commit_enter(struct vnode *vp, struct nfs_unstable_writes *r,
    int interruptible)
{
	struct nfsnode *np = VTONFS(vp);
	int error;

	KASSERT(rw_write_held(&r->nr_lock));
	KASSERT(np->n_commitproc != curproc);

	while (np->n_commitproc != NULL) {
		error = nfs_unstable_wait(vp, r, interruptible);
		if (error != 0)
			return (error);
	}
	np->n_commitproc = curproc;
	while (np->n_writerpcs != 0) {
		error = nfs_unstable_wait(vp, r, interruptible);
		if (error != 0) {
			np->n_commitproc = NULL;
			wakeup(&r->nr_count);
			return (error);
		}
	}
	return (0);
}

static void
nfs_commit_leave(struct vnode *vp, struct nfs_unstable_writes *r)
{
	struct nfsnode *np = VTONFS(vp);

	KASSERT(rw_write_held(&r->nr_lock));
	KASSERT(np->n_commitproc == curproc && np->n_writerpcs == 0);
	np->n_commitproc = NULL;
	wakeup(&r->nr_count);
}

static struct nfs_write_image *
nfs_write_image_find(struct nfs_unstable_writes *r, struct vnode *vp, off_t off)
{
	struct nfs_write_image *image;

	KASSERT(rw_write_held(&r->nr_lock));

	TAILQ_FOREACH(image, &r->nr_active, ni_link)
		if (image->ni_vp == vp && image->ni_offset == off)
			return (image);
	return (NULL);
}

static void
nfs_write_image_free(struct nfs_unstable_writes *r, struct nfs_write_image *image)
{
	struct nfsnode *np = VTONFS(image->ni_vp);

	KASSERT(rw_write_held(&r->nr_lock));
	KASSERT(!image->ni_busy);
	KASSERT(r->nr_count != 0 && np->n_unstable_pages != 0);

	TAILQ_REMOVE(&r->nr_active, image, ni_link);
	if (--np->n_unstable_pages == 0)
		vn_syncer_retained_output(image->ni_vp, 0);
	r->nr_count--;

	crfree(image->ni_cred);
	image->ni_cred = NULL;
	image->ni_vp = NULL;
	TAILQ_INSERT_TAIL(&r->nr_free, image, ni_link);
	wakeup(&r->nr_count);
}

/* A failed replay keeps the complete image and its original authority. */
static int
nfs_write_image_replay(struct nfs_unstable_writes *r, struct nfs_write_image *image)
{
	int error, unstable;

	KASSERT(rw_write_held(&r->nr_lock));
	KASSERT(VTONFS(image->ni_vp)->n_commitproc == curproc);
	KASSERT(!image->ni_busy);

	image->ni_rewrite = 1;
	rw_exit_write(&r->nr_lock);
	error = nfs_write_fh(image->ni_vp, &image->ni_fh,
	    image->ni_fhlen, image->ni_data, image->ni_offset,
	    image->ni_len, image->ni_cred, &unstable, image->ni_verf);
	rw_enter_write(&r->nr_lock);
	if (error != 0)
		return (error);
	image->ni_rewrite = 0;
	if (!unstable)
		nfs_write_image_free(r, image);
	return (0);
}

/* One vnode range per boundary, with at most one verifier recovery round. */
static int
nfs_commit_images(struct nfs_unstable_writes *r, struct vnode *vp)
{
	struct nfs_write_image *image, *next, *first;
	u_char verf[NFSX_V3WRITEVERF];
	off_t low, high;
	u_int32_t count;
	int attempt, error, changed;

	KASSERT(rw_write_held(&r->nr_lock));
	KASSERT(VTONFS(vp)->n_commitproc == curproc);
	KASSERT(VTONFS(vp)->n_writerpcs == 0);

	for (attempt = 0; attempt < 2; attempt++) {
		for (;;) {
			TAILQ_FOREACH(image, &r->nr_active, ni_link)
				if (image->ni_vp == vp && image->ni_rewrite)
					break;
			if (image == NULL)
				break;

			error = nfs_write_image_replay(r, image);
			if (error != 0)
				goto fail;
		}
		first = NULL;
		low = LLONG_MAX;
		high = 0;
		TAILQ_FOREACH(image, &r->nr_active, ni_link) {
			if (image->ni_vp != vp)
				continue;
			KASSERT(!image->ni_busy);
			if (first == NULL)
				first = image;
			low = MIN(low, image->ni_offset);
			high = MAX(high, image->ni_offset + image->ni_len);
		}
		if (first == NULL)
			return (0);
		count = (u_int64_t)(high - low) > 0xffffffffULL ? 0 : high - low;
		rw_exit_write(&r->nr_lock);
		error = nfs_commit_fh(vp, &first->ni_fh, first->ni_fhlen,
		    low, count, first->ni_cred, verf);
		rw_enter_write(&r->nr_lock);
		if (error != 0)
			goto fail;
		changed = 0;
		TAILQ_FOREACH_SAFE(image, &r->nr_active, ni_link, next) {
			if (image->ni_vp != vp)
				continue;
			if (memcmp(image->ni_verf, verf, sizeof(verf)) != 0) {
				image->ni_rewrite = 1;
				changed = 1;
			} else {

				nfs_write_image_free(r, image);
			}
		}
		if (!changed)
			return (0);

	}
	error = EIO;
fail:

	if (error == ESTALE)
		nfs_mark_fh_stale(VTONFS(vp));
	return (error);
}

static int
nfs_sync_unstable(struct vnode *vp)
{
	struct nfs_unstable_writes *r = VFSTONFS(vp->v_mount)->nm_unstable_writes;
	struct nfsnode *np = VTONFS(vp);
	int error;

	KERNEL_ASSERT_LOCKED();

	if (r == NULL)
		return (0);
	error = nfs_unstable_lock(vp, r);
	if (error != 0)
		return (error);

	/* Stable output leaves no replay work or waiter to join. */
	if (np->n_unstable_pages == 0 && np->n_writerpcs == 0 &&
	    np->n_commitproc == NULL) {
		rw_exit_write(&r->nr_lock);
		return (0);
	}
	error = nfs_commit_enter(vp, r, 1);
	if (error == 0) {
		error = nfs_commit_images(r, vp);
		nfs_commit_leave(vp, r);
	}
	rw_exit_write(&r->nr_lock);
	return (error);
}

/* Explicit invalidation joins active callbacks before disposing their bytes. */
static void
nfs_discard_unstable(struct vnode *vp, off_t off, u_quad_t len)
{
	struct nfs_unstable_writes *r = VFSTONFS(vp->v_mount)->nm_unstable_writes;
	struct nfs_write_image *image, *next;

	KERNEL_ASSERT_LOCKED();

	if (r == NULL)
		return;
	rw_enter_write(&r->nr_lock);
	(void)nfs_commit_enter(vp, r, 0);
	TAILQ_FOREACH_SAFE(image, &r->nr_active, ni_link, next) {
		if (image->ni_vp != vp || image->ni_offset < off ||
		    (len != 0 && (u_quad_t)(image->ni_offset - off) >= len))
			continue;

		nfs_write_image_free(r, image);
	}
	VTONFS(vp)->n_wcc_valid = 0;
	nfs_commit_leave(vp, r);
	rw_exit_write(&r->nr_lock);
}

/*
 * The entire vector is reserved before any previously retained image is
 * replaced.
 */
static int
nfs_write_retainv(void *const *cookies, const void *data, off_t off,
    size_t len, int npages)
{
	struct nfs_pagewrite_cookie *cookie = cookies[0], *part;
	struct vnode *vp = cookie->nc_vp, *victim;
	struct nfsnode *np = cookie->nc_node;
	struct nfs_unstable_writes *r = VFSTONFS(cookie->nc_mount)->nm_unstable_writes;
	struct nfs_write_image *images[NFS_WRITEV_MAXPAGES], *image;
	u_char verf[NFSX_V3WRITEVERF];
	size_t valid;
	int error, unstable, i, needed, busy;

	if (npages <= 0 || npages > NFS_WRITEV_MAXPAGES ||
	    len == 0 || len > (size_t)npages * PAGE_SIZE ||
	    len <= (size_t)(npages - 1) * PAGE_SIZE || off != cookie->nc_offset)
		return (EINVAL);
	for (i = 0; i < npages; i++) {
		part = cookies[i];
		if (part == NULL || part->nc_vp != vp || part->nc_node != np ||
		    part->nc_mount != cookie->nc_mount ||
		    part->nc_cred != cookie->nc_cred ||
		    part->nc_offset != off + ptoa(i) ||
		    part->nc_fhlen != cookie->nc_fhlen ||
		    memcmp(&part->nc_fh, &cookie->nc_fh, sizeof(part->nc_fh)))
			return (EINVAL);
	}

	if (r == NULL)
		return (nfs_write_fh(vp, &cookie->nc_fh, cookie->nc_fhlen,
		    data, off, len, cookie->nc_cred, &unstable, verf));
	error = nfs_unstable_lock(vp, r);
	if (error != 0)
		return (error);
retry:
	while (np->n_commitproc != NULL) {
		error = nfs_unstable_wait(vp, r, 1);
		if (error != 0)
			goto out;
	}
	needed = busy = 0;
	for (i = 0; i < npages; i++) {
		images[i] = nfs_write_image_find(r, vp, off + ptoa(i));
		if (images[i] == NULL)
			needed++;
		else if (images[i]->ni_busy)
			busy = 1;
	}
	if (busy) {
		error = nfs_unstable_wait(vp, r, 1);
		if (error == 0)
			goto retry;
		goto out;
	}
	if (needed > NFS_UNSTABLE_MAXPAGES - r->nr_count) {
		/*
		 * A retained image keeps the vnode valid while the caller
		 * claims it. After waiting for another vnode, the lookup
		 * starts again. Reclaim waits for exclusive use before freeing
		 * the nfsnode.
		 */
		victim = NULL;
		TAILQ_FOREACH(image, &r->nr_active, ni_link) {
			if (VTONFS(image->ni_vp)->n_commitproc == NULL &&
			    VTONFS(image->ni_vp)->n_writerpcs == 0) {
				victim = image->ni_vp;
				break;
			}
		}
		if (victim == NULL) {
			error = nfs_unstable_wait(vp, r, 1);
			if (error == 0)
				goto retry;
			goto out;
		}
		error = nfs_commit_enter(victim, r, 1);
		if (error != 0)
			goto out;

		error = nfs_commit_images(r, victim);
		if (error != 0)
			vbioerror_set(victim, error);
		nfs_commit_leave(victim, r);
		if (error != 0) {
			error = EAGAIN;
			goto out;
		}
		goto retry;
	}
	for (i = 0; i < npages; i++) {
		image = images[i];
		if (image == NULL) {
			image = TAILQ_FIRST(&r->nr_free);
			KASSERT(image != NULL);
			TAILQ_REMOVE(&r->nr_free, image, ni_link);
			TAILQ_INSERT_TAIL(&r->nr_active, image, ni_link);
			image->ni_vp = vp;
			image->ni_cred = NULL;
			if (np->n_unstable_pages++ == 0)
				vn_syncer_retained_output(vp, 1);
			r->nr_count++;

			images[i] = image;
		}
		crhold(cookie->nc_cred);
		if (image->ni_cred != NULL)
			crfree(image->ni_cred);
		image->ni_cred = cookie->nc_cred;
		image->ni_fh = cookie->nc_fh;
		image->ni_fhlen = cookie->nc_fhlen;
		image->ni_offset = off + ptoa(i);
		valid = MIN((size_t)PAGE_SIZE, len - (size_t)i * PAGE_SIZE);
		image->ni_len = valid;
		image->ni_rewrite = image->ni_busy = 1;
		bcopy((const char *)data + (size_t)i * PAGE_SIZE,
		    image->ni_data, valid);
		if (valid < PAGE_SIZE)
			memset((char *)image->ni_data + valid, 0, PAGE_SIZE - valid);
	}
	np->n_writerpcs++;
	rw_exit_write(&r->nr_lock);
	error = nfs_write_fh(vp, &cookie->nc_fh, cookie->nc_fhlen,
	    data, off, len, cookie->nc_cred, &unstable, verf);
	rw_enter_write(&r->nr_lock);
	for (i = 0; i < npages; i++) {
		image = images[i];
		KASSERT(image->ni_busy && image->ni_vp == vp);
		image->ni_busy = 0;
		if (error != 0)
			continue;
		image->ni_rewrite = 0;
		if (unstable)
			bcopy(verf, image->ni_verf, sizeof(image->ni_verf));
		else
			nfs_write_image_free(r, image);
	}
	KASSERT(np->n_writerpcs != 0);
	np->n_writerpcs--;
	wakeup(&r->nr_count);
	if (error == 0 && r->nr_count == NFS_UNSTABLE_MAXPAGES) {
		error = nfs_commit_enter(vp, r, 1);
		if (error == 0) {

			error = nfs_commit_images(r, vp);
			nfs_commit_leave(vp, r);
		}
	}
out:
	rw_exit_write(&r->nr_lock);
	return (error);
}

/* Retained bytes stay readable while independent network calls are pending. */
static int
nfs_read_write_image(struct vnode *vp, struct uio *uio, int *found)
{
	struct nfs_unstable_writes *r = VFSTONFS(vp->v_mount)->nm_unstable_writes;
	struct nfs_write_image *image;
	size_t skip, len;
	int error;

	*found = 0;
	if (uio->uio_segflg != UIO_SYSSPACE || uio->uio_rw != UIO_READ ||
	    uio->uio_iovcnt != 1 || uio->uio_offset < 0 ||
	    uio->uio_resid > uio->uio_iov[0].iov_len)
		return (EINVAL);
	if (r == NULL)
		return (0);
	error = nfs_unstable_lock(vp, r);
	if (error != 0)
		return (error);
	image = nfs_write_image_find(r, vp, trunc_page(uio->uio_offset));
	if (image != NULL) {
		*found = 1;
		skip = uio->uio_offset - image->ni_offset;
		if (skip > PAGE_SIZE || uio->uio_resid > PAGE_SIZE - skip)
			error = EIO;
		else {
			/*
			 * The pager supplies resident kernel storage.
			 * No callback or fault.
			 */
			len = uio->uio_resid;
			memcpy(uio->uio_iov[0].iov_base,
			    (char *)image->ni_data + skip, len);
			uio->uio_iov[0].iov_base =
			    (char *)uio->uio_iov[0].iov_base + len;
			uio->uio_iov[0].iov_len -= len;
			uio->uio_resid = 0;
			uio->uio_offset += len;

		}
	}
	rw_exit_write(&r->nr_lock);
	return (error);
}

/*
 * When the attributes match this client's WRITE reply, the cache needs neither
 * invalidation nor COMMIT.
 */
static int
nfs_match_write_attrs(struct vnode *vp, const struct vattr *va)
{
	struct nfsnode *np = VTONFS(vp);

	KERNEL_ASSERT_LOCKED();
	return (np->n_wcc_valid && np->n_wcc_size == va->va_size &&
	    timespeccmp(&np->n_wcc_mtime, &va->va_mtime, ==) &&
	    timespeccmp(&np->n_wcc_ctime, &va->va_ctime, ==));
}

/*
 * vclean drains the vnode pages and their page-I/O cookies before nfs_reclaim
 * frees the nfsnode. nfs_unmount drains the vnodes before it disconnects and
 * frees the nfsmount. The preparer's exclusive vnode lock protects cookies
 * that are not yet attached. This ordering avoids an extra vnode reference
 * whose vrele could sleep here.
 */
static void
nfs_pagewrite_release(void *arg)
{
	struct nfs_pagewrite_cookie *cookie = arg;

	atomic_dec_int(&cookie->nc_node->n_write_cookies);
	crfree(cookie->nc_cred);
	free(cookie, M_NFSREQ, sizeof(*cookie));
}

static int
nfs_pagewrite(void *arg, const void *image, off_t off, size_t len)
{
	struct nfs_pagewrite_cookie *cookie = arg;
	struct vnode *vp = cookie->nc_vp;
	int error;

	KERNEL_ASSERT_LOCKED();
	KASSERT(vp->v_data == cookie->nc_node);
	KASSERT(vp->v_mount == cookie->nc_mount);

	if (off != cookie->nc_offset || off < 0 || len == 0 ||
	    len > PAGE_SIZE || (u_quad_t)off > LLONG_MAX - len)
		return (EINVAL);
	error = nfs_write_retainv(&arg, image, off, len, 1);
	if (error == ESTALE)
		nfs_mark_fh_stale(cookie->nc_node);
	return (error);
}

static int
nfs_pagewritev(void *const *cookies, const void *image, off_t off,
    size_t len, int npages)
{
	struct nfs_pagewrite_cookie *cookie;
	int error;

	KERNEL_ASSERT_LOCKED();

	if (cookies == NULL || npages <= 0 || cookies[0] == NULL ||
	    image == NULL || off < 0 || (u_quad_t)off > LLONG_MAX - len)
		return (EINVAL);
	cookie = cookies[0];
	KASSERT(cookie->nc_vp->v_data == cookie->nc_node);
	KASSERT(cookie->nc_vp->v_mount == cookie->nc_mount);
	error = nfs_write_retainv(cookies, image, off, len, npages);
	if (error == ESTALE)
		nfs_mark_fh_stale(cookie->nc_node);
	return (error);
}

static const struct vnode_pageout_ops nfs_pagewrite_ops = {
	.vu_version = VNODE_PAGEOUT_OPS_VERSION,
	.vu_write = nfs_pagewrite,
	.vu_writev = nfs_pagewritev,
	.vu_release = nfs_pagewrite_release,
	.vu_sync = nfs_sync_unstable,
	.vu_discard = nfs_discard_unstable
};

static int
nfs_pageprepare(void *v)
{
	struct vop_pageprepare_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct nfs_pagewrite_cookie *cookie;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	if (ap->a_cookie == NULL || ap->a_cred == NULL ||
	    ap->a_offset < 0 || (ap->a_offset & PAGE_MASK) != 0 ||
	    ap->a_len != PAGE_SIZE || np->n_fhsize <= 0 ||
	    np->n_fhsize > sizeof(cookie->nc_fh))
		return (EINVAL);
	*ap->a_cookie = NULL;
	if (vp->v_mount->mnt_flag & MNT_RDONLY)
		return (EROFS);
	if (!NFS_ISV3(vp) && (u_quad_t)ap->a_offset >= 0xffffffffULL)
		return (EFBIG);
	cookie = malloc(sizeof(*cookie), M_NFSREQ, M_WAITOK);
	cookie->nc_vp = vp;
	cookie->nc_node = np;
	cookie->nc_mount = vp->v_mount;
	cookie->nc_cred = ap->a_cred;
	crhold(cookie->nc_cred);
	cookie->nc_fhlen = np->n_fhsize;
	memset(&cookie->nc_fh, 0, sizeof(cookie->nc_fh));
	bcopy(np->n_fhp, &cookie->nc_fh, cookie->nc_fhlen);
	cookie->nc_offset = ap->a_offset;
	atomic_inc_int(&np->n_write_cookies);
	*ap->a_cookie = cookie;
	return (0);
}

static int
nfs_pageio(void *v)
{
	struct vop_pageio_args *ap = v;
	struct nfsnode *np = VTONFS(ap->a_vp);
	struct ucred *cred;
	struct iovec iov;
	struct uio uio;
	int error, found;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(ap->a_vp) == LK_EXCLUSIVE);

	if (ap->a_rw != UIO_READ)
		return (EOPNOTSUPP);
	cred = ap->a_cred;
	if (cred == NULL)
		return (EACCES);
	crhold(cred);
	memset(&uio, 0, sizeof(uio));
	iov.iov_base = ap->a_data;
	iov.iov_len = ap->a_len;
	uio.uio_iov = &iov;
	uio.uio_iovcnt = 1;
	uio.uio_offset = ap->a_offset;
	uio.uio_resid = ap->a_len;
	uio.uio_segflg = UIO_SYSSPACE;
	uio.uio_rw = UIO_READ;
	uio.uio_procp = curproc;
	error = nfs_read_write_image(ap->a_vp, &uio, &found);
	if (error == 0 && !found)
		error = nfs_readrpc_cred(ap->a_vp, &uio, cred);
	crfree(cred);
	if (error == ESTALE)
		nfs_mark_fh_stale(np);

	/*
	 * The caller asks only for bytes below this client's EOF. A short
	 * read there, after this client wrote, is a hole before data it has
	 * not pushed to the server yet: zero it, as nfs_doio() does.
	 * Without local writes it is a concurrent remote shrink, not a
	 * complete in-file page image.
	 */
	if (error == 0 && uio.uio_resid != 0 && (np->n_flag & NMODIFIED) &&
	    uio.uio_offset < np->n_size &&
	    (u_quad_t)(np->n_size - uio.uio_offset) >= uio.uio_resid) {
		memset(uio.uio_iov->iov_base, 0, uio.uio_resid);
		uio.uio_resid = 0;
	}
	if (error == 0 && uio.uio_resid != 0)
		error = EIO;
	return (error);
}

static int
nfs_match_data_attrs(struct nfsnode *np, const struct vattr *va)
{
	return (np->n_data_attrvalid && np->n_data_size == va->va_size &&
	    timespeccmp(&np->n_data_mtime, &va->va_mtime, ==) &&
	    timespeccmp(&np->n_data_ctime, &va->va_ctime, ==));
}

static void
nfs_save_data_attrs(struct nfsnode *np, const struct vattr *va)
{
	np->n_data_size = va->va_size;
	np->n_data_mtime = va->va_mtime;
	np->n_data_ctime = va->va_ctime;
	np->n_data_attrvalid = 1;
	np->n_wcc_valid = 0;
}

/* Revoke before ESTALE becomes visible to other NFS callbacks. */
static void
nfs_mark_fh_stale(struct nfsnode *np)
{
	KERNEL_ASSERT_LOCKED();
	NFS_INVALIDATE_ATTRCACHE(np);
	WRITE_ONCE(np->n_fhstale, 1);
}

/*
 * Only attributes already accepted for these cached pages can extend their
 * validity. A cold or inactive VM object has no resident data to validate.
 * Activation sets its EOF separately. GETATTR defers updating these values
 * until its caller checks the generation across the RPC and revalidates.
 */
void
nfs_attrcache_setexpiry(struct vnode *vp)
{
	struct nfsnode *np;
	struct uvm_vnode *uvn;

	time_t deadline;

	KERNEL_ASSERT_LOCKED();
	if (vp->v_type != VREG || vp->v_op != &nfs_page_vops ||
	    !uvm_pc_enabled(vp))
		return;
	np = VTONFS(vp);
	if (np->n_attrfetches != 0 || READ_ONCE(np->n_fhstale) ||
	    !np->n_data_attrvalid || np->n_attrstamp == 0 ||
	    (!nfs_match_data_attrs(np, &np->n_vattr) &&
	    !nfs_match_write_attrs(vp, &np->n_vattr)))
		return;
	uvn = vnode_uvm(vp);
	if (uvn != NULL && (uvn->u_flags & UVM_VNODE_VALID) &&
	    uvn->u_size != np->n_size)
		return;
	deadline = nfs_attrcache_expire(np);
	if (deadline != 0 && gettime() < deadline)
		vn_attr_setdeadline(vp, deadline);
}

/* The raw attribute decoder may record a remote value, but never resizes VM. */
static int
nfs_fetch_data_attrs(struct vnode *vp, struct ucred *cred, struct proc *p,
    int force, struct vattr *va, u_long *accepted)
{
	struct nfsnode *np = VTONFS(vp);
	struct vop_getattr_args a;
	u_long before, after;
	int error, retry;

	*accepted = 0;
	memset(&a, 0, sizeof(a));
	a.a_vp = vp;
	a.a_vap = va;
	a.a_cred = cred;
	a.a_p = p;

	for (retry = 0; retry != 2; retry++) {
		if (force)
			NFS_INVALIDATE_ATTRCACHE(np);
		before = READ_ONCE(vp->v_attrseq);
		np->n_attrfetches++;
		error = nfs_getattr_rpc(&a);
		np->n_attrfetches--;
		if (error != 0) {
			if (error == ESTALE)
				nfs_mark_fh_stale(np);
			return error;
		}
		if (va->va_size > LLONG_MAX - PAGE_MASK)
			return EFBIG;
		if (READ_ONCE(np->n_fhstale)) {
			NFS_INVALIDATE_ATTRCACHE(np);
			return ESTALE;
		}

		after = READ_ONCE(vp->v_attrseq);
		/* Saturation disables the shortcut. GETATTR still works. */
		if (after == ULONG_MAX)
			return 0;
		/* Cache hit, or exactly this RPC's one decoder revocation. */
		if (after == before ||
		    (before < ULONG_MAX - 2 && after == before + 2)) {
			*accepted = after;
			return 0;
		}
		/* An intervening invalidation cannot be undone by this reply. */
		NFS_INVALIDATE_ATTRCACHE(np);
		force = 1;
	}
	return EAGAIN;
}

/*
 * Cached pages are compared with the attributes that were saved with them.
 * Comparing against the latest attribute cache would miss a change. Matching
 * attributes need no page scan. Otherwise the revalidation code saves dirty
 * data, fetches fresh attributes after stable output, invalidates stale pages
 * and PTEs, and updates EOF before letting other operations proceed.
 */
static int
nfs_revalidate_pages(struct vnode *vp, struct ucred *cred, struct proc *p, int force)
{
	struct nfsnode *np = VTONFS(vp);
	struct uvm_pc_revalidate token;
	struct vattr va;
	u_long accepted;
	int error, stale, raced = 0;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);

	stale = READ_ONCE(np->n_fhstale);
	if (stale) {
		cache_purge(vp);
		WRITE_ONCE(np->n_fhstale, 0);
		force = 1;
	}

	error = nfs_fetch_data_attrs(vp, cred, p, force, &va, &accepted);
	if (error == EAGAIN) {
		/*
		 * Replies to this client's own writeback kept revoking the
		 * attributes. Revalidate in full: saving drains that output
		 * before the next GETATTR.
		 */
		raced = 1;
	} else if (error != 0) {
		/* A failed forced retry cannot accept an older decoder's stamp. */
		if (stale)
			nfs_mark_fh_stale(np);
		return (error);
	} else if (nfs_match_data_attrs(np, &va) ||
	    nfs_match_write_attrs(vp, &va)) {
		if (accepted != 0 && accepted == READ_ONCE(vp->v_attrseq))
			nfs_attrcache_setexpiry(vp);
		return (0);
	}

	error = uvm_pc_revalidate_begin(vp, 0, &token);
	if (error != 0)
		return (error);
	error = nfs_fetch_data_attrs(vp, cred, p, 1, &va, &accepted);
	if (error != 0) {
		if (raced && stale)
			nfs_mark_fh_stale(np);
		uvm_pc_revalidate_abort(vp, &token);
		return (error);
	}

#ifdef DIAGNOSTIC
	/* Registered provider reads refresh under their inode/kernel guard. */
	if (!vn_is_backing_file(vp))
		VN_IO_ASSERT_EXCLUSIVE(vp);
#endif
	np->n_size = va.va_size;
	nfs_save_data_attrs(np, &va);
	np->n_mtime = va.va_mtime;
	np->n_flag &= ~NMODIFIED;
	uvm_pc_revalidate_commit(vp, &token, np->n_size);
	if (accepted != 0) {
		if (accepted == READ_ONCE(vp->v_attrseq))
			nfs_attrcache_setexpiry(vp);
		else
			NFS_INVALIDATE_ATTRCACHE(np);
	}
	return (0);
}

/* The kqueue poller can call GETATTR without the vnode lock. */
int
nfs_getattr(void *v)
{
	struct vop_getattr_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vn_io_guard guard;
	struct nfsnode *np;
	int error, locked;

	if (!uvm_pc_enabled(vp))
		return (nfs_getattr_rpc(v));
	KERNEL_ASSERT_LOCKED();
	locked = VOP_ISLOCKED(vp) == LK_EXCLUSIVE;
	if (!locked && (error = vn_lock(vp, LK_EXCLUSIVE | LK_RETRY)) != 0)
		return (error);
	if (!uvm_pc_enabled(vp) || vp->v_op != &nfs_page_vops) {
		error = EIO;
		goto out;
	}

	np = VTONFS(vp);
	if (vn_attr_fresh(vp, NULL)) {
		*ap->a_vap = np->n_vattr;
		ap->a_vap->va_size = np->n_size;
		error = 0;
		goto out;
	}

	error = vn_io_tryenter(vp, &guard);

	/*
	 * A user copy can fault on a mapping of this file while its read or
	 * write holds v_iolock. Waiting here would block that same copy.
	 * The exclusive vnode lock keeps the local pages and EOF valid.
	 * Read entry, open and write perform full revalidation.
	 */
	if (error == EBUSY || (error == 0 && vp->v_writeflags &&
	    vp->v_ioproc == curproc))
		error = 0;
	else if (error == 0)
		error = nfs_revalidate_pages(vp, ap->a_cred, ap->a_p, 0);
	if (error == 0) {
		*ap->a_vap = np->n_vattr;
		ap->a_vap->va_size = np->n_size;
	}
	vn_io_leave(&guard);

out:
	if (!locked)
		VOP_UNLOCK(vp);
	return (error);
}

static int
nfs_open_pages(struct vop_open_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct vn_io_guard guard;
	int error;

	error = vn_io_enter(vp, 1, &guard);
	if (error != 0)
		return (error);
	error = nfs_revalidate_pages(vp, ap->a_cred, ap->a_p, 1);
	vn_io_leave(&guard);
	return (error);
}

static int
nfs_close_pages(struct vop_close_args *ap)
{
	int error;

	/*
	 * Close flushes and commits data without advancing the file's error
	 * cursor.
	 */
	error = uvm_pc_flush(ap->a_vp, 0, 0, UVM_PC_SYNC);
	NFS_INVALIDATE_ATTRCACHE(VTONFS(ap->a_vp));
	return (error);
}

/* Explicit invalidation used by remove/inactive as well as legacy callers. */
int
nfs_invalidate_pages(struct vnode *vp, int flags, struct ucred *cred,
    struct proc *p)
{
	struct uvm_pc_revalidate token;
	struct vn_io_guard guard;
	struct nfsnode *np;
	int error;

	if ((error = vn_io_enter(vp, 1, &guard)) != 0)
		return error;
	np = VTONFS(vp);
	NFS_INVALIDATE_ATTRCACHE(np);
	error = uvm_pc_revalidate_begin(vp,
	    (flags & V_SAVE) ? 0 : UVM_PC_DISCARD, &token);
	if (error != 0)
		goto out;
	uvm_pc_revalidate_commit(vp, &token, np->n_size);
	np->n_flag &= ~NMODIFIED;
	NFS_INVALIDATE_ATTRCACHE(np);
out:
	vn_io_leave(&guard);
	return error;
}

static int
nfs_setattr_pages(struct vop_setattr_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vattr *va = ap->a_vap;
	struct uvm_pc_revalidate token;
	off_t oldsize = np->n_size, size;
	int error, hint = NOTE_ATTRIB;

	if (va->va_flags != VNOVAL)
		return (EOPNOTSUPP);
	if (vp->v_mount->mnt_flag & MNT_RDONLY)
		return (EROFS);
	if (va->va_size != VNOVAL &&
	    (va->va_size > LLONG_MAX - PAGE_MASK ||
	    (!NFS_ISV3(vp) && va->va_size > 0xffffffffULL)))
		return (EFBIG);

	/*
	 * Local data is saved before SETATTR and survives a failed size
	 * change.
	 */
	NFS_INVALIDATE_ATTRCACHE(np);
	error = uvm_pc_revalidate_begin(vp, 0, &token);
	if (error != 0)
		return (error);
	error = nfs_setattrrpc(vp, va, ap->a_cred, ap->a_p);
	if (error != 0) {
		NFS_INVALIDATE_ATTRCACHE(np);
		uvm_pc_revalidate_abort(vp, &token);
		return (error);
	}

	/*
	 * SETATTR succeeded. Do not undo it if a subsequent GETATTR would fail.
	 */
	size = va->va_size != VNOVAL ? va->va_size : oldsize;
	VN_IO_ASSERT_EXCLUSIVE(vp);
	np->n_size = size;
	np->n_vattr.va_size = size;
	np->n_flag &= ~NMODIFIED;
	uvm_pc_revalidate_commit(vp, &token, size);

	/* A fresh boundary establishes the new server tuple. */
	NFS_INVALIDATE_ATTRCACHE(np);
	if (va->va_size != VNOVAL && size < oldsize)
		hint |= NOTE_TRUNCATE;
	VN_KNOTE(vp, hint);
	return (0);
}

static int
nfs_read_pages(struct vop_read_args *ap)
{
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct uio *uio = ap->a_uio;
	struct vn_read_context *context = NULL;
	struct uvm_pc_window win;

	u_quad_t filesize;
	size_t n;
	int error;

	KERNEL_ASSERT_LOCKED();

	/* Direct callers may only initialize the original argument prefix. */
	if (ap->a_ioflag & IO_READ_CONTEXT) {
		context = ap->a_context;
		KASSERT(context != NULL && context->rc_guard != NULL &&
		    context->rc_guard->ug_vp == vp &&
		    vn_io_held(vp));
		KASSERT(VOP_ISLOCKED(vp) != LK_EXCLUSIVE);
	} else {
		KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
		if (uio->uio_segflg != UIO_SYSSPACE)
			return (EINVAL);
	}
	if ((uio->uio_segflg != UIO_USERSPACE &&
	    uio->uio_segflg != UIO_SYSSPACE) ||
	    uio->uio_rw != UIO_READ || uio->uio_offset < 0 ||
	    ap->a_cred == NULL)
		return (EINVAL);
	if (uio->uio_resid == 0)
		return (0);

	/*
	 * Fresh attributes need only shared v_iolock. Refresh expired
	 * attributes exclusively before downgrading the lock. A nested
	 * kernel read uses the caller's exclusive v_iolock. Registered
	 * provider I/O refreshes attributes with the vnode locked.
	 * Never invalidate pages while holding v_iolock shared.
	 */
	if (context == NULL && (READ_ONCE(vp->v_ioproc) == curproc ||
	    (ap->a_ioflag & IO_BACKING_FILE) || vn_is_backing_file(vp))) {
		KASSERT(READ_ONCE(vp->v_ioproc) != curproc ||
		    rw_write_held(&vp->v_iolock));
		error = nfs_revalidate_pages(vp, ap->a_cred, curproc, 0);
		if (error != 0)
			return (error);
	}

	filesize = np->n_size;
	while (uio->uio_resid != 0 && (u_quad_t)uio->uio_offset < filesize) {
		n = MIN(uio->uio_resid, MAXBSIZE - (uio->uio_offset & PAGE_MASK));
		n = MIN(n, filesize - uio->uio_offset);
		if (context != NULL)
			error = uvm_pc_read_move(vp, uio, n, ap->a_cred);
		else {
			error = uvm_pc_getrange_cred(vp, uio->uio_offset, n,
			    UVM_PC_READONLY | UVM_PC_DIRECT, ap->a_cred, &win);
			if (error == 0) {
				error = uvm_pc_window_move(&win, uio, n);
				uvm_pc_putrange(&win, 0);
			}
		}
		if (error != 0)
			return (error);
	}
	return (0);
}

static int
nfs_write_begin(void *v)
{
	struct vop_write_begin_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct vn_write_state *state = ap->a_state;
	struct uio check = *ap->a_uio;
	off_t end;
	int error;

	memset(state, 0, sizeof(*state));
	if (vp->v_mount->mnt_flag & MNT_RDONLY)
		return (EROFS);
	if (ap->a_cred == NULL)
		return (EINVAL);

	error = nfs_revalidate_pages(vp, ap->a_cred, curproc,
	    (ap->a_ioflag & IO_APPEND) != 0);
	if (error != 0)
		return (error);
	if (ap->a_ioflag & IO_APPEND)
		check.uio_offset = np->n_size;
	if (check.uio_offset < 0 || check.uio_offset > LLONG_MAX - PAGE_MASK ||
	    check.uio_resid > (u_quad_t)(LLONG_MAX - PAGE_MASK - check.uio_offset))
		return (EFBIG);
	end = check.uio_offset + check.uio_resid;
	if (!NFS_ISV3(vp) && (u_quad_t)end > 0xffffffffULL)
		return (EFBIG);
	error = vn_fsizechk(vp, &check, ap->a_ioflag, &state->uw_overrun);
	if (error != 0)
		return (error);

	state->uw_size = np->n_size;
	state->uw_start = check.uio_offset;
	state->uw_resid = check.uio_resid;

	/* NFS can return a partial write after an RPC succeeds. */
	state->uw_flags = ap->a_ioflag & ~IO_UNIT;
	end = check.uio_offset + check.uio_resid;
	if ((u_quad_t)end > np->n_size) {
		error = uvm_pc_write_begin(vp, np->n_size, end, &state->uw_object);
		if (error != 0)
			return (error);
	}

	vn_attr_invalidate(vp);
	ap->a_uio->uio_offset = check.uio_offset;
	ap->a_uio->uio_resid = check.uio_resid;
	return (0);
}

int
nfs_write_pages(void *v)
{
	struct vop_write_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct nfsnode *np = VTONFS(vp);
	struct uio *uio = ap->a_uio;
	struct uvm_pc_window win;
	off_t end;
	size_t n, before;
	int error = 0, finish, resizing;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) == LK_EXCLUSIVE);
	KASSERT(vp->v_ioproc == curproc && vp->v_writeflags);

	if ((ap->a_ioflag & IO_WRITE_CHUNK) == 0 ||
	    (uio->uio_segflg != UIO_SYSSPACE &&
	    uio->uio_segflg != UIO_USERSPACE) || uio->uio_rw != UIO_WRITE)
		return (EINVAL);

	while (uio->uio_resid != 0) {
		n = MIN(uio->uio_resid, MAXBSIZE - (uio->uio_offset & PAGE_MASK));
retryrange:
		end = uio->uio_offset + n;
		resizing = (u_quad_t)end > np->n_size;
		if (resizing) {
			error = uvm_pc_resize_begin(vp, end, np->n_size);
			if (error != 0)
				break;
		}
		error = uvm_pc_getrange_cred(vp, uio->uio_offset, n,
		    UVM_PC_WRITE | UVM_PC_NEEDMAP, ap->a_cred, &win);
		if (error != 0) {
			if (resizing)
				uvm_pc_resize_abort(vp);
			/*
			 * A wired tail can leave capacity
			 * for only a single page.
			 */
			if (error == UVM_PC_RETRYDIRTY &&
			    n > PAGE_SIZE - (uio->uio_offset & PAGE_MASK)) {
				n = PAGE_SIZE - (uio->uio_offset & PAGE_MASK);
				goto retryrange;
			}
			break;
		}

		before = uio->uio_resid;
		error = uvm_pc_window_move(&win, uio, n);
		if (uio->uio_resid != before) {
			VN_IO_ASSERT_EXCLUSIVE(vp);
			np->n_size = MAX(np->n_size, (u_quad_t)uio->uio_offset);
			np->n_flag |= NMODIFIED;
		}

		finish = uvm_pc_putrange(&win, 0);
		if (error == 0)
			error = finish;
		if (resizing)
			uvm_pc_resize_commit(vp, np->n_size);
		if (error != 0)
			break;
	}
	return (error);
}

static int
nfs_write_end(void *v)
{
	struct vop_write_end_args *ap = v;
	struct vnode *vp = ap->a_vp;
	struct vn_write_state *state = ap->a_state;
	struct uio *uio = ap->a_uio;
	int error = ap->a_error, finish;

	VN_IO_ASSERT_EXCLUSIVE(vp);

	if (uio->uio_resid < state->uw_resid) {
		VN_KNOTE(vp, NOTE_WRITE |
		    (VTONFS(vp)->n_size > state->uw_size ? NOTE_EXTEND : 0));
		if (state->uw_flags & IO_SYNC) {
			/*
			 * Only this thread's synchronous flush uses FILESYNC.
			 * A worker must not inherit the hint while this thread
			 * sleeps. Sample under the kernel lock. Older unstable
			 * output still needs COMMIT.
			 */
			KASSERT((VTONFS(vp)->n_flag & NWRITEFILESYNC) == 0);
			VTONFS(vp)->n_flag |= NWRITEFILESYNC;
			finish = uvm_pc_flush(vp, state->uw_start,
			    state->uw_resid - uio->uio_resid, UVM_PC_SYNC);
			VTONFS(vp)->n_flag &= ~NWRITEFILESYNC;
			if (finish == 0)
				state->uw_synced = 1;
			else if (error == 0 || error == EAGAIN || error == EINTR ||
			    error == ERESTART)
				error = finish;
		} else
			uvm_pc_writebehind(vp);
	}
	nfs_attrcache_setexpiry(vp);
	uio->uio_resid += state->uw_overrun;
	return (error);
}
#endif /* UPC */
