/*	$OpenBSD: ufs_bmap.c,v 1.37 2021/12/12 09:14:59 visa Exp $	*/
/*	$NetBSD: ufs_bmap.c,v 1.3 1996/02/09 22:36:00 christos Exp $	*/

/*
 * Copyright (c) 1989, 1991, 1993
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
 *	@(#)ufs_bmap.c	8.6 (Berkeley) 1/21/94
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/proc.h>
#include <sys/pool.h>
#include <sys/vnode.h>
#include <sys/mount.h>
#include <sys/rwlock.h>
#ifdef MULTIPROCESSOR
#include <sys/mplock.h>
#endif
#include <sys/specdev.h>

#include <ufs/ufs/quota.h>
#include <ufs/ufs/inode.h>
#include <ufs/ufs/ufsmount.h>
#include <ufs/ufs/ufs_extern.h>

/*
 * The cache mutex serializes changes to the table. The inode lock protects
 * the size and block pointers while a mapping is resolved. The table mutex is
 * never held across mapping, I/O or sleep. A reader tries the sequence check
 * once and falls back to BMAP on a miss. The stored words fit in unsigned int
 * so ILP32 readers cannot tear a word.
 */
struct ufs_bmap_run {
	daddr_t br_first;
	daddr_t br_last;
	daddr_t br_disk;
};

CTASSERT(sizeof(u_int) == sizeof(u_int32_t));

static struct pool ufs_bmap_cache_pool;

void
ufs_bmap_init(void)
{
	pool_init(&ufs_bmap_cache_pool, sizeof(struct ufs_bmap_cache), 0,
	    IPL_NONE, 0, "ffsbmap", NULL);
}

static int
ufs_bmap_file(struct inode *ip)
{
	return ITOV(ip)->v_type == VREG &&
	    (ip->i_ump->um_fstype == UM_UFS1 ||
	    ip->i_ump->um_fstype == UM_UFS2);
}

/* The inode lock keeps an installed cache allocated through each lookup. */
static struct ufs_bmap_cache *
ufs_bmap_cache_get(struct inode *ip)
{
	struct ufs_bmap_cache *cache, *new;

	KASSERT(ufs_bmap_file(ip));
	cache = READ_ONCE(ip->i_bmap);
	if (cache != NULL) {
		membar_consumer();
		return cache;
	}
	new = pool_get(&ufs_bmap_cache_pool, PR_NOWAIT | PR_ZERO);
	if (new == NULL)
		return NULL;
	mtx_init(&new->bc_mtx, IPL_NONE);
	mtx_enter(&ip->i_mtx);
	cache = ip->i_bmap;
	if (cache == NULL) {
		membar_producer();
		WRITE_ONCE(ip->i_bmap, new);
		cache = new;
		new = NULL;
	}
	mtx_leave(&ip->i_mtx);
	if (new != NULL)
		pool_put(&ufs_bmap_cache_pool, new);
	return cache;
}

/* Reclaim has drained inode operations before reusing inode_ext. */
void
ufs_bmap_destroy(struct inode *ip)
{
	struct ufs_bmap_cache *cache;

	if (!ufs_bmap_file(ip))
		return;
	KASSERT(ip->i_bmapbusy == 0);
	cache = ip->i_bmap;
	ip->i_bmap = NULL;
	if (cache != NULL)
		pool_put(&ufs_bmap_cache_pool, cache);
}

static void
ufs_bmap_slot_load(struct ufs_bmap_record *dst,
    const struct ufs_bmap_record *src)
{
	u_int i;

	for (i = 0; i < 2; i++) {
		dst->br_first[i] = READ_ONCE(src->br_first[i]);
		dst->br_last[i] = READ_ONCE(src->br_last[i]);
		dst->br_disk[i] = READ_ONCE(src->br_disk[i]);
	}
}

/* Decoding requires a consistent copy or the table mutex. */
static int
ufs_bmap_slot_decode(const struct ufs_bmap_record *src,
    struct ufs_bmap_run *run)
{
	u_int64_t first, last, disk;

