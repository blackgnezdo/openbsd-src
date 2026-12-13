/*	$OpenBSD: vfs_cache.c,v 1.59 2026/11/08 08:42:55 miod Exp $	*/
/*	$NetBSD: vfs_cache.c,v 1.13 1996/02/04 02:18:09 christos Exp $	*/

/*
 * Copyright (c) 1989, 1993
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
 *	@(#)vfs_cache.c	8.3 (Berkeley) 8/22/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/lock.h>
#include <sys/namei.h>
#include <sys/atomic.h>
#include <sys/mount.h>
#include <sys/rwlock.h>
#include <sys/mutex.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif
#include <sys/errno.h>
#include <sys/pool.h>
#include <sys/percpu.h>
#include <sys/smr.h>
#include <uvm/uvmexp.h>

/*
 * Each parent shard protects its tree and LRU list. v_cache_dst_mtx protects
 * incoming links. Take shard mutexes in ascending order, then one destination
 * mutex, the free-list mutex if needed, and one vnode interlock. Release
 * destination, free-list and vnode mutexes before taking a parent shard. Cache
 * hold counts can change without sleeping.
 *
 * The vnode pointers and name are fixed while an entry is visible. Lockless
 * forward lookup uses the radix tree. SMR protects radix branches, removed
 * entries and reverse lookups from a vnode to its parent.
 */
#define NCHSHARDS 32
#define NCHBATCH 16
#define NCHRECLAIM 4
#define NCHSECOND 4
TAILQ_HEAD(nchlist, namecache);
TAILQ_HEAD(nchgarbage, namecache);
/*
 * Locks used to protect struct members in struct nchshard:
 *	s	ncs_mtx
 */
struct nchshard {
	struct mutex ncs_mtx;
	struct nchlist ncs_lru;		/* [s] */
	struct nchlist ncs_neg;		/* [s] */
};
static struct nchshard nchshards[NCHSHARDS];

/*
 * Updates hold only the selected CPU's statistics mutex at IPL_HIGH.
 * The static bucket remains valid across migration. A parent shard may
 * already be held. The snapshot takes one CPU
 * mutex at a time without acquiring any cache shard. The mutex also protects
 * 64-bit values on 32-bit ports.
 */
/*
 * Locks used to protect struct members in struct nchstats_cpu:
 *	s	ncs_mtx
 */
struct nchstats_cpu {
#ifdef MULTIPROCESSOR
	struct mutex ncs_mtx __aligned(CACHELINESIZE);
#else
	struct mutex ncs_mtx;
#endif
	struct nchstats ncs_stats;	/* [s] */
};
static struct nchstats_cpu nchstats_cpus[MAXCPUS];

/* Debug kernels count destination lock attempts and initial trylock misses. */
static inline int
cache_dst_enter(struct vnode *vp, int wait)
{
	if (!wait)
		return mtx_enter_try(&vp->v_cache_dst_mtx);
	mtx_enter(&vp->v_cache_dst_mtx);
	return 1;
}

/*
 * The count includes private entries, live entries and entries awaiting SMR.
 * Each CPU accumulates a signed delta with interrupts disabled. Allocation and
 * free can occur on different CPUs, so the estimate can be negative. For each
 * class, its maximum error is MAXCPUS * (NCHBATCH - 1). Update the global
 * count only when flushing deltas. Cache hits never touch it.
 */
/*
 * Locks used to protect struct members in struct nchbudget_cpu:
 *	c	current CPU at splhigh
 */
struct nchbudget_cpu {
#ifdef MULTIPROCESSOR
	long ncb_delta[2] __aligned(CACHELINESIZE);	/* [c] */
#else
	long ncb_delta[2];				/* [c] */
#endif
	u_int ncb_cursor;				/* [c] */
};
static struct nchbudget_cpu nchbudget_cpu[MAXCPUS];
static volatile u_long nchbudget[2];

/*
 * Names longer than NAMECACHE_MAXLEN are not cached. They occur
 * infrequently and are usually not useful to retain.
 *
 * Upon reaching the last segment of a path, if the reference
 * is for DELETE, or NOCACHE is set (rewrite), and the
 * name is located in the cache, it will be dropped.
 */

/*
 * Structures associated with name caching.
 */
int doingcache = 1;			/* 1 => enable the cache */

struct pool nch_pool;
static volatile u_int nextvnodeid;

static u_int
cache_shard_index(struct vnode *vp)
{
	uintptr_t value = (uintptr_t)vp;

	return ((value >> 8) ^ (value >> 16)) & (NCHSHARDS - 1);
}

static struct nchshard *
cache_shard(struct vnode *vp)
{
	return (&nchshards[cache_shard_index(vp)]);
}

