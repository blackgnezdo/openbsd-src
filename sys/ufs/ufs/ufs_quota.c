/*	$OpenBSD: ufs_quota.c,v 1.49 2026/11/08 08:42:55 miod Exp $	*/
/*	$NetBSD: ufs_quota.c,v 1.8 1996/02/09 22:36:09 christos Exp $	*/

/*
 * Copyright (c) 1982, 1986, 1990, 1993, 1995
 *	The Regents of the University of California.  All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by
 * Robert Elz at The University of Melbourne.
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
 *	@(#)ufs_quota.c	8.5 (Berkeley) 8/19/94
 */

#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/malloc.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/ktrace.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>
#if defined(FFS) || defined(MFS)
#include <ufs/ffs/ffs_cgcache.h>
#endif

#include <sys/queue.h>

#include <crypto/siphash.h>

#include <uvm/uvm_extern.h>

/*
 * The following structure records disk usage for a user or group on a
 * filesystem. There is one allocated for each quota that exists on any
 * filesystem for the current user or group. A cache is kept of recently
 * used entries.
 */
/*
 * Locks used to protect struct members in struct dquot:
 *	m	dq_mtx
 *	c	dqcache_mtx
 */
struct dquot {
	LIST_ENTRY(dquot) dq_hash;	/* hash list */
	TAILQ_ENTRY(dquot) dq_freelist;	/* free list */
	struct mutex dq_mtx;		/* Record mutex */
	u_long dq_vpid;			/* [c] backing vnode generation */
	int dq_error;			/* [m] load result */
	u_int16_t dq_flags;		/* flags, see below */
	u_int16_t dq_type;		/* quota type of this dquot */
	u_int32_t dq_cnt;		/* count of active references */
	u_int32_t dq_id;		/* identifier this applies to */
	struct  vnode *dq_vp;           /* file backing this quota */
	struct  ucred  *dq_cred;        /* credentials for writing file */
	struct	dqblk dq_dqb;		/* actual usage & quotas */
};

/*
 * Flag values.
 */
#define	DQ_LOCK		0x01		/* initial record load pending */
#define	DQ_INVALID	0x02		/* load failed (skip cached key) */
#define	DQ_MOD		0x04		/* this quota modified since read */
#define	DQ_FAKE		0x08		/* no limits here, just usage */
#define	DQ_BLKS		0x10		/* has been warned about blk limit */
#define	DQ_INODS	0x20		/* has been warned about inode limit */
#define	DQ_SYNC		0x40		/* snapshot write in progress */
#define	DQ_REVALIDATE	0x80		/* load crossed a policy change */

/*
 * Shorthand notation.
 */
#define	dq_bhardlimit	dq_dqb.dqb_bhardlimit
#define	dq_bsoftlimit	dq_dqb.dqb_bsoftlimit
#define	dq_curblocks	dq_dqb.dqb_curblocks
#define	dq_ihardlimit	dq_dqb.dqb_ihardlimit
#define	dq_isoftlimit	dq_dqb.dqb_isoftlimit
#define	dq_curinodes	dq_dqb.dqb_curinodes
#define	dq_btime	dq_dqb.dqb_btime
#define	dq_itime	dq_dqb.dqb_itime

/*
 * If the system has never checked for a quota for this file, then it is
 * set to NODQUOT.  Once a write attempt is made the inode pointer is set
 * to reference a dquot structure.
 */
#define	NODQUOT		NULL

static void dq_policy_advance(struct ufsmount *, int);

void	dqref(struct dquot *);
void	dqrele(struct vnode *, struct dquot *);
int	dqsync(struct vnode *, struct dquot *);
static void dqput(struct dquot *);
static int dqfile_sync(struct vnode *);
static int dqfile_retire(struct vnode *);

#ifdef DIAGNOSTIC
void	chkdquot(struct inode *);
#endif

int	getquota(struct mount *, u_long, int, caddr_t);
int	quotaon(struct proc *, struct mount *, int, struct vnode *);
int	setquota(struct mount *, u_long, int, caddr_t);
int	setuse(struct mount *, u_long, int, caddr_t);


int dqget(struct vnode *, u_long, struct ufsmount *, int,
	       struct dquot **);

int     quotaon_vnode(struct vnode *, void *);
int     quotaoff_vnode(struct vnode *, void *);

/*
 * Quota name to error message mapping.
 */
static char *quotatypes[] = INITQFNAMES;

/* Protects hash entries, reference counts and the list of unused records. */
static struct mutex dqcache_mtx = MUTEX_INITIALIZER(IPL_NONE);

/*
 * Obtain a reference to a dquot.
 */
void
dqref(struct dquot *dq)
{
	/*
	 * This caller already has a reference. Only a hash lookup may acquire
	 * the first reference to an idle record.
	 */
	mtx_enter(&dqcache_mtx);
	KASSERT(dq->dq_cnt > 0);
	dq->dq_cnt++;
	mtx_leave(&dqcache_mtx);
}

/*
 * Set up the quotas for an inode.
 *
 * This routine completely defines the semantics of quotas.
 * If other criterion want to be used to establish quotas, the
 * MAXQUOTAS value in quotas.h should be increased, and the
 * additional dquots set up here.
 */
int
getinoquota(struct inode *ip)
{
	struct ufsmount *ump = ip->i_ump;
	struct vnode *vp = ITOV(ip);
	struct dquot *dq;
	u_long id;
	int error, type;
	int held;

	/*
	 * A disabled policy needs no attachment or callback. Never wait here.
	 */
	if (!rw_write_held(&ump->um_quotactllock) &&
	    rw_enter(&ump->um_quotactllock,
	    RW_READ | RW_NOSLEEP | RW_DUPOK) == 0) {
		for (type = 0; type < MAXQUOTAS; type++) {
			if (ump->um_quotas[type] != NULL)
				break;
		}
		rw_exit_read(&ump->um_quotactllock);
		if (type == MAXQUOTAS)
			return 0;
	}
	held = vfs_kernel_enter();
	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(vp) != 0);
	for (type = 0; type < MAXQUOTAS; type++) {
retry:
		if (ip->i_dquot[type] != NODQUOT)
			continue;
		id = type == USRQUOTA ? DIP(ip, uid) : DIP(ip, gid);
		error = dqget(vp, id, ump, type, &dq);
		if (error != 0) {
			if (error != EINVAL)
				goto done;
			continue;
		}
		/*
		 * uid/gid normally cannot move under the caller's vnode lock.
		 */
		if (id != (type == USRQUOTA ? DIP(ip, uid) : DIP(ip, gid))) {
			dqrele(vp, dq);
			goto retry;
		}
		/*
		 * Shared vnode callers may have attached
		 * the same quota meanwhile.
		 */
		if (ip->i_dquot[type] == NODQUOT)
			ip->i_dquot[type] = dq;
		else
			dqrele(vp, dq);
	}
	error = 0;
done:
	if (held)
		KERNEL_UNLOCK();
	return (error);
}

/*
 * Update disk usage, and take corrective action.
 */
/*
 * dq_mtx protects all mutable quota fields, including dirty, sync and warning
 * flags. dqcache_mtx protects the keys, references and free list. Inode quota
 * attachments and mount policy require the kernel lock. Callers hold inode or
 * reservation references throughout. Nested dquot locks are taken once each in
 * increasing address order. No cylinder group lock, summary lock or quota I/O
 * is nested here.
 */