	first = ((u_int64_t)src->br_first[1] << 32) | src->br_first[0];
	last = ((u_int64_t)src->br_last[1] << 32) | src->br_last[0];
	disk = ((u_int64_t)src->br_disk[1] << 32) | src->br_disk[0];
	if (first < NDADDR || first > LLONG_MAX || last < first ||
	    last > LLONG_MAX || disk == 0 || disk > LLONG_MAX)
		return (0);
	run->br_first = first;
	run->br_last = last;
	run->br_disk = disk;
	return (1);
}

static void
ufs_bmap_slot_store(struct ufs_bmap_record *dst,
    const struct ufs_bmap_run *run)
{
	WRITE_ONCE(dst->br_first[0], (u_int)run->br_first);
	WRITE_ONCE(dst->br_first[1], (u_int)((u_int64_t)run->br_first >> 32));
	WRITE_ONCE(dst->br_last[0], (u_int)run->br_last);
	WRITE_ONCE(dst->br_last[1], (u_int)((u_int64_t)run->br_last >> 32));
	WRITE_ONCE(dst->br_disk[0], (u_int)run->br_disk);
	WRITE_ONCE(dst->br_disk[1], (u_int)((u_int64_t)run->br_disk >> 32));
}

/* One attempt: counts are clamped before indexing and wide values wait. */
static int
ufs_bmap_cache_snapshot(struct ufs_bmap_cache *cache,
    struct ufs_bmap_run *runs)
{
	struct ufs_bmap_record words[UFS_BMAP_CACHE_SIZE];
	u_int seq, used, i;

	seq = READ_ONCE(cache->bc_seq);
	if (seq & 1)
		return (-1);
	membar_consumer();
	used = READ_ONCE(cache->bc_used);
	for (i = 0; i < MIN(used, UFS_BMAP_CACHE_SIZE); i++)
		ufs_bmap_slot_load(&words[i], &cache->bc_records[i]);
	membar_consumer();
	if (READ_ONCE(cache->bc_seq) != seq ||
	    used > UFS_BMAP_CACHE_SIZE)
		return (-1);
	for (i = 0; i < used; i++)
		if (!ufs_bmap_slot_decode(&words[i], &runs[i]))
			return (-1);
	return (used);
}

/* bc_mtx excludes other writers while the table is copied. */
static u_int
ufs_bmap_cache_copy(struct ufs_bmap_cache *cache, struct ufs_bmap_run *runs)
{
	struct ufs_bmap_record words;
	u_int used, i;

	MUTEX_ASSERT_LOCKED(&cache->bc_mtx);

	used = READ_ONCE(cache->bc_used);
	if (used > UFS_BMAP_CACHE_SIZE)
		return (0);
	for (i = 0; i < used; i++) {
		ufs_bmap_slot_load(&words, &cache->bc_records[i]);
		if (!ufs_bmap_slot_decode(&words, &runs[i]))
			return (0);
	}
	return (used);
}

/*
 * UINT_MAX disables this table permanently. Wrapping could validate a value
 * still held by a delayed reader. A new cache starts at zero before it is
 * installed on the inode.
 */
static int
ufs_bmap_cache_write_begin(struct ufs_bmap_cache *cache, u_int *seqp)
{
	u_int seq;

	MUTEX_ASSERT_LOCKED(&cache->bc_mtx);

	seq = READ_ONCE(cache->bc_seq);
	KASSERT((seq & 1) == 0 || seq == UINT_MAX);
	if (seq == UINT_MAX)
		return (0);
	WRITE_ONCE(cache->bc_seq, seq + 1);
	membar_producer();
	if (seq == UINT_MAX - 1) {
		WRITE_ONCE(cache->bc_used, 0);
		return (0);
	}
	*seqp = seq;
	return (1);
}

static void
ufs_bmap_cache_write_end(struct ufs_bmap_cache *cache,
    const struct ufs_bmap_run *runs,
    u_int used, u_int next, u_int seq)
{
	u_int i;

	MUTEX_ASSERT_LOCKED(&cache->bc_mtx);
	KASSERT(used <= UFS_BMAP_CACHE_SIZE && next < UFS_BMAP_CACHE_SIZE);
	KASSERT(seq < UINT_MAX - 1);

	if (runs != NULL) {
		for (i = 0; i < used; i++)
			ufs_bmap_slot_store(&cache->bc_records[i], &runs[i]);
	} else
		KASSERT(used == READ_ONCE(cache->bc_used));
	WRITE_ONCE(cache->bc_used, used);
	WRITE_ONCE(cache->bc_next, next);
	membar_producer();
	WRITE_ONCE(cache->bc_seq, seq + 2);
}