/* Interrupts stay disabled from CPU selection through the count update. */
static void
cache_budget_delta(struct nchbudget_cpu *cpu, int positive, int amount)
{
	long delta = cpu->ncb_delta[positive] + amount;

	if (delta >= NCHBATCH || delta <= -NCHBATCH) {
		atomic_add_long(&nchbudget[positive], (u_long)delta);
		delta = 0;
	}
	cpu->ncb_delta[positive] = delta;
}

static int
cache_limit(void)
{
	int limit = READ_ONCE(initialvnodes);

	return (limit);
}

/*
 * Only misses consult the atomic budgets. Skip insertion if no space is
 * available.
 */
static int
cache_charge(int positive)
{
	struct nchbudget_cpu *cpu;
	long estimate;
	int s, charged = 0, limit = cache_limit();

	if (limit <= 0)
		return (0);
	s = splhigh();
	cpu = &nchbudget_cpu[cpu_number()];
	estimate = (long)READ_ONCE(nchbudget[positive]) + cpu->ncb_delta[positive];
	if (estimate < limit) {
		cache_budget_delta(cpu, positive, 1);
		charged = 1;
	}
	splx(s);
	return (charged);
}

static void
cache_uncharge(int positive)
{
	int s;

	s = splhigh();
	cache_budget_delta(&nchbudget_cpu[cpu_number()], positive, -1);
	splx(s);
}

static inline int
namecache_compare(const struct namecache *n1, const struct namecache *n2)
{
	if (n1->nc_nlen == n2->nc_nlen)
		return (memcmp(n1->nc_name, n2->nc_name, n1->nc_nlen));
	else
		return (n1->nc_nlen - n2->nc_nlen);
}

RBT_PROTOTYPE(namecache_rb_cache, namecache, n_rbcache, namecache_compare);
RBT_GENERATE(namecache_rb_cache, namecache, n_rbcache, namecache_compare);

void
cache_tree_init(struct namecache_rb_cache *tree)
{
	RBT_INIT(namecache_rb_cache, tree);
}

/*
 * blow away a namecache entry
 */
enum nch_unlink_mode {
	NCH_UNLINK_WAIT,
	NCH_UNLINK_TRY,
	NCH_UNLINK_KEEPDST
};

/*
 * The parent shard protects live membership. Acquire the destination mutex
 * last.
 */
static int
cache_unlink(struct nchshard *shard, struct namecache *ncp,
    struct nchgarbage *garbage, enum nch_unlink_mode mode)
{
	struct vnode *vp = ncp->nc_vp;

	MUTEX_ASSERT_LOCKED(&shard->ncs_mtx);
	KASSERT(cache_shard(ncp->nc_dvp) == shard && READ_ONCE(ncp->nc_live));

	if (vp != NULL) {
		if (!cache_dst_enter(vp, mode != NCH_UNLINK_TRY))
			return (0);
		TAILQ_REMOVE(&vp->v_cache_dst, ncp, nc_me);
		if (mode != NCH_UNLINK_KEEPDST)
			mtx_leave(&vp->v_cache_dst_mtx);
		TAILQ_REMOVE(&shard->ncs_lru, ncp, nc_lru);
	} else
		TAILQ_REMOVE(&shard->ncs_neg, ncp, nc_neg);

	/* The old leaf becomes invalid before the new link is visible. */
	WRITE_ONCE(ncp->nc_live, 0);
	(void)cache_smr_remove(&ncp->nc_dvp->v_nc_smr, ncp, &ncp->nc_radix_gc);
	RBT_REMOVE(namecache_rb_cache, &ncp->nc_dvp->v_nc_tree, ncp);

	/*
	 * The tree's vnode hold must be gone before reclaim can pass the
	 * parent shard mutex.
	 */
	if (RBT_EMPTY(namecache_rb_cache, &ncp->nc_dvp->v_nc_tree))
		vdrop(ncp->nc_dvp);
	TAILQ_INSERT_TAIL(garbage, ncp, nc_gc);
	return (1);
}

/*
 * Vnode storage survives recycling, but its v_id can change without the parent
 * shard mutex. Both v_id values must still match after the target reference is
 * acquired.
 */
struct nchlookup {
	struct vnode *vp;
	u_long id;
	struct vget_state get;
	int prepared;
};

/*
 * Vnode storage and cache locks survive recycling. SMR protects the entry. The
 * parent shard mutex protects the nc_live check before its tree is accessed. A
 * vnode reference is needed before using the target.
 */