#define DQ_WARN_HARD	1
#define DQ_WARN_SOFT	2
#define DQ_WARN_TIME	3

static int
dq_dirty(struct dquot *dq)
{
	int dirty;

	mtx_enter(&dq->dq_mtx);
	dirty = (dq->dq_flags & (DQ_MOD | DQ_SYNC)) != 0;
	mtx_leave(&dq->dq_mtx);
	return dirty;
}

/* Accounting cannot use a cached record until its disk read completes. */
static int
dq_ready(struct dquot *dq, int *retry)
{
	int error;

	mtx_enter(&dq->dq_mtx);
	while (dq->dq_flags & DQ_LOCK)
		msleep_nsec(dq, &dq->dq_mtx, PINOD + 1, "dqread", INFSLP);
	error = dq->dq_error;
	*retry = (dq->dq_flags & DQ_REVALIDATE) != 0;
	mtx_leave(&dq->dq_mtx);
	return error;
}

static void
dq_warn(struct ufsmount *ump, int type, int inodes, int warning)
{
	const char *kind = inodes ? "inode" : "disk";

	/*
	 * Release all dquot mutexes before writing to the tty. The write can
	 * sleep.
	 */
	KERNEL_ASSERT_LOCKED();
	if (warning == DQ_WARN_HARD)
		uprintf("\n%s: write failed, %s %s limit reached\n",
		    ump->um_mountp->mnt_stat.f_mntonname, quotatypes[type], kind);
	else if (warning == DQ_WARN_SOFT)
		uprintf("\n%s: warning, %s %s quota exceeded\n",
		    ump->um_mountp->mnt_stat.f_mntonname, quotatypes[type], kind);
	else if (warning == DQ_WARN_TIME)
		uprintf("\n%s: write failed, %s %s quota exceeded for too long\n",
		    ump->um_mountp->mnt_stat.f_mntonname, quotatypes[type], kind);
}

/*
 * All selected quotas are checked before any is charged, so a failed group
 * quota cannot leave a user debit. Only changes to usage and grace times are
 * marked dirty. Privileged callers bypass limits but still initialize grace
 * times. The invoking credential determines privilege and warnings. uid
 * identifies the inode charged and must not substitute for that credential.
 */
static int
dq_change(struct ufsmount *ump, uid_t uid, struct dquot **records,
    u_int64_t amount, int inodes, int release, struct ucred *cred,
    enum ufs_quota_flags flags)
{
	struct dquot *ordered[MAXQUOTAS], *selected[MAXQUOTAS], *dq, *tmp;
	u_int64_t next[MAXQUOTAS], delta;
	u_int32_t cur, hard, soft, deadline, dates[MAXQUOTAS];

	time_t grace[MAXQUOTAS], now;
	int warnings[MAXQUOTAS] = { 0 };
	int count = 0, enforce, notify, error = 0, i, j, k;
	u_int warnbit = inodes ? DQ_INODS : DQ_BLKS;
	int held;

	if (amount == 0)
		return 0;
	for (i = 0; i < MAXQUOTAS; i++) {
		if (!(flags & (1U << i)) && records[i] != NODQUOT)
			break;
	}
	if (i == MAXQUOTAS)
		return 0;
	held = vfs_kernel_enter();
	KERNEL_ASSERT_LOCKED();

	/*
	 * Sample mount policy and caller state before taking quota mutexes.
	 */
	enforce = !release && !(flags & UFS_QUOTA_FORCE) &&
	    cred != NOCRED && cred->cr_uid != 0;
	notify = enforce && uid == cred->cr_uid;
	for (i = 0; i < MAXQUOTAS; i++) {
		selected[i] = flags & (1U << i) ? NODQUOT : records[i];
		grace[i] = inodes ? ump->um_itime[i] : ump->um_btime[i];
		if ((dq = selected[i]) == NODQUOT)
			continue;
		for (j = 0; j < count && ordered[j] != dq; j++)
			;
		if (j != count)
			continue;
		ordered[count++] = dq;
	}

	/* With no applicable quota, no mutex or kernel lock is needed. */
	if (count == 0)
		goto done;
	for (i = 1; i < count; i++) {
		tmp = ordered[i];
		for (j = i; j > 0 &&
		    (uintptr_t)ordered[j - 1] > (uintptr_t)tmp; j--)
			ordered[j] = ordered[j - 1];
		ordered[j] = tmp;
	}
	for (i = 0; i < count; i++)
		mtx_enter(&ordered[i]->dq_mtx);
	now = gettime();
	for (i = 0; i < count; i++) {
		dq = ordered[i];
		KASSERT((dq->dq_flags & (DQ_LOCK | DQ_INVALID)) == 0);
		/*
		 * A quota file used for both types can name one cached record.
		 */
		delta = 0;
		k = -1;
		for (j = 0; j < MAXQUOTAS; j++) {
			if (selected[j] != dq)
				continue;
			if (k == -1)
				k = j;
			if (amount > UINT64_MAX - delta) {
				error = EDQUOT;
				goto out;
			}
			delta += amount;
		}
		KASSERT(k != -1);
		cur = inodes ? dq->dq_curinodes : dq->dq_curblocks;
		hard = inodes ? dq->dq_ihardlimit : dq->dq_bhardlimit;
		soft = inodes ? dq->dq_isoftlimit : dq->dq_bsoftlimit;
		deadline = inodes ? dq->dq_itime : dq->dq_btime;
		dates[i] = deadline;
		if (release) {
			next[i] = delta >= cur ? 0 : cur - delta;
			continue;
		}
		/* A charge must fit in the 32-bit on-disk counter. */
		if (delta > UINT32_MAX - cur) {
			error = EDQUOT;
			goto out;
		}
		/*
		 * Deny an allocation that reaches the hard limit. Start
		 * the grace period on crossing the soft limit and deny
		 * further allocations once that period has expired.
		 */
		next[i] = cur + delta;
		if (enforce && hard && next[i] >= hard) {
			if (notify && !(dq->dq_flags & warnbit)) {
				dq->dq_flags |= warnbit;
				warnings[k] = DQ_WARN_HARD;
			}
			error = EDQUOT;
			goto out;
		}
		if (!soft || next[i] < soft)
			continue;
		if (cur < soft) {
			dates[i] = now + grace[k];
			if (notify)
				warnings[k] = DQ_WARN_SOFT;
		} else if (enforce && now > deadline) {
			if (notify && !(dq->dq_flags & warnbit)) {
				dq->dq_flags |= warnbit;
				warnings[k] = DQ_WARN_TIME;
			}
			error = EDQUOT;
			goto out;
		}
	}

	/*
	 * No wait, callback or unowned recheck separates validation and debit.
	 */
	for (i = 0; i < count; i++) {
		dq = ordered[i];
		cur = inodes ? dq->dq_curinodes : dq->dq_curblocks;
		deadline = inodes ? dq->dq_itime : dq->dq_btime;
		if (cur != next[i] || deadline != dates[i]) {
			if (inodes) {
				dq->dq_curinodes = next[i];
				dq->dq_itime = dates[i];
			} else {
				dq->dq_curblocks = next[i];
				dq->dq_btime = dates[i];
			}
			dq->dq_flags |= DQ_MOD;
		}
		if (release && (dq->dq_flags & warnbit))
			dq->dq_flags &= ~warnbit;
	}
out:
	for (i = count; i > 0; i--)
		mtx_leave(&ordered[i - 1]->dq_mtx);