/*
 * A metadata error while holding a shared inode lock also invalidates the
 * table. bc_mtx protects the generation change. Only the exclusive inode
 * lock can change the nesting count.
 */
static void
ufs_bmap_cache_withdraw(struct inode *ip, daddr_t first, daddr_t last)
{
	struct ufs_bmap_cache *cache;
	struct ufs_bmap_run old[UFS_BMAP_CACHE_SIZE], keep[UFS_BMAP_CACHE_SIZE];
	struct ufs_bmap_run run;
	daddr_t stride, delta;
	u_int seq, used, count = 0, i, generation, unchanged = 0;

	if (!ufs_bmap_file(ip))
		return;
	cache = READ_ONCE(ip->i_bmap);
	if (cache == NULL)
		return;
	membar_consumer();
	mtx_enter(&cache->bc_mtx);
	if (!ufs_bmap_cache_write_begin(cache, &seq)) {
		mtx_leave(&cache->bc_mtx);
		return;
	}
	generation = READ_ONCE(cache->bc_gen);

	/*
	 * Increment the sequence for each mapping generation change. Never
	 * wrap it.
	 */
	KASSERT(generation != UINT_MAX);
	WRITE_ONCE(cache->bc_gen, generation + 1);
	used = ufs_bmap_cache_copy(cache, old);
	stride = btodb(ITOV(ip)->v_mount->mnt_stat.f_iosize);
	if (first >= 0 && last >= first && stride > 0) {
		/*
		 * Untouched runs get cache slots before any runs that must be
		 * split.
		 */
		for (i = 0; i < used; i++)
			if (old[i].br_last < first || old[i].br_first > last)
				keep[count++] = old[i];
		unchanged = count == used && used == READ_ONCE(cache->bc_used);
		for (i = 0; i < used && count < UFS_BMAP_CACHE_SIZE; i++) {
			if (old[i].br_last < first || old[i].br_first > last)
				continue;
			if (old[i].br_first < first) {
				run = old[i];
				run.br_last = first - 1;
				keep[count++] = run;
			}
			if (old[i].br_last > last && count < UFS_BMAP_CACHE_SIZE) {
				run = old[i];
				delta = last + 1 - run.br_first;
				if (delta > (LLONG_MAX - run.br_disk) / stride)
					continue;
				run.br_first = last + 1;
				run.br_disk += delta * stride;
				keep[count++] = run;
			}
		}
	}

	/*
	 * Disjoint append/allocation changes no payload or eviction position.
	 */
	if (unchanged)
		ufs_bmap_cache_write_end(cache, NULL, count,
		    READ_ONCE(cache->bc_next) % UFS_BMAP_CACHE_SIZE, seq);
	else
		ufs_bmap_cache_write_end(cache, keep, count, 0, seq);
	mtx_leave(&cache->bc_mtx);

}

void
ufs_bmap_invalidate(struct inode *ip)
{
	if (!ufs_bmap_file(ip))
		return;

	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	ufs_bmap_cache_withdraw(ip, -1, -1);
}

void
ufs_bmap_update_begin(struct inode *ip)
{
	if (!ufs_bmap_file(ip))
		return;
	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	KASSERT(ip->i_bmapbusy != UINT_MAX);

	ip->i_bmapbusy++;

	/*
	 * A nested block update with uncertain results also invalidates
	 * previously retained runs.
	 */
	ufs_bmap_invalidate(ip);
}

void
ufs_bmap_update_range(struct inode *ip, daddr_t first, daddr_t last)
{
	if (!ufs_bmap_file(ip))
		return;
	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	KASSERT(ip->i_bmapbusy != UINT_MAX);

	ip->i_bmapbusy++;
	ufs_bmap_cache_withdraw(ip, first, last);
}

void
ufs_bmap_update_end(struct inode *ip)
{
	if (!ufs_bmap_file(ip))
		return;
	KASSERT(rrw_status(&ip->i_lock) == RW_WRITE);
	KASSERT(ip->i_bmapbusy != 0);
	ip->i_bmapbusy--;
}