static void
cache_free(void *arg)
{
	struct namecache *ncp = arg;
	int positive = ncp->nc_vp != NULL;

	KASSERT(!ncp->nc_live);
	cache_smr_free_retired(&ncp->nc_radix_gc);
	pool_put(&nch_pool, ncp);
	cache_uncharge(positive);

}

static void
cache_dispose(struct nchgarbage *garbage)
{
	struct namecache *ncp;
	u_int i;

	if (TAILQ_EMPTY(garbage))
		return;
	SMR_ASSERT_NONCRITICAL();
	for (i = 0; i < NCHSHARDS; i++)
		MUTEX_ASSERT_UNLOCKED(&nchshards[i].ncs_mtx);
	while ((ncp = TAILQ_FIRST(garbage)) != NULL) {
		TAILQ_REMOVE(garbage, ncp, nc_gc);

		smr_call(&ncp->nc_smr, cache_free, ncp);
	}
}

static void
cache_stat(size_t offset)
{
	struct nchstats_cpu *cpu;
	u_int64_t *counter;

	cpu = &nchstats_cpus[cpu_number()];
	mtx_enter(&cpu->ncs_mtx);
	counter = (u_int64_t *)((char *)&cpu->ncs_stats + offset);
	(*counter)++;
	mtx_leave(&cpu->ncs_mtx);
}

/* Filesystem scan accounting never takes a parent shard. */
void
cache_nchstats_pass(struct vnode *dvp __unused, int found)
{
	cache_stat(found ? offsetof(struct nchstats, ncs_pass2) :
	    offsetof(struct nchstats, ncs_2passes));
}

void
cache_nchstats_terminal(int negative)
{
	cache_stat(negative ? offsetof(struct nchstats, ncs_neghits) :
	    offsetof(struct nchstats, ncs_goodhits));
}

/* Each CPU contribution is coherent. The sum is an interval snapshot. */
void
cache_nchstats(struct nchstats *snapshot)
{
	struct nchstats row;
	u_int i;

	memset(snapshot, 0, sizeof(*snapshot));
	for (i = 0; i < MAXCPUS; i++) {
		mtx_enter(&nchstats_cpus[i].ncs_mtx);
		row = nchstats_cpus[i].ncs_stats;
		mtx_leave(&nchstats_cpus[i].ncs_mtx);
#define NCH_SUM(field) snapshot->field += row.field
		NCH_SUM(ncs_goodhits);
		NCH_SUM(ncs_neghits);
		NCH_SUM(ncs_badhits);
		NCH_SUM(ncs_falsehits);
		NCH_SUM(ncs_miss);
		NCH_SUM(ncs_long);
		NCH_SUM(ncs_pass2);
		NCH_SUM(ncs_2passes);
		NCH_SUM(ncs_revhits);
		NCH_SUM(ncs_revmiss);
		NCH_SUM(ncs_dothits);
		NCH_SUM(ncs_dotdothits);
#undef NCH_SUM
	}
}

/*
 * The filesystem handles directory locking. SMR keeps the name valid until
 * the target vnode is pinned. An invalidated name stays on the lists until
 * replacement, eviction or purge.
 */
static int
cache_select_smr(struct vnode *dvp, struct componentname *cnp, u_long dvpid,
    int unlocked, struct nchlookup *result)
{
	struct namecache *ncp;
	struct vnode *vp;
	int error;

	SMR_ASSERT_CRITICAL();

	memset(result, 0, sizeof(*result));
	ncp = cache_smr_lookup(&dvp->v_nc_smr, cnp->cn_nameptr, cnp->cn_namelen);
	if (ncp == NULL || READ_ONCE(ncp->nc_live) != NCH_LIVE) {
		cache_stat(offsetof(struct nchstats, ncs_miss));
		return (-1);
	}

	vp = ncp->nc_vp;
	if (ncp->nc_dvp != dvp || ncp->nc_dvpid != dvpid ||
	    (vp != NULL && ncp->nc_vpid != READ_ONCE(vp->v_id))) {
		cache_stat(offsetof(struct nchstats, ncs_falsehits));
		goto withdraw;
	}
	if (!(cnp->cn_flags & MAKEENTRY) || (vp == NULL &&
	    cnp->cn_nameiop == CREATE && (cnp->cn_flags & ISLASTCN))) {
		cache_stat(offsetof(struct nchstats, ncs_badhits));
		goto withdraw;
	}

	if (vp != NULL && unlocked && vp != dvp) {
		if (vget_prepare_identity(vp, &result->get) != 0) {
			cache_stat(offsetof(struct nchstats, ncs_miss));
			return (-1);
		}
		result->prepared = 1;
		result->vp = vp;
	}

	membar_consumer();
	if (READ_ONCE(ncp->nc_live) != NCH_LIVE ||
	    dvpid != READ_ONCE(dvp->v_id) ||
	    (vp != NULL && ncp->nc_vpid != READ_ONCE(vp->v_id))) {
		cache_stat(offsetof(struct nchstats, ncs_falsehits));
		return (-1);
	}

	if (vp != NULL && vp != dvp && !unlocked) {
		/*
		 * A reference prevents recycling during the subsequent wait
		 * for the vnode lock.
		 */
		vnode_interlock_enter(vp);
		error = ncp->nc_vpid == READ_ONCE(vp->v_id) ?
		    vget_prepare(vp, LK_EXCLUSIVE, &result->get) : ENOENT;
		mtx_leave(&vp->v_interlock);
		if (error) {
			cache_stat(offsetof(struct nchstats, ncs_miss));
			return (-1);
		}
		result->prepared = 1;
	}

	if (!READ_ONCE(ncp->nc_referenced))
		WRITE_ONCE(ncp->nc_referenced, 1);
	if (vp == NULL) {
		cache_stat(offsetof(struct nchstats, ncs_neghits));
		return (ENOENT);
	}

	result->vp = vp;
	result->id = ncp->nc_vpid;
	return (0);

withdraw:
	(void)atomic_cas_uint(&ncp->nc_live, NCH_LIVE, NCH_STALE);
	return (-1);
}