	/*
	 * Do not announce a soft crossing if another quota refused the debit.
	 */
	for (i = 0; i < MAXQUOTAS; i++) {
		if (warnings[i] && !(error && warnings[i] == DQ_WARN_SOFT))
			dq_warn(ump, i, inodes, warnings[i]);
	}
done:
	if (held)
		KERNEL_UNLOCK();
	return (error);
}

int
ufs_quota_alloc_blocks2(struct inode *ip, daddr_t change,
    struct ucred *cred, enum ufs_quota_flags flags)
{
#ifdef DIAGNOSTIC
	chkdquot(ip);
#endif
	KASSERT(change >= 0);
	return dq_change(ip->i_ump, DIP(ip, uid), ip->i_dquot, change,
	    0, 0, cred, flags);
}

int
ufs_quota_free_blocks2(struct inode *ip, daddr_t change,
    struct ucred *cred, enum ufs_quota_flags flags)
{
	KASSERT(VOP_ISLOCKED(ITOV(ip)) == LK_EXCLUSIVE);
	KASSERT(change >= 0);
	return dq_change(ip->i_ump, DIP(ip, uid), ip->i_dquot, change,
	    0, 1, cred, flags);
}

int
ufs_quota_alloc_inode2(struct inode *ip, struct ucred *cred,
    enum ufs_quota_flags flags)
{
#ifdef DIAGNOSTIC
	chkdquot(ip);
#endif
	return dq_change(ip->i_ump, DIP(ip, uid), ip->i_dquot, 1,
	    1, 0, cred, flags);
}

int
ufs_quota_free_inode2(struct inode *ip, struct ucred *cred,
    enum ufs_quota_flags flags)
{
	KASSERT(VOP_ISLOCKED(ITOV(ip)) == LK_EXCLUSIVE);
	return dq_change(ip->i_ump, DIP(ip, uid), ip->i_dquot, 1,
	    1, 1, cred, flags);
}

/*
 * The FFS allocation reference excludes concurrent quota-file policy changes.
 * Accounting starts after both quota records have been loaded. The reservation
 * holds their references until attach or cancellation. Quota waits and charges
 * run without a cylinder group lock.
 */
int
ufs_quota_inode_reserve(struct inode *pip, uid_t uid, gid_t gid,
    struct ucred *cred, struct ufs_quota_reservation *qr)
{
	u_long ids[MAXQUOTAS];
	int i, error;
	int held;

	/* The FFS operation reference excludes quota configuration changes. */
	KASSERT(VOP_ISLOCKED(ITOV(pip)) == LK_EXCLUSIVE);
	for (i = 0; i < MAXQUOTAS; i++) {
		if (READ_ONCE(pip->i_ump->um_quotas[i]) != NULL)
			break;
	}
	if (i == MAXQUOTAS) {
		memset(qr, 0, sizeof(*qr));
		return 0;
	}

	held = vfs_kernel_enter();
	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(ITOV(pip)) == LK_EXCLUSIVE);
	memset(qr, 0, sizeof(*qr));
	ids[USRQUOTA] = uid;
	ids[GRPQUOTA] = gid;
	for (i = 0; i < MAXQUOTAS; i++) {
		error = dqget(ITOV(pip), ids[i], pip->i_ump, i,
		    &qr->qr_dquot[i]);
		if (error != 0 && error != EINVAL)
			goto fail;
	}

	error = dq_change(pip->i_ump, uid, qr->qr_dquot, 1, 1, 0, cred, 0);
	if (error)
		goto fail;
	for (i = 0; i < MAXQUOTAS; i++) {
		if (qr->qr_dquot[i] != NODQUOT)
			qr->qr_charged |= 1U << i;
	}
	error = 0;
	goto done;

fail:
	ufs_quota_inode_cancel(pip, qr);
done:
	if (held)
		KERNEL_UNLOCK();
	return (error);
}

/* The inode takes over the references and charge from the reservation. */
void
ufs_quota_inode_attach(struct inode *ip, struct ufs_quota_reservation *qr)
{
	int i;

	KASSERT(VOP_ISLOCKED(ITOV(ip)) == LK_EXCLUSIVE);

	for (i = 0; i < MAXQUOTAS; i++) {
		KASSERT(ip->i_dquot[i] == NODQUOT);
		KASSERT(qr->qr_dquot[i] == NODQUOT ||
		    (qr->qr_charged & (1U << i)) != 0);
		ip->i_dquot[i] = qr->qr_dquot[i];
		qr->qr_dquot[i] = NODQUOT;
	}
	qr->qr_charged = 0;
}

void
ufs_quota_inode_cancel(struct inode *pip, struct ufs_quota_reservation *qr)
{
	struct dquot *dq;
	int i;
	int held;

	for (i = 0; i < MAXQUOTAS; i++) {
		if (qr->qr_dquot[i] != NODQUOT)
			break;
	}
	if (i == MAXQUOTAS) {
		KASSERT(qr->qr_charged == 0);
		return;
	}

	held = vfs_kernel_enter();
	KERNEL_ASSERT_LOCKED();
	if (qr->qr_charged != 0) {
		(void)dq_change(pip->i_ump, DIP(pip, uid), qr->qr_dquot,
		    1, 1, 1, NOCRED,
		    (enum ufs_quota_flags)(~qr->qr_charged &
		    ((1U << MAXQUOTAS) - 1)));
		qr->qr_charged = 0;
	}
	for (i = 0; i < MAXQUOTAS; i++) {
		dq = qr->qr_dquot[i];
		qr->qr_dquot[i] = NODQUOT;
		dqrele(ITOV(pip), dq);
	}
	if (held)
		KERNEL_UNLOCK();
}

#ifdef DIAGNOSTIC
/*
 * On filesystems with quotas enabled, it is an error for a file to change
 * size and not to have a dquot structure associated with it.
 */
void
chkdquot(struct inode *ip)
{
	struct ufsmount *ump = ip->i_ump;
	int i;
	struct vnode *vp = ITOV(ip);

	if (!VOP_ISLOCKED(vp)) 
		panic ("chkdquot: vnode is not locked");
		
	for (i = 0; i < MAXQUOTAS; i++) {
		if (READ_ONCE(ump->um_quotas[i]) == NULL ||
		    (READ_ONCE(ump->um_qflags[i]) & (QTF_OPENING|QTF_CLOSING)))
			continue;
		if (ip->i_dquot[i] == NODQUOT) {
			vprint("chkdquot: missing dquot", ITOV(ip));
			panic("missing dquot");
		}
	}
}
#endif

/*
 * Code to process quotactl commands.
 */

int
quotaon_vnode(struct vnode *vp, void *arg) 
{
	int error;

	if (vp->v_type == VNON || vp->v_writecount == 0)
		return (0);

	if (vget(vp, LK_EXCLUSIVE)) {
		return (0);
	}

	error = getinoquota(VTOI(vp));
	vput(vp);
	
	return (error);
}