static int
ufs_bmap_cache_lookup(struct inode *ip, struct ufs_bmap_cache *cache,
    daddr_t bn, daddr_t *bnp, int *runp, int maxrun)
{
	struct ufs_bmap_run runs[UFS_BMAP_CACHE_SIZE], *run;
	struct ufsmount *ump = ip->i_ump;
	daddr_t delta, stride, limit, fullblocks;
	int i, used;

	if (ITOV(ip)->v_mount->mnt_stat.f_iosize <= 0 || MNINDIR(ump) <= 0)
		return (0);
	stride = btodb(ITOV(ip)->v_mount->mnt_stat.f_iosize);
	fullblocks = DIP(ip, size) / ITOV(ip)->v_mount->mnt_stat.f_iosize;
	if (stride <= 0 || bn < NDADDR || bn >= fullblocks || maxrun < 0)
		return (0);
	used = ufs_bmap_cache_snapshot(cache, runs);
	for (i = 0; i < used; i++) {
		run = &runs[i];
		if (bn < run->br_first || bn > run->br_last)
			continue;
		delta = bn - run->br_first;
		if (run->br_last - run->br_first >
		    (LLONG_MAX - run->br_disk) / stride)
			return (0);
		*bnp = run->br_disk + delta * stride;
		if (runp != NULL) {
			limit = MNINDIR(ump) - 1 - (bn - NDADDR) % MNINDIR(ump);
			limit = MIN(limit, fullblocks - 1 - bn);
			*runp = MIN((daddr_t)maxrun,
			    MIN(limit, run->br_last - bn));
		}
		return (1);
	}
	return (0);
}

/* Adjacent or overlapping runs can be merged when their disk offsets agree. */
static int
ufs_bmap_cache_join(struct ufs_bmap_run *run, struct ufs_bmap_run *other,
    daddr_t stride)
{
	struct ufs_bmap_run *left, *right;
	daddr_t delta, last;

	if (run->br_last < other->br_first - 1 ||
	    other->br_last < run->br_first - 1)
		return (0);
	left = run->br_first <= other->br_first ? run : other;
	right = left == run ? other : run;
	delta = right->br_first - left->br_first;
	if (delta > (LLONG_MAX - left->br_disk) / stride ||
	    left->br_disk + delta * stride != right->br_disk)
		return (0);
	last = MAX(left->br_last, right->br_last);
	if (last - left->br_first > (LLONG_MAX - left->br_disk) / stride)
		return (0);
	run->br_first = left->br_first;
	run->br_disk = left->br_disk;
	run->br_last = last;
	return (1);
}

static void
ufs_bmap_cache_enter(struct inode *ip, struct ufs_bmap_cache *cache,
    daddr_t bn, daddr_t disk, int count,
    u_int generation)
{
	struct ufs_bmap_run runs[UFS_BMAP_CACHE_SIZE], run;
	daddr_t stride, fullblocks;
	u_int i, slot, used, next, seq;

	if (ITOV(ip)->v_mount->mnt_stat.f_iosize <= 0 || count < 0)
		return;
	stride = btodb(ITOV(ip)->v_mount->mnt_stat.f_iosize);
	fullblocks = DIP(ip, size) / ITOV(ip)->v_mount->mnt_stat.f_iosize;
	if (bn < NDADDR || bn >= fullblocks || disk <= 0 || stride <= 0)
		return;
	run.br_first = bn;
	run.br_last = bn + MIN((daddr_t)count, fullblocks - 1 - bn);
	run.br_disk = disk;
	if (run.br_last - bn > (LLONG_MAX - disk) / stride)
		return;

	mtx_enter(&cache->bc_mtx);

	/*
	 * The inode lock protects the block pointers during mapping, including
	 * error handling.
	 */
	if (vbioerror(ITOV(ip))) {
		mtx_leave(&cache->bc_mtx);
		ufs_bmap_cache_withdraw(ip, -1, -1);
		return;
	}
	if (ip->i_bmapbusy != 0 || READ_ONCE(cache->bc_gen) != generation ||
	    !ufs_bmap_cache_write_begin(cache, &seq)) {
		mtx_leave(&cache->bc_mtx);
		return;
	}
	used = ufs_bmap_cache_copy(cache, runs);
	next = READ_ONCE(cache->bc_next) % UFS_BMAP_CACHE_SIZE;

	/*
	 * At most eight removals (no lookup or callback
	 * inside this table work).
	 */
	for (i = 0; i < used;) {
		if (ufs_bmap_cache_join(&run, &runs[i], stride)) {
			runs[i] = runs[--used];
			i = 0;
		} else
			i++;
	}
	if (used < UFS_BMAP_CACHE_SIZE)
		slot = used++;
	else {
		slot = next;
		next = (slot + 1) % UFS_BMAP_CACHE_SIZE;
	}
	runs[slot] = run;
	ufs_bmap_cache_write_end(cache, runs, used, next, seq);
	mtx_leave(&cache->bc_mtx);

}