/*
 * Look for a name in the cache.
 * dvp points to the directory to search. The componentname cnp holds
 * the information on the entry being sought, such as its length
 * and its name. If the lookup succeeds, vpp is set to point to the vnode
 * and an error of 0 is returned. If the lookup determines the name does
 * not exist (negative caching) an error of ENOENT is returned. If the
 * lookup misses, -1 is returned. CACHE_LOOKUP_RETRY means that the
 * directory was relocked so repeat the checks made under its lock.
 */
int
cache_lookup(struct vnode *dvp, struct vnode **vpp,
    struct componentname *cnp)
{
	struct nchlookup result;
	struct vnode *vp;
	u_long vpid, dvpid;
	int error, unlocked = 0;

#ifdef MULTIPROCESSOR
	unlocked = !_kernel_lock_held();
#endif
	*vpp = NULL;
	if (!READ_ONCE(doingcache)) {
		cnp->cn_flags &= ~MAKEENTRY;
		return (-1);
	}
	if (cnp->cn_namelen > NAMECACHE_MAXLEN) {
		cache_stat(offsetof(struct nchstats, ncs_long));
		cnp->cn_flags &= ~MAKEENTRY;
		return (-1);
	}
	smr_read_enter();
	dvpid = READ_ONCE(dvp->v_id);
	error = cache_select_smr(dvp, cnp, dvpid, unlocked, &result);
	smr_read_leave();
	/*
	 * On failure, return no target pointer after dropping the shard
	 * mutex.
	 */
	if (error != 0) {
		if (!result.prepared)
			return (error);
		/*
		 * Abort can take the ancestor's inode
		 * through last-reference cleanup.
		 */
		VOP_UNLOCK(dvp);
		cnp->cn_flags |= PDIRUNLOCK;
		vget_abort(result.vp, &result.get);
		error = vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
		if (error != 0)
			return (error);
		cnp->cn_flags &= ~PDIRUNLOCK;
		return (CACHE_LOOKUP_RETRY);
	}
	vp = result.vp;
	vpid = result.id;
	if (vp == dvp) {	/* lookup on "." */
		vref(dvp);
		error = 0;
	} else if (cnp->cn_flags & ISDOTDOT) {
		VOP_UNLOCK(dvp);
		cnp->cn_flags |= PDIRUNLOCK;
		error = vget_finish(vp, &result.get);
		/*
		 * If the above vget() succeeded and both LOCKPARENT and
		 * ISLASTCN is set, lock the directory vnode as well.
		 */
		if (!error && (~cnp->cn_flags & (LOCKPARENT|ISLASTCN)) == 0) {
			error = vn_lock(dvp, LK_EXCLUSIVE | LK_NOWAIT);
			if (error != 0) {
				vput(vp);
				error = vn_lock(dvp, LK_EXCLUSIVE | LK_RETRY);
				if (error != 0)
					return (error);
				cnp->cn_flags &= ~PDIRUNLOCK;
				return (CACHE_LOOKUP_RETRY);
			}
			cnp->cn_flags &= ~PDIRUNLOCK;
		}
	} else {
		error = vget_finish(vp, &result.get);
		/*
		 * If the above vget() failed or either of LOCKPARENT or
		 * ISLASTCN is set, unlock the directory vnode.
		 */
		if (error || (~cnp->cn_flags & (LOCKPARENT|ISLASTCN)) != 0) {
			VOP_UNLOCK(dvp);
			cnp->cn_flags |= PDIRUNLOCK;
		}
	}