/*
 * Q_QUOTAON - set up a quota file for a particular file system.
 */
#if defined(FFS) || defined(MFS)
static int quotaon_work(struct proc *, struct mount *, int, struct vnode *);

int
quotaon(struct proc *p, struct mount *mp, int type, struct vnode *vp)
{
	int error;

	/*
	 * Quota policy changes wait for allocations already running without a
	 * charge.
	 */
	ffs_cgcache_block(mp);
	error = quotaon_work(p, mp, type, vp);
	ffs_cgcache_unblock(mp);
	return error;
}

static int
quotaon_work(struct proc *p, struct mount *mp, int type, struct vnode *vp)
#else
int
quotaon(struct proc *p, struct mount *mp, int type, struct vnode *vp)
#endif
{
	struct ufsmount *ump = VFSTOUFS(mp);
	struct vnode **vpp;
	struct dquot *dq;
	int error;

#ifdef DIAGNOSTIC
	if (!vfs_isbusy(mp))
		panic ("quotaon: mount point not busy");
#endif

	vpp = &ump->um_quotas[type];
	if (vp->v_type != VREG) {
		(void) vn_close(vp, FREAD|FWRITE, p->p_ucred, p);
		return (EACCES);
	}
	/*
	 * UPC writes data through before returning. A quota file on another
	 * mount can write through vnd back to a locked quota inode.
	 * Refuse cross-mount quota files before replacing an existing quota
	 * file or its credentials.
	 */
	if (vp->v_mount != mp && uvm_pc_enabled(vp)) {
		(void) vn_close(vp, FREAD|FWRITE, p->p_ucred, p);
		return (EOPNOTSUPP);
	}

	/*
	 * Update the vnode and ucred for quota file updates
	 */
	if (*vpp != vp) {
#ifdef UPC
		/*
		 * The new quota file is claimed before the old configuration
		 * is replaced.
		 */
		vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
		error = vn_backing_claim(vp);
		VOP_UNLOCK(vp);
		if (error != 0) {
			(void) vn_close(vp, FREAD|FWRITE, p->p_ucred, p);
			return (error);
		}
#endif
		error = quotaoff(p, mp, type);
		if (error != 0) {
#ifdef UPC
			vn_backing_release(vp);
#endif
			(void)vn_close(vp, FREAD|FWRITE, p->p_ucred, p);
			return error;
		}
#if defined(FFS) || defined(MFS)
		/*
		 * Opening the quota file may sleep. Check for reservations
		 * again before installing it.
		 */
		ffs_cgcache_block(mp);
		ffs_cgcache_unblock(mp);
#endif
		dq_policy_advance(ump, type);
		KASSERT(vp->v_quota_refs != UINT_MAX);
		vp->v_quota_refs++;
		*vpp = vp;
		crhold(p->p_ucred);
		ump->um_cred[type] = p->p_ucred;
	} else {
		struct ucred *ocred = ump->um_cred[type];

		(void) vn_close(vp, FREAD|FWRITE, ocred, p);
		dq_policy_advance(ump, type);
		if (ocred != p->p_ucred) {
			crhold(p->p_ucred);
			ump->um_cred[type] = p->p_ucred;
			crfree(ocred);
		}
	}

	ump->um_qflags[type] |= QTF_OPENING;
	atomic_setbits_int(&mp->mnt_flag, MNT_QUOTA);
	vp->v_flag |= VSYSTEM;
	/*
	 * Set up the time limits for this quota.
	 */
	ump->um_btime[type] = MAX_DQ_TIME;
	ump->um_itime[type] = MAX_IQ_TIME;
	if (dqget(NULL, 0, ump, type, &dq) == 0) {
		mtx_enter(&dq->dq_mtx);
		if (dq->dq_btime > 0)
			ump->um_btime[type] = dq->dq_btime;
		if (dq->dq_itime > 0)
			ump->um_itime[type] = dq->dq_itime;
		mtx_leave(&dq->dq_mtx);
		dq_policy_advance(ump, type);
		dqrele(NULL, dq);
	}
	/*
	 * Search vnodes associated with this mount point,
	 * adding references to quota file being opened.
	 * NB: only need to add dquot's for inodes being modified.
	 */
	error = vfs_mount_foreach_vnode(mp, quotaon_vnode, NULL);

	ump->um_qflags[type] &= ~QTF_OPENING;
	if (error)
		quotaoff(p, mp, type);
	return (error);
}

struct quotaoff_arg {
	struct proc *p;
	int type;
};

int
quotaoff_vnode(struct vnode *vp, void *arg) 
{
	struct quotaoff_arg *qa = (struct quotaoff_arg *)arg;
	struct inode *ip;
	struct dquot *dq;

	if (vp->v_type == VNON)
		return (0);

	if (vget(vp, LK_EXCLUSIVE))
		return (0);
	ip = VTOI(vp);
	dq = ip->i_dquot[qa->type];
	ip->i_dquot[qa->type] = NODQUOT;
	dqrele(vp, dq);
	vput(vp);
	return (0);
}

/*
 * Q_QUOTAOFF - turn off disk quotas for a filesystem.
 */
#if defined(FFS) || defined(MFS)
static int quotaoff_work(struct proc *, struct mount *, int);

int
quotaoff(struct proc *p, struct mount *mp, int type)
{
	int error;

	/* Nested quotaon replacement retains the outer closure. */
	ffs_cgcache_block(mp);
	error = quotaoff_work(p, mp, type);
	ffs_cgcache_unblock(mp);
	return error;
}

static int
quotaoff_work(struct proc *p, struct mount *mp, int type)
#else
int
quotaoff(struct proc *p, struct mount *mp, int type)
#endif
{
	struct vnode *qvp;
	struct ufsmount *ump = VFSTOUFS(mp);
	struct quotaoff_arg qa;
	int error;
	
#ifdef DIAGNOSTIC
	if (!vfs_isbusy(mp))
		panic ("quotaoff: mount point not busy");
#endif
	if ((qvp = ump->um_quotas[type]) == NULL)
		return (0);
	dq_policy_advance(ump, type);
	ump->um_qflags[type] |= QTF_CLOSING;
	/*
	 * Search vnodes associated with this mount point,
	 * deleting any references to quota file being closed.
	 */
	qa.p = p;
	qa.type = type;
	vfs_mount_foreach_vnode(mp, quotaoff_vnode, &qa);

	/* Final drain includes dirty records whose last inode has gone away. */
	vn_lock(qvp, LK_EXCLUSIVE | LK_RETRY);
	error = dqfile_sync(qvp);
	ump->um_quotas[type] = NULL;
	KASSERT(qvp->v_quota_refs > 0);
	if (--qvp->v_quota_refs == 0) {
		int retire_error = dqfile_retire(qvp);
		if (error == 0)
			error = retire_error;
	}
	VOP_UNLOCK(qvp);
#ifdef UPC
	vn_backing_release(qvp);
#endif
	{
		int close_error = vn_close(qvp, FREAD|FWRITE, p->p_ucred, p);
		if (error == 0)
			error = close_error;
	}
	crfree(ump->um_cred[type]);
	ump->um_cred[type] = NOCRED;
	ump->um_qflags[type] &= ~QTF_CLOSING;
	for (type = 0; type < MAXQUOTAS; type++)
		if (ump->um_quotas[type] != NULL)
			break;
	if (type == MAXQUOTAS)
		atomic_clearbits_int(&mp->mnt_flag, MNT_QUOTA);
	return (error);
}