/* The leaf is claimed. Inspect no more than its bounded pointer array. */
static int
ufs_bmap_leafrun(struct inode *ip, struct buf *bp, int offset, int maxrun)
{
	struct ufsmount *ump = ip->i_ump;
	daddr_t previous, current;
	int next, run = 0;

	for (next = offset + 1; next < MNINDIR(ump) && run < maxrun;
	    next++, run++) {
#ifdef FFS2
		if (ump->um_fstype == UM_UFS2) {
			previous = ((int64_t *)bp->b_data)[next - 1];
			current = ((int64_t *)bp->b_data)[next];
		} else
#endif
		{
			previous = ((int32_t *)bp->b_data)[next - 1];
			current = ((int32_t *)bp->b_data)[next];
		}
		if (previous <= 0 || ump->um_seqinc <= 0 ||
		    previous > LLONG_MAX - ump->um_seqinc ||
		    current != previous + ump->um_seqinc)
			break;
	}
	return (run);
}

/*
 * Bmap converts a the logical block number of a file to its physical block
 * number on the disk. The conversion is done by using the logical block
 * number to index into the array of block pointers described by the dinode.
 */
int
ufs_bmap(void *v)
{
	struct vop_bmap_args *ap = v;

	/*
	 * Check for underlying vnode requests and ensure that logical
	 * to physical mapping is requested.
	 */
	if (ap->a_vpp != NULL)
		*ap->a_vpp = VTOI(ap->a_vp)->i_devvp;
	if (ap->a_bnp == NULL)
		return (0);

	return (ufs_bmaparray(ap->a_vp, ap->a_bn, ap->a_bnp, NULL, NULL,
	    ap->a_runp));
}

/*
 * Indirect blocks are now on the vnode for the file.  They are given negative
 * logical block numbers.  Indirect blocks are addressed by the negative
 * address of the first data block to which they point.  Double indirect blocks
 * are addressed by one less than the address of the first indirect block to
 * which they point.  Triple indirect blocks are addressed by one less than
 * the address of the first double indirect block to which they point.
 *
 * ufs_bmaparray does the bmap conversion, and if requested returns the
 * array of logical blocks which must be traversed to get to a block.
 * Each entry contains the offset into that block that gets you to the
 * next block and the disk address of the block (if it is assigned).
 */
/*
 * A cache miss can sleep for a BUSY metadata buffer and for I/O. The shared
 * inode lock protects block pointers and EOF. One mount read reference
 * keeps its identity and geometry valid, and a vnode pin protects the
 * filesystem callback. The busy buffer and device request have their own
 * references through completion. Cache hits and direct block lookups need no
 * extra mount reference or vnode pin. If these checks fail the lookup can
 * still run under the kernel lock.
 */
struct ufs_bmap_scope {
	struct mount *bs_mount;
	int bs_shared;
	int bs_active;
	int bs_retained;
};

#ifdef MULTIPROCESSOR
/* No anonymous reader may borrow another operation's lifetime or policy. */
static int
ufs_bmap_scope_retain(struct vnode *vp, struct ufs_bmap_scope *scope)
{
	struct mount *mp;

	KERNEL_ASSERT_UNLOCKED();

	if (vn_lock_pin(vp) != 0)
		return 0;
	mp = vp->v_mount;
	if (mp == NULL || !vfs_mount_read_enter(mp, NULL)) {
		vn_lock_unpin(vp);
		return 0;
	}
	scope->bs_mount = mp;
	scope->bs_retained = 1;
	return 1;
}
#endif