	/*
	 * Check that the lock succeeded, and that the capability number did
	 * not change while we were waiting for the lock.
	 */
	if (error || vpid != READ_ONCE(vp->v_id) ||
	    dvpid != READ_ONCE(dvp->v_id)) {
		if (!error) {
			vput(vp);
			cache_stat(offsetof(struct nchstats, ncs_falsehits));
		} else
			cache_stat(offsetof(struct nchstats, ncs_badhits));
		/*
		 * The parent needs to be locked when we return to VOP_LOOKUP().
		 * The `.' case here should be extremely rare (if it can happen
		 * at all), so we don't bother optimizing out the unlock/relock.
		 */
		if (vp == dvp || error ||
		    (~cnp->cn_flags & (LOCKPARENT|ISLASTCN)) != 0) {
			if ((error = vn_lock(dvp, LK_EXCLUSIVE)) != 0)
				return (error);
			cnp->cn_flags &= ~PDIRUNLOCK;
		}
		return (CACHE_LOOKUP_RETRY);
	}

	cache_stat(offsetof(struct nchstats, ncs_goodhits));
	*vpp = vp;
	return (0);

}

/*
 * Scan cache looking for name of directory entry pointing at vp.
 *
 * Success fills dvpp, get and vpid with a reference to the parent.
 * The caller must finish or abort the prepared get after leaving the cache.
 *
 * If bufp is non-NULL, also place the name in the buffer which starts
 * at bufp, immediately before *bpp, and move bpp backwards to point
 * at the start of it. (Yes, this is a little baroque, but it's done
 * this way to cater to the whims of getcwd).
 *
 * Returns 0 on success, -1 on cache miss, positive errno on failure.
 * CACHE_LOOKUP_RETRY returns a prepared parent which the caller must abort
 * after releasing the child inode. No name bytes have been committed.
 *
 * No vnode lock is acquired under a cache mutex.
 */

static int
cache_revlookup_locked(struct vnode *vp, struct vnode **dvpp,
    struct vget_state *get, u_long *vpid, char **bpp, char *bufp)
{
	struct namecache *ncp;
	struct vnode *dvp;
	char *bp = NULL;

	MUTEX_ASSERT_LOCKED(&vp->v_cache_dst_mtx);
	TAILQ_FOREACH(ncp, &vp->v_cache_dst, nc_me) {
		if (READ_ONCE(ncp->nc_live) != NCH_LIVE || !ncp->nc_reverse ||
		    ncp->nc_vpid != READ_ONCE(vp->v_id))
			continue;
		dvp = ncp->nc_dvp;
		if (ncp->nc_dvpid != READ_ONCE(dvp->v_id))
			continue;
		if (bufp != NULL) {
			bp = *bpp - ncp->nc_nlen;
			if (bp <= bufp)
				return (ERANGE);
		}
		if (vget_prepare_identity(dvp, get) != 0)
			continue;
		*dvpp = dvp;
		/*
		 * The shard mutex must be released before aborting a get after
		 * v_id changes.
		 */
		if (ncp->nc_dvpid != READ_ONCE(dvp->v_id) ||
		    ncp->nc_vpid != READ_ONCE(vp->v_id))
			return (CACHE_LOOKUP_RETRY);
		*vpid = ncp->nc_dvpid;
		if (bufp != NULL) {
			memcpy(bp, ncp->nc_name, ncp->nc_nlen);
			*bpp = bp;
		}
		return (0);
	}
	return (-1);
}

int
cache_revlookup(struct vnode *vp, struct vnode **dvpp, struct vget_state *get,
    u_long *vpid, char **bpp, char *bufp)
{
	int error;

	memset(get, 0, sizeof(*get));
	*vpid = 0;
	*dvpp = NULL;
	if (!READ_ONCE(doingcache))
		return (-1);
	(void)cache_dst_enter(vp, 1);
	error = cache_revlookup_locked(vp, dvpp, get, vpid, bpp, bufp);
	mtx_leave(&vp->v_cache_dst_mtx);
	/*
	 * Returning the prepared get permits the caller to abort after
	 * dropping its cache locks.
	 */
	cache_stat(error == 0 ? offsetof(struct nchstats, ncs_revhits) :
	    offsetof(struct nchstats, ncs_revmiss));
	return (error);
}

/*
 * Add an entry to the cache
 */