/*
 * Q_GETQUOTA - return current values in a dqblk structure.
 */
int
getquota(struct mount *mp, u_long id, int type, caddr_t addr)
{
	struct dquot *dq;
	struct dqblk image;
	int error;

	if ((error = dqget(NULL, id, VFSTOUFS(mp), type, &dq)) != 0)
		return (error);
	mtx_enter(&dq->dq_mtx);
	image = dq->dq_dqb;
	mtx_leave(&dq->dq_mtx);
	error = copyout((caddr_t)&image, addr, sizeof(image));
#ifdef KTRACE
	if (error == 0) {
		struct proc *p = curproc;
		if (KTRPOINT(p, KTR_STRUCT))
			ktrquota(p, &image);
	}
#endif

	dqrele(NULL, dq);
	return (error);
}

/*
 * Q_SETQUOTA - assign an entire dqblk structure.
 */
int
setquota(struct mount *mp, u_long id, int type, caddr_t addr)
{
	struct dquot *dq;
	struct dquot *ndq;
	struct ufsmount *ump = VFSTOUFS(mp);
	struct dqblk newlim;
	int error;

	error = copyin(addr, (caddr_t)&newlim, sizeof (struct dqblk));
	if (error)
		return (error);
#ifdef KTRACE
	{
		struct proc *p = curproc;
		if (KTRPOINT(p, KTR_STRUCT))
			ktrquota(p, &newlim);
	}
#endif

	if ((error = dqget(NULL, id, ump, type, &ndq)) != 0)
		return (error);
	dq = ndq;
	mtx_enter(&dq->dq_mtx);
	/*
	 * Copy all but the current values.
	 * Reset time limit if previously had no soft limit or were
	 * under it, but now have a soft limit and are over it.
	 */
	newlim.dqb_curblocks = dq->dq_curblocks;
	newlim.dqb_curinodes = dq->dq_curinodes;
	if (dq->dq_id != 0) {
		newlim.dqb_btime = dq->dq_btime;
		newlim.dqb_itime = dq->dq_itime;
	}
	if (newlim.dqb_bsoftlimit &&
	    dq->dq_curblocks >= newlim.dqb_bsoftlimit &&
	    (dq->dq_bsoftlimit == 0 || dq->dq_curblocks < dq->dq_bsoftlimit))
		newlim.dqb_btime = gettime() + ump->um_btime[type];
	if (newlim.dqb_isoftlimit &&
	    dq->dq_curinodes >= newlim.dqb_isoftlimit &&
	    (dq->dq_isoftlimit == 0 || dq->dq_curinodes < dq->dq_isoftlimit))
		newlim.dqb_itime = gettime() + ump->um_itime[type];
	dq->dq_dqb = newlim;
	if (dq->dq_curblocks < dq->dq_bsoftlimit)
		dq->dq_flags &= ~DQ_BLKS;
	if (dq->dq_curinodes < dq->dq_isoftlimit)
		dq->dq_flags &= ~DQ_INODS;
	if (dq->dq_isoftlimit == 0 && dq->dq_bsoftlimit == 0 &&
	    dq->dq_ihardlimit == 0 && dq->dq_bhardlimit == 0)
		dq->dq_flags |= DQ_FAKE;
	else
		dq->dq_flags &= ~DQ_FAKE;
	dq->dq_flags |= DQ_MOD;
	mtx_leave(&dq->dq_mtx);
	dqrele(NULL, dq);
	return (0);
}

/*
 * Q_SETUSE - set current inode and block usage.
 */
int
setuse(struct mount *mp, u_long id, int type, caddr_t addr)
{
	struct dquot *dq;
	struct ufsmount *ump = VFSTOUFS(mp);
	struct dquot *ndq;
	struct dqblk usage;
	int error;

	error = copyin(addr, (caddr_t)&usage, sizeof (struct dqblk));
	if (error)
		return (error);
#ifdef KTRACE
	{
		struct proc *p = curproc;
		if (KTRPOINT(p, KTR_STRUCT))
			ktrquota(p, &usage);
	}
#endif

	if ((error = dqget(NULL, id, ump, type, &ndq)) != 0)
		return (error);
	dq = ndq;
	mtx_enter(&dq->dq_mtx);
	/*
	 * Reset time limit if have a soft limit and were
	 * previously under it, but are now over it.
	 */
	if (dq->dq_bsoftlimit && dq->dq_curblocks < dq->dq_bsoftlimit &&
	    usage.dqb_curblocks >= dq->dq_bsoftlimit)
		dq->dq_btime = gettime() + ump->um_btime[type];
	if (dq->dq_isoftlimit && dq->dq_curinodes < dq->dq_isoftlimit &&
	    usage.dqb_curinodes >= dq->dq_isoftlimit)
		dq->dq_itime = gettime() + ump->um_itime[type];
	dq->dq_curblocks = usage.dqb_curblocks;
	dq->dq_curinodes = usage.dqb_curinodes;
	if (dq->dq_curblocks < dq->dq_bsoftlimit)
		dq->dq_flags &= ~DQ_BLKS;
	if (dq->dq_curinodes < dq->dq_isoftlimit)
		dq->dq_flags &= ~DQ_INODS;
	dq->dq_flags |= DQ_MOD;
	mtx_leave(&dq->dq_mtx);
	dqrele(NULL, dq);
	return (0);
}



/*
 * Q_SYNC - sync quota files to disk.
 */
int
qsync(struct mount *mp)
{
	struct ufsmount *ump = VFSTOUFS(mp);
	struct vnode *files[MAXQUOTAS], *qvp;
	int i, j, count = 0, error, allerror = 0;

	KERNEL_ASSERT_LOCKED();

	/*
	 * Separate references keep the backing vnodes valid while their locks
	 * are acquired.
	 */
	for (i = 0; i < MAXQUOTAS; i++) {
		if ((qvp = ump->um_quotas[i]) == NULL)
			continue;
		for (j = 0; j < count && files[j] != qvp; j++)
			;
		if (j != count)
			continue;
		vref(qvp);
		files[count++] = qvp;
	}
	for (i = 0; i < count; i++) {
		qvp = files[i];
		vn_lock(qvp, LK_EXCLUSIVE | LK_RETRY);
		error = dqfile_sync(qvp);
		VOP_UNLOCK(qvp);
		vrele(qvp);
		if (allerror == 0)
			allerror = error;
	}
	return allerror;
}

/*
 * Code pertaining to management of the in-core dquot data structures.
 */
LIST_HEAD(dqhash, dquot) *dqhashtbl;
SIPHASH_KEY dqhashkey;
u_long dqhash;

/*
 * Dquot free list.
 */
#define	DQUOTINC	5	/* minimum free dquots desired */
TAILQ_HEAD(dqfreelist, dquot) dqfreelist = TAILQ_HEAD_INITIALIZER(dqfreelist);
long numdquot, desireddquot = DQUOTINC;