static void
ufs_bmap_scope_enter(struct vnode *vp, struct ufs_bmap_scope *scope)
{
	struct mount *mp;

	if (!scope->bs_shared)
		return;
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
		KASSERT(scope->bs_retained);
		return;
	}
#endif
	KERNEL_ASSERT_LOCKED();
	mp = vp->v_mount;

	/*
	 * A thread holding the mount write lock cannot also wait for its read
	 * lock.
	 */
	if (cold || panicstr != NULL || mp == NULL ||
	    rw_write_held(&mp->mnt_lock))
		return;
	if (!vfs_mount_read_enter(mp, NULL))
		return;
	if (vn_lock_pin(vp) != 0) {
		vfs_mount_read_leave(mp);
		return;
	}
	scope->bs_mount = mp;
	scope->bs_active = 1;
}

static void
ufs_bmap_scope_leave(struct vnode *vp, struct ufs_bmap_scope *scope)
{
	if (scope->bs_retained) {
		vn_lock_unpin(vp);
		vfs_mount_read_leave(scope->bs_mount);
		scope->bs_retained = 0;
		return;
	}

	if (!scope->bs_active)
		return;

	/*
	 * The vnode reference lasts until the extra inode read lock is
	 * released.
	 */
	vn_lock_unpin(vp);
	vfs_mount_read_leave(scope->bs_mount);
	scope->bs_active = 0;
}

static int
ufs_bmaparray_impl(struct vnode *vp, daddr_t bn, daddr_t *bnp, struct indir *ap,
    int *nump, int *runp, int owned, struct ufs_bmap_scope *scope)
{
	struct inode *ip;
	struct buf *bp;
	struct ufsmount *ump;
	struct mount *mp;
	struct indir a[NIADDR+1], *xap;
	struct ufs_bmap_cache *cache = NULL;
	daddr_t daddr, metalbn;
	u_int generation = 0;
	int error, maxrun = 0, num, cacheable, cacherun = -1, run;

	ip = VTOI(vp);
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held())
		KASSERT(owned);
#endif
	mp = vp->v_mount;
	ump = VFSTOUFS(mp);
#ifdef DIAGNOSTIC
	if ((ap != NULL && nump == NULL) || (ap == NULL && nump != NULL))
		panic("ufs_bmaparray: invalid arguments");