/* A hint racing the scan can be lost. Neither side needs it for lifetime. */
static struct namecache *
cache_victim(struct nchshard *shard, int positive, u_int *rotated)
{
	struct namecache *ncp;
	u_int i;

	MUTEX_ASSERT_LOCKED(&shard->ncs_mtx);
	for (i = 0; ; i++) {
		ncp = positive ? TAILQ_FIRST(&shard->ncs_lru) :
		    TAILQ_FIRST(&shard->ncs_neg);
		if (ncp == NULL || i == NCHSECOND ||
		    READ_ONCE(ncp->nc_live) != NCH_LIVE ||
		    !READ_ONCE(ncp->nc_referenced))
			return (ncp);
		WRITE_ONCE(ncp->nc_referenced, 0);
		if (positive) {
			TAILQ_REMOVE(&shard->ncs_lru, ncp, nc_lru);
			TAILQ_INSERT_TAIL(&shard->ncs_lru, ncp, nc_lru);
		} else {
			TAILQ_REMOVE(&shard->ncs_neg, ncp, nc_neg);
			TAILQ_INSERT_TAIL(&shard->ncs_neg, ncp, nc_neg);
		}
		(*rotated)++;
	}
}

/*
 * When the budget is full, try one bounded scan and skip insertion if it
 * fails.
 */
static int
cache_reserve(struct vnode *dvp, int positive, struct nchgarbage *garbage)
{
	struct nchshard *shard, *local = cache_shard(dvp);
	struct namecache *victim;
	u_int i, first, rotated = 0;
	int s, charged;

	if (cache_charge(positive))
		return (1);
	/*
	 * Prefer the local LRU. Charge removed entries until the SMR grace
	 * period ends.
	 */
	mtx_enter(&local->ncs_mtx);
	victim = cache_victim(local, positive, &rotated);
	if (victim != NULL)
		(void)cache_unlink(local, victim, garbage, NCH_UNLINK_WAIT);
	charged = cache_charge(positive);
	mtx_leave(&local->ncs_mtx);
	if (charged || victim != NULL)
		goto out;
	s = splhigh();
	first = nchbudget_cpu[cpu_number()].ncb_cursor;
	nchbudget_cpu[cpu_number()].ncb_cursor += NCHRECLAIM;
	splx(s);
	for (i = 0; i < NCHRECLAIM; i++) {
		shard = &nchshards[(first + i) & (NCHSHARDS - 1)];
		if (shard == local || !mtx_enter_try(&shard->ncs_mtx))
			continue;
		victim = cache_victim(shard, positive, &rotated);
		if (victim != NULL && !cache_unlink(shard, victim, garbage, NCH_UNLINK_TRY))
			victim = NULL;
		charged = cache_charge(positive);
		mtx_leave(&shard->ncs_mtx);
		if (charged || victim != NULL)
			break;
	}
out:

	return (charged);
}