/*
 * A dirty record stays in the hash after its last reference. Only clean
 * records can be reused. A persistent write error therefore uses space in the
 * bounded cache without losing the record or looping during final release.
 * This helper does no I/O, even after a sync snapshot.
 */
static void
dqput(struct dquot *dq)
{
	mtx_enter(&dqcache_mtx);
	KASSERT(dq->dq_cnt > 0);
	if (--dq->dq_cnt == 0 && !dq_dirty(dq))
		TAILQ_INSERT_TAIL(&dqfreelist, dq, dq_freelist);
	mtx_leave(&dqcache_mtx);
}

/*
 * The exclusive quota vnode joins loaders and other snapshot writers.
 * Collect a finite set of retained dirty records before doing any I/O,
 * including records with no inode attachment. Release dqcache_mtx before
 * I/O.
 */
static int
dqfile_sync(struct vnode *qvp)
{
	struct dquot **records, *dq;
	size_t capacity, count = 0, i;
	u_long bucket;
	int error, allerror = 0;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(qvp) == LK_EXCLUSIVE);

	mtx_enter(&dqcache_mtx);
	capacity = numdquot;
	mtx_leave(&dqcache_mtx);
	if (capacity == 0)
		return 0;

	/*
	 * The vnode reference and exclusive lock keep the quota file valid.
	 * New matching records require its lock before insertion, so the
	 * sampled capacity bounds this census even if other caches grow. The
	 * cache and record mutexes protect selection and retained
	 * references.
	 */
	records = mallocarray(capacity, sizeof(*records), M_DQUOT, M_WAITOK);
	mtx_enter(&dqcache_mtx);
	for (bucket = 0; bucket <= dqhash; bucket++) {
		LIST_FOREACH(dq, &dqhashtbl[bucket], dq_hash) {
			if (dq->dq_vp != qvp ||
			    dq->dq_vpid != qvp->v_id)
				continue;
			mtx_enter(&dq->dq_mtx);
			if ((dq->dq_flags & (DQ_INVALID | DQ_LOCK)) == 0 &&
			    (dq->dq_flags & DQ_MOD) != 0) {
				/*
				 * Lock the quota vnode before inserting a new
				 * record.
				 */
				KASSERT(count < capacity);
				dq->dq_cnt++;
				records[count++] = dq;
			}
			mtx_leave(&dq->dq_mtx);
		}
	}
	mtx_leave(&dqcache_mtx);
	for (i = 0; i < count; i++) {
		error = dqsync(qvp, records[i]);
		if (allerror == 0)
			allerror = error;
		dqput(records[i]);
	}
	free(records, M_DQUOT, capacity * sizeof(*records));
	return allerror;
}

/*
 * Q_QUOTAOFF is terminal for the requested configuration. Once the last
 * configuration has detached its inode references, discard any failed final
 * image explicitly and report EIO. A surviving configuration of the same
 * file instead keeps its dirty records live for a later retry. The exclusive
 * quota vnode lock excludes outstanding loads and writes before removal.
 */
static int
dqfile_retire(struct vnode *qvp)
{
	struct dquot *dq;
	u_long bucket;
	int error = 0;

	KERNEL_ASSERT_LOCKED();
	KASSERT(VOP_ISLOCKED(qvp) == LK_EXCLUSIVE);
	KASSERT(qvp->v_quota_refs == 0);

	mtx_enter(&dqcache_mtx);
	for (bucket = 0; bucket <= dqhash; bucket++) {
		LIST_FOREACH(dq, &dqhashtbl[bucket], dq_hash) {
			if (dq->dq_vp != qvp ||
			    dq->dq_vpid != qvp->v_id)
				continue;
			mtx_enter(&dq->dq_mtx);
			KASSERT((dq->dq_flags & (DQ_LOCK | DQ_SYNC)) == 0);
			if (dq->dq_flags & DQ_MOD) {
				error = EIO;
				if (dq->dq_cnt == 0)
					TAILQ_INSERT_TAIL(&dqfreelist, dq, dq_freelist);
			}
			dq->dq_flags &= ~DQ_MOD;
			dq->dq_flags |= DQ_INVALID;
			dq->dq_error = EINVAL;
			mtx_leave(&dq->dq_mtx);
		}
	}
	mtx_leave(&dqcache_mtx);
	return error;
}


/*
 * Initialize the quota system.
 */
void
ufs_quota_init(void)
{
	dqhashtbl = hashinit(initialvnodes, M_DQUOT, M_WAITOK, &dqhash);
	arc4random_buf(&dqhashkey, sizeof(dqhashkey));
}

/*
 * Obtain a dquot structure for the specified identifier and quota file
 * reading the information from the file if necessary.
 */
/*
 * The kernel lock protects the initial mount and caller checks. Vnode and
 * credential references remain valid during the cache lookup. Rechecking
 * policy requires the kernel lock. Drop the cache mutex before any vnode
 * callback or I/O.
 */
struct dq_lookup {
	struct ufsmount *ump;
	struct vnode *vp;
	struct ucred *cred;
	u_int64_t generation;
	u_long vpid;
	u_int32_t id;
	int type;
	time_t btime;
	time_t itime;
};



static void
dq_policy_advance(struct ufsmount *ump, int type)
{
	KERNEL_ASSERT_LOCKED();
	ump->um_qgeneration[type]++;
	KASSERT(ump->um_qgeneration[type] != 0);
}

static int
dq_policy_current(const struct dq_lookup *key)
{
	struct ufsmount *ump = key->ump;
	int type = key->type;

	KERNEL_ASSERT_LOCKED();

	return ump->um_qgeneration[type] == key->generation &&
	    ump->um_quotas[type] == key->vp && key->vp->v_id == key->vpid &&
	    (ump->um_qflags[type] & QTF_CLOSING) == 0;
}

static struct dquot *
dqcache_find(struct dqhash *head, const struct dq_lookup *key)
{
	struct dquot *dq;
	int invalid;

	MUTEX_ASSERT_LOCKED(&dqcache_mtx);

	LIST_FOREACH(dq, head, dq_hash) {
		if (dq->dq_id != key->id || dq->dq_vp != key->vp ||
		    dq->dq_vpid != key->vpid)
			continue;
		/* Take dqcache_mtx before dq_mtx when both are needed. */
		mtx_enter(&dq->dq_mtx);
		invalid = (dq->dq_flags & DQ_INVALID) != 0;
		mtx_leave(&dq->dq_mtx);
		if (invalid)
			continue;
		if (dq->dq_cnt == 0 && !dq_dirty(dq))
			TAILQ_REMOVE(&dqfreelist, dq, dq_freelist);
		dq->dq_cnt++;
		return dq;
	}
	return NODQUOT;
}

/*
 * The reservation was never attached. Its cleanup runs after dqcache_mtx is
 * released.
 */
static void
dqcache_discard(struct dquot *dq)
{
	if (dq == NULL)
		return;

	mtx_enter(&dqcache_mtx);
	KASSERT(dq->dq_cnt == 0 && numdquot > 0);
	numdquot--;
	mtx_leave(&dqcache_mtx);

	KERNEL_LOCK();
	if (dq->dq_cred != NOCRED)
		crfree(dq->dq_cred);
	KERNEL_UNLOCK();
	free(dq, M_DQUOT, sizeof(*dq));
}