#endif

	if (runp) {
		/*
		 * XXX
		 * If MAXBSIZE is the largest transfer the disks can handle,
		 * we probably want maxrun to be 1 block less so that we
		 * don't create a block larger than the device can handle.
		 */
		*runp = 0;
		maxrun = MAXBSIZE / mp->mnt_stat.f_iosize - 1;
	}

	/* The wrapper verified that this thread holds the inode lock. */
	cacheable = owned &&
	    vp->v_tag == VT_UFS &&
	    (ump->um_fstype == UM_UFS1 || ump->um_fstype == UM_UFS2) &&
	    vp->v_type == VREG && bn >= NDADDR && ap == NULL && nump == NULL &&
	    ip->i_bmapbusy == 0 &&
	    bn < DIP(ip, size) / mp->mnt_stat.f_iosize;
	if (cacheable) {
		cache = ufs_bmap_cache_get(ip);
		cacheable = cache != NULL &&
		    READ_ONCE(cache->bc_seq) != UINT_MAX;
	}
	if (cacheable && vbioerror(vp)) {
		/* Failed indirect writes can discard the leaf. */
		ufs_bmap_cache_withdraw(ip, -1, -1);
		cacheable = 0;
	}
	if (cacheable) {
		generation = READ_ONCE(cache->bc_gen);

		if (ufs_bmap_cache_lookup(ip, cache, bn, bnp, runp, maxrun) &&
		    !vbioerror(vp)) {
			return (0);
		}
	}

	if (cacheable && vbioerror(vp)) {
		ufs_bmap_cache_withdraw(ip, -1, -1);
		cacheable = 0;
	}

	if (runp != NULL)
		*runp = 0;
	xap = ap == NULL ? a : ap;
	if (!nump)
		nump = &num;
	if ((error = ufs_getlbns(vp, bn, xap, nump)) != 0) {
		return (error);
	}

	num = *nump;
	if (num == 0) {
		*bnp = blkptrtodb(ump, DIP(ip, db[bn]));
		if (*bnp == 0)
			*bnp = -1;
		else if (runp)
			for (++bn; bn < NDADDR && *runp < maxrun &&
			    is_sequential(ump, DIP(ip, db[bn - 1]),
			        DIP(ip, db[bn]));
			    ++bn, ++*runp);
		return (0);
	}

	/* Get disk address out of indirect block array */
	daddr = DIP(ip, ib[xap->in_off]);

	ufs_bmap_scope_enter(vp, scope);

	for (bp = NULL, ++xap; --num; ++xap) {
		/* 
		 * Exit the loop if there is no disk address assigned yet and
		 * the indirect block isn't in the cache, or if we were
		 * looking for an indirect block and we've found it.
		 */

		metalbn = xap->in_lbn;
		if ((daddr == 0 && !buf_incore(vp, metalbn)) || metalbn == bn)
			break;
		/*
		 * If we get here, we've either got the block in the cache
		 * or we have a disk address for it, go fetch it.
		 */
		if (bp)
			brelse(bp);

		xap->in_exists = 1;
		bp = getblk(vp, metalbn, mp->mnt_stat.f_iosize, 0, INFSLP);

		if (!buf_readready(bp)) {
#ifdef DIAGNOSTIC
			if (daddr == 0)
				panic("ufs_bmaparray: indirect block not in cache");
#endif

			bio_read_submit(bp, blkptrtodb(ump, daddr), B_SYNCWAIT);
			if ((error = biowait(bp)) != 0) {
				brelse(bp);

				return (error);
			}
		}

#ifdef FFS2
		if (ip->i_ump->um_fstype == UM_UFS2)
			daddr = ((int64_t *)bp->b_data)[xap->in_off];
		else
#endif
			daddr = ((int32_t *)bp->b_data)[xap->in_off];
		if (num == 1 && daddr && (runp != NULL || cacheable)) {
			run = ufs_bmap_leafrun(ip, bp, xap->in_off,
			    cacheable ? MIN((daddr_t)MNINDIR(ump) - 1,
			    DIP(ip, size) / mp->mnt_stat.f_iosize - 1 - bn) :
			    maxrun);
			if (runp != NULL)
				*runp = MIN(run, maxrun);
			if (cacheable)
				cacherun = run;
		}
	}
	if (bp)
		brelse(bp);

	daddr = blkptrtodb(ump, daddr);
	*bnp = daddr == 0 ? -1 : daddr;
	/*
	 * A mapping found after sleeping can be cached only if the block
	 * pointers are unchanged.
	 */
	if (cacherun >= 0 && ip->i_bmapbusy == 0 &&
	    READ_ONCE(cache->bc_gen) == generation) {
		if (!vbioerror(vp))
			ufs_bmap_cache_enter(ip, cache, bn, *bnp, cacherun, generation);
		else
			ufs_bmap_cache_withdraw(ip, -1, -1);
	}
	return (0);
}

/*
 * RW_READ cannot identify which thread holds the read lock. A reader therefore
 * tries once for its own shared reference, using the embedded rwlock so
 * readers never write rrwl_wcnt. This thread's writer needs neither another
 * reference nor an upgrade. Direct mappings without the kernel lock require
 * the same check. A queued writer can prevent even an existing reader from
 * getting another reference. In that case a miss avoids waiting behind the
 * original read lock. All exits, including cache hits and metadata errors,
 * return through this point.
 */