void
cache_enter(struct vnode *dvp, struct vnode *vp, struct componentname *cnp)
{
	struct nchgarbage garbage = TAILQ_HEAD_INITIALIZER(garbage);
	struct nchshard *shard = cache_shard(dvp);
	struct namecache *ncp, *duplicate;
	u_long dvid, vid;
	int positive = vp != NULL, keepdst = 0;

	if (!READ_ONCE(doingcache) || cnp->cn_namelen == 0 ||
	    cnp->cn_namelen > NAMECACHE_MAXLEN)
		return;

	dvid = READ_ONCE(dvp->v_id);
	vid = vp != NULL ? READ_ONCE(vp->v_id) : 0;
	if (!cache_reserve(dvp, positive, &garbage)) {
		cache_dispose(&garbage);
		return;
	}

	/* Allocation may sleep. The private charge bounds this reservation. */
	ncp = pool_get(&nch_pool, PR_WAITOK | PR_ZERO);
	ncp->nc_vp = vp;
	ncp->nc_vpid = vid;
	ncp->nc_dvp = dvp;
	ncp->nc_dvpid = dvid;
	ncp->nc_nlen = cnp->cn_namelen;
	memcpy(ncp->nc_name, cnp->cn_nameptr, ncp->nc_nlen);
	smr_init(&ncp->nc_smr);

	mtx_enter(&shard->ncs_mtx);
	if (dvid != READ_ONCE(dvp->v_id) ||
	    (vp != NULL && vid != READ_ONCE(vp->v_id)))
		goto refuse;
	/* Another thread may have entered the same name while we slept. */
	duplicate = RBT_FIND(namecache_rb_cache, &dvp->v_nc_tree, ncp);
	if (duplicate != NULL) {
		if (READ_ONCE(duplicate->nc_live) == NCH_LIVE)
			goto refuse;
		/*
		 * A new entry for the same target uses the same destination
		 * mutex.
		 */
		keepdst = vp != NULL && duplicate->nc_vp == vp;
		(void)cache_unlink(shard, duplicate, &garbage,
		    keepdst ? NCH_UNLINK_KEEPDST : NCH_UNLINK_WAIT);
	}

	if (vp != NULL && !keepdst)
		(void)cache_dst_enter(vp, 1);
	if (dvid != READ_ONCE(dvp->v_id) ||
	    (vp != NULL && vid != READ_ONCE(vp->v_id)))
		goto refuse_dst;

	/*
	 * All spellings enter the SMR index before the entry is marked live.
	 */
	if (!cache_smr_insert(&dvp->v_nc_smr, ncp)) {
		goto refuse_dst;
	}

	/* Do not put "." or ".." in the reverse map. */
	if (positive)
		ncp->nc_reverse = vp != dvp && vp->v_type == VDIR &&
		    (ncp->nc_nlen > 2 ||
		     (ncp->nc_nlen == 2 && ncp->nc_name[1] != '.') ||
		     (ncp->nc_nlen > 0 && ncp->nc_name[0] != '.'));
	if (RBT_EMPTY(namecache_rb_cache, &dvp->v_nc_tree))
		vhold(dvp);
	duplicate = RBT_INSERT(namecache_rb_cache, &dvp->v_nc_tree, ncp);
	if (duplicate != NULL)
		panic("cache_enter: duplicate publication");
	if (positive) {
		TAILQ_INSERT_TAIL(&shard->ncs_lru, ncp, nc_lru);
		TAILQ_INSERT_TAIL(&vp->v_cache_dst, ncp, nc_me);
		mtx_leave(&vp->v_cache_dst_mtx);
	} else
		TAILQ_INSERT_TAIL(&shard->ncs_neg, ncp, nc_neg);

	membar_producer();
	WRITE_ONCE(ncp->nc_live, NCH_LIVE);
	mtx_leave(&shard->ncs_mtx);

	cache_dispose(&garbage);
	return;

refuse_dst:
	if (vp != NULL)
		mtx_leave(&vp->v_cache_dst_mtx);
refuse:
	mtx_leave(&shard->ncs_mtx);
	pool_put(&nch_pool, ncp);
	cache_uncharge(positive);
	cache_dispose(&garbage);
}

/*
 * Name cache initialization, from vfs_init() when we are booting
 */
void
nchinit(void)
{
	u_int i;

	for (i = 0; i < MAXCPUS; i++)
		mtx_init(&nchstats_cpus[i].ncs_mtx, IPL_HIGH);
	for (i = 0; i < NCHSHARDS; i++) {
		/* Rename acquires unique parent indices in order. */
		mtx_init_flags(&nchshards[i].ncs_mtx, IPL_NONE, "nchshard", MTX_DUPOK);
		TAILQ_INIT(&nchshards[i].ncs_lru);
		TAILQ_INIT(&nchshards[i].ncs_neg);
	}
	pool_init(&nch_pool, sizeof(struct namecache), 0, IPL_NONE, PR_WAITOK,
	    "nchpl", NULL);
	cache_smr_bootstrap();

}

/* Invalidation covers every cached name that refers to the vnode. */
/*
 * Invalidation precedes the cache mutexes. Zero is reserved for an invalid
 * v_id.
 */
static void
cache_invalidate(struct vnode *vp)
{
	u_int id;

	do {
		id = atomic_inc_int_nv(&nextvnodeid);
	} while (id == 0);
	atomic_swap_uint(&vp->v_id, id);
	membar_sync();
}

static void
cache_purge_tree(struct vnode *vp, struct nchgarbage *garbage)
{
	struct nchshard *shard = cache_shard(vp);
	struct namecache *ncp, *next;

	MUTEX_ASSERT_LOCKED(&shard->ncs_mtx);
	RBT_FOREACH_SAFE(ncp, namecache_rb_cache, &vp->v_nc_tree, next) {
		if (ncp->nc_dvpid != READ_ONCE(vp->v_id))
			(void)cache_unlink(shard, ncp, garbage, NCH_UNLINK_WAIT);
	}
}

/*
 * The destination mutex protects collection of one bounded batch. SMR keeps
 * each entry alive until its parent shard can recheck membership. Drop all
 * list links before unlocking. Rescan for the next batch to include
 * intervening removals and invalidations.
 */