/*
 * The cache mutex and dq_mtx suffice for lookup, waiting for a record and
 * updating its references. A miss takes the kernel lock for the filesystem
 * callback. The loader takes the quota vnode before setting DQ_LOCK. Otherwise
 * a thread holding that vnode could wait on the loader while the loader waits
 * for the vnode.
 */
static int
dqcache_get(struct vnode *vp, const struct dq_lookup *key, struct dquot **dqp,
    int *retry)
{
	SIPHASH_CTX ctx;
	struct dquot *dq, *spare = NULL;
	struct dqhash *head;
	struct dqblk image;
	struct iovec aiov;
	struct uio auio;
	int allocate, error, revalidate;

	SipHash24_Init(&ctx, &dqhashkey);
	SipHash24_Update(&ctx, &key->vp, sizeof(key->vp));
	SipHash24_Update(&ctx, &key->vpid, sizeof(key->vpid));
	SipHash24_Update(&ctx, &key->id, sizeof(key->id));
	head = &dqhashtbl[SipHash24_End(&ctx) & dqhash];
	for (;;) {
		mtx_enter(&dqcache_mtx);
		dq = dqcache_find(head, key);
		if (dq != NODQUOT) {
			mtx_leave(&dqcache_mtx);
			dqcache_discard(spare);
			error = dq_ready(dq, retry);
			if (error != 0 || *retry)
				dqrele(vp, dq);
			else
				*dqp = dq;
			return error;
		}
		if (spare == NULL) {
			allocate = 0;
			if (TAILQ_EMPTY(&dqfreelist) &&
			    numdquot >= desireddquot &&
			    numdquot < MAXQUOTAS * initialvnodes)
				desireddquot += DQUOTINC;
			if (numdquot < desireddquot) {
				/*
				 * The allocation may sleep, so its capacity is
				 * reserved in advance.
				 */
				numdquot++;
				allocate = 1;
			} else if ((spare = TAILQ_FIRST(&dqfreelist)) != NULL) {
				KASSERT(spare->dq_cnt == 0 && !dq_dirty(spare));
				TAILQ_REMOVE(&dqfreelist, spare, dq_freelist);
				LIST_REMOVE(spare, dq_hash);
			}
			mtx_leave(&dqcache_mtx);
			if (allocate) {
				spare = malloc(sizeof(*spare), M_DQUOT,
				    M_WAITOK | M_ZERO);
				spare->dq_cred = NOCRED;
				mtx_init_flags(&spare->dq_mtx, IPL_NONE, "dquot",
				    MTX_DUPOK);
			} else if (spare == NULL) {
				KERNEL_LOCK();
				tablefull("dquot");
				KERNEL_UNLOCK();
				return EUSERS;
			}
			/*
			 * After allocating or claiming an idle record, lookup
			 * must check the key again.
			 */
			continue;
		}
		mtx_leave(&dqcache_mtx);

		KERNEL_LOCK();
		if (vp != key->vp) {
			error = vn_lock(key->vp, LK_EXCLUSIVE | LK_RETRY);
			if (error != 0) {
				KERNEL_UNLOCK();
				dqcache_discard(spare);
				return error;
			}
		}
		if (!dq_policy_current(key)) {
			if (vp != key->vp)
				VOP_UNLOCK(key->vp);
			KERNEL_UNLOCK();
			dqcache_discard(spare);
			*retry = 1;
			return 0;
		}
		/*
		 * The spare is private, so credential
		 * disposal needs no cache lock.
		 */
		if (spare->dq_cred != NOCRED)
			crfree(spare->dq_cred);
		crhold(key->cred);
		spare->dq_cred = key->cred;
		mtx_enter(&dqcache_mtx);
		dq = dqcache_find(head, key);
		if (dq != NODQUOT) {
			mtx_leave(&dqcache_mtx);
			if (vp != key->vp)
				VOP_UNLOCK(key->vp);
			KERNEL_UNLOCK();
			dqcache_discard(spare);
			error = dq_ready(dq, retry);
			if (error != 0 || *retry)
				dqrele(vp, dq);
			else
				*dqp = dq;
			return error;
		}
		dq = spare;
		dq->dq_id = key->id;
		dq->dq_vp = key->vp;
		dq->dq_vpid = key->vpid;
		dq->dq_type = key->type;
		dq->dq_error = 0;
		dq->dq_flags = DQ_LOCK;
		dq->dq_cnt = 1;
		memset(&dq->dq_dqb, 0, sizeof(dq->dq_dqb));
		LIST_INSERT_HEAD(head, dq, dq_hash);
		mtx_leave(&dqcache_mtx);

		memset(&image, 0, sizeof(image));
		auio.uio_iov = &aiov;
		auio.uio_iovcnt = 1;
		aiov.iov_base = (caddr_t)&image;
		aiov.iov_len = sizeof(image);
		auio.uio_resid = sizeof(image);
		auio.uio_offset = (off_t)key->id * sizeof(image);
		auio.uio_segflg = UIO_SYSSPACE;
		auio.uio_rw = UIO_READ;
		auio.uio_procp = NULL;
		error = VOP_READ(key->vp, &auio, 0, key->cred);
		/*
		 * A newer-policy waiter must not consume
		 * this old pending image.
		 */
		revalidate = !dq_policy_current(key);
		if (error == 0 && auio.uio_resid != 0 &&
		    auio.uio_resid != sizeof(image))
			error = EIO;
		mtx_enter(&dq->dq_mtx);
		dq->dq_error = error;
		dq->dq_flags = (error || revalidate) ? DQ_INVALID : 0;
		if (revalidate)
			dq->dq_flags |= DQ_REVALIDATE;
		if (error == 0 && !revalidate) {
			dq->dq_dqb = image;
			if (dq->dq_isoftlimit == 0 && dq->dq_bsoftlimit == 0 &&
			    dq->dq_ihardlimit == 0 && dq->dq_bhardlimit == 0)
				dq->dq_flags |= DQ_FAKE;
			if (key->id != 0) {
				if (dq->dq_btime == 0)
					dq->dq_btime = gettime() + key->btime;
				if (dq->dq_itime == 0)
					dq->dq_itime = gettime() + key->itime;
			}
		}
		wakeup(dq);
		mtx_leave(&dq->dq_mtx);
		if (vp != key->vp)
			VOP_UNLOCK(key->vp);
		KERNEL_UNLOCK();
		*retry = revalidate;
		if (error != 0 || revalidate)
			dqrele(vp, dq);
		else
			*dqp = dq;
		return error;
	}
}

int
dqget(struct vnode *vp, u_long id, struct ufsmount *ump, int type,
    struct dquot **dqp)
{
	struct dq_lookup key;
	struct dquot *dq;
	int error, current, retry;

	KERNEL_ASSERT_LOCKED();