int
ufs_bmaparray(struct vnode *vp, daddr_t bn, daddr_t *bnp, struct indir *ap,
    int *nump, int *runp)
{
	struct inode *ip = VTOI(vp);
	struct ufs_bmap_scope scope = {0};
	int owned, pinned = 0, error;

	owned = rrw_status(&ip->i_lock) == RW_WRITE;
	if (!owned && vp->v_tag == VT_UFS && vp->v_type == VREG &&
	    (ip->i_ump->um_fstype == UM_UFS1 ||
	    ip->i_ump->um_fstype == UM_UFS2) && bn >= 0 &&
	    ap == NULL && nump == NULL) {
		/*
		 * RW_READ does not identify the caller, which needs its own
		 * shared inode lock.
		 */
		if (rw_enter(&ip->i_lock.rrwl_lock,
		    RW_READ | RW_NOSLEEP | RW_DUPOK) == 0)
			owned = pinned = 1;
	}
#ifdef MULTIPROCESSOR
	if (!_kernel_lock_held()) {
		if (!owned)
			return EAGAIN;
		if (pinned && !ufs_bmap_scope_retain(vp, &scope)) {
			rw_exit_read(&ip->i_lock.rrwl_lock);
			return EAGAIN;
		}
	}
#endif
	scope.bs_shared = pinned;
	error = ufs_bmaparray_impl(vp, bn, bnp, ap, nump, runp, owned,
	    &scope);

	/* A metadata read failure need not have set the sticky write error. */
	if (error != 0 && owned)
		ufs_bmap_cache_withdraw(ip, -1, -1);
	if (pinned)
		rw_exit_read(&ip->i_lock.rrwl_lock);
	ufs_bmap_scope_leave(vp, &scope);
	return (error);
}

/*
 * Create an array of logical block number/offset pairs which represent the
 * path of indirect blocks required to access a data block.  The first "pair"
 * contains the logical block number of the appropriate single, double or
 * triple indirect block and the offset into the inode indirect block array.
 * Note, the logical block number of the inode single/double/triple indirect
 * block appears twice in the array, once with the offset into the i_ffs_ib and
 * once with the offset into the page itself.
 */
int
ufs_getlbns(struct vnode *vp, daddr_t bn, struct indir *ap, int *nump)
{
	daddr_t metalbn, realbn;
	struct ufsmount *ump;
	int64_t blockcnt;
	int i, numlevels, off;

	ump = VFSTOUFS(vp->v_mount);
	if (nump)
		*nump = 0;
	numlevels = 0;
	realbn = bn;
	if (bn < 0)
		bn = -bn;

#ifdef DIAGNOSTIC
	if (realbn < 0 && realbn > -NDADDR) {
		panic ("ufs_getlbns: Invalid indirect block %lld specified",
		    (long long)realbn);
	}
#endif

	/* The first NDADDR blocks are direct blocks. */
	if (bn < NDADDR)
		return (0);

	/* 
	 * Determine the number of levels of indirection.  After this loop
	 * is done, blockcnt indicates the number of data blocks possible
	 * at the given level of indirection, and NIADDR - i is the number
	 * of levels of indirection needed to locate the requested block.
	 */
	for (blockcnt = 1, i = NIADDR, bn -= NDADDR;; i--, bn -= blockcnt) {
		if (i == 0)
			return (EFBIG);
		blockcnt *= MNINDIR(ump);
		if (bn < blockcnt)
			break;
	}

	/* Calculate the address of the first meta-block. */
	if (realbn >= 0)
		metalbn = -(realbn - bn + NIADDR - i);
	else
		metalbn = -(-realbn - bn + NIADDR - i);

	/* 
	 * At each iteration, off is the offset into the bap array which is
	 * an array of disk addresses at the current level of indirection.
	 * The logical block number and the offset in that block are stored
	 * into the argument array.
	 */
	ap->in_lbn = metalbn;
	ap->in_off = off = NIADDR - i;
	ap->in_exists = 0;
	ap++;
	for (++numlevels; i <= NIADDR; i++) {
		/* If searching for a meta-data block, quit when found. */
		if (metalbn == realbn)
			break;

		blockcnt /= MNINDIR(ump);
		off = (bn / blockcnt) % MNINDIR(ump);

		++numlevels;
		ap->in_lbn = metalbn;
		ap->in_off = off;
		ap->in_exists = 0;
		++ap;

		metalbn -= -1 + off * blockcnt;
	}
#ifdef DIAGNOSTIC
	if (realbn < 0 && metalbn != realbn) {
		panic("ufs_getlbns: indirect block %lld not found",
		    (long long)realbn);
	}
#endif
	if (nump)
		*nump = numlevels;
	return (0);
}