static void
cache_purge_dst(struct vnode *vp)
{
	struct nchgarbage garbage = TAILQ_HEAD_INITIALIZER(garbage);
	struct nchshard *shard;
	struct namecache *ncp, *batch[NCHBATCH];
	u_int count, i;

	for (;;) {
		count = 0;
		smr_read_enter();
		(void)cache_dst_enter(vp, 1);
		TAILQ_FOREACH(ncp, &vp->v_cache_dst, nc_me) {
			if (ncp->nc_vpid == READ_ONCE(vp->v_id))
				continue;
			batch[count++] = ncp;
			if (count == nitems(batch))
				break;
		}
		mtx_leave(&vp->v_cache_dst_mtx);

		for (i = 0; i < count; i++) {
			ncp = batch[i];
			shard = cache_shard(ncp->nc_dvp);
			mtx_enter(&shard->ncs_mtx);
			if (READ_ONCE(ncp->nc_live) &&
			    ncp->nc_vpid != READ_ONCE(vp->v_id))
				(void)cache_unlink(shard, ncp, &garbage, NCH_UNLINK_WAIT);
			mtx_leave(&shard->ncs_mtx);
		}

		smr_read_leave();
		cache_dispose(&garbage);
		if (count == 0)
			break;
	}
}

/*
 * The directory inode lock excludes insertion of this name. SMR keeps an
 * evicted entry allocated long enough to change its state.
 */
void
cache_withdraw_name(struct vnode *dvp, const char *name, u_int len)
{
	struct namecache *entry;

	smr_read_enter();
	entry = cache_smr_lookup(&dvp->v_nc_smr, name, len);
	if (entry != NULL)
		(void)atomic_cas_uint(&entry->nc_live, NCH_LIVE, NCH_STALE);
	smr_read_leave();
}

void
cache_purge(struct vnode *vp)
{
	struct nchgarbage garbage = TAILQ_HEAD_INITIALIZER(garbage);
	struct nchshard *shard = cache_shard(vp);

	cache_invalidate(vp);
	mtx_enter(&shard->ncs_mtx);
	cache_purge_tree(vp, &garbage);
	mtx_leave(&shard->ncs_mtx);
	cache_dispose(&garbage);
	cache_purge_dst(vp);
}

/* The caller retains all three vnodes across the consuming rename callback. */
void
cache_purge_rename(struct vnode *fdvp, struct vnode *tdvp, struct vnode *vp)
{
	struct nchgarbage garbage = TAILQ_HEAD_INITIALIZER(garbage);
	struct vnode *vnodes[3] = { fdvp, tdvp, vp };
	u_int index[3], i, j, value, count = 0;

	for (i = 0; i < nitems(vnodes); i++) {
		value = cache_shard_index(vnodes[i]);
		for (j = 0; j < count && index[j] < value; j++)
			continue;
		if (j < count && index[j] == value)
			continue;
		memmove(&index[j + 1], &index[j], (count - j) * sizeof(index[0]));
		index[j] = value;
		count++;
	}
	for (i = 0; i < count; i++)
		mtx_enter(&nchshards[index[i]].ncs_mtx);
	for (i = 0; i < nitems(vnodes); i++) {
		for (j = 0; j < i && vnodes[j] != vnodes[i]; j++)
			continue;
		if (j == i)
			cache_invalidate(vnodes[i]);
	}
	for (i = 0; i < nitems(vnodes); i++)
		cache_purge_tree(vnodes[i], &garbage);
	for (i = count; i > 0; i--)
		mtx_leave(&nchshards[index[i - 1]].ncs_mtx);
	cache_dispose(&garbage);
	for (i = 0; i < nitems(vnodes); i++)
		cache_purge_dst(vnodes[i]);
}

/* Purge this filesystem's names with the mount locked for unmount. */
void
cache_purgevfs(struct mount *mp)
{
	struct nchgarbage garbage = TAILQ_HEAD_INITIALIZER(garbage);
	struct nchshard *shard;
	struct namecache *ncp, *next;
	u_int i;

	KERNEL_ASSERT_LOCKED();
	rw_assert_wrlock(&mp->mnt_lock);
	/* The unmount writer excludes new entries for this mount. */
	for (i = 0; i < NCHSHARDS; i++) {
		shard = &nchshards[i];
		mtx_enter(&shard->ncs_mtx);
		TAILQ_FOREACH_SAFE(ncp, &shard->ncs_lru, nc_lru, next) {
			if (ncp->nc_dvp->v_mount == mp)
				(void)cache_unlink(shard, ncp, &garbage, NCH_UNLINK_WAIT);
		}
		TAILQ_FOREACH_SAFE(ncp, &shard->ncs_neg, nc_neg, next) {
			if (ncp->nc_dvp->v_mount == mp)
				(void)cache_unlink(shard, ncp, &garbage, NCH_UNLINK_WAIT);
		}
		mtx_leave(&shard->ncs_mtx);
		cache_dispose(&garbage);
	}
}