	*dqp = NODQUOT;
	if ((u_int)type >= MAXQUOTAS || id != (u_int32_t)id)
		return EINVAL;
	for (;;) {
		key.vp = ump->um_quotas[type];
		if (key.vp == NULL || (ump->um_qflags[type] & QTF_CLOSING))
			return EINVAL;
		key.vpid = key.vp->v_id;
		key.ump = ump;
		key.generation = ump->um_qgeneration[type];
		key.id = id;
		key.type = type;
		key.cred = ump->um_cred[type];
		key.btime = ump->um_btime[type];
		key.itime = ump->um_itime[type];
		vref(key.vp);
		crhold(key.cred);
		dq = NODQUOT;
		retry = 0;
		error = dqcache_get(vp, &key, &dq, &retry);
		/*
		 * The kernel lock protects mount quota policy and inode
		 * quota attachments.
		 */
		current = dq_policy_current(&key);
		if (!current && dq != NODQUOT)
			dqrele(vp, dq);
		crfree(key.cred);
		vrele(key.vp);
		if (!current || retry)
			continue;
		if (error == 0)
			*dqp = dq;
		return error;
	}
}

/*
 * Release a reference to a dquot.
 */
void
dqrele(struct vnode *vp, struct dquot *dq)
{
	int sync;

	if (dq == NODQUOT)
		return;
	mtx_enter(&dqcache_mtx);
	KASSERT(dq->dq_cnt > 0);
	sync = dq->dq_cnt == 1 && dq_dirty(dq);
	mtx_leave(&dqcache_mtx);
	/* At most one attempt: errors and concurrent redirty stay cached. */
	if (sync) {
		KERNEL_LOCK();
		(void)dqsync(vp, dq);
		KERNEL_UNLOCK();
	}
	dqput(dq);
}

/*
 * Update the disk quota in the quota file.
 */
int
dqsync(struct vnode *vp, struct dquot *dq)
{
	struct vnode *dqvp;
	struct dqblk dqb;
	struct iovec aiov;
	struct uio auio;
	int error;

	KERNEL_ASSERT_LOCKED();

	if (dq == NODQUOT)
		panic("dqsync: dquot");
	if (!dq_dirty(dq))
		return 0;
	if ((dqvp = dq->dq_vp) == NULL)
		panic("dqsync: file");
	if (vp != dqvp)
		vn_lock(dqvp, LK_EXCLUSIVE | LK_RETRY);
	mtx_enter(&dq->dq_mtx);
	/* A recursive release from this write must not resnapshot it. */
	if ((dq->dq_flags & DQ_MOD) == 0 ||
	    (dq->dq_flags & DQ_SYNC) != 0) {
		mtx_leave(&dq->dq_mtx);
		if (vp != dqvp)
			VOP_UNLOCK(dqvp);
		return 0;
	}
	KASSERT((dq->dq_flags & (DQ_LOCK | DQ_INVALID)) == 0);
	/*
	 * Quota-file I/O can allocate and charge this very record. Snapshot
	 * under dq_mtx, then release the mutex before the callback.
	 * Completion clears only DQ_SYNC: a newer DQ_MOD belongs to a
	 * subsequent snapshot. Failed or short output restores the attempted
	 * dirty generation.
	 */
	dqb = dq->dq_dqb;
	dq->dq_flags &= ~DQ_MOD;
	dq->dq_flags |= DQ_SYNC;
	mtx_leave(&dq->dq_mtx);
	auio.uio_iov = &aiov;
	auio.uio_iovcnt = 1;
	aiov.iov_base = (caddr_t)&dqb;
	aiov.iov_len = sizeof(dqb);
	auio.uio_resid = sizeof(dqb);
	auio.uio_offset = (off_t)dq->dq_id * sizeof(dqb);
	auio.uio_segflg = UIO_SYSSPACE;
	auio.uio_rw = UIO_WRITE;
	auio.uio_procp = NULL;
	error = VOP_WRITE(dqvp, &auio, IO_BACKING_FILE, dq->dq_cred);
	if (auio.uio_resid && error == 0)
		error = EIO;
	mtx_enter(&dq->dq_mtx);
	if (error != 0)
		dq->dq_flags |= DQ_MOD;
	dq->dq_flags &= ~DQ_SYNC;
	mtx_leave(&dq->dq_mtx);
	if (vp != dqvp)
		VOP_UNLOCK(dqvp);
	return error;
}

int
ufs_quota_delete(struct inode *ip)
{
	struct vnode *vp = ITOV(ip);
	int i;
	for (i = 0; i < MAXQUOTAS; i++) {
		if (ip->i_dquot[i] != NODQUOT) {
			dqrele(vp, ip->i_dquot[i]);
			ip->i_dquot[i] = NODQUOT;
		}
	}

	return (0);
}

/*
 * Do operations associated with quotas
 */
int
ufs_quotactl(struct mount *mp, int cmds, uid_t uid, caddr_t arg,
    struct proc *p)
{
	struct nameidata nd;
	struct mount *previous;
	struct vnode *qvp = NULL;
	int cmd, type, error;

	if (uid == -1)
		uid = p->p_ucred->cr_ruid;
	cmd = cmds >> SUBCMDSHIFT;

	switch (cmd) {
	case Q_SYNC:
		break;
	case Q_GETQUOTA:
		if (uid == p->p_ucred->cr_ruid)
			break;
		/* FALLTHROUGH */
	default:
		if ((error = suser(p)) != 0)
			return (error);
	}

	type = cmds & SUBCMDMASK;
	if ((u_int)type >= MAXQUOTAS)
		return (EINVAL);

	/* The quota file lookup can cross a different mount. */
	if (cmd == Q_QUOTAON) {
		NDINIT(&nd, 0, CN_MOUNTWAIT, UIO_USERSPACE, arg, p);
		error = vn_open(&nd, FREAD | FWRITE, 0);
		if (error != 0)
			return error;
		qvp = nd.ni_vp;
		VOP_UNLOCK(qvp);
	}
	/*
	 * The syscall holds the mount reference throughout the unlocked
	 * lookup.
	 */
	if (vfs_mount_read_wait(mp, NULL) != 0) {
		if (qvp != NULL)
			(void)vn_close(qvp, FREAD | FWRITE, p->p_ucred, p);
		return ENOENT;
	}
	previous = p->p_vfs_admitted;
	p->p_vfs_admitted = mp;
	/*
	 * um_quotactllock serializes administration across copyin, copyout and
	 * I/O. Inode accounting only tries a read lock when checking disabled
	 * policy. Waiting for it could deadlock with quotaoff waiting on those
	 * inodes. Unmount calls quotaoff with the mount locked exclusively.
	 */
	rw_enter_write(&VFSTOUFS(mp)->um_quotactllock);
 

	switch (cmd) {

	case Q_QUOTAON:
		error = quotaon(p, mp, type, qvp);
		break;

	case Q_QUOTAOFF:
		error = quotaoff(p, mp, type);
		break;

	case Q_SETQUOTA:
		error = setquota(mp, uid, type, arg) ;
		break;

	case Q_SETUSE:
		error = setuse(mp, uid, type, arg);
		break;

	case Q_GETQUOTA:
		error = getquota(mp, uid, type, arg);
		break;

	case Q_SYNC:
		error = qsync(mp);
		break;

	default:
		error = EINVAL;
		break;
	}

	rw_exit_write(&VFSTOUFS(mp)->um_quotactllock);
	p->p_vfs_admitted = previous;
	vfs_mount_read_leave(mp);
	return (error);
}
